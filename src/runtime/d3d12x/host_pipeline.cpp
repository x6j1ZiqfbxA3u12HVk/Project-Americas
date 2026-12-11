// Host pipelines from the console's: shaders compiled ahead of time (am-shaders precompile,
// <cache>\shaders\dxil\rt\<marker>.dxil, looked up by the 24-byte marker each console program
// starts with), state from the title's description, and the root signature every translated
// graphics program shares.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <deque>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/compile_state.h"
#include "core/progress.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/d3d12x/root_signature.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"
#include "shader/translate.h"
#include "shader/console_program.h"
#include "shader/container.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

std::string hex_of(std::span<const uint8_t> b) {
  static const char* const kHex = "0123456789abcdef";
  std::string h;
  for (uint8_t x : b) {
    h += kHex[x >> 4];
    h += kHex[x & 15];
  }
  return h;
}

shader::HwStage hw_stage(uint32_t subobject) {
  switch (subobject) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: return shader::HwStage::Vs;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: return shader::HwStage::Ps;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: return shader::HwStage::Cs;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return shader::HwStage::Ms;
    default: return shader::HwStage::Ls;  // none we precompile
  }
}

}  // namespace

std::string program_marker(std::span<const uint8_t> container, uint32_t subobject) {
  std::string error;
  const auto c = shader::parse_container(container, error);
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  if (!dxil) return {};
  const auto s = shader::read_console_shader(dxil->data, error);
  if (!s) return {};
  const shader::HwStage want = hw_stage(subobject);
  for (const shader::NativeBlob& b : s->blobs) {
    for (const shader::NativeProgram& p : b.programs) {
      if (p.stage == want && p.code_size >= 24) return hex_of(b.code(p).subspan(0, 24));
    }
  }
  return {};
}

void note_wanted(const std::string& marker) {
  TitleProcess* p = process();
  // Lifted mode never asks for a translated program (no stand-in for one not lifted yet).
  if (marker.empty() || !p || p->cache_dir().empty() || lifted_mode()) return;
  static std::mutex lock;
  static std::set<std::string> noted;
  std::lock_guard g(lock);
  if (!noted.insert(marker).second) return;
  const std::filesystem::path dir = p->cache_dir() / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  std::ofstream(dir / "wanted-first.txt", std::ios::app) << marker << '\n';
}

void note_dispatched(const std::string& marker) {
  TitleProcess* p = process();
  if (marker.empty() || !p || p->cache_dir().empty()) return;
  note_used("compute " + marker);
  static std::mutex lock;
  static std::set<std::string> noted;
  static bool read = false;
  std::lock_guard g(lock);
  const std::filesystem::path file =
      p->cache_dir() / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion)) / "dispatched.txt";
  if (!read) {  // each program once in the file, over all runs
    read = true;
    std::ifstream in(file);
    for (std::string m; in >> m;) noted.insert(m);
  }
  if (!noted.insert(marker).second) return;
  std::ofstream(file, std::ios::app) << marker << '\n';
  note_request("compute " + marker);
}

bool load_precompiled(const std::string& marker, std::vector<uint8_t>& dxil) {
  TitleProcess* p = process();
  if (marker.empty() || !p || p->cache_dir().empty()) return false;
  // One folder a translator version (rt<N>): DXIL from an older translator is never loaded.
  const std::filesystem::path file =
      p->cache_dir() / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion)) / (marker + ".dxil");
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    static std::mutex lock;
    static std::set<std::string> told;
    std::lock_guard g(lock);
    if (told.insert(marker).second) {
      if (told.size() <= 64) logf("gpu: no precompiled shader %s (run am-shaders precompile)", marker.c_str());
    }
    return false;
  }
  dxil.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  feedback_note_program(marker);
  // Large DXIL compiled unoptimized (its .src key lacks "-o3": from before every compile was
  // optimized) is not used: AMD's driver compiler takes over 20 GB on it. Treated as missing, the
  // caller lists it and the shader service compiles it again, optimized.
  if (dxil.size() >= (1u << 20)) {
    std::string key;
    std::ifstream(std::filesystem::path(file).replace_extension(".src")) >> key;
    if (key.size() < 3 || key.compare(key.size() - 3, 3, "-o3") != 0) {
      static std::mutex lock;
      static std::set<std::string> told;
      std::lock_guard g(lock);
      if (told.insert(marker).second && told.size() <= 32) {
        logf("gpu: shader %s was compiled unoptimized (%zu KiB of DXIL): asked for again", marker.c_str(), dxil.size() >> 10);
      }
      dxil.clear();
      return false;
    }
  }
  return !dxil.empty();
}

// Lifted pipelines this run (the frame log's line, which scripts\shaders-dashboard.py reads).
std::atomic<uint64_t> g_lifted_graphics_made{0}, g_lifted_graphics_refused{0}, g_lifted_missing{0};

bool load_lifted(const std::string& marker, std::vector<uint8_t>& dxil) {
  TitleProcess* p = process();
  if (marker.empty() || !p || p->cache_dir().empty()) return false;
  std::ifstream in(p->cache_dir() / "shaders" / "lifted" / (marker + ".dxil"), std::ios::binary);
  if (!in) {
    static std::mutex lock;
    static std::set<std::string> told;
    std::lock_guard g(lock);
    if (told.insert(marker).second) {
      ++g_lifted_missing;
      if (told.size() <= 64) logf("gpu: no lifted program %s: its pipeline is not made", marker.c_str());
    }
    return false;
  }
  dxil.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  feedback_note_program(marker);
  return !dxil.empty();
}

bool load_lifted_pair(const std::string& name, std::vector<uint8_t>& dxil) {
  TitleProcess* p = process();
  if (name.empty() || !p || p->cache_dir().empty()) return false;
  std::ifstream in(p->cache_dir() / "shaders" / "lifted" / (name + ".dxil"), std::ios::binary);
  if (!in) return false;
  dxil.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  feedback_note_program(name);
  return !dxil.empty();
}

std::string lifted_pipeline_counts() {
  return "graphics " + std::to_string(g_lifted_graphics_made.load()) + " made, " + std::to_string(g_lifted_graphics_refused.load()) +
         " refused; programs not lifted " + std::to_string(g_lifted_missing.load());
}

void note_lifted_made(const std::vector<std::string>& markers, const char* kind) {
  TitleProcess* p = process();
  if (!p || p->cache_dir().empty()) return;
  static std::mutex lock;
  static std::set<std::string> noted;
  std::lock_guard g(lock);
  // Each line: the program, the pipeline kind, and its installed DXIL's last write as Unix-epoch
  // nanoseconds: the dashboard counts a program compiled only while that file is still the one
  // compiled (a re-lift installs new code under the same marker).
  std::string lines;
  const std::filesystem::path lifted = p->cache_dir() / "shaders" / "lifted";
  for (const std::string& m : markers) {
    if (m.empty() || !noted.insert(m).second) continue;
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(lifted / (m + ".dxil"), ec);
    long long stamp = 0;
    if (!ec) {
      stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::clock_cast<std::chrono::system_clock>(written).time_since_epoch()).count();
    }
    lines += m + "\t" + kind + "\t" + std::to_string(stamp) + "\n";
  }
  if (lines.empty()) return;
  std::ofstream out(p->cache_dir() / "shaders" / "lifted" / "compiled.tsv", std::ios::binary | std::ios::app);
  out << lines;
}

bool load_precompiled_split(const std::string& marker, SplitProgram& out) {
  TitleProcess* p = process();
  if (marker.empty() || !p || p->cache_dir().empty()) return false;
  const std::filesystem::path dir = p->cache_dir() / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  std::ifstream desc(dir / (marker + ".split"));
  if (!desc) return false;
  out.described = true;
  std::string word, key, src;
  uint32_t parts = 0;
  while (desc >> word) {
    if (word == "key") desc >> key;
    else if (word == "parts") desc >> parts;
    else if (word == "group") desc >> out.group_bytes;
    else if (word == "record") desc >> out.record_bytes;
  }
  std::ifstream(dir / (marker + ".src")) >> src;
  if (key.empty() || key != src || parts < 2 || parts > 64 || !out.group_bytes || !out.record_bytes) {
    logf("gpu: split program %s not used (%s)", marker.c_str(), key != src ? "its parts are of another compile" : "a bad description");
    return false;
  }
  out.parts.clear();
  for (uint32_t i = 0; i < parts; ++i) {
    std::ifstream in(dir / (marker + ".part" + std::to_string(i) + ".dxil"), std::ios::binary);
    std::vector<uint8_t> code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (code.empty()) {
      logf("gpu: split program %s lacks part %u", marker.c_str(), i);
      return false;
    }
    out.parts.push_back(std::move(code));
  }
  return true;
}

int prebuild_compute_pipelines(const std::string& markers, const std::wstring& cache) {
  if (!present::host_gpu()) {
    logf("prebuild: no host GPU");
    return 1;
  }
  ID3D12RootSignature* root = translated_root_signature();
  ID3D12RootSignature* split_root = translated_split_root_signature();
  if (!root || !split_root) {
    logf("prebuild: no translated root signatures");
    return 1;
  }
  set_pipeline_cache_dir(cache);
  const std::filesystem::path dir = std::filesystem::path(cache) / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  const auto read = [](const std::filesystem::path& f) {
    std::ifstream in(f, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  // A compute program's DXIL: its DXIL part's program version names the stage (5: compute).
  const auto compute = [](const std::vector<uint8_t>& dxil) {
    std::string error;
    const auto c = shader::parse_container(dxil, error);
    const shader::Part* part = c ? c->find("DXIL") : nullptr;
    if (!part || part->data.size() < 4) return false;
    uint32_t version = 0;
    std::memcpy(&version, part->data.data(), 4);
    return (version >> 16) == 5;
  };
  std::vector<std::string> list;
  if (markers == "wanted" || markers == "all") {
    // The programs runs waited for, then those dispatched, in their order (each once).
    std::set<std::string> seen;
    for (const char* name : {"wanted-first.txt", "dispatched.txt"}) {
      std::ifstream in(dir / name);
      for (std::string m; in >> m;) {
        // Only program names (48 hex digits): a write cut by a power loss left a run of zero
        // bytes in wanted-first.txt that read as one more "program" (2026-12-02).
        const bool marker = m.size() == 48 && std::all_of(m.begin(), m.end(), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
        if (!marker) {
          logf("prebuild: %s holds a line that is no program name (%zu characters): left out", name, m.size());
          continue;
        }
        if (seen.insert(m).second) list.push_back(m);
      }
    }
    if (markers == "all") {  // then every other compute program, smallest first
      std::vector<std::pair<uintmax_t, std::string>> rest;
      std::error_code ec;
      for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (e.path().extension() != ".dxil" || name.find(".part") != std::string::npos) continue;
        std::string m = e.path().stem().string();
        if (!seen.count(m)) rest.emplace_back(e.file_size(ec), std::move(m));
      }
      std::sort(rest.begin(), rest.end());
      for (auto& r : rest) list.push_back(std::move(r.second));
    }
  } else if (markers == "large") {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
      const std::string name = e.path().filename().string();
      if (e.path().extension() != ".dxil" || name.find(".part") != std::string::npos || e.file_size(ec) <= (256u << 10)) continue;
      list.push_back(e.path().stem().string());
    }
    std::sort(list.begin(), list.end());
  } else {
    for (size_t at = 0; at < markers.size();) {
      const size_t comma = std::min(markers.find(',', at), markers.size());
      if (comma > at) list.push_back(markers.substr(at, comma - at));
      at = comma + 1;
    }
  }
  // Programs a compile crashed or ran out of memory on (prebuild-skip.txt; its compute lines are
  // a marker alone, the others name a graphics or mesh pipeline): not tried, counted as failed.
  std::set<std::string> skip;
  for (const std::string& s : skip_list(std::filesystem::path(cache))) {
    if (s.find(' ') == std::string::npos) skip.insert(s);
  }
  logf("prebuild: %zu programs (%zu on the skip list)", list.size(), skip.size());
  core::Progress& progress = core::Progress::get();
  progress.set_total(core::Progress::kCompute, list.size());
  std::atomic<int> failed{0};
  const auto build = [&](const std::string& what, ID3D12RootSignature* rs, const std::vector<uint8_t>& code) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rs;
    d.CS = {code.data(), code.size()};
    const ULONGLONG t0 = GetTickCount64();
    logf("prebuild: building %s", what.c_str());  // the program a cap ended the prebuild on
    const uint64_t item = progress.begin(core::Progress::kCompute, "CS " + what, code.size());
    ID3D12PipelineState* pso = cached_compute_pipeline(d);
    const PipelineResult r = last_pipeline_result();
    progress.end(item, !pso ? core::Progress::kFailed : r.outcome == PipelineOutcome::kBuiltBefore ? core::Progress::kBuiltBefore : core::Progress::kCompiled,
                 pipeline_result_text(r));
    logf("prebuild: %s (%zu KiB of DXIL): %s in %.0f s", what.c_str(), code.size() >> 10, pso ? "built (or found)" : "FAILED",
         (GetTickCount64() - t0) / 1000.0);
    if (!pso) {
      ++failed;
      return false;
    }
    save_pipeline_cache();
    pso->Release();
    return true;
  };
  // Every hardware thread (no game runs beside a compile), in list order.
  const int workers = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
  set_compile_slots(workers);
  progress.set_workers(workers);
  logf("prebuild: %d at a time", workers);
  std::atomic<size_t> next{0};
  // A compile runs the shaders step beside this one: wait until it knows which programs it still
  // compiles; a program of those is built once it is written (the item waits meanwhile).
  progress.set_activity("compute pipelines: waiting for the shaders step to look at every program");
  core::wait_programs_known();
  // One program: false while its DXIL is still to come.
  const auto handle = [&](const std::string& m) -> bool {
    {
      std::string why;
      const core::ProgramState state = core::program_state(m, &why);
      if (state == core::ProgramState::kPending) return false;
      if (state == core::ProgramState::kFailed) {
        progress.failed_item(core::Progress::kCompute, "CS " + m, "its program did not compile: " + why);
        return true;
      }
    }
    {
      if (skip.count(m)) {
        progress.failed_item(core::Progress::kCompute, "CS " + m, "not tried: a compile crashed or ran out of memory on it before (prebuild-skip.txt)");
        return true;
      }
      // A program installed in parts: each part, as make_host_split makes them.
      if (std::ifstream desc(dir / (m + ".split")); desc) {
        std::string word;
        uint32_t parts = 0;
        while (desc >> word) {
          if (word == "parts") desc >> parts;
        }
        // Each part is a pipeline of its own: the total counted the program once, so its other
        // parts are added (done went past the total, "102 %", without this).
        if (parts > 1) progress.add_total(core::Progress::kCompute, parts - 1);
        if (parts == 0) progress.failed_item(core::Progress::kCompute, "CS " + m, "its .split file names no parts");
        for (uint32_t i = 0; i < parts; ++i) {
          const std::vector<uint8_t> code = read(dir / (m + ".part" + std::to_string(i) + ".dxil"));
          if (code.empty()) {
            logf("prebuild: %s lacks part %u", m.c_str(), i);
            ++failed;
            progress.failed_item(core::Progress::kCompute, "CS " + m + " part " + std::to_string(i), "its DXIL is missing");
            for (uint32_t k = i + 1; k < parts; ++k) {
              progress.failed_item(core::Progress::kCompute, "CS " + m + " part " + std::to_string(k), "not tried: an earlier part of it failed");
            }
            break;
          }
          if (!build(m + " part " + std::to_string(i), split_root, code)) {
            for (uint32_t k = i + 1; k < parts; ++k) {
              progress.failed_item(core::Progress::kCompute, "CS " + m + " part " + std::to_string(k), "not tried: an earlier part of it failed");
            }
            break;
          }
        }
        return true;
      }
      const std::vector<uint8_t> code = read(dir / (m + ".dxil"));
      if (code.empty()) {
        logf("prebuild: %s: no DXIL", m.c_str());
        progress.failed_item(core::Progress::kCompute, "CS " + m, "no DXIL (the program did not translate or compile: see failures.tsv)");
        return true;
      }
      if (!compute(code)) {  // a graphics program in the list: not a compute pipeline at all
        progress.drop(core::Progress::kCompute);
        return true;
      }
      build(m, root, code);
      return true;
    }
  };
  // Each item's place in the order the game asked for things (requests.txt, across kinds: the
  // shared compile slots go to the item asked for first); items not in it keep the list's order.
  const auto order_of = [&](size_t at) {
    const int64_t o = core::request_order("compute " + list[at]);
    return o == core::kUnrequested ? core::kUnrequested + static_cast<int64_t>(at) : o;
  };
  // The list in order; what waits for its program is taken again as programs are written.
  std::mutex waiting_lock;
  std::deque<size_t> waiting;
  const auto work = [&] {
    for (size_t at; (at = next.fetch_add(1)) < list.size();) {
      core::set_current_order(order_of(at));
      if (!handle(list[at])) {
        std::lock_guard g(waiting_lock);
        waiting.push_back(at);
      }
    }
    uint64_t seen = 0;
    for (;;) {
      size_t at;
      {
        std::lock_guard g(waiting_lock);
        if (waiting.empty()) return;
        at = waiting.front();
        waiting.pop_front();
      }
      core::set_current_order(order_of(at));
      if (handle(list[at])) continue;
      {
        std::lock_guard g(waiting_lock);
        waiting.push_back(at);
      }
      core::wait_program_change(seen);
    }
  };
  std::vector<std::thread> others;
  for (int k = 1; k < workers; ++k) others.emplace_back(work);
  work();
  for (std::thread& t : others) t.join();
  logf("prebuild: done, %d failed", failed.load());
  return failed.load();
}

namespace {

std::vector<uint8_t> read_whole(const std::filesystem::path& f) {
  std::ifstream in(f, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string fnv_hex(const std::vector<uint8_t>& bytes) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (const uint8_t b : bytes) h = (h ^ b) * 0x100000001B3ull;
  char text[17];
  std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(h));
  return text;
}

// A DXIL container's program kind (its DXIL part's program version, high half: 5 compute), from
// its header and that part's first words only; -1 when it is no container.
int container_program_kind(const std::filesystem::path& f) {
  std::ifstream in(f, std::ios::binary);
  uint32_t head[8] = {};
  if (!in.read(reinterpret_cast<char*>(head), sizeof head) || head[0] != 0x43425844) return -1;  // "DXBC"
  const uint32_t parts = head[7];
  std::vector<uint32_t> offsets(std::min<uint32_t>(parts, 64));
  if (!in.read(reinterpret_cast<char*>(offsets.data()), static_cast<std::streamsize>(offsets.size() * 4))) return -1;
  for (const uint32_t at : offsets) {
    uint32_t part[3] = {};  // fourcc, size, program version
    in.seekg(at);
    if (!in.read(reinterpret_cast<char*>(part), sizeof part)) return -1;
    if (part[0] == 0x4C495844) return static_cast<int>(part[2] >> 16);  // "DXIL"
  }
  return -1;
}

}  // namespace

void note_compute_title_root(const void* title_root, const std::string& marker) {
  const RootSignatureDesc* d = root_signature_desc(title_root);
  TitleProcess* p = process();
  if (!d || !p || p->cache_dir().empty()) return;
  const std::vector<uint8_t> blob = serialize_root_signature(*d);
  const std::string hash = fnv_hex(blob);
  if (!marker.empty()) {
    // The pairs the title dispatches (pairs.txt, each once over all runs): a prebuild makes a
    // program with these, not with every title root signature its registers fit (24ea80d5:
    // 4-6 minutes of the driver's for each of 25).
    static std::mutex pair_lock;
    static std::set<std::string> pairs;
    static bool pairs_read = false;
    const std::filesystem::path file = p->cache_dir() / "d3d12" / "title-roots" / "pairs.txt";
    std::lock_guard g(pair_lock);
    if (!pairs_read) {
      pairs_read = true;
      std::ifstream in(file);
      for (std::string l; std::getline(in, l);) pairs.insert(l);
    }
    const std::string pair = marker + " " + hash;
    if (pairs.insert(pair).second) {
      std::error_code ec;
      std::filesystem::create_directories(file.parent_path(), ec);
      std::ofstream(file, std::ios::app) << pair << '\n';
    }
  }
  static std::mutex lock;
  static std::set<std::string> listed;
  static bool read = false;
  const std::filesystem::path dir = p->cache_dir() / "d3d12" / "title-roots";
  std::lock_guard g(lock);
  if (!read) {
    read = true;
    std::ifstream in(dir / "compute.txt");
    for (std::string h; in >> h;) listed.insert(h);
  }
  if (!listed.insert(hash).second) return;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::ofstream(dir / (hash + ".rs"), std::ios::binary).write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
  std::ofstream(dir / "compute.txt", std::ios::app) << hash << '\n';
  logf("gpu: a title root signature for lifted compute kept for prebuilds (%s, %zu parameters)", hash.c_str(), d->parameters.size());
}

int prebuild_lifted_compute(const std::wstring& cache_w, const std::string& only, bool used_only) {
  if (!present::host_gpu()) {
    logf("prebuild: no host GPU");
    return 1;
  }
  set_pipeline_cache_dir(cache_w);
  const std::filesystem::path cache(cache_w), lifted = cache / "shaders" / "lifted", roots = cache / "d3d12" / "title-roots";
  std::vector<std::pair<std::string, RootSignatureDesc>> titles;
  {
    std::ifstream in(roots / "compute.txt");
    for (std::string h; in >> h;) {
      const std::vector<uint8_t> b = read_whole(roots / (h + ".rs"));
      RootSignatureDesc d;
      if (!b.empty() && parse_root_signature(b.data(), b.size(), d)) titles.emplace_back(h, std::move(d));
    }
  }
  if (titles.empty()) {
    logf("prebuild: lifted: no title root signatures recorded yet (a lifted game run keeps them in %s)", roots.string().c_str());
    return 0;
  }
  // The programs: one, or those runs dispatched first, then every other lifted compute program
  // (not with used_only).
  std::vector<std::string> list;
  std::error_code ec;
  if (!only.empty()) {
    list.push_back(only);
  } else {
    std::set<std::string> seen;
    std::ifstream used(cache / "d3d12" / "used.txt");
    for (std::string l; std::getline(used, l);) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (l.rfind("compute ", 0) != 0) continue;
      const std::string m = l.substr(8);
      if (std::filesystem::exists(lifted / (m + ".dxil"), ec) && seen.insert(m).second) list.push_back(m);
    }
    std::vector<std::pair<uintmax_t, std::string>> rest;
    for (const auto& e : std::filesystem::directory_iterator(lifted, ec)) {
      if (used_only) break;
      if (e.path().extension() != ".dxil") continue;
      std::string m = e.path().stem().string();
      if (seen.count(m) || container_program_kind(e.path()) != 5) continue;
      rest.emplace_back(e.file_size(ec), std::move(m));
    }
    std::sort(rest.begin(), rest.end());
    for (auto& r : rest) list.push_back(std::move(r.second));
  }
  std::set<std::string> skip;
  for (const std::string& s : skip_list(cache)) {
    if (s.rfind("lifted ", 0) == 0) skip.insert(s.substr(7));
  }
  // The title root signatures each program was dispatched with (pairs.txt); a program with none
  // recorded (never dispatched yet) is made with every one its registers fit.
  std::map<std::string, std::set<std::string>> paired;
  {
    std::ifstream in(roots / "pairs.txt");
    for (std::string m, h; in >> m >> h;) paired[m].insert(h);
  }
  logf("prebuild: lifted: %zu compute programs, %zu title root signatures, %zu programs with the ones they were dispatched with, %zu on the skip list",
       list.size(), titles.size(), paired.size(), skip.size());
  core::Progress& progress = core::Progress::get();
  progress.set_total(core::Progress::kCompute, list.size() * titles.size());
  std::atomic<int> failed{0};
  const auto handle = [&](const std::string& m) {
    if (skip.count(m)) {
      for (size_t k = 0; k < titles.size(); ++k) {
        progress.failed_item(core::Progress::kCompute, "lifted CS " + m, "not tried: a compile crashed or ran out of memory on it before (prebuild-skip.txt)");
      }
      return;
    }
    const std::vector<uint8_t> code = read_whole(lifted / (m + ".dxil"));
    const std::vector<uint8_t> own_blob = read_whole(lifted / (m + ".rs"));
    RootSignatureDesc own;
    if (code.empty() || own_blob.empty() || !parse_root_signature(own_blob.data(), own_blob.size(), own)) {
      for (size_t k = 0; k < titles.size(); ++k) progress.failed_item(core::Progress::kCompute, "lifted CS " + m, "no lifted DXIL or no root signature of its own");
      ++failed;
      return;
    }
    mark_structures(own, code, m);  // as load_lifted_root marks them: the same host root signature
    const auto pairs = paired.find(m);
    for (const auto& [hash, title] : titles) {
      if (pairs != paired.end() && !pairs->second.count(hash)) {  // never dispatched with it
        progress.drop(core::Progress::kCompute);
        continue;
      }
      const LiftedRoot* r = lifted_root_signature_of(&title, {own});
      if (!r || !r->root) {  // its registers do not fit this title root signature: never made with it
        progress.drop(core::Progress::kCompute);
        continue;
      }
      D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
      d.pRootSignature = r->root;
      d.CS = {code.data(), code.size()};
      const std::string what = "lifted " + m + " with " + hash;
      logf("prebuild: building %s", what.c_str());  // the supervisor's suspect if the compiler crashes
      const ULONGLONG t0 = GetTickCount64();
      const uint64_t item = progress.begin(core::Progress::kCompute, "lifted CS " + m.substr(0, 16), code.size());
      ID3D12PipelineState* pso = cached_compute_pipeline(d, r->blob);
      const PipelineResult res = last_pipeline_result();
      progress.end(item, !pso ? core::Progress::kFailed : res.outcome == PipelineOutcome::kBuiltBefore ? core::Progress::kBuiltBefore : core::Progress::kCompiled,
                   pipeline_result_text(res));
      logf("prebuild: %s: %s in %.1f s", what.c_str(), pso ? (res.outcome == PipelineOutcome::kBuiltBefore ? "in the library" : "built") : "FAILED",
           (GetTickCount64() - t0) / 1000.0);
      if (!pso) {
        ++failed;
        continue;
      }
      if (res.outcome != PipelineOutcome::kBuiltBefore) save_pipeline_cache();
      pso->Release();
    }
  };
  const int workers = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
  set_compile_slots(workers);
  progress.set_workers(workers);
  std::atomic<size_t> next{0};
  const auto work = [&] {
    for (size_t at; (at = next.fetch_add(1)) < list.size();) handle(list[at]);
  };
  std::vector<std::thread> others;
  for (int k = 1; k < workers; ++k) others.emplace_back(work);
  work();
  for (std::thread& t : others) t.join();
  save_pipeline_cache();
  logf("prebuild: lifted: done, %d failed", failed.load());
  return failed.load();
}

namespace {

// A recipe as bytes: a version word, flags (1 mesh, 2 rect list), the three markers, the
// description (pointers zeroed), then each input element (name, index, format, slot, offset,
// class, step rate). Records in the file are a length word, then these bytes.
constexpr uint32_t kRecipeVersion = 1;

std::string recipe_bytes(const GraphicsRecipe& r) {
  std::string out;
  const auto put = [&](const void* p, size_t n) { out.append(static_cast<const char*>(p), n); };
  const auto u32 = [&](uint32_t v) { put(&v, sizeof v); };
  const auto str = [&](const std::string& s) {
    u32(static_cast<uint32_t>(s.size()));
    out += s;
  };
  u32(kRecipeVersion);
  const uint8_t flags = (r.mesh ? 1 : 0) | (r.rect_list ? 2 : 0);
  put(&flags, 1);
  str(r.vs);
  str(r.ps);
  str(r.ms);
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
  std::memcpy(&d, &r.states, sizeof d);
  d.pRootSignature = nullptr;
  d.VS = d.PS = d.DS = d.HS = d.GS = {};
  d.StreamOutput = {};
  d.InputLayout = {};
  d.CachedPSO = {};
  put(&d, sizeof d);
  u32(static_cast<uint32_t>(r.elements.size()));
  for (size_t k = 0; k < r.elements.size(); ++k) {
    const D3D12_INPUT_ELEMENT_DESC& e = r.elements[k];
    str(k < r.names.size() ? r.names[k] : std::string());
    for (const uint32_t v : {e.SemanticIndex, static_cast<uint32_t>(e.Format), e.InputSlot, e.AlignedByteOffset,
                             static_cast<uint32_t>(e.InputSlotClass), e.InstanceDataStepRate}) {
      u32(v);
    }
  }
  return out;
}

bool recipe_from(std::string_view b, GraphicsRecipe& r) {
  size_t at = 0;
  const auto get = [&](void* to, size_t n) {
    if (b.size() - at < n) return false;
    std::memcpy(to, b.data() + at, n);
    at += n;
    return true;
  };
  const auto u32 = [&](uint32_t& v) { return get(&v, sizeof v); };
  const auto str = [&](std::string& s) {
    uint32_t n = 0;
    if (!u32(n) || n > 4096 || b.size() - at < n) return false;
    s.assign(b.data() + at, n);
    at += n;
    return true;
  };
  uint32_t version = 0, count = 0;
  uint8_t flags = 0;
  if (!u32(version) || version != kRecipeVersion || !get(&flags, 1) || !str(r.vs) || !str(r.ps) || !str(r.ms)) return false;
  if (!get(&r.states, sizeof r.states) || !u32(count) || count > 64) return false;
  r.mesh = (flags & 1) != 0;
  r.rect_list = (flags & 2) != 0;
  r.elements.assign(count, {});
  r.names.assign(count, {});
  for (uint32_t k = 0; k < count; ++k) {
    D3D12_INPUT_ELEMENT_DESC& e = r.elements[k];
    uint32_t v[6];
    if (!str(r.names[k])) return false;
    for (uint32_t& x : v) {
      if (!u32(x)) return false;
    }
    e.SemanticIndex = v[0];
    e.Format = static_cast<DXGI_FORMAT>(v[1]);
    e.InputSlot = v[2];
    e.AlignedByteOffset = v[3];
    e.InputSlotClass = static_cast<D3D12_INPUT_CLASSIFICATION>(v[4]);
    e.InstanceDataStepRate = v[5];
  }
  for (size_t k = 0; k < count; ++k) r.elements[k].SemanticName = r.names[k].c_str();
  return at == b.size();
}

// Each record of the file, as bytes.
std::vector<std::string> recipe_records(const std::filesystem::path& file) {
  std::vector<std::string> out;
  std::ifstream in(file, std::ios::binary);
  for (uint32_t n = 0; in.read(reinterpret_cast<char*>(&n), sizeof n);) {
    if (n > (1u << 16)) break;
    std::string rec(n, '\0');
    if (!in.read(rec.data(), n)) break;
    out.push_back(std::move(rec));
  }
  return out;
}

}  // namespace

void note_graphics_recipe(const GraphicsRecipe& r) {
  TitleProcess* p = process();
  if (!p || p->cache_dir().empty()) return;
  static std::mutex lock;
  static std::set<std::string> known;
  static bool read = false;
  const std::filesystem::path file = p->cache_dir() / "d3d12" / "graphics-recipes.bin";
  const std::string rec = recipe_bytes(r);
  note_used("pipeline " + graphics_recipe_name(r));
  {
    std::lock_guard g(lock);
    if (!read) {  // each pipeline once in the file, over all runs
      read = true;
      for (std::string& x : recipe_records(file)) known.insert(std::move(x));
    }
    if (!known.insert(rec).second) return;
    append_graphics_recipe(file, r);
  }
  note_request("pipeline " + graphics_recipe_name(r));
}

std::string graphics_recipe_name(const GraphicsRecipe& r) {
  return (r.mesh ? "mesh " + r.ms.substr(0, 16) : "graphics " + r.vs.substr(0, 16)) + " / " +
         (r.ps.empty() ? std::string("-") : r.ps.substr(0, 16));
}

void note_used(const std::string& key) {
  TitleProcess* p = process();
  if (key.empty() || !p || p->cache_dir().empty()) return;
  static std::mutex lock;
  static std::set<std::string> noted;
  static std::ofstream out;
  std::lock_guard g(lock);
  if (!noted.insert(key).second) return;
  if (!out.is_open()) {  // this run's list, started anew
    const std::filesystem::path file = p->cache_dir() / "d3d12" / "used.txt";
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    out.open(file, std::ios::trunc);
  }
  out << key << '\n' << std::flush;
}

void note_request(const std::string& key) {
  TitleProcess* p = process();
  if (key.empty() || !p || p->cache_dir().empty()) return;
  static std::mutex lock;
  static std::set<std::string> noted;
  static bool read = false;
  const std::filesystem::path file = p->cache_dir() / "d3d12" / "requests.txt";
  std::lock_guard g(lock);
  if (!read) {  // each request once in the file, over all runs
    read = true;
    std::ifstream in(file);
    for (std::string l; std::getline(in, l);) noted.insert(l);
  }
  if (!noted.insert(key).second) return;
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  std::ofstream(file, std::ios::app) << key << '\n';
}

void append_graphics_recipe(const std::filesystem::path& file, const GraphicsRecipe& r) {
  const std::string rec = recipe_bytes(r);
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  std::ofstream out(file, std::ios::binary | std::ios::app);
  const uint32_t n = static_cast<uint32_t>(rec.size());
  out.write(reinterpret_cast<const char*>(&n), sizeof n);
  out.write(rec.data(), static_cast<std::streamsize>(rec.size()));
}

std::vector<GraphicsRecipe> read_graphics_recipes(const std::filesystem::path& file) {
  std::vector<GraphicsRecipe> out;
  for (const std::string& rec : recipe_records(file)) {
    GraphicsRecipe r;
    if (recipe_from(rec, r)) out.push_back(std::move(r));
  }
  return out;
}

void legal_blend(D3D12_BLEND_DESC& b, UINT& targets, DXGI_FORMAT (&formats)[8]) {
  const auto dual = [](D3D12_BLEND f) { return f >= D3D12_BLEND_SRC1_COLOR && f <= D3D12_BLEND_INV_SRC1_ALPHA; };
  const auto uses_dual = [&](const D3D12_RENDER_TARGET_BLEND_DESC& t) {
    return dual(t.SrcBlend) || dual(t.DestBlend) || dual(t.SrcBlendAlpha) || dual(t.DestBlendAlpha);
  };
  const auto plain = [](D3D12_RENDER_TARGET_BLEND_DESC& t) {
    t.SrcBlend = t.SrcBlendAlpha = D3D12_BLEND_ONE;
    t.DestBlend = t.DestBlendAlpha = D3D12_BLEND_ZERO;
    t.BlendOp = t.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  };
  // SRC1_COLOR, INV_SRC1_COLOR, SRC1_ALPHA, INV_SRC1_ALPHA (16-19) as SRC_COLOR ... INV_SRC_ALPHA (3-6).
  const auto own_source = [&](D3D12_RENDER_TARGET_BLEND_DESC& t) {
    for (D3D12_BLEND* f : {&t.SrcBlend, &t.DestBlend, &t.SrcBlendAlpha, &t.DestBlendAlpha}) {
      if (dual(*f)) *f = static_cast<D3D12_BLEND>(*f - (D3D12_BLEND_SRC1_COLOR - D3D12_BLEND_SRC_COLOR));
    }
  };
  if (!b.IndependentBlendEnable) {  // target 0's state for every target
    for (int k = 1; k < 8; ++k) b.RenderTarget[k] = b.RenderTarget[0];
    b.IndependentBlendEnable = TRUE;
  }
  // An integer target does not blend: the hardware writes its values as they are, whatever the
  // blend state says (the console's titles leave blending on for them), while D3D12 refuses a
  // pipeline that blends into one (E_INVALIDARG, debug message 676).
  const auto integer = [](DXGI_FORMAT f) {
    switch (f) {
      case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_UINT:
      case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
      case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R10G10B10A2_UINT:
      case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_UINT:
      case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_UINT:
      case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_UINT:
      case DXGI_FORMAT_R8_SINT:
        return true;
      default:
        return false;
    }
  };
  for (int k = 0; k < 8; ++k) {
    D3D12_RENDER_TARGET_BLEND_DESC& t = b.RenderTarget[k];
    if (t.BlendEnable && static_cast<UINT>(k) < targets && integer(formats[k])) {
      t.BlendEnable = FALSE;
      plain(t);
    }
    if (!t.BlendEnable && uses_dual(t)) plain(t);
    if (k > 0 && t.BlendEnable) own_source(t);
  }
  if (!(b.RenderTarget[0].BlendEnable && uses_dual(b.RenderTarget[0]))) return;
  // Targets past the bound ones draw nothing, yet D3D12 refuses dual source when they blend.
  for (UINT k = std::max<UINT>(targets, 1); k < 8; ++k) {
    b.RenderTarget[k].BlendEnable = FALSE;
    plain(b.RenderTarget[k]);
  }
  if (targets <= 1) return;
  bool others_written = false;
  for (UINT k = 1; k < targets && k < 8; ++k) others_written = others_written || (formats[k] != DXGI_FORMAT_UNKNOWN && b.RenderTarget[k].RenderTargetWriteMask);
  if (!others_written) {
    for (UINT k = 1; k < 8; ++k) {
      formats[k] = DXGI_FORMAT_UNKNOWN;
      b.RenderTarget[k].BlendEnable = FALSE;
      plain(b.RenderTarget[k]);
    }
    targets = 1;
    return;
  }
  own_source(b.RenderTarget[0]);
  for (int k = 1; k < 8; ++k) {
    if (b.RenderTarget[k].BlendEnable) own_source(b.RenderTarget[k]);
  }
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("gpu: dual-source blending on target 0 with %u targets written: blended with the source's own factors (D3D12 takes one target with it)", targets);
  }
}

ID3D12PipelineState* make_host_graphics_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, const char* what) {
  // The root signature and the pipeline on one device: a reattach waits (its forgets release
  // the root signature); while one is under way nothing is made (nor refused).
  present::GpuUse use;
  if (!use.ok()) return nullptr;
  present::HostGpu* gpu = present::host_gpu();
  ID3D12RootSignature* root = translated_graphics_root_signature();
  if (!gpu || !root) return nullptr;
  desc.pRootSignature = root;
  legal_blend(desc.BlendState, desc.NumRenderTargets, desc.RTVFormats);
  HRESULT hr = E_FAIL;
  ID3D12PipelineState* pso = cached_graphics_pipeline(desc, &hr);  // from the library, or compiled
  if (pso) hr = S_OK;
  if (!pso && library_only()) return nullptr;  // not in the library: made elsewhere, not refused
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: host pipeline for %s: %s (0x%08lx)", what, SUCCEEDED(hr) ? "made" : "refused", static_cast<unsigned long>(hr));
  }
  return SUCCEEDED(hr) ? pso : nullptr;
}

namespace {

// Each lifted pipeline's host root signature (lifted_pipeline_root), for bind_lifted.
std::shared_mutex g_roots_lock;
std::unordered_map<const ID3D12PipelineState*, const LiftedRoot*> g_roots;

}  // namespace

bool load_lifted_root(const std::string& marker, RootSignatureDesc& out) {
  TitleProcess* p = process();
  if (marker.empty() || !p || p->cache_dir().empty()) return false;
  std::ifstream in(p->cache_dir() / "shaders" / "lifted" / (marker + ".rs"), std::ios::binary);
  if (!in) return false;
  const std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (!parse_root_signature(b.data(), b.size(), out)) return false;
  // Its structures marked by its own DXIL (no DXIL: no pipeline is made of it anyway).
  std::ifstream code(p->cache_dir() / "shaders" / "lifted" / (marker + ".dxil"), std::ios::binary);
  if (code) mark_structures(out, std::vector<uint8_t>((std::istreambuf_iterator<char>(code)), std::istreambuf_iterator<char>()), marker);
  return true;
}

ID3D12RootSignature* lifted_pipeline_root(const void* title_root, const std::vector<std::string>& markers, std::vector<uint8_t>& blob,
                                          const LiftedRoot** used) {
  *used = nullptr;
  std::vector<RootSignatureDesc> programs;
  bool all = true;
  for (const std::string& m : markers) {
    if (m.empty()) continue;
    RootSignatureDesc d;
    if (!load_lifted_root(m, d)) {
      all = false;
      static std::mutex lock;
      static std::set<std::string> told;
      std::lock_guard g(lock);
      if (told.size() < 32 && told.insert(m).second) {
        logf("gpu: lifted program %s has no root signature of its own (am-shaders install-rs): the title's is used", m.c_str());
      }
      break;
    }
    programs.push_back(std::move(d));
  }
  if (all && !programs.empty()) {
    if (const LiftedRoot* r = lifted_root_signature(title_root, programs)) {
      blob = r->blob;
      *used = r;
      return r->root;
    }
  }
  return host_root_signature(title_root, &blob);
}

void note_pipeline_root(const ID3D12PipelineState* pso, const LiftedRoot* root) {
  if (!pso) return;
  std::unique_lock g(g_roots_lock);
  if (root) g_roots[pso] = root;
  else g_roots.erase(pso);
}

const LiftedRoot* pipeline_root(const ID3D12PipelineState* pso) {
  std::shared_lock g(g_roots_lock);
  const auto it = g_roots.find(pso);
  return it == g_roots.end() ? nullptr : it->second;
}

ID3D12PipelineState* make_lifted_graphics_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, const void* root_signature,
                                                   const std::vector<std::string>& markers, const char* what) {
  present::GpuUse use;  // the root signature and the pipeline on one device (as above)
  if (!use.ok()) return nullptr;
  std::vector<uint8_t> blob;
  const LiftedRoot* lifted = nullptr;
  ID3D12RootSignature* root = lifted_pipeline_root(root_signature, markers, blob, &lifted);
  if (!root) return nullptr;
  desc.pRootSignature = root;
  legal_blend(desc.BlendState, desc.NumRenderTargets, desc.RTVFormats);
  HRESULT hr = E_FAIL;
  ID3D12PipelineState* pso = cached_graphics_pipeline(desc, &hr, blob);  // from the library, or compiled
  if (pso) hr = S_OK;
  if (!pso && library_only()) return nullptr;  // not in the library: made elsewhere, not refused
  ++(pso ? g_lifted_graphics_made : g_lifted_graphics_refused);
  note_pipeline_root(pso, lifted);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < (SUCCEEDED(hr) ? 16 : 64)) {
    logf("gpu: lifted pipeline for %s: %s (0x%08lx)%s%s", what, SUCCEEDED(hr) ? "made" : "refused", static_cast<unsigned long>(hr),
         SUCCEEDED(hr) ? "" : ": ", SUCCEEDED(hr) ? "" : pipeline_result_text(last_pipeline_result()).c_str());
  }
  return SUCCEEDED(hr) ? pso : nullptr;
}

}  // namespace am::rt::d3d12x

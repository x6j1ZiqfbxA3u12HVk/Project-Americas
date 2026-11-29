// Host pipelines from the console's: shaders compiled ahead of time (am-shaders precompile,
// <cache>\shaders\dxil\rt\<marker>.dxil, looked up by the 24-byte marker each console program
// starts with), state from the title's description, and the root signature every translated
// graphics program shares.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/pipeline_cache.h"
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
  if (marker.empty() || !p || p->cache_dir().empty()) return;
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
  // Programs a prebuild was ended on (the caller's memory cap): skipped.
  std::set<std::string> skip;
  {
    std::ifstream in(std::filesystem::path(cache) / "d3d12" / "prebuild-skip.txt");
    for (std::string m; in >> m;) skip.insert(m);
  }
  logf("prebuild: %zu programs (%zu on the skip list)", list.size(), skip.size());
  std::atomic<int> failed{0};
  const auto build = [&](const std::string& what, ID3D12RootSignature* rs, const std::vector<uint8_t>& code) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rs;
    d.CS = {code.data(), code.size()};
    const ULONGLONG t0 = GetTickCount64();
    logf("prebuild: building %s", what.c_str());  // the program a cap ended the prebuild on
    ID3D12PipelineState* pso = cached_compute_pipeline(d);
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
  // Half the processor's threads at a time (no game runs beside a prebuild; a program over 1 MiB
  // of DXIL still compiles alone), in list order.
  const int workers = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 8);
  set_compile_slots(workers);
  logf("prebuild: %d at a time", workers);
  std::atomic<size_t> next{0};
  const auto work = [&] {
    for (size_t at; (at = next.fetch_add(1)) < list.size();) {
      const std::string& m = list[at];
      if (skip.count(m)) continue;
      // A program installed in parts: each part, as make_host_split makes them.
      if (std::ifstream desc(dir / (m + ".split")); desc) {
        std::string word;
        uint32_t parts = 0;
        while (desc >> word) {
          if (word == "parts") desc >> parts;
        }
        for (uint32_t i = 0; i < parts; ++i) {
          const std::vector<uint8_t> code = read(dir / (m + ".part" + std::to_string(i) + ".dxil"));
          if (code.empty()) {
            logf("prebuild: %s lacks part %u", m.c_str(), i);
            ++failed;
            break;
          }
          if (!build(m + " part " + std::to_string(i), split_root, code)) break;
        }
        continue;
      }
      const std::vector<uint8_t> code = read(dir / (m + ".dxil"));
      if (code.empty()) {
        logf("prebuild: %s: no DXIL", m.c_str());
        continue;
      }
      if (!compute(code)) continue;  // a graphics program
      build(m, root, code);
    }
  };
  std::vector<std::thread> others;
  for (int k = 1; k < workers; ++k) others.emplace_back(work);
  work();
  for (std::thread& t : others) t.join();
  logf("prebuild: done, %d failed", failed.load());
  return failed.load();
}

ID3D12PipelineState* make_host_graphics_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, const char* what) {
  present::HostGpu* gpu = present::host_gpu();
  ID3D12RootSignature* root = translated_graphics_root_signature();
  if (!gpu || !root) return nullptr;
  desc.pRootSignature = root;
  HRESULT hr = E_FAIL;
  ID3D12PipelineState* pso = cached_graphics_pipeline(desc, &hr);  // from the library, or compiled
  if (pso) hr = S_OK;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: host pipeline for %s: %s (0x%08lx)", what, SUCCEEDED(hr) ? "made" : "refused", static_cast<unsigned long>(hr));
  }
  return SUCCEEDED(hr) ? pso : nullptr;
}

}  // namespace am::rt::d3d12x

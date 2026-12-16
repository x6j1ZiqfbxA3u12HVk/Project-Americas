// The lifted graphics and mesh pipelines runs made, kept as recipes and made again at the next
// start before the title runs (host.h, build_recorded_pipelines; user, 2026-12-16: after a
// re-lift the first run compiled pipelines for its whole five minutes, its draws skipped).
//
// <cache>\d3d12\pipeline-recipes.txt, a line a pipeline, tab separated: its key (what names it:
// kind, states, input layout, the programs' bytes, title root signature and markers, hashed), the
// kind (graphics, mesh), the title root signature's hash (title-roots\<hash>.rs), the markers the
// host root signature is merged from, where each program comes from (graphics: VS, PS, GS; mesh:
// MS, PS; "-" none, a name in shaders\lifted: a lifted program or pair, "gs0" / "gs1": the geometry
// shader made of the vertex and pixel programs, without or with a rect list's corner), the states
// (the description with its pointers cleared, hex) and the input layout. By name, not by bytes: a
// re-lift's programs make the same pipeline again, under the name the title's request then finds.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "core/compile_state.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/d3d12x/root_signature.h"
#include "runtime/log.h"
#include "runtime/process.h"

namespace am::rt::d3d12x {
namespace {

namespace fs = std::filesystem;

std::vector<uint8_t> read_whole(const fs::path& f) {
  std::ifstream in(f, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

uint64_t fnv(uint64_t h, const void* data, size_t n) {
  const auto* b = static_cast<const uint8_t*>(data);
  for (size_t k = 0; k < n; ++k) h = (h ^ b[k]) * 0x100000001B3ull;
  return h;
}
uint64_t fnv(uint64_t h, const std::string& s) { return fnv(h, s.data(), s.size() + 1); }

std::string hex16(uint64_t h) {
  char text[17];
  std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(h));
  return text;
}

std::string to_hex(const void* data, size_t n) {
  static const char* const kHex = "0123456789abcdef";
  const auto* b = static_cast<const uint8_t*>(data);
  std::string h;
  h.reserve(n * 2);
  for (size_t k = 0; k < n; ++k) {
    h += kHex[b[k] >> 4];
    h += kHex[b[k] & 15];
  }
  return h;
}

bool from_hex(const std::string& h, void* out, size_t n) {
  if (h.size() != n * 2) return false;
  auto* b = static_cast<uint8_t*>(out);
  const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
  for (size_t k = 0; k < n; ++k) {
    const int hi = digit(h[2 * k]), lo = digit(h[2 * k + 1]);
    if (hi < 0 || lo < 0) return false;
    b[k] = static_cast<uint8_t>(hi << 4 | lo);
  }
  return true;
}

std::vector<std::string> split(const std::string& s, char by) {
  std::vector<std::string> out;
  std::string part;
  std::istringstream in(s);
  while (std::getline(in, part, by)) out.push_back(part);
  if (!s.empty() && s.back() == by) out.emplace_back();
  return out;
}

std::string join(const std::vector<std::string>& v, char by) {
  std::string s;
  for (size_t k = 0; k < v.size(); ++k) s += (k ? std::string(1, by) : std::string()) + v[k];
  return s;
}

// The description's states with every pointer cleared; false where it has what a recipe does not
// keep (stream output, hull and domain programs).
bool states_of(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, D3D12_GRAPHICS_PIPELINE_STATE_DESC& z) {
  if (d.StreamOutput.NumEntries || d.DS.BytecodeLength || d.HS.BytecodeLength) return false;
  std::memset(&z, 0, sizeof z);
  z.BlendState = d.BlendState;
  z.SampleMask = d.SampleMask;
  z.RasterizerState = d.RasterizerState;
  z.DepthStencilState = d.DepthStencilState;
  z.IBStripCutValue = d.IBStripCutValue;
  z.PrimitiveTopologyType = d.PrimitiveTopologyType;
  z.NumRenderTargets = d.NumRenderTargets;
  std::copy(std::begin(d.RTVFormats), std::end(d.RTVFormats), z.RTVFormats);
  z.DSVFormat = d.DSVFormat;
  z.SampleDesc = d.SampleDesc;
  z.NodeMask = d.NodeMask;
  z.Flags = d.Flags;
  return true;
}

std::string layout_of(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
  std::string layout;
  for (UINT k = 0; k < d.InputLayout.NumElements; ++k) {
    const D3D12_INPUT_ELEMENT_DESC& e = d.InputLayout.pInputElementDescs[k];
    layout += (e.SemanticName ? e.SemanticName : "") + std::string("/") + std::to_string(e.SemanticIndex) + "/" + std::to_string(e.Format) + "/" +
              std::to_string(e.InputSlot) + "/" + std::to_string(e.AlignedByteOffset) + "/" + std::to_string(e.InputSlotClass) + "/" +
              std::to_string(e.InstanceDataStepRate) + ";";
  }
  return layout;
}

std::vector<uint8_t> bytes_of(const D3D12_SHADER_BYTECODE& b) {
  const auto* q = static_cast<const uint8_t*>(b.pShaderBytecode);
  return q ? std::vector<uint8_t>(q, q + b.BytecodeLength) : std::vector<uint8_t>{};
}

// A pipeline waiting for its recipe to be written (on the writer's thread: finding where each
// program came from reads files, which the drawing threads that make pipelines must not wait on).
struct Pending {
  std::string key, kind;
  std::vector<std::string> markers;
  std::vector<std::vector<uint8_t>> programs;  // graphics: VS, PS, GS; mesh: MS, PS
  D3D12_GRAPHICS_PIPELINE_STATE_DESC states{};
  std::string layout;
  std::vector<uint8_t> title;  // the title root signature, serialized
};

struct Recorder {
  std::mutex lock;
  std::condition_variable wake;
  std::deque<Pending> queue;
  std::unordered_set<std::string> keys;  // recorded (the file's and this run's)
  bool started = false;
  fs::path cache;
};

Recorder& recorder() {
  static Recorder* const r = new Recorder;
  return *r;
}

// Where a program's bytes come from: "-" none, a name in shaders\lifted (a lifted program or a
// pair), "gs0" / "gs1" the geometry shader of the vertex and pixel programs; "" not known.
std::string source_of(const std::vector<uint8_t>& bytes, const std::vector<std::string>& names, const fs::path& lifted,
                      const std::vector<uint8_t>* vs, const std::vector<uint8_t>* ps) {
  if (bytes.empty()) return "-";
  for (const std::string& n : names) {
    if (!n.empty() && read_whole(lifted / (n + ".dxil")) == bytes) return n;
  }
  if (vs && ps) {
    for (const bool rect : {false, true}) {
      bool failed = false;
      if (stage_geometry_shader(*vs, *ps, rect, failed) == bytes && !failed) return rect ? "gs1" : "gs0";
    }
  }
  return {};
}

void write(const Pending& p, const fs::path& cache) {
  const fs::path lifted = cache / "shaders" / "lifted";
  std::vector<std::string> names = p.markers;
  if (p.markers.size() >= 2) names.push_back(p.markers[0] + "." + p.markers[1]);  // a mesh pair's lift
  std::vector<std::string> sources;
  const bool graphics = p.kind == "graphics";
  for (size_t k = 0; k < p.programs.size(); ++k) {
    const bool gs = graphics && k == 2;
    std::string s = source_of(p.programs[k], names, lifted, gs ? &p.programs[0] : nullptr, gs ? &p.programs[1] : nullptr);
    if (s.empty()) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 8) logf("gpu: a %s pipeline's program %zu comes from no file a recipe can name: not kept for the next start", p.kind.c_str(), k);
      return;
    }
    sources.push_back(std::move(s));
  }
  const std::string title_hash = hex16(fnv(0xCBF29CE484222325ull, p.title.data(), p.title.size()));
  const fs::path roots = cache / "d3d12" / "title-roots";
  std::error_code ec;
  fs::create_directories(roots, ec);
  if (!fs::exists(roots / (title_hash + ".rs"), ec)) {
    std::ofstream(roots / (title_hash + ".rs"), std::ios::binary).write(reinterpret_cast<const char*>(p.title.data()), static_cast<std::streamsize>(p.title.size()));
  }
  std::ofstream out(cache / "d3d12" / "pipeline-recipes.txt", std::ios::app);
  out << p.key << '\t' << p.kind << '\t' << title_hash << '\t' << join(p.markers, ',') << '\t' << join(sources, ',') << '\t'
      << to_hex(&p.states, sizeof p.states) << '\t' << p.layout << '\n';
}

void writer() {
  Recorder& r = recorder();
  for (;;) {
    Pending p;
    {
      std::unique_lock g(r.lock);
      r.wake.wait(g, [&] { return !r.queue.empty(); });
      p = std::move(r.queue.front());
      r.queue.pop_front();
    }
    write(p, r.cache);
  }
}

void record(Pending&& p) {
  Recorder& r = recorder();
  std::lock_guard g(r.lock);
  if (!r.started) {
    TitleProcess* proc = process();
    if (!proc || proc->cache_dir().empty()) return;
    r.cache = proc->cache_dir();
    std::ifstream in(r.cache / "d3d12" / "pipeline-recipes.txt");
    for (std::string line; std::getline(in, line);) r.keys.insert(line.substr(0, line.find('\t')));
    std::thread(writer).detach();
    r.started = true;
  }
  if (!r.keys.insert(p.key).second) return;
  r.queue.push_back(std::move(p));
  r.wake.notify_one();
}

// What names a pipeline (as the library's name does, with the title root signature and markers).
std::string key_of(const std::string& kind, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states, const std::string& layout,
                   const std::vector<std::vector<uint8_t>>& programs, const std::vector<uint8_t>& title, const std::vector<std::string>& markers) {
  uint64_t h = fnv(0xCBF29CE484222325ull, kind);
  h = fnv(h, canonical_states(states));
  h = fnv(h, layout);
  for (const auto& b : programs) {
    h = fnv(h, b.data(), b.size());
    h = fnv(h, "|", 1);
  }
  h = fnv(h, title.data(), title.size());
  for (const std::string& m : markers) h = fnv(h, m);
  return hex16(h);
}

}  // namespace

void note_graphics_recipe(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, const RootSignatureDesc* title, const std::vector<std::string>& markers) {
  if (!title) return;
  Pending p;
  if (!states_of(desc, p.states)) return;
  p.kind = "graphics";
  p.markers = markers;
  p.programs = {bytes_of(desc.VS), bytes_of(desc.PS), bytes_of(desc.GS)};
  p.layout = layout_of(desc);
  p.title = serialize_root_signature(*title);
  p.key = key_of(p.kind, p.states, p.layout, p.programs, p.title, p.markers);
  record(std::move(p));
}

void note_mesh_recipe(const std::vector<uint8_t>& ms, const std::vector<uint8_t>& ps, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states,
                      const RootSignatureDesc* title, const std::vector<std::string>& markers) {
  if (!title) return;
  Pending p;
  if (!states_of(states, p.states)) return;
  p.kind = "mesh";
  p.markers = markers;
  p.programs = {ms, ps};
  p.title = serialize_root_signature(*title);
  p.key = key_of(p.kind, p.states, p.layout, p.programs, p.title, p.markers);
  record(std::move(p));
}

void build_recorded_pipelines() {
  TitleProcess* proc = process();
  if (!proc || proc->cache_dir().empty()) return;
  const fs::path cache = proc->cache_dir();
  struct Recipe {
    std::string kind, title;
    std::vector<std::string> markers, sources;
    std::string states, layout;
  };
  std::vector<Recipe> recipes;
  {
    std::ifstream in(cache / "d3d12" / "pipeline-recipes.txt");
    for (std::string line; std::getline(in, line);) {
      const std::vector<std::string> f = split(line, '\t');
      if (f.size() < 7) continue;
      recipes.push_back({f[1], f[2], split(f[3], ','), split(f[4], ','), f[5], f[6]});
    }
  }
  // Compute pipelines: each lifted program with each title root signature runs dispatched it with
  // (title-roots\pairs.txt, kept over all runs; note_compute_title_root), as the prebuild makes
  // them, but for every program a run ever dispatched; those a compile crashed on are left out.
  {
    std::set<std::string> skip;
    for (const std::string& s : skip_list(cache)) {
      if (s.rfind("lifted ", 0) == 0) skip.insert(s.substr(7));
    }
    std::vector<Recipe> compute;
    std::ifstream in(cache / "d3d12" / "title-roots" / "pairs.txt");
    for (std::string m, h; in >> m >> h;) {
      if (!skip.count(m)) compute.push_back({"compute", h, {m}, {}, {}, {}});
    }
    recipes.insert(recipes.begin(), compute.begin(), compute.end());
  }
  if (recipes.empty()) return;
  const ULONGLONG t0 = GetTickCount64();
  std::map<std::string, RootSignatureDesc> titles;
  for (const Recipe& r : recipes) {
    if (titles.count(r.title)) continue;
    const std::vector<uint8_t> b = read_whole(cache / "d3d12" / "title-roots" / (r.title + ".rs"));
    RootSignatureDesc d;
    if (!b.empty() && parse_root_signature(b.data(), b.size(), d)) titles.emplace(r.title, std::move(d));
  }
  const fs::path lifted = cache / "shaders" / "lifted";
  const int workers = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
  const int slots_before = core::compile_slot_count();
  set_compile_slots(workers);
  logf("pipelines at start: %zu (compute and recipes); the title waits while those the library lacks are made (%d threads)", recipes.size(), workers);
  std::atomic<size_t> next{0}, done{0}, loaded{0}, compiled{0}, failed{0}, gone{0};
  const auto make = [&](const Recipe& r) {
    const auto title = titles.find(r.title);
    if (title != titles.end() && r.kind == "compute") {
      RootSignatureDesc own;
      const std::vector<uint8_t> code = read_whole(lifted / (r.markers[0] + ".dxil"));
      const LiftedRoot* root = !code.empty() && load_lifted_root(r.markers[0], own) ? lifted_root_signature_of(&title->second, {own}) : nullptr;
      if (!root || !root->root) {  // no longer lifted, or its registers do not fit
        ++gone;
        return;
      }
      D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
      d.pRootSignature = root->root;
      d.CS = {code.data(), code.size()};
      ID3D12PipelineState* pso = cached_compute_pipeline(d, root->blob);
      if (!pso) {
        ++failed;
        return;
      }
      ++(last_pipeline_result().outcome == PipelineOutcome::kBuiltBefore ? loaded : compiled);
      pso->Release();
      return;
    }
    if (title == titles.end() || r.sources.size() != (r.kind == "mesh" ? 2u : 3u)) {
      ++gone;
      return;
    }
    std::vector<std::vector<uint8_t>> programs(r.sources.size());
    for (size_t k = 0; k < r.sources.size(); ++k) {
      const std::string& s = r.sources[k];
      if (s == "-") continue;
      if (s == "gs0" || s == "gs1") {
        bool bad = false;
        programs[k] = stage_geometry_shader(programs[0], programs[1], s == "gs1", bad);
        if (bad || programs[k].empty()) {
          ++gone;
          return;
        }
        continue;
      }
      programs[k] = read_whole(lifted / (s + ".dxil"));
      if (programs[k].empty()) {  // a program no longer lifted
        ++gone;
        return;
      }
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    if (!from_hex(r.states, &d, sizeof d)) {
      ++gone;
      return;
    }
    ID3D12PipelineState* pso = nullptr;
    if (r.kind == "mesh") {
      pso = make_lifted_mesh_pipeline_of(programs[0], programs[1], d, &title->second, r.markers);
    } else {
      std::vector<std::string> names;
      std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
      for (const std::string& e : split(r.layout, ';')) {
        const std::vector<std::string> v = split(e, '/');
        if (v.size() != 7) continue;
        names.push_back(v[0]);
        D3D12_INPUT_ELEMENT_DESC x{};
        x.SemanticIndex = static_cast<UINT>(std::stoul(v[1]));
        x.Format = static_cast<DXGI_FORMAT>(std::stoul(v[2]));
        x.InputSlot = static_cast<UINT>(std::stoul(v[3]));
        x.AlignedByteOffset = static_cast<UINT>(std::stoul(v[4]));
        x.InputSlotClass = static_cast<D3D12_INPUT_CLASSIFICATION>(std::stoul(v[5]));
        x.InstanceDataStepRate = static_cast<UINT>(std::stoul(v[6]));
        elements.push_back(x);
      }
      for (size_t k = 0; k < elements.size(); ++k) elements[k].SemanticName = names[k].c_str();
      d.InputLayout = {elements.empty() ? nullptr : elements.data(), static_cast<UINT>(elements.size())};
      const auto code = [](const std::vector<uint8_t>& b) { return b.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{b.data(), b.size()}; };
      d.VS = code(programs[0]);
      d.PS = code(programs[1]);
      d.GS = code(programs[2]);
      pso = make_lifted_graphics_pipeline_of(d, &title->second, r.markers, "a recorded pipeline");
    }
    if (!pso) {
      ++failed;
      return;
    }
    ++(last_pipeline_result().outcome == PipelineOutcome::kBuiltBefore ? loaded : compiled);
    note_pipeline_root(pso, nullptr);
    pso->Release();
  };
  std::mutex say_lock;
  ULONGLONG said = GetTickCount64();
  const auto work = [&] {
    for (size_t at; (at = next.fetch_add(1)) < recipes.size();) {
      make(recipes[at]);
      const size_t n = ++done;
      std::lock_guard g(say_lock);
      if (GetTickCount64() - said >= 5000) {
        said = GetTickCount64();
        logf("pipelines at start: %zu of %zu (from the library %zu, compiled %zu, failed %zu, programs gone %zu)", n, recipes.size(), loaded.load(),
             compiled.load(), failed.load(), gone.load());
      }
    }
  };
  std::vector<std::thread> others;
  for (int k = 1; k < workers; ++k) others.emplace_back(work);
  work();
  for (std::thread& t : others) t.join();
  if (compiled.load()) save_pipeline_cache();
  core::set_compile_slot_count(slots_before);  // the run's own compiles as before
  logf("pipelines at start: done in %.1f s: %zu from the library, %zu compiled, %zu failed, %zu whose programs or root signature are gone",
       (GetTickCount64() - t0) / 1000.0, loaded.load(), compiled.load(), failed.load(), gone.load());
}

}  // namespace am::rt::d3d12x

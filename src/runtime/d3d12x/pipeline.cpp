// Pipeline states. Each keeps its root signature and copies of its shaders' bytecode (the
// console's compiled containers), which the shader translator turns into host pipelines.
//
// Made by:
// * device slot 62: compute pipelines, (D3D12_COMPUTE_PIPELINE_STATE_DESC, two arguments the
//   callers seen so far pass as 0, riid, out);
// * device slot 86: D3D12's CreatePipelineState, a stream of subobjects;
// * device slots 55, 57 and 67: the console's own creations, whose descriptions are not read yet
//   (the objects are made so the game's pipeline cache holds something; their first bytes are
//   logged).

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <type_traits>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <fstream>
#include <mutex>
#include <set>
#include <tuple>
#include <string>
#include <thread>
#include <vector>

#include "core/compile_state.h"
#include "core/progress.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/d3d12x.h"
#include "host/dxc_compile.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/root_signature.h"
#include "shader/console_program.h"
#include "shader/container.h"
#include "shader/lift.h"
#include "runtime/d3d12x/object.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"
#include "shader/service.h"
#include "shader/translate.h"

namespace am::rt::d3d12x {
namespace {

// A host pipeline named by the console programs it runs: a GPU fault's report (DRED's page-fault
// allocations) then says which programs' code the fault was in, not the library's hash name.
void name_host_pipeline(ID3D12PipelineState* pso, const std::string& what) {
  if (pso && !what.empty()) pso->SetName(std::wstring(what.begin(), what.end()).c_str());
}

// How long a pipeline whose programs were not precompiled waits before it looks again.
constexpr uint64_t kMissingRetryMs = 2000;

std::vector<uint8_t> geometry_shader(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool rect_list, bool& failed);

struct Shader {
  uint32_t stage = 0;  // its subobject type as D3D12's (host_subobject): 1 VS, 2 PS, 3 DS, 4 HS, 5 GS, 6 CS, 24 AS, 25 MS
  std::vector<uint8_t> bytecode;
};

// Slot 57: what a console pipeline's host pipelines are made from, at their first draw (one for
// each set of render-target formats it is drawn with).
struct ConsolePipeline {
  std::vector<std::string> markers;  // its GPU programs, in order (precompiled DXIL by marker)
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  std::vector<std::string> names;  // the elements' semantic names
  bool layout_ok = false;
  uint32_t blend[8] = {};  // CB_BLEND0..7_CONTROL, from the register packet
  bool has_blend_desc = false;  // a derived pipeline's blend state (slot 55), in place of `blend`
  D3D12_BLEND_DESC blend_desc{};
  // The rest of the packet's render-state group: DB_DEPTH_CONTROL, DB_STENCIL_CONTROL,
  // DB_STENCILREFMASK and its back-face twin, CB_TARGET_MASK.
  bool has_depth_regs = false;
  uint32_t depth_control = 0, stencil_control = 0, stencil_masks = 0, stencil_masks_bf = 0;
  uint32_t target_mask = 0xFFFFFFFFu;
  uint32_t color_control = 0x10;  // CB_COLOR_CONTROL (ahead of the group): MODE normal unless read
  bool has_depth_desc = false;  // a derived pipeline's depth-stencil state, in place of the registers
  D3D12_DEPTH_STENCIL_DESC depth_desc{};
  // The rasterizer registers ahead of the group: PA_CL_CLIP_CNTL, PA_SU_SC_MODE_CNTL and
  // PA_SU_POLY_OFFSET_CLAMP, _SCALE and _OFFSET (floats).
  uint32_t clip_control = 0, mode_control = 0;
  float offset_clamp = 0.0f, offset_scale = 0.0f, offset_units = 0.0f;
  bool has_raster_desc = false;  // a derived pipeline's rasterizer state, in place of the registers
  D3D12_RASTERIZER_DESC raster_desc{};
  std::mutex lock;
  bool failed = false;  // a stage or layout we cannot make: not tried again
  bool mesh = false;    // a mesh program and a pixel shader: drawn with DispatchMesh
  // Its programs were not all precompiled when last tried: looked for again from this tick on
  // (am-shaders serve compiles what draws wait for while the game runs).
  uint64_t retry_at = 0;
  std::map<std::vector<uint32_t>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> made;
  std::set<std::vector<uint32_t>> making;  // queued on the graphics pipeline maker
  std::condition_variable made_signal;      // a variant left `making` (made or failed)
};

// A stream pipeline's host description, kept while its shaders are not all precompiled: draws
// look for them again every kMissingRetryMs (am-shaders serve compiles them meanwhile).
struct StreamHost {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};  // VS, PS, GS and the input layout filled in when made
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  std::vector<std::string> names;
  bool rect_list = false;
  std::mutex lock;
  uint64_t retry_at = 0;
  bool done = false;  // made, or never can be (a stage we do not translate, stages that do not link)
};

struct PipelineState;
// Every pipeline object alive (the frame lab's reload: forget_pipelines_of).
std::mutex g_all_pipelines_lock;
std::set<PipelineState*> g_all_pipelines;
// The frame lab's depth-always text (set_lab_depth_always, lab_depth_override).
std::mutex g_lab_depth_lock;
std::string g_lab_depth_always;

struct PipelineState : Object {
  const char* made_by = "";
  std::unique_ptr<StreamHost> stream;  // stream pipelines (slot 86) until their host pipeline is made
  Object* root_signature = nullptr;  // referenced
  std::vector<Shader> shaders;
  uint64_t extra[2] = {};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> host;  // when its shaders are precompiled
  bool compute = false;
  std::atomic<ID3D12PipelineState*> host_compute{nullptr};  // made on a worker thread, owned by `host`
  std::string compute_marker;           // its program's
  std::vector<UserSlot> compute_layout;  // where its root parameters go (user-data dwords)
  std::atomic<bool> compute_tried{false};  // a job has run (made or refused)
  std::atomic<bool> lifted{false};         // its host pipeline is its lifted program (lifted mode)
  std::atomic<bool> compute_done{false};   // that job has finished: made, refused or not precompiled
  std::atomic<uint64_t> compute_wait_since{0};  // the first dispatch that waited for it (its tick)
  std::atomic<uint64_t> compute_missing_at{0};  // its program was not precompiled at this tick
  std::atomic<bool> compute_urgent{false};  // a dispatch waited: moved to the front once
  std::atomic<uint32_t> compute_threads[3] = {0, 0, 0};  // its program's group size (DXIL's PSV0), 0: not known
  // The console program's group size (its registers: COMPUTE_NUM_THREAD_X/Y/Z), 0: not known. A
  // dispatch counted in threads takes it: a lifted program may declare its group as one row
  // (lift.cpp, kLinearLanesHint), which its DXIL's PSV0 says.
  std::atomic<uint32_t> console_threads[3] = {0, 0, 0};
  std::shared_ptr<const HostSplit> split;  // a program run in parts: set before host_compute
  uint32_t console_programs = 0;  // slot 57: GPU programs given by address
  std::string console_name;       // slot 57: the saved blocks' file, and the programs' markers
  std::unique_ptr<ConsolePipeline> console;
  // Its description (describe_pipeline), made at its first use: what it says is set when it is
  // made. Made at each call, its stages' bytecode hashed whole, it took a third of each indirect
  // call's 64 us with DRED on (run 105: 2,097 a frame, docs/notes/frame-time.md).
  std::once_flag described_once;
  std::string described;

  ~PipelineState() {
    // Its host pipelines stay until no list that may have set them can still run: the title lets
    // a pipeline go once its own lists are done, and a queue of ours may still hold a list it
    // executed (waits not met yet), which the GPU runs later (bindings_release_after_lists).
    if (host || split || console) {
      struct Kept {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> host;
        std::shared_ptr<const HostSplit> split;
        std::unique_ptr<ConsolePipeline> console;
      };
      auto kept = std::make_shared<Kept>();
      kept->host = std::move(host);
      kept->split = std::move(split);
      kept->console = std::move(console);
      bindings_release_after_lists(std::move(kept));
    }
    if (root_signature) release(root_signature);
    std::lock_guard g(g_all_pipelines_lock);
    g_all_pipelines.erase(this);
  }
};

struct PipelineState;
ID3D12PipelineState* console_host_pipeline(PipelineState* owner, ConsolePipeline& c, const DXGI_FORMAT* targets, uint32_t count,
                                           DXGI_FORMAT depth, bool rect_list);

HRESULT WINAPI pipeline_set_name(Object*, const wchar_t*) { return S_OK; }

const Kind& pipeline_kind() {
  static const Kind k("pipeline state", 16, {{6, "SetName", reinterpret_cast<void*>(&pipeline_set_name)}});
  return k;
}

// The digest in a shader container's HASH part, as text ("" without one).
std::string container_hash(const uint8_t* b, size_t size) {
  auto u32 = [&](size_t at) {
    uint32_t v = 0;
    if (at + 4 <= size) std::memcpy(&v, b + at, 4);
    return v;
  };
  if (size < 32 || std::memcmp(b, "DXBC", 4) != 0) return {};
  const uint32_t parts = u32(28);
  for (uint32_t i = 0; i < parts && i < 64; ++i) {
    const uint32_t at = u32(32 + size_t{i} * 4);
    if (u32(at) == 0x48534148 && at + 8 + 20 <= size) {  // "HASH": flags, then 16 bytes
      char text[33];
      for (int k = 0; k < 16; ++k) std::snprintf(text + 2 * k, 3, "%02x", b[at + 12 + k]);
      return text;
    }
  }
  return {};
}

// Every shader the title hands over is kept in the cache (cache/shaders/runtime under the
// output folder), once: shaders.rpf is not the only source of them (the boot screen's are
// elsewhere), and the translator wants exactly what the game uses. Containers are named by
// their HASH digest; the console's own pipelines (slot 57) by a digest of their blocks.
std::filesystem::path runtime_shader_dir() {
  static const std::filesystem::path dir = [] {
    std::filesystem::path d;
    if (TitleProcess* p = process(); p && !p->cache_dir().empty()) {
      d = p->cache_dir() / "shaders" / "runtime";
      std::error_code ec;
      std::filesystem::create_directories(d, ec);
      if (ec) d.clear();
    }
    return d;
  }();
  return dir;
}

// A graphics recipe's name in the prebuild's log and skip list.
std::string recipe_name(const GraphicsRecipe& r) { return graphics_recipe_name(r); }

// Whether AMD's compiler crashed on this pipeline in a compile (cache\d3d12\prebuild-skip.txt,
// written by americas --compile; an entry stands while its programs are unchanged): made in a
// game run it would end the game the same way (amdxc64.dll, an access violation), so it is not
// made and its draws are skipped.
bool compiler_crashes_on(const GraphicsRecipe& r) {
  static const std::set<std::string> skip = [] {
    TitleProcess* p = process();
    return !p || p->cache_dir().empty() ? std::set<std::string>{} : skip_list(p->cache_dir());
  }();
  if (skip.empty() || !skip.count(recipe_name(r))) return false;
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("gpu: %s: not made (AMD's compiler crashed on it in a prebuild; its draws are skipped)", recipe_name(r).c_str());
  }
  return true;
}

// Lifted compute programs AMD's compiler ran out of memory or crashed on in a prebuild
// (prebuild-skip.txt, "lifted <marker>"; it stands until the program is lifted anew). In a game run
// the same compile ran on one thread through the whole world load and took the process's commit
// with it (runs 35-41: 24ea80d5..., past the PC's 24 GiB of RAM in the prebuild); so it is not
// made and its dispatches are skipped, as a graphics pipeline's draws are.
bool lifted_compiler_fails_on(const std::string& marker) {
  static const std::set<std::string> skip = [] {
    std::set<std::string> out;
    TitleProcess* p = process();
    if (!p || p->cache_dir().empty()) return out;
    for (const std::string& s : skip_list(p->cache_dir())) {
      if (s.rfind("lifted ", 0) == 0) out.insert(s.substr(7));
    }
    return out;
  }();
  if (skip.empty() || !skip.count(marker)) return false;
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("gpu: lifted CS %s: not made (AMD's compiler ran out of memory or crashed on it in a prebuild, prebuild-skip.txt; its "
         "dispatches are skipped)",
         marker.c_str());
  }
  return true;
}

void save_once(const std::string& name, const uint8_t* bytes, size_t size) {
  static std::mutex lock;
  static std::set<std::string> saved;
  const std::filesystem::path dir = runtime_shader_dir();
  if (dir.empty() || name.empty()) return;
  {
    // Only the names under the lock: the title makes its pipelines on many threads at once, and
    // they waited here while one looked at the disk (run 25: eight threads, 70% of their first 10 s).
    std::lock_guard g(lock);
    if (!saved.insert(name).second) return;
  }
  const std::filesystem::path file = dir / name;
  std::error_code ec;
  if (std::filesystem::exists(file, ec)) return;
  std::ofstream out(file, std::ios::binary);
  out.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(size));
}

void forget_host_pipelines();

PipelineState* new_pipeline(const char* made_by, Object* root_signature) {
  static std::once_flag registered;
  std::call_once(registered, [] { present::on_gpu_reattach(20, &forget_host_pipelines); });
  auto* p = make_object<PipelineState>(pipeline_kind());
  {
    std::lock_guard all(g_all_pipelines_lock);
    g_all_pipelines.insert(p);
  }
  p->made_by = made_by;
  if (root_signature && is_object(root_signature)) {
    p->root_signature = root_signature;
    add_ref(root_signature);
  }
  return p;
}

std::string container_hash(const uint8_t* b, size_t size);

void add_shader(PipelineState* p, uint32_t stage, const D3D12_SHADER_BYTECODE& b) {
  if (!b.pShaderBytecode || !b.BytecodeLength) return;
  const auto* bytes = static_cast<const uint8_t*>(b.pShaderBytecode);
  p->shaders.push_back({stage, std::vector<uint8_t>(bytes, bytes + b.BytecodeLength)});
  const std::string hash = container_hash(bytes, b.BytecodeLength);
  if (!hash.empty()) save_once(hash + ".dxbc", bytes, b.BytecodeLength);
}

// The bytes a stream subobject takes: its type, its data at the data's alignment, the whole
// rounded up to a pointer's size (the stream's layout in D3D12). 0 for types we do not know.
template <class T>
constexpr size_t entry() {
  constexpr size_t data_at = (sizeof(UINT) + alignof(T) - 1) / alignof(T) * alignof(T);
  return (data_at + sizeof(T) + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
}
template <class T>
constexpr size_t data_offset() {
  return (sizeof(UINT) + alignof(T) - 1) / alignof(T) * alignof(T);
}

size_t subobject_size(uint32_t type) {
  switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return entry<ID3D12RootSignature*>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return entry<D3D12_SHADER_BYTECODE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return entry<D3D12_STREAM_OUTPUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return entry<D3D12_BLEND_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return entry<UINT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return entry<D3D12_RASTERIZER_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return entry<D3D12_DEPTH_STENCIL_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return entry<D3D12_INPUT_LAYOUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return entry<D3D12_RT_FORMAT_ARRAY>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return entry<DXGI_SAMPLE_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return entry<D3D12_CACHED_PIPELINE_STATE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return entry<D3D12_DEPTH_STENCIL_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return entry<D3D12_VIEW_INSTANCING_DESC>();
    default: return 0;
  }
}

// A title stream's subobject type as D3D12's on the host: the console numbers the amplification
// and mesh shaders 23 and 24 (PC: 24 and 25) and its own types from 25 on, whose sizes we do not
// know (ref lobomfz--victory-xmem, victory-gpu pipeline.rs `subobject`). Measured: the 36 stream
// pipelines of runs 95 and 96 with a type 24 hold mesh programs there (DXIL kind 13); read as an
// amplification shader they were refused, and their draws skipped (583 in run 95).
uint32_t host_subobject(uint32_t console_type) {
  constexpr uint32_t kConsoleAs = 23, kConsoleMs = 24;
  if (console_type == kConsoleAs) return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
  if (console_type == kConsoleMs) return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
  if (console_type > kConsoleMs) return UINT32_MAX;  // the console's own (subobject_size: none)
  return console_type;
}

bool is_shader(uint32_t type) {
  return (type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && type <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
         type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
}

// Host compute pipelines are made by two worker threads, in the order asked for: the driver can
// take very long over some programs (the game's watchdog ended the run while one was made on
// its thread), and the game asks for about 2,700 at start-up (a thread each ran the driver out
// of memory).
class PipelineMaker {
 public:
  explicit PipelineMaker(int threads) : threads_(threads) {}
  void add(std::function<void()> job, bool front = false) {
    std::lock_guard g(lock_);
    if (!started_) {
      started_ = true;
      for (int k = 0; k < threads_; ++k) {
        std::thread([this] {
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
          for (;;) {
            std::function<void()> next;
            {
              std::unique_lock u(lock_);
              wake_.wait(u, [this] { return !jobs_.empty(); });
              next = std::move(jobs_.front());
              jobs_.pop_front();
            }
            // On the current device: a reattach waits for a job under way (and forgets what it
            // made); a job taken while the device is lost waits for the new one.
            for (;;) {
              present::GpuUse use;
              if (use.ok() || !present::gpu_lost()) {
                next();
                break;
              }
              Sleep(20);
            }
          }
        }).detach();
      }
    }
    if (front) jobs_.push_front(std::move(job));
    else jobs_.push_back(std::move(job));
    wake_.notify_one();
  }

 private:
  std::mutex lock_;
  std::condition_variable wake_;
  std::deque<std::function<void()>> jobs_;
  bool started_ = false;
  int threads_;
};

std::atomic<uint64_t> g_compute_queued{0}, g_compute_made{0}, g_compute_missing{0}, g_compute_refused{0};

// Threads for making pipelines: as many as the CPU has (they run below normal priority, so the
// title's own threads come first). Two fixed threads left the world's ~1,000 new pipelines at
// its start queued for seconds, and their draws skipped meanwhile.
int maker_threads() { return static_cast<int>(std::max(2u, std::thread::hardware_concurrency())); }

PipelineMaker& pipeline_maker() {
  static PipelineMaker* const m = new PipelineMaker(maker_threads());
  return *m;
}
// Programs over kLargeDxil bytes are made on a lane of their own: the driver can take minutes
// over one (a 1.4 MB program held both workers, and every pipeline after it, for good).
constexpr size_t kLargeDxil = 256 << 10;
PipelineMaker& large_pipeline_maker() {
  // Two lanes (one on small hosts): one large program no longer holds up every one after it.
  static PipelineMaker* const m = new PipelineMaker(std::thread::hardware_concurrency() >= 8 ? 2 : 1);
  return *m;
}

// One host pipeline a program: pipelines sharing a program share it, and it is made once.
struct MadeCompute {
  std::once_flag once;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  std::shared_ptr<HostSplit> split;  // a program run in parts: pso is part 0
  HRESULT hr = E_FAIL;
};
// One per program and process (pipelines of one program share it). The frame lab's "reload"
// forgets those of its prefix (forget_made_compute): kept, a variant installed in the cache was
// never made and the lab's compute experiments ran the original (runs 1202-0757, 0814).
std::mutex g_made_compute_lock;
std::map<std::string, std::shared_ptr<MadeCompute>> g_made_compute;
std::mutex g_split_made_lock;
std::set<std::string> g_split_made;  // programs made in parts (kept across reattaches: the program is the same)
std::shared_ptr<MadeCompute> made_compute(const std::string& marker) {
  std::lock_guard g(g_made_compute_lock);
  auto& m = g_made_compute[marker];
  if (!m) m = std::make_shared<MadeCompute>();
  return m;
}
}  // namespace

bool split_program_made(const std::string& marker) {
  std::lock_guard g(g_split_made_lock);
  return g_split_made.count(marker) != 0;
}

namespace {

size_t forget_made_compute(const std::string& prefix) {
  std::lock_guard g(g_made_compute_lock);
  size_t n = 0;
  for (auto it = g_made_compute.begin(); it != g_made_compute.end();) {
    if (it->first.rfind(prefix, 0) == 0) {
      it = g_made_compute.erase(it);  // pipelines holding its pso keep it until they are made again
      ++n;
    } else {
      ++it;
    }
  }
  return n;
}

// A compute pipeline's host pipeline: its program's precompiled translation (by marker) with the
// translated root signature, made by the pipeline maker; dispatches wait until it is there. A
// pipeline a dispatch waits for is queued again at the front (the job that runs second finds it
// made and does nothing).
// A compute program's group size from its DXIL: the PSV0 part's runtime info, version 2 and later
// (48 bytes or more), holds NumThreadsX/Y/Z at +36.
bool dxil_group_size(const std::vector<uint8_t>& dxil, uint32_t out[3]) {
  const auto u32 = [&](size_t at) -> uint32_t {
    uint32_t v = 0;
    if (at + 4 <= dxil.size()) std::memcpy(&v, dxil.data() + at, 4);
    return v;
  };
  if (dxil.size() < 32 || std::memcmp(dxil.data(), "DXBC", 4) != 0) return false;
  const uint32_t parts = u32(28);
  for (uint32_t k = 0; k < parts && k < 64; ++k) {
    const uint32_t at = u32(32 + 4 * k);
    if (at + 12 > dxil.size() || std::memcmp(dxil.data() + at, "PSV0", 4) != 0) continue;
    const uint32_t info = at + 8, info_size = u32(info);
    if (info_size < 48) return false;
    for (int i = 0; i < 3; ++i) out[i] = u32(info + 4 + 36 + 4 * i);
    return out[0] && out[1] && out[2];
  }
  return false;
}

void make_host_compute(PipelineState* p, present::HostGpu* gpu, bool large_lane);

// A program precompiled in parts (the driver cannot build it whole): one host pipeline a part,
// with the split root signature, on the large lane.
bool make_host_split(PipelineState* p, present::HostGpu* gpu, bool large_lane) {
  const std::string& marker = p->compute_marker;
  SplitProgram sp;
  if (!load_precompiled_split(marker, sp)) {
    if (!sp.described) return false;
    // Parts were installed because the driver cannot build the program whole (24ea takes it
    // past the run's memory cap): stale or broken parts leave it unmade, not built whole.
    ++g_compute_refused;
    p->compute_done = true;
    release(p);
    return true;
  }
  if (uint32_t g[3]; dxil_group_size(sp.parts[0], g)) {
    for (int i = 0; i < 3; ++i) p->compute_threads[i] = g[i];
  }
  if (!large_lane) {
    large_pipeline_maker().add([p, gpu] { make_host_compute(p, gpu, true); });
    return true;
  }
  const std::shared_ptr<MadeCompute> m = made_compute(marker);
  std::call_once(m->once, [&] {
    auto split = std::make_shared<HostSplit>();
    split->group_bytes = sp.group_bytes;
    ID3D12RootSignature* root = translated_split_root_signature();
    const ULONGLONG start = GetTickCount64();
    size_t bytes = 0;
    for (size_t i = 0; i < sp.parts.size() && root; ++i) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC host{};
      host.pRootSignature = root;
      host.CS = {sp.parts[i].data(), sp.parts[i].size()};
      const ULONGLONG part_start = GetTickCount64();
      Microsoft::WRL::ComPtr<ID3D12PipelineState> made;
      made.Attach(cached_compute_pipeline(host));
      name_host_pipeline(made.Get(), "CS " + marker + " part " + std::to_string(i));
      logf("gpu: split program %s: part %zu of %zu (%zu KiB of DXIL) %s in %llu ms%s%s", marker.c_str(), i, sp.parts.size(),
           sp.parts[i].size() >> 10, made ? "made" : "refused", static_cast<unsigned long long>(GetTickCount64() - part_start),
           made ? "" : ": ", made ? "" : pipeline_result_text(last_pipeline_result()).c_str());
      if (!made) {
        split->parts.clear();
        break;
      }
      bytes += sp.parts[i].size();
      split->parts.push_back(std::move(made));
    }
    m->hr = split->parts.empty() ? E_FAIL : S_OK;
    if (SUCCEEDED(m->hr)) {
      m->pso = split->parts[0];
      m->split = split;
      std::lock_guard g(g_split_made_lock);
      g_split_made.insert(marker);
    }
    ++(SUCCEEDED(m->hr) ? g_compute_made : g_compute_refused);
    logf("gpu: split program %s: %zu parts (%zu KiB of DXIL) %s in %llu ms", marker.c_str(), sp.parts.size(), bytes >> 10,
         SUCCEEDED(m->hr) ? "made" : "refused", static_cast<unsigned long long>(GetTickCount64() - start));
  });
  if (SUCCEEDED(m->hr)) {
    p->host = m->pso;
    p->split = m->split;
    p->host_compute.store(p->host.Get(), std::memory_order_release);
  }
  p->compute_done = true;
  release(p);
  return true;
}

// Lifted mode: the program's lifted DXIL with the title's root signature made on the host
// (native_views.h); none: no pipeline (never the translated program).
void make_lifted_compute(PipelineState* p, bool large_lane) {
  const std::string& marker = p->compute_marker;
  std::vector<uint8_t> code;
  if (!load_lifted(marker, code)) {
    ++g_compute_missing;
    p->compute_missing_at = GetTickCount64();
    p->compute_done = true;
    release(p);
    return;
  }
  if (uint32_t g[3]; dxil_group_size(code, g)) {
    for (int i = 0; i < 3; ++i) p->compute_threads[i] = g[i];
  }
  if (lifted_compiler_fails_on(marker)) {
    ++g_compute_refused;
    p->compute_done = true;
    release(p);
    return;
  }
  if (code.size() > kLargeDxil && !large_lane) {
    large_pipeline_maker().add([p] { make_lifted_compute(p, true); });
    return;
  }
  const uint64_t large_start = large_lane ? GetTickCount64() : 0;
  std::vector<uint8_t> blob;
  const LiftedRoot* lifted = nullptr;
  ID3D12RootSignature* root = lifted_pipeline_root(p->root_signature, {marker}, blob, &lifted);
  uint64_t key = 0xCBF29CE484222325ull;  // the root signature, as FNV-1a
  for (const uint8_t b : blob) key = (key ^ b) * 0x100000001B3ull;
  const std::shared_ptr<MadeCompute> m = made_compute("lifted " + marker + " " + std::to_string(key));
  std::call_once(m->once, [&] {
    D3D12_COMPUTE_PIPELINE_STATE_DESC host{};
    host.pRootSignature = root;
    host.CS = {code.data(), code.size()};
    ID3D12PipelineState* made = root ? cached_compute_pipeline(host, blob) : nullptr;
    name_host_pipeline(made, "lifted CS " + marker);
    const PipelineResult result = root ? last_pipeline_result() : PipelineResult{PipelineOutcome::kFailed, E_FAIL};
    m->hr = made ? S_OK : FAILED(result.hr) ? result.hr : E_FAIL;
    m->pso.Attach(made);
    note_pipeline_root(made, lifted);
    ++(SUCCEEDED(m->hr) ? g_compute_made : g_compute_refused);
    if (large_lane) {  // the driver can take minutes and GBs over these: said with their time
      logf("gpu: lifted CS %s (%zu KiB of DXIL, the large lane) %s in %.1f s", marker.c_str(), code.size() >> 10,
           SUCCEEDED(m->hr) ? "made" : "refused", static_cast<double>(GetTickCount64() - large_start) / 1000.0);
    }
    static std::atomic<int> told{0};
    if (FAILED(m->hr) && told.fetch_add(1, std::memory_order_relaxed) < 32) {
      logf("gpu: lifted compute pipeline for %s (%zu bytes of DXIL) refused (0x%08lx): %s", marker.c_str(), code.size(),
           static_cast<unsigned long>(m->hr), root ? pipeline_result_text(result).c_str() : "no host root signature");
    }
  });
  if (SUCCEEDED(m->hr)) {
    p->host = m->pso;
    p->lifted = true;
    p->host_compute.store(p->host.Get(), std::memory_order_release);
    note_lifted_made({marker}, "CS");
    note_compute_title_root(p->root_signature, marker);  // for prebuilds: the pair, and the lifted programs not run yet
  }
  p->compute_done = true;
  release(p);
}

void make_host_compute(PipelineState* p, present::HostGpu* gpu, bool large_lane) {
  const std::string& marker = p->compute_marker;
  if (lifted_stage("cs")) {
    make_lifted_compute(p, large_lane);
    return;
  }
  if (make_host_split(p, gpu, large_lane)) return;
  std::vector<uint8_t> code;
  if (!load_precompiled(marker, code)) {
    note_wanted(marker);  // for the shader service, before any dispatch waits for it
    ++g_compute_missing;
    p->compute_missing_at = GetTickCount64();
    p->compute_done = true;
    release(p);
    return;
  }
  if (uint32_t g[3]; dxil_group_size(code, g)) {
    for (int i = 0; i < 3; ++i) p->compute_threads[i] = g[i];
  }
  if (code.size() > kLargeDxil && !large_lane) {
    large_pipeline_maker().add([p, gpu] { make_host_compute(p, gpu, true); });
    return;
  }
  const std::shared_ptr<MadeCompute> m = made_compute(marker);
  std::call_once(m->once, [&] {
    D3D12_COMPUTE_PIPELINE_STATE_DESC host{};
    host.pRootSignature = translated_root_signature();
    host.CS = {code.data(), code.size()};
    const ULONGLONG start = GetTickCount64();
    ID3D12PipelineState* made = host.pRootSignature ? cached_compute_pipeline(host) : nullptr;  // from the library, or compiled
    name_host_pipeline(made, "CS " + marker);
    // Refused: the driver's own reason (E_OUTOFMEMORY, the device removed, ...), not a stand-in.
    const PipelineResult result = host.pRootSignature ? last_pipeline_result() : PipelineResult{PipelineOutcome::kFailed, E_FAIL};
    m->hr = made ? S_OK : FAILED(result.hr) ? result.hr : E_FAIL;
    m->pso.Attach(made);
    const ULONGLONG took = GetTickCount64() - start;
    ++(SUCCEEDED(m->hr) ? g_compute_made : g_compute_refused);
    static std::atomic<int> told{0};
    if ((FAILED(m->hr) || took > 2000) && told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("gpu: compute pipeline for %s (%zu bytes of DXIL) %s in %llu ms (0x%08lx)%s%s", marker.c_str(), code.size(),
           SUCCEEDED(m->hr) ? "made" : "refused", static_cast<unsigned long long>(took), static_cast<unsigned long>(m->hr),
           made ? "" : ": ", made ? "" : (host.pRootSignature ? pipeline_result_text(result) : std::string("no root signature")).c_str());
    }
  });
  if (SUCCEEDED(m->hr)) {
    p->host = m->pso;
    p->host_compute.store(p->host.Get(), std::memory_order_release);
  }
  p->compute_done = true;
  release(p);
}

// Queues the making of a compute pipeline's host pipeline (its program's precompiled
// translation with the translated root signature); dispatches wait until it is there. A
// pipeline a dispatch waits for is queued again at the front (the job that runs second finds it
// tried and does nothing).
// How the pipeline just made on this thread came out, for the progress view.
core::Progress::Result progress_result(const void* pso) {
  if (!pso) return core::Progress::kFailed;
  return last_pipeline_result().outcome == PipelineOutcome::kBuiltBefore ? core::Progress::kBuiltBefore : core::Progress::kCompiled;
}

void queue_host_compute(PipelineState* p, bool front) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || p->compute_marker.empty()) return;
  add_ref(p);  // kept alive until its job is done
  ++g_compute_queued;
  core::Progress::get().add_total(core::Progress::kCompute, 1);  // the game console's progress line
  pipeline_maker().add([p, gpu] {
    if (p->compute_tried.exchange(true)) {
      core::Progress::get().drop(core::Progress::kCompute);  // made by an earlier request: not an item
      release(p);
      return;
    }
    const uint64_t item = core::Progress::get().begin(core::Progress::kCompute, "CS " + p->compute_marker.substr(0, 16), 0);
    make_host_compute(p, gpu, false);
    const PipelineResult r = last_pipeline_result();
    core::Progress::get().end(item, r.outcome == PipelineOutcome::kBuiltBefore ? core::Progress::kBuiltBefore
                                   : r.outcome == PipelineOutcome::kCompiled  ? core::Progress::kCompiled
                                                                              : core::Progress::kFailed,
                              pipeline_result_text(r));
  }, front);
}

// A compute pipeline is made when a dispatch first asks for it (host_compute_pipeline), not
// when the title creates it: the title creates thousands at boot, and the driver's compiler
// kept ~15 GB of commit after making them all, which starved the run of memory past Confirm.
// AMERICAS_EAGER_COMPUTE=1 makes them all at creation again.
void start_host_compute(PipelineState* p, const std::string& marker) {
  p->compute = true;
  p->compute_marker = marker;
  static const bool eager = GetEnvironmentVariableA("AMERICAS_EAGER_COMPUTE", nullptr, 0) != 0;
  if (eager) queue_host_compute(p, false);
}

void log_first_bytes(const char* how, const void* desc, const PipelineState* p) {
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) >= 24) return;
  uint32_t w[8] = {};
  if (desc) std::memcpy(w, desc, sizeof w);
  logf("d3d12x: %s: description %08x %08x %08x %08x %08x %08x %08x %08x = %p", how, w[0], w[1], w[2], w[3], w[4], w[5],
       w[6], w[7], static_cast<const void*>(p));
}

}  // namespace

std::string compute_pipeline_counts() {
  return std::to_string(g_compute_made.load()) + " made, " + std::to_string(g_compute_missing.load()) + " not precompiled, " +
         std::to_string(g_compute_refused.load()) + " refused, of " + std::to_string(g_compute_queued.load()) + " queued";
}

bool compute_group_size(const void* object, uint32_t out[3]) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o || !static_cast<const PipelineState*>(o)->compute) return false;
  const auto* p = static_cast<const PipelineState*>(o);
  // The console's (what the title's dispatch counts in), else its DXIL's.
  for (int i = 0; i < 3; ++i) out[i] = p->console_threads[i];
  if (out[0] && out[1] && out[2]) return true;
  for (int i = 0; i < 3; ++i) out[i] = p->compute_threads[i];
  return out[0] && out[1] && out[2];
}

bool pipeline_is_mesh(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return false;
  const auto* p = static_cast<const PipelineState*>(o);
  if (p->stream) {  // a stream with a mesh program (its shaders are fixed once made)
    return std::any_of(p->shaders.begin(), p->shaders.end(), [](const Shader& s) { return s.stage == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS; });
  }
  if (!p->console) return false;
  std::lock_guard g(p->console->lock);
  return p->console->mesh;
}

bool compute_pipeline_lifted(const void* object) {
  Object* o = object_of_kind(const_cast<void*>(object), pipeline_kind());
  return o && static_cast<PipelineState*>(o)->lifted.load(std::memory_order_acquire);
}

std::string compute_marker_of(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  return o && static_cast<const PipelineState*>(o)->compute ? static_cast<const PipelineState*>(o)->compute_marker : std::string();
}

// The frame lab's reload (replay.cpp): pipelines with a program whose marker starts with `prefix`
// forget what was made of them, so their next use loads the program's DXIL again (the GPU idle).
size_t forget_pipelines_of(const std::string& prefix) {
  if (prefix.empty()) return 0;
  forget_made_compute(prefix);
  forget_made_compute("lifted " + prefix);  // a lifted program's are kept as "lifted <marker> <root>" (kept: run 234 ran the old one)
  size_t n = 0;
  std::lock_guard all(g_all_pipelines_lock);
  for (PipelineState* p : g_all_pipelines) {
    bool uses = p->compute_marker.rfind(prefix, 0) == 0;
    if (p->console) {
      for (const std::string& m : p->console->markers) uses = uses || m.rfind(prefix, 0) == 0;
    }
    if (!uses) continue;
    if (p->console) {
      std::lock_guard g(p->console->lock);
      p->console->made.clear();  // variants being made stay queued
    }
    if (p->compute) {
      p->host_compute.store(nullptr, std::memory_order_release);
      p->host.Reset();
      p->compute_missing_at = 0;
      p->compute_done = false;
      p->compute_tried = false;
      p->compute_urgent = false;
    }
    ++n;
  }
  return n;
}

// A reattach (no GpuUse scope open, so no job is making one and no list is recording): every
// host pipeline was made on the lost device. All are forgotten, as the frame lab's reload forgets
// some (forget_pipelines_of): each is made again on the new device at its next use, from the
// pipeline library (written to disk at the reattach, so the new device's holds them) or compiled.
namespace {
void forget_host_pipelines() {
  {
    std::lock_guard g(g_made_compute_lock);
    g_made_compute.clear();
  }
  size_t n = 0;
  std::lock_guard all(g_all_pipelines_lock);
  for (PipelineState* p : g_all_pipelines) {
    if (p->stream) {
      std::lock_guard g(p->stream->lock);
      p->host.Reset();
      p->stream->done = false;
      p->stream->retry_at = 0;
    }
    if (p->console) {
      std::lock_guard g(p->console->lock);
      p->console->made.clear();  // variants queued stay queued: made on the new device
    }
    if (p->compute) {
      p->host_compute.store(nullptr, std::memory_order_release);
      p->host.Reset();
      p->split.reset();
      p->compute_missing_at = 0;
      p->compute_wait_since = 0;
      p->compute_done = false;
      p->compute_tried = false;
      p->compute_urgent = false;
    }
    ++n;
  }
  logf("gpu: %zu pipelines forget their host pipelines (made again on the new device as they are used)", n);
}
}  // namespace

// The lab's depth-always: set (or cleared with ""), and the pipelines it names (old and new)
// forget what was made of them.
size_t set_lab_depth_always(const std::string& text) {
  std::string before;
  {
    std::lock_guard g(g_lab_depth_lock);
    before = g_lab_depth_always;
    g_lab_depth_always = text;
  }
  size_t n = 0;
  std::lock_guard all(g_all_pipelines_lock);
  for (PipelineState* p : g_all_pipelines) {
    if (!p->console) continue;
    const std::string name = describe_pipeline(p);
    const bool named = (!text.empty() && name.find(text) != std::string::npos) || (!before.empty() && name.find(before) != std::string::npos);
    if (!named) continue;
    std::lock_guard g(p->console->lock);
    p->console->made.clear();
    ++n;
  }
  return n;
}

namespace {
std::string make_description(const PipelineState* p) {
  std::string text = p->made_by;
  static const char* const kStages[] = {"", "VS", "PS", "DS", "HS", "GS", "CS"};
  for (const Shader& s : p->shaders) {
    const char* stage = s.stage < 7 ? kStages[s.stage] : s.stage == 24 ? "AS" : s.stage == 25 ? "MS" : "?";
    text += std::string(" ") + stage + " " + container_hash(s.bytecode.data(), s.bytecode.size()).substr(0, 12);
  }
  if (!p->console_name.empty()) text += " blocks " + p->console_name;
  if (p->console && !p->console->markers.empty()) {  // its programs by marker (as lifted\ names them)
    text += " programs";
    for (const std::string& m : p->console->markers) text += " " + m.substr(0, 16);
  }
  return text;
}
}  // namespace

std::string describe_pipeline(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return object ? "(not a pipeline of ours)" : "(none)";
  auto* p = static_cast<PipelineState*>(o);
  std::call_once(p->described_once, [p] { p->described = make_description(p); });
  return p->described;
}

// The depth-stencil state a console pipeline draws with (its registers or a derived pipeline's
// own description), for the log.
std::string describe_depth_state(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return {};
  const auto* p = static_cast<const PipelineState*>(o);
  if (!p->console) return "(no console state)";
  const ConsolePipeline& c = *p->console;
  if (!c.has_depth_desc && !c.has_depth_regs) return "(none given)";
  const D3D12_DEPTH_STENCIL_DESC d =
      c.has_depth_desc ? c.depth_desc : console_depth_stencil(c.depth_control, c.stencil_control, c.stencil_masks);
  char text[256];
  std::snprintf(text, sizeof text,
                "depth %s write %u func %u; stencil %s read 0x%02x write 0x%02x front (fail %u, depth fail %u, pass %u, func %u) back (%u, %u, "
                "%u, %u)%s; DB_DEPTH_CONTROL 0x%08x DB_STENCIL_CONTROL 0x%08x masks 0x%08x",
                d.DepthEnable ? "on" : "off", d.DepthWriteMask, d.DepthFunc, d.StencilEnable ? "on" : "off", d.StencilReadMask,
                d.StencilWriteMask, d.FrontFace.StencilFailOp, d.FrontFace.StencilDepthFailOp, d.FrontFace.StencilPassOp,
                d.FrontFace.StencilFunc, d.BackFace.StencilFailOp, d.BackFace.StencilDepthFailOp, d.BackFace.StencilPassOp,
                d.BackFace.StencilFunc, c.has_depth_desc ? " (derived description)" : "", c.depth_control, c.stencil_control,
                c.stencil_masks);
  char more[160];
  std::snprintf(more, sizeof more, "; CB_COLOR_CONTROL 0x%08x, CB_TARGET_MASK 0x%08x, CB_BLEND0 0x%08x, CB_BLEND1 0x%08x%s", c.color_control,
                c.target_mask, c.blend[0], c.blend[1], c.has_blend_desc ? " (derived blend)" : "");
  return std::string(text) + more;
}

// A stream pipeline's host pipeline from its kept description (p->stream->lock held). A shader
// not precompiled yet is listed for the shader service, and draws try again a while later.
void make_stream_host(PipelineState* p) {
  StreamHost& s = *p->stream;
  if (s.done || GetTickCount64() < s.retry_at) return;
  // Often on a title thread (CreatePipelineState): in a GpuUse scope, so a reattach waits for it
  // and its forget finds what it made; while one is under way, made later (not marked done).
  present::GpuUse use;
  if (!use.ok()) return;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC host = s.desc;
  std::vector<std::vector<uint8_t>> dxil;
  bool all = !p->shaders.empty(), missing = false;
  GraphicsRecipe recipe;
  // Lifted mode: its lifted programs (installed before the run: one missing is not made, never
  // the translated one). A mesh program (lifted mode only) makes it a mesh pipeline.
  const bool lifted = lifted_graphics();
  std::vector<uint8_t> ms;
  bool mesh = false;
  for (const Shader& sh : p->shaders) {
    const bool vs = sh.stage == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, pixel = sh.stage == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
    mesh = mesh || sh.stage == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
    if (!vs && !pixel && !(lifted && sh.stage == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS)) {
      all = false;
      break;
    }
    const std::string marker = program_marker(sh.bytecode, sh.stage);
    (vs ? recipe.vs : pixel ? recipe.ps : recipe.ms) = marker;
    std::vector<uint8_t> code;
    if (lifted ? !load_lifted(marker, code) : !load_precompiled(marker, code)) {
      if (!lifted) note_wanted(marker);  // every missing one, so the service compiles them together
      missing = true;
      continue;
    }
    if (!vs && !pixel) {
      ms = std::move(code);
      continue;
    }
    dxil.push_back(std::move(code));
    (vs ? host.VS : host.PS) = {dxil.back().data(), dxil.back().size()};
  }
  if (all && missing && lifted) all = false;  // not made (load_lifted logged it)
  if (all && missing) {
    s.retry_at = GetTickCount64() + kMissingRetryMs;
    return;
  }
  s.done = true;
  if (!all) return;
  if (mesh) {
    // A mesh pipeline: the mesh and pixel programs with the title's root signature, as a console
    // pipeline's (make_host_mesh_pipeline); none with a vertex program beside them.
    if (ms.empty() || host.VS.pShaderBytecode) return;
    const auto* q = static_cast<const uint8_t*>(host.PS.pShaderBytecode);
    const std::vector<uint8_t> ps = q ? std::vector<uint8_t>(q, q + host.PS.BytecodeLength) : std::vector<uint8_t>{};
    std::vector<std::string> markers = {recipe.ms};
    if (!recipe.ps.empty()) markers.push_back(recipe.ps);
    HRESULT hr = E_FAIL;
    p->host.Attach(make_host_mesh_pipeline(ms, ps, host, &hr, p->root_signature, markers));
    if (p->host) note_lifted_made(markers, "mesh");
    return;
  }
  std::vector<uint8_t> gs;
  if (host.VS.pShaderBytecode) {
    // A rect list, or stages that do not link, get a geometry shader (geometry_shader).
    bool failed = false;
    const auto bytes = [](const D3D12_SHADER_BYTECODE& b) {
      const auto* q = static_cast<const uint8_t*>(b.pShaderBytecode);
      return q ? std::vector<uint8_t>(q, q + b.BytecodeLength) : std::vector<uint8_t>{};
    };
    gs = geometry_shader(bytes(host.VS), bytes(host.PS), s.rect_list, failed);
    if (!gs.empty()) host.GS = {gs.data(), gs.size()};
    if (failed) return;
  }
  for (size_t k = 0; k < s.elements.size(); ++k) s.elements[k].SemanticName = s.names[k].c_str();
  host.InputLayout = {s.elements.empty() ? nullptr : s.elements.data(), static_cast<UINT>(s.elements.size())};
  if (lifted) {
    p->host.Attach(make_lifted_graphics_pipeline(host, p->root_signature, {recipe.vs, recipe.ps}, "a stream pipeline"));
    if (p->host) note_lifted_made({recipe.vs, recipe.ps}, "graphics");
    return;
  }
  recipe.rect_list = s.rect_list;
  recipe.states = s.desc;
  recipe.elements = s.elements;
  recipe.names = s.names;
  note_graphics_recipe(recipe);  // for the next prebuild
  if (compiler_crashes_on(recipe)) return;
  // The host's typeless or sRGB render-target formats come from the title's view at draw time;
  // the pipeline takes the description's.
  p->host.Attach(make_host_graphics_pipeline(host, "a stream pipeline"));
}

std::string pipeline_wait_reason(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return "not a pipeline of ours";
  auto* p = static_cast<PipelineState*>(o);
  const auto missing = [](const std::vector<std::string>& markers) {
    std::string names;
    for (const std::string& m : markers) {
      std::vector<uint8_t> code;
      if (!m.empty() && (lifted_graphics() ? !load_lifted(m, code) : !load_precompiled(m, code))) names += (names.empty() ? "" : ", ") + m;
    }
    return names;
  };
  if (p->compute) return "a compute pipeline";
  if (p->stream) {
    std::lock_guard g(p->stream->lock);
    if (p->host) return "made";
    std::vector<std::string> markers;
    for (const Shader& s : p->shaders) markers.push_back(program_marker(s.bytecode, s.stage));
    const std::string names = missing(markers);
    if (!names.empty()) return "its programs not compiled yet: " + names;
    return p->stream->done ? "refused (a stage we do not translate, stages that do not link, or the driver refused it)"
                           : "being made, or its programs found since the last try";
  }
  if (p->host) return "made";
  if (!p->console) return "no description kept";
  ConsolePipeline& c = *p->console;
  std::lock_guard g(c.lock);
  if (c.failed) {
    return c.layout_ok || c.mesh ? "not made: a stage we do not make (amplification, geometry, a vertex and a mesh program together)"
                                 : "not made: its vertex input layout could not be read";
  }
  const std::string names = missing(c.markers);
  if (!names.empty()) return "its programs not compiled yet: " + names;
  if (!c.making.empty()) return "being made (" + std::to_string(c.making.size()) + " variants queued)";
  size_t refused = 0;
  for (const auto& [key, pso] : c.made) refused += !pso;
  if (refused) return std::to_string(refused) + " of " + std::to_string(c.made.size()) +
                      " variants refused (the driver refused it, or it is on the compiler-crash list)";
  return "no variant for these target formats yet";
}

ID3D12PipelineState* host_pipeline(const void* object, const void** root_signature, const DXGI_FORMAT* targets,
                                   uint32_t target_count, DXGI_FORMAT depth, bool rect_list) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return nullptr;
  auto* p = static_cast<PipelineState*>(o);
  if (root_signature) *root_signature = p->root_signature;
  if (p->compute) return nullptr;  // compute pipelines: host_compute_pipeline
  // Lifted mode (lifted_graphics): the stream and console paths take the lifted programs and the
  // title's root signature; never the translated ones.
  if (p->stream) {
    std::lock_guard g(p->stream->lock);
    make_stream_host(p);
    return p->host.Get();
  }
  if (p->host) return p->host.Get();
  if (!p->console) return nullptr;
  if (ID3D12PipelineState* made = console_host_pipeline(p, *p->console, targets, target_count, depth, rect_list)) return made;
  // Queued for the driver (not in the pipeline library): the draw waits for it, up to
  // AMERICAS_PIPELINE_WAIT_MS (3000 ms; 0: no wait), instead of being skipped (the user,
  // 2026-12-02: "mesh draws skipped ... being made" every run). Not made on the drawing thread: a
  // compile there (often seconds) stalled the title's recording threads past its watchdog.
  static const uint64_t wait_ms = [] {
    char text[16] = {};
    return GetEnvironmentVariableA("AMERICAS_PIPELINE_WAIT_MS", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 3000ull;
  }();
  if (!wait_ms) return nullptr;
  ConsolePipeline& c = *p->console;
  std::vector<uint32_t> key(targets, targets + std::min<uint32_t>(target_count, 8));
  key.push_back(rect_list);
  key.push_back(depth);
  std::unique_lock g(c.lock);
  if (!c.making.count(key)) return nullptr;  // not queued: failed, or its programs not compiled yet
  const uint64_t from = GetTickCount64();
  c.made_signal.wait_for(g, std::chrono::milliseconds(wait_ms), [&] { return !c.making.count(key); });
  const auto it = c.made.find(key);
  ID3D12PipelineState* made = it != c.made.end() ? it->second.Get() : nullptr;
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: a draw waited %llu ms for its pipeline to be made: %s (%s)", static_cast<unsigned long long>(GetTickCount64() - from),
         made ? "drawn" : "still being made, skipped", describe_pipeline(p).substr(0, 120).c_str());
  }
  return made;
}

const std::vector<UserSlot>* compute_user_layout(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return nullptr;
  const auto* p = static_cast<const PipelineState*>(o);
  return p->compute_layout.empty() ? nullptr : &p->compute_layout;
}

ID3D12PipelineState* host_compute_pipeline(const void* object, const void** root_signature) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return nullptr;
  auto* p = static_cast<PipelineState*>(o);
  if (!p->compute) return nullptr;
  if (root_signature) *root_signature = p->root_signature;
  ID3D12PipelineState* host = p->host_compute.load(std::memory_order_acquire);
  if (!host && !p->compute_tried.load() && !p->compute_urgent.exchange(true)) {
    note_dispatched(p->compute_marker);  // for the next prebuild
    note_compute_title_root(p->root_signature, p->compute_marker);  // with the root signature it is dispatched with
    queue_host_compute(p, true);  // a dispatch waits
  }
  if (!host && p->compute_tried.load()) {
    note_wanted(p->compute_marker);  // tried, nothing made: not precompiled (or refused)
    // Not precompiled then: looked for again a while later (am-shaders serve may have made it).
    uint64_t missing = p->compute_missing_at.load();
    if (missing && GetTickCount64() >= missing + kMissingRetryMs && p->compute_missing_at.compare_exchange_strong(missing, 0)) {
      p->compute_done = false;
      p->compute_tried = false;
      p->compute_urgent = false;
    }
  }
  return host;
}

const HostSplit* host_compute_split(const void* object) {
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return nullptr;
  const auto* p = static_cast<const PipelineState*>(o);
  if (!p->compute || !p->host_compute.load(std::memory_order_acquire)) return nullptr;
  return p->split.get();
}

ID3D12PipelineState* host_compute_pipeline_waiting(const void* object, const void** root_signature, uint32_t max_ms) {
  ID3D12PipelineState* host = host_compute_pipeline(object, root_signature);
  if (host) return host;
  Object* o = object_of_kind(object, pipeline_kind());
  if (!o) return nullptr;
  auto* p = static_cast<PipelineState*>(o);
  if (!p->compute) return nullptr;
  const ULONGLONG start = GetTickCount64();
  // Queued (urgently, by host_compute_pipeline) or being made: wait for the job to finish, at
  // most `max_ms` from the first dispatch that waited for this pipeline. Dispatches are made
  // while the title records its lists, on its own threads: a longer stall stops its main loop,
  // and its watchdog ends the run after 30 s without progress.
  uint64_t since = 0;
  p->compute_wait_since.compare_exchange_strong(since, start);
  const uint64_t until = (since ? since : start) + max_ms;
  while (!(host = p->host_compute.load(std::memory_order_acquire)) && !p->compute_done.load() && GetTickCount64() < until) {
    Sleep(2);
  }
  const ULONGLONG took = GetTickCount64() - start;
  static std::atomic<int> told{0};
  if (took >= 500 && told.fetch_add(1, std::memory_order_relaxed) < 24) {
    logf("gpu: a dispatch waited %llu ms for its host pipeline (%s)", static_cast<unsigned long long>(took),
         host ? "made" : p->compute_done.load() ? "nothing made" : "still not made: skipped");
  }
  return host;
}

HRESULT create_compute_pipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, uint64_t extra0, uint64_t extra1,
                                const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (!desc || !desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) return E_INVALIDARG;
  PipelineState* p = new_pipeline("CreateComputePipelineStateX", reinterpret_cast<Object*>(desc->pRootSignature));
  add_shader(p, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, desc->CS);
  p->extra[0] = extra0;
  p->extra[1] = extra1;
  p->compute = true;
  // Where its root parameters arrive, from its program's record (as DeserializeComputePipelineStateX
  // pipelines have it from their metadata). Without it they went from s8 on as for merged stages, and a
  // program reading its constants' address from s[0..1] read zeros: a copy loop with a step of 0
  // spun 2 s on every call, 92 % of the GPU's time in the world.
  {
    std::string error;
    const auto c = shader::parse_container(p->shaders[0].bytecode, error);
    const shader::Part* part = c ? c->find("DXIL") : nullptr;
    const auto console = part ? shader::read_console_shader(part->data, error) : std::nullopt;
    if (console) {
      for (const shader::NativeBlob& b : console->blobs) {
        for (const shader::NativeProgram& prog : b.programs) {
          if (prog.stage != shader::HwStage::Cs || !p->compute_layout.empty()) continue;
          for (int i = 0; i < 3; ++i) p->console_threads[i] = prog.cs_threads[i];
          for (const shader::RootArrival& r : prog.root_layout) {
            if (r.root == 4) continue;  // a static sampler: no user data
            bool seen = false;
            for (const UserSlot& x : p->compute_layout) seen = seen || (x.root == r.root && x.user == r.user && x.slot == r.slot);
            if (!seen) p->compute_layout.push_back(UserSlot{r.root, r.user, r.slot, r.sgprs});
          }
        }
      }
    }
  }
  start_host_compute(p, program_marker(p->shaders[0].bytecode, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS));
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    const Shader& cs = p->shaders[0];
    logf("d3d12x: compute pipeline (root signature %p, %zu bytes of shader, hash %s, extra %llx %llx) = %p",
         static_cast<void*>(p->root_signature), cs.bytecode.size(), container_hash(cs.bytecode.data(), cs.bytecode.size()).c_str(),
         static_cast<unsigned long long>(extra0), static_cast<unsigned long long>(extra1), static_cast<void*>(p));
  }
  *out = p;
  return S_OK;
}

HRESULT create_pipeline_from_stream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (!desc || !desc->pPipelineStateSubobjectStream || !desc->SizeInBytes) return E_INVALIDARG;
  const auto* stream = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
  PipelineState* p = new_pipeline("CreatePipelineState", nullptr);
  std::string types;
  size_t at = 0;
  // The host description, with D3D12's defaults where the stream says nothing.
  D3D12_GRAPHICS_PIPELINE_STATE_DESC host{};
  host.SampleMask = UINT_MAX;
  host.SampleDesc.Count = 1;
  host.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, 0,
                          D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  for (auto& rt : host.BlendState.RenderTarget) rt = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
                                                      D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
                                                      D3D12_COLOR_WRITE_ENABLE_ALL};
  host.DepthStencilState.DepthEnable = TRUE;
  host.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  host.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  host.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  std::vector<std::string> names;
  names.reserve(32);
  const auto read = [&](auto& value) { std::memcpy(&value, stream + at + data_offset<std::remove_reference_t<decltype(value)>>(), sizeof value); };
  while (at + sizeof(UINT) <= desc->SizeInBytes) {
    uint32_t console_type = 0;
    std::memcpy(&console_type, stream + at, sizeof console_type);
    const uint32_t type = host_subobject(console_type);
    const size_t size = subobject_size(type);
    types += (types.empty() ? "" : " ") + std::to_string(console_type);
    if (!size || at + size > desc->SizeInBytes) {
      if (!size) types += "?";  // a type we do not know: the rest of the stream is not read
      break;
    }
    if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
      Object* rs = nullptr;
      std::memcpy(&rs, stream + at + data_offset<ID3D12RootSignature*>(), sizeof rs);
      if (rs && is_object(rs) && !p->root_signature) {
        p->root_signature = rs;
        add_ref(rs);
      }
    } else if (is_shader(type)) {
      D3D12_SHADER_BYTECODE b{};
      std::memcpy(&b, stream + at + data_offset<D3D12_SHADER_BYTECODE>(), sizeof b);
      add_shader(p, type, b);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
      read(host.BlendState);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK) {
      read(host.SampleMask);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
      read(host.RasterizerState);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
      read(host.DepthStencilState);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
      D3D12_DEPTH_STENCIL_DESC1 d1{};
      read(d1);
      std::memcpy(&host.DepthStencilState, &d1, sizeof host.DepthStencilState);  // the same fields, then DepthBoundsTestEnable
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
      D3D12_INPUT_LAYOUT_DESC il{};
      read(il);
      for (UINT k = 0; il.pInputElementDescs && k < il.NumElements && k < 32; ++k) {
        D3D12_INPUT_ELEMENT_DESC e = il.pInputElementDescs[k];
        names.emplace_back(e.SemanticName ? e.SemanticName : "");
        elements.push_back(e);
      }
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE) {
      read(host.IBStripCutValue);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
      read(host.PrimitiveTopologyType);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
      D3D12_RT_FORMAT_ARRAY f{};
      read(f);
      host.NumRenderTargets = std::min<UINT>(f.NumRenderTargets, 8);
      for (UINT k = 0; k < host.NumRenderTargets; ++k) host.RTVFormats[k] = f.RTFormats[k];
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
      read(host.DSVFormat);
    } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) {
      read(host.SampleDesc);
      host.SampleDesc = {1, 0};  // the host's targets are single-sampled (host_texture)
    }
    at += size;
  }
  // The console's rect-list topology type (19; draws use topology 17): triangles, each made a
  // rectangle by a geometry shader.
  constexpr uint32_t kRectListType = 19;
  const bool rect_list = host.PrimitiveTopologyType == static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(kRectListType);
  if (rect_list) host.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  if (host.PrimitiveTopologyType < D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT || host.PrimitiveTopologyType > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("d3d12x: a stream pipeline's topology type %u", static_cast<unsigned>(host.PrimitiveTopologyType));
    }
  }
  // The host pipeline, when every shader has been compiled ahead of time; else draws try again.
  p->stream = std::make_unique<StreamHost>();
  p->stream->desc = host;
  p->stream->elements = std::move(elements);
  p->stream->names = std::move(names);
  p->stream->rect_list = rect_list;
  {
    std::lock_guard g(p->stream->lock);
    make_stream_host(p);
  }
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("d3d12x: CreatePipelineState(%zu bytes of stream: subobjects %s; %zu shaders) = %p", desc->SizeInBytes,
         types.c_str(), p->shaders.size(), static_cast<void*>(p));
  }
  *out = p;
  return S_OK;
}

namespace {

// The stage a shader container holds, by its DXIL part's program header (kind << 16 | version),
// as a stream subobject type; 0 when unknown.
uint32_t container_stage(const uint8_t* b, size_t size) {
  auto u32 = [&](size_t at) {
    uint32_t v = 0;
    if (at + 4 <= size) std::memcpy(&v, b + at, 4);
    return v;
  };
  const uint32_t parts = u32(28);
  for (uint32_t i = 0; i < parts && i < 64; ++i) {
    const uint32_t at = u32(32 + size_t{i} * 4);
    if (u32(at) == 0x4C495844) {  // "DXIL"
      switch (u32(at + 8) >> 16) {
        case 0: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
        case 1: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
        case 2: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS;
        case 3: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS;
        case 4: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS;
        case 5: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
        case 13: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
        case 14: return D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
        default: return 0;
      }
    }
  }
  return 0;
}

bool read_guarded(const void* from, void* to, size_t size) {
  __try {
    std::memcpy(to, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// A shader container at `address`, if there is one: its bytes.
bool container_at(uint64_t address, std::vector<uint8_t>& out) {
  if (address < 0x10000 || (address & 3)) return false;
  uint32_t head[8] = {};
  if (!read_guarded(reinterpret_cast<const void*>(address), head, sizeof head) || head[0] != 0x43425844) return false;  // "DXBC"
  const uint32_t size = head[6];
  if (size < 32 || size > (64u << 20)) return false;
  out.resize(size);
  return read_guarded(reinterpret_cast<const void*>(address), out.data(), size);
}

// The console's pipeline descriptions are not read yet, but their shaders can be found: pointers
// to shader containers in the description's first 32 words, or one pointer further.
void find_shaders(PipelineState* p, const void* desc) {
  uint64_t words[32] = {};
  if (!desc || !read_guarded(desc, words, sizeof words)) return;
  std::vector<uint8_t> bytes;
  auto take = [&](uint64_t address) {
    if (!container_at(address, bytes)) return false;
    for (const Shader& s : p->shaders) {
      if (s.bytecode == bytes) return true;
    }
    p->shaders.push_back({container_stage(bytes.data(), bytes.size()), bytes});
    return true;
  };
  for (uint64_t w : words) {
    if (take(w)) continue;
    uint64_t inner[8] = {};
    if (w >= 0x10000 && !(w & 7) && read_guarded(reinterpret_cast<const void*>(w), inner, sizeof inner)) {
      for (uint64_t v : inner) take(v);
    }
  }
}

// A console GPU program begins with a 24-byte marker: two VOP3 v_nops with literals.
bool is_console_program(const uint8_t* b, size_t size) {
  if (size < 24) return false;
  uint32_t w[6];
  std::memcpy(w, b, sizeof w);
  return (w[0] & 0xFFFF0000u) == 0xD5800000u && (w[3] & 0xFFFF0000u) == 0xD5800000u;
}

uint64_t fnv1a(const uint8_t* b, size_t size, uint64_t h = 0xCBF29CE484222325ull) {
  for (size_t i = 0; i < size; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
  return h;
}

// The second metadata block of a slot 57 pipeline holds its input layout: at 0x4C the count, then
// for each element its semantic name (a length, then the bytes with their NUL) and the six fields
// of a D3D12_INPUT_ELEMENT_DESC after it (index, format, slot, offset, class, step rate).
void read_input_layout(const std::vector<uint8_t>& b, ConsolePipeline& c) {
  const auto u32 = [&](size_t at) {
    uint32_t v = 0;
    std::memcpy(&v, b.data() + at, 4);
    return v;
  };
  if (b.size() < 0x50) return;
  const uint32_t count = u32(0x4C);
  size_t at = 0x50;
  if (count > 32) return;
  for (uint32_t k = 0; k < count; ++k) {
    if (at + 4 > b.size()) return;
    const uint32_t len = u32(at);
    at += 4;
    if (!len || len > 64 || at + len + 24 > b.size()) return;
    c.names.emplace_back(reinterpret_cast<const char*>(b.data() + at), strnlen(reinterpret_cast<const char*>(b.data() + at), len));
    at += len;
    D3D12_INPUT_ELEMENT_DESC e{};
    e.SemanticIndex = u32(at);
    e.Format = static_cast<DXGI_FORMAT>(u32(at + 4));
    e.InputSlot = u32(at + 8);
    e.AlignedByteOffset = u32(at + 12);
    e.InputSlotClass = static_cast<D3D12_INPUT_CLASSIFICATION>(u32(at + 16));
    e.InstanceDataStepRate = u32(at + 20);
    at += 24;
    c.elements.push_back(e);
  }
  c.layout_ok = true;
}

// An AMD blend control (CB_BLENDn_CONTROL) as D3D12's: factors, functions, separate alpha, enable.
D3D12_BLEND blend_factor(uint32_t f, bool alpha) {
  switch (f) {
    case 0: return D3D12_BLEND_ZERO;
    case 1: return D3D12_BLEND_ONE;
    case 2: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 3: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 4: return D3D12_BLEND_SRC_ALPHA;
    case 5: return D3D12_BLEND_INV_SRC_ALPHA;
    case 6: return D3D12_BLEND_DEST_ALPHA;
    case 7: return D3D12_BLEND_INV_DEST_ALPHA;
    case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 10: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 13: case 19: return D3D12_BLEND_BLEND_FACTOR;
    case 14: case 20: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 15: return alpha ? D3D12_BLEND_SRC1_ALPHA : D3D12_BLEND_SRC1_COLOR;
    case 16: return alpha ? D3D12_BLEND_INV_SRC1_ALPHA : D3D12_BLEND_INV_SRC1_COLOR;
    case 17: return D3D12_BLEND_SRC1_ALPHA;
    case 18: return D3D12_BLEND_INV_SRC1_ALPHA;
    default: return D3D12_BLEND_ONE;
  }
}
D3D12_BLEND_OP blend_op(uint32_t f) {
  switch (f) {
    case 1: return D3D12_BLEND_OP_SUBTRACT;
    case 2: return D3D12_BLEND_OP_MIN;
    case 3: return D3D12_BLEND_OP_MAX;
    case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
    default: return D3D12_BLEND_OP_ADD;
  }
}
D3D12_RENDER_TARGET_BLEND_DESC blend_of(uint32_t v) {
  D3D12_RENDER_TARGET_BLEND_DESC d{FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE,
                                   D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  if (!((v >> 30) & 1)) return d;
  const bool separate = (v >> 29) & 1;
  d.BlendEnable = TRUE;
  d.SrcBlend = blend_factor(v & 31, false);
  d.BlendOp = blend_op((v >> 5) & 7);
  d.DestBlend = blend_factor((v >> 8) & 31, false);
  d.SrcBlendAlpha = blend_factor(separate ? (v >> 16) & 31 : v & 31, true);
  d.BlendOpAlpha = blend_op(separate ? (v >> 21) & 7 : (v >> 5) & 7);
  d.DestBlendAlpha = blend_factor(separate ? (v >> 24) & 31 : (v >> 8) & 31, true);
  return d;
}

// The register packet's render-state group, in the order the console keeps it: depth control,
// stencil control, the two stencil reference/mask words, a word, the target mask, then
// CB_BLEND0..7_CONTROL. It starts at +0xB8, or at +0x10C in the longer packets (more registers
// ahead of it: the pipelines that write depth). Both stencil words carry the same op value byte,
// which tells the group is there. Ahead of it, at the same distance in both (ref
// lobomfz--victory-xmem, victory-shader native.rs `header`): PA_CL_CLIP_CNTL (-0x1C),
// PA_SU_SC_MODE_CNTL (-0x18) and the polygon offset's clamp, scale and units (-0xC, -8, -4).
// Over 36,320 of the title's packets (run 110's cache): back faces culled in 45%, a polygon
// offset in 5% (the shadows': clamp 0.003, scale 29.0), depth clipping off in 3.5%.
void read_render_state(const std::vector<uint8_t>& packet, ConsolePipeline& c) {
  const size_t base = packet.size() >= 448 ? 0x10C : 0xB8;
  uint32_t r[14] = {};
  if (packet.size() >= base + sizeof r) std::memcpy(r, packet.data() + base, sizeof r);
  if (packet.size() < base + sizeof r || (r[2] >> 24) != (r[3] >> 24)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu: a register packet of %zu bytes without its render-state group where expected", packet.size());
    if (packet.size() >= 0xF0) std::memcpy(c.blend, packet.data() + 0xD0, sizeof c.blend);
    return;
  }
  c.depth_control = r[0];
  c.stencil_control = r[1];
  c.stencil_masks = r[2];
  c.stencil_masks_bf = r[3];
  c.target_mask = r[5];
  std::memcpy(c.blend, r + 6, sizeof c.blend);
  std::memcpy(&c.color_control, packet.data() + base - 0x3C, 4);
  std::memcpy(&c.clip_control, packet.data() + base - 0x1C, 4);
  std::memcpy(&c.mode_control, packet.data() + base - 0x18, 4);
  std::memcpy(&c.offset_clamp, packet.data() + base - 0xC, 4);
  std::memcpy(&c.offset_scale, packet.data() + base - 8, 4);
  std::memcpy(&c.offset_units, packet.data() + base - 4, 4);
  c.has_depth_regs = true;
}

// A console pipeline's rasterizer state for a draw with `depth` bound: a derived pipeline's
// D3D12 state, or its registers (AMD's field layouts; the polygon offset as AMD's drivers
// program it from D3D12's, ref GPUOpen PAL: scale = SlopeScaledDepthBias x 16, the hardware's
// 1/16 on the depth slopes; offset = DepthBias in the depth format's units; the title's packets
// agree: scale 16.0 with offset 1.0, D3D12's bias 1 and slope 1). Without the registers: none
// culled, as before them.
D3D12_RASTERIZER_DESC rasterizer_of(const ConsolePipeline& c, DXGI_FORMAT depth) {
  D3D12_RASTERIZER_DESC r{D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, 0,
                          D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  if (c.has_raster_desc) {
    r = c.raster_desc;
    r.MultisampleEnable = FALSE;  // the host's targets are single-sampled (host_texture)
    r.ForcedSampleCount = 0;
  } else if (c.has_depth_regs) {
    const uint32_t m = c.mode_control;
    // CULL_FRONT and CULL_BACK (both: no triangle drawn, which D3D12 cannot say; never seen in
    // the title's packets), FACE (0: counter-clockwise is the front, as D3D12's flag says it).
    r.CullMode = (m & 3) == 1 ? D3D12_CULL_MODE_FRONT : (m & 3) == 2 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    r.FrontCounterClockwise = ((m >> 2) & 1) == 0;
    // POLY_OFFSET_FRONT_ENABLE and _BACK_ENABLE (set together in every packet of the title's).
    if ((m >> 11) & 3) {
      r.DepthBias = static_cast<INT>(std::lround(c.offset_units));
      r.SlopeScaledDepthBias = c.offset_scale / 16.0f;
      r.DepthBiasClamp = c.offset_clamp;
    }
    // ZCLIP_NEAR_DISABLE and ZCLIP_FAR_DISABLE (bits 26, 27; set together in every packet).
    r.DepthClipEnable = ((c.clip_control >> 26) & 3) == 0;
    // Also POLY_MODE (bits 3-4: other than solid; never seen in the title's packets).
    if ((m & 3) == 3 || ((m >> 3) & 3) || (((m >> 11) & 3) && ((m >> 11) & 3) != 3) || (((c.clip_control >> 26) & 3) % 3)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("gpu: a console pipeline's rasterizer registers D3D12 has no state for: PA_SU_SC_MODE_CNTL 0x%08x, PA_CL_CLIP_CNTL 0x%08x", m,
             c.clip_control);
      }
    }
  }
  if (depth == DXGI_FORMAT_UNKNOWN) {
    // No depth bound: the bias does nothing (and one host pipeline serves the state either way).
    r.DepthBias = 0;
    r.SlopeScaledDepthBias = r.DepthBiasClamp = 0.0f;
  } else if (depth == DXGI_FORMAT_D24_UNORM_S8_UINT) {
    // The console's 16-bit depth with stencil (118), 24-bit here: its bias units (2^-16) are 256 of
    // ours (2^-24).
    r.DepthBias = static_cast<INT>(std::clamp<int64_t>(int64_t{r.DepthBias} * 256, INT32_MIN, INT32_MAX));
  }
  return r;
}

// DB_STENCIL_CONTROL's 4-bit ops: keep, zero, ones, replace (test value, op value), add and
// subtract clamped, invert, add and subtract wrapped, then logic ops D3D12 has none of.
D3D12_STENCIL_OP stencil_op(uint32_t v) {
  switch (v & 15) {
    case 1: return D3D12_STENCIL_OP_ZERO;
    case 3:
    case 4: return D3D12_STENCIL_OP_REPLACE;
    case 5: return D3D12_STENCIL_OP_INCR_SAT;
    case 6: return D3D12_STENCIL_OP_DECR_SAT;
    case 7: return D3D12_STENCIL_OP_INVERT;
    case 8: return D3D12_STENCIL_OP_INCR;
    case 9: return D3D12_STENCIL_OP_DECR;
    default: return D3D12_STENCIL_OP_KEEP;
  }
}

// The registers' compare functions (never, less, equal, less-equal, greater, not-equal,
// greater-equal, always) in D3D12's order, one up.
D3D12_COMPARISON_FUNC compare_of(uint32_t v) { return static_cast<D3D12_COMPARISON_FUNC>((v & 7) + 1); }

// A console pipeline's depth-stencil state for a draw with `depth` bound (off without one).
// The frame lab's "depth-always <text>" (replay.cpp): pipelines whose description holds the text
// are made with the depth test "always" (to tell whether a pass draws nothing because of it).
void lab_depth_override(PipelineState* owner, D3D12_DEPTH_STENCIL_DESC& d) {
  std::string text;
  {
    std::lock_guard g(g_lab_depth_lock);
    text = g_lab_depth_always;
  }
  if (text.empty() || describe_pipeline(owner).find(text) == std::string::npos) return;
  d.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
}

D3D12_DEPTH_STENCIL_DESC depth_stencil_of(const ConsolePipeline& c, DXGI_FORMAT depth) {
  D3D12_DEPTH_STENCIL_DESC d{};
  d.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  d.FrontFace = d.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
  // AMERICAS_NO_CONSOLE_DEPTH=1 (diagnosis): console pipelines draw with depth off, as before.
  static const bool off = GetEnvironmentVariableA("AMERICAS_NO_CONSOLE_DEPTH", nullptr, 0) != 0;
  if (depth == DXGI_FORMAT_UNKNOWN || off) return d;
  if (c.has_depth_desc) return c.depth_desc;
  if (!c.has_depth_regs) return d;
  D3D12_DEPTH_STENCIL_DESC r = console_depth_stencil(c.depth_control, c.stencil_control, c.stencil_masks);
  // AMERICAS_D16S8_ALWAYS=1 (diagnosis): passes into the console's 16-bit depth with stencil
  // (24-bit here) that test "equal" test "always" (is the light passes' depth test what stops them).
  static const bool always = GetEnvironmentVariableA("AMERICAS_D16S8_ALWAYS", nullptr, 0) != 0;
  if (always && depth == DXGI_FORMAT_D24_UNORM_S8_UINT && r.DepthFunc == D3D12_COMPARISON_FUNC_EQUAL) r.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  return r;
}

}  // namespace

D3D12_DEPTH_STENCIL_DESC console_depth_stencil(uint32_t dc, uint32_t sc, uint32_t stencil_masks) {
  D3D12_DEPTH_STENCIL_DESC d{};
  d.DepthEnable = (dc >> 1) & 1;
  d.DepthWriteMask = d.DepthEnable && ((dc >> 2) & 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
  d.DepthFunc = compare_of(dc >> 4);
  d.StencilEnable = dc & 1;
  d.StencilReadMask = static_cast<UINT8>(stencil_masks >> 8);
  d.StencilWriteMask = static_cast<UINT8>(stencil_masks >> 16);
  d.FrontFace = {stencil_op(sc), stencil_op(sc >> 8), stencil_op(sc >> 4), compare_of(dc >> 8)};
  d.BackFace = (dc >> 7) & 1 ? D3D12_DEPTH_STENCILOP_DESC{stencil_op(sc >> 12), stencil_op(sc >> 20), stencil_op(sc >> 16), compare_of(dc >> 20)}
                             : d.FrontFace;
  // (census) Stencil writes D3D12 has no operation for: the console's ONES (2), REPLACE_OP (4) and
  // the bitwise operations with the operation value (10-15: the GDK's D3D12XBOX_STENCIL_OP_AND to
  // _XNOR), or increments by an operation value other than 1 (DB_STENCILREFMASK bits 24-31; ref
  // lobomfz--victory-xmem refuses both). Each register set said once.
  if (d.StencilEnable) {
    const uint32_t faces = (dc >> 7) & 1 ? 6u : 3u;
    bool other = false, step = false;
    for (uint32_t k = 0; k < faces; ++k) {
      const uint32_t op = (sc >> (4 * k)) & 15;
      other = other || op == 2 || op == 4 || op >= 10;
      step = step || ((op == 5 || op == 6 || op == 8 || op == 9) && (stencil_masks >> 24) != 1);
    }
    if (other || step) {
      static std::mutex lock;
      static std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
      std::lock_guard g(lock);
      if (seen.size() < 32 && seen.insert({dc, sc, stencil_masks}).second) {
        logf("gpu: a console pipeline's stencil writes %s: DB_DEPTH_CONTROL 0x%08x, DB_STENCIL_CONTROL 0x%08x, DB_STENCILREFMASK 0x%08x",
             other ? "with an operation D3D12 has none of (read as keep or replace)" : "step by an operation value other than 1", dc, sc,
             stencil_masks);
      }
    }
  }
  return d;
}

namespace {

// Each target's write mask from CB_TARGET_MASK (4 bits a target), unless a derived pipeline's
// blend state gave its own. CB_COLOR_CONTROL's MODE (bits 4-6) 0 is CB_DISABLE: the color block
// is off and no target is written, whatever the mask says. In a census of 40,000 of the title's
// pipelines, 1,802 have it, 1,333 of them with the mask 0xffffffff: depth-only passes, which drew
// into the bound targets here before. ref lobomfz--victory-xmem refuses every mode but normal.
void apply_target_mask(const ConsolePipeline& c, D3D12_BLEND_DESC& b) {
  if (!c.has_depth_regs || c.has_blend_desc) return;
  const uint32_t mask = ((c.color_control >> 4) & 7) == 0 ? 0 : c.target_mask;
  for (int k = 0; k < 8; ++k) b.RenderTarget[k].RenderTargetWriteMask = static_cast<UINT8>((mask >> (4 * k)) & 0xF);
}

// The shader kind in a DXIL container's program header (0 pixel, 1 vertex, ...); -1 without one.
int dxil_kind(const std::vector<uint8_t>& dxil) {
  std::string error;
  const auto c = shader::parse_container(dxil, error);
  const shader::Part* part = c ? c->find("DXIL") : nullptr;
  if (!part || part->data.size() < 4) return -1;
  uint32_t version = 0;
  std::memcpy(&version, part->data.data(), 4);
  return static_cast<int>(version >> 16);
}

// A stage's outputs (OSG1) or inputs (ISG1), from its DXIL's signature: semantic names, indices,
// system values, registers, component types (D3D's: 1 uint, 2 int, 3 float, 4 to 6 their 16-bit
// forms), minimum precisions and the components each takes, in order, a register row each; empty
// when it cannot be read. Translated programs declare every one as a float4; lifted programs
// declare them as the game's source did (narrower, packed two to a register, integers, halves).
struct SignatureElement {
  std::string name;
  uint32_t index = 0, system_value = 0, reg = 0, type = 3, min_precision = 0;
  uint8_t mask = 0xF;
};
std::vector<SignatureElement> signature(const std::vector<uint8_t>& dxil, const char* tag) {
  std::vector<SignatureElement> out;
  std::string error;
  const auto c = shader::parse_container(dxil, error);
  const shader::Part* part = c ? c->find(tag) : nullptr;
  if (!part || part->data.size() < 8) return out;
  const auto& d = part->data;
  const auto u32 = [&](size_t at) {
    uint32_t v = 0;
    if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4);
    return v;
  };
  const uint32_t count = u32(0), first = u32(4);
  for (uint32_t k = 0; k < count && k < 32; ++k) {
    const size_t at = first + size_t{k} * 32;  // stream, name, index, system value, type, register, masks, precision
    if (at + 32 > d.size()) return {};
    SignatureElement e;
    const uint32_t name_at = u32(at + 4);
    if (name_at >= d.size()) return {};
    e.name.assign(reinterpret_cast<const char*>(d.data() + name_at), strnlen(reinterpret_cast<const char*>(d.data() + name_at), d.size() - name_at));
    e.index = u32(at + 8);
    e.system_value = u32(at + 12);
    e.type = u32(at + 16);
    e.reg = u32(at + 20);
    e.mask = d[at + 24];
    e.min_precision = u32(at + 28);
    out.push_back(std::move(e));
  }
  return out;
}
std::vector<SignatureElement> output_signature(const std::vector<uint8_t>& dxil) { return signature(dxil, "OSG1"); }

// Whether a mesh program declares its outputs packed (shader::mesh_output_width: more than fit
// as float4s): a pixel program then takes its linked variant.
bool mesh_outputs_packed(const std::vector<uint8_t>& ms) {
  size_t outputs = 0;
  for (const SignatureElement& e : signature(ms, "OSG1")) outputs += e.system_value == 0;
  return 1 + outputs > shader::kMeshFloat4Rows;
}

// Whether the pixel stage's inputs sit in the registers (and components) the vertex stage writes
// them to. The translator packs each stage's own signature in order, so a pixel program that
// reads fewer of the vertex program's outputs (a gap) has the later ones in other registers, and
// the host refuses to link the two. Semantic names compare as D3D12 compares them, in any case.
bool same_name(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }
bool same_element(const SignatureElement& o, const SignatureElement& in) {
  return o.system_value == in.system_value && (in.system_value == 1 || (same_name(o.name, in.name) && o.index == in.index));
}
bool stages_link(const std::vector<SignatureElement>& outputs, const std::vector<SignatureElement>& inputs) {
  for (const SignatureElement& in : inputs) {
    if (in.system_value > 1) continue;  // made by the rasterizer (front face, sample index, ...)
    const auto it = std::find_if(outputs.begin(), outputs.end(), [&](const SignatureElement& o) { return same_element(o, in); });
    if (it == outputs.end() || it->reg != in.reg || (in.mask & ~it->mask) != 0) return false;
  }
  return true;
}

// A stage's signature elements as HLSL declares them, for the geometry shader between two stages
// to take and give exactly what they do: from the container's PSV0 (each element's rows, columns
// and interpolation, as the stage's own compile declared it) with its component type and minimum
// precision from the signature part (its rows). DXC packs a geometry shader's elements declared
// so in the registers and components the stage has them (min16float without 16-bit types is
// what the lifted programs' halves are: component type 6, minimum precision 1). Empty when PSV0
// holds no signature (then the caller declares float4s, the translated programs' form).
struct HlslField {
  std::string scalar, modifier, semantic;  // "min16float", "nointerpolation ", "TEXCOORD3"
  uint32_t rows = 1, cols = 4, kind = 0;   // kind: PSV0's semantic kind (0 a parameter, 3 the position)
  bool native16 = false;                   // a 16-bit type of its own (needs -enable-16bit-types)
  std::string type() const { return scalar + (cols > 1 ? std::to_string(cols) : ""); }
};
std::vector<HlslField> hlsl_fields(const std::vector<uint8_t>& dxil, bool outputs) {
  std::vector<HlslField> out;
  std::string error;
  const auto c = shader::parse_container(dxil, error);
  const shader::Part* psv0 = c ? c->find("PSV0") : nullptr;
  shader::LiftInfo info;
  if (!psv0 || !shader::read_psv0_signatures(psv0->data, info, error)) return out;
  const std::vector<SignatureElement> rows = signature(dxil, outputs ? "OSG1" : "ISG1");
  for (const shader::dxil::SigElement& e : outputs ? info.outputs : info.inputs) {
    if (e.row < 0) continue;  // no register: the stage neither writes nor reads it
    const auto row = std::find_if(rows.begin(), rows.end(), [&](const SignatureElement& r) {
      return r.index == e.index && (same_name(r.name, e.name) || (e.kind == 3 && r.system_value == 1));
    });
    if (row == rows.end()) return {};
    HlslField f;
    static const char* const kMinimum[] = {nullptr, "min16float", "min10float", nullptr, "min16int", "min16uint"};
    static const char* const kType[] = {nullptr, "uint", "int", "float", "uint16_t", "int16_t", "float16_t", "uint64_t", "int64_t", "double"};
    if (row->min_precision && row->min_precision < 6 && kMinimum[row->min_precision]) {
      f.scalar = kMinimum[row->min_precision];
    } else if (row->type >= 1 && row->type <= 9) {
      f.scalar = kType[row->type];
      f.native16 = row->type >= 4 && row->type <= 6;
    } else {
      return {};
    }
    static const char* const kInterpolation[] = {"", "nointerpolation ", "", "centroid ", "noperspective ", "noperspective centroid ", "sample ", "noperspective sample "};
    f.modifier = e.interp < 8 ? kInterpolation[e.interp] : "";
    f.rows = std::max<uint32_t>(e.rows, 1);
    f.cols = std::clamp<uint32_t>(e.cols, 1, 4);
    f.kind = e.kind;
    f.semantic = e.kind && e.index == 0 ? e.name : e.name + std::to_string(e.index);
    out.push_back(std::move(f));
  }
  return out;
}

// Whether `inputs` read only what `outputs` write, register for register (D3D12's linkage rule
// between stages); `what` says the first that does not.
bool signatures_link(const std::vector<SignatureElement>& outputs, const std::vector<SignatureElement>& inputs, std::string& what) {
  for (const SignatureElement& in : inputs) {
    if (in.system_value > 1 && in.system_value != 2 && in.system_value != 3) continue;  // made by the rasterizer
    const auto it = std::find_if(outputs.begin(), outputs.end(), [&](const SignatureElement& o) { return same_element(o, in); });
    if (it == outputs.end() || it->reg != in.reg || (in.mask & ~it->mask) != 0) {
      char text[160];
      std::snprintf(text, sizeof text, "%s%u reads r%u mask %x, written %s r%u mask %x", in.name.c_str(), in.index, in.reg, in.mask,
                    it == outputs.end() ? "nowhere:" : "at", it == outputs.end() ? 0u : it->reg, it == outputs.end() ? 0u : it->mask);
      what = text;
      return false;
    }
  }
  return true;
}

// An expression of `from` (a field declared as `s`) as a field declared as `d`: widened to four
// components, its scalars changed (the bits between 32-bit scalars, as the hardware passes a
// parameter on; the value otherwise), then narrowed.
std::string converted(const std::string& from, const HlslField& s, const HlslField& d) {
  if (s.scalar == d.scalar && s.cols == d.cols) return from;
  static const char* const kPad[] = {"", ", 0, 0, 0", ", 0, 0", ", 0", ""};
  std::string wide = s.cols >= 4 ? from : s.scalar + "4(" + from + kPad[s.cols] + ")";
  const auto bits32 = [](const std::string& t) { return t == "float" || t == "int" || t == "uint"; };
  if (s.scalar != d.scalar) wide = bits32(s.scalar) && bits32(d.scalar) ? "as" + d.scalar + "(" + wide + ")" : "(" + d.scalar + "4)(" + wide + ")";
  static const char* const kSwizzle[] = {"", ".x", ".xy", ".xyz", ""};
  return d.cols >= 4 ? wide : "(" + wide + ")" + kSwizzle[d.cols];
}

// The geometry shader as DXIL of our own (shader::dxil) rather than compiled from HLSL: its input
// signature is the vertex program's outputs element for element (PSV0's names, rows, columns,
// places, component types, interpolation), so it takes exactly what the vertex program writes,
// where it writes it; its outputs are the same elements (a rect list), or the pixel program's
// inputs where the pixel program reads them (stages that do not link: relink), each made of the
// vertex output it pairs with by position. No HLSL declaration packs a signature so for every
// lifted program: their halves are minimum precision (min16float, which D3D12 must see on both
// sides) packed as native halves (a 32-bit float never shares a register with one), and DXC's
// minimum-precision packing puts a float next to a half3. Empty with `error` when it cannot be
// made (no PSV0 signature: the translated programs' old containers).
std::vector<uint8_t> geometry_dxil(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool rect_list, bool relink,
                                   std::string& error) {
  namespace dx = shader::dxil;
  const auto elements = [](const std::vector<uint8_t>& dxil, bool outputs, std::vector<dx::SigElement>& out) {
    std::string why;
    const auto c = shader::parse_container(dxil, why);
    const shader::Part* part = c ? c->find("PSV0") : nullptr;
    shader::LiftInfo info;
    if (!part || !shader::read_psv0_signatures(part->data, info, why)) return false;
    for (const dx::SigElement& e : outputs ? info.outputs : info.inputs) {
      if (e.row >= 0) out.push_back(e);  // (no register: not written or read)
    }
    return !out.empty();
  };
  std::vector<dx::SigElement> vout, pin;
  if (!elements(vs, true, vout)) {
    error = "the vertex program's PSV0 lists no outputs";
    return {};
  }
  if (relink && !elements(ps, false, pin)) {
    error = "the pixel program's PSV0 lists no inputs";
    return {};
  }
  dx::Module m;
  // DXIL's component types: 9 f32, 8 f16, 5 u32, 4 i32, 3 u16, 2 i16.
  const auto type_for = [&](uint8_t comp) {
    return comp == 9 ? m.f32() : comp == 8 ? m.f16() : comp == 5 || comp == 4 ? m.i32() : comp == 3 || comp == 2 ? m.i16() : dx::kNone;
  };
  size_t position = SIZE_MAX;
  for (size_t k = 0; k < vout.size(); ++k) {
    if (type_for(vout[k].comp) == dx::kNone) {
      error = "a vertex output of component type " + std::to_string(vout[k].comp);
      return {};
    }
    if (vout[k].kind == 3 && vout[k].comp == 9 && vout[k].cols == 4 && position == SIZE_MAX) position = k;
  }
  if (position == SIZE_MAX) {
    error = "no position among the vertex outputs";
    return {};
  }
  // The outputs, and the vertex output each is made of (-1: zeros).
  std::vector<dx::SigElement> outs;
  std::vector<int> from;
  if (!relink) {
    outs = vout;
    for (size_t k = 0; k < vout.size(); ++k) from.push_back(static_cast<int>(k));
  } else {
    std::vector<int> parameters;  // the vertex outputs that are not the position, in order
    for (size_t k = 0; k < vout.size(); ++k) {
      if (vout[k].kind != 3) parameters.push_back(static_cast<int>(k));
    }
    size_t next = 0;
    int32_t free_row = 0;
    bool has_position = false;
    for (const dx::SigElement& e : pin) {
      free_row = std::max<int32_t>(free_row, e.row + e.rows);
      if (e.kind != 0 && e.kind != 3) continue;  // made by the rasterizer (front face, sample index, ...)
      if (type_for(e.comp) == dx::kNone) {
        error = "a pixel input of component type " + std::to_string(e.comp);
        return {};
      }
      outs.push_back(e);
      if (e.kind == 3) {
        from.push_back(static_cast<int>(position));
        has_position = true;
      } else {
        from.push_back(next < parameters.size() ? parameters[next++] : -1);
      }
    }
    if (!has_position) {  // the rasterizer needs it: after the pixel program's rows
      dx::SigElement p = vout[position];
      p.row = free_row;
      p.col = 0;
      outs.push_back(p);
      from.push_back(static_cast<int>(position));
    }
  }
  m.set_geometry(3, rect_list ? 4 : 3, 5);  // triangles in, a triangle strip out
  for (const dx::SigElement& e : vout) m.add_input(e);
  for (const dx::SigElement& e : outs) m.add_output(e);
  const dx::Type i32 = m.i32(), i8 = m.i8();
  // Each vertex's every input component: [vertex][element][row][column].
  using Element = std::vector<std::vector<dx::Value>>;
  std::vector<std::vector<Element>> in(3, std::vector<Element>(vout.size()));
  for (uint32_t n = 0; n < 3; ++n) {
    for (size_t k = 0; k < vout.size(); ++k) {
      const dx::SigElement& e = vout[k];
      const dx::Type t = type_for(e.comp);
      in[n][k].assign(e.rows, std::vector<dx::Value>(e.cols, dx::kNone));
      for (uint32_t r = 0; r < e.rows; ++r) {
        for (uint8_t c = 0; c < e.cols; ++c) {
          in[n][k][r][c] = m.dx_call(4, "loadInput", t, t, {i32, i32, i8, i32}, dx::Attr::ReadNone,
                                     {m.u32(static_cast<uint32_t>(k)), m.u32(r), m.u8(c), m.u32(n)});
        }
      }
    }
  }
  std::vector<std::vector<Element>> emitted;  // the vertices out, in order
  if (rect_list) {
    // The corner facing the longest edge on screen is the right angle k; the fourth corner is
    // a + b - k (squared lengths compared: the same order as the lengths).
    dx::Value px[3], py[3];
    for (int n = 0; n < 3; ++n) {
      const std::vector<dx::Value>& p = in[n][position][0];
      px[n] = m.bin(dx::Bin::SDiv, p[0], p[3]);  // (fdiv on floats)
      py[n] = m.bin(dx::Bin::SDiv, p[1], p[3]);
    }
    const auto length2 = [&](int i, int j) {
      const dx::Value x = m.sub(px[i], px[j]), y = m.sub(py[i], py[j]);
      return m.add(m.mul(x, x), m.mul(y, y));
    };
    const dx::Value e0 = length2(1, 2), e1 = length2(2, 0), e2 = length2(0, 1);
    const dx::Value first = m.and_(m.cmp(dx::Pred::FOge, e0, e1), m.cmp(dx::Pred::FOge, e0, e2));
    const dx::Value second = m.cmp(dx::Pred::FOge, e1, e2);
    std::vector<Element> k(vout.size()), a(vout.size()), b(vout.size()), d(vout.size());
    for (size_t j = 0; j < vout.size(); ++j) {
      k[j] = a[j] = b[j] = d[j] = in[0][j];
      for (size_t r = 0; r < in[0][j].size(); ++r) {
        for (size_t c = 0; c < in[0][j][r].size(); ++c) {
          const auto pick = [&](int if_first, int if_second, int otherwise) {
            return m.select(first, in[if_first][j][r][c], m.select(second, in[if_second][j][r][c], in[otherwise][j][r][c]));
          };
          k[j][r][c] = pick(0, 1, 2);
          a[j][r][c] = pick(1, 2, 0);
          b[j][r][c] = pick(2, 0, 1);
          d[j][r][c] = m.sub(m.add(a[j][r][c], b[j][r][c]), k[j][r][c]);
        }
      }
    }
    emitted = {k, a, b, d};
  } else {
    emitted = {in[0], in[1], in[2]};
  }
  // A component as another type (relink): the bits between 32-bit types, the value to and from
  // 16 bits.
  const auto convert = [&](dx::Value x, dx::Type to) {
    if (m.type_of(x) == to) return x;
    if (m.type_of(x) == m.f16()) x = m.cast(dx::Cast::FpExt, x, m.f32());
    else if (m.type_of(x) == m.i16()) x = m.cast(dx::Cast::ZExt, x, i32);
    const dx::Type wide = to == m.f16() ? m.f32() : to == m.i16() ? i32 : to;
    if (m.type_of(x) != wide) x = m.bitcast(x, wide);
    if (to == m.f16()) x = m.cast(dx::Cast::FpTrunc, x, to);
    else if (to == m.i16()) x = m.cast(dx::Cast::Trunc, x, to);
    return x;
  };
  for (const std::vector<Element>& vertex : emitted) {
    for (size_t j = 0; j < outs.size(); ++j) {
      const dx::SigElement& o = outs[j];
      const dx::Type t = type_for(o.comp);
      for (uint32_t r = 0; r < o.rows; ++r) {
        for (uint8_t c = 0; c < o.cols; ++c) {
          dx::Value x = m.zero(t);
          if (from[j] >= 0) {
            const Element& s = vertex[static_cast<size_t>(from[j])];
            if (r < s.size() && c < s[r].size()) x = convert(s[r][c], t);
          }
          m.dx_call(5, "storeOutput", t, m.void_type(), {i32, i32, i8, t}, dx::Attr::None,
                    {m.u32(static_cast<uint32_t>(j)), m.u32(r), m.u8(c), x});
        }
      }
    }
    m.emit_stream(0);
  }
  m.ret();
  if (!m.finish(error)) return {};
  const host::CompileResult r = host::assemble_dxil(dx::write_bitcode(m), true);
  if (!r.ok) {
    error = "the validator refused it: " + r.messages.substr(0, 400);
    return {};
  }
  return r.dxil;
}

// The geometry shader between a vertex and a pixel program, when one is needed: for a rect list,
// the fourth corner (it finds each triangle's right-angle corner k, the one facing its longest
// edge on screen, and draws k, a, b and a + b - k as a strip of two triangles); for stages that
// do not link (stages_link), the vertex outputs again in the pixel program's order, so each
// lands in the register it is read from. Empty when none is needed, or when it cannot be made
// (then `failed`).
//
// Its elements are declared as the stages declare theirs (hlsl_fields: types, widths, arrays,
// interpolation, precision), so they land in the same registers and components: a lifted vertex
// program writes, say, a float3 TEXCOORD0 and a uint2 TEXCOORD2, and a geometry shader taking
// float4s is refused by D3D12 (its components are not a subset of what the vertex program
// writes). Before it is used it is checked as D3D12 will check it (signatures_link).
//
// The pixel program's inputs are paired with the vertex outputs by position, as the hardware
// pairs them (pixel input k reads vertex parameter k), not by name: the stages' names need not
// agree. One of the game's UI pipelines writes its colour to the second output, named
// TEXCOORD1, and declares a third, COLOR0, that it never writes; its pixel program reads the
// colour as its second input, named COLOR0. Paired by name, the small glyphs got alpha 0.
std::vector<uint8_t> geometry_shader(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool rect_list, bool& failed) {
  failed = false;
  const std::vector<SignatureElement> outputs = output_signature(vs);
  const std::vector<SignatureElement> inputs = ps.empty() ? std::vector<SignatureElement>{} : signature(ps, "ISG1");
  const bool relink = !ps.empty() && !stages_link(outputs, inputs);
  if (!rect_list && !relink) return {};
  failed = true;
  if (outputs.empty() || (relink && inputs.empty())) return {};
  // What D3D12 checks when it makes the pipeline: the geometry shader takes what the vertex
  // program writes, where it writes it, and gives what the pixel program reads.
  const auto links = [&](const std::vector<uint8_t>& gs, const char* how) {
    std::string what;
    const bool takes = signatures_link(outputs, signature(gs, "ISG1"), what);
    if (takes && (ps.empty() || signatures_link(signature(gs, "OSG1"), inputs, what))) return true;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a geometry shader (%s, %s) does not link %s: %s", rect_list ? "rect list" : "linkage", how,
           takes ? "to the pixel program" : "to the vertex program", what.c_str());
    }
    return false;
  };
  // From the stages' own signatures, as DXIL of our own (geometry_dxil).
  {
    std::string error;
    const std::vector<uint8_t> gs = geometry_dxil(vs, ps, rect_list, relink, error);
    if (!gs.empty()) {
      if (!links(gs, "DXIL")) return {};
      failed = false;
      return gs;
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a geometry shader as DXIL of ours: not made (%s); HLSL next", error.c_str());
  }
  // Else from HLSL: the vertex outputs as the vertex program declares them (hlsl_fields), else as
  // float4s (the translated programs' form).
  std::vector<HlslField> vf = hlsl_fields(vs, true);
  if (vf.empty()) {
    for (const SignatureElement& e : outputs) {
      HlslField f;
      f.scalar = "float";
      f.kind = e.system_value == 1 ? 3u : 0u;
      f.semantic = e.system_value == 1 ? std::string("SV_Position") : e.name + std::to_string(e.index);
      vf.push_back(std::move(f));
    }
  }
  bool native16 = false;
  const auto rows_of = [](const HlslField& f) { return f.rows > 1 ? "[" + std::to_string(f.rows) + "]" : std::string(); };
  std::string decl = "struct V {\n", corner, position;
  for (size_t k = 0; k < vf.size(); ++k) {
    const HlslField& f = vf[k];
    const std::string field = "f" + std::to_string(k);
    native16 = native16 || f.native16;
    decl += "  " + f.modifier + f.type() + " " + field + rows_of(f) + " : " + f.semantic + ";\n";
    for (uint32_t r = 0; r < f.rows; ++r) {
      const std::string at = field + (f.rows > 1 ? "[" + std::to_string(r) + "]" : "");
      corner += "  d." + at + " = a." + at + " + b." + at + " - k." + at + ";\n";
    }
    if (f.kind == 3 && position.empty()) position = field;
  }
  if (position.empty()) return {};
  decl += "};\n";
  // What the stream carries: the vertex outputs as they are, or the pixel program's inputs.
  std::string out_type = "V", convert;
  if (relink) {
    std::vector<HlslField> pf = hlsl_fields(ps, false);
    if (pf.empty()) {
      for (const SignatureElement& e : inputs) {
        HlslField f;
        f.scalar = "float";
        f.kind = e.system_value == 1 ? 3u : e.system_value > 1 ? 99u : 0u;
        f.semantic = e.system_value == 1 ? std::string("SV_Position") : e.name + std::to_string(e.index);
        pf.push_back(std::move(f));
      }
    }
    out_type = "P";
    decl += "struct P {\n";
    convert = "P to_p(V v) {\n  P p;\n";
    bool has_position = false;
    std::vector<size_t> parameters;  // the vertex outputs that are not the position, in order
    for (size_t j = 0; j < vf.size(); ++j) {
      if (vf[j].kind != 3) parameters.push_back(j);
    }
    size_t next = 0;
    for (size_t k = 0; k < pf.size(); ++k) {
      const HlslField& in = pf[k];
      if (in.kind != 0 && in.kind != 3) continue;  // made by the rasterizer (front face, sample index, ...)
      if (in.rows > 1) {
        logf("gpu: a geometry shader (linkage) for a pixel program with an input array (%s): not made", in.semantic.c_str());
        return {};
      }
      const std::string field = "g" + std::to_string(k);
      native16 = native16 || in.native16;
      decl += "  " + in.modifier + in.type() + " " + field + " : " + in.semantic + ";\n";
      std::string from = "(" + in.type() + ")0";
      if (in.kind == 3) {
        from = "v." + position;
        has_position = true;
      } else if (next < parameters.size()) {
        const HlslField& s = vf[parameters[next]];
        const std::string at = "v.f" + std::to_string(parameters[next++]) + (s.rows > 1 ? "[0]" : "");
        from = converted(at, s, in);
      }
      convert += "  p." + field + " = " + from + ";\n";
    }
    if (!has_position) {
      decl += "  float4 g_position : SV_Position;\n";
      convert += "  p.g_position = v." + position + ";\n";
    }
    decl += "};\n";
    convert += "  return p;\n}\n";
  }
  const auto emit = [&](const std::string& v) { return relink ? "s.Append(to_p(" + v + "));" : "s.Append(" + v + ");"; };
  std::string body;
  if (rect_list) {
    const auto at = [&](int n) {
      return "v[" + std::to_string(n) + "]." + position + ".xy / v[" + std::to_string(n) + "]." + position + ".w";
    };
    body = "  float2 p0 = " + at(0) + ", p1 = " + at(1) + ", p2 = " + at(2) + ";\n" +
           "  float e0 = distance(p1, p2), e1 = distance(p2, p0), e2 = distance(p0, p1);\n" +
           "  V k = v[2], a = v[0], b = v[1];\n" +
           "  if (e0 >= e1 && e0 >= e2) { k = v[0]; a = v[1]; b = v[2]; }\n" +
           "  else if (e1 >= e2) { k = v[1]; a = v[2]; b = v[0]; }\n" +
           "  V d;\n" + corner + "  " + emit("k") + " " + emit("a") + " " + emit("b") + " " + emit("d") + "\n";
  } else {
    body = "  " + emit("v[0]") + " " + emit("v[1]") + " " + emit("v[2]") + "\n";
  }
  const std::string hlsl = decl + convert + "[maxvertexcount(" + (rect_list ? "4" : "3") +
                           ")] void main(triangle V v[3], inout TriangleStream<" + out_type + "> s) {\n" + body + "}\n";
  const host::CompileResult r = native16 ? host::compile_hlsl(hlsl, "main", "gs_6_2", {L"-enable-16bit-types"})
                                         : host::compile_hlsl(hlsl, "main", "gs_6_0");
  if (!r.ok) {
    logf("gpu: a geometry shader (%s) did not compile: %s", rect_list ? "rect list" : "linkage", r.messages.substr(0, 300).c_str());
    return {};
  }
  if (!links(r.dxil, "HLSL")) return {};
  failed = false;
  static std::atomic<int> told{0};
  if (relink && told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a vertex and a pixel program linked through a geometry shader");
  return r.dxil;
}

// A slot 57 pipeline's host pipeline for these render-target formats: its precompiled vertex and
// pixel programs, its input layout and blend; no culling and no depth until their registers are
// read.
// Graphics pipelines are made on threads of their own: the driver compiles each new one (often
// seconds), and made inside a draw that stalled the title's recording threads past its watchdog.
// A draw whose pipeline is still being made is skipped.
PipelineMaker& graphics_pipeline_maker() {
  static PipelineMaker* const m = new PipelineMaker(maker_threads());
  return *m;
}

// A mesh pipeline (c.lock held): the mesh program and the pixel shader as a pipeline-state stream
// with the mesh root signature, made on the graphics pipeline maker like the others. `key` is the
// draw's targets (then rect list, depth format), as console_host_pipeline's.
#pragma warning(push)
#pragma warning(disable : 4324)  // padded to pointer alignment: what a pipeline-state stream needs
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename V>
struct alignas(void*) StreamPart {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
  V value{};
};
struct MeshStream {
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sample_mask;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth_format;
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
  // Given, though a mesh pipeline takes its topology from its program: left out, D3D12 stores the
  // pipeline with one and its library then refuses to load it for the stream without one.
  StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
};
#pragma warning(pop)

}  // namespace

std::vector<uint8_t> stage_geometry_shader(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool rect_list, bool& failed) {
  return geometry_shader(vs, ps, rect_list, failed);
}

ID3D12PipelineState* make_host_mesh_pipeline(const std::vector<uint8_t>& ms, const std::vector<uint8_t>& ps,
                                             const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states, HRESULT* result, const void* root_signature,
                                             const std::vector<std::string>& markers) {
  if (result) *result = E_FAIL;
  present::GpuUse use;  // the root signature and the pipeline on one device (make_host_graphics_pipeline)
  if (!use.ok()) return nullptr;
  std::vector<uint8_t> blob;  // a lifted pipeline's root signature: part of its name
  const LiftedRoot* lifted = nullptr;
  ID3D12RootSignature* root = root_signature ? lifted_pipeline_root(root_signature, markers, blob, &lifted) : translated_mesh_root_signature();
  if (!root || ms.empty()) return nullptr;
  MeshStream s{};
  s.root.value = root;
  s.ms.value = {ms.data(), ms.size()};
  s.ps.value = ps.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{ps.data(), ps.size()};
  s.blend.value = states.BlendState;
  UINT targets = states.NumRenderTargets;
  DXGI_FORMAT formats[8];
  std::copy(std::begin(states.RTVFormats), std::end(states.RTVFormats), formats);
  legal_blend(s.blend.value, targets, formats);
  s.sample_mask.value = states.SampleMask;
  s.rasterizer.value = states.RasterizerState;
  s.depth.value = states.DepthStencilState;
  s.targets.value.NumRenderTargets = targets;
  std::copy(std::begin(formats), std::end(formats), s.targets.value.RTFormats);
  s.depth_format.value = states.DSVFormat;
  s.samples.value = states.SampleDesc;
  s.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof s, &s};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC as_made = states;  // named as made (its blend made legal)
  as_made.BlendState = s.blend.value;
  as_made.NumRenderTargets = targets;
  std::copy(std::begin(formats), std::end(formats), as_made.RTVFormats);
  const std::string named = canonical_states(as_made);
  std::vector<std::span<const uint8_t>> identity = {
      {reinterpret_cast<const uint8_t*>(named.data()), named.size()}, {ms.data(), ms.size()}, {ps.data(), ps.size()}};
  if (!blob.empty()) identity.push_back(blob);
  ID3D12PipelineState* pso = cached_stream_pipeline(root_signature ? "lifted mesh" : "mesh", desc, identity, ms.size() + ps.size(), result);
  if (root_signature) note_pipeline_root(pso, lifted);
  return pso;
}

namespace {

ID3D12PipelineState* console_mesh_pipeline(PipelineState* owner, ConsolePipeline& c, std::vector<uint8_t> ms, std::vector<uint8_t> ps,
                                           const std::vector<uint32_t>& key, DXGI_FORMAT depth, GraphicsRecipe recipe) {
  // Lifted mode: the title's root signature (the owner's), made on the host.
  const void* root_object = lifted_graphics() ? owner->root_signature : nullptr;
  if (!root_object && !translated_mesh_root_signature()) {
    c.failed = true;
    return nullptr;
  }
  struct Job {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC states{};
    std::vector<uint8_t> ms, ps;
    std::vector<uint32_t> key;
    std::vector<std::string> markers;  // its programs (lifted mode: note_lifted_made)
  };
  auto job = std::make_shared<Job>();
  job->markers = c.markers;
  job->ms = std::move(ms);
  job->ps = std::move(ps);
  job->key = key;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC& s = job->states;
  s.BlendState.IndependentBlendEnable = TRUE;
  for (int k = 0; k < 8; ++k) s.BlendState.RenderTarget[k] = blend_of(c.blend[k]);
  if (c.has_blend_desc) s.BlendState = c.blend_desc;
  apply_target_mask(c, s.BlendState);
  s.SampleMask = UINT_MAX;
  s.RasterizerState = rasterizer_of(c, depth);
  s.DepthStencilState = depth_stencil_of(c, depth);
  lab_depth_override(owner, s.DepthStencilState);
  s.NumRenderTargets = static_cast<UINT>(key.size() - 2);
  for (size_t k = 0; k + 2 < key.size(); ++k) s.RTVFormats[k] = static_cast<DXGI_FORMAT>(key[k]);
  s.DSVFormat = depth;
  if (depth == DXGI_FORMAT_D24_UNORM_S8_UINT) {  // the console's D16S8 (118) here: the lighting's depth-stencil
    // Each distinct depth-stencil state once (the light passes make over a hundred pipelines).
    static std::mutex told_lock;
    static std::set<std::string> told;
    const std::string state = describe_depth_state(owner);
    std::lock_guard told_guard(told_lock);
    if (told.size() < 64 && told.insert(state).second) {
      logf("gpu: a pipeline drawing into a 16-bit depth with stencil: %s; %s", describe_pipeline(owner).c_str(), state.c_str());
    }
  }
  s.SampleDesc = {1, 0};
  recipe.mesh = true;
  recipe.states = s;
  if (!root_object) note_graphics_recipe(recipe);  // for the next prebuild (of translated pipelines)
  if (!root_object && compiler_crashes_on(recipe)) {
    c.made[key] = nullptr;
    return nullptr;
  }
  // From the library at once when it holds it (milliseconds, on the drawing thread): queued, its
  // draws were skipped until a maker thread came to it (~3,000 draws in the world's first frames,
  // run 1202-0148). Only a miss is queued for the driver.
  {
    set_library_only(true);
    ID3D12PipelineState* held = make_host_mesh_pipeline(job->ms, job->ps, job->states, nullptr, root_object, job->markers);
    set_library_only(false);
    if (held) {
      name_host_pipeline(held, describe_pipeline(owner));
      if (root_object) note_lifted_made(job->markers, "mesh");
      core::Progress::get().built_before(core::Progress::kMesh, 1);  // the progress line's "from the library" (only misses are queued)
      c.made[key].Attach(held);
      return held;
    }
  }
  c.making.insert(key);
  add_ref(owner);  // kept alive until its pipeline is made
  ConsolePipeline* cp = &c;
  core::Progress::get().add_total(core::Progress::kMesh, 1);  // the game console's progress line
  const std::string what = describe_pipeline(owner).substr(0, 80);
  graphics_pipeline_maker().add([owner, cp, job, what, root_object] {
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = E_FAIL;
    const uint64_t item = core::Progress::get().begin(core::Progress::kMesh, what, job->ms.size() + job->ps.size());
    pso.Attach(make_host_mesh_pipeline(job->ms, job->ps, job->states, &hr, root_object, job->markers));  // from the library, or compiled
    if (pso && root_object) note_lifted_made(job->markers, "mesh");
    core::Progress::get().end(item, progress_result(pso.Get()), pipeline_result_text(last_pipeline_result()));
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
      // Its programs, for d3d12x_mesh_pipeline_from_files (which says D3D12's reason).
      std::string programs;
      {
        std::lock_guard g(cp->lock);
        for (const std::string& m : cp->markers) programs += " " + m;
      }
      logf("gpu: host pipeline for a mesh pipeline: %s (0x%08x)%s%s", pso ? "made" : "FAILED", static_cast<unsigned>(hr), pso ? "" : ", programs",
           pso ? "" : programs.c_str());
    }
    {
      std::lock_guard g(cp->lock);
      cp->made[job->key] = pso;
      cp->making.erase(job->key);
    }
    cp->made_signal.notify_all();
    release(owner);
  });
  return nullptr;
}

ID3D12PipelineState* console_host_pipeline(PipelineState* owner, ConsolePipeline& c, const DXGI_FORMAT* targets, uint32_t count,
                                           DXGI_FORMAT depth, bool rect_list) {
  // While a reattach is under way, nothing is looked up, made or refused (the mesh root
  // signature is missing then: not a failure of the pipeline).
  present::GpuUse use;
  if (!use.ok()) return nullptr;
  std::lock_guard g(c.lock);
  if (c.failed) return nullptr;
  if (c.retry_at && GetTickCount64() < c.retry_at) return nullptr;
  std::vector<uint32_t> key(targets, targets + std::min<uint32_t>(count, 8));
  key.push_back(rect_list);
  key.push_back(depth);  // last: the depth view's format (the pipeline must match the bound views)
  if (auto it = c.made.find(key); it != c.made.end()) return it->second.Get();
  if (c.making.count(key)) return nullptr;
  std::vector<uint8_t> vs, ps, ms, gs_lifted;
  GraphicsRecipe recipe;
  recipe.rect_list = rect_list;
  // Lifted mode: the lifted programs (installed before the run: one missing is not made, never
  // the translated one), with the title's root signature; an ES and GS pair as a vertex and a
  // geometry program.
  const bool lifted = lifted_graphics();
  for (const std::string& m : c.markers) {
    std::vector<uint8_t> code;
    if (lifted && !load_lifted(m, code)) {
      c.failed = true;
      return nullptr;
    }
    if (!lifted && !load_precompiled(m, code)) {
      for (const std::string& each : c.markers) note_wanted(each);  // a draw waits for them
      c.retry_at = GetTickCount64() + kMissingRetryMs;
      return nullptr;
    }
    const int kind = dxil_kind(code);
    if (kind == 1 && vs.empty()) {
      vs = std::move(code);
      recipe.vs = m;
    } else if (kind == 0 && ps.empty()) {
      ps = std::move(code);
      recipe.ps = m;
    } else if (kind == 13 && ms.empty()) {
      ms = std::move(code);
      recipe.ms = m;
    } else if (lifted && kind == 2 && gs_lifted.empty()) {
      gs_lifted = std::move(code);
    } else {
      c.failed = true;  // a stage we do not make yet (amplification, geometry, ...)
      return nullptr;
    }
  }
  if (!ms.empty()) {
    if (!vs.empty()) {
      c.failed = true;
      return nullptr;
    }
    // Lifted: a mesh program whose outputs pass D3D12's 32 KiB with every one its pixel programs
    // read is lifted once a pixel program it is drawn with, keeping that one's inputs
    // (<mesh marker>.<pixel marker>; the console links any of them to the one program). Its
    // shared lift otherwise.
    if (lifted && !ps.empty()) {
      const std::string pair = recipe.ms + "." + recipe.ps;
      std::vector<uint8_t> code;
      if (load_lifted_pair(pair, code)) {
        ms = std::move(code);
        recipe.ms = pair;
      }
    }
    // After packed mesh outputs, the pixel program laid out as the mesh program writes them
    // (shader::link_to_mesh; D3D12 links nothing else), which the shader service makes as
    // <pixel marker>~<mesh marker>.
    if (!lifted && !ps.empty() && mesh_outputs_packed(ms)) {
      const std::string linked = recipe.ps + "~" + recipe.ms;
      std::vector<uint8_t> code;
      if (!load_precompiled(linked, code)) {
        note_wanted(linked);  // a draw waits for it
        c.retry_at = GetTickCount64() + kMissingRetryMs;
        return nullptr;
      }
      ps = std::move(code);
      recipe.ps = linked;
    }
    c.mesh = true;
    return console_mesh_pipeline(owner, c, std::move(ms), std::move(ps), key, depth, recipe);
  }
  if (vs.empty() || !c.layout_ok) {
    c.failed = true;
    return nullptr;
  }
  // AMERICAS_DEBUG_PS: a solid magenta pixel shader in place of the program's, to tell the
  // vertex side's faults from the pixel side's.
  static const std::vector<uint8_t> debug_ps = [] {
    char* v = nullptr;
    size_t n = 0;
    const bool on = _dupenv_s(&v, &n, "AMERICAS_DEBUG_PS") == 0 && v;
    std::free(v);
    if (!on) return std::vector<uint8_t>{};
    const host::CompileResult r = host::compile_hlsl("float4 main() : SV_Target { return float4(1, 0, 1, 1); }", "main", "ps_6_6");
    logf("gpu: debug pixel shader %s", r.ok ? "on" : r.messages.c_str());
    return r.ok ? r.dxil : std::vector<uint8_t>{};
  }();
  if (!debug_ps.empty()) ps = debug_ps;
  // AMERICAS_DEBUG_VS: a vertex shader that places the vertex buffer's pixel positions on a
  // 3840x2160 screen itself (no memory reads), to tell the input path's faults from the program's.
  static const std::vector<uint8_t> debug_vs = [] {
    if (!GetEnvironmentVariableA("AMERICAS_DEBUG_VS", nullptr, 0)) return std::vector<uint8_t>{};
    const host::CompileResult r = host::compile_hlsl(
        (GetEnvironmentVariableA("AMERICAS_DEBUG_VS_ID", nullptr, 0) ? "struct I { float3 p : POSITION0; float4 c : COLOR0; float2 t : TEXCOORD0; };\n float4 main(I i, uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.5, 1.0); }" : "struct I { float3 p : POSITION0; float4 c : COLOR0; float2 t : TEXCOORD0; };\n float4 main(I i) : SV_Position { return float4(i.p.x / 1920.0 - 1.0, 1.0 - i.p.y / 1080.0, 0.5, 1.0); }"),
        "main", "vs_6_6");
    logf("gpu: debug vertex shader %s", r.ok ? "on" : r.messages.c_str());
    return r.ok ? r.dxil : std::vector<uint8_t>{};
  }();
  if (!debug_vs.empty()) vs = debug_vs;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.VS = {vs.data(), vs.size()};
  if (!ps.empty()) d.PS = {ps.data(), ps.size()};
  d.SampleMask = UINT_MAX;
  d.SampleDesc.Count = 1;
  d.RasterizerState = rasterizer_of(c, depth);
  d.BlendState.IndependentBlendEnable = TRUE;
  for (int k = 0; k < 8; ++k) d.BlendState.RenderTarget[k] = blend_of(c.blend[k]);
  if (c.has_blend_desc) d.BlendState = c.blend_desc;
  apply_target_mask(c, d.BlendState);
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  d.NumRenderTargets = static_cast<UINT>(key.size() - 2);
  for (size_t k = 0; k + 2 < key.size(); ++k) d.RTVFormats[k] = static_cast<DXGI_FORMAT>(key[k]);
  bool gs_failed = false;
  std::vector<uint8_t> gs;
  if (!gs_lifted.empty()) {
    gs_failed = rect_list;  // the title's geometry program and a rect list's: not both
    gs = std::move(gs_lifted);
  } else {
    gs = geometry_shader(vs, ps, rect_list, gs_failed);
  }
  if (gs_failed) {
    c.made[key] = nullptr;
    return nullptr;
  }
  if (!gs.empty()) d.GS = {gs.data(), gs.size()};
  d.DSVFormat = depth;
  if (depth == DXGI_FORMAT_D24_UNORM_S8_UINT) {  // the console's D16S8 (118) here: the lighting's depth-stencil
    // Each distinct depth-stencil state once (the light passes make over a hundred pipelines).
    static std::mutex told_lock;
    static std::set<std::string> told;
    const std::string state = describe_depth_state(owner);
    std::lock_guard told_guard(told_lock);
    if (told.size() < 64 && told.insert(state).second) {
      logf("gpu: a pipeline drawing into a 16-bit depth with stencil: %s; %s", describe_pipeline(owner).c_str(), state.c_str());
    }
  }
  d.DepthStencilState = depth_stencil_of(c, depth);
  lab_depth_override(owner, d.DepthStencilState);
  if (debug_ps.empty() && debug_vs.empty() && !lifted) {  // for the next prebuild (of translated pipelines)
    recipe.states = d;
    recipe.elements = c.elements;
    recipe.names = c.names;
    note_graphics_recipe(recipe);
  }
  if (!lifted && compiler_crashes_on(recipe)) {
    c.made[key] = nullptr;
    return nullptr;
  }
  // Everything the description points to, kept with the job.
  struct Job {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    std::vector<uint8_t> vs, ps, gs;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;
    std::vector<uint32_t> key;
    const void* root_object = nullptr;  // lifted mode: the title's root signature (the owner's)
    std::vector<std::string> markers;   // its programs (lifted mode: note_lifted_made)
    ID3D12PipelineState* make(const char* what) const {
      if (!root_object) return make_host_graphics_pipeline(d, what);
      ID3D12PipelineState* made = make_lifted_graphics_pipeline(d, root_object, markers, what);
      if (made) note_lifted_made(markers, "graphics");
      return made;
    }
  };
  auto job = std::make_shared<Job>();
  job->root_object = lifted ? owner->root_signature : nullptr;
  job->markers = c.markers;
  job->vs = std::move(vs);
  job->ps = std::move(ps);
  job->gs = gs;
  job->names = c.names;
  job->elements = c.elements;
  job->key = key;
  for (size_t k = 0; k < job->elements.size(); ++k) job->elements[k].SemanticName = job->names[k].c_str();
  job->d = d;
  job->d.VS = {job->vs.data(), job->vs.size()};
  job->d.PS = job->ps.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{job->ps.data(), job->ps.size()};
  job->d.GS = job->gs.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{job->gs.data(), job->gs.size()};
  job->d.InputLayout = {job->elements.empty() ? nullptr : job->elements.data(), static_cast<UINT>(job->elements.size())};
  {  // from the library at once when it holds it (as for mesh pipelines above)
    set_library_only(true);
    ID3D12PipelineState* held = job->make("a DeserializeGraphicsPipelineStateX pipeline");
    set_library_only(false);
    if (held) {
      core::Progress::get().built_before(core::Progress::kGraphics, 1);  // the progress line's "from the library" (only misses are queued)
      c.made[key].Attach(held);
      return held;
    }
  }
  c.making.insert(key);
  add_ref(owner);  // kept alive until its pipeline is made
  ConsolePipeline* cp = &c;
  core::Progress::get().add_total(core::Progress::kGraphics, 1);  // the game console's progress line
  const std::string what = describe_pipeline(owner).substr(0, 80);
  graphics_pipeline_maker().add([owner, cp, job, what] {
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    const uint64_t item = core::Progress::get().begin(core::Progress::kGraphics, what, job->d.VS.BytecodeLength + job->d.PS.BytecodeLength);
    pso.Attach(job->make("a DeserializeGraphicsPipelineStateX pipeline"));
    name_host_pipeline(pso.Get(), what);
    core::Progress::get().end(item, progress_result(pso.Get()), pipeline_result_text(last_pipeline_result()));
    {
      std::lock_guard g(cp->lock);
      cp->made[job->key] = pso;
      cp->making.erase(job->key);
    }
    cp->made_signal.notify_all();
    release(owner);
  });
  return nullptr;
}

// DeserializeGraphicsPipelineStateX (slot 57) and DeserializeComputePipelineStateX (slot 67):
// the root signature; the pipeline's register-state packet and its metadata, each an address
// and a size; then one entry a stage, four words: the program's instructions (in GPU memory)
// and size, its metadata and size. Graphics stages in the order PS, VS, GS, ES, HS, LS (a mesh
// program is the GS stage's); compute has CS only. Saved as one file: for each block its address
// (8 bytes), size and kind (4 each; kind 1 for a program), then its bytes.
enum DeserializeStage : uint8_t { kDeserializePs, kDeserializeVs, kDeserializeGs, kDeserializeEs, kDeserializeHs, kDeserializeLs };
void capture_console_blocks(PipelineState* p, const void* desc, bool compute) {
  constexpr int kStages = 6;
  uint64_t words[5 + 4 * kStages] = {};
  if (!desc || !read_guarded(desc, words, compute ? 9 * sizeof(uint64_t) : sizeof words)) return;
  if (is_object(reinterpret_cast<void*>(words[0])) && !p->root_signature) {
    p->root_signature = reinterpret_cast<Object*>(words[0]);
    add_ref(p->root_signature);
  }
  std::vector<uint8_t> bundle, block;
  uint32_t programs = 0;
  std::string markers;
  auto console = std::make_unique<ConsolePipeline>();
  // One block into the bundle; false when it cannot be read.
  const auto take = [&](uint64_t address, uint64_t size, bool program) {
    if (address < 0x10000 || !size || size > (1u << 20)) return false;
    block.resize(size);
    if (!read_guarded(reinterpret_cast<const void*>(address), block.data(), size)) return false;
    const uint32_t kind = program ? 1 : 0, size32 = static_cast<uint32_t>(size);
    bundle.insert(bundle.end(), reinterpret_cast<const uint8_t*>(&address), reinterpret_cast<const uint8_t*>(&address) + 8);
    bundle.insert(bundle.end(), reinterpret_cast<const uint8_t*>(&size32), reinterpret_cast<const uint8_t*>(&size32) + 4);
    bundle.insert(bundle.end(), reinterpret_cast<const uint8_t*>(&kind), reinterpret_cast<const uint8_t*>(&kind) + 4);
    bundle.insert(bundle.end(), block.begin(), block.end());
    return true;
  };
  // The packet: its render-state group (depth, stencil, target mask, blend). The pipeline
  // metadata: the input layout.
  // (A compute pipeline's packet, 28 bytes as an FSPX's registers: COMPUTE_NUM_THREAD_X and _Y
  // at +12, x | y << 16, _Z at +16, its low half; shader/console_program.cpp read_fspx_shader.)
  if (take(words[1], words[2], false)) {
    if (!compute) {
      read_render_state(block, *console);
    } else if (block.size() >= 20) {
      uint32_t xy = 0, zf = 0;
      std::memcpy(&xy, block.data() + 12, 4);
      std::memcpy(&zf, block.data() + 16, 4);
      p->console_threads[0] = xy & 0xFFFF;
      p->console_threads[1] = xy >> 16;
      p->console_threads[2] = zf & 0xFFFF;
    }
  }
  if (take(words[3], words[4], false) && !compute) read_input_layout(block, *console);
  for (int stage = 0; stage < (compute ? 1 : kStages); ++stage) {
    const uint64_t* e = words + 5 + 4 * stage;
    if (!e[0]) continue;
    if (!take(e[0], e[1], true) || block.size() < 24) continue;
    if (!is_console_program(block.data(), block.size())) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("d3d12x: a pipeline's stage %d program does not look like one", stage);
    }
    static const char* const kHex = "0123456789abcdef";
    std::string m;
    for (size_t k = 0; k < 24; ++k) {
      m += kHex[block[k] >> 4];
      m += kHex[block[k] & 15];
    }
    console->markers.push_back(std::move(m));
    ++programs;
    char text[32];
    uint32_t w[3];
    std::memcpy(w, block.data(), sizeof w);
    std::snprintf(text, sizeof text, " %08x%08x", w[1], w[2]);
    markers += text;
    // A compute program's metadata says where the root parameters arrive: from +0x18, 32-byte
    // records; tag 0x41 is a resource the code reads: byte 5 its root type, byte 20 descriptor
    // dwords, byte 21 the user-data dword (sN for compute), byte 22 the root parameter; 0x43 ends
    // the list.
    if (take(e[2], e[3], false) && compute && p->compute_layout.empty() && block.size() >= 0x18 && block[0] == 0x03 && block[1] == 0x04) {
      for (size_t at = 0x18; at + 32 <= block.size(); at += 32) {
        if (block[at] == 0x43) break;
        if (block[at] != 0x41) continue;
        const UserSlot u{block[at + 5], block[at + 21], block[at + 22], block[at + 20]};
        bool seen = false;
        for (const UserSlot& x : p->compute_layout) seen = seen || (x.slot == u.slot && x.user == u.user);
        if (!seen) p->compute_layout.push_back(u);
      }
    }
    if (!compute && stage >= kDeserializeEs) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        static const char* const kNames[] = {"PS", "VS", "GS", "ES", "HS", "LS"};
        logf("d3d12x: a console pipeline with an %s program (%s)", kNames[stage], console->markers.back().substr(0, 16).c_str());
      }
    }
  }
  if (bundle.empty()) return;
  char name[48];
  std::snprintf(name, sizeof name, "%016llx.cpipe", static_cast<unsigned long long>(fnv1a(bundle.data(), bundle.size())));
  save_once(name, bundle.data(), bundle.size());
  p->console_programs = programs;
  p->console_name = std::string(name, 16) + (markers.empty() ? "" : ":" + markers);
  if (compute) {
    if (console->markers.size() == 1) start_host_compute(p, console->markers[0]);
    else logf("d3d12x: a console compute pipeline with %zu programs (one expected)", console->markers.size());
    return;  // no graphics pipeline to make
  }
  p->console = std::move(console);
}

}  // namespace

HRESULT create_derived_pipeline(const void* base, UINT count, const void* desc, const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  Object* o = base ? object_of_kind(base, pipeline_kind()) : nullptr;
  if (!o) {
    logf("d3d12x: CreateDerivedGraphicsPipelineStateX: the base %p is not one of our pipelines", base);
    return E_INVALIDARG;
  }
  const auto* b = static_cast<PipelineState*>(o);
  PipelineState* p = new_pipeline("CreateDerivedGraphicsPipelineStateX", b->root_signature);
  p->shaders = b->shaders;
  p->console_programs = b->console_programs;
  p->console_name = b->console_name;
  if (b->stream) {
    // A stream pipeline's description, made into a host pipeline of its own (with the replaced
    // blend state) once its shaders are there.
    StreamHost& bs = *b->stream;
    std::lock_guard g(bs.lock);
    p->stream = std::make_unique<StreamHost>();
    p->stream->desc = bs.desc;
    p->stream->elements = bs.elements;
    p->stream->names = bs.names;
    p->stream->rect_list = bs.rect_list;
  } else {
    p->host = b->host;
  }
  if (b->console) {
    p->console = std::make_unique<ConsolePipeline>();
    p->console->markers = b->console->markers;
    p->console->elements = b->console->elements;
    p->console->names = b->console->names;
    p->console->layout_ok = b->console->layout_ok;
    std::copy(std::begin(b->console->blend), std::end(b->console->blend), p->console->blend);
    p->console->has_blend_desc = b->console->has_blend_desc;
    p->console->blend_desc = b->console->blend_desc;
    p->console->has_depth_regs = b->console->has_depth_regs;
    p->console->depth_control = b->console->depth_control;
    p->console->stencil_control = b->console->stencil_control;
    p->console->stencil_masks = b->console->stencil_masks;
    p->console->stencil_masks_bf = b->console->stencil_masks_bf;
    p->console->target_mask = b->console->target_mask;
    p->console->color_control = b->console->color_control;
    p->console->has_depth_desc = b->console->has_depth_desc;
    p->console->depth_desc = b->console->depth_desc;
    p->console->clip_control = b->console->clip_control;
    p->console->mode_control = b->console->mode_control;
    p->console->offset_clamp = b->console->offset_clamp;
    p->console->offset_scale = b->console->offset_scale;
    p->console->offset_units = b->console->offset_units;
    p->console->has_raster_desc = b->console->has_raster_desc;
    p->console->raster_desc = b->console->raster_desc;
  }
  // The replaced states: `count` entries of 332 bytes, a type (0 depth-stencil, 1 rasterizer,
  // 2 blend, 3 sample mask, 4 pixel shader options, 5 depth-stencil options, 6 shader limits,
  // 7 tessellation parameters) and the state. A stream pipeline (the title's full description)
  // takes the D3D12 ones in place; a console pipeline takes blend, depth-stencil and rasterizer (in
  // place of its registers; GDK graphics-pso-overview.md derives one with another DepthBias). The
  // others are hints for the console's hardware.
  constexpr size_t kEntry = 4 + sizeof(D3D12_BLEND_DESC);
  std::string types;
  for (UINT k = 0; k < count && k < 16; ++k) {
    const uint8_t* e = static_cast<const uint8_t*>(desc) + k * kEntry;
    uint32_t type = 0;
    if (!read_guarded(e, &type, sizeof type)) break;
    types += (types.empty() ? "" : " ") + std::to_string(type);
    if (type == 0) {
      D3D12_DEPTH_STENCIL_DESC d{};
      if (!read_guarded(e + 4, &d, sizeof d)) continue;
      // (census) The console's own stencil operations (the GDK's D3D12XBOX_STENCIL_OP_ONE to _XNOR,
      // 9-16), which D3D12 on the host refuses: each description said once.
      const auto xbox_op = [](const D3D12_DEPTH_STENCILOP_DESC& f) {
        return f.StencilFailOp > D3D12_STENCIL_OP_DECR || f.StencilDepthFailOp > D3D12_STENCIL_OP_DECR || f.StencilPassOp > D3D12_STENCIL_OP_DECR;
      };
      if (d.StencilEnable && (xbox_op(d.FrontFace) || xbox_op(d.BackFace))) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
          logf("gpu: a derived pipeline's stencil writes with the console's own operations: front %u %u %u, back %u %u %u, masks 0x%02x 0x%02x",
               d.FrontFace.StencilFailOp, d.FrontFace.StencilDepthFailOp, d.FrontFace.StencilPassOp, d.BackFace.StencilFailOp,
               d.BackFace.StencilDepthFailOp, d.BackFace.StencilPassOp, d.StencilReadMask, d.StencilWriteMask);
        }
      }
      if (p->console) {
        p->console->has_depth_desc = true;
        p->console->depth_desc = d;
      }
      if (p->stream) p->stream->desc.DepthStencilState = d;
    } else if (type == 1) {
      D3D12_RASTERIZER_DESC r{};
      if (!read_guarded(e + 4, &r, sizeof r)) continue;
      if (p->console) {
        p->console->has_raster_desc = true;
        p->console->raster_desc = r;
      }
      if (p->stream) p->stream->desc.RasterizerState = r;
    } else if (type == 2) {
      D3D12_BLEND_DESC blend{};
      if (!read_guarded(e + 4, &blend, sizeof blend)) continue;
      if (p->console) {
        p->console->has_blend_desc = true;
        p->console->blend_desc = blend;
      }
      if (p->stream) p->stream->desc.BlendState = blend;
    } else if (type == 3) {
      UINT mask = UINT_MAX;
      if (p->stream && read_guarded(e + 4, &mask, sizeof mask)) p->stream->desc.SampleMask = mask;
    }
  }
  if (p->stream) {
    std::lock_guard g(p->stream->lock);
    make_stream_host(p);
  }
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("d3d12x: CreateDerivedGraphicsPipelineStateX: %s derived (states of types %s)%s = %p", b->made_by, types.c_str(),
         p->console || p->host || p->stream ? "" : " (the base has no host pipeline)", static_cast<void*>(p));
  }
  *out = p;
  return S_OK;
}

HRESULT create_console_pipeline(const char* how, bool compute, const void* desc, const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  PipelineState* p = new_pipeline(how, nullptr);
  capture_console_blocks(p, desc, compute);
  find_shaders(p, desc);
  log_first_bytes(how, desc, p);
  *out = p;
  return S_OK;
}

// Adds programs to the DXIL folder's current-form.txt (shader/service.h), each once.
std::mutex g_current_form_lock;
std::atomic<int> g_current_form_added{0};
void note_current_form(const std::filesystem::path& dir, std::initializer_list<std::string> programs) {
  std::lock_guard g(g_current_form_lock);
  const std::filesystem::path file = dir / shader::kCurrentFormFile;
  std::set<std::string> have;
  {
    std::ifstream in(file);
    for (std::string l; std::getline(in, l);) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (l.size() > 4 && l.compare(l.size() - 4, 4, " all") == 0) l.resize(l.size() - 4);  // "<marker> all": every speed form too
      have.insert(l);
    }
  }
  std::ofstream out(file, std::ios::app);
  for (const std::string& p : programs) {
    if (p.empty() || !have.insert(p).second) continue;
    out << p << '\n';
    ++g_current_form_added;
    logf("prebuild: %s takes today's translation (current-form.txt): a pipeline using it crashed AMD's compiler", p.c_str());
  }
}

int current_form_added() { return g_current_form_added.load(); }

int prebuild_graphics_pipelines(const std::wstring& cache) {
  if (!present::host_gpu()) {
    logf("prebuild: no host GPU");
    return 1;
  }
  set_pipeline_cache_dir(cache);
  const std::filesystem::path base(cache);
  const std::filesystem::path dir = base / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  const std::vector<GraphicsRecipe> recipes = read_graphics_recipes(base / "d3d12" / "graphics-recipes.bin");
  logf("prebuild: %zu graphics pipelines runs made", recipes.size());
  // Runs append the recipes they make: those past the count the last finished compile saw are new
  // since then, and built first.
  const std::filesystem::path seen_file = base / "d3d12" / "last-compile-recipes.txt";
  size_t seen = 0;
  {
    std::ifstream in(seen_file);
    in >> seen;
  }
  if (seen > recipes.size()) seen = 0;  // (the recipe file was made anew: none known)
  std::vector<size_t> order;
  order.reserve(recipes.size());
  for (size_t k = seen; k < recipes.size(); ++k) order.push_back(k);
  for (size_t k = 0; k < seen; ++k) order.push_back(k);
  const auto read = [&](const std::string& m) {
    std::ifstream in(dir / (m + ".dxil"), std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  std::atomic<int> failed{0}, waiting{0};
  std::atomic<size_t> next{0};
  // One driver compile a hardware thread: each runs on one thread, and graphics programs (well
  // under 1 MiB of DXIL) take well under a gigabyte each; half the threads left the CPU half idle.
  // AMERICAS_PREBUILD_JOBS sets another count.
  int workers = std::max(2, static_cast<int>(std::thread::hardware_concurrency()));
  if (char text[8] = {}; GetEnvironmentVariableA("AMERICAS_PREBUILD_JOBS", text, sizeof text)) {
    workers = std::max(1, std::atoi(text));
  }
  core::Progress::get().set_workers(workers);
  logf("prebuild: %d at a time", workers);
  set_compile_slots(workers);
  // Pipelines AMD's compiler crashed on (cache\d3d12\prebuild-skip.txt, by the name logged below:
  // tools' prebuild script finds them), and with AMERICAS_PREBUILD_ONLY=<file> only those listed.
  const auto lines_of = [](const std::filesystem::path& f) {
    std::set<std::string> s;
    std::ifstream in(f);
    for (std::string l; std::getline(in, l);) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (!l.empty()) s.insert(l);
    }
    return s;
  };
  const std::set<std::string> skip = skip_list(base);  // (entries whose programs changed are tried again)
  std::set<std::string> only;
  char only_file[1024] = {};
  const bool only_listed = GetEnvironmentVariableA("AMERICAS_PREBUILD_ONLY", only_file, sizeof only_file) != 0;
  if (only_listed) only = lines_of(only_file);
  std::atomic<int> skipped{0};
  core::Progress& board = core::Progress::get();
  {
    size_t graphics = 0, mesh = 0;
    for (const GraphicsRecipe& r : recipes) {
      if (only_listed && !only.count(recipe_name(r))) continue;
      ++(r.mesh ? mesh : graphics);
    }
    board.set_total(core::Progress::kGraphics, graphics);
    board.set_total(core::Progress::kMesh, mesh);
    size_t new_graphics = 0, new_mesh = 0;
    for (size_t k = seen; k < recipes.size(); ++k) {
      if (only_listed && !only.count(recipe_name(recipes[k]))) continue;
      ++(recipes[k].mesh ? new_mesh : new_graphics);
    }
    board.set_new(core::Progress::kGraphics, new_graphics);
    board.set_new(core::Progress::kMesh, new_mesh);
    logf("prebuild: %zu graphics and %zu mesh pipelines new since the last compile (built first)", new_graphics, new_mesh);
  }
  // Progress, every 5 s: how many of the pipelines are done, how many the driver had to compile
  // (the others were in its cache: found in well under a second), and the time left estimated
  // from the share that needs compiling and the driver's average time, over the threads.
  const ULONGLONG started = GetTickCount64();
  std::atomic<size_t> done{0}, compiled{0};
  std::atomic<uint64_t> compile_ms{0};
  std::mutex report_lock;
  ULONGLONG last_report = started;
  size_t total = recipes.size();
  if (only_listed) total = static_cast<size_t>(std::count_if(recipes.begin(), recipes.end(), [&](const GraphicsRecipe& r) { return only.count(recipe_name(r)) != 0; }));
  const auto progress = [&](bool force) {
    const ULONGLONG now = GetTickCount64();
    std::lock_guard g(report_lock);
    if (!force && now - last_report < 5000) return;
    last_report = now;
    const size_t d = done.load(), c = compiled.load(), left = total > d ? total - d : 0;
    const double avg = c ? double(compile_ms.load()) / double(c) / 1000.0 : 0.0;
    const double share = d ? double(c) / double(d) : 0.0;
    const double eta = double(left) * share * avg / std::max(workers, 1);
    const unsigned long long secs = (now - started) / 1000;
    char left_text[48];
    if (!left) std::snprintf(left_text, sizeof left_text, "none left");
    else if (!c) std::snprintf(left_text, sizeof left_text, "time left not known yet");
    else std::snprintf(left_text, sizeof left_text, "about %.0f min left", std::ceil(eta / 60.0));
    logf("prebuild: progress %zu of %zu (%.0f %%): %zu compiled by the driver (%.1f s each on average), %zu found in its cache; "
         "%llu min %02llu s so far, %s",
         d, total, total ? 100.0 * double(d) / double(total) : 100.0, c, avg, d - c, secs / 60, secs % 60, left_text);
  };
  // A compile runs the shaders step beside this one: wait until it knows which programs it still
  // compiles; a pipeline with one of those is built once that program is written.
  board.set_activity("graphics and mesh pipelines: waiting for the shaders step to look at every program");
  core::wait_programs_known();
  // Pipelines whose programs are being built in another slot: AMD's driver compiles a set of
  // programs once and the other pipelines with them wait in the driver for that compile, holding
  // their slots (2 of 8 threads idle, 2026-12-02). Such a pipeline is set aside (kBusy) and the
  // slot takes the next one; set aside, it comes last, found in the driver's cache by then.
  std::mutex building_lock;
  std::set<std::string> building;
  enum Handled { kHandled, kPending, kBusy };
  // One recipe: kPending while a program of it is still to come.
  const auto handle = [&](size_t index) -> Handled {
    {
      const GraphicsRecipe& r = recipes[index];
      const std::string name = recipe_name(r);
      if (only_listed && !only.count(name)) return kHandled;
      const core::Progress::Kind kind = r.mesh ? core::Progress::kMesh : core::Progress::kGraphics;
      // A mesh recipe with the plain pixel program while a linked one (inputs laid out as the
      // mesh program writes its packed outputs) exists: recorded before runs linked them. Runs
      // make it with the linked one now, so the compile does too (the plain one is refused by
      // D3D12: E_INVALIDARG, the signatures do not match).
      std::string ps_name = r.ps;
      if (r.mesh && !r.ps.empty() && r.ps.find('~') == std::string::npos) {
        std::error_code ec;
        if (std::filesystem::exists(dir / (r.ps + "~" + r.ms + ".dxil"), ec)) ps_name = r.ps + "~" + r.ms;
      }
      for (const std::string* program : std::initializer_list<const std::string*>{&r.vs, &ps_name, &r.ms}) {
        if (program->empty()) continue;
        std::string why;
        const core::ProgramState state = core::program_state(*program, &why);
        if (state == core::ProgramState::kPending) return kPending;
        if (state == core::ProgramState::kFailed) {
          ++done;
          board.failed_item(kind, name, "its program " + program->substr(0, 16) + " did not compile: " + why);
          return kHandled;
        }
      }
      const std::string programs = r.vs + "|" + ps_name + "|" + r.ms;
      {
        std::lock_guard g(building_lock);
        if (!building.insert(programs).second) return kBusy;
      }
      struct Built {
        std::mutex& lock;
        std::set<std::string>& set;
        const std::string& key;
        ~Built() {
          std::lock_guard g(lock);
          set.erase(key);
        }
      } built{building_lock, building, programs};
      ++done;
      if (skip.count(name)) {
        ++skipped;
        board.failed_item(kind, name, "not tried: AMD's compiler crashed or ran out of memory on it before (prebuild-skip.txt)");
        return kHandled;
      }
      const std::vector<uint8_t> vs = r.vs.empty() ? std::vector<uint8_t>{} : read(r.vs);
      const std::vector<uint8_t> ps = ps_name.empty() ? std::vector<uint8_t>{} : read(ps_name);
      const std::vector<uint8_t> ms = r.ms.empty() ? std::vector<uint8_t>{} : read(r.ms);
      if ((!r.vs.empty() && vs.empty()) || (!r.ps.empty() && ps.empty()) || (!r.ms.empty() && ms.empty())) {
        ++waiting;  // a program that did not translate or compile: none to build with
        board.failed_item(kind, name, "a program of it is missing (did not translate or compile: see failures.tsv)");
        return kHandled;
      }
      const std::string& what = name;
      const ULONGLONG t0 = GetTickCount64();
      logf("prebuild: building %s", what.c_str());
      const uint64_t item = board.begin(kind, name, vs.size() + ps.size() + ms.size());
      ID3D12PipelineState* pso = nullptr;
      if (r.mesh) {
        pso = make_host_mesh_pipeline(ms, ps, r.states);
      } else {
        // As console_host_pipeline and make_stream_host make it: the generated geometry shader
        // for a rect list or stages that do not link, the input layout, the states.
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = r.states;
        d.VS = {vs.data(), vs.size()};
        d.PS = ps.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{ps.data(), ps.size()};
        bool gs_failed = false;
        const std::vector<uint8_t> gs = vs.empty() ? std::vector<uint8_t>{} : geometry_shader(vs, ps, r.rect_list, gs_failed);
        if (gs_failed) {
          ++failed;
          board.end(item, core::Progress::kFailed, "its geometry shader (rect lists) could not be made");
          return kHandled;
        }
        if (!gs.empty()) d.GS = {gs.data(), gs.size()};
        std::vector<D3D12_INPUT_ELEMENT_DESC> elements = r.elements;
        for (size_t k = 0; k < elements.size(); ++k) elements[k].SemanticName = r.names[k].c_str();
        d.InputLayout = {elements.empty() ? nullptr : elements.data(), static_cast<UINT>(elements.size())};
        pso = make_host_graphics_pipeline(d, "a prebuilt pipeline");
      }
      board.end(item, progress_result(pso), pipeline_result_text(last_pipeline_result()));
      const ULONGLONG took = GetTickCount64() - t0;
      if (took >= 1000) {  // the driver compiled it (a pipeline in its cache is found in milliseconds)
        ++compiled;
        compile_ms += took;
      }
      logf("prebuild: %s: %s in %.0f s", what.c_str(), pso ? "built (or found)" : "FAILED", took / 1000.0);
      if (!pso) {
        ++failed;
        // AMD's compiler crashed on it: its programs take today's translation (current-form.txt),
        // which avoids crashes an older form met; the compile then runs again with them.
        if (last_pipeline_result().outcome == PipelineOutcome::kOnCrashList) {
          note_current_form(dir, {r.vs, ps_name, r.ms});
        }
        return kHandled;
      }
      save_pipeline_cache();
      pso->Release();
      return kHandled;
    }
  };
  // The recipes in order (new ones first); what waits for a program is taken again as programs
  // are written.
  std::mutex held_lock;
  std::deque<size_t> held;
  // Each recipe's place in the order the game asked for things (requests.txt, across kinds: the
  // shared compile slots go to the item asked for first); the rest keep their order here.
  std::vector<int64_t> asked(recipes.size());
  for (size_t at = 0; at < order.size(); ++at) {
    const int64_t o = core::request_order("pipeline " + recipe_name(recipes[order[at]]));
    asked[order[at]] = o == core::kUnrequested ? core::kUnrequested + static_cast<int64_t>(at) : o;
  }
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return asked[a] < asked[b]; });
  std::deque<size_t> busy;  // set aside: their programs were being built in another slot
  const auto work = [&] {
    for (size_t at; (at = next.fetch_add(1)) < recipes.size(); progress(false)) {
      core::set_current_order(asked[order[at]]);
      const Handled h = handle(order[at]);
      if (h != kHandled) {
        std::lock_guard g(held_lock);
        (h == kBusy ? busy : held).push_back(order[at]);
      }
    }
    for (;;) {
      size_t index;
      {
        std::lock_guard g(held_lock);
        if (busy.empty()) break;
        index = busy.front();
        busy.pop_front();
      }
      core::set_current_order(asked[index]);
      const Handled h = handle(index);
      if (h == kHandled) {
        progress(false);
        continue;
      }
      {
        std::lock_guard g(held_lock);
        (h == kBusy ? busy : held).push_back(index);
      }
      if (h == kBusy) Sleep(20);  // its programs still being built in another slot
    }
    uint64_t seen = 0;
    for (;;) {
      size_t index;
      {
        std::lock_guard g(held_lock);
        if (held.empty()) return;
        index = held.front();
        held.pop_front();
      }
      core::set_current_order(asked[index]);
      const Handled h = handle(index);
      if (h == kHandled) {
        progress(false);
        continue;
      }
      if (h == kBusy) {  // (a held pipeline now ready, its programs being built in another slot)
        Sleep(20);
        std::lock_guard g(held_lock);
        held.push_back(index);
        continue;
      }
      {
        std::lock_guard g(held_lock);
        held.push_back(index);
      }
      core::wait_program_change(seen);
    }
  };
  std::vector<std::thread> others;
  for (int k = 1; k < workers; ++k) others.emplace_back(work);
  work();
  for (std::thread& t : others) t.join();
  progress(true);
  board.set_activity("");
  logf("prebuild: graphics done, %d failed, %d with a program missing, %d not tried (on prebuild-skip.txt)", failed.load(), waiting.load(),
       skipped.load());
  // Every recipe up to here has been through a compile: the next one builds those after it first.
  if (!only_listed) std::ofstream(seen_file) << recipes.size() << '\n';
  return failed.load();
}

}  // namespace am::rt::d3d12x

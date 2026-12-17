// Host pipelines kept between runs: a D3D12 pipeline library under <cache>\d3d12. The first run
// pays for the driver's compile of every pipeline (seconds each for the largest, and gigabytes
// of commit while it compiles); later runs load them. Each pipeline is named by a SHA-256 of
// what its description holds; the driver refuses a library from another driver or adapter (an
// empty one is used then) and an entry whose description differs. Library calls are serialised:
// D3D12 does not promise that stores, loads and serialising may overlap. Driver compiles run one
// a hardware thread, and slow or memory-hungry ones are logged with the commit they added.

#include "runtime/d3d12x/pipeline_cache.h"

#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <semaphore>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "core/compile_state.h"
#include "core/sha256.h"
#include "core/text.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"
#include "shader/translate.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

struct Cache {
  std::mutex lock;
  bool tried = false;
  uint32_t tried_on = 0;  // the device generation it was opened (or tried) on
  ComPtr<ID3D12PipelineLibrary> library;
  std::vector<uint8_t> blob;  // the library was made from it: kept for the library's life
  fs::path file;
  uint64_t stored_since_save = 0;
  uint64_t saved_at = 0;  // tick of the last save
  std::atomic<uint64_t> loaded{0}, made{0};
};

Cache& cache() {
  static Cache* const c = new Cache;
  return *c;
}

fs::path& cache_dir_override() {
  static fs::path* const p = new fs::path;
  return *p;
}

void save_locked();

// A reattach: the library was made on the lost device. What it holds is written to its file
// first (the new device's library opens that), then it is let go; the next use opens it again.
void forget_library() {
  Cache& c = cache();
  std::lock_guard g(c.lock);
  save_locked();
  c.library.Reset();
  c.blob.clear();
  c.tried = false;
}

// Under the cache's lock: the library, opened from its file once a device (or empty). Not while
// a lost device is replaced: opened on the lost one it would fail, and stay missing on the new
// one (run 1203-0203: "no pipeline library (0x887a0005)" after a reattach).
ID3D12PipelineLibrary* library() {
  Cache& c = cache();
  if (present::gpu_lost()) return nullptr;
  if (c.tried && c.tried_on == present::gpu_generation()) return c.library.Get();
  if (c.tried) {  // made for an older device (its forget let it go): opened again
    c.library.Reset();
    c.blob.clear();
  }
  c.tried = true;
  c.tried_on = present::gpu_generation();
  static std::once_flag registered;
  std::call_once(registered, [] { present::on_gpu_reattach(30, &forget_library); });
  present::HostGpu* gpu = present::host_gpu();
  TitleProcess* p = process();
  const fs::path cache_dir = !cache_dir_override().empty() ? cache_dir_override() : p ? p->cache_dir() : fs::path();
  if (!gpu || cache_dir.empty()) return nullptr;
  ComPtr<ID3D12Device1> device;
  if (FAILED(gpu->device.As(&device))) return nullptr;
  std::error_code ec;
  const fs::path dir = cache_dir / L"d3d12";
  fs::create_directories(dir, ec);
  c.file = dir / L"host-pipelines.bin";
  {
    std::ifstream in(c.file, std::ios::binary);
    if (in) c.blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  HRESULT hr = c.blob.empty() ? E_FAIL : device->CreatePipelineLibrary(c.blob.data(), c.blob.size(), IID_PPV_ARGS(&c.library));
  if (FAILED(hr)) {
    if (!c.blob.empty()) logf("gpu: the pipeline library on disk is not usable here (0x%08lx): starting an empty one", static_cast<unsigned long>(hr));
    c.blob.clear();
    hr = device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&c.library));
    if (FAILED(hr)) {
      logf("gpu: no pipeline library (0x%08lx): pipelines are compiled every run", static_cast<unsigned long>(hr));
      return nullptr;
    }
  } else {
    logf("gpu: pipeline library: %s from %s", format_bytes(c.blob.size()).c_str(), narrow(c.file.wstring()).c_str());
  }
  return c.library.Get();
}

// Under the cache's lock: the library written to its file (atomically).
void save_locked() {
  Cache& c = cache();
  if (!c.library || !c.stored_since_save) return;
  // Not under AMD's GPU profiler (run-game.ps1 -GpuProfile): run 1217-2307 found the library
  // refused (0x887e0002, the driver's version) after profiled runs, compiled every pipeline anew
  // and wrote its own 190 KiB library over the 2,700 pipelines of the user's runs.
  static const bool profiled = GetEnvironmentVariableA("AMERICAS_RGP_PROFILE", nullptr, 0) != 0;
  if (profiled) return;
  const SIZE_T size = c.library->GetSerializedSize();
  std::vector<uint8_t> bytes(size);
  if (!size || FAILED(c.library->Serialize(bytes.data(), size))) return;
  const fs::path tmp = c.file.wstring() + L".tmp";
  {
    std::ofstream out(tmp, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) return;
  }
  std::error_code ec;
  fs::rename(tmp, c.file, ec);
  c.stored_since_save = 0;
  c.saved_at = GetTickCount64();
}

std::wstring name_of(const char* kind, const std::vector<std::span<const uint8_t>>& parts) {
  std::vector<uint8_t> all(kind, kind + std::strlen(kind) + 1);
  const std::string version = "translator " + std::to_string(shader::kTranslatorVersion) + " root 1";
  all.insert(all.end(), version.begin(), version.end() + 1);
  for (const auto& p : parts) {
    const uint64_t n = p.size();
    all.insert(all.end(), reinterpret_cast<const uint8_t*>(&n), reinterpret_cast<const uint8_t*>(&n) + 8);
    all.insert(all.end(), p.begin(), p.end());
  }
  const auto h = sha256(all);
  return h ? widen(hex_bytes(h->data(), h->size())) : std::wstring();
}

template <typename T>
std::span<const uint8_t> bytes_of(const T& x) {
  return {reinterpret_cast<const uint8_t*>(&x), sizeof x};
}
std::span<const uint8_t> code_of(const D3D12_SHADER_BYTECODE& b) {
  return {static_cast<const uint8_t*>(b.pShaderBytecode), b.pShaderBytecode ? b.BytecodeLength : 0};
}

// Driver compiles take slots of the pool they share with DXC (core/compile_state.h): one a
// hardware thread; a program over 1 MiB of DXIL takes all of them (compile, below).
thread_local bool g_compiler_crashed = false;  // the last compile on this thread crashed the driver's compiler

uint64_t commit_now() {
  PROCESS_MEMORY_COUNTERS_EX pm{};
  pm.cb = sizeof pm;
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
  return pm.PrivateUsage;
}

// A fault in another module than ours while the driver compiles: its compiler crashed (AMD's
// does on a few of the title's programs, an access violation inside amdxc64.dll). Title images
// are not modules Windows knows, so a fault in title code is not taken for one.
int driver_fault(const EXCEPTION_POINTERS* e) {
  const DWORD code = e->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
      code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_ARRAY_BOUNDS_EXCEEDED) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  HMODULE at = nullptr, ours = nullptr;
  const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
  if (!GetModuleHandleExW(flags, static_cast<LPCWSTR>(e->ExceptionRecord->ExceptionAddress), &at) ||
      !GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&driver_fault), &ours) || at == ours) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  return EXCEPTION_EXECUTE_HANDLER;
}

// make() with the driver's crashes caught: null and `*crashed` then. Nothing here has a destructor
// (no unwinding past the driver's frames is needed for this frame).
template <typename Make>
ID3D12PipelineState* guarded_make(Make& make, bool* crashed) {
  __try {
    return make();
  } __except (driver_fault(GetExceptionInformation())) {
    *crashed = true;
    return nullptr;
  }
}

thread_local PipelineResult t_last;
// Sets this thread's last result and passes the pipeline on.
ID3D12PipelineState* outcome(ID3D12PipelineState* pso, PipelineOutcome o, HRESULT hr = S_OK) {
  if (!pso && o == PipelineOutcome::kFailed) {
    // On a lost device every creation fails: that is no refusal (run play, 2026-12-15: 499
    // graphics and 594 mesh pipelines counted refused after the device hung, 0 and 4 before).
    present::HostGpu* gpu = present::host_gpu();
    const bool lost = hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DEVICE_RESET ||
                      (gpu && gpu->device && FAILED(gpu->device->GetDeviceRemovedReason()));
    if (lost) o = PipelineOutcome::kDeviceLost;
  }
  t_last = {o, hr};
  return pso;
}

// Pipelines the driver's compiler crashed on (cache\d3d12\compiler-crashes.txt, by their library
// names): never handed to it again, in this run or later ones.
struct Crashes {
  std::mutex lock;
  bool read = false;
  std::set<std::wstring> names;
};
Crashes& crashes() {
  static Crashes* const c = new Crashes;
  return *c;
}

fs::path compiler_crashes_file() {
  TitleProcess* p = process();
  const fs::path cache_dir = !cache_dir_override().empty() ? cache_dir_override() : p ? p->cache_dir() : fs::path();
  return cache_dir.empty() ? fs::path() : cache_dir / L"d3d12" / L"compiler-crashes.txt";
}

bool compiler_crashed_on(const std::wstring& name) {
  if (name.empty()) return false;
  Crashes& c = crashes();
  std::lock_guard g(c.lock);
  if (!c.read) {
    c.read = true;
    std::wifstream in(compiler_crashes_file());
    for (std::wstring l; std::getline(in, l);) {
      while (!l.empty() && (l.back() == L'\r' || l.back() == L' ')) l.pop_back();
      if (!l.empty()) c.names.insert(l);
    }
  }
  return c.names.count(name) != 0;
}

std::atomic<void (*)()> g_after_crash{nullptr};

void note_compiler_crash(const char* what, const std::wstring& name) {
  logf("gpu: the driver's compiler crashed on a %s pipeline (%s): not made, its draws skipped; not tried again", what,
       narrow(name).substr(0, 16).c_str());
  if (!name.empty()) {
    Crashes& c = crashes();
    std::lock_guard g(c.lock);
    if (c.names.insert(name).second) {
      if (const fs::path f = compiler_crashes_file(); !f.empty()) std::wofstream(f, std::ios::app) << name << L"\n";
    }
  }
  // The crash is caught, but the driver's compiler may still hold its own locks from the thread
  // that crashed: later compiles in this process then wait forever (seen: every pipeline after a
  // crash hung at no CPU). A compile ends its worker here (the caller's handler) and starts anew.
  if (void (*after)() = g_after_crash.load()) after();
}

template <typename Make>
ID3D12PipelineState* compile(const char* what, uint64_t code_bytes, Make make) {
  // A large program (over 1 MiB of DXIL: about 7 GB of driver memory at its peak) compiles alone:
  // it takes every slot, one large one at a time so two cannot each hold some and wait.
  static std::mutex large;
  const bool alone = code_bytes > (1u << 20);
  const int slots = alone ? core::compile_slot_count() : 1;
  if (alone) {
    std::lock_guard g(large);
    core::acquire_compile_slots(slots);
  } else {
    core::acquire_compile_slots(1);
  }
  const uint64_t before = commit_now();
  const ULONGLONG start = GetTickCount64();
  bool crashed = false;
  ID3D12PipelineState* pso = guarded_make(make, &crashed);
  g_compiler_crashed = crashed;
  const ULONGLONG took = GetTickCount64() - start;
  const int64_t added = static_cast<int64_t>(commit_now()) - static_cast<int64_t>(before);
  core::release_compile_slots(slots);
  static std::atomic<int> told{0};
  if ((took > 2000 || added > (int64_t{256} << 20)) && told.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: the driver compiled a %s pipeline (%s of DXIL) in %llu ms; process commit %s%s since", what,
         format_bytes(code_bytes).c_str(), static_cast<unsigned long long>(took), added < 0 ? "-" : "+",
         format_bytes(static_cast<uint64_t>(added < 0 ? -added : added)).c_str());
  }
  return pso;
}

// The first library misses and refused stores of a run are logged (run 69 loaded none of the
// library's pipelines: a miss whose store is then refused had its name there with another
// description, one whose store goes had no entry), every one with AMERICAS_TRACE_LIBRARY.
std::atomic<int> g_misses_told{0}, g_refusals_told{0};
bool tell_library(std::atomic<int>& told) {
  static const bool all = GetEnvironmentVariableA("AMERICAS_TRACE_LIBRARY", nullptr, 0) != 0;
  return all || told.fetch_add(1, std::memory_order_relaxed) < 6;
}

void store(const std::wstring& name, ID3D12PipelineState* pso) {
  if (name.empty() || !pso) return;
  Cache& c = cache();
  std::lock_guard g(c.lock);
  ID3D12PipelineLibrary* lib = library();
  if (!lib) return;
  const HRESULT hr = lib->StorePipeline(name.c_str(), pso);
  if (SUCCEEDED(hr)) {
    // Saved every 64 new pipelines, 10 s after the last save (and by save_pipeline_cache), so
    // a run that ends early keeps what it compiled.
    if (++c.stored_since_save >= 64 || GetTickCount64() - c.saved_at >= 10000) save_locked();
  } else if (tell_library(g_refusals_told)) {
    logf("gpu: library store refused (0x%08lx): %s", static_cast<unsigned long>(hr), narrow(name).substr(0, 16).c_str());
  }
}

}  // namespace

std::string canonical_states(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
  std::string out;
  const auto put = [&](uint64_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof v); };
  const auto bits = [](float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof u);
    return uint64_t{u};
  };
  put(static_cast<uint64_t>(d.BlendState.AlphaToCoverageEnable));
  put(static_cast<uint64_t>(d.BlendState.IndependentBlendEnable));
  for (const D3D12_RENDER_TARGET_BLEND_DESC& t : d.BlendState.RenderTarget) {
    for (const int64_t v : {int64_t{t.BlendEnable}, int64_t{t.LogicOpEnable}, int64_t{t.SrcBlend}, int64_t{t.DestBlend}, int64_t{t.BlendOp},
                            int64_t{t.SrcBlendAlpha}, int64_t{t.DestBlendAlpha}, int64_t{t.BlendOpAlpha}, int64_t{t.LogicOp},
                            int64_t{t.RenderTargetWriteMask}}) {
      put(static_cast<uint64_t>(v));
    }
  }
  put(d.SampleMask);
  const D3D12_RASTERIZER_DESC& r = d.RasterizerState;
  for (const int64_t v : {int64_t{r.FillMode}, int64_t{r.CullMode}, int64_t{r.FrontCounterClockwise}, int64_t{r.DepthBias},
                          int64_t{r.DepthClipEnable}, int64_t{r.MultisampleEnable}, int64_t{r.AntialiasedLineEnable}, int64_t{r.ForcedSampleCount},
                          int64_t{r.ConservativeRaster}}) {
    put(static_cast<uint64_t>(v));
  }
  put(bits(r.DepthBiasClamp));
  put(bits(r.SlopeScaledDepthBias));
  const D3D12_DEPTH_STENCIL_DESC& z = d.DepthStencilState;
  for (const int64_t v : {int64_t{z.DepthEnable}, int64_t{z.DepthWriteMask}, int64_t{z.DepthFunc}, int64_t{z.StencilEnable},
                          int64_t{z.StencilReadMask}, int64_t{z.StencilWriteMask}}) {
    put(static_cast<uint64_t>(v));
  }
  for (const D3D12_DEPTH_STENCILOP_DESC& f : {z.FrontFace, z.BackFace}) {
    for (const int64_t v : {int64_t{f.StencilFailOp}, int64_t{f.StencilDepthFailOp}, int64_t{f.StencilPassOp}, int64_t{f.StencilFunc}}) {
      put(static_cast<uint64_t>(v));
    }
  }
  put(d.IBStripCutValue);
  put(d.PrimitiveTopologyType);
  put(d.NumRenderTargets);
  for (const DXGI_FORMAT f : d.RTVFormats) put(f);
  put(d.DSVFormat);
  put(d.SampleDesc.Count);
  put(d.SampleDesc.Quality);
  put(d.NodeMask);
  put(d.Flags);
  return out;
}

// Each in a GpuUse scope (the caller's root signature should be in the caller's): a reattach
// waits for a pipeline under way; while one is under way, none is made.
ID3D12PipelineState* cached_compute_pipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, std::span<const uint8_t> root) {
  present::GpuUse use;
  if (!use.ok()) return outcome(nullptr, PipelineOutcome::kFailed, DXGI_ERROR_DEVICE_REMOVED);
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return nullptr;
  const std::wstring name = root.empty() ? name_of("compute", {code_of(desc.CS), bytes_of(desc.NodeMask), bytes_of(desc.Flags)})
                                         : name_of("compute", {code_of(desc.CS), bytes_of(desc.NodeMask), bytes_of(desc.Flags), root});
  Cache& c = cache();
  if (!name.empty()) {
    std::lock_guard g(c.lock);
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineLibrary* lib = library();
    const HRESULT got = lib ? lib->LoadComputePipeline(name.c_str(), &desc, IID_PPV_ARGS(&pso)) : E_FAIL;
    if (SUCCEEDED(got)) {
      ++c.loaded;
      return outcome(pso, PipelineOutcome::kBuiltBefore);
    }
    if (lib && tell_library(g_misses_told)) {
      logf("gpu: library miss (0x%08lx): compute %s", static_cast<unsigned long>(got), narrow(name).substr(0, 16).c_str());
    }
  }
  if (compiler_crashed_on(name)) return outcome(nullptr, PipelineOutcome::kOnCrashList);
  HRESULT hr = E_FAIL;
  ID3D12PipelineState* pso = compile("compute", desc.CS.BytecodeLength, [&] {
    ID3D12PipelineState* p = nullptr;
    hr = gpu->device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&p));
    return SUCCEEDED(hr) ? p : nullptr;
  });
  if (g_compiler_crashed) note_compiler_crash("compute", name);
  if (pso) {
    ++c.made;
    store(name, pso);
  }
  return outcome(pso, pso ? PipelineOutcome::kCompiled : g_compiler_crashed ? PipelineOutcome::kCrashed : PipelineOutcome::kFailed, hr);
}

thread_local bool t_library_only = false;
void set_library_only(bool on) { t_library_only = on; }
bool library_only() { return t_library_only; }

ID3D12PipelineState* cached_graphics_pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, HRESULT* result, std::span<const uint8_t> root) {
  present::GpuUse use;
  if (result) *result = use.ok() ? E_FAIL : DXGI_ERROR_DEVICE_REMOVED;
  if (!use.ok()) return outcome(nullptr, PipelineOutcome::kFailed, DXGI_ERROR_DEVICE_REMOVED);
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return nullptr;
  // Its states field by field (a prebuild makes the same description from a recipe: padding may
  // differ), its programs and input layout.
  const std::string states = canonical_states(desc);
  std::string layout;
  for (UINT k = 0; k < desc.InputLayout.NumElements; ++k) {
    const D3D12_INPUT_ELEMENT_DESC& e = desc.InputLayout.pInputElementDescs[k];
    layout += (e.SemanticName ? e.SemanticName : "") + std::string("/") + std::to_string(e.SemanticIndex) + "/" + std::to_string(e.Format) +
              "/" + std::to_string(e.InputSlot) + "/" + std::to_string(e.AlignedByteOffset) + "/" + std::to_string(e.InputSlotClass) + "/" +
              std::to_string(e.InstanceDataStepRate) + ";";
  }
  // (The root signature's blob only where given: the translated pipelines keep their names.)
  std::vector<std::span<const uint8_t>> parts = {{reinterpret_cast<const uint8_t*>(states.data()), states.size()},
                                                 code_of(desc.VS),
                                                 code_of(desc.PS),
                                                 code_of(desc.GS),
                                                 code_of(desc.DS),
                                                 code_of(desc.HS),
                                                 {reinterpret_cast<const uint8_t*>(layout.data()), layout.size()}};
  if (!root.empty()) parts.push_back(root);
  const std::wstring name = name_of("graphics states", parts);
  Cache& c = cache();
  if (!name.empty()) {
    std::lock_guard g(c.lock);
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineLibrary* lib = library();
    const HRESULT got = lib ? lib->LoadGraphicsPipeline(name.c_str(), &desc, IID_PPV_ARGS(&pso)) : E_FAIL;
    if (SUCCEEDED(got)) {
      ++c.loaded;
      if (result) *result = S_OK;
      return outcome(pso, PipelineOutcome::kBuiltBefore);
    }
    if (lib && tell_library(g_misses_told)) {
      logf("gpu: library miss (0x%08lx): graphics %s, GS %zu bytes", static_cast<unsigned long>(got), narrow(name).substr(0, 16).c_str(),
           static_cast<size_t>(desc.GS.BytecodeLength));
    }
  }
  // The programs this thread hands the driver, kept until its next build: when the driver's
  // compiler crashes the process, the crashing thread's files name the pipeline.
  if (!c.file.empty()) {
    const fs::path dir = c.file.parent_path() / L"building";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::wstring tid = std::to_wstring(GetCurrentThreadId());
    for (const auto& [stage, code] : {std::pair{L"vs", desc.VS}, {L"ps", desc.PS}, {L"gs", desc.GS}}) {
      const fs::path f = dir / (tid + L"-" + stage + L".dxil");
      if (code.pShaderBytecode) {
        std::ofstream(f, std::ios::binary).write(static_cast<const char*>(code.pShaderBytecode), static_cast<std::streamsize>(code.BytecodeLength));
      } else {
        fs::remove(f, ec);
      }
    }
  }
  if (t_library_only) return nullptr;  // (set_library_only: a miss is made elsewhere)
  HRESULT hr = E_FAIL;
  if (compiler_crashed_on(name)) return outcome(nullptr, PipelineOutcome::kOnCrashList);
  ID3D12PipelineState* pso = compile("graphics", desc.VS.BytecodeLength + desc.PS.BytecodeLength + desc.GS.BytecodeLength, [&] {
    ID3D12PipelineState* p = nullptr;
    hr = gpu->device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&p));
    return SUCCEEDED(hr) ? p : nullptr;
  });
  if (g_compiler_crashed) note_compiler_crash("graphics", name);
  if (result) *result = hr;
  if (pso) {
    ++c.made;
    store(name, pso);
  }
  return outcome(pso, pso ? PipelineOutcome::kCompiled : g_compiler_crashed ? PipelineOutcome::kCrashed : PipelineOutcome::kFailed, hr);
}

ID3D12PipelineState* cached_stream_pipeline(const char* kind, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                                            const std::vector<std::span<const uint8_t>>& identity, uint64_t code_bytes, HRESULT* result) {
  present::GpuUse use;
  if (result) *result = use.ok() ? E_FAIL : DXGI_ERROR_DEVICE_REMOVED;
  if (!use.ok()) return outcome(nullptr, PipelineOutcome::kFailed, DXGI_ERROR_DEVICE_REMOVED);
  present::HostGpu* gpu = present::host_gpu();
  ComPtr<ID3D12Device2> device;
  if (!gpu || FAILED(gpu->device.As(&device))) return nullptr;
  const std::wstring name = name_of(kind, identity);
  Cache& c = cache();
  if (!name.empty()) {
    std::lock_guard g(c.lock);
    ComPtr<ID3D12PipelineLibrary1> lib;
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineLibrary* l = library();
    const HRESULT qi = l ? l->QueryInterface(IID_PPV_ARGS(&lib)) : E_FAIL;
    const HRESULT got = SUCCEEDED(qi) ? lib->LoadPipeline(name.c_str(), &desc, IID_PPV_ARGS(&pso)) : qi;
    if (SUCCEEDED(got)) {
      ++c.loaded;
      if (result) *result = S_OK;
      return outcome(pso, PipelineOutcome::kBuiltBefore);
    }
    if (l && tell_library(g_misses_told)) {
      logf("gpu: library miss (0x%08lx): %s %s", static_cast<unsigned long>(got), kind, narrow(name).substr(0, 16).c_str());
    }
  }
  if (t_library_only) return nullptr;  // (set_library_only: a miss is made elsewhere)
  HRESULT hr = E_FAIL;
  if (compiler_crashed_on(name)) return outcome(nullptr, PipelineOutcome::kOnCrashList);
  ID3D12PipelineState* pso = compile(kind, code_bytes, [&] {
    ID3D12PipelineState* p = nullptr;
    hr = device->CreatePipelineState(&desc, IID_PPV_ARGS(&p));
    return SUCCEEDED(hr) ? p : nullptr;
  });
  if (g_compiler_crashed) note_compiler_crash(kind, name);
  if (result) *result = hr;
  if (pso) {
    ++c.made;
    store(name, pso);
  }
  return outcome(pso, pso ? PipelineOutcome::kCompiled : g_compiler_crashed ? PipelineOutcome::kCrashed : PipelineOutcome::kFailed, hr);
}

PipelineResult last_pipeline_result() { return t_last; }

void set_after_compiler_crash(void (*after)()) { g_after_crash = after; }

namespace {
// The programs a skip-list name names: the first 16 hex digits of each.
std::vector<std::string> named_programs(const std::string& name) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at < name.size()) {
    size_t end = name.find(' ', at);
    if (end == std::string::npos) end = name.size();
    const std::string word = name.substr(at, end - at);
    if (word.size() >= 16 && word.find_first_not_of("0123456789abcdef") == std::string::npos) out.push_back(word.substr(0, 16));
    at = end + 1;
  }
  return out;
}
int64_t unix_now() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
}  // namespace

std::set<std::string> skip_list(const fs::path& cache) {
  struct Entry {
    std::string name;
    int64_t when = 0;
  };
  std::vector<Entry> entries;
  {
    std::ifstream in(cache / "d3d12" / "prebuild-skip.txt");
    for (std::string l; std::getline(in, l);) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (l.empty()) continue;
      const size_t tab = l.find('\t');
      entries.push_back({l.substr(0, tab), tab == std::string::npos ? 0 : std::atoll(l.c_str() + tab + 1)});
    }
  }
  std::set<std::string> out;
  if (entries.empty()) return out;
  // The newest DXIL of each program the entries name (one look through the directory).
  std::map<std::string, int64_t> newest;
  for (const Entry& e : entries) {
    for (const std::string& p : named_programs(e.name)) newest[p] = -1;
  }
  std::error_code ec;
  const fs::path dxil = cache / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  for (const auto& f : fs::directory_iterator(dxil, ec)) {
    const std::string file = f.path().filename().string();
    if (file.size() < 16) continue;
    const auto it = newest.find(file.substr(0, 16));
    if (it == newest.end()) continue;
    const auto when = std::chrono::clock_cast<std::chrono::system_clock>(f.last_write_time(ec));
    it->second = std::max<int64_t>(it->second, std::chrono::duration_cast<std::chrono::seconds>(when.time_since_epoch()).count());
  }
  size_t retried = 0;
  for (const Entry& e : entries) {
    bool stands = e.when > 0;
    if (e.name.rfind("lifted ", 0) == 0) {
      // A lifted program: its lifted DXIL (shaders\lifted\<marker>.dxil), not a translation's;
      // lifted anew (a lifter fix) it is tried again.
      const auto when = fs::last_write_time(cache / "shaders" / "lifted" / (e.name.substr(7) + ".dxil"), ec);
      const int64_t t = ec ? -1 : std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(when).time_since_epoch()).count();
      stands = stands && t >= 0 && t <= e.when;
      if (stands) out.insert(e.name);
      else ++retried;
      continue;
    }
    for (const std::string& p : named_programs(e.name)) stands = stands && newest[p] >= 0 && newest[p] <= e.when;
    if (stands) out.insert(e.name);
    else ++retried;
  }
  static std::atomic<bool> told{false};
  if (!told.exchange(true)) {
    logf("skip list: %zu entries stand, %zu tried again (their programs changed since, or the entry kept no time)", out.size(), retried);
  }
  return out;
}

void add_to_skip_list(const fs::path& cache, const std::string& name) {
  std::error_code ec;
  fs::create_directories(cache / "d3d12", ec);
  std::ofstream(cache / "d3d12" / "prebuild-skip.txt", std::ios::app) << name << '\t' << unix_now() << '\n';
}

std::string pipeline_result_text(const PipelineResult& r) {
  char hr[16];
  std::snprintf(hr, sizeof hr, "0x%08lx", static_cast<unsigned long>(r.hr));
  switch (r.outcome) {
    case PipelineOutcome::kBuiltBefore: return "built before (in the pipeline library)";
    case PipelineOutcome::kCompiled: return "compiled now";
    case PipelineOutcome::kOnCrashList: return "not tried: AMD's compiler crashed on it before (cache\\d3d12\\compiler-crashes.txt)";
    case PipelineOutcome::kCrashed: return "AMD's compiler crashed on it now (added to compiler-crashes.txt)";
    case PipelineOutcome::kFailed: return std::string("D3D12 refused it (") + hr + ")";
    case PipelineOutcome::kDeviceLost: return std::string("not made: the device was lost (") + hr + ")";
    default: return "not built (its programs are missing)";
  }
}

void set_pipeline_cache_dir(const fs::path& dir) { cache_dir_override() = dir; }

void set_compile_slots(int slots) {
  // Raised only (a compile's steps each ask for the CPU's threads; none lowers another's).
  if (slots > core::compile_slot_count()) core::set_compile_slot_count(std::max(2, slots));
}

void save_pipeline_cache() {
  Cache& c = cache();
  std::lock_guard g(c.lock);
  save_locked();
}

uint64_t pipelines_compiled() { return cache().made.load(std::memory_order_relaxed); }

std::string pipeline_cache_counts() {
  Cache& c = cache();
  return "pipelines loaded from the library " + std::to_string(c.loaded.load()) + ", compiled " + std::to_string(c.made.load());
}

}  // namespace am::rt::d3d12x

// amd_fidelityfx_loader_xbox.dll, which the title imports ffxCreateContext, ffxDestroyContext,
// ffxDispatch and ffxQuery from: served by AMD's PC build of FidelityFX
// (amd_fidelityfx_upscaler_dx12.dll, the FidelityFX SDK's signed binary, MIT) on the host GPU
// instead of the console build, whose GPU programs are the console's machine code (the user,
// 2026-12-09: the same settings, just for the PC). lobomfz--victory-xmem, revictory and vesper
// (victory-hle modules/fidelityfx.rs) serve the same loader the same way.
//
// Both builds have the same API (the SDK's ffx_api.h): five functions over chains of
// descriptions, each a u64 type and the next one's address. What names the console is changed:
// the backend description (the console's type 0x01000002 with its device; the PC's 2 with the
// host device), the queries that name a device, and an upscaling's command list and resources
// (their host list and host textures, recorded at the call's place in the title's list:
// record_host_step). Everything else passes through as the title gives it: the context's flags
// and sizes, and each upscaling's jitter, motion-vector scale, sizes, sharpening, frame time,
// pre-exposure, reset, camera values and flags. The upscaler is the newest FSR 4 the PC build
// offers on this GPU (the console's is FSR 4: its build is named
// amd_fidelityfx_upscaler_xbox_fsr4_full_720p1080p_input_sanitize_scarlett_opt2.dll), else the
// newest FSR 3.1.
//
// The PC build is looked for in AMERICAS_FIDELITYFX_DIR (`off`: not used), else in
// <data>\tools\fidelityfx-sdk-<version>\bin above the runtime's folder. Without it the title's
// own console build stays (and title_settings.cpp gives the title its own temporal upscaler).

#include "runtime/hle/fidelityfx.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "runtime/d3d12x/commands.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::hle {
namespace {

namespace fs = std::filesystem;

// Return codes (FfxApiReturnCodes).
constexpr uint32_t kOk = 0, kError = 1, kUnknownType = 2, kNoProvider = 4, kParameter = 6;

// Description types (ffx_api.h, ffx_upscale.h, dx12/ffx_api_dx12.h).
constexpr uint64_t kGetVersions = 4, kOverrideVersion = 5, kGetProviderVersion = 6;
constexpr uint64_t kHostBackend = 2;               // FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12
constexpr uint64_t kConsoleBackend = 0x01000002;   // the console build's backend description
constexpr uint64_t kCreateUpscale = 0x10000;
constexpr uint64_t kDispatchUpscale = 0x10001;
constexpr uint64_t kMemoryUsageV2 = 0x10009;       // names a device
constexpr uint64_t kGenerateReactive = 0x10006;
constexpr uint64_t kUpscaleVersion = 0x1000b;      // the API version the title was built against

// Resource states (FfxApiResourceState).
constexpr uint32_t kStateUav = 1 << 1, kStateComputeRead = 1 << 2;

struct Header {
  uint64_t type;
  Header* next;
};
struct CreateUpscale {
  Header header;
  uint32_t flags;
  uint32_t max_render[2];
  uint32_t max_output[2];
  void (*message)(uint32_t type, const wchar_t* text);
};
struct Backend {
  Header header;
  ID3D12Device* device;
};
struct OverrideVersion {
  Header header;
  uint64_t id;
};
struct UpscaleVersion {
  Header header;
  uint32_t version;
};
struct GetVersions {
  Header header;
  uint64_t create_type;
  void* device;
  uint64_t* count;
  uint64_t* ids;
  const char** names;
};
struct ProviderVersion {
  Header header;
  uint64_t id;
  const char* name;
};
struct MemoryUsageV2 {
  Header header;
  void* device;
  uint32_t max_render[2], max_output[2], flags;
  void* usage;
};
struct Resource {
  void* resource;
  uint32_t description[8];  // type, format, width, height, depth, mips, flags, usage
  uint32_t state;
};
// One upscaling: the list, then colour, depth, motion vectors, exposure, reactive mask,
// transparency and composition mask, output; then what passes through.
struct DispatchUpscale {
  Header header;
  void* list;
  Resource resources[7];
  float jitter[2], motion_scale[2];
  uint32_t render_size[2], upscale_size[2];
  uint32_t rest[10];  // sharpening on and how much, frame time, pre-exposure, reset, camera near, far, field of view, metres, flags
};
// A reactive mask made from the opaque-only and the whole colour.
struct DispatchReactive {
  Header header;
  void* list;
  Resource resources[3];  // opaque-only colour, colour before upscaling, the mask made
  uint32_t render_size[2];
  uint32_t rest[4];  // scale, cutoff, binary value, flags
};
static_assert(sizeof(CreateUpscale) == 0x30 && sizeof(Resource) == 0x30 && sizeof(DispatchUpscale) == 0x1b0 &&
              sizeof(DispatchReactive) == 0xc0);

using Create = uint32_t (*)(void** context, Header* desc, const void* memory);
using Destroy = uint32_t (*)(void** context, const void* memory);
using Call = uint32_t (*)(void** context, Header* desc);

struct Pc {
  HMODULE module = nullptr;
  Create create = nullptr;
  Destroy destroy = nullptr;
  Call configure = nullptr, query = nullptr, dispatch = nullptr;
  fs::path path;
};

// Each context the title made: its creation as the title gave it (the console's backend out), and
// the PC context made from it on the current device (again after a reattach).
struct Context {
  std::mutex lock;
  CreateUpscale create{};
  bool has_version = false;
  UpscaleVersion version{};
  void* pc = nullptr;
  uint32_t generation = 0;
  bool reset_next = false;  // made again: its history is gone
  uint64_t dispatches = 0;
};

std::mutex g_lock;
std::set<Context*> g_contexts;
uint64_t g_provider = 0;  // the upscaler version picked, once (0: not yet)
std::string g_provider_name;

void message(uint32_t type, const wchar_t* text) {
  static std::atomic<int> told{0};
  if (!text || told.fetch_add(1, std::memory_order_relaxed) >= 64) return;
  std::string s;
  for (const wchar_t* p = text; *p && s.size() < 400; ++p) s += *p < 128 ? static_cast<char>(*p) : '?';
  logf("fidelityfx: PC build %s: %s", type == 0 ? "error" : "warning", s.c_str());
}

fs::path find_pc_build() {
  wchar_t env[MAX_PATH] = {};
  if (const DWORD n = GetEnvironmentVariableW(L"AMERICAS_FIDELITYFX_DIR", env, MAX_PATH); n && n < MAX_PATH) {
    if (std::wstring(env) == L"off") return {};
    return fs::path(env) / L"amd_fidelityfx_upscaler_dx12.dll";
  }
  wchar_t self[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::error_code ec;
  for (fs::path dir = fs::path(self).parent_path(); !dir.empty() && dir != dir.parent_path(); dir = dir.parent_path()) {
    const fs::path tools = dir / L"tools";
    if (!fs::is_directory(tools, ec)) continue;
    std::vector<fs::path> found;
    for (const auto& e : fs::directory_iterator(tools, ec)) {
      const fs::path dll = e.path() / L"bin" / L"amd_fidelityfx_upscaler_dx12.dll";
      if (e.path().filename().wstring().rfind(L"fidelityfx-sdk-", 0) == 0 && fs::exists(dll, ec)) found.push_back(dll);
    }
    if (!found.empty()) return *std::max_element(found.begin(), found.end());
  }
  return {};
}

const Pc* pc() {
  static const Pc* loaded = [] () -> const Pc* {
    const fs::path path = find_pc_build();
    if (path.empty()) {
      logf("fidelityfx: no PC build (AMERICAS_FIDELITYFX_DIR, or tools\\fidelityfx-sdk-*\\bin): the title's console build stays");
      return nullptr;
    }
    // Its own folder and System32 only.
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) {
      logf("fidelityfx: %s did not load (error %lu): the title's console build stays", path.string().c_str(), GetLastError());
      return nullptr;
    }
    auto* p = new Pc;
    p->module = m;
    p->path = path;
    p->create = reinterpret_cast<Create>(GetProcAddress(m, "ffxCreateContext"));
    p->destroy = reinterpret_cast<Destroy>(GetProcAddress(m, "ffxDestroyContext"));
    p->configure = reinterpret_cast<Call>(GetProcAddress(m, "ffxConfigure"));
    p->query = reinterpret_cast<Call>(GetProcAddress(m, "ffxQuery"));
    p->dispatch = reinterpret_cast<Call>(GetProcAddress(m, "ffxDispatch"));
    if (!p->create || !p->destroy || !p->configure || !p->query || !p->dispatch) {
      logf("fidelityfx: %s lacks the API's functions: the title's console build stays", path.string().c_str());
      FreeLibrary(m);
      delete p;
      return nullptr;
    }
    logf("fidelityfx: the PC build %s serves the title's FidelityFX", path.string().c_str());
    return p;
  }();
  return loaded;
}

ID3D12Device* host_device() {
  present::HostGpu* gpu = present::host_gpu();
  return gpu ? gpu->device.Get() : nullptr;
}

// "4.1.2" -> comparable numbers.
std::vector<int> version_numbers(const char* name) {
  std::vector<int> out;
  for (const char* p = name; *p;) {
    if (*p >= '0' && *p <= '9') {
      out.push_back(std::atoi(p));
      while (*p >= '0' && *p <= '9') ++p;
    } else if (*p == '.') {
      ++p;
    } else {
      break;
    }
  }
  return out;
}

// The upscaler version: the newest FSR 4 this device has, else the newest 3.1 (g_lock held).
bool pick_provider(ID3D12Device* device) {
  if (g_provider) return true;
  const Pc* p = pc();
  uint64_t count = 0;
  GetVersions q{{kGetVersions, nullptr}, kCreateUpscale, device, &count, nullptr, nullptr};
  if (p->query(nullptr, &q.header) != kOk || count == 0) {
    logf("fidelityfx: the PC build lists no upscaler for this GPU");
    return false;
  }
  std::vector<uint64_t> ids(count);
  std::vector<const char*> names(count);
  q.ids = ids.data();
  q.names = names.data();
  if (p->query(nullptr, &q.header) != kOk) return false;
  std::string all;
  size_t best = SIZE_MAX;
  for (size_t k = 0; k < std::min<uint64_t>(count, ids.size()); ++k) {
    const char* n = names[k] ? names[k] : "";
    all += std::string(all.empty() ? "" : ", ") + n;
    const std::vector<int> v = version_numbers(n);
    const bool fsr4 = !v.empty() && v[0] == 4, fsr31 = v.size() >= 2 && v[0] == 3 && v[1] == 1;
    if (!fsr4 && !fsr31) continue;
    if (best == SIZE_MAX) {
      best = k;
      continue;
    }
    if (version_numbers(names[best] ? names[best] : "") < v) best = k;
  }
  if (best == SIZE_MAX) {
    logf("fidelityfx: no FSR 4 or 3.1 upscaler among the PC build's (%s)", all.c_str());
    return false;
  }
  g_provider = ids[best];
  g_provider_name = names[best] ? names[best] : "?";
  logf("fidelityfx: upscaler %s of the PC build's (%s)", g_provider_name.c_str(), all.c_str());
  return true;
}

// The PC context of `c` on the current device, made (again) when there is none for it.
bool ensure_pc(Context& c) {
  const Pc* p = pc();
  const uint32_t generation = present::gpu_generation();
  if (c.pc && c.generation == generation) return true;
  if (c.pc) {  // made on a device that is gone
    p->destroy(&c.pc, nullptr);
    c.pc = nullptr;
    c.reset_next = true;
  }
  ID3D12Device* device = host_device();
  if (!device) return false;
  {
    std::lock_guard g(g_lock);
    if (!pick_provider(device)) return false;
  }
  CreateUpscale create = c.create;
  create.message = &message;
  Backend backend{{kHostBackend, nullptr}, device};
  OverrideVersion version{{kOverrideVersion, nullptr}, g_provider};
  UpscaleVersion api = c.version;
  create.header.next = &backend.header;
  backend.header.next = &version.header;
  if (c.has_version) {
    version.header.next = &api.header;
    api.header.next = nullptr;
  }
  const uint32_t code = p->create(&c.pc, &create.header, nullptr);
  if (code != kOk) {
    c.pc = nullptr;
    logf("fidelityfx: the PC build refused the title's upscaler (code %u): render %ux%u, output %ux%u, flags 0x%x", code,
         create.max_render[0], create.max_render[1], create.max_output[0], create.max_output[1], create.flags);
    return false;
  }
  c.generation = generation;
  ProviderVersion made{{kGetProviderVersion, nullptr}, 0, nullptr};
  p->query(&c.pc, &made.header);
  logf("fidelityfx: upscaler context on the PC: %s, render %ux%u, output %ux%u, flags 0x%x", made.name ? made.name : "?",
       create.max_render[0], create.max_render[1], create.max_output[0], create.max_output[1], create.flags);
  return true;
}

Context* context_of(void** slot) {
  if (!slot || !*slot) return nullptr;
  std::lock_guard g(g_lock);
  Context* c = static_cast<Context*>(*slot);
  return g_contexts.count(c) ? c : nullptr;
}

uint32_t ffx_create(void** slot, Header* desc, const void* /*memory*/) {
  if (!slot || !desc) return kParameter;
  if (desc->type != kCreateUpscale) {
    logf("fidelityfx: the title asked for effect 0x%llx: only the upscaler runs on the PC", static_cast<unsigned long long>(desc->type));
    return kNoProvider;
  }
  auto* c = new Context;
  std::memcpy(&c->create, desc, sizeof c->create);
  c->create.header.next = nullptr;
  for (Header* h = desc->next; h; h = h->next) {
    if (h->type == kUpscaleVersion) {
      std::memcpy(&c->version, h, sizeof c->version);
      c->has_version = true;
    } else if (h->type != kConsoleBackend) {
      logf("fidelityfx: a creation description of type 0x%llx left out", static_cast<unsigned long long>(h->type));
    }
  }
  {
    std::lock_guard g(c->lock);
    if (!ensure_pc(*c)) {
      delete c;
      return kError;
    }
  }
  std::lock_guard g(g_lock);
  g_contexts.insert(c);
  *slot = c;
  return kOk;
}

uint32_t ffx_destroy(void** slot, const void* /*memory*/) {
  Context* c = context_of(slot);
  if (!c) return kParameter;
  {
    std::lock_guard g(g_lock);
    g_contexts.erase(c);
  }
  {
    std::lock_guard g(c->lock);
    if (c->pc) {
      // Its last upscalings may still run on the GPU.
      if (present::HostGpu* gpu = present::host_gpu()) gpu->wait_idle();
      pc()->destroy(&c->pc, nullptr);
    }
  }
  delete c;
  *slot = nullptr;
  return kOk;
}

uint32_t ffx_configure(void** slot, Header* desc) {
  Context* c = context_of(slot);
  if (!c) return pc()->configure(nullptr, desc);
  std::lock_guard g(c->lock);
  return ensure_pc(*c) ? pc()->configure(&c->pc, desc) : kError;
}

uint32_t ffx_query(void** slot, Header* desc) {
  if (!desc) return kParameter;
  Context* c = context_of(slot);
  std::unique_lock<std::mutex> held;
  void** to = nullptr;
  if (c) {
    held = std::unique_lock<std::mutex>(c->lock);
    if (!ensure_pc(*c)) return kError;
    to = &c->pc;
  }
  // Queries that name a device: the host's.
  if (desc->type == kGetVersions) {
    GetVersions q;
    std::memcpy(&q, desc, sizeof q);
    q.device = host_device();
    return pc()->query(to, &q.header);
  }
  if (desc->type == kMemoryUsageV2) {
    MemoryUsageV2 q;
    std::memcpy(&q, desc, sizeof q);
    q.device = host_device();
    return pc()->query(to, &q.header);
  }
  const uint32_t code = pc()->query(to, desc);
  if (code != kOk) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("fidelityfx: query 0x%llx refused (code %u)", static_cast<unsigned long long>(desc->type), code);
    }
  }
  return code;
}

// Records `d` (an upscaling or a reactive mask; `resources` of them, `required` must have host
// textures) on the title's list at this point: its resources become their host textures in the
// states given, inputs read by compute and outputs (the last `outputs`) written.
template <class D>
uint32_t record(Context& c, D d, size_t resources, std::initializer_list<size_t> required, size_t outputs) {
  void* console_list = d.list;
  std::vector<std::pair<const void*, D3D12_RESOURCE_STATES>> wanted;
  for (size_t k = 0; k < resources; ++k) {
    const bool out = k >= resources - outputs;
    d.resources[k].state = out ? kStateUav : kStateComputeRead;
    wanted.emplace_back(d.resources[k].resource,
                        out ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
  uint32_t code = kOk;
  const bool recorded = d3d12x::record_host_step(console_list, "FidelityFX upscaling", wanted, [&](ID3D12GraphicsCommandList* list, const std::vector<ID3D12Resource*>& host, std::vector<std::shared_ptr<void>>&) {
    for (const size_t k : required) {
      if (!host[k]) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("fidelityfx: resource %zu of a dispatch has no host texture: not run", k);
        d3d12x::note_skip("FidelityFX dispatch without a host texture");
        code = kParameter;
        return;
      }
    }
    for (size_t k = 0; k < resources; ++k) {
      if (d.resources[k].resource && !host[k]) {  // an optional one the host has no texture of: left out
        static std::atomic<uint32_t> told{0};
        if (!(told.fetch_or(1u << k) & (1u << k))) logf("fidelityfx: optional resource %zu has no host texture: left out", k);
      }
      d.resources[k].resource = host[k];
    }
    d.list = list;
    d.header.next = nullptr;
    code = pc()->dispatch(&c.pc, &d.header);
  });
  if (!recorded) {
    d3d12x::note_skip("FidelityFX dispatch without a host list");
    return kError;
  }
  if (code != kOk) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("fidelityfx: dispatch 0x%llx refused by the PC build (code %u)", static_cast<unsigned long long>(d.header.type), code);
  }
  return code;
}

uint32_t ffx_dispatch(void** slot, Header* desc) {
  if (!desc) return kParameter;
  Context* c = context_of(slot);
  if (!c) return kParameter;
  std::lock_guard g(c->lock);
  if (!ensure_pc(*c)) return kError;
  if (desc->type == kDispatchUpscale) {
    DispatchUpscale d;
    std::memcpy(&d, desc, sizeof d);
    if (c->reset_next) {
      d.rest[4] = 1;  // reset: the context's history went with the old device
      c->reset_next = false;
    }
    if (c->dispatches++ == 0) {
      logf("fidelityfx: first upscaling: render %ux%u -> %ux%u, jitter %.3f %.3f, motion scale %.1f %.1f, flags 0x%x",
           d.render_size[0], d.render_size[1], d.upscale_size[0], d.upscale_size[1], d.jitter[0], d.jitter[1], d.motion_scale[0],
           d.motion_scale[1], d.rest[9]);
    }
    return record(*c, d, 7, {0, 1, 2, 6}, 1);
  }
  if (desc->type == kGenerateReactive) {
    DispatchReactive d;
    std::memcpy(&d, desc, sizeof d);
    return record(*c, d, 3, {0, 1, 2}, 1);
  }
  logf("fidelityfx: dispatch 0x%llx: only upscaling runs on the PC", static_cast<unsigned long long>(desc->type));
  return kUnknownType;
}

}  // namespace

bool fidelityfx_on_pc() { return pc() != nullptr; }

void add_fidelityfx(std::vector<Function>& out) {
  if (!fidelityfx_on_pc()) return;  // the title's console build serves its imports
  for (const char* module : {"amd_fidelityfx_loader_xbox.dll", "amd_fidelityfx_upscaler_xbox.dll"}) {
    out.push_back(Function{module, "ffxCreateContext", reinterpret_cast<void*>(&ffx_create)});
    out.push_back(Function{module, "ffxDestroyContext", reinterpret_cast<void*>(&ffx_destroy)});
    out.push_back(Function{module, "ffxConfigure", reinterpret_cast<void*>(&ffx_configure)});
    out.push_back(Function{module, "ffxQuery", reinterpret_cast<void*>(&ffx_query)});
    out.push_back(Function{module, "ffxDispatch", reinterpret_cast<void*>(&ffx_dispatch)});
  }
}

}  // namespace am::rt::hle

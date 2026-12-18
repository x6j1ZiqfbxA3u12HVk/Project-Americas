// The title's ray-tracing structures on the host's DXR (docs/notes/ray-tracing.md).
//
// The title builds its structures through XboxBvhBuilder.dll (prebuild, batched builds,
// rehydrates of offline-built bottom levels, copies); hle/bvh_builder.cpp serves those imports
// with the functions here, so the DLL and its 52 GPU programs never run. Each structure is a host
// structure, built by the driver, in our own buffers (in the acceleration-structure state, which
// no title memory is), named by the title's address of it: builds, copies, the bottom levels an
// instance names and the views of a structure all name it so.
//
// - Prebuild: the host device's sizes for the inputs in host form; the scratch the title is told
//   is 256 bytes, as builds use our own scratch.
// - Build inputs are title memory, reached on the GPU where gpu_memory shows it (host_gpu_address).
//   The console's packed index format (53) and quantised position format (16) are decoded into a
//   buffer of the call by passes of ours (layouts read from the console builder's LoadTriangles
//   391b33be and LeafRehydration 5bdc2608; ref\larp-main rt.rs decodes the same). A geometry's
//   transform is read at the call into the call's upload memory.
// - Top levels: a pass rewrites each instance's bottom level, a title address, as its host
//   structure's address (a table of both sorted by title address); an instance naming none keeps
//   its place with mask 0 (on an empty bottom level of ours), counted on the GPU.
// - Compacted sizes: emitted to the title's post-build destinations, and to a readback slot of
//   ours that sizes the compacting copy.
// - Views (native heaps): a view of the top level at its address, or of an empty top level of
//   ours until the first build at a new place there has run on the GPU; then the slots showing it
//   are made again (rt_take_remade).
// - A structure ends when another is placed over its start or its memory is unmapped (or a
//   reattach); its buffer range goes back once no list that may read it is left.
// - The GPU runs lists in the order they are submitted, not recorded: a top level's instance names
//   a bottom level's place only once that place's build has run on the GPU (its stamp reads its
//   token), else the place it held before (docs/notes/ray-tracing.md, "Top levels that name a
//   place not built yet").

#include "runtime/d3d12x/ray_tracing.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_set>

#include "core/text.h"
#include "host/dxc_compile.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/cpu_timing.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kAlign = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;  // 256
constexpr uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

bool read_title(uint64_t at, void* to, size_t size) {
  if (!at) return false;
  __try {
    std::memcpy(to, reinterpret_cast<const void*>(at), size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(to, 0, size);
    return false;
  }
}

// Title memory as the GPU sees it: through the GPU's own page mappings (gpu_bytes_at), where the
// title maps streamed pages for its GPU only and the CPU sees other pages at the address, or none
// (the streamed meshes' index buffers, run 104). False where any of it is not readable.
bool read_gpu(uint64_t at, void* to, size_t size) {
  auto* out = static_cast<uint8_t*>(to);
  for (size_t done = 0; done < size;) {
    uint64_t run = 0;
    const void* from = gpu_bytes_at(at + done, &run);
    const size_t n = static_cast<size_t>(std::min<uint64_t>(size - done, std::max<uint64_t>(run, 1)));
    if (!from || !read_title(reinterpret_cast<uint64_t>(from), out + done, n)) {
      std::memset(out, 0, size);
      return false;
    }
    done += n;
  }
  return true;
}

// --- The title's descriptions (D3D12's layouts, the console's formats in them).

// D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS.
struct Inputs {
  uint32_t type = 0, flags = 0, count = 0, layout = 0;
  uint64_t descs = 0;  // top: the instance descriptions' GPU address; bottom: the geometries (or pointers to them)
};
static_assert(sizeof(Inputs) == 24);

// D3D12_RAYTRACING_GEOMETRY_DESC of triangles.
struct Geometry {
  uint32_t type = 0, flags = 0;
  uint64_t transform = 0;
  uint32_t index_format = 0, vertex_format = 0, index_count = 0, vertex_count = 0;
  uint64_t index_buffer = 0, vertex_buffer = 0, vertex_stride = 0;
};
static_assert(sizeof(Geometry) == 56);

constexpr uint32_t kPackedIndices = 53;       // the console's packed index buffer
constexpr uint32_t kQuantisedPositions = 16;  // the console's 8-byte quantised position
constexpr uint64_t kPositionsHeader = 32;     // its header, before the vertex buffer
constexpr uint64_t kStrideBits = 0x7FFF;      // the stride; bit 15: corners 0 and 2 of a packed triangle change places
constexpr uint64_t kSwapCorners = 0x8000;
constexpr uint32_t kHostFlags = 0x3F;  // D3D12's build flags (ALLOW_UPDATE .. PERFORM_UPDATE)

// The bytes of an element of the vertex formats D3D12's tier 1.1 builds from; 0: not one.
uint32_t vertex_bytes(uint32_t format) {
  switch (format) {
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM: return 4;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: return 2;
    default: return 0;
  }
}

enum Refusal {
  kProcedural, kPointerInstances, kVertexFormat, kIndexFormat, kUnreadable, kUnreachable, kMisaligned,
  kNoSource, kNoMemory, kNoList, kNoDevice, kRefusals
};
constexpr const char* kRefusalNames[kRefusals] = {
    "procedural geometry", "instances by pointer", "a vertex format the host does not build", "an index format the host does not build",
    "descriptions not readable", "memory the host does not show", "misaligned memory", "a copy of no host structure",
    "no video memory for it", "no host list", "no host ray tracing"};

struct Counts {
  std::atomic<uint64_t> prebuilds{0}, builds{0}, rehydrates{0}, copies{0};  // the title's calls
  std::atomic<uint64_t> bottoms{0}, tops{0}, updates{0}, update_as_build{0}, update_other_shape{0}, moved{0};
  std::atomic<uint64_t> compacted{0}, compacted_full{0}, cloned{0}, other_copies{0};
  std::atomic<uint64_t> ended_over{0}, ended_unmapped{0};
  std::atomic<uint64_t> refused[kRefusals]{};
  std::atomic<uint64_t> views_host{0}, views_empty{0}, remade{0}, not_shown{0};
  std::atomic<uint64_t> instances{0}, posts_unreached{0};
  std::atomic<uint64_t> unnamed{0};  // descriptions of a batch naming no structure (destination 0): nothing to build
  std::atomic<uint64_t> ordered{0};  // barriers between one call's builds: a build over the place of an earlier one in the call
  std::atomic<uint64_t> cpu_ticks[4]{};  // the title's threads' time in the calls (prebuild, build, rehydrate, copy), QPC ticks
  std::atomic<bool> called{false};
} g_counts;

// Adds the time from here to the scope's end to the CPU time of call kind `kind`.
struct CallTime {
  int kind;
  LARGE_INTEGER start;
  explicit CallTime(int k) : kind(k) { QueryPerformanceCounter(&start); }
  ~CallTime() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_counts.cpu_ticks[kind].fetch_add(static_cast<uint64_t>(now.QuadPart - start.QuadPart), std::memory_order_relaxed);
  }
};

// A structure not built, counted; the first 8 of each kind said, with `what` (what was not
// readable or not shown, and where).
void refuse(Refusal why, uint64_t n = 1, const std::string& what = {}) {
  g_counts.refused[why].fetch_add(n, std::memory_order_relaxed);
  static std::atomic<uint32_t> told[kRefusals]{};
  if (told[why].fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("ray tracing: a structure not built: %s%s%s", kRefusalNames[why], what.empty() ? "" : ": ", what.c_str());
  }
}

std::string at_text(const char* what, uint64_t at) { return std::string(what) + " at 0x" + hex(at); }

// The host device, when it builds and traces structures (tier 1.1: RayQuery). Null before the
// device exists, and on a device without it.
ID3D12Device5* dxr_device() {
  if (!present::host_gpu()) return nullptr;
  static present::OncePerDevice<ID3D12Device5*> once;
  return once.get([]() -> ID3D12Device5* {
    present::HostGpu* gpu = present::host_gpu();
    ComPtr<ID3D12Device5> d;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o{};
    if (!gpu || FAILED(gpu->device.As(&d)) || FAILED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o, sizeof o)) ||
        o.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
      logf("ray tracing: the host device has no ray tracing of tier 1.1 (tier %d.%d): the title's structures are not built",
           static_cast<int>(o.RaytracingTier) / 10, static_cast<int>(o.RaytracingTier) % 10);
      return nullptr;
    }
    if (present::gpu_generation() == 0) {
      logf("ray tracing: the host's DXR (tier %d.%d) builds the title's structures", static_cast<int>(o.RaytracingTier) / 10,
           static_cast<int>(o.RaytracingTier) % 10);
    }
    return d.Detach();  // abandoned with its device, as OncePerDevice's objects are
  });
}

// --- Buffers of a call (decoded inputs, scratch, uploads), handed out again once the GPU is past
// the list that used them (the shared pointer's last holder is that list's allocator). One no
// call took again within kIdleMs is let go, as the bindings' upload pool does (kPoolIdleMs): the
// pool kept every buffer any call had needed (run 251: 265 of them, 589 MiB of video memory and
// commit; docs/notes/memory-plan.md section 6, cut 2).

constexpr uint64_t kIdleMs = 1000;

struct Pooled {
  ComPtr<ID3D12Resource> buffer;
  uint64_t size = 0;
  uint8_t* mapped = nullptr;  // an upload buffer's
  uint32_t generation = 0;
  bool upload = false;
  uint64_t idle_since = 0;  // when it was given back
  D3D12_GPU_VIRTUAL_ADDRESS va() const { return buffer->GetGPUVirtualAddress(); }
};

struct Pool {
  std::mutex lock;
  std::vector<Pooled*> free;
  uint64_t let_go = 0, let_go_bytes = 0;  // idle ones let go so far
};
Pool& pool() {
  static Pool p;
  return p;
}

void give_back(Pooled* p) {
  if (p->generation != present::gpu_generation()) {  // an older device's: abandoned with it
    p->buffer.Detach();
    delete p;
    return;
  }
  p->idle_since = GetTickCount64();
  Pool& o = pool();
  std::lock_guard g(o.lock);
  o.free.push_back(p);
}

// Under the pool's lock: the buffers idle for kIdleMs, out of the pool (released by the caller,
// after the lock).
std::vector<std::unique_ptr<Pooled>> take_idle(Pool& o) {
  std::vector<std::unique_ptr<Pooled>> idle;
  const uint64_t now = GetTickCount64();
  for (size_t k = 0; k < o.free.size();) {
    if (now - o.free[k]->idle_since < kIdleMs) {
      ++k;
      continue;
    }
    ++o.let_go;
    o.let_go_bytes += o.free[k]->size;
    idle.emplace_back(o.free[k]);
    o.free[k] = o.free.back();
    o.free.pop_back();
  }
  return idle;
}

std::shared_ptr<Pooled> take_buffer(ID3D12Device* d, uint64_t bytes, bool upload) {
  uint64_t size = 65536;
  while (size < bytes) size <<= 1;
  const uint32_t generation = present::gpu_generation();
  std::vector<std::unique_ptr<Pooled>> idle;  // released after the lock
  {
    Pool& o = pool();
    std::lock_guard g(o.lock);
    idle = take_idle(o);
    for (size_t k = 0; k < o.free.size(); ++k) {
      Pooled* p = o.free[k];
      if (p->size == size && p->upload == upload && p->generation == generation) {
        o.free[k] = o.free.back();
        o.free.pop_back();
        return std::shared_ptr<Pooled>(p, &give_back);
      }
    }
  }
  auto p = std::make_unique<Pooled>();
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
  const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               upload ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
                                        nullptr, IID_PPV_ARGS(&p->buffer)))) {
    return nullptr;
  }
  if (upload) {
    const D3D12_RANGE none{0, 0};
    void* m = nullptr;
    if (FAILED(p->buffer->Map(0, &none, &m))) return nullptr;
    p->mapped = static_cast<uint8_t*>(m);
  }
  p->buffer->SetName(upload ? L"ray tracing: a call's uploads" : L"ray tracing: a call's buffer");
  ledger_track(upload ? MemoryKind::Upload : MemoryKind::Scratch, p->buffer.Get(), 0, 0,
               upload ? "ray tracing: a call's uploads" : "ray tracing: a call's inputs or scratch");
  p->size = size;
  p->upload = upload;
  p->generation = generation;
  return std::shared_ptr<Pooled>(p.release(), &give_back);
}

// --- Structures' places: ranges on 256 bytes in slabs, a large one in a buffer of its own.

constexpr uint64_t kSlabBytes = uint64_t{32} << 20;  // a slab: structures up to a quarter of it share one

struct Slab {
  ComPtr<ID3D12Resource> buffer;
  std::map<uint64_t, uint64_t> free;  // offset -> bytes
};

// The compacted sizes of structures built to be compacted: an 8-byte slot of each such place,
// where its builds write the host's compacted size (post-build information), copied to a readback
// buffer that sizes the compacting copy. A slot is the place's until the place is let go (after
// every list that may write it), and is zeroed when taken or built again (0: not known, the
// copy takes the full size). A grown pair takes the older one's values; writes of lists recorded
// before land in the older pair (their sizes not known: the full size).
struct SizeSlots {
  ComPtr<ID3D12Resource> gpu, readback;
  uint64_t* mapped = nullptr;
  uint32_t capacity = 0;
  std::vector<uint32_t> free;
};

struct Slabs {
  std::mutex lock;  // a leaf: nothing else is taken under it
  std::vector<Slab> slabs;
  uint32_t generation = UINT32_MAX;
  uint64_t used = 0;               // bytes leased from slabs
  uint64_t own = 0, own_count = 0; // structures in buffers of their own
  SizeSlots sizes;
};
Slabs& slabs() {
  static Slabs s;
  return s;
}

struct Lease;
struct Range;
// A place's stamp (docs/notes/ray-tracing.md, "Top levels that name a place not built yet"): a
// word of the hit-triangle arena where the GPU writes the place's token once a build or copy into
// it has run. kNoStamp: none (no arena), so never checked.
constexpr uint32_t kNoStamp = 0xFFFFFFFFu;
void give_back_stamp(uint32_t at, uint32_t generation);

// A top level's build's pins: the places of the bottom levels it could name, and when it was built.
struct Pins {
  std::vector<std::shared_ptr<Lease>> leases;
  std::vector<std::shared_ptr<Range>> ranges;
  uint64_t built_ms = GetTickCount64();
};

struct Lease {
  ComPtr<ID3D12Resource> own;  // a buffer of its own
  int slab = -1;
  uint64_t offset = 0, size = 0;
  D3D12_GPU_VIRTUAL_ADDRESS va = 0;
  uint32_t generation = 0;
  uint32_t size_slot = UINT32_MAX;  // its compacted size's slot (SizeSlots), once built to be compacted
  // Its builds recorded to write the slot whose lists have not finished: while any is, the slot may
  // still hold an earlier build's size (that build's copy to the readback lands after the slot was
  // zeroed for the next), and a compaction sized by it writes past its place into the next.
  std::atomic<uint32_t> sizes_pending{0};
  // A top level's: the places of the bottom levels its last build could name (their leases and
  // hit-triangle ranges), kept while it is: the title builds a top level once and traces it for
  // thousands of frames while bottom levels below it move or end, and a top level naming a place
  // given to something else hangs the GPU in its walk (run 128: 4 top builds, 611 bottom; 8e3480d5
  // never finished). Under State::lock.
  std::shared_ptr<Pins> pins;
  // Its stamp and token (take_place): the stamp reads the token once its first build or copy has
  // run on the GPU.
  uint32_t stamp_at = kNoStamp, token = 0;
  ~Lease();
};

Lease::~Lease() {
  give_back_stamp(stamp_at, generation);
  Slabs& s = slabs();
  std::lock_guard g(s.lock);
  if (generation != s.generation) {  // an older device's: abandoned with it
    own.Detach();
    return;
  }
  if (size_slot != UINT32_MAX) s.sizes.free.push_back(size_slot);
  if (own) {
    s.own -= size;
    --s.own_count;
    return;
  }
  if (slab < 0 || slab >= static_cast<int>(s.slabs.size())) return;
  s.used -= size;
  std::map<uint64_t, uint64_t>& f = s.slabs[slab].free;
  auto it = f.emplace(offset, size).first;
  if (const auto next = std::next(it); next != f.end() && it->first + it->second == next->first) {
    it->second += next->second;
    f.erase(next);
  }
  if (it != f.begin()) {
    const auto prev = std::prev(it);
    if (prev->first + prev->second == it->first) {
      prev->second += it->second;
      f.erase(it);
    }
  }
}

bool make_structure_buffer(ID3D12Device* d, uint64_t width, ComPtr<ID3D12Resource>& out, const wchar_t* name) {
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, width, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr,
                                        IID_PPV_ARGS(&out)))) {
    return false;
  }
  out->SetName(name);
  ledger_track(MemoryKind::Structure, out.Get(), 0, 0, "ray-tracing structures");
  return true;
}

std::shared_ptr<Lease> take_lease(ID3D12Device* d, uint64_t bytes) {
  auto lease = std::make_shared<Lease>();
  lease->size = align_up(std::max(bytes, kAlign), kAlign);
  lease->generation = present::gpu_generation();
  Slabs& s = slabs();
  std::lock_guard g(s.lock);
  if (s.generation != lease->generation) {  // a new device: the older one's slabs abandoned with it
    for (Slab& slab : s.slabs) slab.buffer.Detach();
    s.slabs.clear();
    s.used = s.own = s.own_count = 0;
    s.sizes.gpu.Detach();
    s.sizes.readback.Detach();
    s.sizes = SizeSlots{};
    s.generation = lease->generation;
  }
  if (lease->size > kSlabBytes / 4) {
    if (!make_structure_buffer(d, lease->size, lease->own, L"ray tracing: a structure")) return nullptr;
    lease->va = lease->own->GetGPUVirtualAddress();
    s.own += lease->size;
    ++s.own_count;
    return lease;
  }
  for (size_t k = 0; k <= s.slabs.size(); ++k) {
    if (k == s.slabs.size()) {
      Slab slab;
      if (!make_structure_buffer(d, kSlabBytes, slab.buffer, L"ray tracing: structures")) return nullptr;
      slab.free[0] = kSlabBytes;
      s.slabs.push_back(std::move(slab));
    }
    std::map<uint64_t, uint64_t>& f = s.slabs[k].free;
    for (auto it = f.begin(); it != f.end(); ++it) {
      if (it->second < lease->size) continue;
      lease->slab = static_cast<int>(k);
      lease->offset = it->first;
      const uint64_t rest = it->second - lease->size, after = it->first + lease->size;
      f.erase(it);
      if (rest) f[after] = rest;
      s.used += lease->size;
      lease->va = s.slabs[k].buffer->GetGPUVirtualAddress() + lease->offset;
      return lease;
    }
  }
  return nullptr;
}

// Gives `lease` its compacted size's slot (zeroed: its build writes it): false without video
// memory for the slots. The slots' buffers for this list: `gpu`, `readback`.
bool lease_size_slot(ID3D12Device* d, Lease& lease, ComPtr<ID3D12Resource>& gpu, ComPtr<ID3D12Resource>& readback) {
  std::shared_ptr<void> older;  // a grown pair's older buffers: let go after the lock
  {
    Slabs& s = slabs();
    std::lock_guard g(s.lock);
    if (lease.generation != s.generation) return false;
    SizeSlots& z = s.sizes;
    if (lease.size_slot == UINT32_MAX && z.free.empty()) {
      const uint32_t capacity = std::max<uint32_t>(4096, z.capacity * 2);
      SizeSlots grown;
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_DEFAULT;
      D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, uint64_t{capacity} * 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&grown.gpu)))) return false;
      hp.Type = D3D12_HEAP_TYPE_READBACK;
      bd.Flags = D3D12_RESOURCE_FLAG_NONE;
      if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&grown.readback)))) {
        return false;
      }
      void* m = nullptr;
      if (FAILED(grown.readback->Map(0, nullptr, &m))) return false;
      grown.gpu->SetName(L"ray tracing: compacted sizes");
      grown.readback->SetName(L"ray tracing: compacted sizes read back");
      ledger_track(MemoryKind::Scratch, grown.gpu.Get(), 0, 0, "ray tracing: compacted sizes");
      ledger_track(MemoryKind::Readback, grown.readback.Get(), 0, 0, "ray tracing: compacted sizes");
      grown.mapped = static_cast<uint64_t*>(m);
      grown.capacity = capacity;
      if (z.mapped) std::memcpy(grown.mapped, z.mapped, uint64_t{z.capacity} * 8);
      for (uint32_t k = capacity; k-- > z.capacity;) grown.free.push_back(k);
      if (z.gpu) {
        auto pair = std::make_shared<std::array<ComPtr<ID3D12Resource>, 2>>();
        (*pair)[0] = std::move(z.gpu);
        (*pair)[1] = std::move(z.readback);
        older = std::move(pair);
      }
      z = std::move(grown);
    }
    if (lease.size_slot == UINT32_MAX) {
      lease.size_slot = z.free.back();
      z.free.pop_back();
    }
    z.mapped[lease.size_slot] = 0;
    gpu = z.gpu;
    readback = z.readback;
  }
  if (older) bindings_release_after_lists(std::move(older));
  return true;
}

// The compacted size of the structure at `lease`, as its last build that ran wrote it; 0 if not known.
uint64_t compacted_size(const Lease& lease) {
  if (lease.sizes_pending.load(std::memory_order_acquire)) return 0;
  Slabs& s = slabs();
  std::lock_guard g(s.lock);
  if (lease.generation != s.generation || lease.size_slot >= s.sizes.capacity || !s.sizes.mapped) return 0;
  return s.sizes.mapped[lease.size_slot];
}

// --- Hit-triangle positions (rt_positions_arena): one reserved buffer for the run, its offsets
// uints, so 4 GiB of addresses (the lifted read's none, 0xFFFFFFF0, lies in its last tile, which
// no range takes: an unmapped tile reads 0). Tiles behind the ranges, from heaps of
// kArenaHeapBytes in video memory, are mapped on the host queue (the console's queues all submit
// there) as the ranges reach them, before any list that writes them is submitted; they stay
// mapped (a range let go is taken again). Ranges on 256 bytes.

constexpr uint64_t kArenaBytes = uint64_t{1} << 32;
constexpr uint64_t kArenaTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;  // 64 KiB
constexpr uint64_t kArenaHeapBytes = uint64_t{64} << 20;
constexpr uint32_t kNoPositions = 0xFFFFFFFFu;
// The instance table bound where no top level's is (none ready at the slot's structure: the empty
// one, or one whose build has not run while the view may still show its earlier place): an entry
// for every instance index D3D12 allows, since the lifted read is a root view (no bounds) at
// InstanceIndex * 4 and the walk's hit may be in the earlier place's instances. Run 176: 70c880d5
// faulted at 0x50068000, near none of our objects, with 64 KiB here.
constexpr uint64_t kNoneBytes = uint64_t{4} * D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE;

struct Arena {
  std::mutex lock;  // a leaf
  uint32_t generation = UINT32_MAX;
  bool refused = false;  // this device made no arena
  ComPtr<ID3D12Resource> buffer;
  std::vector<ComPtr<ID3D12Heap>> heaps;
  ComPtr<ID3D12Resource> none;  // the instance table of no top level: kNoneBytes of 0xFF
  uint64_t end = 0;     // the ranges lie below it
  uint64_t mapped = 0;  // tiles are behind [0, mapped)
  uint64_t used = 0, ranges = 0;
  std::map<uint64_t, uint64_t> free;  // offset -> bytes, below `end`
};
Arena& arena() {
  static Arena a;
  return a;
}

struct Range {
  uint64_t offset = 0, bytes = 0;
  uint32_t generation = 0;
  bool shared = false;  // a copy of the structure holds it too: neither writes it again (State::lock)
  ~Range();
};

Range::~Range() {
  Arena& a = arena();
  std::lock_guard g(a.lock);
  if (generation != a.generation || !bytes) return;  // an older device's
  a.used -= bytes;
  --a.ranges;
  auto it = a.free.emplace(offset, bytes).first;
  if (const auto next = std::next(it); next != a.free.end() && it->first + it->second == next->first) {
    it->second += next->second;
    a.free.erase(next);
  }
  if (it != a.free.begin()) {
    const auto prev = std::prev(it);
    if (prev->first + prev->second == it->first) {
      prev->second += it->second;
      a.free.erase(it);
    }
  }
}

// The arena on this device, made if need be: under its lock. False when the device refuses it.
bool ensure_arena(Arena& a, ID3D12Device* d) {
  const uint32_t generation = present::gpu_generation();
  if (a.generation != generation) {  // a new device: the older one's abandoned with it
    a.buffer.Detach();
    for (ComPtr<ID3D12Heap>& h : a.heaps) h.Detach();
    a.heaps.clear();
    a.none.Detach();
    a.free.clear();
    a.end = a.mapped = a.used = a.ranges = 0;
    a.refused = false;
    a.generation = generation;
  }
  if (a.buffer) return true;
  if (a.refused) return false;
  // One tile past the 4 GiB, never mapped: a read at a uint offset below 4 GiB stays in the
  // resource (an unmapped tile reads 0). The lifted read's first load is at the none entry's
  // 0xFFFFFFFF plus 4 * GeometryIndex before its none test (run 178: e8f580d5 faulted at the
  // arena's end, 0x22200000000).
  const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kArenaBytes + kArenaTile, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_UPLOAD;
  const D3D12_RESOURCE_DESC nd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kNoneBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> buffer, none;
  void* m = nullptr;
  if (FAILED(d->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer))) ||
      FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&none))) ||
      FAILED(none->Map(0, nullptr, &m))) {
    a.refused = true;
    logf("ray tracing: no reserved buffer of %s for hit-triangle positions: programs reading them are not bound", format_bytes(kArenaBytes).c_str());
    return false;
  }
  std::memset(m, 0xFF, kNoneBytes);
  none->Unmap(0, nullptr);
  buffer->SetName(L"ray tracing: hit-triangle positions");
  none->SetName(L"ray tracing: the empty top level's instance table");
  ledger_track(MemoryKind::Upload, none.Get(), 0, 0, "ray tracing: the empty top level's instance table");
  ledger_name_addresses(MemoryKind::Structure, buffer.Get(), 0, "ray tracing: the hit-triangle positions arena (reserved)");
  a.buffer = std::move(buffer);
  a.none = std::move(none);
  return true;
}

// Tiles behind [a.mapped, to): under the arena's lock. False when the card has no room for them.
bool map_arena(Arena& a, ID3D12Device* d, uint64_t to) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return false;
  while (a.mapped < to) {
    const uint64_t in_heap = a.mapped % kArenaHeapBytes;
    if (!in_heap) {
      D3D12_HEAP_DESC hd{};
      hd.SizeInBytes = kArenaHeapBytes;
      hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
      hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
      ComPtr<ID3D12Heap> h;
      if (FAILED(d->CreateHeap(&hd, IID_PPV_ARGS(&h)))) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("ray tracing: no video memory for more hit-triangle positions (%s mapped)", format_bytes(a.mapped).c_str());
        return false;
      }
      h->SetName(L"ray tracing: hit-triangle positions' tiles");
      ledger_track(MemoryKind::Structure, h.Get(), 0, 0, "ray tracing: hit-triangle positions");
      a.heaps.push_back(std::move(h));
    }
    // The rest of this heap's tiles that `to` reaches, in one call.
    const uint64_t n = std::min(kArenaHeapBytes - in_heap, align_up(to - a.mapped, kArenaTile)) / kArenaTile;
    const D3D12_TILED_RESOURCE_COORDINATE at{static_cast<UINT>(a.mapped / kArenaTile), 0, 0, 0};
    const D3D12_TILE_REGION_SIZE size{static_cast<UINT>(n), FALSE, 0, 0, 0};
    const UINT offset = static_cast<UINT>(in_heap / kArenaTile), count = static_cast<UINT>(n);
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
    gpu->queue->UpdateTileMappings(a.buffer.Get(), 1, &at, &size, a.heaps.back().Get(), 1, &flags, &offset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
    a.mapped += n * kArenaTile;
  }
  return true;
}

// A range of `bytes` in the arena; null (said once) when there is no room for it.
std::shared_ptr<Range> take_range(ID3D12Device* d, uint64_t bytes) {
  bytes = align_up(std::max<uint64_t>(bytes, 4), kAlign);
  Arena& a = arena();
  std::lock_guard g(a.lock);
  if (!ensure_arena(a, d)) return nullptr;
  uint64_t offset = UINT64_MAX;
  for (auto it = a.free.begin(); it != a.free.end(); ++it) {
    if (it->second < bytes) continue;
    offset = it->first;
    if (it->second > bytes) a.free[offset + bytes] = it->second - bytes;
    a.free.erase(it);
    break;
  }
  if (offset == UINT64_MAX) {
    if (a.end + bytes > kArenaBytes - kArenaTile || !map_arena(a, d, a.end + bytes)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        logf("ray tracing: no room for %s of hit-triangle positions (%s in %llu ranges)", format_bytes(bytes).c_str(), format_bytes(a.used).c_str(),
             static_cast<unsigned long long>(a.ranges));
      }
      return nullptr;
    }
    offset = a.end;
    a.end += bytes;
  }
  a.used += bytes;
  ++a.ranges;
  auto r = std::make_shared<Range>();
  r->offset = offset;
  r->bytes = bytes;
  r->generation = a.generation;
  return r;
}

// `held`, if no copy of the structure shares it and it has room for `bytes`, else a new range
// (null: none). (Top levels pinning it read it as it is rewritten in place, as they read their
// bottom levels updated in place.)
std::shared_ptr<Range> range_for(ID3D12Device* d, const std::shared_ptr<Range>& held, uint64_t bytes) {
  if (held && !held->shared && held->bytes >= bytes && held->generation == present::gpu_generation()) return held;
  return take_range(d, bytes);
}

// The places' stamps: words of arena ranges of kStampChunk, handed out one a place and given back
// with it (after every list that may write it). A word taken again still holds the last token
// written there, which is no later place's (tokens are unique).
constexpr uint64_t kStampChunk = uint64_t{64} << 10;

struct Stamps {
  std::mutex lock;  // a leaf, apart from the arena's taken under it when an older device's chunks go
  uint32_t generation = UINT32_MAX;
  std::vector<std::shared_ptr<Range>> chunks;
  std::vector<uint32_t> free;
};
Stamps& stamps() {
  static Stamps t;
  return t;
}

uint32_t take_stamp(ID3D12Device* d) {
  const uint32_t generation = present::gpu_generation();
  Stamps& t = stamps();
  {
    std::lock_guard g(t.lock);
    if (t.generation != generation) {  // a new device: the older one's arena went with it
      t.chunks.clear();
      t.free.clear();
      t.generation = generation;
    }
    if (!t.free.empty()) {
      const uint32_t at = t.free.back();
      t.free.pop_back();
      return at;
    }
  }
  std::shared_ptr<Range> chunk = take_range(d, kStampChunk);  // (the arena's lock: not under ours)
  if (!chunk) return kNoStamp;
  std::lock_guard g(t.lock);
  if (t.generation != generation || chunk->generation != generation) return kNoStamp;
  const uint32_t first = static_cast<uint32_t>(chunk->offset);
  for (uint32_t k = static_cast<uint32_t>(kStampChunk / 4); k-- > 1;) t.free.push_back(first + 4 * k);
  t.chunks.push_back(std::move(chunk));
  return first;
}

void give_back_stamp(uint32_t at, uint32_t generation) {
  if (at == kNoStamp) return;
  Stamps& t = stamps();
  std::lock_guard g(t.lock);
  if (t.generation == generation) t.free.push_back(at);
}

// A new place for a structure: a lease with its stamp and a token no other place had.
std::shared_ptr<Lease> take_place(ID3D12Device* d, uint64_t bytes) {
  std::shared_ptr<Lease> lease = take_lease(d, bytes);
  if (!lease) return nullptr;
  static std::atomic<uint32_t> tokens{0};
  uint32_t token = 0;
  while (!token) token = tokens.fetch_add(1, std::memory_order_relaxed) + 1;  // never 0: what an unwritten word reads
  lease->token = token;
  lease->stamp_at = take_stamp(d);
  return lease;
}

// --- The passes: packed indices, quantised positions, instances, hit-triangle positions.

constexpr const char* kPassesHlsl = R"(
cbuffer C : register(b0) {
  uint count; uint stride; uint entries; uint flags;
  uint format; uint src_at; uint table_at; uint dest_at;
  float4 m0; float4 m1; float4 m2;
};
ByteAddressBuffer src : register(t0);
ByteAddressBuffer table : register(t1);
RWByteAddressBuffer dst : register(u0);
RWByteAddressBuffer stats : register(u1);
RWByteAddressBuffer arena : register(u2);

// Format 53 at src: a 12-byte header (dword 0 bits 16:0 the 16-byte block records after it,
// dword 1 the triangle dwords after those), the triangle dwords (corners in bits 6:0, 13:7,
// 20:14, block in 31:21), then 16-bit indices; a block's base in them is its record's dword 0
// bit 14 << 16 | dword 1 bits 15:0. Out: R16_UINT, two triangles a thread (three whole dwords);
// a triangle past the count or the triangle dwords is 0 0 0. flags bit 0: corners 0 and 2 swap.
uint index_at(uint at) {
  uint w = src.Load(at & ~3u);
  return (at & 2u) != 0u ? (w >> 16) : (w & 0xFFFFu);
}
uint3 corners(uint t, uint first, uint words) {
  if (t >= count || t >= words) return uint3(0u, 0u, 0u);
  uint d = src.Load(first + 4u * t);
  uint2 r = src.Load2(12u + 16u * (d >> 21));
  uint base = (((r.x >> 14) & 1u) << 16) | (r.y & 0xFFFFu);
  uint3 c = uint3(d & 0x7Fu, (d >> 7) & 0x7Fu, (d >> 14) & 0x7Fu);
  if ((flags & 1u) != 0u) c = c.zyx;
  uint at = first + 4u * words + 2u * base;
  return uint3(index_at(at + 2u * c.x), index_at(at + 2u * c.y), index_at(at + 2u * c.z));
}
[numthreads(64, 1, 1)]
void indices(uint3 id : SV_DispatchThreadID) {
  uint p = id.x;
  if (2u * p >= count) return;
  uint first = 12u + 16u * (src.Load(0) & 0x1FFFFu);
  uint words = src.Load(4);
  uint3 a = corners(2u * p, first, words);
  uint3 b = corners(2u * p + 1u, first, words);
  dst.Store3(12u * p, uint3(a.x | (a.y << 16), a.z | (b.x << 16), b.y | (b.z << 16)));
}

// Format 16 at src + 32 (src: its 32-byte header, the offset in floats 0-2, the mode in dword 3,
// the scale in floats 4-6): a vertex is two dwords d0, d1 at the stride; its quantised
// components d0 >> 8, (d1 & 0xFFFF) << 8 | d0 & 0xFF and d1 >> 16, times the scale plus the
// offset, ordered by the mode: 0 (2, 1, 0), 1 (1, 2, 0), any other (0, 1, 2). Out:
// R32G32B32_FLOAT.
[numthreads(64, 1, 1)]
void positions(uint3 id : SV_DispatchThreadID) {
  uint v = id.x;
  if (v >= count) return;
  uint4 head = src.Load4(0);
  float3 scale = asfloat(src.Load3(16));
  uint2 d = src.Load2(32u + stride * v);
  float3 q = float3(float(d.x >> 8), float(((d.y & 0xFFFFu) << 8) | (d.x & 0xFFu)), float(d.y >> 16));
  float3 p = q * scale + asfloat(head.xyz);
  float3 o = head.w == 0u ? p.zyx : (head.w == 1u ? p.yzx : p);
  dst.Store3(12u * v, asuint(o));
}

// The title's instance descriptions (64 bytes; dword 13 the hit-group contribution and the flags
// byte, dwords 14-15 the bottom level's title address) with the host structure's address from
// the table, the flags cut to D3D12's four. The table: 40-byte entries sorted by title address,
// entry `entries` the empty bottom level; each the title address, the host address, the offset of
// its positions' geometry table in the arena (0xFFFFFFFF: none), the place's stamp in the arena
// (0xFFFFFFFF: no check) and token, the earlier place's host address, a pad. A place whose stamp
// does not read its token has not been built yet: the instance gets the earlier place (counted in
// stats dword 2). One naming no host structure gets mask 0 (counted: dword 0 a missing structure,
// dword 1 an instance naming none). `dest_at` (0xFFFFFFFF: none): the top level's instance table in
// the arena, a uint per instance, its bottom level's geometry-table offset.
[numthreads(64, 1, 1)]
void instances(uint3 id : SV_DispatchThreadID) {
  uint i = id.x;
  if (i >= count) return;
  uint at = 64u * i;
  uint4 d = src.Load4(at + 48u);
  uint lo = 0u, hi = entries;
  while (lo < hi) {
    uint mid = (lo + hi) >> 1;
    uint2 t = table.Load2(40u * mid);
    if (t.y < d.w || (t.y == d.w && t.x < d.z)) lo = mid + 1u; else hi = mid;
  }
  uint4 e = table.Load4(40u * lo);
  uint3 p = table.Load3(40u * lo + 16u);  // positions, stamp, token
  uint positions = p.x;
  bool found = lo < entries && e.x == d.z && e.y == d.w;
  uint ignored;
  if (!found) {
    e.zw = table.Load2(40u * entries + 8u);
    positions = 0xFFFFFFFFu;
    d.x &= 0x00FFFFFFu;
    stats.InterlockedAdd((d.z | d.w) != 0u ? 0u : 4u, 1u, ignored);
  } else if (p.y != 0xFFFFFFFFu && arena.Load(p.y) != p.z) {
    e.zw = table.Load2(40u * lo + 28u);
    stats.InterlockedAdd(8u, 1u, ignored);
  }
  d.y = (d.y & 0x00FFFFFFu) | ((d.y >> 24) & 0x0Fu) << 24;
  dst.Store4(at, src.Load4(at));
  dst.Store4(at + 16u, src.Load4(at + 16u));
  dst.Store4(at + 32u, src.Load4(at + 32u));
  dst.Store4(at + 48u, uint4(d.xy, e.zw));
  if (dest_at != 0xFFFFFFFFu) arena.Store(dest_at + 4u * i, positions);
}

// A bottom level geometry's triangles into its range of the arena: primitive p's v0 v1 v2 as
// float3 at dest_at + 36p, after the transform (rows m0-m2). Indices (t0, from byte src_at): flags
// bits 2:0 their size, 0 none (vertex 3p + k), 2 or 4. Vertices (t1, from byte table_at, `stride`
// apart) in DXGI `format`, a format D3D12's builds take (two components: z 0). Thread 0 also
// writes the geometry's entry of the range's geometry table (at byte `entries`).
uint load_at(ByteAddressBuffer b, uint at) {
  uint s = (at & 3u) * 8u;
  if (s == 0u) return b.Load(at);
  uint2 w = b.Load2(at & ~3u);
  return (w.x >> s) | (w.y << (32u - s));
}
float to_snorm(uint v, uint bits) {
  int i = int(v << (32u - bits)) >> (32 - int(bits));
  return max(float(i) / float((1u << (bits - 1u)) - 1u), -1.0);
}
float to_unorm(uint v, uint bits) { return float(v) / float((1u << bits) - 1u); }
float3 vertex_at(uint v) {
  uint at = table_at + stride * v;
  uint a = load_at(table, at);
  switch (format) {
    case 6: return asfloat(uint3(a, load_at(table, at + 4u), load_at(table, at + 8u)));   // R32G32B32_FLOAT
    case 16: return float3(asfloat(a), asfloat(load_at(table, at + 4u)), 0.0);            // R32G32_FLOAT
    case 10: return float3(f16tof32(a), f16tof32(a >> 16), f16tof32(load_at(table, at + 4u)));  // R16G16B16A16_FLOAT
    case 11: return float3(to_unorm(a & 0xFFFFu, 16u), to_unorm(a >> 16, 16u), to_unorm(load_at(table, at + 4u) & 0xFFFFu, 16u));
    case 13: return float3(to_snorm(a & 0xFFFFu, 16u), to_snorm(a >> 16, 16u), to_snorm(load_at(table, at + 4u) & 0xFFFFu, 16u));
    case 34: return float3(f16tof32(a), f16tof32(a >> 16), 0.0);                           // R16G16_FLOAT
    case 35: return float3(to_unorm(a & 0xFFFFu, 16u), to_unorm(a >> 16, 16u), 0.0);
    case 37: return float3(to_snorm(a & 0xFFFFu, 16u), to_snorm(a >> 16, 16u), 0.0);
    case 24: return float3(to_unorm(a & 0x3FFu, 10u), to_unorm((a >> 10) & 0x3FFu, 10u), to_unorm((a >> 20) & 0x3FFu, 10u));  // R10G10B10A2_UNORM
    case 28: return float3(to_unorm(a & 0xFFu, 8u), to_unorm((a >> 8) & 0xFFu, 8u), to_unorm((a >> 16) & 0xFFu, 8u));
    case 31: return float3(to_snorm(a & 0xFFu, 8u), to_snorm((a >> 8) & 0xFFu, 8u), to_snorm((a >> 16) & 0xFFu, 8u));
    case 49: return float3(to_unorm(a & 0xFFu, 8u), to_unorm((a >> 8) & 0xFFu, 8u), 0.0);
    case 51: return float3(to_snorm(a & 0xFFu, 8u), to_snorm((a >> 8) & 0xFFu, 8u), 0.0);
    default: return float3(0.0, 0.0, 0.0);
  }
}
uint index_of(uint n) {
  uint size = flags & 7u;
  if (size == 0u) return n;
  uint w = load_at(src, src_at + size * n);
  return size == 2u ? (w & 0xFFFFu) : w;
}
[numthreads(64, 1, 1)]
void triangles(uint3 id : SV_DispatchThreadID) {
  uint p = id.x;
  if (p == 0u) arena.Store(entries, dest_at);
  if (p >= count) return;
  [unroll] for (uint k = 0u; k < 3u; ++k) {
    float4 v = float4(vertex_at(index_of(3u * p + k)), 1.0);
    arena.Store3(dest_at + 36u * p + 12u * k, asuint(float3(dot(m0, v), dot(m1, v), dot(m2, v))));
  }
}

// Places' stamps: `count` pairs at src (a stamp's offset in the arena, a token). flags bit 0 clear:
// each token written to its stamp, after the builds into those places (behind a barrier). Set: an
// update's source checked before the builds; a stamp not reading its token (its place's build has
// not run) counted in stats dword 3.
[numthreads(64, 1, 1)]
void stamps(uint3 id : SV_DispatchThreadID) {
  if (id.x >= count) return;
  uint2 s = src.Load2(8u * id.x);
  if ((flags & 1u) == 0u) {
    arena.Store(s.x, s.y);
  } else if (arena.Load(s.x) != s.y) {
    uint ignored;
    stats.InterlockedAdd(12u, 1u, ignored);
  }
}
)";

struct Passes {
  ID3D12RootSignature* root = nullptr;
  ID3D12PipelineState* indices = nullptr;
  ID3D12PipelineState* positions = nullptr;
  ID3D12PipelineState* instances = nullptr;
  ID3D12PipelineState* triangles = nullptr;
  ID3D12PipelineState* stamps = nullptr;
};

// The passes' root constants (cbuffer C).
struct PassConstants {
  uint32_t count = 0, stride = 0, entries = 0, flags = 0;
  uint32_t format = 0, src_at = 0, table_at = 0, dest_at = kNoPositions;
  std::array<float, 12> transform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
};
static_assert(sizeof(PassConstants) == 80);

Passes passes() {
  static present::OncePerDevice<Passes> once;
  return once.get([]() -> Passes {
    Passes p;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return p;
    D3D12_ROOT_PARAMETER1 params[6]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, sizeof(PassConstants) / 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t0: the title's bytes
    params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // t1: the table
    params[2].Descriptor = {1, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;  // u0: out
    params[3].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;  // u1: the counts
    params[4].Descriptor = {1, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;  // u2: the hit-triangle positions
    params[5].Descriptor = {2, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1 = {6, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(gpu->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&p.root)))) {
      logf("ray tracing: no root signature for the decode passes");
      return Passes{};
    }
    const auto make = [&](const char* entry) -> ID3D12PipelineState* {
      const host::CompileResult r = host::compile_hlsl(kPassesHlsl, entry, "cs_6_6");
      if (!r.ok) {
        logf("ray tracing: the %s pass does not compile: %s", entry, r.messages.substr(0, 300).c_str());
        return nullptr;
      }
      D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
      d.pRootSignature = p.root;
      d.CS = {r.dxil.data(), r.dxil.size()};
      ID3D12PipelineState* pso = nullptr;
      return SUCCEEDED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso))) ? pso : nullptr;
    };
    p.indices = make("indices");
    p.positions = make("positions");
    p.instances = make("instances");
    p.triangles = make("triangles");
    p.stamps = make("stamps");
    if (!p.indices || !p.positions || !p.instances || !p.triangles || !p.stamps) return Passes{};
    return p;
  });
}


// --- The structures.
//
// Locks: State::lock is never held while recording into a title list (record_host_step may bind
// the list's tables, under the native heaps' locks, which call rt_structure_view under theirs) or
// while waiting on the GPU. Under it only leaf locks are taken: the slabs' (leases), the call
// buffers' pool, the release queue (bindings_release_after_lists) and the queues below.

struct Structure {
  std::shared_ptr<Lease> lease;
  bool top = false;
  uint32_t flags = 0;       // the host build flags it was built with
  uint64_t title_size = 1;  // its range from its name: the size the title was told (1: not known)
  uint64_t shape = 0;       // what an update of it must keep (shape_of)
  bool ready = false;       // its build at this place has run on the GPU
  // Its last place known built (a ticket came back): what a top level's instance gets while the
  // build at `lease` has not run when the top level's does (a list recorded later can run first).
  // Held until a later place is known built.
  std::shared_ptr<Lease> ready_lease;
  // A rehydrated bottom level's inputs, built again after a reattach.
  Inputs inputs{};
  std::vector<Geometry> geometries;
  // Its range of the hit-triangle positions (rt_positions_arena): a bottom level's geometry table
  // and triangles, a top level's instance table. Null: none.
  std::shared_ptr<Range> positions;
};

// Whether nothing but its record holds the place of `st` (no top level's pins, no list, no copy):
// a whole build or a copy may then go in that place.
bool held_by_record_only(const Structure& st) {
  return st.lease && st.lease.use_count() == 1 + (st.ready_lease == st.lease ? 1 : 0);
}

// A range no structure holds any more: back once no list begun until now is left.
void let_go(std::shared_ptr<Range> r) {
  if (r) bindings_release_after_lists(std::shared_ptr<void>(std::move(r)));
}

// The structures whose build ran on the GPU (a list's allocator let go of its ticket): ready.
struct Ticket {
  std::vector<std::pair<uint64_t, std::weak_ptr<Lease>>> built;
  std::vector<std::shared_ptr<Lease>> sized;  // builds that write their lease's compacted size (Lease::sizes_pending)
  ~Ticket();
};

using SlotKey = std::pair<const void*, uint32_t>;  // a host heap and a slot of it
struct SlotKeyHash {
  size_t operator()(const SlotKey& k) const noexcept {
    return std::hash<uint64_t>()(reinterpret_cast<uint64_t>(k.first) * 0x9e3779b97f4a7c15ull ^ k.second);
  }
};

struct State {
  std::mutex lock;
  std::map<uint64_t, Structure> structures;
  // The slots showing each address: a set, as a slot leaves one at each of its moves (a table
  // fill's slot shows another address at each fill), and ~30,000 slots showed one address (run
  // 1217-2037: a vector's search on each leave held the lock ~100 us a view).
  std::map<uint64_t, std::unordered_set<SlotKey, SlotKeyHash>> shown;
  // Which address each slot of `shown` shows: a slot is in one list at most, and leaves it when it
  // shows another address or no structure (rt_slots_not_shown). Before, a slot stayed in every
  // list it was ever in, and each move of a top level made all of them again: 113 million slots
  // by frame 7500 (run move-trylock-sites), the list grown past what one allocation could get (the
  // "bad allocation" in remake_views that ended runs play-one-home and move-trylock-sites).
  std::map<std::pair<const void*, uint32_t>, uint64_t> slot_shows;
  std::vector<std::pair<const void*, uint32_t>> remade;                     // to make again
  // Places views of a top level may still show (it moved or ended), by its address: let go once
  // its views are queued to be made again (retire_now), when the next scan makes them.
  std::map<uint64_t, std::vector<std::shared_ptr<Lease>>> retire_at;
  std::vector<std::shared_ptr<Lease>> retire_now;
  ComPtr<ID3D12Resource> stats, stats_readback;
  const uint32_t* stats_mapped = nullptr;
  std::shared_ptr<Lease> empty_bottom, empty_top;
  std::atomic<uint32_t> empties{0};  // the device generation + 1 the empty structures were built for
  std::vector<std::pair<uint64_t, Structure>> rebuild;  // rehydrated bottom levels to build again after a reattach
  // Filled from anywhere (the title memory's listener, list allocators): taken under `lock`.
  std::mutex queue_lock;
  std::vector<std::pair<uint64_t, uint64_t>> gone;
  std::vector<std::pair<uint64_t, std::weak_ptr<Lease>>> built;
  std::atomic<bool> queued{false};   // the queues hold something
  std::atomic<bool> pending{false};  // something for rt_take_remade: queued, or slots to make again
};
State& state() {
  static State s;
  return s;
}

Ticket::~Ticket() {
  for (const std::shared_ptr<Lease>& lease : sized) lease->sizes_pending.fetch_sub(1, std::memory_order_release);
  State& s = state();
  std::lock_guard q(s.queue_lock);
  for (auto& b : built) s.built.push_back(std::move(b));
  s.queued = true;
  s.pending = true;
}

void retire(std::shared_ptr<Lease> lease) {
  if (lease) bindings_release_after_lists(std::shared_ptr<void>(std::move(lease)));
}

// The slot leaves the list of the address it showed (under the lock).
void slot_leaves(State& s, const std::pair<const void*, uint32_t>& key) {
  const auto it = s.slot_shows.find(key);
  if (it == s.slot_shows.end()) return;
  if (const auto list = s.shown.find(it->second); list != s.shown.end()) {
    list->second.erase(key);
    if (list->second.empty()) s.shown.erase(list);
  }
  s.slot_shows.erase(it);
}

// The views of the structure at `at` are to be made again: the places they showed before go once
// no list begun until now is left.
void remake_views(State& s, uint64_t at) {
  if (const auto shown = s.shown.find(at); shown != s.shown.end()) s.remade.insert(s.remade.end(), shown->second.begin(), shown->second.end());
  if (const auto r = s.retire_at.find(at); r != s.retire_at.end()) {
    for (std::shared_ptr<Lease>& lease : r->second) s.retire_now.push_back(std::move(lease));
    s.retire_at.erase(r);
  }
  s.pending = true;
}

// A place the structure at `at` leaves: let go once no list that may read it is left (a top level
// with views: once they no longer show it).
void leave(State& s, uint64_t at, bool top, std::shared_ptr<Lease> lease) {
  if (!lease) return;
  const auto shown = s.shown.find(at);
  if (top && shown != s.shown.end() && !shown->second.empty()) s.retire_at[at].push_back(std::move(lease));
  else retire(std::move(lease));
}

// Ends structure `it`; the views of a top level show the empty one.
void end_structure(State& s, std::map<uint64_t, Structure>::iterator it) {
  const uint64_t at = it->first;
  const bool top = it->second.top;
  leave(s, at, top, std::move(it->second.lease));
  retire(std::move(it->second.ready_lease));
  let_go(std::move(it->second.positions));
  s.structures.erase(it);
  if (top) remake_views(s, at);
}

// Structures over the title range [at, at + bytes) other than the one named at `at` end: one
// starting in it, and one before it whose range reaches it.
void end_over(State& s, uint64_t at, uint64_t bytes) {
  auto it = s.structures.lower_bound(at);
  if (it != s.structures.begin()) {
    const auto before = std::prev(it);
    if (before->first + before->second.title_size > at) {
      end_structure(s, before);
      g_counts.ended_over.fetch_add(1, std::memory_order_relaxed);
    }
  }
  it = s.structures.upper_bound(at);
  while (it != s.structures.end() && it->first < at + bytes) {
    const auto next = std::next(it);
    end_structure(s, it);
    g_counts.ended_over.fetch_add(1, std::memory_order_relaxed);
    it = next;
  }
}

// What the queues hold: unmapped title memory ends the structures named in it; builds that ran
// make their structures ready, and the views of a top level at a new place are made again.
void take_queues(State& s) {
  if (!s.queued.exchange(false)) return;
  struct Timed {
    uint64_t c0 = cpu_timing_start();
    ~Timed() { cpu_timing_stop(kCpuStructureQueues, c0); }
  } timed;
  std::vector<std::pair<uint64_t, uint64_t>> gone;
  std::vector<std::pair<uint64_t, std::weak_ptr<Lease>>> built;
  {
    std::lock_guard q(s.queue_lock);
    gone.swap(s.gone);
    built.swap(s.built);
  }
  for (const auto& [at, bytes] : gone) {
    auto it = s.structures.lower_bound(at);
    while (it != s.structures.end() && it->first < at + bytes) {
      const auto next = std::next(it);
      end_structure(s, it);
      g_counts.ended_unmapped.fetch_add(1, std::memory_order_relaxed);
      it = next;
    }
  }
  for (auto& [at, weak] : built) {
    const auto it = s.structures.find(at);
    const std::shared_ptr<Lease> lease = weak.lock();
    if (it == s.structures.end() || !lease || it->second.ready) continue;
    if (it->second.lease == lease) {
      it->second.ready = true;
    } else if (!it->second.top || it->second.ready_lease == lease) {
      continue;
    }
    // (Else an earlier build of a top level that has moved on since, seen run: the nearest place
    // built, shown until the latest's build is seen run. Skipped, a top level the title builds at
    // a new place every frame while the GPU is a build behind never had its views made again, and
    // the places it left waited for them for good: run 291, AMERICAS_GPU_TIMING slowing the GPU,
    // 10,937 places and the bottom levels their pins held, 4.0 GiB at frame 6000.)
    if (it->second.ready_lease != lease) {
      retire(std::move(it->second.ready_lease));
      it->second.ready_lease = lease;
    }
    if (it->second.top) remake_views(s, at);
  }
}

// A reattach: every host structure went with the lost device. Rehydrated bottom levels are built
// again at the title's next call (the title rehydrates once, at stream-in); the rest the title
// builds again itself (top levels every frame).
void forget_ray_tracing() {
  State& s = state();
  std::lock_guard g(s.lock);
  for (auto& [at, st] : s.structures) {
    if (st.top || st.geometries.empty()) continue;
    st.lease.reset();
    st.ready_lease.reset();
    st.positions.reset();
    s.rebuild.emplace_back(at, std::move(st));
  }
  s.structures.clear();
  s.shown.clear();
  s.remade.clear();
  s.retire_at.clear();
  s.retire_now.clear();
  s.stats.Detach();
  s.stats_readback.Detach();
  s.stats_mapped = nullptr;
  s.empty_bottom.reset();
  s.empty_top.reset();
  s.empties = 0;
  Pool& o = pool();
  std::lock_guard p(o.lock);
  for (Pooled* b : o.free) {
    b->buffer.Detach();
    delete b;
  }
  o.free.clear();
}

// Under the lock at each call: the queues taken.
void begin(State& s) {
  static std::once_flag registered;
  std::call_once(registered, [] { present::on_gpu_reattach(25, &forget_ray_tracing); });
  take_queues(s);
}

// The empty bottom and top levels (once per device), built on the host queue now: what views
// show until a top level's build has run, and the bottom level instances naming no structure get.
// Only from the title's calls (it submits and waits: no lock of ours held).
bool ensure_empties(ID3D12Device5* d) {
  State& s = state();
  const uint32_t generation = present::gpu_generation() + 1;
  if (s.empties.load(std::memory_order_acquire) == generation) return true;
  static std::mutex once;
  std::lock_guard o(once);
  if (s.empties.load(std::memory_order_acquire) == generation) return true;
  present::GpuUse use;
  present::HostGpu* gpu = present::host_gpu();
  if (!use.ok() || !gpu) return false;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
  in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pb{}, pt{};
  in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  d->GetRaytracingAccelerationStructurePrebuildInfo(&in, &pb);
  in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  d->GetRaytracingAccelerationStructurePrebuildInfo(&in, &pt);
  std::shared_ptr<Lease> bottom = take_lease(d, pb.ResultDataMaxSizeInBytes), top = take_lease(d, pt.ResultDataMaxSizeInBytes);
  std::shared_ptr<Pooled> scratch = take_buffer(d, std::max({pb.ScratchDataSizeInBytes, pt.ScratchDataSizeInBytes, kAlign}), false);
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList4> list;
  if (!bottom || !top || !scratch || FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
    logf("ray tracing: the empty structures could not be made");
    return false;
  }
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
  b.Inputs = in;
  b.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  b.DestAccelerationStructureData = bottom->va;
  b.ScratchAccelerationStructureData = scratch->va();
  list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
  D3D12_RESOURCE_BARRIER uav{};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  list->ResourceBarrier(1, &uav);
  b.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  b.DestAccelerationStructureData = top->va;
  list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
  if (FAILED(list->Close())) return false;
  ID3D12CommandList* lists[] = {list.Get()};
  gpu->wait(gpu->submit(1, lists));
  {
    std::lock_guard g(s.lock);
    s.empty_bottom = std::move(bottom);
    s.empty_top = std::move(top);
    // Views made before (null until now) show the empty top level, or their structure.
    for (const auto& [at, slots] : s.shown) s.remade.insert(s.remade.end(), slots.begin(), slots.end());
    s.pending = true;
  }
  s.empties.store(generation, std::memory_order_release);
  return true;
}

// The instance counts' buffers (once per device): under the lock.
bool ensure_stats(State& s, ID3D12Device* d) {
  if (s.stats) return true;
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> stats, readback;
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&stats)))) return false;
  hp.Type = D3D12_HEAP_TYPE_READBACK;
  bd.Flags = D3D12_RESOURCE_FLAG_NONE;
  if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) return false;
  void* m = nullptr;
  if (FAILED(readback->Map(0, nullptr, &m))) return false;
  stats->SetName(L"ray tracing: instance counts");
  readback->SetName(L"ray tracing: instance counts read back");
  ledger_track(MemoryKind::Scratch, stats.Get(), 0, 0, "ray tracing: instance counts");
  ledger_track(MemoryKind::Readback, readback.Get(), 0, 0, "ray tracing: instance counts");
  s.stats = std::move(stats);
  s.stats_readback = std::move(readback);
  s.stats_mapped = static_cast<const uint32_t*>(m);
  return true;
}

// --- Builds.

struct Decode {
  ID3D12PipelineState* Passes::*pass = nullptr;
  D3D12_GPU_VIRTUAL_ADDRESS src = 0;
  uint64_t out = 0;  // in the call's inputs buffer
  uint32_t count = 0, stride = 0, flags = 0;
  uint32_t positions = kNoPositions;  // instances: the top level's instance table in the arena
};

struct Job {
  uint64_t dest = 0, source = 0;
  Inputs inputs{};
  std::vector<Geometry> geometries;                  // a bottom level's, the title's
  std::vector<std::pair<uint64_t, uint32_t>> posts;  // the title's post-build descriptions: destination, type
  bool rehydrate = false;
  bool refused = false;
  bool prepared = false;  // prepare ran (before the state's lock; a rehydrated job's under it)
  bool top = false;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> host;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
  std::vector<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC> host_posts;
  std::shared_ptr<Lease> lease, from;  // its place; an update's source
  bool update = false;
  // An update whose source place is not known built (no ticket back) and not built earlier in the
  // call: its stamp is checked on the GPU before the builds (counted), and a top level of the call
  // checks it as it checks a place not known built.
  bool check_source = false;
  uint64_t title_size = 1;  // its title range from `dest` (Structure::title_size)
  bool sized = false;  // its compacted size is written to its lease's slot
  uint64_t scratch = 0;  // in the call's scratch buffer
  std::shared_ptr<Range> positions;  // its range of the hit-triangle positions (Structure::positions)
  uint64_t shape = 0;                // shape_of its host inputs
};

// A bottom level's geometries from title memory (an array, or an array of pointers to them).
bool read_geometries(Job& j) {
  if (!j.geometries.empty() || !j.inputs.count) return true;
  j.geometries.resize(j.inputs.count);
  for (uint32_t k = 0; k < j.inputs.count; ++k) {
    uint64_t at = j.inputs.descs + uint64_t{k} * sizeof(Geometry);
    if (j.inputs.layout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS && !read_title(j.inputs.descs + uint64_t{k} * 8, &at, 8)) {
      refuse(kUnreadable, 1, at_text("a geometry's pointer", j.inputs.descs + uint64_t{k} * 8) + " (" + std::to_string(j.inputs.count) + " geometries)");
      return false;
    }
    if (!read_title(at, &j.geometries[k], sizeof(Geometry))) {
      refuse(kUnreadable, 1, at_text("a geometry", at) + " (" + std::to_string(k) + " of " + std::to_string(j.inputs.count) + ", layout " +
                                 std::to_string(j.inputs.layout) + ", flags 0x" + hex(j.inputs.flags) + ")");
      return false;
    }
  }
  return true;
}

// The host's inputs for job `j` (addresses not yet set: they are the call's): false, counted,
// for inputs the host does not build.
bool host_inputs(Job& j) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = j.desc.Inputs;
  in = {};
  in.Flags = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(j.inputs.flags & kHostFlags);
  if (j.rehydrate) in.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
  in.NumDescs = j.inputs.count;
  in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  j.top = j.inputs.type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  if (j.top) {
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    if (j.inputs.layout != D3D12_ELEMENTS_LAYOUT_ARRAY) {
      refuse(kPointerInstances);
      return false;
    }
    return true;
  }
  in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  if (!read_geometries(j)) return false;
  j.host.assign(j.geometries.size(), D3D12_RAYTRACING_GEOMETRY_DESC{});
  for (size_t k = 0; k < j.geometries.size(); ++k) {
    const Geometry& t = j.geometries[k];
    D3D12_RAYTRACING_GEOMETRY_DESC& h = j.host[k];
    if (t.type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
      refuse(kProcedural);
      return false;
    }
    h.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    h.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(t.flags & 3);
    D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& tri = h.Triangles;
    tri.Transform3x4 = 0;  // (the call's copy of it: lay_out)
    tri.VertexCount = t.vertex_count;
    tri.VertexBuffer = {0, t.vertex_stride & kStrideBits};
    if (t.vertex_format == kQuantisedPositions) {
      tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
      tri.VertexBuffer.StrideInBytes = 12;
    } else if (vertex_bytes(t.vertex_format)) {
      tri.VertexFormat = static_cast<DXGI_FORMAT>(t.vertex_format);
    } else {
      refuse(kVertexFormat);
      return false;
    }
    tri.IndexBuffer = 0;
    if (t.index_format == kPackedIndices) {
      tri.IndexFormat = DXGI_FORMAT_R16_UINT;
      tri.IndexCount = t.index_count / 3 * 3;
    } else if (t.index_format == DXGI_FORMAT_R16_UINT || t.index_format == DXGI_FORMAT_R32_UINT || t.index_format == DXGI_FORMAT_UNKNOWN) {
      tri.IndexFormat = static_cast<DXGI_FORMAT>(t.index_format);
      tri.IndexCount = t.index_format == DXGI_FORMAT_UNKNOWN ? 0 : t.index_count;
    } else {
      refuse(kIndexFormat);
      return false;
    }
  }
  in.pGeometryDescs = j.host.data();
  return true;
}

// What an update must keep of the build it updates (D3D12's PERFORM_UPDATE: the same type and
// build flags, the same number of instances or geometries, and each geometry's type, flags,
// formats, counts and whether it has a transform; only positions, transforms and instances' fields
// change), as one FNV-1a hash of the host inputs. An update of another shape is built whole.
uint64_t shape_of(const Job& j) {
  uint64_t h = 0xcbf29ce484222325ull;
  const auto mix = [&h](uint64_t v) {
    for (int b = 0; b < 8; ++b) {
      h ^= (v >> (8 * b)) & 0xFF;
      h *= 0x100000001b3ull;
    }
  };
  const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = j.desc.Inputs;
  mix(in.Type);
  mix(in.Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
  mix(in.NumDescs);
  if (!j.top) {
    for (size_t k = 0; k < j.host.size(); ++k) {
      const D3D12_RAYTRACING_GEOMETRY_DESC& g = j.host[k];
      const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t = g.Triangles;
      mix(g.Type), mix(g.Flags);
      mix(t.IndexFormat), mix(t.IndexCount), mix(t.VertexFormat), mix(t.VertexCount);
      mix(j.geometries[k].transform != 0);
    }
  }
  return h;
}

// The bytes a packed index buffer at `ib` spans, from its header and block records (title
// memory as the GPU sees it); 0 if they cannot be read.
uint64_t packed_bytes(uint64_t ib) {
  uint32_t head[2] = {};
  if (!read_gpu(ib, head, sizeof head)) return 0;
  const uint32_t blocks = head[0] & 0x1FFFF;
  std::vector<uint32_t> records(uint64_t{blocks} * 4);
  if (blocks && !read_gpu(ib + 12, records.data(), records.size() * 4)) return 0;
  uint64_t furthest = 0;
  for (uint32_t b = 0; b < blocks; ++b) {
    furthest = std::max<uint64_t>(furthest, (uint64_t{(records[4 * b] >> 14) & 1} << 16) | (records[4 * b + 1] & 0xFFFF));
  }
  // the triangle dwords, then the indices: a block's base, a corner up to 127 further (16 bits
  // each), read as whole dwords
  return 12 + 16 * uint64_t{blocks} + 4 * uint64_t{head[1]} + 2 * (furthest + 128) + 4;
}

// A geometry's primitives: its triangles, by index or by vertex.
uint32_t primitives(const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t) {
  return (t.IndexFormat == DXGI_FORMAT_UNKNOWN ? t.VertexCount : t.IndexCount) / 3;
}

// A bottom level's bytes of hit-triangle positions: its geometry table (on 16 bytes), then 36
// bytes a primitive.
uint64_t geometry_table_bytes(const Job& j) { return align_up(4 * uint64_t{j.host.size()}, 16); }
uint64_t positions_bytes(const Job& j) {
  uint64_t bytes = geometry_table_bytes(j);
  for (const D3D12_RAYTRACING_GEOMETRY_DESC& g : j.host) bytes += 36 * uint64_t{primitives(g.Triangles)};
  return bytes;
}

// A call's buffers, as offsets until they are taken.
struct Call {
  uint64_t inputs = 0, scratch = 0, uploads = 0;  // bytes of each buffer
  std::vector<Decode> decodes;
  std::vector<std::pair<uint64_t*, uint64_t>> in_inputs, in_uploads;  // fields to set to a buffer's address + offset
  std::vector<std::pair<uint64_t, std::array<float, 12>>> transforms;  // (offset in uploads, matrix)
  bool instances = false;
  // The triangles pass's dispatches: a bottom level geometry's positions (its buffers' addresses
  // are the job's host description's once the call's buffers are taken).
  struct Triangles {
    size_t job = 0, geometry = 0;
    PassConstants k;
  };
  std::vector<Triangles> triangles;
};

uint64_t take(uint64_t& bytes, uint64_t n) {
  const uint64_t at = bytes;
  bytes = align_up(bytes + std::max<uint64_t>(n, 1), kAlign);
  return at;
}

// Lays out job `j`'s inputs in the call: decodes, transforms, instances, scratch, post-build
// destinations. False, counted, where title memory is not shown or not readable.
bool lay_out(Job& j, size_t index, Call& c, D3D12_GPU_VIRTUAL_ADDRESS sizes) {
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = j.desc.Inputs;
  const auto shown = [](uint64_t address, uint64_t bytes, uint32_t align) -> D3D12_GPU_VIRTUAL_ADDRESS {
    if (address % align) {
      refuse(kMisaligned, 1, at_text("memory", address) + " (" + std::to_string(align) + "-byte elements)");
      return 0;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS va = host_gpu_address(address, bytes);
    if (!va) refuse(kUnreachable, 1, at_text(std::to_string(bytes).append(" bytes").c_str(), address) + " (" + host_root_reach(address) + ")");
    return va;
  };
  if (j.top) {
    if (in.NumDescs) {
      const uint64_t bytes = uint64_t{in.NumDescs} * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
      const D3D12_GPU_VIRTUAL_ADDRESS src = shown(j.inputs.descs, bytes, D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
      if (!src) return false;
      const uint64_t out = take(c.inputs, bytes);
      c.decodes.push_back({&Passes::instances, src, out, in.NumDescs, 0, 0, j.positions ? static_cast<uint32_t>(j.positions->offset) : kNoPositions});
      c.in_inputs.emplace_back(&in.InstanceDescs, out);
      c.instances = true;
      g_counts.instances.fetch_add(in.NumDescs, std::memory_order_relaxed);
    }
  } else {
    uint64_t positions_at = j.positions ? j.positions->offset + geometry_table_bytes(j) : 0;
    for (size_t k = 0; k < j.host.size(); ++k) {
      const Geometry& t = j.geometries[k];
      D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& tri = j.host[k].Triangles;
      Call::Triangles positions{index, k};
      if (t.transform) {
        std::array<float, 12> m{};
        if (!read_gpu(t.transform, m.data(), sizeof m)) {
          refuse(kUnreadable, 1, at_text("a transform", t.transform));
          return false;
        }
        const uint64_t at = take(c.uploads, sizeof m);
        c.transforms.emplace_back(at, m);
        c.in_uploads.emplace_back(&tri.Transform3x4, at);
        positions.k.transform = m;
      }
      if (j.positions) {
        positions.k.count = primitives(tri);
        positions.k.stride = static_cast<uint32_t>(tri.VertexBuffer.StrideInBytes);
        positions.k.entries = static_cast<uint32_t>(j.positions->offset + 4 * k);
        positions.k.flags = tri.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : tri.IndexFormat == DXGI_FORMAT_R32_UINT ? 4 : 0;
        positions.k.format = tri.VertexFormat;
        positions.k.dest_at = static_cast<uint32_t>(positions_at);
        positions_at += 36 * uint64_t{positions.k.count};
        c.triangles.push_back(positions);
      }
      if (t.index_format == kPackedIndices) {
        const uint32_t triangles = t.index_count / 3;
        const uint64_t bytes = packed_bytes(t.index_buffer);
        if (!bytes) {
          refuse(kUnreadable, 1, at_text("packed indices", t.index_buffer));
          return false;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS src = shown(t.index_buffer, bytes, 4);
        if (!src) return false;
        const uint64_t out = take(c.inputs, uint64_t{(triangles + 1) / 2} * 12);
        c.decodes.push_back({&Passes::indices, src, out, triangles, 0, (t.vertex_stride & kSwapCorners) ? 1u : 0u});
        c.in_inputs.emplace_back(&tri.IndexBuffer, out);
      } else if (tri.IndexFormat != DXGI_FORMAT_UNKNOWN) {
        const uint32_t size = tri.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
        if (!(tri.IndexBuffer = shown(t.index_buffer, uint64_t{tri.IndexCount} * size, size))) return false;
      }
      if (t.vertex_format == kQuantisedPositions) {
        const uint64_t stride = t.vertex_stride & kStrideBits;
        const uint64_t bytes = kPositionsHeader + (t.vertex_count ? stride * (t.vertex_count - 1) + 8 : 0);
        const D3D12_GPU_VIRTUAL_ADDRESS src = shown(t.vertex_buffer - kPositionsHeader, bytes, 4);
        if (!src) return false;
        const uint64_t out = take(c.inputs, uint64_t{t.vertex_count} * 12);
        c.decodes.push_back({&Passes::positions, src, out, t.vertex_count, static_cast<uint32_t>(stride), 0});
        c.in_inputs.emplace_back(&tri.VertexBuffer.StartAddress, out);
      } else if (t.vertex_count) {
        const uint32_t element = vertex_bytes(t.vertex_format);
        const uint64_t bytes = tri.VertexBuffer.StrideInBytes * (t.vertex_count - 1) + element;
        if (!(tri.VertexBuffer.StartAddress = shown(t.vertex_buffer, bytes, std::min<uint32_t>(element, 4)))) return false;
      }
    }
  }
  j.scratch = take(c.scratch, j.update ? j.sizes.UpdateScratchDataSizeInBytes : j.sizes.ScratchDataSizeInBytes);
  for (const auto& [dest, type] : j.posts) {
    const uint64_t bytes = type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION ? 16 : 8;
    if (const D3D12_GPU_VIRTUAL_ADDRESS va = host_gpu_address(dest, bytes)) {
      j.host_posts.push_back({va, static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TYPE>(type)});
    } else {
      g_counts.posts_unreached.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (j.sized) {
    j.host_posts.push_back({sizes + uint64_t{j.lease->size_slot} * 8, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE});
  }
  return true;
}

void barrier_uav(ID3D12GraphicsCommandList* l) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  l->ResourceBarrier(1, &b);
}

void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
  l->ResourceBarrier(1, &b);
}

template <class T>
std::shared_ptr<void> held(const ComPtr<T>& p) {
  return p ? std::make_shared<ComPtr<T>>(p) : nullptr;
}

// Job `j`'s host inputs, shape and sizes: title memory read and the driver asked, none of the
// state's (run 1217-2041: views of structures waited 40-80 us each for the state's lock, which
// record held while it read every geometry and asked every build's sizes).
void prepare(ID3D12Device5* d, const Passes& p, Job& j) {
  j.prepared = true;
  if (!host_inputs(j)) {
    j.refused = true;
    return;
  }
  if (j.top && !p.root) {
    refuse(kNoDevice);
    j.refused = true;
    return;
  }
  j.shape = shape_of(j);
  d->GetRaytracingAccelerationStructurePrebuildInfo(&j.desc.Inputs, &j.sizes);
}

// The jobs of one call of the title's, recorded on its list `list` at this point.
void record(void* list, std::vector<Job>& jobs) {
  ID3D12Device5* d = dxr_device();
  if (!d || !ensure_empties(d)) {
    refuse(kNoDevice, jobs.size());
    return;
  }
  const Passes p = passes();  // (made at the first call: compiled outside the lock)
  for (Job& j : jobs) prepare(d, p, j);
  State& s = state();
  std::unique_lock g(s.lock);
  const uint64_t planning = cpu_timing_start();
  begin(s);
  if (!s.empty_top || !ensure_stats(s, d)) {
    refuse(kNoDevice, jobs.size());
    return;
  }
  // After a reattach: the rehydrated bottom levels first.
  if (!s.rebuild.empty()) {
    std::vector<Job> again;
    for (auto& [at, st] : s.rebuild) {
      Job j;
      j.dest = at;
      j.inputs = st.inputs;
      j.geometries = std::move(st.geometries);
      j.rehydrate = true;
      again.push_back(std::move(j));
    }
    s.rebuild.clear();
    for (Job& j : jobs) again.push_back(std::move(j));
    jobs.swap(again);
  }

  // Plan: the host's inputs and sizes, an update or a build, the place.
  ComPtr<ID3D12Resource> sizes_gpu, sizes_readback;
  bool any_top = false;
  std::unordered_set<const Lease*> built_here;  // places this call's earlier jobs build whole or copy into
  for (Job& j : jobs) {
    if (!j.prepared) prepare(d, p, j);  // (a rehydrated bottom level)
    if (j.refused) continue;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = j.desc.Inputs;
    any_top = any_top || j.top;
    if (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) {
      const auto src = s.structures.find(j.source ? j.source : j.dest);
      // An update writes as many bytes as its source holds (D3D12: the output's memory is the
      // input's), a compacted one too: the title updates its compacted structures in place,
      // in the range it allocated at the compacted size.
      if (src != s.structures.end() && src->second.lease && src->second.top == j.top &&
          (src->second.flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) && src->second.shape == j.shape) {
        j.update = true;
        j.from = src->second.lease;
        j.title_size = src->second.title_size;
        j.desc.SourceAccelerationStructureData = j.from->va;
        j.check_source = !src->second.ready && !built_here.count(j.from.get()) && j.from->stamp_at != kNoStamp;
        if (src->first == j.dest) j.lease = j.from;  // in place
      } else {
        in.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;  // no host structure to update: built
        const bool other_shape = src != s.structures.end() && src->second.lease && src->second.top == j.top &&
                                 (src->second.flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE);
        g_counts.update_as_build.fetch_add(1, std::memory_order_relaxed);
        if (other_shape) g_counts.update_other_shape.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> told{0}, told_shape{0};
        if ((other_shape ? told_shape : told).fetch_add(1, std::memory_order_relaxed) < 8) {
          const char* why = src == s.structures.end() ? "no structure there"
                            : !src->second.lease    ? "no place"
                            : src->second.top != j.top ? "another level"
                            : other_shape              ? "another shape (flags, counts or formats)"
                                                       : "built without ALLOW_UPDATE";
          logf("ray tracing: an update built whole (%s level at 0x%s from 0x%s, flags 0x%x): %s", j.top ? "top" : "bottom", hex(j.dest).c_str(),
               hex(j.source).c_str(), j.inputs.flags, why);
        }
      }
    }
    if (!j.lease) {
      const uint64_t need = j.update ? j.from->size : j.sizes.ResultDataMaxSizeInBytes;
      const auto at = s.structures.find(j.dest);
      // A whole build goes in its place only when nothing else holds that place: no top level's
      // pins (a top level built before names it, and DXR wants every top level over a bottom
      // level built again before it is walked: the console's title does not rebuild them all), no
      // list's ticket or copy. Runs 176-189 walked such structures into wild addresses (RGD: a
      // page fault at 0xbae0000000, past every buffer of ours) and hung every 5-6 minutes; run 190,
      // every whole build in a new place: 15 minutes without a loss, the frame rate alike.
      if (at != s.structures.end() && held_by_record_only(at->second) && at->second.lease != j.from && at->second.top == j.top &&
          at->second.lease->size >= need) {
        j.lease = at->second.lease;  // built again in its place
      } else {
        j.lease = take_place(d, need);
      }
    }
    if (j.lease && j.lease != j.from) built_here.insert(j.lease.get());
    if (!j.update) j.title_size = j.rehydrate ? 1 : j.sizes.ResultDataMaxSizeInBytes;
    if (!j.lease) {
      refuse(kNoMemory);
      j.refused = true;
      continue;
    }
    j.desc.DestAccelerationStructureData = j.lease->va;
    // Its hit-triangle positions (a top level's instance table): in the range its place held, else
    // a new one; none without room (its instances' entries, or its triangles, read 0xFFFFFFFF).
    {
      const auto held = s.structures.find(j.dest);
      static const std::shared_ptr<Range> no_range;
      j.positions = range_for(d, held != s.structures.end() && held->second.top == j.top ? held->second.positions : no_range,
                              j.top ? 4 * uint64_t{in.NumDescs} : positions_bytes(j));
    }
    if (in.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION) j.sized = lease_size_slot(d, *j.lease, sizes_gpu, sizes_readback);
  }

  // The bottom levels instances may name (title address, host address), sorted, this call's own
  // builds among them, and the empty bottom level after them.
  std::shared_ptr<Pooled> table;
  uint32_t entries = 0;
  std::shared_ptr<Pins> pins;
  std::vector<std::array<uint32_t, 10>> rows;  // the table's rows (its buffer taken after the lock)
  if (any_top) {
    // A row of the instances pass's table (40 bytes, the pass's comment): the place's host address;
    // for a place not known built, its stamp, token and the earlier place (the structure's last
    // place known built, else the empty bottom level).
    struct Bottom {
      D3D12_GPU_VIRTUAL_ADDRESS va = 0, earlier = 0;
      uint32_t positions = kNoPositions, stamp = kNoStamp, token = 0;
    };
    const auto offset_of = [](const std::shared_ptr<Range>& r) -> uint32_t { return r ? static_cast<uint32_t>(r->offset) : kNoPositions; };
    std::map<uint64_t, Bottom> bottoms;    // by title address
    auto held = std::make_shared<Pins>();  // their places: the top levels' pins
    const auto add = [&](uint64_t at, const std::shared_ptr<Lease>& lease, const std::shared_ptr<Range>& positions, bool check, const std::shared_ptr<Lease>& earlier) {
      Bottom& b = bottoms[at];
      b = Bottom{lease->va, lease->va, offset_of(positions)};
      held->leases.push_back(lease);
      if (positions) held->ranges.push_back(positions);
      if (check && lease->stamp_at != kNoStamp && earlier != lease) {
        b.stamp = lease->stamp_at;
        b.token = lease->token;
        b.earlier = earlier ? earlier->va : s.empty_bottom->va;
        if (earlier) held->leases.push_back(earlier);
      }
    };
    for (const auto& [at, st] : s.structures) {
      if (!st.top && st.lease) add(at, st.lease, st.positions, !st.ready, st.ready_lease);
    }
    // This call's own: built before its top levels (behind a barrier), but for an update in place
    // of a place not known built.
    for (const Job& j : jobs) {
      if (j.refused || j.top) continue;
      const auto st = s.structures.find(j.dest);
      add(j.dest, j.lease, j.positions, j.check_source && j.lease == j.from, st != s.structures.end() ? st->second.ready_lease : nullptr);
    }
    pins = std::move(held);
    rows.reserve(bottoms.size() + 1);
    const auto row = [](uint64_t at, const Bottom& b) {
      return std::array<uint32_t, 10>{static_cast<uint32_t>(at),        static_cast<uint32_t>(at >> 32),        static_cast<uint32_t>(b.va),
                                       static_cast<uint32_t>(b.va >> 32), b.positions,                            b.stamp,
                                       b.token,                           static_cast<uint32_t>(b.earlier),       static_cast<uint32_t>(b.earlier >> 32),
                                       0};
    };
    for (const auto& [at, b] : bottoms) rows.push_back(row(at, b));
    rows.push_back(row(0, Bottom{s.empty_bottom->va, s.empty_bottom->va}));
    static_assert(sizeof(rows[0]) == 40);
  }
  const ComPtr<ID3D12Resource> stats = s.stats, stats_readback = s.stats_readback;
  const std::shared_ptr<Lease> empty_bottom = s.empty_bottom;
  // The rest of the plan reads only the jobs and takes buffers of the pool (its own lock): with the
  // ray-tracing lock let go, as while recording. Held through it, the lock was held 26 ms a call
  // (run 1218-0146: 894 ms in 5 s), and the scans' and binds' structure views waited for it
  // (rt_structure_view: 245 us each, 1.1 s in 5 s, the submission's scan among them).
  cpu_timing_stop(kCpuStructurePlanHeld, planning);
  g.unlock();
  if (any_top) {
    table = take_buffer(d, rows.size() * 40, true);
    if (!table) {
      refuse(kNoMemory, jobs.size());
      return;
    }
    std::memcpy(table->mapped, rows.data(), rows.size() * 40);
    entries = static_cast<uint32_t>(rows.size() - 1);
  }

  // The call's buffers: decoded inputs and instances, scratch, uploads.
  Call c;
  for (size_t k = 0; k < jobs.size(); ++k) {
    Job& j = jobs[k];
    if (!j.refused && !lay_out(j, k, c, sizes_gpu ? sizes_gpu->GetGPUVirtualAddress() : 0)) j.refused = true;
  }
  const size_t count = static_cast<size_t>(std::count_if(jobs.begin(), jobs.end(), [](const Job& j) { return !j.refused; }));
  if (!count) return;
  // The places' stamps: written after the builds into new places (a whole build, a rehydrate, an
  // update into another place); checked before the builds for updates of a place not known built.
  std::vector<std::array<uint32_t, 2>> stamped, checked;
  for (const Job& j : jobs) {
    if (j.refused) continue;
    if (j.lease != j.from && j.lease->stamp_at != kNoStamp) stamped.push_back({j.lease->stamp_at, j.lease->token});
    if (j.check_source) checked.push_back({j.from->stamp_at, j.from->token});
  }
  const uint64_t stamped_at = stamped.empty() ? 0 : take(c.uploads, stamped.size() * 8);
  const uint64_t checked_at = checked.empty() ? 0 : take(c.uploads, checked.size() * 8);
  std::shared_ptr<Pooled> inputs = c.inputs ? take_buffer(d, c.inputs, false) : nullptr;
  std::shared_ptr<Pooled> scratch = take_buffer(d, std::max(c.scratch, kAlign), false);
  std::shared_ptr<Pooled> uploads = c.uploads ? take_buffer(d, c.uploads, true) : nullptr;
  if ((c.inputs && !inputs) || !scratch || (c.uploads && !uploads)) {
    refuse(kNoMemory, count);
    return;
  }
  for (auto& [field, at] : c.in_inputs) *field = inputs->va() + at;
  for (auto& [field, at] : c.in_uploads) *field = uploads->va() + at;
  for (const auto& [at, m] : c.transforms) std::memcpy(uploads->mapped + at, m.data(), sizeof m);
  if (!stamped.empty()) std::memcpy(uploads->mapped + stamped_at, stamped.data(), stamped.size() * 8);
  if (!checked.empty()) std::memcpy(uploads->mapped + checked_at, checked.data(), checked.size() * 8);
  for (Decode& dc : c.decodes) dc.out += inputs->va();
  for (Job& j : jobs) {
    if (!j.refused) j.desc.ScratchAccelerationStructureData = scratch->va() + j.scratch;
  }
  auto ticket = std::make_shared<Ticket>();
  for (const Job& j : jobs) {
    if (j.refused) continue;
    ticket->built.emplace_back(j.dest, j.lease);
    if (j.sized) {
      j.lease->sizes_pending.fetch_add(1, std::memory_order_relaxed);
      ticket->sized.push_back(j.lease);
    }
  }
  const D3D12_GPU_VIRTUAL_ADDRESS arena_va = c.triangles.empty() && !c.instances && stamped.empty() && checked.empty() ? 0 : rt_positions_arena();

  const bool recorded = record_host_step(
      list, "ray tracing: builds", {}, [&](ID3D12GraphicsCommandList* l, const std::vector<ID3D12Resource*>&, std::vector<std::shared_ptr<void>>& keep) {
        ComPtr<ID3D12GraphicsCommandList4> l4;
        if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l4)))) return;
        barrier_uav(l);  // what wrote the inputs, and earlier builds, before these
        if (!c.decodes.empty() || !c.triangles.empty() || !stamped.empty() || !checked.empty()) l->SetComputeRootSignature(p.root);
        // The pairs of the stamps pass at `at` in the uploads: written (flags 0) or checked (1).
        const auto stamps_pass = [&](uint64_t at, size_t n, uint32_t flags) {
          l->SetComputeRootSignature(p.root);  // (after the builds too: what they leave bound is not ours to rely on)
          l->SetPipelineState(p.stamps);
          PassConstants k;
          k.count = static_cast<uint32_t>(n), k.flags = flags;
          l->SetComputeRoot32BitConstants(0, sizeof k / 4, &k, 0);
          l->SetComputeRootShaderResourceView(1, uploads->va() + at);
          l->SetComputeRootShaderResourceView(2, uploads->va() + at);
          l->SetComputeRootUnorderedAccessView(3, arena_va);
          l->SetComputeRootUnorderedAccessView(4, stats->GetGPUVirtualAddress());
          l->SetComputeRootUnorderedAccessView(5, arena_va);
          note_helper_dispatch(l, "ray tracing: stamps pass, %zu pairs, flags %u", n, flags);
          l->Dispatch(static_cast<UINT>((n + 63) / 64), 1, 1);
        };
        if (!checked.empty() && arena_va) stamps_pass(checked_at, checked.size(), 1);
        if (!c.decodes.empty()) {
          for (const Decode& dc : c.decodes) {
            const uint32_t threads = dc.pass == &Passes::indices ? (dc.count + 1) / 2 : dc.count;
            if (!threads) continue;
            l->SetPipelineState(p.*dc.pass);
            PassConstants k;
            k.count = dc.count, k.stride = dc.stride, k.entries = entries, k.flags = dc.flags, k.dest_at = arena_va ? dc.positions : kNoPositions;
            l->SetComputeRoot32BitConstants(0, sizeof k / 4, &k, 0);
            l->SetComputeRootShaderResourceView(1, dc.src);
            l->SetComputeRootShaderResourceView(2, table ? table->va() : dc.src);
            l->SetComputeRootUnorderedAccessView(3, dc.out);
            l->SetComputeRootUnorderedAccessView(4, stats->GetGPUVirtualAddress());
            l->SetComputeRootUnorderedAccessView(5, arena_va ? arena_va : dc.out);
            note_helper_dispatch(l, "ray tracing: decode of %u (stride %u) from 0x%llx", dc.count, dc.stride, static_cast<unsigned long long>(dc.src));
            l->Dispatch((threads + 63) / 64, 1, 1);
          }
          transition(l, inputs->buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // Each bottom level geometry's hit-triangle positions, from its buffers as the build reads
        // them (the decoded ones written above), into its range of the arena.
        if (arena_va && !c.triangles.empty()) {
          l->SetPipelineState(p.triangles);
          for (const Call::Triangles& t : c.triangles) {
            if (jobs[t.job].refused) continue;
            const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& tri = jobs[t.job].host[t.geometry].Triangles;
            PassConstants k = t.k;
            // Root views on 4 bytes, the rest of an address as an offset in the pass.
            const D3D12_GPU_VIRTUAL_ADDRESS indices = tri.IndexBuffer ? tri.IndexBuffer : tri.VertexBuffer.StartAddress;
            k.src_at = static_cast<uint32_t>(indices & 3);
            k.table_at = static_cast<uint32_t>(tri.VertexBuffer.StartAddress & 3);
            l->SetComputeRoot32BitConstants(0, sizeof k / 4, &k, 0);
            l->SetComputeRootShaderResourceView(1, indices & ~D3D12_GPU_VIRTUAL_ADDRESS{3});
            l->SetComputeRootShaderResourceView(2, tri.VertexBuffer.StartAddress & ~D3D12_GPU_VIRTUAL_ADDRESS{3});
            l->SetComputeRootUnorderedAccessView(3, arena_va);
            l->SetComputeRootUnorderedAccessView(4, stats->GetGPUVirtualAddress());
            l->SetComputeRootUnorderedAccessView(5, arena_va);
            note_helper_dispatch(l, "ray tracing: hit-triangle positions, %u", k.count);
            l->Dispatch(std::max<uint32_t>((k.count + 63) / 64, 1), 1, 1);  // (thread 0 writes the geometry's table entry)
          }
        }
        // Bottom levels, then top levels (which read them). Builds between barriers may run at once:
        // one over a place an earlier one in the call writes (its destination, or an update's
        // source) waits for it.
        bool sized = false;
        for (const bool top : {false, true}) {
          bool any = false;
          std::vector<const Lease*> written;
          for (Job& j : jobs) {
            if (j.refused || j.top != top) continue;
            const auto wrote = [&](const std::shared_ptr<Lease>& p) { return p && std::find(written.begin(), written.end(), p.get()) != written.end(); };
            if (wrote(j.lease) || wrote(j.from)) {
              barrier_uav(l);
              written.clear();
              g_counts.ordered.fetch_add(1, std::memory_order_relaxed);
            }
            l4->BuildRaytracingAccelerationStructure(&j.desc, static_cast<UINT>(j.host_posts.size()), j.host_posts.empty() ? nullptr : j.host_posts.data());
            written.push_back(j.lease.get());
            sized = sized || j.sized;
            any = true;
            keep.push_back(j.lease);
            if (j.from) keep.push_back(j.from);
          }
          if (any) barrier_uav(l);  // built before what reads them
        }
        // The new places' stamps, now that their builds have run (the barrier above).
        if (!stamped.empty() && arena_va) stamps_pass(stamped_at, stamped.size(), 0);
        if (sized) {
          transition(l, sizes_gpu.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
          for (const Job& j : jobs) {
            if (!j.refused && j.sized) {
              const uint64_t at = uint64_t{j.lease->size_slot} * 8;
              l->CopyBufferRegion(sizes_readback.Get(), at, sizes_gpu.Get(), at, 8);
            }
          }
          transition(l, sizes_gpu.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          keep.push_back(held(sizes_gpu));
          keep.push_back(held(sizes_readback));
        }
        if (c.instances) {
          transition(l, stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
          l->CopyBufferRegion(stats_readback.Get(), 0, stats.Get(), 0, 16);
          transition(l, stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        keep.push_back(held(stats));
        keep.push_back(held(stats_readback));
        if (inputs) keep.push_back(inputs);
        keep.push_back(scratch);
        if (uploads) keep.push_back(uploads);
        if (table) keep.push_back(table);
        keep.push_back(empty_bottom);
        keep.push_back(ticket);
      });

  g.lock();
  begin(s);
  if (!recorded) {
    refuse(kNoList, count);
    return;
  }
  // The structures, at their places.
  for (Job& j : jobs) {
    if (j.refused) continue;
    end_over(s, j.dest, j.title_size);
    Structure& st = s.structures[j.dest];
    if (st.lease != j.lease) {
      if (st.lease) g_counts.moved.fetch_add(1, std::memory_order_relaxed);
      leave(s, j.dest, st.top, std::move(st.lease));
      st.lease = j.lease;
      st.ready = false;
    }
    if (st.positions != j.positions) {
      let_go(std::move(st.positions));
      st.positions = j.positions;
    }
    if (j.top && pins && j.lease->pins != pins) {
      // The places its new build names; those its last build named go once no list begun until
      // now (one that may read that build) is left.
      if (j.lease->pins) bindings_release_after_lists(std::move(j.lease->pins));
      j.lease->pins = pins;
    }
    st.top = j.top;
    st.flags = j.desc.Inputs.Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    st.title_size = j.title_size;
    st.shape = j.shape;
    if (j.rehydrate) {
      st.inputs = j.inputs;
      st.geometries = std::move(j.geometries);
    } else {
      st.geometries.clear();
    }
    (j.top ? g_counts.tops : g_counts.bottoms).fetch_add(1, std::memory_order_relaxed);
    if (j.update) g_counts.updates.fetch_add(1, std::memory_order_relaxed);
  }
}

}  // namespace

void rt_prebuild(const void* inputs, uint64_t sizes[3]) {
  const CallTime timed(0);
  sizes[0] = sizes[1] = sizes[2] = 0;
  g_counts.prebuilds.fetch_add(1, std::memory_order_relaxed);
  g_counts.called = true;
  ID3D12Device5* d = dxr_device();
  if (!d) {
    refuse(kNoDevice);
    return;
  }
  Job j;
  if (!read_title(reinterpret_cast<uint64_t>(inputs), &j.inputs, sizeof j.inputs)) {
    refuse(kUnreadable, 1, at_text("a prebuild's inputs", reinterpret_cast<uint64_t>(inputs)));
    return;
  }
  if (!host_inputs(j)) return;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
  d->GetRaytracingAccelerationStructurePrebuildInfo(&j.desc.Inputs, &info);
  if (!info.ResultDataMaxSizeInBytes) return;
  sizes[0] = info.ResultDataMaxSizeInBytes;
  // Builds use our own scratch: the title's is not read, and it is given the least it takes as
  // a structure's (0 is its word for none).
  sizes[1] = kAlign;
  sizes[2] = (j.desc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) ? kAlign : 0;
}

void rt_build(void* list, uint32_t count, const uint8_t* descs) {
  const CallTime timed(1);
  g_counts.builds.fetch_add(1, std::memory_order_relaxed);
  g_counts.called = true;
  std::vector<Job> jobs;
  for (uint32_t k = 0; k < count; ++k) {
    // D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2: D3D12's 48-byte build
    // description (dest +0, inputs +8, source +32, scratch +40), the post-build count (+48) and
    // pointer (+56; each 16 bytes: destination, type), the XDXR stream (+64, not read).
    const uint64_t at = reinterpret_cast<uint64_t>(descs) + uint64_t{k} * 80;
    Job j;
    uint32_t posts = 0;
    uint64_t posts_at = 0;
    if (!read_title(at, &j.dest, 8)) {
      refuse(kUnreadable, 1, at_text("a batched build's description", at));
      continue;
    }
    if (!j.dest) {
      g_counts.unnamed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (!read_title(at + 8, &j.inputs, sizeof j.inputs) || !read_title(at + 32, &j.source, 8) || !read_title(at + 48, &posts, 4) ||
        (posts && !read_title(at + 56, &posts_at, 8))) {
      refuse(kUnreadable, 1, at_text("a batched build's description", at));
      continue;
    }
    for (uint32_t n = 0; n < posts; ++n) {
      uint64_t dest = 0;
      uint32_t type = 0;
      if (read_title(posts_at + uint64_t{n} * 16, &dest, 8) && read_title(posts_at + uint64_t{n} * 16 + 8, &type, 4) && dest) j.posts.emplace_back(dest, type);
    }
    jobs.push_back(std::move(j));
  }
  if (!jobs.empty()) record(list, jobs);
}

void rt_rehydrate(void* list, uint32_t count, const uint8_t* descs) {
  const CallTime timed(2);
  g_counts.rehydrates.fetch_add(1, std::memory_order_relaxed);
  g_counts.called = true;
  std::vector<Job> jobs;
  for (uint32_t k = 0; k < count; ++k) {
    const uint64_t at = reinterpret_cast<uint64_t>(descs) + uint64_t{k} * 48;  // D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC
    Job j;
    if (!read_title(at, &j.dest, 8) || (j.dest && !read_title(at + 8, &j.inputs, sizeof j.inputs))) {
      refuse(kUnreadable, 1, at_text("a rehydrate's description", at));
      continue;
    }
    if (!j.dest) {
      g_counts.unnamed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    j.rehydrate = true;
    jobs.push_back(std::move(j));
  }
  if (!jobs.empty()) record(list, jobs);
}

void rt_copy(void* list, uint64_t dest, uint64_t source, uint32_t mode) {
  const CallTime timed(3);
  g_counts.copies.fetch_add(1, std::memory_order_relaxed);
  g_counts.called = true;
  ID3D12Device5* d = dxr_device();
  if (!d) {
    refuse(kNoDevice);
    return;
  }
  if (mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE && mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT) {
    g_counts.other_copies.fetch_add(1, std::memory_order_relaxed);  // tools' visualisation, serialising: not run
    return;
  }
  const bool compact = mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT;
  const Passes p = passes();  // (made at the first call: compiled outside the lock)
  State& s = state();
  std::unique_lock g(s.lock);
  begin(s);
  const auto src = s.structures.find(source);
  if (src == s.structures.end() || !src->second.lease || dest == source) {
    refuse(kNoSource);
    return;
  }
  Structure copied = src->second;  // (its lease set below)
  copied.ready_lease.reset();      // (the destination's own, below)
  std::shared_ptr<Lease> from = src->second.lease, lease;
  const bool check_source = !src->second.ready && from->stamp_at != kNoStamp;
  uint64_t size = from->size;
  if (compact) {
    const uint64_t compacted = compacted_size(*from);
    if (compacted && compacted <= size) size = align_up(compacted, kAlign);
    else g_counts.compacted_full.fetch_add(1, std::memory_order_relaxed);  // its size not read back: the full size
    copied.title_size = compacted ? compacted : 1;  // (not known: its range is not judged)
  }
  // Into the destination's place only when nothing else holds it, as a whole build (record).
  if (const auto at = s.structures.find(dest); at != s.structures.end() && held_by_record_only(at->second) && at->second.lease->size >= size &&
                                               at->second.lease != from && at->second.top == copied.top) {
    lease = at->second.lease;
  } else {
    lease = take_place(d, size);
  }
  if (!lease) {
    refuse(kNoMemory);
    return;
  }
  auto ticket = std::make_shared<Ticket>();
  ticket->built.emplace_back(dest, lease);
  // Its stamp written after the copy; its source's checked before it (counted, as for updates).
  const std::array<uint32_t, 4> pairs{lease->stamp_at, lease->token, from->stamp_at, from->token};
  const bool stamp = lease->stamp_at != kNoStamp && p.stamps;
  const D3D12_GPU_VIRTUAL_ADDRESS arena_va = stamp || (check_source && p.stamps) ? rt_positions_arena() : 0;
  const ComPtr<ID3D12Resource> stats = s.stats;
  std::shared_ptr<Pooled> upload = arena_va ? take_buffer(d, sizeof pairs, true) : nullptr;
  if (upload) std::memcpy(upload->mapped, pairs.data(), sizeof pairs);
  g.unlock();
  const bool recorded = record_host_step(list, "ray tracing: a copy", {}, [&](ID3D12GraphicsCommandList* l, const std::vector<ID3D12Resource*>&, std::vector<std::shared_ptr<void>>& keep) {
    ComPtr<ID3D12GraphicsCommandList4> l4;
    if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l4)))) return;
    const auto stamps_pass = [&](uint64_t at, uint32_t flags, D3D12_GPU_VIRTUAL_ADDRESS counts) {
      l->SetComputeRootSignature(p.root);
      l->SetPipelineState(p.stamps);
      PassConstants k;
      k.count = 1, k.flags = flags;
      l->SetComputeRoot32BitConstants(0, sizeof k / 4, &k, 0);
      l->SetComputeRootShaderResourceView(1, upload->va() + at);
      l->SetComputeRootShaderResourceView(2, upload->va() + at);
      l->SetComputeRootUnorderedAccessView(3, arena_va);
      l->SetComputeRootUnorderedAccessView(4, counts);
      l->SetComputeRootUnorderedAccessView(5, arena_va);
      note_helper_dispatch(l, "ray tracing: a copy's stamps, flags %u", flags);
      l->Dispatch(1, 1, 1);
    };
    barrier_uav(l);
    if (upload && check_source && stats) stamps_pass(8, 1, stats->GetGPUVirtualAddress());
    l4->CopyRaytracingAccelerationStructure(lease->va, from->va, static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>(mode));
    barrier_uav(l);
    if (upload && stamp) stamps_pass(0, 0, arena_va);  // (writes no count)
    keep.push_back(lease);
    keep.push_back(from);
    keep.push_back(ticket);
    if (upload) keep.push_back(upload);
    if (stats) keep.push_back(held(stats));
  });
  g.lock();
  begin(s);
  if (!recorded) {
    refuse(kNoList);
    return;
  }
  end_over(s, dest, copied.title_size);
  Structure& st = s.structures[dest];
  if (st.lease != lease) leave(s, dest, st.top, std::move(st.lease));
  copied.lease = lease;
  copied.ready = false;
  // The destination's last place known built stays its earlier place until the copy has run.
  if (st.top == copied.top) copied.ready_lease = std::move(st.ready_lease);
  else retire(std::move(st.ready_lease));
  if (st.positions != copied.positions) let_go(std::move(st.positions));  // (a copy shares its source's)
  if (copied.positions) copied.positions->shared = true;
  if (copied.top && lease->pins != from->pins) {  // a top level's copy names what its source names
    if (lease->pins) bindings_release_after_lists(std::move(lease->pins));
    lease->pins = from->pins;
  }
  st = std::move(copied);  // (a rehydrated bottom level's copy keeps its inputs: built again after a reattach)
  (compact ? g_counts.compacted : g_counts.cloned).fetch_add(1, std::memory_order_relaxed);
}

bool rt_structure_view(const void* heap, uint32_t slot, uint64_t title, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  ID3D12Device5* d = dxr_device();
  if (!d) return false;
  State& s = state();
  const uint64_t waited = cpu_timing_start();
  std::lock_guard g(s.lock);
  cpu_timing_stop(kCpuStructureLockWait, waited);
  begin(s);
  const std::pair<const void*, uint32_t> key(heap, slot);
  if (const auto shows = s.slot_shows.find(key); shows == s.slot_shows.end() || shows->second != title) {
    slot_leaves(s, key);
    s.shown[title].insert(key);
    s.slot_shows.emplace(key, title);
  }
  if (!s.empty_top) return false;  // made null: made again once the empty top level is built (ensure_empties)
  D3D12_GPU_VIRTUAL_ADDRESS va = s.empty_top->va;
  // AMERICAS_RT_VIEWS=empty (diagnosis): every view shows the empty top level, the structures
  // still built, so the title's rays find nothing (tells the picture's faults that come from what
  // they hit; run 104 built almost none, run 105 on all of them).
  static const bool empty_only = [] {
    char v[8] = {};
    const bool on = GetEnvironmentVariableA("AMERICAS_RT_VIEWS", v, sizeof v) && std::strcmp(v, "empty") == 0;
    if (on) logf("ray tracing: AMERICAS_RT_VIEWS=empty: every view of a structure shows the empty top level");
    return on;
  }();
  const auto it = s.structures.find(title);
  if (!empty_only && it != s.structures.end() && it->second.top && it->second.ready && it->second.lease) {
    va = it->second.lease->va;
    g_counts.views_host.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_counts.views_empty.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      std::string why = "nothing built there";
      if (it != s.structures.end()) {
        why = !it->second.top ? "a bottom level there" : !it->second.lease ? "a top level there with no host structure" : "a top level there whose build has not run yet";
      } else if (auto prior = s.structures.upper_bound(title); prior != s.structures.begin()) {
        --prior;
        why += "; the structure before it at 0x" + hex(prior->first) + " (" + (prior->second.top ? "top" : "bottom") + " level, title size " +
               std::to_string(prior->second.title_size) + ")";
      }
      logf("ray tracing: a view of 0x%llx shows the empty top level: %s", static_cast<unsigned long long>(title), why.c_str());
    }
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.Format = DXGI_FORMAT_UNKNOWN;
  v.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.RaytracingAccelerationStructure.Location = va;
  d->CreateShaderResourceView(nullptr, &v, at);
  return true;
}

D3D12_GPU_VIRTUAL_ADDRESS rt_positions_arena() {
  ID3D12Device5* d = dxr_device();
  if (!d) return 0;
  Arena& a = arena();
  std::lock_guard g(a.lock);
  return ensure_arena(a, d) ? a.buffer->GetGPUVirtualAddress() : 0;
}

D3D12_GPU_VIRTUAL_ADDRESS rt_positions_table(uint64_t title) {
  ID3D12Device5* d = dxr_device();
  if (!d) return 0;
  uint64_t offset = kNoPositions;
  {
    State& s = state();
    std::lock_guard g(s.lock);
    begin(s);
    // As rt_structure_view chooses: a top level built there whose build has run, else the empty one.
    const auto it = s.structures.find(title);
    if (it != s.structures.end() && it->second.top && it->second.ready && it->second.lease && it->second.positions) offset = it->second.positions->offset;
  }
  static const bool empty_only = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("AMERICAS_RT_VIEWS", v, sizeof v) && std::strcmp(v, "empty") == 0;
  }();
  Arena& a = arena();
  std::lock_guard g(a.lock);
  if (!ensure_arena(a, d)) return 0;
  return offset == kNoPositions || empty_only ? a.none->GetGPUVirtualAddress() : a.buffer->GetGPUVirtualAddress() + offset;
}

bool rt_remade_waiting() { return state().pending.load(std::memory_order_acquire); }

void rt_slots_not_shown(const std::vector<std::pair<const void*, uint32_t>>& slots) {
  if (slots.empty()) return;
  State& s = state();
  std::lock_guard g(s.lock);
  for (const auto& key : slots) slot_leaves(s, key);
  g_counts.not_shown.fetch_add(slots.size(), std::memory_order_relaxed);
}

std::vector<std::pair<const void*, uint32_t>> rt_take_remade() {
  State& s = state();
  if (!s.pending.load(std::memory_order_acquire)) return {};
  std::lock_guard g(s.lock);
  s.pending = false;
  take_queues(s);
  // The scan makes these slots again before the next submission: lists begun from now on read
  // the new views, and the places the old ones showed go once those begun before are done.
  for (std::shared_ptr<Lease>& lease : s.retire_now) retire(std::move(lease));
  s.retire_now.clear();
  g_counts.remade.fetch_add(s.remade.size(), std::memory_order_relaxed);
  return std::move(s.remade);
}

void rt_title_memory_gone(uint64_t address, uint64_t bytes) {
  if (!g_counts.called.load(std::memory_order_relaxed)) return;
  State& s = state();
  std::lock_guard q(s.queue_lock);
  s.gone.emplace_back(address, bytes);
  s.queued = true;
  s.pending = true;
}

std::string rt_counts() {
  if (!g_counts.called.load(std::memory_order_relaxed)) return {};
  const auto n = [](const std::atomic<uint64_t>& v) { return std::to_string(v.load(std::memory_order_relaxed)); };
  static const double ticks_per_ms = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(f.QuadPart) / 1000.0;
  }();
  const auto ms = [](int kind) {
    return std::to_string(static_cast<uint64_t>(static_cast<double>(g_counts.cpu_ticks[kind].load(std::memory_order_relaxed)) / ticks_per_ms)) + " ms";
  };
  // The calls' buffers waiting in the pool, and those let go idle (cut 2); the idle ones now go.
  uint64_t pooled = 0, pooled_bytes = 0, let_go = 0, let_go_bytes = 0;
  {
    std::vector<std::unique_ptr<Pooled>> idle;  // released after the lock
    Pool& o = pool();
    std::lock_guard g(o.lock);
    idle = take_idle(o);
    for (const Pooled* p : o.free) ++pooled, pooled_bytes += p->size;
    let_go = o.let_go;
    let_go_bytes = o.let_go_bytes;
  }
  uint64_t tops = 0, bottoms = 0, bytes = 0;
  uint32_t missing = 0, unnamed = 0, unbuilt = 0, unbuilt_sources = 0;
  // Places no structure is at that pins still hold: those of the top levels alive, those of the top
  // levels' places waiting for their views (retire_at), and the oldest top level alive's age.
  uint64_t pinned = 0, pinned_bytes = 0, retired = 0, retired_bytes = 0, oldest_ms = 0;
  uint64_t earlier = 0, earlier_bytes = 0;  // structures' earlier places (built, while a later one's build has not been seen run)
  uint64_t slots_showing = 0;
  {
    State& s = state();
    std::lock_guard g(s.lock);
    slots_showing = s.slot_shows.size();
    std::unordered_set<const Lease*> alive, seen;
    for (const auto& [at, st] : s.structures) {
      (st.top ? tops : bottoms) += 1;
      if (st.lease) bytes += st.lease->size, alive.insert(st.lease.get());
    }
    for (const auto& [at, st] : s.structures) {
      if (st.ready_lease && alive.insert(st.ready_lease.get()).second) ++earlier, earlier_bytes += st.ready_lease->size;
    }
    const uint64_t now = GetTickCount64();
    const auto count = [&](const std::shared_ptr<Pins>& p, uint64_t& n, uint64_t& b) {
      if (!p) return;
      for (const std::shared_ptr<Lease>& l : p->leases) {
        if (!alive.count(l.get()) && seen.insert(l.get()).second) ++n, b += l->size;
      }
    };
    for (const auto& [at, st] : s.structures) {
      if (!st.top || !st.lease || !st.lease->pins) continue;
      oldest_ms = std::max(oldest_ms, now - st.lease->pins->built_ms);
      count(st.lease->pins, pinned, pinned_bytes);
    }
    for (const auto& [at, leases] : s.retire_at) {
      for (const std::shared_ptr<Lease>& l : leases) {
        if (seen.insert(l.get()).second) ++retired, retired_bytes += l->size;
        count(l->pins, retired, retired_bytes);
      }
    }
    if (s.stats_mapped) missing = s.stats_mapped[0], unnamed = s.stats_mapped[1], unbuilt = s.stats_mapped[2], unbuilt_sources = s.stats_mapped[3];
  }
  uint64_t slab_count = 0, slab_used = 0, own = 0, own_count = 0;
  {
    Slabs& sl = slabs();
    std::lock_guard g(sl.lock);
    slab_count = sl.slabs.size(), slab_used = sl.used, own = sl.own, own_count = sl.own_count;
  }
  uint64_t positions_used = 0, positions_ranges = 0, positions_mapped = 0;
  {
    Arena& a = arena();
    std::lock_guard g(a.lock);
    positions_used = a.used, positions_ranges = a.ranges, positions_mapped = a.mapped;
  }
  std::string refused;
  for (int k = 0; k < kRefusals; ++k) {
    if (const uint64_t v = g_counts.refused[k].load(std::memory_order_relaxed)) refused += std::string(refused.empty() ? "" : ", ") + kRefusalNames[k] + " " + std::to_string(v);
  }
  return "calls: prebuild " + n(g_counts.prebuilds) + ", build " + n(g_counts.builds) + ", rehydrate " + n(g_counts.rehydrates) + ", copy " +
         n(g_counts.copies) + " (descriptions naming no structure " + n(g_counts.unnamed) + "); built: bottom " + n(g_counts.bottoms) + ", top " + n(g_counts.tops) + " (updates " + n(g_counts.updates) +
         ", updates built whole " + n(g_counts.update_as_build) + " (of another shape " + n(g_counts.update_other_shape) + "), moved " + n(g_counts.moved) + "), compacted " + n(g_counts.compacted) +
         " (at full size " + n(g_counts.compacted_full) + "), cloned " + n(g_counts.cloned) + ", other copies " + n(g_counts.other_copies) +
         "; refused: " + (refused.empty() ? std::string("none") : refused) + "; alive: " + std::to_string(bottoms) + " bottom, " +
         std::to_string(tops) + " top in " + format_bytes(bytes) + " (slabs " + std::to_string(slab_count) + " of " + format_bytes(kSlabBytes) +
         ", " + format_bytes(slab_used) + " used; " + std::to_string(own_count) + " in buffers of their own, " + format_bytes(own) +
         "; earlier places kept until a later one is seen built " + std::to_string(earlier) + " (" + format_bytes(earlier_bytes) + ")" +
         "; places of no structure held by the top levels' pins " + std::to_string(pinned) + " (" + format_bytes(pinned_bytes) + "), by top levels' places waiting for their views " +
         std::to_string(retired) + " (" + format_bytes(retired_bytes) + "), the oldest top level built " + std::to_string(oldest_ms / 1000) + " s ago); ended: placed over " + n(g_counts.ended_over) + ", unmapped " + n(g_counts.ended_unmapped) + "; instances " + n(g_counts.instances) +
         ", naming no host structure " + std::to_string(missing) + ", naming none " + std::to_string(unnamed) +
         ", naming a place whose build had not run (given the earlier one) " + std::to_string(unbuilt) +
         "; updates and copies from a place whose build had not run " + std::to_string(unbuilt_sources) +
         "; barriers between one call's builds over one place " + n(g_counts.ordered) + "; post-build sizes not shown " +
         n(g_counts.posts_unreached) + "; views: of host structures " + n(g_counts.views_host) + ", empty " + n(g_counts.views_empty) +
         ", made again " + n(g_counts.remade) + " (slots found showing no structure any more, let go " + n(g_counts.not_shown) +
         "; slots showing one now " + std::to_string(slots_showing) + "); hit-triangle positions " + format_bytes(positions_used) + " in " + std::to_string(positions_ranges) +
         " ranges (" + format_bytes(positions_mapped) + " mapped); the calls' buffers waiting in the pool " + std::to_string(pooled) + " (" +
         format_bytes(pooled_bytes) + "), let go idle " + std::to_string(let_go) + " (" + format_bytes(let_go_bytes) + "); CPU time in the calls: prebuild " +
         ms(0) + ", build " + ms(1) + ", rehydrate " + ms(2) + ", copy " + ms(3);
}

}  // namespace am::rt::d3d12x

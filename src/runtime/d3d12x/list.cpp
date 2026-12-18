// Command allocators and command lists. Each console command becomes, as the title makes it,
// the host D3D12 call that does the same, in a host command list of the console list's own
// (no recording and replaying): clears, render targets, viewports and the like so far. Draws and
// dispatches wait for their pipelines (shaders compiled ahead of time). Lists also keep what
// they were given (commands.h), which the log sums up per frame.
//
// The console's command list is partly filled by the title's own code, which writes records
// into the list object's fields at fixed offsets. The object therefore reserves a block of
// console-layout fields after its vtable, zeroed: with the record buffer's cursor and end both
// 0, the title's code calls a method for every command.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>

#include "core/tally.h"
#include "core/text.h"
#include "host/dxc_compile.h"
#include "shader/translate.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/d3d12x/cpu_timing.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/host_allocators.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/host_patch.h"
#include "runtime/process.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/d3d12x/ray_tracing.h"
#include "runtime/hle/xmem.h"
#include "runtime/d3d12x/root_signature.h"
#include "runtime/d3d12x/swizzle.h"
#include "runtime/d3d12x/object.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"
#include "runtime/script.h"
#include "runtime/present/host_gpu.h"
#include "runtime/present/removal_watch.h"

namespace am::rt::d3d12x {
namespace {

// ---- allocator ----

// Space a list hands out for data its commands carry (slot 148): title memory from the graphics
// allocator, which the GPU reads as it reads the rest of the title's memory. It lives as long as
// the list's commands do, in the command allocator the list records with: its chunks are handed
// out again from the start when that allocator is reset (the title does so once the GPU is done
// with its lists), not when a list is.
struct ListSpace {
  std::vector<std::pair<uint8_t*, uint64_t>> chunks;
  size_t chunk = 0;
  uint64_t used = 0;
  size_t space_count() const { return chunks.size(); }
};

struct Allocator : Object {
  uint32_t type = 0;
  std::mutex lock;
  ListSpace space;
};

HRESULT WINAPI allocator_reset(Allocator* self) {
  trace(self, 8, "Reset", 0, 0, 0);
  std::lock_guard g(self->lock);
  self->space.chunk = 0;
  self->space.used = 0;
  return S_OK;
}

// Slot 9, SetAllocatorCallbackX(callback, context): the title's own allocator for the memory the
// allocator's lists use. Ours allocate their own (AllocateFromCommandAllocatorX): kept, not called.
void WINAPI allocator_set_callback(Allocator* self, uint64_t callback, uint64_t context) {
  trace(self, 9, "SetAllocatorCallbackX", callback, context, 0);
}

const Kind& allocator_kind() {
  static const Kind k("command allocator", 32, {
      {8, "Reset", reinterpret_cast<void*>(&allocator_reset)},
      {9, "SetAllocatorCallbackX", reinterpret_cast<void*>(&allocator_set_callback)},
  });
  return k;
}

// ---- command list ----

constexpr size_t kConsoleFields = 0x1000;

using Microsoft::WRL::ComPtr;

// A console list's host work up to one of its memory-value waits, or its end. The console runs a
// list up to a wait (Wait32/64BitValueX: a packet its command processor stops at) and stands
// there: the work before it has run, and other queues may be waiting for exactly that work's
// value writes. So a list is cut at each wait into parts, and a queue gives the host GPU each part
// once the wait before it is met: holding the whole list instead deadlocks such a handshake.
struct Part {
  ComPtr<ID3D12GraphicsCommandList> host;  // closed; null: nothing for the host GPU (or given)
  AllocatorLease lease;  // of the allocator its host list recorded from, until submitted or dropped
  uint64_t epoch = 0;
  std::vector<std::string> dispatched;
  CopyBackWrites wrote;  // what it may have written of the copied-back textures (copy_back.h)
  uint32_t from = 0, to = 0;   // its commands [from, to): their copies and value writes go with it
  uint32_t gate = UINT32_MAX;  // the wait before it (a command), none for the first
  uint32_t generation = 0;     // the device its host list was made on (present::gpu_generation)
};

// Occlusion queries (GDK: query types 0 OCCLUSION and 1 BINARY_OCCLUSION, on heaps of types 0
// and 9) are counted on the host GPU in segments, as ref\larp-main's query.rs does: at each title
// BeginQuery or EndQuery the host query counting now is ended and, while title queries are still
// open on the list, another is begun, so one host occlusion query is active at a time however the
// title nests its own. Each segment's count is added to every title query open during it once its
// list has run; the title's ResolveQueryData stores the answers once the resolving list has run.
// Both are query steps (QueryStep) among the list's value writes, so they land on the value
// writer's thread in the GPU's order.
//
// Segments are counted in chunks of host queries with a read-back buffer each, taken by a host
// list as it needs them and held by its allocator (until the GPU is past the list) and by the steps
// that read them (until those land), then given to the next host list.
}  // namespace

struct QuerySegments {
  static constexpr uint32_t kSlots = 256;
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> back;        // the counts, resolved there as the host list closes
  const uint64_t* counts = nullptr;   // `back`, mapped
  uint32_t used = 0;                  // slots begun by the host list holding it
  uint32_t generation = 0;            // the device it was made on
};

struct QueryStep {
  enum Kind : uint8_t {
    kBegun,     // the query queries[0] starts from 0
    kCounted,   // segment `slot` of `segments` is added to every query in `queries`
    kResolved,  // queries [first, first + count) of `answers` stored at `address`, 8 bytes each
  };
  Kind kind = kBegun;
  std::vector<std::pair<std::shared_ptr<QueryAnswers>, uint32_t>> queries;
  std::shared_ptr<QuerySegments> segments;
  uint32_t slot = 0;
  std::shared_ptr<QueryAnswers> answers;
  uint32_t first = 0, count = 0;
  bool binary = false;  // BINARY_OCCLUSION: 1 when any sample passed
  uint64_t address = 0;
};

namespace {

// The host command list of a console list. It opens on the first command after a Reset, keeps
// each resource's state within itself (every resource enters and leaves the list in COMMON, so
// lists can be submitted in any order) and closes with the console list.
// With DRED: one recording's operations by kind, in order (what runs, with its grid or
// arguments), to name the one a lost device stopped at (note_name, name_of). Its own lock: the
// recording's thread adds to it, a device loss reads it. Under one lock for all recordings, every
// draw and dispatch of every recording thread waited on the others' (run 54).
struct RecordingNames {
  std::mutex lock;
  std::vector<std::string> of[5];  // 0 Dispatch, 1 ExecuteIndirect, 2 DispatchMesh, 3 DrawInstanced, 4 DrawIndexedInstanced
};

// The host lists (one a console list) alive now, for host_command_counts.
std::atomic<int64_t> g_host_lists_alive{0};
template <std::atomic<int64_t>* Count>
struct Alive {
  Alive() { Count->fetch_add(1, std::memory_order_relaxed); }
  Alive(const Alive&) : Alive() {}
  Alive& operator=(const Alive&) { return *this; }
  ~Alive() { Count->fetch_sub(1, std::memory_order_relaxed); }
};

// An ExecuteIndirect prepared for its argument copy (prepare_indirect): what the host call takes,
// where its records and count are in title memory, and where the copy puts them (`at` in the
// allocator's argument buffer `to`). Not `ok`: not run (`why` logged; none: nothing to run).
struct IndirectCall {
  bool ok = false;
  const char* why = nullptr;
  D3D12_INDIRECT_ARGUMENT_TYPE host_type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  ID3D12CommandSignature* signature = nullptr;
  uint32_t command = 0;  // its place in the recording
  uint32_t type = 0, stride = 0, kind = 0, max = 0;
  uint64_t source = 0, count_source = 0, records = 0, need = 0, at = 0;
  ID3D12Resource* to = nullptr;
};

struct HostList {
  Alive<&g_host_lists_alive> alive;
  ComPtr<ID3D12GraphicsCommandList> list;
  // The allocator the open recording records from (host_allocators.h), held until its work is
  // submitted or dropped; a part cut at a wait, or a held queue's work, takes it with the host list.
  AllocatorLease lease;
  bool open = false, ready = false;  // recording; closed and waiting to be submitted
  std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> states;
  // The render targets and depth the title bound last (kSetRenderTargets), in the states its draws
  // need: a title barrier moves the list's textures to COMMON (states_to_common), the next draw
  // moves these back (restate_targets).
  std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> target_states;
  // Graphics state for draws: the console root signature and pipeline, each root parameter's
  // argument (an address) or constants.
  static constexpr size_t kParams = 64;
  const void* root_signature = nullptr;
  const void* pipeline = nullptr;
  uint64_t args[kParams] = {};
  std::vector<uint32_t> constants[kParams];
  bool bound = false;  // the translated root signature and heap are set in the host list
  bool mesh_bound = false;  // that root signature is the mesh pipelines' (else the graphics one)
  bool heaps_set = false;  // the shader and sampler heaps are set
  // The console heaps the title's SetDescriptorHeaps bound (CBV/SRV/UAV, sampler): their GPU
  // addresses, which programs that index the heaps directly read from their user SGPRs.
  uint64_t heap_address[2] = {0, 0};
  bool compute_bound = false;  // the translated compute root signature and table are set
  // Native heaps (native_views.h): the host heaps set last (SetDescriptorHeaps), and the title's
  // compute root signature whose host twin is set.
  ID3D12DescriptorHeap* native_heaps[2] = {};
  const void* native_compute_root = nullptr;
  const void* native_graphics_root = nullptr;  // the same for draws
  // Compute state, kept apart from graphics as D3D12 does.
  const void* compute_root_signature = nullptr;
  uint64_t compute_args[kParams] = {};
  std::vector<uint32_t> compute_constants[kParams];
  uint64_t epoch = 0;  // the bindings' drop epoch when it began (bindings_drop_epoch)
  int stats_index = -1;  // AMERICAS_PIPELINE_STATS: its query in the world frame's statistics
  std::string stats_targets;  // and the targets it bound meanwhile
  std::string dred_name;      // with DRED: this recording's debug name (mesh_name)
  std::shared_ptr<RecordingNames> dred_names;  // with DRED: its operations' names (note_name)
  std::string dred_roots;     // with DRED: the root views the last lifted bind set (host address, bytes to its buffer's end)
  std::vector<std::string> dispatched;  // the compute programs it runs (markers), for slow-GPU reports
  // The host textures it moved into a write state (host_use) and those its lifted binds' UAV slots
  // hold (bind_lifted), while any texture is copied back to title memory (copy_back.h): those of
  // them are copied behind its submission.
  CopyBackWrites wrote;
  DXGI_FORMAT targets[8] = {};  // the bound render targets' view formats
  uint32_t target_count = 0;
  // What this host list has been given (D3D12 lists inherit nothing from each other).
  bool has_viewport = false, has_scissor = false, has_topology = false, has_depth = false;
  uint32_t topology = 0;
  DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;  // the bound depth view's format
  bool rect_list = false;  // the console's rect list topology is set
  D3D12_VIEWPORT viewport{};
  // Parts closed at the list's memory-value waits (Part); where the open part's commands begin
  // and the wait before it.
  std::vector<Part> parts;
  uint32_t part_from = 0, gate = UINT32_MAX;
  // The latest commands (index + 1; 0: none) setting what a new host list does not inherit and
  // draws do not set again, replayed at the start of each part after a wait: targets, viewports,
  // scissors, topology, blend factor, stencil reference, index buffer, and each vertex slot's.
  uint32_t last_targets = 0, last_viewports = 0, last_scissors = 0, last_topology = 0, last_blend = 0, last_stencil = 0,
           last_index = 0;
  uint32_t vertex_slots[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
  bool replay = false;  // the open part follows a wait: the state above is given to it first
  // The device its host objects were made on (present::gpu_generation): after a reattach they
  // are let go at the next use (host_renew).
  uint32_t generation = 0;
  // Occlusion queries (QuerySegments): the title's open on this list (their heap's answers and
  // index), this host list's chunks of segments, the slot of the segment counting now in the last
  // chunk (-1: none), and the last command given to the host list (a segment ended as the host
  // list closes is counted there).
  std::vector<std::pair<std::shared_ptr<QueryAnswers>, uint32_t>> queries_open;
  std::vector<std::shared_ptr<QuerySegments>> segments;
  int segment = -1;
  uint32_t last_at = 0;
  // ExecuteIndirect's argument copies, one batch per barrier segment (forward, flush_held): the commands
  // held from the segment's first ExecuteIndirect to its end, then the held calls prepared, their
  // copies made with one barrier after them all, and the calls run in order (next_call).
  std::vector<uint32_t> held;
  std::vector<IndirectCall> calls;
  size_t next_call = 0;
};

struct CommandList : Object {
  uint8_t console[kConsoleFields - sizeof(void*)] = {};  // the console object's fields, as the title sees them
  uint32_t desc[4] = {};
  Object* allocator = nullptr;
  Recording rec;
  // In a traced frame (AMERICAS_TRACE_FRAMES): when the list was reset (QPC), and the time spent
  // in our forwarding of its commands since, for its "recorded" event at Close.
  int64_t reset_at = 0;
  int64_t ours = 0;
  HostList host;
  ListSpace space;  // without an allocator of ours (then reset with the list)
  // Work its queues took while it was still open (executed before Close): filled at Close.
  std::mutex work_lock;  // rec.closed, awaiting, and taking the list's work
  std::vector<std::shared_ptr<ListWork>> awaiting;
};


}  // namespace

// A list's work as a held queue took it (queue.cpp): what the list recorded and its closed host
// list, apart from the list, which the title may Reset and record again before the queue
// submits this (D3D12 and the console let a list be reset once it is executed). A list executed
// before its Close (the console runs such a list asynchronously, backing up its queue) gives
// its work at Close.
// The drop epochs of the host lists held queues keep, recorded and not yet submitted.
std::mutex g_held_epochs_lock;
std::multiset<uint64_t> g_held_epochs;
void hold_epoch(uint64_t e) {
  std::lock_guard g(g_held_epochs_lock);
  g_held_epochs.insert(e);
}
void release_epoch(uint64_t e) {
  std::lock_guard g(g_held_epochs_lock);
  if (auto it = g_held_epochs.find(e); it != g_held_epochs.end()) g_held_epochs.erase(it);
}

struct ListWork {
  CommandList* list = nullptr;      // referenced while the work lives
  std::atomic<bool> closed{false};  // taken: the list was closed
  Recording rec;
  std::vector<Part> parts;   // its host work in order, cut at its memory-value waits; each part's
                             // drop epoch held while it has its host list
  size_t next = 0;           // the next part to submit
  size_t let_go = SIZE_MAX;  // the part whose wait was let go
  bool counted = false;      // in the frame's summary (with its first part)
  ~ListWork() {
    for (size_t i = next; i < parts.size(); ++i) {
      Part& p = parts[i];
      if (!p.host) continue;  // never submitted: its allocator is given back, its host list spare
      release_epoch(p.epoch);
      p.lease.drop();
      give_host_list(std::move(p.host), p.generation);
    }
    if (list) release(list);
  }
};

namespace {


const Kind& list_kind();

// The title's pointers may be bad: a fault leaves the bytes zero.
bool guarded_copy(void* to, const void* from, size_t size) {
  __try {
    std::memcpy(to, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void keep(Recording& r, Command& c, uint64_t pointer, uint64_t size) {
  if (!pointer || !size || size > (1u << 20)) return;
  if (!c.data_size) c.data_at = static_cast<uint32_t>(r.data.size());
  const size_t at = r.data.size();
  r.data.resize(at + size);
  if (!guarded_copy(r.data.data() + at, reinterpret_cast<const void*>(pointer), size)) std::memset(r.data.data() + at, 0, size);
  c.data_size += static_cast<uint32_t>(size);
}

uint64_t count_of(uint64_t n) { return std::min<uint64_t>(n, 4096); }

// The bytes behind a command's pointer arguments.
void capture(Recording& r, Command& c) {
  const uint64_t* a = c.a;
  switch (c.op) {
    case kSetViewports: keep(r, c, a[1], count_of(a[0]) * sizeof(D3D12_VIEWPORT)); break;
    case kSetScissorRects: keep(r, c, a[1], count_of(a[0]) * sizeof(D3D12_RECT)); break;
    case kSetBlendFactor: keep(r, c, a[0], 4 * sizeof(float)); break;
    case kSetDescriptorHeaps: keep(r, c, a[1], count_of(a[0]) * sizeof(void*)); break;
    case kSetComputeRoot32BitConstants:
    case kSetGraphicsRoot32BitConstants: keep(r, c, a[2], count_of(a[1]) * sizeof(uint32_t)); break;
    case kSetIndexBuffer: keep(r, c, a[0], sizeof(D3D12_INDEX_BUFFER_VIEW)); break;
    case kSetVertexBuffers: keep(r, c, a[2], count_of(a[1]) * sizeof(D3D12_VERTEX_BUFFER_VIEW)); break;
    case kSetRenderTargets:  // handles (one when they form a range), then the depth handle
      keep(r, c, a[1], (a[2] & 0xFF ? 1 : count_of(a[0])) * sizeof(uint64_t));
      keep(r, c, a[3], sizeof(uint64_t));
      break;
    case kClearRenderTargetView:
      keep(r, c, a[1], 4 * sizeof(float));
      keep(r, c, a[3], count_of(a[2] & 0xFFFFFFFF) * sizeof(D3D12_RECT));
      break;
    case kClearUavUint:
    case kClearUavFloat:
      keep(r, c, a[3], 4 * sizeof(uint32_t));
      keep(r, c, a[5], count_of(a[4] & 0xFFFFFFFF) * sizeof(D3D12_RECT));
      break;
    case kCopyTextureRegion:
      keep(r, c, a[0], sizeof(D3D12_TEXTURE_COPY_LOCATION));
      keep(r, c, a[4], sizeof(D3D12_TEXTURE_COPY_LOCATION));
      keep(r, c, a[5], sizeof(D3D12_BOX));
      break;
    default: break;
  }
}

// ---- the host list ----

std::string dispatch_name(const std::string& list, uint32_t nth);
std::string indirect_name(const std::string& list, uint32_t nth);
std::string mesh_name(const std::string& list, uint32_t nth);
std::string draw_name(const std::string& list, uint32_t nth);
std::string indexed_draw_name(const std::string& list, uint32_t nth);
void note_name(const std::shared_ptr<RecordingNames>& names, int kind, std::string name);
// With DRED: the recording a host list holds now (its dred_name), so the dispatches of ours
// recorded into it (copies, fills, stand-ins) are named too, and the names after them stay in
// step with DRED's count of the list's dispatches. Returns the recording's names.
std::shared_ptr<RecordingNames> note_list_recording(const ID3D12GraphicsCommandList* list, const std::string& name);

// AMERICAS_PIPELINE_STATS=1 (diagnosis): each host list recorded while the world frame the
// summary describes is recorded counts its GPU work (pipeline statistics: mesh threads and the
// primitives they emit with mesh statistics, vertices, primitives clipped and kept, pixels
// shaded, compute threads), logged once that frame is presented: which stage loses a frame's
// geometry.
struct PipelineStats {
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> back;
  D3D12_QUERY_TYPE type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
  bool mesh = false;
  std::mutex lock;
  uint32_t next = 0;
  std::vector<std::string> names;
  static constexpr uint32_t kQueries = 1024;
};

bool world_frame_recording();

PipelineStats* pipeline_stats() {
  static PipelineStats* const made = []() -> PipelineStats* {
    if (!GetEnvironmentVariableA("AMERICAS_PIPELINE_STATS", nullptr, 0)) return nullptr;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    auto* p = new PipelineStats;
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 o9{};
    p->mesh = SUCCEEDED(gpu->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &o9, sizeof o9)) && o9.MeshShaderPipelineStatsSupported;
    p->type = p->mesh ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    D3D12_QUERY_HEAP_DESC q{};
    q.Type = p->mesh ? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
    q.Count = PipelineStats::kQueries;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = uint64_t{PipelineStats::kQueries} * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu->device->CreateQueryHeap(&q, IID_PPV_ARGS(&p->heap))) ||
        FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p->back)))) {
      logf("gpu: no pipeline statistics");
      return nullptr;
    }
    p->names.resize(PipelineStats::kQueries);
    logf("gpu: pipeline statistics on (%s)", p->mesh ? "with mesh statistics" : "without mesh statistics");
    return p;
  }();
  return present::gpu_generation() == 0 ? made : nullptr;  // diagnosis: the first device only
}

void stats_begin(HostList& h, const std::string& name) {
  h.stats_index = -1;
  h.stats_targets.clear();
  PipelineStats* p = pipeline_stats();
  if (!p || !world_frame_recording()) return;
  std::lock_guard g(p->lock);
  if (p->next >= PipelineStats::kQueries) return;
  h.stats_index = static_cast<int>(p->next++);
  p->names[h.stats_index] = name;
  h.list->BeginQuery(p->heap.Get(), p->type, static_cast<UINT>(h.stats_index));
}

void stats_end(HostList& h) {
  PipelineStats* p = pipeline_stats();
  if (!p || h.stats_index < 0) return;
  const UINT i = static_cast<UINT>(h.stats_index);
  const UINT64 size = p->mesh ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  h.list->EndQuery(p->heap.Get(), p->type, i);
  h.list->ResolveQueryData(p->heap.Get(), p->type, i, 1, p->back.Get(), i * size);
  h.stats_index = -1;
  std::lock_guard g(p->lock);
  p->names[i] += h.stats_targets;
  h.stats_targets.clear();
}

}  // namespace

// AMERICAS_DEBUG_BUFFER=1 (diagnosis): 4 MiB of title memory at the fixed address 0xFF00000000,
// zeroed and opened for the GPU at the first present, for variants of the title's programs that
// write what they computed there (am_store to that address); 64-byte slots, logged when the world
// frame is described (every slot whose first dword is not 0, the first 96).
constexpr uint64_t kDebugBuffer = 0xFF00000000ull, kDebugBytes = uint64_t{4} << 20;
bool debug_buffer_ready() {
  static const bool ready = [] {
    if (!GetEnvironmentVariableA("AMERICAS_DEBUG_BUFFER", nullptr, 0)) return false;
    void* at = VirtualAlloc(reinterpret_cast<void*>(kDebugBuffer), kDebugBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (at != reinterpret_cast<void*>(kDebugBuffer)) {
      logf("gpu: no debug buffer at 0x%llx", static_cast<unsigned long long>(kDebugBuffer));
      return false;
    }
    const bool open = open_gpu_window(kDebugBuffer);
    logf("gpu: debug buffer at 0x%llx (%s)", static_cast<unsigned long long>(kDebugBuffer), open ? "the GPU sees it" : "no GPU window");
    return open;
  }();
  return ready;
}

void report_debug_buffer() {
  if (!debug_buffer_ready()) return;
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu->wait_for(gpu->signal(), 5000)) logf("debug: the GPU has not finished in 5 s: read as it is");
  const auto* w = reinterpret_cast<const uint32_t*>(kDebugBuffer);
  int shown = 0;
  for (uint64_t slot = 0; slot < kDebugBytes / 64 && shown < 96; ++slot) {
    const uint32_t* q = w + slot * 16;
    if (!q[0]) continue;
    ++shown;
    logf("debug: slot %llu: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
         static_cast<unsigned long long>(slot), q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13],
         q[14], q[15]);
    if ((q[0] >> 24) == 0xD1) {
      // A load's address (words 6-7): what the CPU sees there, what the GPU's page mappings show,
      // and whether the page table maps it.
      const uint64_t at = q[6] | (uint64_t{q[7]} << 32);
      uint32_t cpu[2] = {0xBAADF00Du, 0xBAADF00Du}, seen[2] = {0xBAADF00Du, 0xBAADF00Du};
      guarded_copy(cpu, reinterpret_cast<const void*>(at), sizeof cpu);
      uint64_t run = 0;
      if (const void* g = gpu_bytes_at(at, &run)) guarded_copy(seen, g, sizeof seen);
      logf("debug:   0x%llx: CPU %08x %08x, GPU view %08x %08x, page table %s", static_cast<unsigned long long>(at), cpu[0], cpu[1], seen[0], seen[1],
           gpu_sees(at, 8) ? "maps it" : "does not map it");
    }
  }
  logf("debug: %d slots written", shown);
}

// Once the world frame is presented (list.cpp's summary): the GPU waited for, the statistics read.
void report_pipeline_stats() {
  PipelineStats* p = pipeline_stats();
  if (!p) return;
  uint32_t n;
  {
    std::lock_guard g(p->lock);
    n = p->next;
  }
  if (!n) return;
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu->wait_for(gpu->signal(), 5000)) {
    logf("stats: the GPU has not finished the world frame in 5 s: not read");
    return;
  }
  const uint8_t* data = nullptr;
  if (FAILED(p->back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&data))))) return;
  const UINT64 size = p->mesh ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  D3D12_QUERY_DATA_PIPELINE_STATISTICS1 total{};
  for (uint32_t i = 0; i < n; ++i) {
    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 q{};
    std::memcpy(&q, data + i * size, static_cast<size_t>(size));
    total.IAVertices += q.IAVertices, total.VSInvocations += q.VSInvocations, total.CInvocations += q.CInvocations;
    total.CPrimitives += q.CPrimitives, total.PSInvocations += q.PSInvocations, total.CSInvocations += q.CSInvocations;
    total.MSInvocations += q.MSInvocations, total.MSPrimitives += q.MSPrimitives;
    if (!q.MSInvocations && !q.VSInvocations && !q.CInvocations && !q.PSInvocations && !q.CSInvocations) continue;
    logf("stats: list %u (%s): mesh threads %llu prims %llu, vertices %llu, clipper in %llu out %llu, pixels %llu, compute threads %llu", i,
         p->names[i].c_str(), static_cast<unsigned long long>(q.MSInvocations), static_cast<unsigned long long>(q.MSPrimitives),
         static_cast<unsigned long long>(q.VSInvocations), static_cast<unsigned long long>(q.CInvocations),
         static_cast<unsigned long long>(q.CPrimitives), static_cast<unsigned long long>(q.PSInvocations),
         static_cast<unsigned long long>(q.CSInvocations));
  }
  logf("stats: the world frame's %u lists: mesh threads %llu prims %llu, vertices %llu, clipper in %llu out %llu, pixels %llu, compute threads %llu", n,
       static_cast<unsigned long long>(total.MSInvocations), static_cast<unsigned long long>(total.MSPrimitives),
       static_cast<unsigned long long>(total.VSInvocations), static_cast<unsigned long long>(total.CInvocations),
       static_cast<unsigned long long>(total.CPrimitives), static_cast<unsigned long long>(total.PSInvocations),
       static_cast<unsigned long long>(total.CSInvocations));
  p->back->Unmap(0, nullptr);
}

namespace {

// After a reattach (host_gpu.h): what a list made on the lost device is let go: its host list
// (an open recording is dropped, its work lost with the device), closed parts' host lists and
// their allocators' leases (the allocators and free lists, the old device's, are let go as they
// come back).
void host_renew(HostList& h) {
  const uint32_t now = present::gpu_generation();
  if (h.generation == now) return;
  h.generation = now;
  h.open = h.ready = false;
  h.list.Reset();
  h.states.clear();
  h.target_states.clear();
  h.stats_index = -1;
  h.segments.clear();
  h.segment = -1;
  for (Part& part : h.parts) {
    part.host.Reset();
    part.lease.drop();
  }
  h.lease.drop();
}

// Occlusion queries (QuerySegments): what was counted, for the frame's summary.
std::atomic<uint64_t> g_queries_begun{0}, g_query_segments{0}, g_queries_resolved{0}, g_queries_seen{0},
    g_queries_open_most{0};

// The free chunks of host occlusion queries, and their making.
std::mutex g_segments_lock;
std::vector<QuerySegments*> g_segments_free;

std::shared_ptr<QuerySegments> take_segments() {
  const uint32_t generation = present::gpu_generation();
  QuerySegments* s = nullptr;
  {
    std::lock_guard g(g_segments_lock);
    while (!s && !g_segments_free.empty()) {
      QuerySegments* f = g_segments_free.back();
      g_segments_free.pop_back();
      if (f->generation == generation) s = f;
      else delete f;  // made on a device since lost
    }
  }
  if (!s) {
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    auto made = std::make_unique<QuerySegments>();
    made->generation = generation;
    D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_OCCLUSION, QuerySegments::kSlots, 0};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = uint64_t{QuerySegments::kSlots} * sizeof(uint64_t);
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    HRESULT hr = gpu->device->CreateQueryHeap(&q, IID_PPV_ARGS(&made->heap));
    if (SUCCEEDED(hr)) {
      hr = gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&made->back));
    }
    if (SUCCEEDED(hr)) hr = made->back->Map(0, nullptr, &mapped);
    if (FAILED(hr) || !mapped) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        logf("gpu: no host occlusion queries (0x%08lx): the title's occlusion queries are not counted", static_cast<unsigned long>(hr));
      }
      return nullptr;
    }
    made->counts = static_cast<const uint64_t*>(mapped);
    s = made.release();
  }
  s->used = 0;
  return std::shared_ptr<QuerySegments>(s, [](QuerySegments* p) {
    std::lock_guard g(g_segments_lock);
    g_segments_free.push_back(p);
  });
}

// A segment begun on the open host list, while title queries are open on it.
void segment_begin(HostList& h) {
  if (!h.open || h.segment >= 0 || h.queries_open.empty()) return;
  if (h.segments.empty() || h.segments.back()->used == QuerySegments::kSlots) {
    std::shared_ptr<QuerySegments> s = take_segments();
    if (!s) return;
    h.lease->keep.push_back(s);  // the host queries, until the GPU is past the list
    h.segments.push_back(std::move(s));
  }
  QuerySegments& s = *h.segments.back();
  h.segment = static_cast<int>(s.used++);
  h.list->BeginQuery(s.heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, static_cast<UINT>(h.segment));
}

// The segment counting now ended; with a recording, its count goes to the title queries open
// during it, after command `at`.
void segment_end(HostList& h, Recording* rec, uint32_t at) {
  if (h.segment < 0) return;
  const UINT slot = static_cast<UINT>(h.segment);
  h.segment = -1;
  h.list->EndQuery(h.segments.back()->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
  if (!rec) return;
  auto step = std::make_shared<QueryStep>();
  step->kind = QueryStep::kCounted;
  step->queries = h.queries_open;
  step->segments = h.segments.back();
  step->slot = slot;
  rec->queries.emplace_back(at, std::move(step));
  g_query_segments.fetch_add(1, std::memory_order_relaxed);
}

std::atomic<uint64_t> g_host_lists_made{0};

// Called in a GpuUse scope (forward).
ID3D12GraphicsCommandList* host_begin(CommandList* l) {
  HostList& h = l->host;
  if (present::gpu_lost()) return nullptr;  // until the reattach: the host work is skipped
  host_renew(h);
  if (h.open) return h.list.Get();
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return nullptr;
  // One of this thread's allocators for the frame (host_allocators.h); a list closed earlier may
  // be reset onto it while its own last submission still runs.
  AllocatorLease lease = take_host_allocator(gpu);
  if (!lease) return nullptr;
  ID3D12CommandAllocator* a = lease->allocator.Get();
  if (!h.list) h.list = take_host_list(gpu->generation);  // a free one (host_allocators.h), else a new one
  if (!h.list) {
    if (FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&h.list)))) return nullptr;
    g_host_lists_made.fetch_add(1, std::memory_order_relaxed);
  } else if (FAILED(h.list->Reset(a, nullptr))) {
    return nullptr;
  }
  h.lease = std::move(lease);  // the last recording's: submitted, or dropped now (never to run)
  h.open = true;
  h.dispatched.clear();
  h.wrote.clear();
  h.epoch = bindings_drop_epoch();
  native_list_begun(h.list.Get());  // its shadows refreshed anew (native_make_tables)
  if (present::dred_enabled()) {
    // A name of its own for each recording: DRED reports a reset list's address as 0 but keeps
    // its debug name, by which its operations' names are found.
    static std::atomic<uint64_t> recordings{0};
    h.dred_name = "am list " + std::to_string(recordings.fetch_add(1, std::memory_order_relaxed));
    const std::wstring wn(h.dred_name.begin(), h.dred_name.end());
    h.list->SetName(wn.c_str());
    h.dred_names = note_list_recording(h.list.Get(), h.dred_name);
    static std::once_flag once;
    std::call_once(once, [] {
      present::set_dispatch_namer(&dispatch_name);
      present::set_indirect_namer(&indirect_name);
      present::set_mesh_namer(&mesh_name);
      present::set_draw_namers(&draw_name, &indexed_draw_name);
      present::set_reach_namer(&host_root_reach);
      present::set_fault_namer([](uint64_t va) { return native_fault_owner(va) + host_memory_fault_owner(va); });
    });
  }
  h.ready = false;
  h.states.clear();
  h.target_states.clear();
  h.bound = false;
  h.mesh_bound = false;
  h.native_graphics_root = nullptr;
  h.heaps_set = false;
  h.native_heaps[0] = h.native_heaps[1] = nullptr;  // a reset list has no heaps (D3D12 debug layer: 708, 1419)
  h.compute_bound = false, h.native_compute_root = nullptr;
  h.has_viewport = h.has_scissor = h.has_topology = false;
  {
    char name[32];
    std::snprintf(name, sizeof name, "%p", static_cast<void*>(l));
    stats_begin(h, name);
  }
  h.segments.clear();
  h.segment = -1;
  segment_begin(h);  // title queries still open from the part before a wait
  return h.list.Get();
}

// Moves `r` into `state` within the list.
void host_use(HostList& h, ID3D12Resource* r, D3D12_RESOURCE_STATES state) {
  constexpr D3D12_RESOURCE_STATES kWrites = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                                            D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                                            D3D12_RESOURCE_STATE_RESOLVE_DEST;
  if ((state & kWrites) && copy_back_any()) h.wrote.add(r);
  for (auto& [res, s] : h.states) {
    if (res != r) continue;
    if (s != state) {
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s, state};
      h.list->ResourceBarrier(1, &b);
      s = state;
    }
    return;
  }
  if (state != D3D12_RESOURCE_STATE_COMMON) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, state};
    h.list->ResourceBarrier(1, &b);
  }
  h.states.emplace_back(r, state);
}

// Every resource this list moved out of COMMON (targets bound or cleared, the ends of copies) back
// to it: at the list's close, and at each of the title's barriers and pipeline syncs. Lifted
// programs reach textures through the heaps, which the list does not follow: there a texture is in
// COMMON. The title orders a shader's use of a target it drew or cleared, or of a copy's
// destination, after a barrier; D3D12 makes those writes visible to it only by a transition (on
// AMD: the colour and depth caches flushed, a fast clear resolved, compression undone), which the
// barrier's UAV flush is not. Without one, a compute read a texture still in RENDER_TARGET after
// its clear (run 263, frame 1604: 14 lists so).
void states_to_common(HostList& h) {
  std::vector<D3D12_RESOURCE_BARRIER> back;
  for (auto& [r, s] : h.states) {
    if (s == D3D12_RESOURCE_STATE_COMMON) continue;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s, D3D12_RESOURCE_STATE_COMMON};
    back.push_back(b);
    s = D3D12_RESOURCE_STATE_COMMON;
  }
  if (!back.empty()) h.list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
}

// Before a draw: the bound targets in the states it needs (a barrier since moved them to COMMON).
void restate_targets(HostList& h) {
  for (const auto& [r, s] : h.target_states) host_use(h, r, s);
}

void host_close_now(HostList& h);
uint64_t cpu_ticks();
bool cpu_timing_on();
void cpu_timing_add(size_t slot, uint64_t ticks);
void host_close(HostList& h) {
  const uint64_t t0 = cpu_timing_on() ? cpu_ticks() : 0;
  host_close_now(h);
  if (t0) cpu_timing_add(kMaxSlots, cpu_ticks() - t0);
}
void host_close_now(HostList& h) {
  if (!h.open) return;
  present::GpuUse use;
  if (!use.ok() || h.generation != present::gpu_generation()) {
    // The device was lost since it opened: the recording goes with it (its resources may be
    // gone: no barriers back).
    h.open = h.ready = false;
    h.states.clear();
    h.stats_index = -1;
    h.segments.clear();
    h.segment = -1;
    h.lease.drop();
    return;
  }
  states_to_common(h);
  h.states.clear();
  h.target_states.clear();
  stats_end(h);
  segment_end(h, nullptr, 0);  // counted already where the list's commands end (queries_pause)
  for (const std::shared_ptr<QuerySegments>& s : h.segments) {
    if (s->used) h.list->ResolveQueryData(s->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, s->used, s->back.Get(), 0);
  }
  h.segments.clear();
  const HRESULT hr = h.list->Close();
  const bool ok = SUCCEEDED(hr);
  h.open = false;
  h.ready = ok;
  if (ok) h.lease.closed();
  else h.lease.drop();
  // A list the host refuses is dropped whole, its draws with it: say so.
  static std::atomic<uint64_t> closed{0}, refused{0};
  ++closed;
  if (!ok && refused.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("gpu: the host refused a command list at Close (0x%08lx); %llu of %llu so far", static_cast<unsigned long>(hr),
         static_cast<unsigned long long>(refused.load()), static_cast<unsigned long long>(closed.load()));
  }
}

// A console render-target (or depth) descriptor as a host view, the texture moved into `state`.
D3D12_CPU_DESCRIPTOR_HANDLE host_view(HostList& h, uint64_t descriptor, bool depth) {
  ViewInfo v;
  if (!read_view(descriptor, v) || v.kind != (depth ? 5 : 4)) return {};
  ID3D12Resource* t = host_texture(reinterpret_cast<const void*>(v.resource));
  if (!t) return {};
  const D3D12_CPU_DESCRIPTOR_HANDLE view =
      depth ? host_dsv(t, v.format, v.mip, v.first_slice, v.slices) : host_rtv(t, v.format, v.mip, v.first_slice, v.slices);
  if (view.ptr) host_use(h, t, depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET);
  return view;
}

const uint8_t* data_of(const Recording& r, const Command& c) { return c.data_size ? r.data.data() + c.data_at : nullptr; }

// Root arguments and pipelines are state the draws read; they need no host list yet.
bool track(HostList& h, const Recording& r, const Command& c) {
  const size_t index = static_cast<size_t>(c.a[0]);
  switch (c.op) {
    // A root signature set again keeps the root arguments bound for it (D3D12: only a different
    // one makes them stale). The structure builder sets its compute root signature again between
    // dispatches without setting its constants again: cleared, its copy program's step read 0 and
    // spun to its loop guard (a probe of 128f80d5 in the lab, 2026-12-04: the step 0 in 53 % of its
    // threads, 16 s of a frame's GPU time).
    case kSetGraphicsRootSignature:
      if (h.root_signature == reinterpret_cast<const void*>(c.a[0])) return true;
      h.root_signature = reinterpret_cast<const void*>(c.a[0]);
      for (auto& v : h.constants) v.clear();
      std::fill(std::begin(h.args), std::end(h.args), 0);
      return true;
    case kSetPipelineState: h.pipeline = reinterpret_cast<const void*>(c.a[0]); return true;
    case kSetGraphicsRootDescriptorTable:
    case kSetGraphicsRootCbv:
    case kSetGraphicsRootSrv:
    case kSetGraphicsRootUav:
      if (index < HostList::kParams) h.args[index] = c.a[1];
      return true;
    case kSetGraphicsRoot32BitConstant:
      if (index < HostList::kParams) {
        auto& v = h.constants[index];
        const size_t at = static_cast<size_t>(c.a[2] & 0xFFFF);
        if (v.size() <= at) v.resize(at + 1, 0);
        v[at] = static_cast<uint32_t>(c.a[1]);
      }
      return true;
    case kSetGraphicsRoot32BitConstants:
      if (index < HostList::kParams && c.data_size) {
        auto& v = h.constants[index];
        const size_t n = c.data_size / 4, at = static_cast<size_t>(c.a[3] & 0xFFFF);
        if (v.size() < at + n) v.resize(at + n, 0);
        std::memcpy(v.data() + at, r.data.data() + c.data_at, n * 4);
      }
      return true;
    case kSetComputeRootSignature:
      if (h.compute_root_signature == reinterpret_cast<const void*>(c.a[0])) return true;
      h.compute_root_signature = reinterpret_cast<const void*>(c.a[0]);
      for (auto& v : h.compute_constants) v.clear();
      std::fill(std::begin(h.compute_args), std::end(h.compute_args), 0);
      return true;
    case kSetComputeRootDescriptorTable:
    case kSetComputeRootCbv:
    case kSetComputeRootSrv:
    case kSetComputeRootUav:
      if (index < HostList::kParams) h.compute_args[index] = c.a[1];
      if (c.op != kSetComputeRootDescriptorTable) {
        // (Diagnosis) A root view into a depth texture's memory: its planes read or written as
        // plain memory.
        uint64_t base = 0;
        if (const void* g = gpu_texture_covering(c.a[1], &base)) {
          D3D12_RESOURCE_DESC rd{};
          static std::atomic<int> told{0};
          if (resource_memory(g, &rd, nullptr) && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
              told.fetch_add(1, std::memory_order_relaxed) < 32) {
            logf("gpu: a compute root %s (parameter %zu) into depth texture #%04llx (%llux%u format %u) +0x%llx; pipeline %s",
                 c.op == kSetComputeRootUav ? "UAV" : c.op == kSetComputeRootSrv ? "SRV" : "CBV", index,
                 static_cast<unsigned long long>((reinterpret_cast<uint64_t>(g) >> 4) & 0xFFFF), static_cast<unsigned long long>(rd.Width),
                 rd.Height, rd.Format, static_cast<unsigned long long>(c.a[1] - base), describe_pipeline(h.pipeline).substr(0, 80).c_str());
          }
        }
      }
      return true;
    case kSetComputeRoot32BitConstant:
      if (index < HostList::kParams) {
        auto& v = h.compute_constants[index];
        const size_t at = static_cast<size_t>(c.a[2] & 0xFFFF);
        if (v.size() <= at) v.resize(at + 1, 0);
        v[at] = static_cast<uint32_t>(c.a[1]);
      }
      return true;
    case kSetComputeRoot32BitConstants:
      if (index < HostList::kParams && c.data_size) {
        auto& v = h.compute_constants[index];
        const size_t n = c.data_size / 4, at = static_cast<size_t>(c.a[3] & 0xFFFF);
        if (v.size() < at + n) v.resize(at + n, 0);
        std::memcpy(v.data() + at, r.data.data() + c.data_at, n * 4);
      }
      return true;
    default: return false;
  }
}

// Statistics every recording thread adds to (Tally: a cell per processor, not one shared line).
Tally g_draws_run, g_draws_skipped, g_dispatches_run, g_dispatches_skipped;
// Draws and dispatches this thread recorded: an indirect call ran its work when it moved.
thread_local uint64_t t_work_run = 0;

}  // namespace

std::string host_command_counts() {
  return "host command lists made " + std::to_string(g_host_lists_made.load(std::memory_order_relaxed)) + ", console lists alive " +
         std::to_string(g_host_lists_alive.load(std::memory_order_relaxed)) + "; " + host_allocator_counts();
}

// Work not done, by reason (note_skip): logged with each frame summary, so a run says what it
// skipped and how often (what to fix next).
std::mutex g_skips_lock;
std::map<std::string, uint64_t> g_skips;

void note_skip(const char* what) {
  std::lock_guard g(g_skips_lock);
  ++g_skips[what];
}

std::string skip_counts() {
  std::lock_guard g(g_skips_lock);
  std::vector<std::pair<uint64_t, std::string>> by_count;
  for (const auto& [what, n] : g_skips) by_count.emplace_back(n, what);
  std::sort(by_count.rbegin(), by_count.rend());
  std::string text;
  for (const auto& [n, what] : by_count) text += (text.empty() ? "" : "; ") + what + " " + std::to_string(n);
  return text.empty() ? "none" : text;
}

namespace {
constexpr uint64_t kRectListTopology = 17;

void note_unreachable_buffer() {
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a vertex or index buffer outside GPU-reachable title memory (bound null)");
}

// Once a list: the shader and sampler heaps. Returns the binding table's address (0: none, so
// nothing can run). The page table's and the bindings' upkeep is not in the title's lists but
// ahead of each submission (upkeep_for_submission): lists run in the order they are submitted,
// not recorded, and a list recorded earlier must not put older tables back.
D3D12_GPU_VIRTUAL_ADDRESS set_heaps(HostList& h, ID3D12GraphicsCommandList* list) {
  if (!h.heaps_set) {
    ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
    if (!heaps[0] || !heaps[1]) return 0;
    list->SetDescriptorHeaps(2, heaps);
    h.heaps_set = true;
    h.native_heaps[0] = h.native_heaps[1] = nullptr;
  }
  return bindings_table();
}

// A dispatch or draw of lifted programs (native_views.h), bound as a PC title binds:
// the host heaps behind the title's, the title's root signature `root_object` made on the host,
// its arguments (a table's handle at the same slot of the host heap, a root view's title address
// as the host's, constants as given). Returns false when it cannot be bound (counted, skipped).
bool bind_lifted(HostList& h, ID3D12GraphicsCommandList* list, const RootSignatureDesc& title_rs, const void* root_object,
                 ID3D12PipelineState* pso, bool compute) {
  // The pipeline's own host root signature (its programs' registers at the title's slots:
  // lifted_pipeline_root), else the title's made on the host.
  const LiftedRoot* lifted = pipeline_root(pso);
  ID3D12RootSignature* root = lifted ? lifted->root : host_root_signature(root_object);
  const RootSignatureDesc& rs = lifted ? lifted->desc : title_rs;
  if (!root) {
    note_skip(compute ? "lifted dispatch: the host takes no root signature like the title's" : "lifted draw: the host takes no root signature like the title's");
    return false;
  }
  const uint64_t* args = compute ? h.compute_args : h.args;
  const std::vector<uint32_t>* constants = compute ? h.compute_constants : h.constants;
  uint64_t timed = cpu_timing_start();
  native_make_tables(rs, args, std::min<size_t>(HostList::kParams, title_rs.parameters.size()), list, &h.lease->keep,
                     copy_back_any() ? &h.wrote : nullptr);
  cpu_timing_stop(kCpuTables, timed);
  timed = cpu_timing_start();
  ID3D12DescriptorHeap* heaps[2] = {};
  const uint32_t count = native_heaps_for(h.heap_address, heaps);
  // Tables and directly indexed heaps need the host heaps behind the title's set on the list
  // (D3D12: before the root signature): without them nothing it reads can be bound.
  bool tables = (rs.flags & (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED)) != 0;
  for (const RootParameter& p : rs.parameters) tables = tables || p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  if (tables && !count) {
    note_skip(compute ? "lifted dispatch: the title set no heaps the host has" : "lifted draw: the title set no heaps the host has");
    return false;
  }
  if (rs.flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) {
    bool sampler_heap = false;
    for (uint32_t k = 0; k < count; ++k) sampler_heap = sampler_heap || heaps[k]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    if (!sampler_heap) {
      note_skip(compute ? "lifted dispatch: its sampler heap is indexed, the title set none" : "lifted draw: its sampler heap is indexed, the title set none");
      return false;
    }
  }
  if (count && (heaps[0] != h.native_heaps[0] || (count > 1 ? heaps[1] : nullptr) != h.native_heaps[1])) {
    list->SetDescriptorHeaps(count, heaps);
    h.native_heaps[0] = heaps[0];
    h.native_heaps[1] = count > 1 ? heaps[1] : nullptr;
    h.heaps_set = false;  // the translated programs' heaps are set again at their next use
  }
  if (compute && (h.native_compute_root != root || h.compute_bound)) {
    list->SetComputeRootSignature(root);
    h.native_compute_root = root;
    h.compute_bound = false;  // the translated root signature is set again at its next dispatch
  }
  if (!compute && (h.native_graphics_root != root || h.bound)) {
    list->SetGraphicsRootSignature(root);
    h.native_graphics_root = root;
    h.bound = h.mesh_bound = false;  // the translated root signature is set again at its next draw
  }
  // The title's arguments at its slots (a merged root signature keeps the title's slots and types).
  std::string roots;
  for (size_t k = 0; k < rs.parameters.size() && k < title_rs.parameters.size() && k < HostList::kParams; ++k) {
    const RootParameter& p = rs.parameters[k];
    const UINT slot = static_cast<UINT>(k);
    switch (p.type) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        const D3D12_GPU_DESCRIPTOR_HANDLE g = native_gpu_handle(args[k]);
        if (!g.ptr) {
          note_skip(compute ? "lifted dispatch: a table outside the host heaps" : "lifted draw: a table outside the host heaps");
          return false;
        }
        if (compute) list->SetComputeRootDescriptorTable(slot, g);
        else list->SetGraphicsRootDescriptorTable(slot, g);
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        if (!p.constants) break;
        // The title's values, zeros past those it set: from its own array when it set them all (a
        // copy into a vector each draw was a heap block a draw).
        const std::vector<uint32_t>& set = constants[k];
        const uint32_t* values = set.data();
        uint32_t padded[64];  // (a root signature holds 64 words in all)
        if (set.size() < p.constants) {
          std::memset(padded, 0, sizeof padded);
          std::memcpy(padded, set.data(), set.size() * sizeof(uint32_t));
          values = padded;
        }
        if (compute) list->SetComputeRoot32BitConstants(slot, p.constants, values, 0);
        else list->SetGraphicsRoot32BitConstants(slot, p.constants, values, 0);
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_CBV:
      case D3D12_ROOT_PARAMETER_TYPE_SRV:
      case D3D12_ROOT_PARAMETER_TYPE_UAV: {
        const uint64_t at = args[k];
        const D3D12_GPU_VIRTUAL_ADDRESS va = at ? host_root_address(at) : 0;
        if (!va) {
          note_skip(compute ? "lifted dispatch: a root view the host cannot reach" : "lifted draw: a root view the host cannot reach");
          return false;
        }
        if (present::dred_enabled()) {
          // A root view has no size (D3D12 checks no bounds): how far its buffer reaches, to set
          // against a page fault's address.
          ID3D12Resource* buffer = nullptr;
          uint64_t offset = 0;
          const uint64_t left = host_root_buffer_at(at, &buffer, &offset) && buffer ? buffer->GetDesc().Width - offset : 0;
          char text[160];
          std::snprintf(text, sizeof text, " r%zu %s 0x%llx (title 0x%llx, %llu B left)", k,
                        p.type == D3D12_ROOT_PARAMETER_TYPE_CBV ? "cbv" : p.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "srv" : "uav",
                        static_cast<unsigned long long>(va), static_cast<unsigned long long>(at), static_cast<unsigned long long>(left));
          roots += text;
        }
        if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
          if (va % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) note_skip(compute ? "lifted dispatch: a root constant buffer off 256 bytes (bound as it is)" : "lifted draw: a root constant buffer off 256 bytes (bound as it is)");
          if (compute) list->SetComputeRootConstantBufferView(slot, va);
          else list->SetGraphicsRootConstantBufferView(slot, va);
        } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
          if (compute) list->SetComputeRootShaderResourceView(slot, va);
          else list->SetGraphicsRootShaderResourceView(slot, va);
        } else {
          if (compute) list->SetComputeRootUnorderedAccessView(slot, va);
          else list->SetGraphicsRootUnorderedAccessView(slot, va);
        }
        break;
      }
      default:
        break;
    }
  }
  // Hit-triangle positions (mark_ranges): root SRVs of ours after the title's slots. An
  // instance table is the one of the top level the program's structure slot shows: the structure
  // the title's descriptor in that slot names (native_structure_at), as its slot was made.
  for (size_t k = title_rs.parameters.size(); k < rs.parameters.size(); ++k) {
    const RootParameter& p = rs.parameters[k];
    if (!p.positions) continue;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    if (p.positions == kPositionsArena) {
      va = rt_positions_arena();
    } else {
      uint64_t title = 0;
      for (size_t q = 0; q < title_rs.parameters.size() && q < HostList::kParams && !title; ++q) {
        if (rs.parameters[q].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        for (const RootRange& r : rs.parameters[q].ranges) {
          if (r.structure && r.space == p.structure_space && r.base_register == p.structure_register) {
            title = native_structure_at(args[q], r.table_offset);
            break;
          }
        }
      }
      va = rt_positions_table(title);  // (no structure named: the empty top level's table)
    }
    if (!va) {
      note_skip(compute ? "lifted dispatch: no hit-triangle positions on the host" : "lifted draw: no hit-triangle positions on the host");
      return false;
    }
    if (compute) list->SetComputeRootShaderResourceView(static_cast<UINT>(k), va);
    else list->SetGraphicsRootShaderResourceView(static_cast<UINT>(k), va);
  }
  h.dred_roots = std::move(roots);
  cpu_timing_stop(kCpuBindRest, timed);
  return true;
}

// With DRED: each recording's names (RecordingNames) by its debug name (HostList::dred_name; DRED
// reports a reset list's address as 0 but keeps its name). The latest 4096 recordings are kept.
std::mutex g_dispatch_names_lock;
std::map<std::string, std::shared_ptr<RecordingNames>> g_recording_names;
std::deque<std::string> g_recording_order;
std::unordered_map<const ID3D12GraphicsCommandList*, std::shared_ptr<RecordingNames>> g_list_recordings;  // under g_dispatch_names_lock

void note_name(const std::shared_ptr<RecordingNames>& names, int kind, std::string name) {
  if (!names) return;
  std::lock_guard g(names->lock);
  if (names->of[kind].size() < 16384) names->of[kind].push_back(std::move(name));
}

std::shared_ptr<RecordingNames> note_list_recording(const ID3D12GraphicsCommandList* list, const std::string& name) {
  auto names = std::make_shared<RecordingNames>();
  std::lock_guard g(g_dispatch_names_lock);
  g_recording_names[name] = names;
  g_recording_order.push_back(name);
  if (g_recording_order.size() > 4096) {
    g_recording_names.erase(g_recording_order.front());
    g_recording_order.pop_front();
  }
  g_list_recordings[list] = names;
  return names;
}

}  // namespace

void note_helper_dispatch(const ID3D12GraphicsCommandList* list, const char* format, ...) {
  if (!present::dred_enabled()) return;
  std::shared_ptr<RecordingNames> recording;
  {
    std::lock_guard g(g_dispatch_names_lock);
    const auto it = g_list_recordings.find(list);
    if (it == g_list_recordings.end()) return;
    recording = it->second;
  }
  char text[192];
  va_list args;
  va_start(args, format);
  std::vsnprintf(text, sizeof text, format, args);
  va_end(args);
  note_name(recording, 0, std::string("ours: ") + text);
}

namespace {

std::string name_of(const std::string& list, int kind, uint32_t nth) {
  std::shared_ptr<RecordingNames> names;
  {
    std::lock_guard g(g_dispatch_names_lock);
    const auto it = g_recording_names.find(list);
    if (it == g_recording_names.end()) return {};
    names = it->second;
  }
  std::lock_guard g(names->lock);
  return nth >= names->of[kind].size() ? std::string() : names->of[kind][nth];
}

std::string dispatch_name(const std::string& list, uint32_t nth) {
  const std::string n = name_of(list, 0, nth);
  return n.empty() || n.rfind("ours: ", 0) == 0 ? n : "program " + n;
}
std::string indirect_name(const std::string& list, uint32_t nth) { return name_of(list, 1, nth); }
std::string mesh_name(const std::string& list, uint32_t nth) { return name_of(list, 2, nth); }
std::string draw_name(const std::string& list, uint32_t nth) { return name_of(list, 3, nth); }
std::string indexed_draw_name(const std::string& list, uint32_t nth) { return name_of(list, 4, nth); }

// ExecuteIndirect on the host: the host signature and the arguments copied for it.
struct Indirect {
  ID3D12CommandSignature* signature = nullptr;
  UINT max = 0;
  ID3D12Resource* arguments = nullptr;
  uint64_t offset = 0;
  ID3D12Resource* count = nullptr;
  uint64_t count_offset = 0;
  std::string name;  // what it runs, for DRED's breadcrumbs (record_indirect)
};

// An indirect's ExecuteIndirect, named for DRED as it is recorded. (Named where execute_indirect
// was asked for it, one whose draw or dispatch was then not recorded (its pipeline not made) left
// its name behind, and every later ExecuteIndirect of its list took the name before its own: run
// 30's loss named a dispatch of no groups, of a program not lifted.)
void record_indirect(HostList& h, ID3D12GraphicsCommandList* list, const Indirect* indirect) {
  if (present::dred_enabled()) note_name(h.dred_names, 1, indirect->name);
  list->ExecuteIndirect(indirect->signature, indirect->max, indirect->arguments, indirect->offset, indirect->count, indirect->count_offset);
}

// The title's barriers (Barrier, ResourceBarrier, the pipeline syncs) order our work, as the
// console's: there dispatches run back to back and overlap unless the title asks for a barrier
// (SDK D3D12_RESOURCE_UAV_BARRIER). AMERICAS_DISPATCH_BARRIERS=1 (read again after each of the
// lab's `set`s, lab_switches_changed) puts a barrier on every shader write after each dispatch, as
// before 2026-12-03. Read at every dispatch, the environment's lock was taken by every recording
// thread (run cpu-sample).
std::atomic<uint64_t> g_lab_switches{1};
bool barrier_after_each_dispatch() {
  static std::atomic<uint64_t> read_at{0};
  static std::atomic<bool> on{false};
  const uint64_t now = g_lab_switches.load(std::memory_order_acquire);
  if (read_at.load(std::memory_order_acquire) != now) {
    char v[4] = {};
    on.store(GetEnvironmentVariableA("AMERICAS_DISPATCH_BARRIERS", v, sizeof v) == 1 && v[0] == '1', std::memory_order_relaxed);
    read_at.store(now, std::memory_order_release);
  }
  return on.load(std::memory_order_relaxed);
}

bool op_left_out(const void* pipeline, const char* kind);  // the frame lab's "upto" (below)

// A lifted program's dispatch (bind_lifted): its groups as the translated dispatch counts them
// (DispatchX counted in threads: the groups that hold them). An indirect one: its arguments copied
// by execute_indirect, run with a signature of the one argument (the title's signatures hold one:
// no root arguments change in them).
void describe_if_asked(HostList& h, ID3D12PipelineState* pso, const RootSignatureDesc& title_rs, const Command& c, bool compute = false);

// The bound compute program among those the list runs (its submissions' programs: the reports of
// lists still running and of a loss name them, note_submitted).
void note_dispatched(HostList& h) {
  if (h.dispatched.size() >= 64) return;
  std::string m = compute_marker_of(h.pipeline);
  if (std::find(h.dispatched.begin(), h.dispatched.end(), m) == h.dispatched.end()) h.dispatched.push_back(std::move(m));
}

void lifted_dispatch(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, ID3D12PipelineState* pso, const RootSignatureDesc& rs,
                     const void* root_object, const Indirect* indirect) {
  if (indirect) {
    if (op_left_out(h.pipeline, "indirect dispatch")) return;
    if (!bind_lifted(h, list, rs, root_object, pso, true)) {
      ++g_dispatches_skipped;
      return;
    }
    describe_if_asked(h, pso, rs, c, true);  // AMERICAS_DESCRIBE_DRAWS
    note_dispatched(h);
    list->SetPipelineState(pso);
    const int64_t timed = timing_begin(list, [&] { return "lifted CS " + compute_marker_of(h.pipeline).substr(0, 16) + " (indirect)"; });
    record_indirect(h, list, indirect);
    if (barrier_after_each_dispatch()) {
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      list->ResourceBarrier(1, &b);
    }
    timing_end(list, timed);
    ++g_dispatches_run, ++t_work_run;
    return;
  }
  uint64_t gx = static_cast<uint32_t>(c.a[0]), gy = static_cast<uint32_t>(c.a[1]), gz = static_cast<uint32_t>(c.a[2]);
  if (c.op == 80 && (c.a[3] & 0x20)) {
    uint32_t size[3];
    if (!compute_group_size(h.pipeline, size)) {
      ++g_dispatches_skipped;
      note_skip("lifted dispatch: counted in threads, group size not known");
      return;
    }
    gx = (gx + size[0] - 1) / size[0];
    gy = (gy + size[1] - 1) / size[1];
    gz = (gz + size[2] - 1) / size[2];
  }
  if (gx > 65535 || gy > 65535 || gz > 65535) {
    ++g_dispatches_skipped;
    note_skip("lifted dispatch: over 65,535 groups a dimension");
    return;
  }
  if (gx == 0 || gy == 0 || gz == 0) return;
  if (op_left_out(h.pipeline, "dispatch")) return;
  if (!bind_lifted(h, list, rs, root_object, pso, true)) {
    ++g_dispatches_skipped;
    return;
  }
  describe_if_asked(h, pso, rs, c, true);  // AMERICAS_DESCRIBE_DRAWS
  note_dispatched(h);
  if (present::dred_enabled()) {
    note_name(h.dred_names, 0, "lifted " + compute_marker_of(h.pipeline).substr(0, 16) + " " + std::to_string(gx) + "x" + std::to_string(gy) +
                                 "x" + std::to_string(gz) + h.dred_roots);
  }
  list->SetPipelineState(pso);
  const int64_t timed = timing_begin(list, [&] { return "lifted CS " + compute_marker_of(h.pipeline).substr(0, 16); });
  list->Dispatch(static_cast<UINT>(gx), static_cast<UINT>(gy), static_cast<UINT>(gz));
  if (barrier_after_each_dispatch()) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &b);
  }
  timing_end(list, timed);
  ++g_dispatches_run, ++t_work_run;
}

void dispatch(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, const Indirect* indirect = nullptr) {
  // AMERICAS_NO_COMPUTE=1 skips dispatches (to tell compute's part in a picture apart).
  static const bool no_compute = GetEnvironmentVariableA("AMERICAS_NO_COMPUTE", nullptr, 0) != 0;
  if (no_compute) {
    ++g_dispatches_skipped;
    note_skip("dispatch: AMERICAS_NO_COMPUTE");
    return;
  }
  // AMERICAS_SKIP_PROGRAMS=<marker prefix>,... (diagnosis): dispatches of those programs are
  // skipped (to tell whether one is what a lost device stopped at). Read again at most twice a
  // second, so the frame lab's `set AMERICAS_SKIP_PROGRAMS=` runs them again in its replays (a run
  // that hangs at one gets to its frame with it skipped, then the lab tries it).
  static std::mutex skip_lock;
  static std::vector<std::string> skip_list;
  static uint64_t skip_read = 0;
  std::vector<std::string> skip_programs;
  {
    std::lock_guard g(skip_lock);
    const uint64_t now = GetTickCount64();
    if (!skip_read || now - skip_read >= 500) {
      skip_read = now;
      skip_list.clear();
      char text[1024] = {};
      if (GetEnvironmentVariableA("AMERICAS_SKIP_PROGRAMS", text, sizeof text)) {
        for (const char* p = text; *p;) {
          // `,` or `;` between prefixes (run-game.ps1's -Set splits its own list on commas).
          const char* comma = std::strpbrk(p, ",;");
          const std::string one(p, comma ? comma : p + std::strlen(p));
          if (!one.empty()) skip_list.push_back(one);
          if (!comma) break;
          p = comma + 1;
        }
      }
    }
    if (!skip_list.empty()) skip_programs = skip_list;
  }
  if (!skip_programs.empty()) {
    const std::string marker = compute_marker_of(h.pipeline);
    for (const std::string& s : skip_programs) {
      if (marker.compare(0, s.size(), s) != 0) continue;
      ++g_dispatches_skipped;
      note_skip("dispatch: AMERICAS_SKIP_PROGRAMS");
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu: a dispatch of %s skipped (AMERICAS_SKIP_PROGRAMS)", marker.c_str());
      return;
    }
  }
  // AMERICAS_D3D12_GBV=<marker prefix>,...: the list running such a program is validated on the GPU.
  if (!present::gbv_programs().empty() && present::gbv_program_wanted(compute_marker_of(h.pipeline))) {
    present::gbv_validate_list(list);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: GPU-based validation for a list running %s", compute_marker_of(h.pipeline).substr(0, 16).c_str());
    }
  }
  const void* rs_object = nullptr;
  // AMERICAS_PIPELINE_WAIT_MS: how long dispatches of one pipeline wait for it in all (5 s).
  static const uint32_t wait_ms = [] {
    char text[16] = {};
    return GetEnvironmentVariableA("AMERICAS_PIPELINE_WAIT_MS", text, sizeof text) ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10))
                                                                                     : 5000u;
  }();
  const uint64_t looked = cpu_timing_start();
  ID3D12PipelineState* pso = host_compute_pipeline_waiting(h.pipeline, &rs_object, wait_ms);
  const RootSignatureDesc* rs = root_signature_desc(h.compute_root_signature ? h.compute_root_signature : rs_object);
  cpu_timing_stop(kCpuLookups, looked);
  if (!pso || !rs) {
    ++g_dispatches_skipped;
    note_skip(!pso ? "dispatch: no host pipeline (not made yet, or failed)" : "dispatch: no root signature");
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 12) {
      logf("gpu: a dispatch waits: %s (%s)", describe_pipeline(h.pipeline).c_str(),
           !pso ? "no host pipeline yet" : "no root signature");
    }
    return;
  }
  lifted_dispatch(h, list, c, pso, *rs, h.compute_root_signature ? h.compute_root_signature : rs_object, indirect);
}

// ClearUnorderedAccessViewUint / Float (view GPU handle, view CPU handle, resource, values,
// rect count, rects) on a buffer: the view's V# (our encoding, views.cpp) gives the range, and a
// fill program of ours writes the first value into every dword of it through the same binding
// as translated programs, in the list's order. Compute passes start from such clears (list
// heads, counters); left undone, a pass walked stale lists and hung the GPU. Texture views and
// views we cannot read are counted and logged.
std::atomic<uint64_t> g_clears_done{0}, g_clears_skipped{0};

ID3D12PipelineState* fill_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = translated_root_signature();
    if (!gpu || !root) return nullptr;
    const std::string hlsl = shader::runtime_prelude() + R"(
[numthreads(64, 1, 1)]
void am_fill(uint3 id : SV_DispatchThreadID) {
  const uint64_t base = am_u64(am_user[0].x, am_user[0].y);
  const uint count = am_user[0].z, value = am_user[0].w;
  for (uint i = id.x, n = 0u; i < count && n < 1024u; i += 64u * 4096u, ++n) am_store(base + uint64_t(i) * 4u, value);
}
)";
    const host::CompileResult r = host::compile_hlsl(hlsl, "am_fill", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the fill program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* p = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)))) return nullptr;
    return p;
  });
}

// Our helpers' ranges in title memory through the page table, asked tiles for when recorded
// (want_gpu_pages): those that reached lazy-pool pages without one, and the pages (the frame line).
std::atomic<uint64_t> g_untiled_helpers{0}, g_untiled_helper_pages{0};
void want_helper_pages(const char* what, uint64_t address, uint64_t size) {
  const uint64_t untiled = want_gpu_pages(address, size);
  if (!untiled) return;
  g_untiled_helpers.fetch_add(1, std::memory_order_relaxed);
  g_untiled_helper_pages.fetch_add(untiled, std::memory_order_relaxed);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("gpu: %s over 0x%llx + %llu bytes reaches %llu lazy-pool pages without a tile: they get theirs at the next flush, ahead of it", what,
         static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), static_cast<unsigned long long>(untiled));
  }
}

void clear_uav(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, const Recording& r) {
  const auto skip = [](const char* why) {
    ++g_clears_skipped;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 12) logf("gpu: a UAV clear not done: %s", why);
  };
  // The view's descriptor: a V# at the CPU handle (else the GPU handle, the same memory here).
  uint32_t v[4] = {};
  if (!guarded_copy(v, reinterpret_cast<const void*>(c.a[1]), sizeof v) && !guarded_copy(v, reinterpret_cast<const void*>(c.a[0]), sizeof v)) {
    return skip("its descriptor cannot be read");
  }
  const uint32_t type = v[3] >> 30;  // 0 for a buffer descriptor; textures have their type here
  if (type != 0) return skip("a texture view");
  const uint64_t base = v[0] | (uint64_t{v[1] & 0xFFFFu} << 32);
  const uint32_t stride = (v[1] >> 16) & 0x3FFFu;
  const uint64_t bytes = stride ? uint64_t{v[2]} * stride : v[2];
  if (!base || !bytes) return skip("an empty view");
  // The range must lie in the cleared resource's memory, as our records have it (a misread
  // descriptor once made a fill of billions of dwords, the GPU timed out and the display did
  // not come back), and be of a sane size.
  D3D12_RESOURCE_DESC rd{};
  uint64_t raddress = 0;
  if (!resource_memory(reinterpret_cast<const void*>(c.a[2]), &rd, &raddress) || rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
    return skip("not a buffer resource of ours");
  }
  if (base < raddress || base + bytes > raddress + rd.Width) return skip("its view lies outside its resource");
  if (bytes > (uint64_t{256} << 20)) return skip("over 256 MiB");
  uint32_t values[4] = {};
  if (c.data_size >= sizeof values && c.data_at + sizeof values <= r.data.size()) std::memcpy(values, r.data.data() + c.data_at, sizeof values);
  // The Float clear's value is a float's bits already (as the title passes them).
  ID3D12PipelineState* pso = fill_pipeline();
  const D3D12_GPU_VIRTUAL_ADDRESS table = pso ? set_heaps(h, list) : 0;
  if (!pso || !table) return skip("no fill program");
  if (!h.compute_bound) {
    list->SetComputeRootSignature(translated_root_signature());
    list->SetComputeRootUnorderedAccessView(1, table);
    h.compute_bound = true;
  }
  want_helper_pages("a UAV clear", base, bytes);
  const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(bytes / 4, 0xFFFFFFFFu));
  const uint32_t constants[4] = {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32), count, values[0]};
  list->SetPipelineState(pso);
  list->SetComputeRoot32BitConstants(0, 4, constants, 0);
  note_helper_dispatch(list, "UAV clear of 0x%llx, %u dwords", static_cast<unsigned long long>(base), count);
  list->Dispatch(std::min<uint32_t>((count + 63) / 64, 4096), 1, 1);
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  list->ResourceBarrier(1, &b);
  ++g_clears_done;
}

// A draw, when its pipeline has a host pipeline: the translated root signature and heaps, the
// image binding table, each stage's user data, the draw.
// The frame lab's "count <text>" (replay.cpp): in the next replay, each draw of a pipeline whose
// description holds the text gets an occlusion query (samples that passed depth and stencil) and
// a pipeline-statistics query (vertex and pixel shader runs), resolved into a readback buffer and
// logged per draw by report_draw_counts: whether a pass draws pixels at all.
struct DrawCounts {
  static constexpr UINT kMax = 4096;
  std::mutex lock;
  std::string text;
  std::atomic<bool> armed{false};  // also read without the lock: every draw asks (count_begin)
  ComPtr<ID3D12QueryHeap> occlusion, stats;
  ComPtr<ID3D12Resource> back;  // occlusion results (8 bytes each), then the statistics
  std::vector<std::string> names;
};
DrawCounts& draw_counts() {
  static present::OncePerDevice<DrawCounts*> once;  // a reattach: a new one (the old one abandoned)
  return *once.get([] { return new DrawCounts; });
}

// Frame lab "upto <k>" (arm_op_limit): the frame's commands in the order the GPU runs them (its
// lists' parts in the order the frame submitted them, replay_recordings), and of their draws and
// dispatches those past the k-th command left out of the replay; so a target's statistics after
// any prefix of the frame show which operation first wrote what into it (bisected: about 16
// replays for a frame of tens of thousands of commands). A prefix in the order the lists were
// recorded is not one the GPU runs (a list submitted early can be recorded late): its draws ran
// on inputs left out and hung the GPU (runs 175-184).
std::atomic<uint64_t> g_op_limit{UINT64_MAX};
std::mutex g_op_lock;
uint64_t g_ops_seen = 0, g_ops_ran = 0, g_op_commands = 0;  // (under g_op_lock)
uint64_t g_op_last_rank = 0, g_op_next_rank = UINT64_MAX;
std::string g_op_last, g_op_next;
thread_local uint64_t t_op_rank = UINT64_MAX;  // the command being recorded: its place in the GPU's order
// Frame lab "taps" (arm_replay_taps): the copies the next replay makes, by place (under g_op_lock
// while armed; the replay reads them on its own thread).
std::vector<ReplayTap> g_taps;
size_t g_taps_taken = 0;
// After the command at `rank` was translated into `h`: its taps' targets copied as they are now.
// The target goes to COPY_SOURCE in the list's states (the next draw or barrier moves it on); the
// copy, promoted from COMMON, is put back there for the dump's readback.
void take_taps(HostList& h, uint64_t rank) {
  for (const ReplayTap& t : g_taps) {
    if (t.rank != rank || !h.open || !h.list) continue;
    host_use(h, t.from, D3D12_RESOURCE_STATE_COPY_SOURCE);
    h.list->CopyResource(t.to, t.from);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {t.to, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
    h.list->ResourceBarrier(1, &b);
    ++g_taps_taken;
  }
}
// Counts an operation; true when it is past the limit (left out).
bool op_left_out(const void* pipeline, const char* kind) {
  const uint64_t limit = g_op_limit.load(std::memory_order_relaxed);
  if (limit == UINT64_MAX || t_op_rank == UINT64_MAX) return false;
  const uint64_t rank = t_op_rank;
  const bool out = rank > limit;
  std::lock_guard g(g_op_lock);
  ++g_ops_seen;
  g_ops_ran += !out;
  if (!out && rank >= g_op_last_rank) {
    g_op_last_rank = rank;
    g_op_last = std::string(kind) + " " + describe_pipeline(pipeline).substr(0, 160);
  } else if (out && rank < g_op_next_rank) {
    g_op_next_rank = rank;
    g_op_next = std::string(kind) + " " + describe_pipeline(pipeline).substr(0, 160);
  }
  return out;
}

// A counted draw's query index, or -1 (not armed, not matching, or full). `what()`: its name.
// Unarmed (nearly always), no lock and no text: every draw of every recording thread asks.
template <class What>
int count_begin(ID3D12GraphicsCommandList* list, const void* pipeline, What&& what) {
  DrawCounts& d = draw_counts();
  if (!d.armed.load(std::memory_order_acquire)) return -1;
  std::lock_guard g(d.lock);
  if (!d.armed || !d.occlusion || d.names.size() >= DrawCounts::kMax) return -1;
  const std::string name = describe_pipeline(pipeline);
  // Any of the comma-separated texts (the draws of several passes counted in one replay).
  bool named = false;
  for (size_t at = 0; at <= d.text.size() && !named;) {
    const size_t end = std::min(d.text.find(',', at), d.text.size());
    named = end > at && name.find(std::string_view(d.text).substr(at, end - at)) != std::string::npos;
    at = end + 1;
  }
  if (!named) return -1;
  const UINT i = static_cast<UINT>(d.names.size());
  d.names.push_back(what() + " " + name.substr(0, 140));
  list->BeginQuery(d.occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, i);
  list->BeginQuery(d.stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, i);
  return static_cast<int>(i);
}

void count_end(ID3D12GraphicsCommandList* list, int i) {
  if (i < 0) return;
  DrawCounts& d = draw_counts();
  const UINT k = static_cast<UINT>(i);
  list->EndQuery(d.occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, k);
  list->EndQuery(d.stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, k);
  list->ResolveQueryData(d.occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, k, 1, d.back.Get(), uint64_t{k} * 8);
  list->ResolveQueryData(d.stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, k, 1, d.back.Get(),
                         uint64_t{DrawCounts::kMax} * 8 + uint64_t{k} * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
}

// A diagnosis switch of comma-separated texts, read again at most twice a second, so the frame
// lab's `set NAME=...` changes it between replays. Unset (every run but the lab's), a draw pays
// one atomic load.
class SwitchTexts {
 public:
  explicit SwitchTexts(const char* name) : name_(name) {}
  std::vector<std::string> now() {
    const uint64_t tick = GetTickCount64();
    const uint64_t at = read_at_.load(std::memory_order_relaxed);
    if (at && tick - at < 500 && !any_.load(std::memory_order_relaxed)) return {};
    std::lock_guard g(lock_);
    if (!read_at_.load(std::memory_order_relaxed) || tick - read_at_.load(std::memory_order_relaxed) >= 500) {
      texts_.clear();
      char text[1024] = {};
      const DWORD n = GetEnvironmentVariableA(name_, text, sizeof text);
      const std::string all = n && n < sizeof text ? std::string(text, n) : std::string();
      for (size_t from = 0; from < all.size();) {
        size_t end = all.find(',', from);
        if (end == std::string::npos) end = all.size();
        if (end > from) texts_.push_back(all.substr(from, end - from));
        from = end + 1;
      }
      any_.store(!texts_.empty(), std::memory_order_relaxed);
      read_at_.store(tick, std::memory_order_relaxed);
    }
    return texts_;
  }

 private:
  const char* const name_;
  std::mutex lock_;
  std::vector<std::string> texts_;
  std::atomic<uint64_t> read_at_{0};
  std::atomic<bool> any_{false};
};

// AMERICAS_SKIP_DRAWS=<text>,... (diagnosis): draws (mesh and others) of pipelines whose
// description holds one of the texts are skipped (counted). The frame lab's `set
// AMERICAS_SKIP_DRAWS=...` bisects a frame's draws in its replays (the spiky character: which
// pipeline draws it). A text "<text>#<hex>" skips only those of its draws whose root constants
// hold that value: one draw of a pipeline's many, named by the offset its describe logged ("root
// constants p4: ..."), the same draw in every replay.
bool skip_draws_of(const HostList& h) {
  static SwitchTexts texts("AMERICAS_SKIP_DRAWS");
  const std::vector<std::string> now = texts.now();
  if (now.empty()) return false;
  const std::string described = describe_pipeline(h.pipeline);
  for (const std::string& t : now) {
    const size_t hash = t.find('#');
    if (described.find(t.substr(0, hash)) == std::string::npos) continue;
    if (hash == std::string::npos) return true;
    const uint32_t value = static_cast<uint32_t>(std::strtoul(t.c_str() + hash + 1, nullptr, 16));
    for (size_t p = 0; p < HostList::kParams; ++p) {
      for (const uint32_t v : h.constants[p]) {
        if (v == value) return true;
      }
    }
  }
  return false;
}

// AMERICAS_DESCRIBE_DRAWS=<text>,... (diagnosis): the first two draws of lifted pipelines whose
// description holds one of the texts have their tables, the buffers those view and the title's
// heaps written out (native_describe_tables), skipped by AMERICAS_SKIP_DRAWS or not. Lifted
// dispatches too (`compute`: the compute arguments; a compute pipeline's description names its
// program by the words of its marker, as "03ff6bba2f856100"). A text "<text>@<n>" describes the
// n-th and the next instead of the first two (0: the first; a frame's draws of one pipeline, in
// the order recorded). The frame lab's `set AMERICAS_DESCRIBE_DRAWS=...` names them in a frozen
// frame, then `frame` describes them.
void describe_if_asked(HostList& h, ID3D12PipelineState* pso, const RootSignatureDesc& title_rs, const Command& c, bool compute) {
  static SwitchTexts switch_texts("AMERICAS_DESCRIBE_DRAWS");
  const std::vector<std::string> texts = switch_texts.now();
  if (texts.empty()) return;
  // (A compute pipeline's description has no program marker: its own is added, as DRED names it.)
  const std::string d = describe_pipeline(h.pipeline) + (compute ? " program " + compute_marker_of(h.pipeline).substr(0, 16) : std::string());
  for (const std::string& t : texts) {
    const size_t at = t.find('@');
    const int first = at == std::string::npos ? 0 : std::atoi(t.c_str() + at + 1);
    if (d.find(t.substr(0, at)) == std::string::npos) continue;
    static std::mutex lock;
    static std::map<std::string, int> seen;
    int k = 0;
    {
      std::lock_guard g(lock);
      k = seen[t]++;
    }
    const LiftedRoot* lifted = pso ? pipeline_root(pso) : nullptr;
    const RootSignatureDesc& rs = lifted ? lifted->desc : title_rs;
    std::string constants;  // (the root constants: a program's offsets into its tables' buffers)
    const std::vector<uint32_t>* held = compute ? h.compute_constants : h.constants;
    for (size_t p = 0; p < HostList::kParams; ++p) {
      if (held[p].empty()) continue;
      constants += " p" + std::to_string(p) + ":";
      for (const uint32_t v : held[p]) constants += " 0x" + hex(v);
    }
    const uint64_t* args = compute ? h.compute_args : h.args;
    const size_t count = std::min<size_t>(HostList::kParams, title_rs.parameters.size());
    std::vector<DescribedView> views;
    if (k >= first && k < first + 2) {
      logf("native: describing %s %d of %s: (%llu x %llu, from %llu, instance %llu)%s", compute ? "dispatch" : "draw", k, d.substr(0, 300).c_str(),
           static_cast<unsigned long long>(c.a[0] & 0xFFFFFFFF), static_cast<unsigned long long>(c.a[1] & 0xFFFFFFFF),
           static_cast<unsigned long long>(c.a[2] & 0xFFFFFFFF), static_cast<unsigned long long>(c.a[3] & 0xFFFFFFFF),
           lifted ? "" : " (the title's root signature: no lifted one)");
      if (!constants.empty()) logf("native: %s %d of %s: root constants%s", compute ? "dispatch" : "draw", k, t.c_str(), constants.c_str());
      native_describe_tables(rs, args, count, t + "-" + std::to_string(k), &views);
    } else {
      native_describe_tables(rs, args, count, std::string(), &views, false);  // the views only, nothing written
    }
    // Every instance: what the GPU reads where it runs, copied before it (written at a device
    // loss: the draw a hang stopped in is a later instance than the two described).
    native_snapshot_views(h.list.Get(), t, k, views, constants, &h.lease->keep);
    return;
  }
}

void draw(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, const Indirect* indirect = nullptr) {
  if (skip_draws_of(h)) {
    {  // AMERICAS_DESCRIBE_DRAWS: skipped draws are described too
      const void* rs_object = nullptr;
      ID3D12PipelineState* pso = host_pipeline(h.pipeline, &rs_object, h.targets, h.target_count, h.depth_format, h.rect_list);
      if (const RootSignatureDesc* rs = root_signature_desc(h.root_signature ? h.root_signature : rs_object)) describe_if_asked(h, pso, *rs, c);
    }
    ++g_draws_skipped;
    note_skip("draw: skipped by AMERICAS_SKIP_DRAWS");
    return;
  }
  const void* rs_object = nullptr;
  ID3D12PipelineState* pso = host_pipeline(h.pipeline, &rs_object, h.targets, h.target_count, h.depth_format, h.rect_list);
  const RootSignatureDesc* rs = root_signature_desc(h.root_signature ? h.root_signature : rs_object);
  if (!pso || !rs) {
    ++g_draws_skipped;
    note_skip(!pso ? "draw: no host pipeline (not made yet, failed, or the compiler crashed on it)" : "draw: no root signature");
    {
      // Each pipeline whose draws are skipped, named once.
      static std::mutex told_lock;
      static std::set<std::string> told;
      const std::string what = describe_pipeline(h.pipeline);
      std::lock_guard g(told_lock);
      if (told.size() < 128 && told.insert(what).second) {
        logf("gpu: draws skipped, %s: %s (%s)", !pso ? "no host pipeline" : "no root signature", what.c_str(),
             !pso ? pipeline_wait_reason(h.pipeline).c_str() : "");
      }
    }
    return;
  }
  restate_targets(h);
  // The tables' slots are made as the draw binds (bind_lifted, by the pipeline's own root
  // signature).
  describe_if_asked(h, pso, *rs, c);
  // The frame lab takes only frames that draw the world: the tiled lighting's tile draws (its
  // vertex program 7c7580d5..., words 03fe3564417dfff7) come in world frames only.
  if (replay_capturing() && describe_pipeline(h.pipeline).find("03fe3564417dfff7") != std::string::npos) replay_note_world_draw();
  // The title's root signature and arguments (bind_lifted).
  const void* root_object = h.root_signature ? h.root_signature : rs_object;
  if (!bind_lifted(h, list, *rs, root_object, pso, false)) {
    ++g_draws_skipped;
    return;
  }
  list->SetPipelineState(pso);
  const int64_t timed = timing_begin(list, [&] { return std::string(indirect ? "draw (indirect) " : "draw ") + describe_pipeline(h.pipeline).substr(0, 100); });
  if (op_left_out(h.pipeline, indirect ? "indirect draw" : "draw")) return;
  if (indirect) {
    const int counted = count_begin(list, h.pipeline, [] { return std::string("indirect draw"); });
    record_indirect(h, list, indirect);
    count_end(list, counted);
    timing_end(list, timed);
    ++g_draws_run, ++t_work_run;
    return;
  }
  script_on_draw(h.pipeline, [&] { return describe_pipeline(h.pipeline); }, c.a[0] | (c.a[1] << 32));  // a scripted step may wait for it
  const int counted = count_begin(list, h.pipeline, [&] { return "draw(" + std::to_string(c.a[0]) + " x " + std::to_string(c.a[1]) + ")"; });
  // DRED keeps no marker text on this driver: the draw is named by its place in the list.
  if (present::dred_enabled()) {
    note_name(h.dred_names, c.op == kDrawIndexedInstanced ? 4 : 3,
              describe_pipeline(h.pipeline).substr(0, 320) + " (" + std::to_string(c.a[0] & 0xFFFFFFFF) + " x " + std::to_string(c.a[1] & 0xFFFFFFFF) + ")" +
                  h.dred_roots);
  }
  if (c.op == kDrawIndexedInstanced) {
    list->DrawIndexedInstanced(static_cast<UINT>(c.a[0]), static_cast<UINT>(c.a[1]), static_cast<UINT>(c.a[2]),
                               static_cast<INT>(c.a[3]), static_cast<UINT>(c.a[4]));
  } else {
    list->DrawInstanced(static_cast<UINT>(c.a[0]), static_cast<UINT>(c.a[1]), static_cast<UINT>(c.a[2]), static_cast<UINT>(c.a[3]));
  }
  count_end(list, counted);
  timing_end(list, timed);
  ++g_draws_run, ++t_work_run;
}

// DispatchMesh (list slot 129): a mesh pipeline's draw. The mesh root signature, the mesh stage's
// user data (32 SGPRs: root parameters 0 and 1), the pixel stage's (2), the binding table (3).
// The console numbers mesh groups in x only: the groups go as DispatchMesh(x * y * z, 1, 1).
void mesh_draw(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, const Indirect* indirect = nullptr) {
  const void* rs_object = nullptr;
  ID3D12PipelineState* pso = host_pipeline(h.pipeline, &rs_object, h.targets, h.target_count, h.depth_format, false);
  const RootSignatureDesc* rs = root_signature_desc(h.root_signature ? h.root_signature : rs_object);
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> list6;
  if (!pso || !rs || !pipeline_is_mesh(h.pipeline) || FAILED(list->QueryInterface(IID_PPV_ARGS(&list6)))) {
    ++g_draws_skipped;
    note_skip(!pso ? "mesh draw: no host pipeline (not made yet, failed, or the compiler crashed on it)"
                   : "mesh draw: no root signature or not a mesh pipeline");
    {
      // Each pipeline whose mesh draws are skipped, named once, with why.
      static std::mutex told_lock;
      static std::set<std::string> told;
      const std::string what = describe_pipeline(h.pipeline);
      std::lock_guard g(told_lock);
      if (told.size() < 128 && told.insert(what).second) {
        logf("gpu: mesh draws skipped, %s: %s (%s)", !pso ? "no host pipeline" : "no root signature or not a mesh pipeline", what.c_str(),
             !pso ? pipeline_wait_reason(h.pipeline).c_str() : "");
      }
    }
    return;
  }
  restate_targets(h);
  describe_if_asked(h, pso, *rs, c);  // AMERICAS_DESCRIBE_DRAWS: mesh draws too, skipped or not
  // AMERICAS_SKIP_DRAWS (diagnosis, skip_draws_of): to tell a fault in their programs from one
  // elsewhere, and to bisect a frame's draws in the lab.
  if (skip_draws_of(h)) {
    ++g_draws_skipped;
    note_skip("mesh draw: skipped by AMERICAS_SKIP_DRAWS");
    return;
  }
  // AMERICAS_D3D12_GBV=<text>,...: a list drawing a mesh pipeline whose description (its blocks
  // name, its programs' containers) holds one of them is validated on the GPU.
  if (const std::string& wanted = present::gbv_programs(); !wanted.empty() && wanted != "all") {
    const std::string described = describe_pipeline(h.pipeline);
    for (size_t at = 0; at < wanted.size();) {
      size_t end = wanted.find(',', at);
      if (end == std::string::npos) end = wanted.size();
      if (end > at && described.find(wanted.substr(at, end - at)) != std::string::npos) {
        present::gbv_validate_list(list);
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: GPU-based validation for a list drawing %s", described.c_str());
        break;
      }
      at = end + 1;
    }
  }
  // The title's root signature and arguments (bind_lifted).
  const void* root_object = h.root_signature ? h.root_signature : rs_object;
  if (!bind_lifted(h, list, *rs, root_object, pso, false)) {
    ++g_draws_skipped;
    return;
  }
  list->SetPipelineState(pso);
  if (indirect) {
    // The lab's "upto" and "count" take indirect mesh draws as they take the other draws: run
    // past the limit, an indirect mesh draw read arguments the left-out dispatches before it
    // had not written (run play-face-hunt-2: the bisect's numbers jumped and the GPU hung).
    if (op_left_out(h.pipeline, "indirect mesh draw")) return;
    const int64_t timed = timing_begin(list, [&] { return "mesh (indirect) " + describe_pipeline(h.pipeline).substr(0, 100); });
    const int counted = count_begin(list, h.pipeline, [] { return std::string("indirect mesh draw"); });
    record_indirect(h, list, indirect);
    count_end(list, counted);
    timing_end(list, timed);
    ++g_draws_run, ++t_work_run;
    return;
  }
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("gpu: DispatchMesh(%llu, %llu, %llu) %s", static_cast<unsigned long long>(c.a[0]), static_cast<unsigned long long>(c.a[1]),
         static_cast<unsigned long long>(c.a[2]), describe_pipeline(h.pipeline).c_str());
  }
  const uint64_t groups = std::max<uint64_t>(c.a[0], 1) * std::max<uint64_t>(c.a[1], 1) * std::max<uint64_t>(c.a[2], 1);
  if (c.a[0] == 0 || groups > 65535) {  // nothing to draw, or past the host's limit for one dimension
    ++g_draws_skipped;
    if (c.a[0]) note_skip("mesh draw: over 65,535 groups");
    return;
  }
  if (op_left_out(h.pipeline, "mesh draw")) return;  // (before its name: DRED names draws by their place in the list)
  if (present::dred_enabled()) {
    const std::string name = describe_pipeline(h.pipeline).substr(0, 320) + ", " + std::to_string(groups) + " groups" + h.dred_roots;
    note_name(h.dred_names, 2, name);
  }
  const int64_t timed = timing_begin(list, [&] { return "mesh " + describe_pipeline(h.pipeline).substr(0, 100); });
  const int counted = count_begin(list, h.pipeline, [&] { return "mesh(" + std::to_string(groups) + " groups)"; });
  list6->DispatchMesh(static_cast<UINT>(groups), 1, 1);
  count_end(list, counted);
  timing_end(list, timed);
  ++g_draws_run, ++t_work_run;
}

// ExecuteIndirect (slot 61): (signature, max count, argument buffer, offset, count buffer,
// offset). The game's signatures hold one argument: a draw (0), an indexed draw (1), a dispatch
// (2; 105 is the console's single-argument dispatch) or a mesh dispatch (10). Their arguments
// are in title memory, written by earlier GPU work: a copy program of ours copies them (and the
// count) on the GPU, in list order, into a buffer of the list's, which the host's
// ExecuteIndirect then reads with a host signature of the same stride. The draw or dispatch is
// set up as a direct one would be.
Tally g_indirect_run, g_indirect_skipped;

ID3D12PipelineState* copy_arguments_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = translated_split_root_signature();
    if (!gpu || !root) return nullptr;
    const std::string hlsl = shader::runtime_prelude() + R"(
RWByteAddressBuffer am_dst : register(u3);
// am_user[0]: source (lo, hi), dwords, destination byte offset; am_user[1]: count source (lo, hi),
// whether there is one, the max count; am_user[2]: a record's dwords, its kind (0 copied as it
// is, 1 draw, 2 indexed draw, 3 dispatch, 4 mesh dispatch), the widest dispatch in x the host
// runs. The count goes after the records. One thread a record.
//
// A record's counts as the GPU would take them: the title leaves all ones in the records it has
// not filled (the work that fills them did not run, or not yet), and run as asked such a record
// is a dispatch of billions of groups, which keeps the GPU until Windows resets it. A record that
// cannot be the title's runs empty: draws of 2^24 vertices or instances and more; dispatches
// over 2^20 groups in x (the console's counts are 32 bits; AMD's hardware runs up to there as
// asked, other hosts up to D3D12's 65,535) or 65,535 in y or z, or 2^26 groups in all; mesh
// dispatches over D3D12's limits.
[numthreads(64, 1, 1)]
void am_copy_arguments(uint3 id : SV_DispatchThreadID) {
  const uint64_t source = am_u64(am_user[0].x, am_user[0].y);
  const uint dwords = am_user[0].z, to = am_user[0].w;
  const uint per = max(am_user[2].x, 1u), kind = am_user[2].y, widest = am_user[2].z;
  if (id.x < dwords / per) {
    const uint first = id.x * per;
    for (uint k = 0u; k < per; ++k) am_dst.Store(to + (first + k) * 4u, am_load(source + uint64_t(first + k) * 4u));
    if (kind != 0u) {
      uint3 a = uint3(am_load(source + uint64_t(first) * 4u), am_load(source + uint64_t(first + 1u) * 4u),
                      per >= 3u ? am_load(source + uint64_t(first + 2u) * 4u) : 0u);
      bool empty = false;
      if (kind <= 2u) {
        empty = a.x >= (1u << 24) || a.y >= (1u << 24);
      } else if (kind == 3u) {
        empty = a.x > (1u << 20) || a.y > 65535u || a.z > 65535u ||
                uint64_t(a.x) * uint64_t(a.y) * uint64_t(a.z) > (uint64_t(1) << 26);
        a.x = min(a.x, widest);
      } else {
        empty = a.x > 65535u || a.y > 65535u || a.z > 65535u || uint64_t(a.x) * uint64_t(a.y) * uint64_t(a.z) > (uint64_t(1) << 22);
      }
      if (empty) a = uint3(0u, 0u, 0u);
      am_dst.Store(to + first * 4u, a.x);
      am_dst.Store(to + (first + 1u) * 4u, a.y);
      if (kind >= 3u) am_dst.Store(to + (first + 2u) * 4u, a.z);
    }
  }
  if (id.x == 0u) {
    const uint count = am_user[1].z != 0u ? am_load(am_u64(am_user[1].x, am_user[1].y)) : am_user[1].w;
    am_dst.Store(to + dwords * 4u, min(count, am_user[1].w));
  }
}
)";
    const host::CompileResult r = host::compile_hlsl(hlsl, "am_copy_arguments", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the argument copy program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* p = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)))) return nullptr;
    return p;
  });
}

// The host signature of one argument of `type` (D3D12's numbering) at `stride` bytes.
ID3D12CommandSignature* host_signature(D3D12_INDIRECT_ARGUMENT_TYPE type, uint32_t stride) {
  static std::mutex lock;
  static std::map<std::pair<int, uint32_t>, ComPtr<ID3D12CommandSignature>> made;
  static uint32_t made_for = 0;  // the device generation they are on
  std::lock_guard g(lock);
  if (made_for != present::gpu_generation()) {  // a reattach: made again on the new device
    made.clear();
    made_for = present::gpu_generation();
  }
  auto& s = made[{static_cast<int>(type), stride}];
  if (!s) {
    present::HostGpu* gpu = present::host_gpu();
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = type;
    D3D12_COMMAND_SIGNATURE_DESC d{};
    d.ByteStride = stride;
    d.NumArgumentDescs = 1;
    d.pArgumentDescs = &a;
    if (gpu && FAILED(gpu->device->CreateCommandSignature(&d, nullptr, IID_PPV_ARGS(&s)))) s.Reset();
  }
  return s.Get();
}

}  // namespace

bool host_enhanced_barriers() {
  static const bool on = [] {
    present::HostGpu* gpu = present::host_gpu();
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o{};
    const bool yes = gpu && gpu->device && SUCCEEDED(gpu->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o, sizeof o)) &&
                     o.EnhancedBarriersSupported;
    if (!yes) logf("gpu: no enhanced barriers on this device: shadow copies and indirect arguments take legacy barriers");
    return yes;
  }();
  return on;
}

bool copy_indirect_arguments(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, ID3D12Resource* to, const IndirectCopy* copies,
                             size_t count) {
  ID3D12PipelineState* copy = copy_arguments_pipeline();
  ID3D12RootSignature* split_root = translated_split_root_signature();
  if (!copy || !split_root || !to) return false;
  // The title's barrier before an ExecuteIndirect orders the work that wrote its arguments (the
  // console's command processor reads them there), so a barrier of our own only with one after
  // each dispatch.
  D3D12_RESOURCE_BARRIER uav{};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  if (barrier_after_each_dispatch()) list->ResourceBarrier(1, &uav);
  list->SetComputeRootSignature(split_root);
  list->SetComputeRootUnorderedAccessView(1, table);
  list->SetComputeRootUnorderedAccessView(2, to->GetGPUVirtualAddress());
  list->SetPipelineState(copy);
  // The widest dispatch in x the host runs: AMD's hardware takes the console's 32-bit counts as
  // they are (its dispatch packets are the console's), D3D12 promises 65,535.
  static const uint32_t widest = [] {
    present::HostGpu* gpu = present::host_gpu();
    DXGI_ADAPTER_DESC1 d{};
    return gpu && gpu->adapter && SUCCEEDED(gpu->adapter->GetDesc1(&d)) && d.VendorId == 0x1002 ? (1u << 20) : 65535u;
  }();
  for (size_t i = 0; i < count; ++i) {
    const IndirectCopy& k = copies[i];
    const uint32_t dwords = static_cast<uint32_t>(k.records / 4);
    const uint64_t paged = cpu_timing_start();
    want_helper_pages("an argument copy", k.source, k.records);
    if (k.count_source) want_helper_pages("an argument count", k.count_source, 4);
    cpu_timing_stop(kCpuIndirectPages, paged);
    const uint32_t per = std::max<uint32_t>(k.stride / 4, 1);
    const uint32_t user[12] = {static_cast<uint32_t>(k.source), static_cast<uint32_t>(k.source >> 32), dwords, static_cast<uint32_t>(k.at),
                               static_cast<uint32_t>(k.count_source), static_cast<uint32_t>(k.count_source >> 32), k.count_source ? 1u : 0u, k.max,
                               per, k.kind, widest, 0};
    list->SetComputeRoot32BitConstants(0, 12, user, 0);
    const uint64_t named = cpu_timing_start();
    note_helper_dispatch(list, "argument copy from 0x%llx, %u dwords, count at 0x%llx, max %u", static_cast<unsigned long long>(k.source), dwords,
                         static_cast<unsigned long long>(k.count_source), k.max);
    cpu_timing_stop(kCpuIndirectNames, named);
    list->Dispatch(std::max<UINT>(1, (dwords / per + 63) / 64), 1, 1);
  }
  return true;
}

namespace {

// Memory copies and fills on the GPU, in the list's order (the console's CopyBufferRegion,
// CopyResource of buffers, CopyMemoryToMemoryX, FillMemoryWith32BitValueX are GPU commands):
// title memory read and written as translated programs do, through the page table, so a copy
// sees what the work before it wrote. Each thread writes one dword of the destination (the bytes
// in range only), striding over the rest.
ID3D12PipelineState* copy_memory_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = translated_split_root_signature();
    if (!gpu || !root) return nullptr;
    const std::string hlsl = shader::runtime_prelude() + R"(
// am_user[0]: destination (lo, hi), source (lo, hi); am_user[1]: bytes (lo, hi), the fill value,
// 1 to fill; am_user[2].x: the groups dispatched.
[numthreads(64, 1, 1)]
void am_copy_memory(uint3 id : SV_DispatchThreadID) {
  const uint64_t to = am_u64(am_user[0].x, am_user[0].y), from = am_u64(am_user[0].z, am_user[0].w);
  const uint64_t end = to + am_u64(am_user[1].x, am_user[1].y);
  const uint64_t stride = uint64_t(am_user[2].x) * 256u;
  const uint lead = uint(to & 3u);
  for (uint64_t at = (to & ~uint64_t(3)) + uint64_t(id.x) * 4u; at < end; at += stride) {
    const uint lo = at < to ? lead : 0u;
    const uint hi = end - at >= 4u ? 4u : uint(end - at);
    const uint mask = (hi == 4u ? 0xFFFFFFFFu : (1u << (hi * 8u)) - 1u) & ~((1u << (lo * 8u)) - 1u);
    uint v;
    if (am_user[1].w != 0u) {
      const uint r = lead * 8u;  // the pattern starts at the destination's first byte
      v = r == 0u ? am_user[1].z : (am_user[1].z << r) | (am_user[1].z >> (32u - r));
    } else {
      const uint64_t s = at + (from - to);  // where this dword's bytes come from
      const uint sh = uint(s & 3u) * 8u;
      const uint64_t sa = s & ~uint64_t(3);
      v = sh == 0u ? am_load(sa) : (am_load(sa) >> sh) | (am_load(sa + 4u) << (32u - sh));
    }
    am_store_masked(at, v, mask);
  }
}
)";
    const host::CompileResult r = host::compile_hlsl(hlsl, "am_copy_memory", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the memory copy program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* p = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)))) return nullptr;
    return p;
  });
}

std::atomic<uint64_t> g_gpu_copies{0};

// A buffer copy or fill as title addresses: false for the others (texture copies).
bool memory_copy_of(const Command& c, uint64_t& to, uint64_t& from, uint64_t& bytes, bool& fill, uint32_t& value) {
  fill = false;
  value = 0;
  from = 0;
  D3D12_RESOURCE_DESC dd{}, sd{};
  uint64_t da = 0, sa = 0;
  switch (c.op) {
    case kCopyBufferRegion:  // (dst, dst offset, src, src offset, bytes)
      if (!resource_memory(reinterpret_cast<const void*>(c.a[0]), &dd, &da) || !resource_memory(reinterpret_cast<const void*>(c.a[2]), &sd, &sa)) return false;
      to = da + c.a[1], from = sa + c.a[3], bytes = c.a[4];
      return true;
    case kCopyResource:  // (dst, src): buffers only
      if (!resource_memory(reinterpret_cast<const void*>(c.a[0]), &dd, &da) || !resource_memory(reinterpret_cast<const void*>(c.a[1]), &sd, &sa)) return false;
      if (dd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || sd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
      to = da, from = sa, bytes = std::min<uint64_t>(dd.Width, sd.Width);
      return true;
    case kCopyMemoryToMemory:  // (dst, src, bytes, flags)
      to = c.a[0], from = c.a[1], bytes = c.a[2];
      return true;
    case kFillMemory32:  // (dst, bytes, value, flags)
      to = c.a[0], bytes = c.a[1] & ~uint64_t{3}, value = static_cast<uint32_t>(c.a[2]), fill = true;
      return true;
    default: return false;
  }
}

// Whether the GPU sees [address, address + size), opening the allocations there for it first
// (as vertex and index buffers are) when it does not yet.
bool gpu_reaches(uint64_t address, uint64_t size) {
  if (gpu_maps(address, size)) return true;  // lazy-pool copies too: they hold the GPU's own writes
  open_gpu_window(address);
  if (size > 1) open_gpu_window(address + size - 1);
  return gpu_maps(address, size);
}

// Why a copy stays in title memory (the first few, logged).
void copy_left(const char* why, uint64_t address) {
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a copy left to title memory: %s (0x%llx)", why, static_cast<unsigned long long>(address));
}

bool gpu_can_copy(uint64_t to, uint64_t from, uint64_t bytes, bool fill) {
  // AMERICAS_CPU_COPIES=1 (diagnosis): every buffer copy in title memory at submission, as before.
  static const bool cpu_only = GetEnvironmentVariableA("AMERICAS_CPU_COPIES", nullptr, 0) != 0;
  if (cpu_only || !bytes || bytes > (uint64_t{1} << 32)) return false;
  if (!gpu_reaches(to, bytes)) return copy_left("the GPU does not see its destination", to), false;
  if (!fill && !gpu_reaches(from, bytes)) return copy_left("the GPU does not see its source", from), false;
  return copy_memory_pipeline() && translated_split_root_signature();
}

}  // namespace

bool record_memory_copy(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, uint64_t to, uint64_t from, uint64_t bytes,
                        bool fill, uint32_t value) {
  if (!table || !gpu_can_copy(to, from, bytes, fill)) return false;
  want_helper_pages(fill ? "a fill" : "a memory copy", to, bytes);
  if (!fill) want_helper_pages("a memory copy's source", from, bytes);
  ID3D12PipelineState* copy = copy_memory_pipeline();
  ID3D12RootSignature* split_root = translated_split_root_signature();
  D3D12_RESOURCE_BARRIER uav{};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  list->ResourceBarrier(1, &uav);  // after the work before it
  list->SetComputeRootSignature(split_root);
  list->SetComputeRootUnorderedAccessView(1, table);
  list->SetComputeRootUnorderedAccessView(2, table);  // unused (u3)
  const uint64_t dwords = ((to & 3) + bytes + 3) / 4;
  const uint32_t groups = static_cast<uint32_t>(std::min<uint64_t>((dwords + 63) / 64, 4096));
  const uint32_t user[12] = {static_cast<uint32_t>(to), static_cast<uint32_t>(to >> 32), static_cast<uint32_t>(from), static_cast<uint32_t>(from >> 32),
                             static_cast<uint32_t>(bytes), static_cast<uint32_t>(bytes >> 32), value, fill ? 1u : 0u,
                             groups, 0, 0, 0};
  list->SetComputeRoot32BitConstants(0, 12, user, 0);
  list->SetPipelineState(copy);
  if (fill) {
    note_helper_dispatch(list, "fill of 0x%llx, %llu bytes", static_cast<unsigned long long>(to), static_cast<unsigned long long>(bytes));
  } else {
    note_helper_dispatch(list, "memory copy to 0x%llx from 0x%llx, %llu bytes", static_cast<unsigned long long>(to),
                         static_cast<unsigned long long>(from), static_cast<unsigned long long>(bytes));
  }
  list->Dispatch(groups, 1, 1);
  list->ResourceBarrier(1, &uav);  // before the work after it
  notify_title_write(to, bytes, true);  // textures over it: checked again once it has run
  lazy_pool_gpu_wrote(to, bytes);
  native_shadows_stale(list);  // shadows read after it: copied again first
  ++g_gpu_copies;
  return true;
}

namespace {

// A list's memory copy or fill into its host list; false when the GPU does not see both sides
// (then copy.cpp does it in title memory at submission).
bool gpu_copy_memory(HostList& h, ID3D12GraphicsCommandList* list, uint64_t to, uint64_t from, uint64_t bytes, bool fill, uint32_t value) {
  if (!gpu_can_copy(to, from, bytes, fill)) return false;
  const D3D12_GPU_VIRTUAL_ADDRESS table = set_heaps(h, list);
  h.compute_bound = false, h.native_compute_root = nullptr;  // the copy binds the split root signature; the next dispatch binds its own
  return record_memory_copy(list, table, to, from, bytes, fill, value);
}

// Texel copies (TexelCopy): the source read through a UAV of its own (as the program that wrote
// it did, so no state changes), each element written to title memory as translated programs
// write it. Views are kept for each source subresource (the host textures stay referenced).
ID3D12PipelineState* copy_texels_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = translated_split_root_signature();
    if (!gpu || !root) return nullptr;
    const std::string hlsl = shader::runtime_prelude() + swizzle_patterns_hlsl() + R"(
// am_user[0]: destination (lo, hi), row pitch, slice pitch; am_user[1]: width, rows, depth (in
// elements), bytes an element (1, 2, 4, 8 or 16) | the destination's swizzle pattern + 1 << 8 (0:
// rows; else its pitch in elements | the corner's x << 16 in place of the row pitch, the corner's
// y | the slice the pattern takes as z << 16 in place of the slice pitch); am_user[2]: the source corner (x, y), its
// view's heap index, how its view reads (texel_view_kind: 0 raw bits; else the texture's own
// typed format, the values put back into its bits: 1 32-bit floats, 2 16-bit floats, 3 RGBA8
// unorm, 4 BGRA8 unorm, 5 RGB10A2 unorm; a depth texture's planes through a shader view: 6 a
// 32-bit float depth, 7 a depth as 16-bit unorm, 8 stencil (green), 9 a depth as 24-bit unorm).
[numthreads(8, 8, 1)]
void am_copy_texels(uint3 id : SV_DispatchThreadID) {
  if (id.x >= am_user[1].x || id.y >= am_user[1].y || id.z >= am_user[1].z) return;
  const int3 at3 = int3(am_user[2].x + id.x, am_user[2].y + id.y, 0);
  const uint kind = am_user[2].w;
  uint4 v;
  if (kind == 0u) {
    RWTexture2DArray<uint4> source = ResourceDescriptorHeap[am_user[2].z];
    v = source.Load(at3);
  } else if (kind == 8u) {
    Texture2DArray<uint4> source = ResourceDescriptorHeap[am_user[2].z];
    v = uint4(source.Load(int4(at3, 0)).y & 0xFFu, 0u, 0u, 0u);
  } else if (kind >= 6u) {
    Texture2DArray<float4> source = ResourceDescriptorHeap[am_user[2].z];
    const float d = source.Load(int4(at3, 0)).x;
    v = uint4(kind == 6u ? asuint(d) : uint(round(saturate(d) * (kind == 7u ? 65535.0f : 16777215.0f))), 0u, 0u, 0u);
  } else {
    RWTexture2DArray<float4> source = ResourceDescriptorHeap[am_user[2].z];
    const float4 f = source.Load(at3);
    if (kind == 1u) v = asuint(f);
    else if (kind == 2u) v = uint4(f32tof16(f.x) | (f32tof16(f.y) << 16), f32tof16(f.z) | (f32tof16(f.w) << 16), 0u, 0u);
    else if (kind == 5u) {
      const uint4 u = uint4(round(saturate(f) * float4(1023.0f, 1023.0f, 1023.0f, 3.0f)));
      v = uint4(u.x | (u.y << 10) | (u.z << 20) | (u.w << 30), 0u, 0u, 0u);
    } else {
      const uint4 u = uint4(round(saturate(kind == 4u ? f.zyxw : f) * 255.0f));
      v = uint4(u.x | (u.y << 8) | (u.z << 16) | (u.w << 24), 0u, 0u, 0u);
    }
  }
  const uint bytes = am_user[1].w & 0xFFu, pattern = am_user[1].w >> 8, dwords = bytes / 4u;
  uint64_t at = am_u64(am_user[0].x, am_user[0].y);
  if (pattern != 0u) {
    const uint p = pattern - 1u, pitch = am_user[0].z & 0xFFFFu;
    const uint x = (am_user[0].z >> 16) + id.x, y = (am_user[0].w & 0xFFFFu) + id.y, z = am_user[0].w >> 16;
    const uint blk = am_pattern_block_log2(p), n = blk - firstbitlow(bytes), bw = 1u << ((n + 1u) >> 1), bh = 1u << (n >> 1);
    at += ((uint64_t(y / bh) * ((pitch + bw - 1u) / bw) + x / bw) << blk) + am_pattern_offset(p, x, y, z);
  } else {
    at += uint64_t(id.z) * am_user[0].w + uint64_t(id.y) * am_user[0].z + uint64_t(id.x) * bytes;
  }
  if (bytes < 4u) {  // a byte or two of a dword its neighbours write too
    const uint shift = uint(at & 3u) * 8u, mask = (bytes == 1u ? 0xFFu : 0xFFFFu) << shift;
    am_store_masked(at & ~uint64_t(3), (v.x << shift) & mask, mask);
    return;
  }
  am_store(at, v.x);
  if (dwords >= 2u) am_store(at + 4u, v.y);
  if (dwords >= 4u) {
    am_store(at + 8u, v.z);
    am_store(at + 12u, v.w);
  }
}
)";
    const host::CompileResult r = host::compile_hlsl(hlsl, "am_copy_texels", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the texel copy program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* p = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)))) return nullptr;
    return p;
  });
}

// The 32-bit-channel unsigned format of `bytes` an element a view of `format` may take: the
// format itself or its typeless family's; 0 for the others (read as other types, not raw).
DXGI_FORMAT raw_texel_format(DXGI_FORMAT format, uint32_t bytes) {
  switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_UINT: return bytes == 16 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_UINT: return bytes == 8 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_UINT: return bytes == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_UNKNOWN;
    // One channel of 16 or 8 bits (the lighting's 20x12 tile flags are R8_UINT): its value is
    // the element's bits.
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UINT: return bytes == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UINT: return bytes == 1 ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_UNKNOWN;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

// A texture of another format (render targets are made in their typed format: a typed view of
// them cannot read raw bits): read through a view in its own format and the values put back into
// its bits (am_copy_texels' kinds). 0 for formats not handled.
uint32_t texel_view_kind(DXGI_FORMAT format, uint32_t bytes) {
  switch (format) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return bytes == 16 ? 1u : 0u;
    case DXGI_FORMAT_R32G32_FLOAT: return bytes == 8 ? 1u : 0u;
    case DXGI_FORMAT_R32_FLOAT: return bytes == 4 ? 1u : 0u;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return bytes == 8 ? 2u : 0u;
    case DXGI_FORMAT_R16G16_FLOAT: return bytes == 4 ? 2u : 0u;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return bytes == 4 ? 3u : 0u;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return bytes == 4 ? 4u : 0u;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return bytes == 4 ? 5u : 0u;
    default: return 0u;
  }
}

std::atomic<uint64_t> g_texel_copies{0};

// A heap index of a UAV of `texture`'s (mip, slice) as raw texels, or in its own format (`*kind`,
// texel_view_kind); 0 when none can be made.
// A depth texture's plane as a shader view: its format and how the copy reads it (kinds 6-9);
// UNKNOWN for none. The console's depth plane is 32-bit float (4 bytes), or 16-bit unorm (2 bytes:
// its D16S8, a 24-bit host depth here); its stencil plane is 8 bits.
DXGI_FORMAT depth_plane_view(DXGI_FORMAT format, uint32_t plane, uint32_t bytes, uint32_t* kind) {
  switch (format) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
      if (plane == 1) return bytes == 1 ? (*kind = 8, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) : DXGI_FORMAT_UNKNOWN;
      return bytes == 4 ? (*kind = 6, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS: return plane == 0 && bytes == 4 ? (*kind = 6, DXGI_FORMAT_R32_FLOAT) : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
      if (plane == 1) return bytes == 1 ? (*kind = 8, DXGI_FORMAT_X24_TYPELESS_G8_UINT) : DXGI_FORMAT_UNKNOWN;
      if (bytes == 2) return *kind = 7, DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      return bytes == 4 ? (*kind = 9, DXGI_FORMAT_R24_UNORM_X8_TYPELESS) : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: return plane == 0 && bytes == 2 ? (*kind = 7, DXGI_FORMAT_R16_UNORM) : DXGI_FORMAT_UNKNOWN;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

// The texel copies' views of their sources (heap slots), by texture, mip, slice and plane, each
// until its texture goes (texel_views_forget). Before, each held its texture, so every target a
// texel copy once read stayed in video memory for good, and past 4096 views no copy was made.
struct TexelViews {
  std::mutex lock;
  std::map<std::tuple<ID3D12Resource*, uint32_t, uint32_t, uint32_t>, uint32_t> views;
  uint32_t made_for = 0;  // the device generation they are on
};

TexelViews& texel_views() {
  static TexelViews v;
  return v;
}

uint32_t texel_view(ID3D12Resource* texture, uint32_t mip, uint32_t slice, uint32_t plane, uint32_t bytes, uint32_t* kind) {
  TexelViews& tv = texel_views();
  std::lock_guard g(tv.lock);
  auto& views = tv.views;
  if (tv.made_for != present::gpu_generation()) {  // a reattach: the view slots went with the old heap
    views.clear();
    tv.made_for = present::gpu_generation();
  }
  const D3D12_RESOURCE_DESC d = texture->GetDesc();
  const bool depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
  *kind = 0;
  DXGI_FORMAT format = depth ? depth_plane_view(d.Format, plane, bytes, kind) : raw_texel_format(d.Format, bytes);
  if (!depth && format == DXGI_FORMAT_UNKNOWN && (*kind = texel_view_kind(d.Format, bytes)) != 0) format = d.Format;
  const auto key = std::make_tuple(texture, mip, slice, plane);
  if (const auto it = views.find(key); it != views.end()) return it->second;
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || format == DXGI_FORMAT_UNKNOWN) return 0;
  if (!depth && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return 0;
  D3D12_CPU_DESCRIPTOR_HANDLE handle{};
  const uint32_t index = allocate_helper_view_slot(&handle);
  if (!index) return 0;
  if (depth) {  // read through a shader view of the plane (a depth texture takes no UAV)
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = format;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Texture2DArray = {mip, 1, slice, 1, plane, 0.0f};
    gpu->device->CreateShaderResourceView(texture, &sv, handle);
    present::check_removed(gpu->device, "CreateShaderResourceView", [&] { return present::describe_srv(texture, &sv); });
    views[key] = index;
    return index;
  }
  D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
  u.Format = format;
  u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
  u.Texture2DArray = {mip, slice, 1, 0};
  gpu->device->CreateUnorderedAccessView(texture, nullptr, &u, handle);
  present::check_removed(gpu->device, "CreateUnorderedAccessView", [&] { return present::describe_uav(texture, nullptr, &u); });
  views[key] = index;
  return index;
}

}  // namespace

void texel_views_forget(ID3D12Resource* texture, std::vector<uint32_t>& slots) {
  TexelViews& tv = texel_views();
  std::lock_guard g(tv.lock);
  for (auto it = tv.views.lower_bound(std::make_tuple(texture, 0u, 0u, 0u)); it != tv.views.end() && std::get<0>(it->first) == texture;) {
    slots.push_back(it->second);
    it = tv.views.erase(it);
  }
}

namespace {

bool texel_copy_ok(const TexelCopy& t, uint64_t* bytes) {
  if (t.element_bytes != 1 && t.element_bytes != 2 && t.element_bytes != 4 && t.element_bytes != 8 && t.element_bytes != 16) return false;
  if (!t.source || !t.width || !t.rows || !t.depth || t.row_pitch > UINT32_MAX || t.slice_pitch > UINT32_MAX) return false;
  if (t.pattern && (t.depth != 1 || t.pitch > 0xFFFF || t.corner_x > 0xFFFF || t.corner_y > 0xFFFF || t.pattern_z > 0xFFFF)) return false;
  *bytes = t.pattern ? t.notify_at + t.notify_bytes - std::min(t.to, t.notify_at + t.notify_bytes)  // the subresource from `to` on
                     : (uint64_t{t.depth} - 1) * t.slice_pitch + (uint64_t{t.rows} - 1) * t.row_pitch + uint64_t{t.width} * t.element_bytes;
  // Into pages the GPU does not see (a tiled texture's unmapped tiles), the copy's writes are
  // dropped, as the console drops writes to unmapped tiles; the CPU cannot do it instead (its
  // source is a texture the GPU writes). Before, the whole copy was left undone.
  if (!gpu_reaches(t.to, *bytes)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a texel copy into a texture the GPU sees only in part (0x%llx, %llu bytes): its writes there are dropped",
           static_cast<unsigned long long>(t.to), static_cast<unsigned long long>(*bytes));
    }
  }
  return copy_texels_pipeline() && translated_split_root_signature();
}

}  // namespace

bool record_texel_copy(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, const TexelCopy& t) {
  uint64_t bytes = 0;
  if (!table || !texel_copy_ok(t, &bytes)) return false;
  want_helper_pages("a texel copy", t.to, bytes);
  uint32_t kind = 0;
  const uint32_t view = texel_view(t.source, t.mip, t.slice, t.plane, t.element_bytes, &kind);
  if (!view) return false;
  D3D12_RESOURCE_BARRIER uav{};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  list->ResourceBarrier(1, &uav);  // after the work that wrote the source
  list->SetComputeRootSignature(translated_split_root_signature());
  list->SetComputeRootUnorderedAccessView(1, table);
  list->SetComputeRootUnorderedAccessView(2, table);  // unused (u3)
  const uint32_t row = t.pattern ? t.pitch | (t.corner_x << 16) : static_cast<uint32_t>(t.row_pitch);
  const uint32_t slice = t.pattern ? t.corner_y | (t.pattern_z << 16) : static_cast<uint32_t>(t.slice_pitch);
  const uint32_t user[12] = {static_cast<uint32_t>(t.to), static_cast<uint32_t>(t.to >> 32), row, slice, t.width, t.rows, t.depth,
                             t.element_bytes | (t.pattern << 8), t.x, t.y, view, kind};
  list->SetComputeRoot32BitConstants(0, 12, user, 0);
  list->SetPipelineState(copy_texels_pipeline());
  note_helper_dispatch(list, "texel copy to 0x%llx, %ux%ux%u", static_cast<unsigned long long>(t.to), t.width, t.rows, t.depth);
  list->Dispatch((t.width + 7) / 8, (t.rows + 7) / 8, t.depth);
  list->ResourceBarrier(1, &uav);
  notify_title_write(t.notify_at, t.notify_bytes, true);  // the texture is uploaded again once this has run
  lazy_pool_gpu_wrote(t.notify_at, t.notify_bytes);
  ++g_texel_copies;
  // AMERICAS_TRACE_TEXEL_COPIES=1 (diagnosis; the lab's `set` too): every texel copy, what it
  // copies from and the title memory it changes (the game's GPU-made textures: its block
  // compression writes blocks as texels, then copies them into the compressed texture).
  static SwitchTexts trace("AMERICAS_TRACE_TEXEL_COPIES");
  if (!trace.now().empty()) {
    const D3D12_RESOURCE_DESC s = t.source->GetDesc();
    logf("gpu: texel copy (frame %llu) from a %llux%u format %d texture (mip %u, slice %u, plane %u), elements %u,%u + %ux%ux%u "
         "of %u bytes, into 0x%llx (pattern %u, pitch %u, corner %u,%u, z %u; rows %llu, slices %llu): 0x%llx + %llu bytes",
         static_cast<unsigned long long>(frames_presented()), static_cast<unsigned long long>(s.Width), s.Height,
         static_cast<int>(s.Format), t.mip, t.slice, t.plane, t.x, t.y, t.width, t.rows, t.depth, t.element_bytes,
         static_cast<unsigned long long>(t.to), t.pattern, t.pitch, t.corner_x, t.corner_y, t.pattern_z,
         static_cast<unsigned long long>(t.row_pitch), static_cast<unsigned long long>(t.slice_pitch),
         static_cast<unsigned long long>(t.notify_at), static_cast<unsigned long long>(t.notify_bytes));
  }
  return true;
}

namespace {

// A copy between two host textures (plan_host_region_copy), through a buffer: the source's
// subresource (a depth or stencil plane too) into the buffer in its own copy format, then from
// the buffer into the destination's in the destination's (D3D12 copies a depth plane only to or
// from a buffer). Both host formats must have the same bytes a texel; false otherwise (logged).
bool gpu_copy_host_region(HostList& h, ID3D12GraphicsCommandList* list, const HostRegionCopy& c) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return false;
  const D3D12_RESOURCE_DESC sd = c.source->GetDesc(), dd = c.dest->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT sf{}, df{};
  UINT srows = 0, drows = 0;
  UINT64 srow = 0, drow = 0, total = 0;
  gpu->device->GetCopyableFootprints(&sd, c.source_sub, 1, 0, &sf, &srows, &srow, &total);
  gpu->device->GetCopyableFootprints(&dd, c.dest_sub, 1, 0, &df, &drows, &drow, &total);
  const uint32_t sbytes = sf.Footprint.Width ? static_cast<uint32_t>(srow / sf.Footprint.Width) : 0;
  const uint32_t dbytes = df.Footprint.Width ? static_cast<uint32_t>(drow / df.Footprint.Width) : 0;
  const auto no = [&](const char* why) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a host texture copy not done: %s (format %u subresource %u, %u bytes a texel, to format %u subresource %u, %u)", why, sd.Format,
           c.source_sub, sbytes, dd.Format, c.dest_sub, dbytes);
    }
    return false;
  };
  if (!sbytes || sbytes != dbytes) return no("texels of different sizes on the host");
  D3D12_BOX box = c.has_box ? c.box : D3D12_BOX{0, 0, 0, sf.Footprint.Width, sf.Footprint.Height, 1};
  box.right = std::min<UINT>(box.right, sf.Footprint.Width);
  box.bottom = std::min<UINT>(box.bottom, sf.Footprint.Height);
  if (box.right <= box.left || box.bottom <= box.top) return no("an empty region");
  const UINT w = std::min<UINT>(box.right - box.left, df.Footprint.Width > c.x ? df.Footprint.Width - c.x : 0);
  const UINT ht = std::min<UINT>(box.bottom - box.top, df.Footprint.Height > c.y ? df.Footprint.Height - c.y : 0);
  if (!w || !ht) return no("outside the destination");
  box.right = box.left + w;
  box.bottom = box.top + ht;
  box.front = 0;
  box.back = 1;
  const UINT pitch = (w * sbytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  const uint64_t bytes = uint64_t{pitch} * ht;
  // One scratch buffer for all such copies (the queue runs them one after another; each moves it
  // from COMMON and back); grown when too small, the smaller ones kept (lists may still use them).
  static std::mutex lock;
  static ComPtr<ID3D12Resource> scratch;
  static std::vector<ComPtr<ID3D12Resource>> retired;
  static uint64_t have = 0;
  static uint32_t made_for = 0;  // the device generation it is on
  ID3D12Resource* buffer = nullptr;
  {
    std::lock_guard g(lock);
    if (made_for != present::gpu_generation()) {  // a reattach: made again on the new device
      scratch.Reset();
      retired.clear();
      have = 0;
      made_for = present::gpu_generation();
    }
    if (bytes > have) {
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_DEFAULT;
      const uint64_t size = (bytes + (1ull << 20) - 1) & ~((1ull << 20) - 1);
      D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                             D3D12_RESOURCE_FLAG_NONE};
      ComPtr<ID3D12Resource> b;
      if (FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b)))) {
        return no("no scratch buffer");
      }
      b->SetName(L"host texture copy scratch");
      ledger_track(MemoryKind::Scratch, b.Get(), 0, 0, "host texture copy scratch");
      if (scratch) retired.push_back(scratch);
      scratch = b;
      have = size;
    }
    buffer = scratch.Get();
  }
  host_use(h, c.source, D3D12_RESOURCE_STATE_COPY_SOURCE);
  host_use(h, c.dest, D3D12_RESOURCE_STATE_COPY_DEST);
  host_use(h, buffer, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION from{c.source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  from.SubresourceIndex = c.source_sub;
  D3D12_TEXTURE_COPY_LOCATION mid{buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
  mid.PlacedFootprint = {0, {sf.Footprint.Format, w, ht, 1, pitch}};
  list->CopyTextureRegion(&mid, 0, 0, 0, &from, &box);
  host_use(h, buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION to{c.dest, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  to.SubresourceIndex = c.dest_sub;
  mid.PlacedFootprint.Footprint.Format = df.Footprint.Format;
  list->CopyTextureRegion(&to, c.x, c.y, c.z, &mid, nullptr);
  host_use(h, buffer, D3D12_RESOURCE_STATE_COMMON);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("gpu: a host texture copy: format %u subresource %u to format %u subresource %u, %ux%u texels", sd.Format, c.source_sub, dd.Format,
         c.dest_sub, w, ht);
  }
  return true;
}

void forward(CommandList* l, Command& c);

// The plane pass: a depth texture's colour twin (host_depth_twin, what shaders wrote its depth
// plane through) drawn into its depth plane, one triangle over the texture, depth "always". A
// 16-bit twin holds unorm steps: the depth written is the step times the float nearest 1/65535
// (0x37800080), the float the title's tiled lighting gives the rectangles it draws with the test
// "equal" (class times that constant), so both turn into the same host depth. A 32-bit twin
// holds the float itself. Its pipeline per depth format, made once.
struct PlanePass {
  ComPtr<ID3D12RootSignature> root;
  std::map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> pipelines;
  // The twins' shader views (heap slots), each until its twin goes (plane_pass_forget): kept past
  // it, a new twin made at the freed one's address found the old view, of freed memory, and the
  // GPU faulted in the pass (run 108: DXGI_ERROR_DEVICE_HUNG, a page fault near none of our
  // objects, the plane pass the operation in flight).
  std::map<ID3D12Resource*, uint32_t> views;
  std::mutex lock;
  bool failed = false;
};

PlanePass& plane_pass() {
  static present::OncePerDevice<PlanePass*> once;  // a reattach: a new one (the old one abandoned)
  return *once.get([] { return new PlanePass; });
}

}  // namespace

uint32_t plane_pass_forget(ID3D12Resource* twin) {
  PlanePass& p = plane_pass();
  std::lock_guard g(p.lock);
  const auto it = p.views.find(twin);
  if (it == p.views.end()) return 0;
  const uint32_t view = it->second;
  p.views.erase(it);
  return view;
}

namespace {

ID3D12PipelineState* plane_pass_pipeline(DXGI_FORMAT depth) {
  PlanePass& p = plane_pass();
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || p.failed) return nullptr;
  if (auto it = p.pipelines.find(depth); it != p.pipelines.end()) return it->second.Get();
  static const char* const kHlsl = R"hlsl(
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b0)"
cbuffer am_pass : register(b0) { uint am_view; uint am_steps; };
[RootSignature(RS)]
float4 corner(uint i : SV_VertexID) : SV_Position {
  return float4(float(i & 1u) * 4.0f - 1.0f, float(i >> 1) * 4.0f - 1.0f, 0.0f, 1.0f);
}
[RootSignature(RS)]
float plane(float4 p : SV_Position) : SV_Depth {
  if (am_steps != 0u) {
    Texture2D<uint> steps = ResourceDescriptorHeap[am_view];
    return float(steps.Load(int3(int2(p.xy), 0))) * asfloat(0x37800080u);
  }
  Texture2D<float> floats = ResourceDescriptorHeap[am_view];
  return floats.Load(int3(int2(p.xy), 0));
}
)hlsl";
  const host::CompileResult vs = host::compile_hlsl(kHlsl, "corner", "vs_6_6");
  const host::CompileResult ps = host::compile_hlsl(kHlsl, "plane", "ps_6_6");
  if (!vs.ok || !ps.ok) {
    logf("gpu: the plane pass does not compile: %s", (vs.ok ? ps : vs).messages.substr(0, 300).c_str());
    p.failed = true;
    return nullptr;
  }
  if (!p.root && FAILED(gpu->device->CreateRootSignature(0, ps.dxil.data(), ps.dxil.size(), IID_PPV_ARGS(&p.root)))) {
    logf("gpu: the plane pass has no root signature");
    p.failed = true;
    return nullptr;
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.pRootSignature = p.root.Get();
  d.VS = {vs.dxil.data(), vs.dxil.size()};
  d.PS = {ps.dxil.data(), ps.dxil.size()};
  d.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
  d.SampleMask = UINT_MAX;
  d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  d.RasterizerState.DepthClipEnable = FALSE;
  d.DepthStencilState.DepthEnable = TRUE;
  d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  d.NumRenderTargets = 0;
  d.DSVFormat = depth;
  d.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  const HRESULT hr = gpu->device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
  if (FAILED(hr)) logf("gpu: no plane pass pipeline for depth format %u (0x%08lx)", depth, static_cast<unsigned long>(hr));
  p.pipelines[depth] = pso;
  return pso.Get();
}

// Records the plane pass of `twin` into `depth` (bound at `dsv` in format `format`); the list's
// graphics state is set again after it (root signature at the next draw; viewports, scissors and
// topology from the title's latest commands).
void record_plane_pass(CommandList* l, HostList& h, ID3D12GraphicsCommandList* list, ID3D12Resource* depth, ID3D12Resource* twin,
                       D3D12_CPU_DESCRIPTOR_HANDLE dsv, DXGI_FORMAT format) {
  PlanePass& p = plane_pass();
  ID3D12PipelineState* pso = nullptr;
  uint32_t view = 0;
  const D3D12_RESOURCE_DESC td = twin->GetDesc();
  const bool steps = td.Format == DXGI_FORMAT_R16_TYPELESS;
  {
    std::lock_guard g(p.lock);
    pso = plane_pass_pipeline(format);
    if (!pso) return;
    auto& v = p.views[twin];
    if (!v) {
      D3D12_CPU_DESCRIPTOR_HANDLE slot{};
      v = allocate_helper_view_slot(&slot);
      if (!v) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
      sv.Format = steps ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_FLOAT;
      sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      sv.Texture2D = {0, 1, 0, 0.0f};
      present::host_gpu()->device->CreateShaderResourceView(twin, &sv, slot);
      present::check_removed(present::host_gpu()->device, "CreateShaderResourceView", [&] { return present::describe_srv(twin, &sv); });
    }
    view = v;
  }
  if (!set_heaps(h, list)) return;
  host_use(h, twin, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  host_use(h, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  const D3D12_RESOURCE_DESC dd = depth->GetDesc();
  const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dd.Width), static_cast<float>(dd.Height), 0.0f, 1.0f};
  const D3D12_RECT sc{0, 0, static_cast<LONG>(dd.Width), static_cast<LONG>(dd.Height)};
  list->SetGraphicsRootSignature(p.root.Get());
  const uint32_t constants[2] = {view, steps ? 1u : 0u};
  list->SetGraphicsRoot32BitConstants(0, 2, constants, 0);
  list->SetPipelineState(pso);
  list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &sc);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  if (present::dred_enabled()) note_name(h.dred_names, 3, "plane pass: depth from its twin");
  list->DrawInstanced(3, 1, 0, 0);
  host_use(h, twin, D3D12_RESOURCE_STATE_COMMON);
  h.bound = h.mesh_bound = false, h.native_graphics_root = nullptr;  // the next draw binds its root signature and table again
  for (const uint32_t n : {h.last_viewports, h.last_scissors, h.last_topology}) {
    if (n && n - 1 < l->rec.commands.size()) forward(l, l->rec.commands[n - 1]);
  }
  static std::atomic<uint64_t> passes{0};
  const uint64_t k = passes.fetch_add(1, std::memory_order_relaxed);
  {
    // (Diagnosis) The twin's values: read back once (the 200th pass), their histogram logged
    // at the 400th (the GPU is long past it by then).
    static ComPtr<ID3D12Resource> back;
    static UINT64 back_pitch = 0, back_rows = 0, back_width = 0;
    if (k == 199 && steps) {
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
      UINT rows = 0;
      UINT64 row = 0, total = 0;
      present::host_gpu()->device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row, &total);
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_READBACK;
      D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                             D3D12_RESOURCE_FLAG_NONE};
      if (SUCCEEDED(present::host_gpu()->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                         nullptr, IID_PPV_ARGS(&back)))) {
        host_use(h, twin, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{twin, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        to.PlacedFootprint = fp;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        host_use(h, twin, D3D12_RESOURCE_STATE_COMMON);
        back_pitch = fp.Footprint.RowPitch;
        back_rows = rows;
        back_width = fp.Footprint.Width;
      }
    }
    if (k == 399 && back) {
      const uint8_t* bytes = nullptr;
      if (SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&bytes))))) {
        std::map<uint16_t, uint64_t> counts;
        for (UINT64 y = 0; y < back_rows; ++y) {
          const auto* r = reinterpret_cast<const uint16_t*>(bytes + y * back_pitch);
          for (UINT64 x = 0; x < back_width; ++x) ++counts[r[x]];
        }
        std::vector<std::pair<uint64_t, uint16_t>> top;
        for (const auto& [v, n] : counts) top.emplace_back(n, v);
        std::sort(top.rbegin(), top.rend());
        std::string text;
        for (size_t i = 0; i < top.size() && i < 24; ++i) text += " " + std::to_string(top[i].second) + "x" + std::to_string(top[i].first);
        logf("gpu: the depth twin's values (%zu distinct), the commonest:%s", counts.size(), text.c_str());
        D3D12_RANGE none{0, 0};
        back->Unmap(0, &none);
      }
      back.Reset();
    }
  }
  if (k < 4 || k % 1000 == 0) {
    logf("gpu: plane pass %llu: twin (format %u) into depth %llux%u (format %u); the title's viewport %.1f %.1f %.1fx%.1f depth %g..%g",
         static_cast<unsigned long long>(k + 1), td.Format, static_cast<unsigned long long>(dd.Width), dd.Height, format, h.viewport.TopLeftX,
         h.viewport.TopLeftY, h.viewport.Width, h.viewport.Height, h.viewport.MinDepth, h.viewport.MaxDepth);
  }
}

// A list's texel copy into its host list; false when it cannot be done there (then copy.cpp
// skips it, logged).
bool gpu_copy_texels(HostList& h, ID3D12GraphicsCommandList* list, const TexelCopy& t) {
  uint64_t bytes = 0;
  if (!texel_copy_ok(t, &bytes)) return false;
  uint32_t kind = 0;
  if (!texel_view(t.source, t.mip, t.slice, t.plane, t.element_bytes, &kind)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      const D3D12_RESOURCE_DESC d = t.source->GetDesc();
      logf("gpu: no view to copy texels from: format %u, %u bytes an element, flags 0x%x", d.Format, t.element_bytes, d.Flags);
    }
    return copy_left("no raw view of its source", t.to), false;
  }
  const D3D12_GPU_VIRTUAL_ADDRESS table = set_heaps(h, list);
  // A target drawn in this list goes back to COMMON first (as SetRenderTargets does), from which
  // the UAV read promotes it.
  if (t.source->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    // A depth texture is read through a shader view of its plane: it does not promote from
    // COMMON on its own (only buffers and simultaneous-access textures do).
    host_use(h, t.source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  } else {
    for (const auto& [r, s] : h.states) {
      if (r == t.source && s != D3D12_RESOURCE_STATE_COMMON) {
        host_use(h, t.source, D3D12_RESOURCE_STATE_COMMON);
        break;
      }
    }
  }
  h.compute_bound = false, h.native_compute_root = nullptr;  // the copy binds the split root signature; the next dispatch binds its own
  return record_texel_copy(list, table, t);
}

// AMERICAS_GPU_TIMING=1 (diagnosis): GPU timestamps around each dispatch, indirect call and draw,
// resolved into readback memory (a ring of kPairs calls). At each frame's end the calls the GPU
// has run are totalled by program; every 5 s the ones that took the GPU longest are logged, and
// any one call over 250 ms at once. For "the frame's GPU work takes seconds: whose is it".
// AMERICAS_GPU_TIMING=<text>[,<text>...] (instead of 1): also each call whose name holds one of
// the texts, in every report, below the longest (none of them run: said so): a cheap program's
// time, and whether it ran at all.
struct GpuTiming {
  static constexpr uint32_t kPairs = 32768;
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> readback;
  volatile uint64_t* p = nullptr;
  double ticks_per_ms = 1;
  std::mutex lock;
  uint64_t next = 0, lost = 0;
  std::vector<std::string> names = std::vector<std::string>(kPairs);
  std::vector<uint8_t> used = std::vector<uint8_t>(kPairs);
  struct Total {
    double ms = 0, max = 0;
    uint64_t calls = 0;
  };
  std::map<std::string, Total> totals;
  uint64_t since = 0;
  std::vector<std::string> watched;  // AMERICAS_GPU_TIMING's texts
};

GpuTiming* gpu_timing() {
  static GpuTiming* const made = []() -> GpuTiming* {
    char value[512] = {};
    const DWORD n = GetEnvironmentVariableA("AMERICAS_GPU_TIMING", value, sizeof value);
    if (!n) return nullptr;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    auto* t = new GpuTiming;
    if (n < sizeof value && std::string_view(value) != "1") {
      for (std::string_view rest(value); !rest.empty();) {
        const size_t comma = rest.find(',');
        const std::string_view text = rest.substr(0, comma);
        if (!text.empty()) t->watched.emplace_back(text);
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
      }
    }
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, GpuTiming::kPairs * 2, 0};
    UINT64 freq = 0;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = uint64_t{GpuTiming::kPairs} * 16;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    if (FAILED(gpu->device->CreateQueryHeap(&qd, IID_PPV_ARGS(&t->heap))) || FAILED(gpu->queue->GetTimestampFrequency(&freq)) || !freq ||
        FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&t->readback))) ||
        FAILED(t->readback->Map(0, nullptr, &mapped))) {
      logf("gpu: no GPU timing (no query heap or readback buffer)");
      return nullptr;
    }
    t->p = static_cast<volatile uint64_t*>(mapped);
    for (uint64_t k = 0; k < uint64_t{GpuTiming::kPairs} * 2; ++k) t->p[k] = 0;
    t->ticks_per_ms = static_cast<double>(freq) / 1000.0;
    t->since = GetTickCount64();
    logf("gpu: GPU timing on (%u calls in flight at most; a report every 5 s)", GpuTiming::kPairs);
    return t;
  }();
  return present::gpu_generation() == 0 ? made : nullptr;  // diagnosis: the first device only
}

}  // namespace

// Opens a timed call in `list` (its name made only when timing is on); -1 without timing.
int64_t timing_begin(ID3D12GraphicsCommandList* list, const std::function<std::string()>& name) {
  GpuTiming* t = gpu_timing();
  if (!t) return -1;
  uint32_t n;
  {
    std::lock_guard g(t->lock);
    n = static_cast<uint32_t>(t->next++ % GpuTiming::kPairs);
    if (t->used[n]) ++t->lost;
    t->names[n] = name();
    t->used[n] = 1;
    t->p[2 * n] = t->p[2 * n + 1] = 0;
  }
  list->EndQuery(t->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * n);
  return n;
}

void timing_end(ID3D12GraphicsCommandList* list, int64_t n) {
  GpuTiming* t = n < 0 ? nullptr : gpu_timing();
  if (!t) return;
  const UINT at = static_cast<UINT>(n);
  list->EndQuery(t->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * at + 1);
  list->ResolveQueryData(t->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * at, 2, t->readback.Get(), uint64_t{at} * 16);
}

namespace {

// At a frame's end: the calls the GPU has run since, totalled by name; the report every 5 s
// (`now`: at once, the lab's replays).
void timing_frame(bool report_now) {
  GpuTiming* t = gpu_timing();
  if (!t) return;
  std::lock_guard g(t->lock);
  for (uint32_t k = 0; k < GpuTiming::kPairs; ++k) {
    if (!t->used[k]) continue;
    const uint64_t a = t->p[2 * k], b = t->p[2 * k + 1];
    if (!a || !b) continue;  // not run yet (or never submitted: overwritten later)
    const double ms = b >= a ? static_cast<double>(b - a) / t->ticks_per_ms : 0;
    GpuTiming::Total& total = t->totals[t->names[k]];
    total.ms += ms;
    total.max = std::max(total.max, ms);
    ++total.calls;
    if (ms > 250) logf("gpu timing: %s took %.0f ms on the GPU", t->names[k].c_str(), ms);
    t->used[k] = 0;
  }
  const uint64_t now = GetTickCount64();
  if ((!report_now && now - t->since < 5000) || t->totals.empty()) return;
  std::vector<std::pair<std::string, GpuTiming::Total>> top(t->totals.begin(), t->totals.end());
  std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.second.ms > y.second.ms; });
  double all = 0, ours = 0;
  uint64_t calls = 0, our_calls = 0;
  for (const auto& [name, total] : top) {
    all += total.ms;
    calls += total.calls;
    if (name.rfind("ours: ", 0) == 0) ours += total.ms, our_calls += total.calls;
  }
  logf("gpu timing: %.0f ms of GPU time in %llu calls over the last %.1f s (%llu not timed: ring full); the title's %.0f ms in %llu calls, "
       "ours %.0f ms in %llu; the longest:",
       all, static_cast<unsigned long long>(calls), static_cast<double>(now - t->since) / 1000.0, static_cast<unsigned long long>(t->lost),
       all - ours, static_cast<unsigned long long>(calls - our_calls), ours, static_cast<unsigned long long>(our_calls));
  // Ours and the title's work besides its draws and dispatches (copies, clears), each.
  const auto listed = [](const std::string& name) { return name.rfind("ours: ", 0) == 0 || name.rfind("title: ", 0) == 0; };
  for (const auto& [name, total] : top) {
    if (listed(name)) {
      logf("gpu timing:   %8.1f ms in %5llu calls (longest %.1f ms): %s", total.ms, static_cast<unsigned long long>(total.calls), total.max, name.c_str());
    }
  }
  for (size_t k = 0; k < top.size() && k < 12; ++k) {
    if (listed(top[k].first)) continue;  // listed above
    logf("gpu timing:   %8.1f ms in %5llu calls (longest %.1f ms): %s", top[k].second.ms, static_cast<unsigned long long>(top[k].second.calls),
         top[k].second.max, top[k].first.c_str());
  }
  for (const std::string& text : t->watched) {
    bool ran = false;
    for (size_t k = 0; k < top.size(); ++k) {
      if (top[k].first.find(text) == std::string::npos) continue;
      ran = true;
      if (k < 12) continue;  // listed above
      logf("gpu timing:   %8.1f ms in %5llu calls (longest %.1f ms, %.3f ms a call): %s (watched)", top[k].second.ms,
           static_cast<unsigned long long>(top[k].second.calls), top[k].second.max, top[k].second.ms / static_cast<double>(top[k].second.calls),
           top[k].first.c_str());
    }
    if (!ran) logf("gpu timing:   no call of %s in this report (watched)", text.c_str());
  }
  t->totals.clear();
  t->lost = 0;
  t->since = now;
}

// AMERICAS_INDIRECT_TRACE=1 (diagnosis): each ExecuteIndirect's first record and count as the GPU
// runs them (after the argument copy and its caps), copied into readback memory in a ring of
// slots; the CPU can still read them after the device is lost, and the device-lost report lists
// the latest (DRED's markers name each call's slot). A slot the GPU never reached keeps 0xEE bytes.
struct IndirectTrace {
  static constexpr uint32_t kSlots = 65536, kSlotBytes = 64, kRecordBytes = 48;
  ComPtr<ID3D12Resource> buffer;
  uint8_t* p = nullptr;
  std::mutex lock;
  uint64_t next = 0;
  std::vector<std::string> names = std::vector<std::string>(kSlots);
};

IndirectTrace* indirect_trace() {
  static IndirectTrace* const made = []() -> IndirectTrace* {
    if (!GetEnvironmentVariableA("AMERICAS_INDIRECT_TRACE", nullptr, 0)) return nullptr;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    auto* t = new IndirectTrace;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = uint64_t{IndirectTrace::kSlots} * IndirectTrace::kSlotBytes;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&t->buffer))) ||
        FAILED(t->buffer->Map(0, nullptr, reinterpret_cast<void**>(&t->p)))) {
      logf("gpu: no indirect trace buffer");
      return nullptr;
    }
    t->buffer->SetName(L"indirect trace");
    std::memset(t->p, 0xEE, static_cast<size_t>(b.Width));
    present::set_loss_reporter([] {
      IndirectTrace* tr = indirect_trace();
      if (!tr) return;
      std::lock_guard g(tr->lock);
      const auto reached_at = [&](uint64_t n) {
        const uint8_t* q = tr->p + (n % IndirectTrace::kSlots) * IndirectTrace::kSlotBytes;
        uint32_t w0, w12;
        std::memcpy(&w0, q, 4);
        std::memcpy(&w12, q + 48, 4);
        return w0 != 0xEEEEEEEEu || w12 != 0xEEEEEEEEu;
      };
      // Where the GPU stopped: the newest call it reached and the oldest it did not, in the ring
      // (a hang leaves every submission queued behind it unreached: run diag-hang-water-fps's last
      // 48 calls were all unreached, 138 submissions behind the stopped one). The calls DRED's
      // markers name, and 16 on each side of those two, are listed.
      const uint64_t oldest = tr->next > IndirectTrace::kSlots ? tr->next - IndirectTrace::kSlots : 0;
      uint64_t newest_reached = UINT64_MAX, oldest_unreached = UINT64_MAX;
      for (uint64_t n = tr->next; n-- > oldest;) {
        if (reached_at(n)) {
          newest_reached = n;
          break;
        }
      }
      for (uint64_t n = oldest; n < tr->next; ++n) {
        if (!reached_at(n)) {
          oldest_unreached = n;
          break;
        }
      }
      const auto text = [](uint64_t n) { return n == UINT64_MAX ? std::string("none") : std::to_string(n); };
      logf("gpu: indirect trace: %llu calls; the newest the GPU reached %s, the oldest it did not %s (first record x y z ..., then "
           "the count the GPU ran)",
           static_cast<unsigned long long>(tr->next), text(newest_reached).c_str(), text(oldest_unreached).c_str());
      std::vector<uint64_t> calls = present::dred_named_traces();
      std::erase_if(calls, [&](uint64_t n) { return n >= tr->next || n < oldest; });
      if (!calls.empty()) logf("gpu: indirect trace: %zu calls DRED's markers name", calls.size());
      for (const uint64_t at : {newest_reached, oldest_unreached}) {
        if (at == UINT64_MAX) continue;
        for (uint64_t n = std::max(at, oldest + 16) - 16; n < std::min(at + 17, tr->next); ++n) calls.push_back(n);
      }
      std::sort(calls.begin(), calls.end());
      calls.erase(std::unique(calls.begin(), calls.end()), calls.end());
      for (const uint64_t n : calls) {
        const uint32_t slot = static_cast<uint32_t>(n % IndirectTrace::kSlots);
        uint32_t w[IndirectTrace::kSlotBytes / 4];
        std::memcpy(w, tr->p + uint64_t{slot} * IndirectTrace::kSlotBytes, sizeof w);
        const bool reached = reached_at(n);
        logf("gpu: indirect trace %llu (slot %u) %s: %s", static_cast<unsigned long long>(n), slot, tr->names[slot].c_str(),
             reached ? (std::to_string(w[0]) + " " + std::to_string(w[1]) + " " + std::to_string(w[2]) + " " + std::to_string(w[3]) + " " +
                        std::to_string(w[4]) + ", count " + std::to_string(w[12]))
                           .c_str()
                     : "not reached");
      }
    });
    logf("gpu: indirect trace on (%u slots)", IndirectTrace::kSlots);
    return t;
  }();
  return present::gpu_generation() == 0 ? made : nullptr;  // diagnosis: the first device only
}

// Every 5 s with AMERICAS_INDIRECT_TRACE: the ExecuteIndirect calls the GPU ran since, by kind
// (C dispatch, M mesh, I indexed draw, D draw), with how many ran a count of 0 (nothing drawn) and
// the calls named most among those: a GPU-driven frame whose culling finds nothing draws nothing.
void report_indirect() {
  IndirectTrace* t = indirect_trace();
  if (!t) return;
  static uint64_t reported = 0, at_tick = 0;
  const uint64_t now = GetTickCount64();
  if (now - at_tick < 5000) return;
  at_tick = now;
  std::lock_guard g(t->lock);
  // Calls more than 512 back are run (or never will be); the ring holds kSlots.
  const uint64_t end = t->next > 512 ? t->next - 512 : 0;
  if (end + IndirectTrace::kSlots < t->next || reported + IndirectTrace::kSlots < end) reported = end > IndirectTrace::kSlots ? end - IndirectTrace::kSlots + 512 : 0;
  struct Tally { uint64_t calls = 0, zero = 0, unreached = 0, total = 0, empty = 0; };
  std::map<char, Tally> by;
  std::map<std::string, uint64_t> zero_names, watched_names;
  for (uint64_t n = reported; n < end; ++n) {
    const uint32_t slot = static_cast<uint32_t>(n % IndirectTrace::kSlots);
    uint32_t w[IndirectTrace::kSlotBytes / 4];
    std::memcpy(w, t->p + uint64_t{slot} * IndirectTrace::kSlotBytes, sizeof w);
    const std::string& name = t->names[slot];
    Tally& y = by[name.empty() ? '?' : name[0]];
    ++y.calls;
    if (w[12] == 0xEEEEEEEEu) {
      ++y.unreached;
      continue;
    }
    y.total += w[12];
    // The first record draws nothing: no mesh groups, no vertices or instances, no groups.
    const char kind = name.empty() ? '?' : name[0];
    const bool empty = kind == 'M' ? w[0] == 0 : kind == 'C' ? (w[0] == 0 || w[1] == 0 || w[2] == 0) : (w[0] == 0 || w[1] == 0);
    if (w[12] != 0 && empty) {
      ++y.empty;
      ++zero_names["(empty first record" + (kind == 'D' || kind == 'I' ? ": " + std::to_string(w[0]) + " " + std::to_string(w[1]) : std::string()) +
                   ") " + name.substr(0, 110)];
    } else if (w[12] != 0 && kind == 'D') {
      ++zero_names["(drawing: " + std::to_string(w[0]) + " vertices x " + std::to_string(w[1]) + ") " + name.substr(0, 110)];
    }
    if (w[12] == 0) {
      ++y.zero;
      ++zero_names[name.substr(0, 50)];
    }
    // Every call by its first record and count (AMERICAS_WATCH_INDIRECT picks from these).
    ++watched_names["(" + std::to_string(w[0]) + " " + std::to_string(w[1]) + " " + std::to_string(w[2]) + ", count " + std::to_string(w[12]) + ") " +
                    name.substr(0, 110)];
  }
  reported = end;
  std::string line;
  for (const auto& [k, y] : by) {
    line += std::string(line.empty() ? "" : "; ") + k + ": " + std::to_string(y.calls) + " calls, " + std::to_string(y.zero) + " with count 0, " +
            std::to_string(y.unreached) + " not reached, " + std::to_string(y.empty) + " whose first record is empty, " + std::to_string(y.total) +
            " records in all";
  }
  if (!line.empty()) logf("gpu: indirect calls in 5 s: %s", line.c_str());
  std::vector<std::pair<uint64_t, std::string>> top;
  for (const auto& [name, n] : zero_names) top.emplace_back(n, name);
  std::sort(top.rbegin(), top.rend());
  for (size_t k = 0; k < top.size() && k < 16; ++k) logf("gpu:   count 0 %llu times: %s", static_cast<unsigned long long>(top[k].first), top[k].second.c_str());
  // AMERICAS_WATCH_INDIRECT=<text>[+<text>...] (diagnosis): every call whose name holds one of
  // the texts, whatever its rank, drawn or empty.
  static const std::vector<std::string> watch = [] {
    std::vector<std::string> out;
    char w[256] = {};
    if (!GetEnvironmentVariableA("AMERICAS_WATCH_INDIRECT", w, sizeof w)) return out;
    std::string s = w;
    for (size_t at = 0; at <= s.size();) {
      const size_t end = std::min(s.find_first_of("+,", at), s.size());
      if (end > at) out.push_back(s.substr(at, end - at));
      at = end + 1;
    }
    return out;
  }();
  for (const auto& [name, n] : watched_names) {
    for (const std::string& text : watch) {
      if (name.find(text) != std::string::npos) {
        logf("gpu:   watched: %llu times: %s", static_cast<unsigned long long>(n), name.c_str());
        break;
      }
    }
  }
}

// Copies the call's first record (up to 48 bytes) and its count into the next slot; the slot's
// number, or -1 without a trace.
template <class Name>
int trace_indirect(ID3D12GraphicsCommandList* list, ID3D12Resource* args, uint64_t at, uint64_t records, Name&& name) {
  IndirectTrace* t = indirect_trace();
  if (!t) return -1;
  uint32_t slot;
  uint64_t n;
  {
    std::lock_guard g(t->lock);
    n = t->next++;
    slot = static_cast<uint32_t>(n % IndirectTrace::kSlots);
    t->names[slot] = name();
    std::memset(t->p + uint64_t{slot} * IndirectTrace::kSlotBytes, 0xEE, IndirectTrace::kSlotBytes);
  }
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {args, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &b);
  const uint64_t base = uint64_t{slot} * IndirectTrace::kSlotBytes;
  list->CopyBufferRegion(t->buffer.Get(), base, args, at, std::min<uint64_t>(records, IndirectTrace::kRecordBytes));
  list->CopyBufferRegion(t->buffer.Get(), base + IndirectTrace::kRecordBytes, args, at + records, 4);
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  list->ResourceBarrier(1, &b);
  return static_cast<int>(n);
}

void watch_writes_from(uint64_t address);

void skip_indirect(const char* why) {
  ++g_indirect_skipped;
  note_skip("ExecuteIndirect not run (see its log line)");
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) logf("gpu: an ExecuteIndirect not run: %s", why);
}

// An ExecuteIndirect (command `command`) before its argument copy: the host signature of its
// argument type and stride, its records' and count's title addresses, the room its copy takes.
IndirectCall prepare_indirect(const Command& c, uint32_t command) {
  IndirectCall k;
  k.command = command;
  uint32_t arguments = 0;
  if (!command_signature_shape(reinterpret_cast<const void*>(c.a[0]), &k.stride, &k.type, &arguments)) {
    k.why = "not a command signature of ours";
    return k;
  }
  uint32_t size;
  switch (k.type) {
    case 0: k.host_type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, size = 16; break;
    case 1: k.host_type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, size = 20; break;
    case 2:
    case 105: k.host_type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, size = 12; break;
    case 10: k.host_type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH, size = 12; break;
    default: {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: ExecuteIndirect with argument type %u (%u arguments): not run", k.type, arguments);
      k.why = "an argument type we do not run";
      return k;
    }
  }
  if (arguments != 1 || k.stride < size || (k.stride & 3)) {
    k.why = "a signature of several arguments";
    return k;
  }
  k.max = static_cast<uint32_t>(c.a[1]);
  if (!k.max) return k;  // nothing to run
  D3D12_RESOURCE_DESC d{};
  if (!resource_memory(reinterpret_cast<const void*>(c.a[2]), &d, &k.source) || !k.source) {
    k.why = "its argument buffer is not a resource of ours";
    return k;
  }
  k.source += c.a[3];
  if (c.a[4]) {
    if (!resource_memory(reinterpret_cast<const void*>(c.a[4]), &d, &k.count_source) || !k.count_source) {
      k.why = "its count buffer is not a resource of ours";
      return k;
    }
    k.count_source += c.a[5];
  }
  k.records = uint64_t{k.stride} * k.max;
  if (k.records > (uint64_t{16} << 20)) {
    k.why = "over 16 MiB of arguments";
    return k;
  }
  k.signature = host_signature(k.host_type, k.stride);
  if (!k.signature || !present::host_gpu()) {
    k.why = "no host signature";
    return k;
  }
  k.kind = k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW           ? 1u
           : k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 2u
           : k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH     ? 3u
                                                                      : 4u;
  k.need = (k.records + 4 + 255) & ~uint64_t{255};  // records, then the count, 256-byte aligned
  k.ok = true;
  return k;
}

// Room for `need` bytes in the allocator's argument buffer, which its lists' calls take one after
// another (from the start again at its reset): their offset, or UINT64_MAX without a buffer.
uint64_t indirect_room(HostAllocator& a, uint64_t need) {
  if (!a.indirect || a.indirect_used + need > a.indirect->GetDesc().Width) {
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return UINT64_MAX;
    const uint64_t size_now = a.indirect ? a.indirect->GetDesc().Width : 0;
    // From 64 KiB (a buffer's placement size), doubling: each allocator keeps its own, the lists
    // recorded from it one after another (run 1203-0755, an allocator per host list: 403 of them,
    // 606 MiB of video memory at a 1 MiB start; most lists need a few KiB of arguments).
    const uint64_t grow = std::max<uint64_t>({uint64_t{64} << 10, size_now * 2, need});
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = grow;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    b.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> r;
    if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r)))) {
      return UINT64_MAX;
    }
    ledger_track(MemoryKind::Scratch, r.Get(), 0, 0, "indirect arguments");
    if (a.indirect) a.indirect_retired.push_back(a.indirect);
    a.indirect = r;
    a.indirect_used = 0;
  }
  const uint64_t at = a.indirect_used;
  a.indirect_used += need;
  return at;
}

void forward_now(CommandList* l, Command& c);

// The commands held behind a barrier segment's first ExecuteIndirect (forward), given to the
// host list as the segment ends. The held calls' arguments are copied first, in one batch, with
// one barrier from the copies' writes to the calls' reads, then the held commands run in order.
// Per call, a copy and its barrier were a drain of the GPU at each of ~3,100 calls a frame in the
// world, against ~840 title barriers (issue #12). The batch reads title memory earlier in the
// segment than the calls do: what the title wrote there for them is ordered by its barrier before
// the segment (the console's command processor reads them at the call, with no wait of its own
// for the work just before it).
void flush_held(CommandList* l) {
  HostList& h = l->host;
  if (h.held.empty()) return;
  std::vector<uint32_t> held;
  held.swap(h.held);  // (the held commands' own forwarding holds nothing)
  h.calls.clear();
  h.next_call = 0;
  ID3D12GraphicsCommandList* list = host_begin(l);
  ID3D12Resource* args = nullptr;
  bool legacy = false;
  if (list) {
    uint64_t timed = cpu_timing_start();
    uint64_t need = 0;
    for (const uint32_t i : held) {
      if (l->rec.commands[i].op != kExecuteIndirect) continue;
      h.calls.push_back(prepare_indirect(l->rec.commands[i], i));
      if (h.calls.back().ok) need += h.calls.back().need;
    }
    const char* why = nullptr;
    if (need) {
      const uint64_t at = indirect_room(*h.lease.get(), need);
      const D3D12_GPU_VIRTUAL_ADDRESS table = at != UINT64_MAX ? set_heaps(h, list) : 0;
      if (at == UINT64_MAX) why = "no argument buffer";
      else if (!table) why = "no binding table";
      if (!why) {
        args = h.lease.get()->indirect.Get();
        uint64_t next = at;
        for (IndirectCall& k : h.calls) {
          if (!k.ok) continue;
          k.at = next, k.to = args;
          next += k.need;
        }
        h.compute_bound = false, h.native_compute_root = nullptr;  // the copies bind the split root signature; the next dispatch binds its own
        cpu_timing_stop(kCpuIndirectSetup, timed);
        timed = cpu_timing_start();
        const int64_t gpu_timed = timing_begin(list, [] { return std::string("ours: indirect arguments' copy"); });
        std::vector<IndirectCopy> copies;
        for (const IndirectCall& k : h.calls) {
          if (k.ok) copies.push_back({k.source, k.records, k.count_source, k.at, k.max, k.stride, k.kind});
        }
        if (!copy_indirect_arguments(list, table, args, copies.data(), copies.size())) why = "no copy program";
        timing_end(list, gpu_timed);
        cpu_timing_stop(kCpuIndirectCopy, timed);
      }
    }
    if (why) {
      for (IndirectCall& k : h.calls) {
        if (k.ok) k.ok = false, k.why = why;
      }
      args = nullptr;
    }
    if (args) {
      // With enhanced barriers, from the copies (compute) to the indirect reads: each call's
      // arguments take a region of the allocator's buffer no other call in its lists takes (the
      // buffer is used again only after the allocator's reset, the GPU done with them), so no
      // barrier back is needed. Legacy barriers: the whole buffer to INDIRECT_ARGUMENT, and back
      // after the held commands.
      ComPtr<ID3D12GraphicsCommandList7> l7;
      if (host_enhanced_barriers() && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7)))) {
        D3D12_BUFFER_BARRIER b{};
        b.SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        b.SyncAfter = D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
        b.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        b.AccessAfter = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
        b.pResource = args;
        b.Offset = 0;  // (D3D12 takes buffer barriers on the whole buffer only: a range removed the device,
        b.Size = UINT64_MAX;  // DXGI_ERROR_INVALID_CALL, run 1216-0507)
        D3D12_BARRIER_GROUP g{};
        g.Type = D3D12_BARRIER_TYPE_BUFFER;
        g.NumBarriers = 1;
        g.pBufferBarriers = &b;
        l7->Barrier(1, &g);
      } else {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {args, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        list->ResourceBarrier(1, &b);
        legacy = true;
      }
    }
  }
  for (const uint32_t i : held) forward_now(l, l->rec.commands[i]);
  if (legacy && h.open && h.list.Get() == list) {  // (the held commands hold no wait: the same host list)
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {args, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &b);
  }
  h.calls.clear();
  h.next_call = 0;
}

// ExecuteIndirect (command `at`), its arguments copied by its segment's batch (flush_held): the
// host call, set up as a direct draw or dispatch is.
void execute_indirect(HostList& h, ID3D12GraphicsCommandList* list, const Command& c, uint32_t at) {
  while (h.next_call < h.calls.size() && h.calls[h.next_call].command < at) ++h.next_call;
  if (h.next_call >= h.calls.size() || h.calls[h.next_call].command != at) return skip_indirect("not prepared (not held)");
  const IndirectCall& k = h.calls[h.next_call++];
  if (!k.ok) {
    if (k.why) skip_indirect(k.why);
    return;
  }
  const char* kind_tag = k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH        ? "C "
                         : k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH ? "M "
                         : k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED  ? "I "
                                                                                     : "D ";
  const int traced = trace_indirect(list, k.to, k.at, k.records, [&] {
    return kind_tag + (k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ? compute_marker_of(h.pipeline).substr(0, 16)
                                                                            : describe_pipeline(h.pipeline).substr(0, 110));
  });
  Indirect ind;
  ind.signature = k.signature;
  ind.max = k.max;
  ind.arguments = k.to;
  ind.offset = k.at;
  ind.count = k.to;
  ind.count_offset = k.at + k.records;
  {
    // What it runs, with its arguments as the CPU sees them now (the GPU writes them; these are
    // the last ones it wrote): in DRED's breadcrumbs, and the first few of each kind logged. The
    // text only where it goes (built at every call, under one lock for the count of each kind,
    // it held every recording thread's ExecuteIndirect in turn).
    static std::atomic<int> told[128] = {};
    std::atomic<int>& said = told[std::min<uint32_t>(k.type, 127)];
    const bool tell = said.load(std::memory_order_relaxed) < 6 && said.fetch_add(1, std::memory_order_relaxed) < 6;
    // AMERICAS_WATCH_DRAW: the watched pipelines' argument and count addresses (title memory),
    // for "who writes them".
    static const std::string watch = [] {
      char w[64] = {};
      return GetEnvironmentVariableA("AMERICAS_WATCH_DRAW", w, sizeof w) ? std::string(w) : std::string();
    }();
    static std::atomic<int> watched{0};
    const bool watching = !watch.empty() && watched.load(std::memory_order_relaxed) < 48 && describe_pipeline(h.pipeline).find(watch) != std::string::npos;
    if (present::dred_enabled() || tell || watching) {
      const uint64_t named = cpu_timing_start();
      struct Stop {
        uint64_t t0;
        ~Stop() { cpu_timing_stop(kCpuIndirectNames, t0); }
      } stop{named};
      uint32_t words[8] = {};
      guarded_copy(words, reinterpret_cast<const void*>(k.source), std::min<uint32_t>(k.stride, sizeof words));
      char text[256];
      // (A dispatch's program by its marker: the pipeline's blocks name no program.)
      const std::string what = describe_pipeline(h.pipeline).substr(0, 120) +
                               (k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ? " program " + compute_marker_of(h.pipeline).substr(0, 16) : std::string());
      std::snprintf(text, sizeof text, "type %u, %s, arguments %u %u %u %u %u%s", k.type, what.c_str(),
                    words[0], words[1], words[2], words[3], words[4], traced >= 0 ? (", trace " + std::to_string(traced)).c_str() : "");
      // Named as its ExecuteIndirect is recorded (record_indirect). DRED keeps no marker text on
      // this PC: operations are named by their place in the list (no SetMarker, which cost each
      // indirect call a wide copy of its name and a host call; run 105, docs/notes/frame-time.md).
      if (present::dred_enabled()) ind.name = text;
      if (tell) logf("gpu: ExecuteIndirect %s", text);
      if (watching && watched.fetch_add(1, std::memory_order_relaxed) < 48) {
        uint32_t count_now = 0;
        if (k.count_source) guarded_copy(&count_now, reinterpret_cast<const void*>(k.count_source), 4);
        logf("gpu: watched ExecuteIndirect: arguments at 0x%llx (stride %u, max %u), count at 0x%llx (now %u); %s",
             static_cast<unsigned long long>(k.source), k.stride, k.max, static_cast<unsigned long long>(k.count_source), count_now, text);
        watch_writes_from(k.source);  // AMERICAS_WATCH_WRITES=draw: these arguments
      }
    }
  }
  const uint64_t before = t_work_run;
  if (k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) dispatch(h, list, c, &ind);
  else if (k.host_type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) mesh_draw(h, list, c, &ind);
  else draw(h, list, c, &ind);
  if (t_work_run != before) ++g_indirect_run;
  else ++g_indirect_skipped;  // its pipeline is not there yet (counted with the draws and dispatches)
}

// The host call for a command, made as the title makes the console one.
void forward(CommandList* l, Command& c);

// The latest command setting each piece of state a new host list lacks (HostList::last_*).
void note_state(HostList& h, const Command& c, uint32_t index) {
  const uint32_t n = index + 1;
  switch (c.op) {
    case kSetRenderTargets: h.last_targets = n; break;
    case kSetViewports: h.last_viewports = n; break;
    case kSetScissorRects: h.last_scissors = n; break;
    case kSetPrimitiveTopology: h.last_topology = n; break;
    case kSetBlendFactor: h.last_blend = n; break;
    case kSetStencilRef: h.last_stencil = n; break;
    case kSetIndexBuffer: h.last_index = n; break;
    case kSetVertexBuffers: {
      const uint64_t start = c.a[0], count = c.a[1];
      for (uint64_t s = start; s < start + count && s < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++s) h.vertex_slots[s] = n;
      break;
    }
    default: break;
  }
}

void forget_state(HostList& h) {
  h.last_targets = h.last_viewports = h.last_scissors = h.last_topology = h.last_blend = h.last_stencil = h.last_index = 0;
  std::fill(std::begin(h.vertex_slots), std::end(h.vertex_slots), 0u);
}

// The state set so far given to the part just begun (its host list inherits nothing); the
// pipeline, root signatures, arguments and heaps are set by its first draw or dispatch.
void replay_state(CommandList* l) {
  HostList& h = l->host;
  std::vector<uint32_t> again;
  for (const uint32_t n : {h.last_targets, h.last_viewports, h.last_scissors, h.last_topology, h.last_blend, h.last_stencil, h.last_index}) {
    if (n) again.push_back(n - 1);
  }
  std::vector<uint32_t> slots;
  for (const uint32_t n : h.vertex_slots) {
    if (n && std::find(slots.begin(), slots.end(), n - 1) == slots.end()) slots.push_back(n - 1);
  }
  std::sort(slots.begin(), slots.end());  // in their order: a later one wins its slots
  again.insert(again.end(), slots.begin(), slots.end());
  for (const uint32_t i : again) {
    if (i < l->rec.commands.size()) forward(l, l->rec.commands[i]);
  }
}

// A memory-value wait recorded: the host list so far is closed as a part of its own, and the
// title's calls record into a new one, which runs once the wait is met (Part).
void queries_pause(CommandList* l);

void cut_at_wait(CommandList* l) {
  HostList& h = l->host;
  const uint32_t at = static_cast<uint32_t>(l->rec.commands.size() - 1);
  Part p;
  p.from = h.part_from;
  p.to = at;
  p.gate = h.gate;
  queries_pause(l);
  if (h.open) host_close(h);
  if (h.ready) {
    p.host = std::move(h.list);
    p.lease = std::move(h.lease);
    p.epoch = h.epoch;
    p.dispatched = std::move(h.dispatched);
    p.wrote = std::move(h.wrote);
    p.generation = h.generation;
    h.ready = false;
  }
  h.parts.push_back(std::move(p));
  h.part_from = at + 1;
  h.gate = at;
  h.replay = true;
  static std::atomic<uint64_t> cuts{0};
  if (cuts.fetch_add(1, std::memory_order_relaxed) < 4) logf("d3d12x: a list is cut at a memory-value wait (%zu parts so far)", h.parts.size() + 1);
}

// Diagnosis for memory-value waits not met: where the writes of each address were recorded, and
// what became of their lists (closed, executed, held by their queue, submitted), by tick. Logged
// with a wait that is let go (log_unmet_wait).
struct WriterNote {
  uint64_t value;
  const void* list;
  uint64_t generation;  // the list's recording (Reset to Reset)
  uint64_t recorded;
};
struct ListNote {
  uint64_t generation = 0, closed = 0, executed = 0, held = 0, submitted = 0;
  uint32_t parts_sent = 0;
};
std::mutex g_notes_lock;
std::unordered_map<uint64_t, std::deque<WriterNote>> g_writer_notes;
std::unordered_map<const void*, ListNote> g_list_notes;

void note_list(const void* list, uint64_t ListNote::*field) {
  std::lock_guard g(g_notes_lock);
  g_list_notes[list].*field = GetTickCount64();
}

void note_recorded_write(const void* list, uint64_t address, uint64_t value) {
  std::lock_guard g(g_notes_lock);
  auto& d = g_writer_notes[address];
  d.push_back({value, list, g_list_notes[list].generation, GetTickCount64()});
  while (d.size() > 4) d.pop_front();
}

std::string describe_writers(uint64_t address) {
  std::lock_guard g(g_notes_lock);
  auto it = g_writer_notes.find(address);
  if (it == g_writer_notes.end()) return "; no list recorded a write there";
  const uint64_t now = GetTickCount64();
  std::string text;
  const auto ago = [now](uint64_t t) { return t ? std::to_string(now - t) + " ms ago" : std::string("never"); };
  for (const WriterNote& w : it->second) {
    const ListNote& n = g_list_notes[w.list];
    text += "; value " + std::to_string(w.value) + " recorded " + ago(w.recorded) + " in list " + hex(reinterpret_cast<uint64_t>(w.list));
    if (n.generation != w.generation) {
      text += " (reset since)";
      continue;
    }
    text += ": closed " + ago(n.closed) + ", executed " + ago(n.executed) + (n.held ? " (held, " + ago(n.held) + ")" : "") + ", submitted " +
            ago(n.submitted) + " (" + std::to_string(n.parts_sent) + " parts)";
  }
  return text;
}

// AMERICAS_WATCH_WRITES=<hex address> (diagnosis, with AMERICAS_DEBUG_BUFFER=1): after each
// command the host runs that can write memory (draws, dispatches, ExecuteIndirect, copies, fills,
// clears), the GPU copies 64 bytes at that address into a ring of 128-byte slots in the debug
// buffer's upper half, with the slot's number after them. Every 5 s the commands after which the
// bytes changed are logged in recording order: "who writes this".
struct WatchWrites {
  static constexpr uint64_t kRing = kDebugBuffer + kDebugBytes / 2, kSlots = kDebugBytes / 2 / 128, kWords = 16;
  uint64_t address = 0;
  uint64_t like_width = 0;
  uint32_t like_height = 0, like_format = 0;
  bool texture = false;  // AMERICAS_WATCH_TEXTURE: the GPU's texture at `address`, its first 64 texel bytes
  std::mutex lock;
  uint64_t next = 0, reported = 0;
  uint32_t last[kWords] = {};
  bool any = false;
  std::vector<std::string> names = std::vector<std::string>(kSlots);
  // Each slot's list: lists are recorded side by side, so a change is told against the same
  // list's command before it (a list's commands run in order); the list's first is not told.
  std::vector<const void*> lists = std::vector<const void*>(kSlots);
  std::map<const void*, std::array<uint32_t, kWords>> last_of;
};

WatchWrites* watch_writes() {
  static WatchWrites* const made = []() -> WatchWrites* {
    // AMERICAS_WATCH_TEXTURE=<hex> (diagnosis, with AMERICAS_DEBUG_BUFFER=1): the same for the
    // texture the GPU writes whose memory starts there: its first 64 bytes of texels (16 x 4
    // texels of one byte, 4 x 4 of four, ...), copied on the GPU after every command.
    char text[32] = {};
    bool texture = false;
    if (!GetEnvironmentVariableA("AMERICAS_WATCH_WRITES", text, sizeof text)) {
      if (!GetEnvironmentVariableA("AMERICAS_WATCH_TEXTURE", text, sizeof text)) return nullptr;
      texture = true;
    }
    auto* w = new WatchWrites;
    w->address = std::strtoull(text, nullptr, 16);
    // A texture named by its size and console format instead ("20x12f62": its address changes
    // from run to run).
    if (texture && std::strchr(text, 'x') && std::strchr(text, 'f')) {
      w->like_width = std::strtoull(text, nullptr, 10);
      w->like_height = static_cast<uint32_t>(std::strtoul(std::strchr(text, 'x') + 1, nullptr, 10));
      w->like_format = static_cast<uint32_t>(std::strtoul(std::strchr(text, 'f') + 1, nullptr, 10));
      w->address = 1;  // watched from the start
    }
    w->texture = texture;
    logf("gpu: watching the writes to 0x%llx (needs AMERICAS_DEBUG_BUFFER=1; 0: the first ExecuteIndirect AMERICAS_WATCH_DRAW names)",
         static_cast<unsigned long long>(w->address));
    return w;
  }();
  return present::gpu_generation() == 0 ? made : nullptr;  // diagnosis: the first device only
}

void watch_writes_from(uint64_t address) {
  WatchWrites* w = watch_writes();
  if (!w) return;
  std::lock_guard g(w->lock);
  if (w->address) return;
  w->address = address;
  logf("gpu: watching the writes to 0x%llx from now", static_cast<unsigned long long>(address));
}

void watch_writes_after(CommandList* l, const Command& c) {
  WatchWrites* w = watch_writes();
  if (!w || !w->address || !debug_buffer_ready()) return;
  switch (c.op) {
    case kCopyBufferRegion:
    case kCopyResource:
    case kCopyMemoryToMemory:
    case kFillMemory32:
    case kCopyTextureRegion:
    case kDrawInstanced:
    case kDrawIndexedInstanced:
    case kDispatch:
    case 80:
    case 129:
    case kClearUavUint:
    case kClearUavFloat:
    case kExecuteIndirect: break;
    default: return;
  }
  HostList& h = l->host;
  if (!h.open || !h.list || present::gpu_lost() || h.generation != present::gpu_generation()) return;
  std::lock_guard g(w->lock);
  const uint64_t n = w->next;
  const uint64_t slot = w->kRing + (n % WatchWrites::kSlots) * 128;
  if (w->texture) {
    // Looked up again every 1024 commands (the lookup walks every host texture).
    static ID3D12Resource* tex = nullptr;
    static uint64_t looked = 0;
    if (!tex || n - looked >= 1024) {
      D3D12_RESOURCE_DESC td{};
      tex = w->like_width ? host_texture_like(w->like_width, w->like_height, w->like_format) : host_texture_at(w->address, &td);
      looked = n;
    }
    if (!tex) return;
    const D3D12_RESOURCE_DESC hd = tex->GetDesc();
    const uint32_t eb = std::max<uint32_t>(format_size(hd.Format).bytes, 1);
    TexelCopy t;
    t.source = tex;
    t.element_bytes = eb;
    t.width = std::min<uint32_t>(static_cast<uint32_t>(hd.Width), std::max<uint32_t>(16 / eb, 1));
    t.rows = std::min<uint32_t>(hd.Height, 4);
    t.depth = 1;
    t.to = slot;
    t.row_pitch = 16;
    t.slice_pitch = 64;
    if (!gpu_copy_texels(h, h.list.Get(), t)) return;
  } else if (!gpu_copy_memory(h, h.list.Get(), slot, w->address, WatchWrites::kWords * 4, false, 0)) {
    return;
  }
  gpu_copy_memory(h, h.list.Get(), slot + WatchWrites::kWords * 4, 0, 4, true, static_cast<uint32_t>(n + 1));
  const bool runs = c.op == kDrawInstanced || c.op == kDrawIndexedInstanced || c.op == 129 || c.op == kExecuteIndirect || c.op == kDispatch ||
                    c.op == 80;
  w->lists[n % WatchWrites::kSlots] = l;
  w->names[n % WatchWrites::kSlots] = std::string(op_name(c.op)) + " " + (runs ? describe_pipeline(h.pipeline).substr(0, 110) : std::string());
  ++w->next;
}

// Every 5 s: the commands after which the watched bytes changed (slots the GPU has written).
void report_watch_writes() {
  WatchWrites* w = watch_writes();
  if (!w || !debug_buffer_ready()) return;
  static uint64_t at_tick = 0;
  const uint64_t now = GetTickCount64();
  if (now - at_tick < 5000) return;
  at_tick = now;
  std::lock_guard g(w->lock);
  if (w->next - w->reported > WatchWrites::kSlots) w->reported = w->next - WatchWrites::kSlots;
  int told = 0;
  uint64_t n = w->reported;
  for (; n < w->next; ++n) {
    const auto* q = reinterpret_cast<const volatile uint32_t*>(w->kRing + (n % WatchWrites::kSlots) * 128);
    if (q[WatchWrites::kWords] != static_cast<uint32_t>(n + 1)) {
      if (w->next - n < 8192) break;  // not run yet: from here next time
      continue;                       // long recorded and not run (a list never executed): skipped
    }
    std::array<uint32_t, WatchWrites::kWords> now_words{};
    for (uint32_t k = 0; k < WatchWrites::kWords; ++k) now_words[k] = q[k];
    const void* list = w->lists[n % WatchWrites::kSlots];
    auto before = w->last_of.find(list);
    const bool changed = before != w->last_of.end() && before->second != now_words;
    w->last_of[list] = now_words;
    if (changed) {
      w->any = true;
      if (told++ < 64) {
        std::string words;
        for (uint32_t k = 0; k < WatchWrites::kWords; ++k) words += " " + std::to_string(q[k]);
        logf("gpu: watched 0x%llx is%s after command %llu: %s", static_cast<unsigned long long>(w->address), words.c_str(),
             static_cast<unsigned long long>(n), w->names[n % WatchWrites::kSlots].c_str());
      }
    }
  }
  w->reported = n;
}

void forward_command(CommandList* l, Command& c);

// AMERICAS_CPU_TIMING=1 (diagnosis; read every 4,096 commands, so the lab's `set` takes it): the
// CPU time of turning each kind of command into host work (forward) and of closing host lists,
// totalled and logged with the lab's replays (lab_cpu_report) or every 5 s.
struct CpuTiming {
  // After the commands' slots: host list closes, then (the lab's replays) list resets, list
  // closes as a whole, submissions; in each submission: the title's copies and value writes on
  // the host, the upkeep, the host queue's ExecuteCommandLists.
  static constexpr size_t kExtra = 7 + kCpuParts;  // the submissions' and the lab's, then the parts (cpu_timing.h)
  static constexpr size_t kSlots = kMaxSlots + kExtra;
  // Each thread adds to a block of its own, summed by the report: shared counters were cache lines
  // every timing thread took in turn at each add (two adds a timer, one for the switch's check, on
  // the recording threads at every bind, fill slot and command).
  struct Block {
    std::atomic<uint64_t> ticks[kSlots] = {}, calls[kSlots] = {};
  };
  std::mutex blocks_lock;
  std::vector<std::unique_ptr<Block>> blocks;  // never let go: a thread's sums outlive it
  std::atomic<uint64_t> since{0};
  Block& mine() {
    thread_local Block* b = nullptr;
    if (!b) {
      auto made = std::make_unique<Block>();
      b = made.get();
      std::lock_guard g(blocks_lock);
      blocks.push_back(std::move(made));
    }
    return *b;
  }
};
CpuTiming g_cpu_timing;
std::atomic<uint32_t> g_cpu_timing_on{0};
bool cpu_timing_on() {
  // The switch read again every 4,096 calls of each thread (a counter of its own: one shared by
  // all was a contended add at every command, timing on or off).
  thread_local uint32_t calls = 0;
  if ((calls++ & 4095u) == 0) {
    char v[4] = {};
    g_cpu_timing_on.store(GetEnvironmentVariableA("AMERICAS_CPU_TIMING", v, sizeof v) == 1 && v[0] == '1', std::memory_order_relaxed);
  }
  return g_cpu_timing_on.load(std::memory_order_relaxed) != 0;
}
uint64_t cpu_ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<uint64_t>(t.QuadPart);
}
void cpu_timing_add(size_t slot, uint64_t ticks) {
  CpuTiming::Block& b = g_cpu_timing.mine();
  b.ticks[slot].fetch_add(ticks, std::memory_order_relaxed);
  b.calls[slot].fetch_add(1, std::memory_order_relaxed);
}
void cpu_timing_report(bool now);

// Commands that may wait behind a held ExecuteIndirect (flush_held) until its barrier segment
// ends: draws, dispatches, further indirect calls and the state they take. Any other command
// (a barrier or sync, a copy, fill or clear, a value write or wait, a query, ...) ends the
// segment: the held commands go to the host list before it.
bool holdable(uint16_t op) {
  switch (op) {
    case kDrawInstanced:
    case kDrawIndexedInstanced:
    case kDispatch:
    case 80:
    case 129:  // DispatchMesh
    case kExecuteIndirect:
    case kSetPrimitiveTopology:
    case kSetViewports:
    case kSetScissorRects:
    case kSetBlendFactor:
    case kSetStencilRef:
    case kSetPipelineState:
    case kSetDescriptorHeaps:
    case kSetComputeRootSignature:
    case kSetGraphicsRootSignature:
    case kSetComputeRootDescriptorTable:
    case kSetGraphicsRootDescriptorTable:
    case kSetComputeRoot32BitConstant:
    case kSetGraphicsRoot32BitConstant:
    case kSetComputeRoot32BitConstants:
    case kSetGraphicsRoot32BitConstants:
    case kSetComputeRootCbv:
    case kSetGraphicsRootCbv:
    case kSetComputeRootSrv:
    case kSetGraphicsRootSrv:
    case kSetComputeRootUav:
    case kSetGraphicsRootUav:
    case kSetIndexBuffer:
    case kSetVertexBuffers:
    case kSetRenderTargets:
    case kSetMarker:
    case kBeginEvent:
    case kEndEvent:
    case kInsertGpuMarker:
    case kSetDepthBounds:
    case kSetPixelShaderZOrder:
    case kSetShadingRate:
    case kSetQuadSampleMask: return true;
    default: return false;
  }
}

// Lab replays that place commands in the GPU's order (taps, an op limit: t_op_rank) run each
// indirect call's batch at once, so each command is given to the host list where it stands.
thread_local bool t_hold_off = false;

// A command of the title's list, as it records it: given to the host list now, or held behind its
// barrier segment's first ExecuteIndirect (flush_held).
void forward(CommandList* l, Command& c) {
  present::GpuUse use;  // its host work (skipped while a lost device is replaced)
  HostList& h = l->host;
  const size_t at = static_cast<size_t>(&c - l->rec.commands.data());
  if (at < l->rec.commands.size() && (c.op == kExecuteIndirect || (!h.held.empty() && holdable(c.op)))) {
    h.held.push_back(static_cast<uint32_t>(at));
    if (t_hold_off) flush_held(l);
    return;
  }
  flush_held(l);
  forward_now(l, c);
}

void forward_now(CommandList* l, Command& c) {
  const uint64_t t0 = cpu_timing_on() || l->reset_at ? cpu_ticks() : 0;
  forward_command(l, c);
  watch_writes_after(l, c);
  if (l->reset_at && t0) l->ours += static_cast<int64_t>(cpu_ticks() - t0);
  if (t0 && cpu_timing_on()) {
    cpu_timing_add(std::min<size_t>(c.op, kMaxSlots - 1), cpu_ticks() - t0);
    cpu_timing_report(false);
  }
}

// BeginQuery(heap, type, index), EndQuery(heap, type, index) and ResolveQueryData(heap, type,
// first, count, buffer, offset) of occlusion queries (types 0 and 1, on a heap of ours that keeps
// answers): counted in segments (QuerySegments), their steps after command `at`. Other queries
// are answered when resolved (collect_writes).
void record_query(CommandList* l, const Command& c, uint32_t at) {
  const uint32_t type = static_cast<uint32_t>(c.a[1]);
  if (type > 1) return;
  std::shared_ptr<QueryAnswers> answers = query_answers(reinterpret_cast<const void*>(c.a[0]));
  if (!answers) return;
  const uint64_t size = answers->counts.size();
  if (c.op == kResolveQueryData) {
    D3D12_RESOURCE_DESC d{};
    uint64_t base = 0;
    const uint64_t first = c.a[2], count = c.a[3];
    if (!resource_memory(reinterpret_cast<const void*>(c.a[4]), &d, &base) || !base || first >= size || !count) return;
    auto step = std::make_shared<QueryStep>();
    step->kind = QueryStep::kResolved;
    step->answers = std::move(answers);
    step->first = static_cast<uint32_t>(first);
    step->count = static_cast<uint32_t>(std::min(count, size - first));
    step->binary = type == 1;
    step->address = base + c.a[5];
    l->rec.queries.emplace_back(at, std::move(step));
    return;
  }
  const uint32_t index = static_cast<uint32_t>(c.a[2]);
  if (index >= size) return;
  HostList& h = l->host;
  if (!host_begin(l)) return;  // no host GPU now: the query keeps its last answer
  segment_end(h, &l->rec, at);  // what the queries open before this one saw
  if (c.op == kBeginQuery) {
    auto step = std::make_shared<QueryStep>();
    step->kind = QueryStep::kBegun;
    step->queries.emplace_back(answers, index);
    l->rec.queries.emplace_back(at, std::move(step));
    h.queries_open.emplace_back(std::move(answers), index);
    g_queries_begun.fetch_add(1, std::memory_order_relaxed);
    uint64_t most = g_queries_open_most.load(std::memory_order_relaxed);
    while (h.queries_open.size() > most && !g_queries_open_most.compare_exchange_weak(most, h.queries_open.size())) {
    }
  } else {
    for (auto it = h.queries_open.begin(); it != h.queries_open.end(); ++it) {
      if (it->first == answers && it->second == index) {
        h.queries_open.erase(it);
        break;
      }
    }
  }
  segment_begin(h);
}

// Before a title list's host list closes (at a wait, its Close, its submission): the segment
// counting now is counted after the last command given to it.
void queries_pause(CommandList* l) {
  HostList& h = l->host;
  if (h.open && h.segment >= 0) segment_end(h, &l->rec, h.last_at);
}

void forward_command(CommandList* l, Command& c) {
  if (c.op == kWaitValue32 || c.op == kWaitValue64) {
    cut_at_wait(l);
    return;
  }
  const uint32_t at = static_cast<uint32_t>(&c - l->rec.commands.data());
  l->host.last_at = at;
  if (c.op == kBeginQuery || c.op == kEndQuery || c.op == kResolveQueryData) {
    record_query(l, c, at);
    return;
  }
  if ((c.op == kWriteValue32 || c.op == kWriteValue64) && c.a[0] >= 0x10000) {
    note_recorded_write(l, c.a[0], c.op == kWriteValue32 ? (c.a[1] & 0xFFFFFFFFu) : c.a[1]);
  }
  note_state(l->host, c, at);
  if (c.op == kSetDescriptorHeaps) {
    // The heaps' addresses, for programs that index them directly (user_data_sgprs); the host
    // list binds its own heaps (set_heaps).
    const uint8_t* data = data_of(l->rec, c);
    const uint64_t n = std::min<uint64_t>(c.a[0], 4);
    if (data && c.data_size >= n * sizeof(void*)) {
      for (uint64_t k = 0; k < n; ++k) {
        const void* heap = reinterpret_cast<const void* const*>(data)[k];
        uint32_t type = 0;
        uint64_t address = 0;
        if (descriptor_heap_address(heap, &type, &address) && type < 2) l->host.heap_address[type] = address;
      }
    }
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
      logf("d3d12x: SetDescriptorHeaps: resource heap at 0x%llx, sampler heap at 0x%llx",
           static_cast<unsigned long long>(l->host.heap_address[0]), static_cast<unsigned long long>(l->host.heap_address[1]));
    }
  }
  if (track(l->host, l->rec, c)) return;
  switch (c.op) {
    case kCopyBufferRegion:
    case kCopyResource:
    case kCopyMemoryToMemory:
    case kFillMemory32:
    case kCopyTextureRegion:
    case kDrawInstanced:
    case kDrawIndexedInstanced:
    case kDispatch:
    case 80:
    case 129:  // DispatchMesh
    case kClearUavUint:
    case kClearUavFloat:
    case kClearRenderTargetView:
    case kClearDepthStencilView:
    case kSetRenderTargets:
    case kSetViewports:
    case kSetScissorRects:
    case kSetPrimitiveTopology:
    case kSetBlendFactor:
    case kSetStencilRef:
    case kSetVertexBuffers:
    case kSetIndexBuffer:
    case kSyncTopOfPipe:
    case kSyncBottomOfPipe:
    case kBarrier:
    case kResourceBarrier:
    case kSetQuadSampleMask:
    case kExecuteIndirect: break;
    default: return;  // the rest (copies, queries, ...) is not run on the host yet
  }
  ID3D12GraphicsCommandList* list = host_begin(l);
  if (!list) return;
  if (l->host.replay) {
    l->host.replay = false;
    replay_state(l);
  }
  HostList& h = l->host;
  const Recording& r = l->rec;
  const uint8_t* data = data_of(r, c);
  switch (c.op) {
    case kClearRenderTargetView: {
      const GpuTimed timed(list, "title: target clears");
      const D3D12_CPU_DESCRIPTOR_HANDLE view = host_view(h, c.a[0], false);
      if (!view.ptr || c.data_size < 16) return;
      const UINT rects = static_cast<UINT>(c.a[2]);
      static const bool debug_clear = [] {
        char* v = nullptr;
        size_t n = 0;
        const bool on = _dupenv_s(&v, &n, "AMERICAS_DEBUG_PS") == 0 && v;
        std::free(v);
        return on;
      }();
      static const float kDebugColor[4] = {0.0f, 0.0f, 0.4f, 1.0f};  // AMERICAS_DEBUG_PS: clears show dark blue
      if (debug_clear && GetEnvironmentVariableA("AMERICAS_DEBUG_NOCLEAR", nullptr, 0)) return;
      list->ClearRenderTargetView(view, debug_clear ? kDebugColor : reinterpret_cast<const float*>(data),
                                  rects && c.data_size >= 16 + rects * 16 ? rects : 0,
                                  rects ? reinterpret_cast<const D3D12_RECT*>(data + 16) : nullptr);
      return;
    }
    case kClearDepthStencilView: {
      const GpuTimed timed(list, "title: depth clears");
      const D3D12_CPU_DESCRIPTOR_HANDLE view = host_view(h, c.a[0], true);
      if (!view.ptr) return;
      const UINT rects = data ? static_cast<UINT>(c.a[4]) : 0;
      list->ClearDepthStencilView(view, static_cast<D3D12_CLEAR_FLAGS>(c.a[1]), c.f[0], static_cast<UINT8>(c.a[3]), rects,
                                  rects ? reinterpret_cast<const D3D12_RECT*>(data) : nullptr);
      return;
    }
    case kSetRenderTargets: {
      const UINT count = std::min<UINT>(static_cast<UINT>(c.a[0]), D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
      const bool range = (c.a[2] & 0xFF) != 0;
      const uint64_t* handles = reinterpret_cast<const uint64_t*>(data);
      const size_t given = (range ? (count ? 1 : 0) : count);
      if (given * 8 > c.data_size) return;
      // The targets drawn so far may be read by the next draws (bindless: we cannot see which;
      // the UI draws a clip mask, then samples it at once). Their writes are flushed here: each
      // goes back to COMMON, from which reads promote; those bound again return just below.
      {
        std::vector<D3D12_RESOURCE_BARRIER> back;
        for (auto& [target, st] : h.states) {
          if (st != D3D12_RESOURCE_STATE_RENDER_TARGET && st != D3D12_RESOURCE_STATE_DEPTH_WRITE) continue;
          D3D12_RESOURCE_BARRIER b{};
          b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          b.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, D3D12_RESOURCE_STATE_COMMON};
          back.push_back(b);
          st = D3D12_RESOURCE_STATE_COMMON;
        }
        if (!back.empty()) list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
        // Targets read in another format: their copies are brought up to date.
        for (const D3D12_RESOURCE_BARRIER& done : back) {
          ID3D12Resource* target = done.Transition.pResource;
          if (!target_has_copies(target)) continue;
          host_use(h, target, D3D12_RESOURCE_STATE_COPY_SOURCE);
          const GpuTimed timed(list, "ours: targets copied for reads in other formats");
          copy_target(list, target);
        }
      }
      D3D12_CPU_DESCRIPTOR_HANDLE views[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      h.target_count = 0;
      h.target_states.clear();
      for (UINT i = 0; i < count; ++i) {
        const uint64_t console = range ? handles[0] + uint64_t{i} * descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : handles[i];
        views[i] = host_view(h, console, false);
        if (!views[i].ptr) return;  // a target we cannot show: the draws after it are skipped anyway
        ViewInfo v;
        ID3D12Resource* const target = read_view(console, v) ? host_texture(reinterpret_cast<const void*>(v.resource)) : nullptr;
        h.targets[i] = target ? host_rtv_format(target, v.format) : DXGI_FORMAT_UNKNOWN;
        if (target) h.target_states.emplace_back(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
          D3D12_RESOURCE_DESC d{};
          uint64_t where = 0;
          resource_memory(reinterpret_cast<const void*>(v.resource), &d, &where);
          logf("gpu: render target %u: %llux%u format %u (view %u) at 0x%s", i, static_cast<unsigned long long>(d.Width), d.Height,
               d.Format, h.targets[i], hex(where).c_str());
        }
      }
      h.target_count = count;
      D3D12_CPU_DESCRIPTOR_HANDLE depth{};
      h.depth_format = DXGI_FORMAT_UNKNOWN;
      if (c.a[3] && c.data_size >= given * 8 + 8) {
        depth = host_view(h, handles[given], true);
        ViewInfo v;
        if (depth.ptr && read_view(handles[given], v)) {
          const void* console = reinterpret_cast<const void*>(v.resource);
          h.depth_format = host_dsv_format(host_texture(console), v.format);
          // Its depth plane as shaders wrote it (through its twin), before the passes test it.
          if (ID3D12Resource* twin = host_depth_twin(console, false)) {
            const GpuTimed timed(list, "ours: depth plane passes");
            record_plane_pass(l, h, list, host_texture(console), twin, depth, h.depth_format);
          }
          if (ID3D12Resource* t = host_texture(console)) h.target_states.emplace_back(t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        }
      }
      list->OMSetRenderTargets(count, count ? views : nullptr, FALSE, depth.ptr ? &depth : nullptr);
      h.has_depth = depth.ptr != 0;
      if (h.stats_index >= 0 && h.stats_targets.size() < 400) {  // AMERICAS_PIPELINE_STATS: what the list draws into
        h.stats_targets += " [";
        for (UINT i = 0; i < count; ++i) h.stats_targets += (i ? " f" : "f") + std::to_string(h.targets[i]);
        if (depth.ptr) h.stats_targets += (count ? " depth f" : "depth f") + std::to_string(h.depth_format);
        h.stats_targets += "]";
      }
      return;
    }
    case kSetViewports:
      if (data && c.data_size >= sizeof(D3D12_VIEWPORT)) {
        list->RSSetViewports(static_cast<UINT>(c.data_size / sizeof(D3D12_VIEWPORT)), reinterpret_cast<const D3D12_VIEWPORT*>(data));
        h.has_viewport = true;
        std::memcpy(&h.viewport, data, sizeof h.viewport);
        if (h.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT) {  // (diagnosis) the light passes' viewport
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 6) {
            logf("gpu: a viewport with a 16-bit depth-stencil bound: %.1f %.1f %.1fx%.1f depth %g..%g", h.viewport.TopLeftX, h.viewport.TopLeftY,
                 h.viewport.Width, h.viewport.Height, h.viewport.MinDepth, h.viewport.MaxDepth);
          }
        }
      }
      return;
    case kSetScissorRects:
      if (data) {
        list->RSSetScissorRects(static_cast<UINT>(c.data_size / sizeof(D3D12_RECT)), reinterpret_cast<const D3D12_RECT*>(data));
        h.has_scissor = true;
      }
      return;
    case kSetPrimitiveTopology:
      // The console's rect list (17: three corners of a rectangle) is drawn as triangles, and the
      // pipeline adds the fourth corner (host_pipeline).
      h.rect_list = c.a[0] == kRectListTopology;
      list->IASetPrimitiveTopology(h.rect_list ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST : static_cast<D3D12_PRIMITIVE_TOPOLOGY>(c.a[0]));
      h.has_topology = true;
      h.topology = static_cast<uint32_t>(c.a[0]);
      return;
    case kSetBlendFactor: list->OMSetBlendFactor(reinterpret_cast<const float*>(data)); return;
    case kSetStencilRef: list->OMSetStencilRef(static_cast<UINT>(c.a[0])); return;
    case kDrawInstanced:
    case kDrawIndexedInstanced: draw(h, list, c); return;
    case kDispatch:
    case 80: dispatch(h, list, c); return;
    case 129: mesh_draw(h, list, c); return;
    case kExecuteIndirect: execute_indirect(h, list, c, at); return;
    case kCopyBufferRegion:
    case kCopyResource:
    case kCopyMemoryToMemory:
    case kFillMemory32: {
      const GpuTimed timed(list, "title: memory and buffer copies, fills");
      uint64_t to = 0, from = 0, bytes = 0;
      uint32_t value = 0;
      bool fill = false;
      if (memory_copy_of(c, to, from, bytes, fill, value)) {
        uint64_t base = 0;
        if (const void* depth = host_depth_covering(to, &base)) {  // title memory under a depth texture's planes
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
            logf("gpu: a %s of %llu bytes into depth texture #%04llx (at 0x%llx) +0x%llx", fill ? "fill" : "copy",
                 static_cast<unsigned long long>(bytes), static_cast<unsigned long long>((reinterpret_cast<uint64_t>(depth) >> 4) & 0xFFFF),
                 static_cast<unsigned long long>(base), static_cast<unsigned long long>(to - base));
          }
        }
        c.on_gpu = gpu_copy_memory(h, list, to, from, bytes, fill, value);
        return;
      }
      std::vector<TexelCopy> texels;
      ID3D12Resource *host_src = nullptr, *host_dst = nullptr;
      if (!plan_resource_copy(c, texels, &host_src, &host_dst)) return;
      if (host_dst) {
        const D3D12_RESOURCE_DESC a = host_src->GetDesc(), b = host_dst->GetDesc();
        if (a.Width != b.Width || a.Height != b.Height || a.DepthOrArraySize != b.DepthOrArraySize || a.MipLevels != b.MipLevels) {
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a CopyResource between host textures of different shapes");
          return;
        }
        host_use(h, host_src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        host_use(h, host_dst, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(host_dst, host_src);
        c.on_gpu = true;
        return;
      }
      bool all = true;
      for (const TexelCopy& t : texels) all = gpu_copy_texels(h, list, t) && all;
      c.on_gpu = all;
      return;
    }
    case kCopyTextureRegion: {  // from a texture the GPU writes (copy.cpp does the others)
      const GpuTimed timed(list, "title: texture region copies");
      HostRegionCopy hc;
      if (plan_host_region_copy(c, r, hc)) {
        c.on_gpu = gpu_copy_host_region(h, list, hc);
        return;
      }
      TexelCopy t;
      if (plan_texel_copy(c, r, t)) c.on_gpu = gpu_copy_texels(h, list, t);
      return;
    }
    case kSyncTopOfPipe:
    case kSyncBottomOfPipe: {
      // The console's pipeline syncs (flushes, idles, cache writebacks and invalidations, by
      // their flags): on the host, all earlier work's memory writes seen by what follows.
      if (!c.a[0]) return;
      states_to_common(h);
      native_shadows_stale(list);  // the shadows read after it: copied again, with those writes
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      list->ResourceBarrier(1, &b);
      return;
    }
    case kBarrier:
    case kResourceBarrier: {
      // The title's barriers (Barrier: groups of enhanced barriers; ResourceBarrier: D3D12's),
      // by their count: one barrier on every shader write, and the list's textures out of
      // COMMON back to it (states_to_common: a target drawn or cleared, then read or written
      // through the heaps). The bound targets return to their states at the next draw.
      if (!c.a[0]) return;
      states_to_common(h);
      native_shadows_stale(list);  // the shadows read after it: copied again, with the writes before it
      if (barrier_after_each_dispatch()) return;
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      list->ResourceBarrier(1, &b);
      return;
    }
    case kSetQuadSampleMask: {
      // A sample mask a pixel of each 2x2 quad over the pipeline's: the host's comes from the
      // pipeline only. Logged, to see what the title masks.
      static std::atomic<int> told{0};
      if (c.a[0] != ~uint64_t{0} && told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("gpu: a quad sample mask 0x%016llx (not applied: the host's comes from the pipeline)", static_cast<unsigned long long>(c.a[0]));
      }
      return;
    }
    case kClearUavUint:
    case kClearUavFloat: {
      const GpuTimed timed(list, "title: UAV clears");
      clear_uav(h, list, c, l->rec);
      return;
    }
    // Vertex and index buffers in place: title memory at its host GPU address (null when the
    // memory cannot be reached that way yet).
    case kSetVertexBuffers: {
      const UINT start = static_cast<UINT>(c.a[0]);
      const UINT count = std::min<UINT>(static_cast<UINT>(c.a[1]), D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
      if (!data || c.data_size < count * sizeof(D3D12_VERTEX_BUFFER_VIEW) || start + count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) return;
      D3D12_VERTEX_BUFFER_VIEW views[D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
      std::memcpy(views, data, count * sizeof(D3D12_VERTEX_BUFFER_VIEW));
      for (UINT i = 0; i < count; ++i) {
        views[i].BufferLocation = host_gpu_address(views[i].BufferLocation, views[i].SizeInBytes);
        if (!views[i].BufferLocation) {
          views[i].SizeInBytes = 0;
          note_unreachable_buffer();
        }
      }
      list->IASetVertexBuffers(start, count, views);
      return;
    }
    case kSetIndexBuffer: {
      if (!data || c.data_size < sizeof(D3D12_INDEX_BUFFER_VIEW)) return;
      D3D12_INDEX_BUFFER_VIEW v;
      std::memcpy(&v, data, sizeof v);
      v.BufferLocation = host_gpu_address(v.BufferLocation, v.SizeInBytes);
      if (!v.BufferLocation) note_unreachable_buffer();
      list->IASetIndexBuffer(v.BufferLocation ? &v : nullptr);
      return;
    }
    default: return;
  }
}

template <int S>
uint64_t WINAPI record(CommandList* self, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                       uint64_t a6, uint64_t a7) {
  Command c;
  c.op = static_cast<uint16_t>(S);
  c.a[0] = a1, c.a[1] = a2, c.a[2] = a3, c.a[3] = a4, c.a[4] = a5, c.a[5] = a6, c.a[6] = a7;
  if constexpr (S == kExecuteIndirect) {
    // How often the title asks, and with what (signature, max count, argument buffer, offset,
    // count buffer, offset); run by execute_indirect.
    static std::atomic<uint64_t> calls{0};
    const uint64_t n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
      logf("d3d12x: ExecuteIndirect #%llu: signature %llx, max %llu, arguments %llx +%llx, count %llx +%llx",
           static_cast<unsigned long long>(n), static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
           static_cast<unsigned long long>(a3), static_cast<unsigned long long>(a4), static_cast<unsigned long long>(a5),
           static_cast<unsigned long long>(a6));
    }
  }
  if constexpr (S == 75 || S == 126 || S == 131 || S == 132 || S == 142) {
    // Taken quietly; their first calls are logged (one may write a value the title waits for).
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 6) {
      logf("d3d12x: list slot %d (%s): %llx %llx %llx %llx %llx %llx", S, "quiet", static_cast<unsigned long long>(a1),
           static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3), static_cast<unsigned long long>(a4),
           static_cast<unsigned long long>(a5), static_cast<unsigned long long>(a6));
    }
  }
  capture(self->rec, c);
  self->rec.commands.push_back(c);
  forward(self, self->rec.commands.back());
  return 0;
}

// Slot 51: ClearDepthStencilView(handle, flags, depth, stencil, rect count, rects); the depth
// arrives in a float register.
void WINAPI clear_depth_stencil(CommandList* self, uint64_t handle, UINT flags, FLOAT depth, UINT8 stencil, UINT rects,
                                const D3D12_RECT* rect) {
  Command c;
  c.op = kClearDepthStencilView;
  c.a[0] = handle, c.a[1] = flags, c.a[3] = stencil, c.a[4] = rects;
  c.f[0] = depth;
  keep(self->rec, c, reinterpret_cast<uint64_t>(rect), count_of(rects) * sizeof(D3D12_RECT));
  self->rec.commands.push_back(c);
  forward(self, self->rec.commands.back());
}

std::atomic<uint64_t> g_executed_open{0};  // lists executed before their Close
std::atomic<uint64_t> g_works_taken{0};    // lists a held queue took the work of

// Under l->work_lock, `l` closed: its recording and host list become `w`'s.
void take_closed(CommandList* l, ListWork& w) {
  queries_pause(l);
  w.rec = l->rec;
  HostList& h = l->host;
  if (h.open) host_close(h);
  // The parts' host lists go with the work (the list records into spares or new ones from now);
  // their command ranges stay with the list, which may be executed again.
  for (Part& part : h.parts) {
    Part q;
    q.from = part.from, q.to = part.to, q.gate = part.gate;
    q.host = std::move(part.host);
    q.lease = std::move(part.lease);
    q.epoch = part.epoch;
    q.dispatched = std::move(part.dispatched);
    q.wrote = std::move(part.wrote);
    q.generation = part.generation;
    w.parts.push_back(std::move(q));
  }
  Part last;
  last.from = h.part_from;
  last.to = static_cast<uint32_t>(w.rec.commands.size());
  last.gate = h.gate;
  if (h.ready) {
    last.host = std::move(h.list);
    last.epoch = h.epoch;
    last.lease = std::move(h.lease);
    last.dispatched = std::move(h.dispatched);
    last.wrote = std::move(h.wrote);
    last.generation = h.generation;
    h.ready = false;
  }
  w.parts.push_back(std::move(last));
  for (const Part& part : w.parts) {
    if (part.host) hold_epoch(part.epoch);
  }
  w.closed.store(true, std::memory_order_release);
}

// Close also submits the work of a list executed before it (its queue waited for this).
HRESULT WINAPI list_close(CommandList* self) {
  std::vector<std::shared_ptr<ListWork>> waiting;
  {
    present::GpuUse use;
    flush_held(self);  // the last segment's held commands
  }
  if (self->reset_at && frame_traced()) {
    // Which thread recorded it, from when to when (the frame's timeline between submissions).
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    trace_frame_event("list %p recorded: %zu commands over %.3f ms since its reset, %.3f ms of it in our forwarding", static_cast<void*>(self),
                      self->rec.commands.size(), static_cast<double>(t.QuadPart - self->reset_at) * 1000.0 / static_cast<double>(f.QuadPart),
                      static_cast<double>(self->ours) * 1000.0 / static_cast<double>(f.QuadPart));
  }
  {
    std::lock_guard g(self->work_lock);
    self->rec.closed = true;
    note_list(self, &ListNote::closed);
    queries_pause(self);
    host_close(self->host);
    waiting.swap(self->awaiting);
    for (const auto& w : waiting) take_closed(self, *w);
  }
  if (!waiting.empty()) queue_values_changed();
  return S_OK;
}

// Slot 148, AllocateFromCommandAllocatorX: space for `size` bytes at `alignment` that the list's
// commands use (the BVH builder writes its build inputs there); nullptr when there is no memory
// (the caller then throws).
void* WINAPI list_allocate_space(CommandList* self, uint64_t size, uint64_t alignment) {
  constexpr uint64_t kChunk = 1u << 20;
  alignment = std::max<uint64_t>(std::bit_ceil(std::max<uint64_t>(alignment, 16)), 16);
  Object* o = self->allocator ? object_of_kind(self->allocator, allocator_kind()) : nullptr;
  Allocator* owner = o ? static_cast<Allocator*>(o) : nullptr;
  std::unique_lock<std::mutex> g;
  if (owner) g = std::unique_lock(owner->lock);
  ListSpace& a = owner ? owner->space : self->space;
  for (;;) {
    if (a.chunk < a.space_count()) {
      auto [base, capacity] = a.chunks[a.chunk];
      const uint64_t at = (a.used + alignment - 1) & ~(alignment - 1);
      if (at + size <= capacity) {
        a.used = at + size;
        return base + at;
      }
      ++a.chunk;
      a.used = 0;
      continue;
    }
    const uint64_t capacity = std::max(kChunk, (size + alignment + 0xFFFF) & ~uint64_t{0xFFFF});
    void* memory = hle::xmem_alloc(capacity, resource_attributes(capacity, 65536));
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 8) {
      logf("d3d12x: command list space: %s more at 0x%s (asked %llu bytes, alignment %llu)", format_bytes(capacity).c_str(),
           hex(reinterpret_cast<uint64_t>(memory)).c_str(), static_cast<unsigned long long>(size),
           static_cast<unsigned long long>(alignment));
    }
    if (!memory) return nullptr;
    a.chunks.emplace_back(static_cast<uint8_t*>(memory), capacity);
  }
}

HRESULT WINAPI list_reset(CommandList* self, Object* allocator, Object* /*pipeline*/) {
  std::lock_guard g(self->work_lock);
  if (!self->awaiting.empty()) {
    // Executed, then reset without a Close: its queue goes on without it.
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("d3d12x: a list executed before its Close was reset without one: dropped");
    for (const auto& w : self->awaiting) w->closed.store(true, std::memory_order_release);
    self->awaiting.clear();
  }
  self->host.held.clear();  // (a recording dropped: its held commands with it)
  self->host.calls.clear();
  self->host.next_call = 0;
  self->space.chunk = 0;  // the list's own (its allocator's goes on until that is reset)
  self->space.used = 0;
  self->rec.commands.clear();
  self->rec.data.clear();
  self->rec.queries.clear();
  self->rec.closed = false;
  self->ours = 0;
  if (frame_traced()) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    self->reset_at = t.QuadPart;
  } else {
    self->reset_at = 0;
  }
  {
    std::lock_guard n(g_notes_lock);
    ListNote& note = g_list_notes[self];
    note = ListNote{note.generation + 1};
  }
  // A host list never submitted gives its allocator and itself back, its parts' too.
  HostList& h = self->host;
  if (h.open) host_close(h);
  h.queries_open.clear();  // a recording dropped: its queries with it
  // A reset list has no root signatures bound (one set again keeps its arguments only within a
  // recording: kSetComputeRootSignature).
  h.root_signature = h.compute_root_signature = nullptr;
  for (auto& v : h.constants) v.clear();
  for (auto& v : h.compute_constants) v.clear();
  std::fill(std::begin(h.args), std::end(h.args), 0);
  std::fill(std::begin(h.compute_args), std::end(h.compute_args), 0);
  h.lease.drop();  // closed and never submitted: given back (nothing once submitted)
  h.ready = false;
  give_host_list(std::move(h.list), h.generation);  // closed (host_close above)
  for (Part& part : h.parts) {
    if (!part.host) continue;
    part.lease.drop();
    give_host_list(std::move(part.host), part.generation);
  }
  h.parts.clear();
  h.part_from = 0;
  h.gate = UINT32_MAX;
  h.replay = false;
  forget_state(h);
  if (allocator) self->allocator = allocator;
  return S_OK;
}

template <int S>
Method rec_method() {
  return {S, op_name(S), reinterpret_cast<void*>(&record<S>)};
}

// Slot 80: DispatchX(x, y, z, dispatch initiator flags), what the BVH builder calls when its
// list has no room for the dispatch packet it would write itself. With flag 0x20 the counts are
// threads, not groups (the dispatch runs the groups that hold them).
constexpr uint16_t kDispatchX = 80;
constexpr uint64_t kThreadCounts = 0x20;
uint64_t WINAPI dispatch_with_initiator(CommandList* self, uint64_t x, uint64_t y, uint64_t z, uint64_t initiator) {
  return record<kDispatchX>(self, x & 0xFFFFFFFF, y & 0xFFFFFFFF, z & 0xFFFFFFFF, initiator & 0xFFFFFFFF, 0, 0, 0);
}

// Slots 85 and 86: CopyTextureRegionX(dst, x, y, z, src, box, flags) and CopyResourceX(dst,
// src, flags): D3D12's copies with the console's flags after them (by the game's call shapes:
// a location, three coordinates, a location and a box; two resources and 0). Recorded as the
// copies they are; the flags are not used.
uint64_t WINAPI copy_texture_region_x(CommandList* self, uint64_t dst, uint64_t x, uint64_t y, uint64_t z, uint64_t src, uint64_t box,
                                      uint64_t /*flags*/) {
  return record<kCopyTextureRegion>(self, dst, x & 0xFFFFFFFF, y & 0xFFFFFFFF, z & 0xFFFFFFFF, src, box, 0);
}
uint64_t WINAPI copy_resource_x(CommandList* self, uint64_t dst, uint64_t src, uint64_t /*flags*/) {
  return record<kCopyResource>(self, dst, src, 0, 0, 0, 0, 0);
}

std::vector<Method> list_methods() {
  std::vector<Method> m = {
      {kClose, "Close", reinterpret_cast<void*>(&list_close)},
      {kReset, "ResetX", reinterpret_cast<void*>(&list_reset)},
      {kClearDepthStencilView, "ClearDepthStencilView", reinterpret_cast<void*>(&clear_depth_stencil)},
      {148, "AllocateFromCommandAllocatorX", reinterpret_cast<void*>(&list_allocate_space)},
      {80, "DispatchX", reinterpret_cast<void*>(&dispatch_with_initiator)},
      {85, "CopyTextureRegionX", reinterpret_cast<void*>(&copy_texture_region_x)},
      {86, "CopyResourceX", reinterpret_cast<void*>(&copy_resource_x)},
      rec_method<12>(), rec_method<13>(), rec_method<14>(), rec_method<15>(), rec_method<16>(), rec_method<17>(),
      rec_method<18>(), rec_method<19>(), rec_method<20>(), rec_method<21>(), rec_method<22>(), rec_method<23>(),
      rec_method<24>(), rec_method<25>(), rec_method<26>(), rec_method<32>(), rec_method<33>(), rec_method<34>(), rec_method<35>(),
      rec_method<36>(), rec_method<37>(), rec_method<38>(), rec_method<39>(), rec_method<40>(), rec_method<41>(),
      rec_method<42>(), rec_method<43>(), rec_method<44>(), rec_method<45>(), rec_method<46>(), rec_method<47>(),
      rec_method<48>(), rec_method<49>(), rec_method<50>(), rec_method<52>(), rec_method<53>(), rec_method<54>(),
      rec_method<55>(), rec_method<56>(), rec_method<57>(), rec_method<58>(), rec_method<59>(), rec_method<60>(),
      rec_method<61>(), rec_method<62>(), rec_method<63>(), rec_method<146>(), rec_method<70>(), rec_method<71>(),
      rec_method<72>(), rec_method<73>(), rec_method<74>(),
      // State the host has no use for yet, taken quietly: 75 (pixel shader state), 126 (shading
      // rate), 131 and 132 (pipeline syncs; host barriers order our work), 142.
      rec_method<75>(), rec_method<126>(), rec_method<131>(), rec_method<132>(), rec_method<142>(),
      // BeginQuery / EndQuery (28, 29; queries are answered when resolved, 30), DriverHintX (101,
      // answers 0), DispatchMesh (129: mesh shaders are not translated yet; taken and counted).
      rec_method<28>(), rec_method<29>(), rec_method<30>(), rec_method<31>(), rec_method<101>(), rec_method<129>(),
  };
  return m;
}

const Kind& list_kind() {
  static const Kind k("command list", kMaxSlots, list_methods());
  return k;
}

// ---- memory values: the GPU's writes at the bottom of the pipe, and its waits ----

struct ValueWrite {
  uint64_t address = 0, value = 0;
  uint32_t bytes = 4, flags = 0;  // flags 1: the GPU timestamp, 2: the system timestamp (64 bits)
  void (*reach)(void* object, uint64_t value) = nullptr;  // in place of a write: a fence reaching `value`
  void* object = nullptr;
  std::shared_ptr<QueryStep> query;  // in place of a write: an occlusion query step (address 0)
};

// The last value our writes put at each address (to tell a wait whose writer never ran from one
// whose writer is behind).
std::mutex g_written_lock;
std::unordered_map<uint64_t, uint64_t> g_written;

void note_written(uint64_t address, uint64_t value) {
  std::lock_guard g(g_written_lock);
  g_written[address] = value;
}

void store_answer(uint64_t address, uint64_t value) {
  __try {
    *reinterpret_cast<volatile uint64_t*>(address) = value;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// An occlusion query step (QueryStep), on the value writer's thread once the GPU has run the
// work before it.
void run_query_step(const QueryStep& s) {
  switch (s.kind) {
    case QueryStep::kBegun:
      s.queries[0].first->counts[s.queries[0].second] = 0;
      break;
    case QueryStep::kCounted: {
      if (s.segments->generation != present::gpu_generation()) break;  // its list went with a lost device
      const uint64_t n = s.segments->counts[s.slot];
      for (const auto& [answers, index] : s.queries) answers->counts[index] += n;
      break;
    }
    case QueryStep::kResolved:
      for (uint32_t k = 0; k < s.count; ++k) {
        const uint64_t n = s.answers->counts[s.first + k];
        store_answer(s.address + uint64_t{k} * 8, s.binary ? (n != 0) : n);
        if (n) g_queries_seen.fetch_add(1, std::memory_order_relaxed);
      }
      g_queries_resolved.fetch_add(s.count, std::memory_order_relaxed);
      break;
  }
}

void write_value(const ValueWrite& w) {
  if (w.query) {
    run_query_step(*w.query);
    return;
  }
  if (w.reach) {
    w.reach(w.object, w.value);
    return;
  }
  uint64_t v = w.value;
  note_written(w.address, v);
  if (w.bytes == 8 && (w.flags & 3)) {  // both clocks tick at the queue's timestamp frequency, QPC's
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    v = static_cast<uint64_t>(t.QuadPart);
  }
  __try {
    if (w.bytes == 4) *reinterpret_cast<volatile uint32_t*>(w.address) = static_cast<uint32_t>(v);
    else *reinterpret_cast<volatile uint64_t*>(w.address) = v;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// The compute programs of each recent submission (by its host fence value), to name what the GPU
// is still running when it is slow.
std::mutex g_submitted_lock;
std::map<uint64_t, std::vector<std::string>> g_submitted;

std::string unfinished_programs(uint64_t completed, uint64_t last);

void note_submitted(uint64_t fence, std::vector<std::string> programs) {
  static std::once_flag once;
  std::call_once(once, [] { present::set_unfinished_namer(&unfinished_programs); });
  std::lock_guard g(g_submitted_lock);
  g_submitted[fence] = std::move(programs);
  while (g_submitted.size() > 256) g_submitted.erase(g_submitted.begin());
}

// The programs of the submissions after `completed` up to `fence`.
std::string programs_between(uint64_t completed, uint64_t fence) {
  std::lock_guard g(g_submitted_lock);
  std::string text;
  size_t n = 0;
  for (auto it = g_submitted.upper_bound(completed); it != g_submitted.end() && it->first <= fence; ++it) {
    for (const std::string& m : it->second) {
      if (n++ < 16) text += " " + m.substr(0, 16);
    }
  }
  return text.empty() ? " (none)" : text;
}

// For the loss report: every program of the submissions after `completed` up to `last`, once
// each, in order; and how many submissions that was.
std::string unfinished_programs(uint64_t completed, uint64_t last) {
  std::vector<std::string> seen;
  size_t submissions = 0;
  {
    std::lock_guard g(g_submitted_lock);
    for (auto it = g_submitted.upper_bound(completed); it != g_submitted.end() && it->first <= last; ++it) {
      ++submissions;
      for (const std::string& m : it->second) {
        if (std::find(seen.begin(), seen.end(), m) == seen.end()) seen.push_back(m);
      }
    }
  }
  std::string text = " " + std::to_string(submissions) + " submissions, " + std::to_string(seen.size()) + " programs:";
  for (const std::string& m : seen) text += " " + m.substr(0, 16);
  return text;
}

// Writes wait for the host fence after the lists that hold them, then land in order, from a
// thread of ours: as on the console, a value is written once the work before it has run.
class ValueWriter {
 public:
  void add(uint64_t fence, std::vector<ValueWrite> writes) {
    std::lock_guard g(lock_);
    if (!started_) {
      started_ = true;
      std::thread([this] { run(); }).detach();
    }
    queue_.emplace_back(fence, std::move(writes));
    wake_.notify_one();
  }

 private:
  void run() {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
      std::pair<uint64_t, std::vector<ValueWrite>> next;
      {
        std::unique_lock g(lock_);
        wake_.wait(g, [this] { return !queue_.empty(); });
        next = std::move(queue_.front());
        queue_.pop_front();
        busy_ = true;
        current_ = next.second;  // still to land: pending_meets counts it
      }
      present::HostGpu* gpu = present::host_gpu();
      const bool traced = frame_traced();
      LARGE_INTEGER waited_from{};
      if (traced) QueryPerformanceCounter(&waited_from);
      if (next.first && gpu && !gpu->done(next.first) && event) {
        gpu->fence->SetEventOnCompletion(next.first, event);
        if (WaitForSingleObject(event, 2000) == WAIT_TIMEOUT) {
          static std::atomic<int> logged{0};
          if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            const uint64_t completed = gpu->fence->GetCompletedValue();
            logf("gpu: lists still running after 2 s (%s; host fence at %llu of %llu); their memory value writes land anyway; "
                 "compute programs in them:%s",
                 present::wall_clock().c_str(), static_cast<unsigned long long>(completed), static_cast<unsigned long long>(next.first),
                 programs_between(completed, next.first).c_str());
          }
        }
      }
      for (const ValueWrite& w : next.second) write_value(w);
      if (traced) {
        LARGE_INTEGER now, frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        std::string what;
        size_t n = 0;
        for (const ValueWrite& w : next.second) {
          if (w.reach) {
            what += " [a signal: " + std::to_string(w.value) + "]";
          } else if (w.query) {
            what += " [an occlusion query step]";
          } else if (n++ < 6) {
            what += " 0x" + hex(w.address) + "=" + std::to_string(w.value);
          }
        }
        trace_frame_event("values landed after %.3f ms waiting for host fence %llu:%s%s",
                          1000.0 * static_cast<double>(now.QuadPart - waited_from.QuadPart) / static_cast<double>(frequency.QuadPart),
                          static_cast<unsigned long long>(next.first), what.c_str(), n > 6 ? " ..." : "");
      }
      {
        std::lock_guard g(lock_);
        busy_ = false;
        current_.clear();
      }
      queue_values_changed();
    }
  }

 public:
  // Whether a write still to come (its work submitted) puts a value meeting the wait there.
  bool pending_meets(uint64_t address, uint32_t bytes, uint32_t comparison, uint64_t reference);
  // Nothing queued or being written.
  bool idle() {
    std::lock_guard g(lock_);
    return queue_.empty() && !busy_;
  }

 private:

  std::mutex lock_;
  std::condition_variable wake_;
  std::deque<std::pair<uint64_t, std::vector<ValueWrite>>> queue_;
  bool started_ = false;
  bool busy_ = false;  // writing an entry taken off the queue
  std::vector<ValueWrite> current_;  // that entry's writes, until they land
};

bool value_met(uint32_t comparison, uint64_t value, uint64_t reference);

bool ValueWriter::pending_meets(uint64_t address, uint32_t bytes, uint32_t comparison, uint64_t reference) {
  std::lock_guard g(lock_);
  const auto meets = [&](const std::vector<ValueWrite>& writes) {
    for (const ValueWrite& w : writes) {
      if (w.reach || w.address != address || (w.flags & 3)) continue;
      const uint64_t v = bytes == 4 ? (w.value & 0xFFFFFFFFu) : w.value;
      if (value_met(comparison, v, reference)) return true;
    }
    return false;
  };
  if (meets(current_)) return true;
  for (const auto& [fence, writes] : queue_) {
    if (meets(writes)) return true;
  }
  return false;
}

ValueWriter& value_writer() {
  static ValueWriter* const w = new ValueWriter;
  return *w;
}

uint64_t read_value(uint64_t address, uint32_t bytes) {
  __try {
    return bytes == 4 ? *reinterpret_cast<volatile uint32_t*>(address) : *reinterpret_cast<volatile uint64_t*>(address);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}

// D3D12_COMPARISON_FUNC order: the wait ends when `value <op> reference`.
bool value_met(uint32_t comparison, uint64_t value, uint64_t reference) {
  switch (comparison) {
    case 1: return false;
    case 2: return value < reference;
    case 3: return value == reference;
    case 4: return value <= reference;
    case 5: return value > reference;
    case 6: return value != reference;
    case 7: return value >= reference;
    default: return true;
  }
}

// A list's memory-value waits (Wait32/64BitValueX), as the console's GPU does them: the list's
// queue waits, the others go on. Met now, or by a write of work already submitted (the host
// queue runs this list after that work): ready. Else its console queue holds it (queue.cpp) until
// a value changes; a wait not met in 2 s is let go, logged and counted in the frame log.
std::atomic<uint64_t> g_waits_let_go{0};

// A held queue's parts that are ready are gathered (begin_part_batch) and go to the host GPU in
// one submission (flush_part_batch): one a part, with an upkeep each, a world frame's ~100 parts
// took most of a second. The writes of parts gathered so far meet the waits of later ones (the host
// queue runs them in order).
struct BatchedPart {
  std::shared_ptr<ListWork> work;
  size_t part;
  bool counted;  // the list's first piece: in the frame's summary
};
thread_local std::vector<BatchedPart>* t_part_batch = nullptr;
thread_local std::vector<ValueWrite> t_batch_writes;

bool batch_meets(uint64_t address, uint32_t bytes, uint32_t comparison, uint64_t reference) {
  for (const ValueWrite& w : t_batch_writes) {
    if (w.reach || w.address != address || (w.flags & 3)) continue;
    if (value_met(comparison, bytes == 4 ? (w.value & 0xFFFFFFFFu) : w.value, reference)) return true;
  }
  return false;
}

bool wait_ready(const Command& c) {
  const uint32_t bytes = c.op == kWaitValue32 ? 4 : 8;
  const uint64_t address = c.a[0], reference = bytes == 4 ? (c.a[2] & 0xFFFFFFFFu) : c.a[2];
  const uint32_t comparison = static_cast<uint32_t>(c.a[1]);
  if (address < 0x10000) return true;
  return value_met(comparison, read_value(address, bytes), reference) || batch_meets(address, bytes, comparison, reference) ||
         value_writer().pending_meets(address, bytes, comparison, reference);
}

void log_unmet_wait(const Command& c);

void log_unmet_wait(const Command& c) {
  {
    const uint32_t bytes = c.op == kWaitValue32 ? 4 : 8;
    const uint64_t address = c.a[0], reference = bytes == 4 ? (c.a[2] & 0xFFFFFFFFu) : c.a[2];
    const uint32_t comparison = static_cast<uint32_t>(c.a[1]);
    if (wait_ready(c)) return;
    {
      ++g_waits_let_go;
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1, std::memory_order_relaxed) < 24) {
        std::string last = "never written by a list of ours";
        {
          std::lock_guard g(g_written_lock);
          if (auto it = g_written.find(address); it != g_written.end()) last = "last written " + std::to_string(it->second);
          size_t close_by = 0;
          for (const auto& [a, v] : g_written) close_by += a - (address & ~0xFFFull) < 0x2000;
          last += ", " + std::to_string(close_by) + " written addresses within its 8 KiB";
        }
        logf("gpu: a list waits for the value at 0x%s (comparison %u, reference %llu, now %llu; %s): not met, let go%s",
             hex(address).c_str(), comparison, static_cast<unsigned long long>(reference),
             static_cast<unsigned long long>(read_value(address, bytes)), last.c_str(), describe_writers(address).c_str());
      }
    }
  }
}

void collect_writes(const Recording& r, std::vector<ValueWrite>& out, size_t from = 0, size_t to = SIZE_MAX) {
  // The occlusion query steps after commands [from, to), each in its place among the writes.
  auto step = std::lower_bound(r.queries.begin(), r.queries.end(), from,
                               [](const std::pair<uint32_t, std::shared_ptr<QueryStep>>& q, size_t at) { return q.first < at; });
  const auto steps_before = [&](size_t at) {
    for (; step != r.queries.end() && step->first < at; ++step) {
      ValueWrite w;
      w.address = 0;
      w.query = step->second;
      out.push_back(std::move(w));
    }
  };
  const size_t end = std::min(to, r.commands.size());
  for (size_t i = from; i < end; ++i) {
    steps_before(i);
    const Command& c = r.commands[i];
    if (c.op == kResolveQueryData) {
      // ResolveQueryData(heap, type, first, count, buffer, offset). Occlusion (0) and binary
      // occlusion (1) are counted on the host (record_query: its steps store them). The rest are
      // not measured on the host; each query gets a plausible result once the list has run:
      // timestamps (2): the GPU clock then; pipeline statistics (3, 88 bytes): zeros; others
      // (16 bytes): zeros.
      const uint32_t type = static_cast<uint32_t>(c.a[1]), count = static_cast<uint32_t>(c.a[3]);
      if (type <= 1) continue;
      D3D12_RESOURCE_DESC d{};
      uint64_t base = 0;
      if (!resource_memory(reinterpret_cast<const void*>(c.a[4]), &d, &base) || !base || count > 65536) continue;
      const uint64_t bytes = type == 3 ? 88 : type <= 2 ? 8 : 16;
      for (uint32_t k = 0; k < count; ++k) {
        const uint64_t at = base + c.a[5] + k * bytes;
        for (uint64_t piece = 0; piece < bytes; piece += 8) {
          ValueWrite w;
          w.address = at + piece;
          w.bytes = 8;
          w.value = 0;
          w.flags = type == 2 && !piece ? 1 : 0;  // 1: the GPU timestamp
          out.push_back(w);
        }
      }
      continue;
    }
    if ((c.op != kWriteValue32 && c.op != kWriteValue64) || c.a[0] < 0x10000) continue;
    ValueWrite w;
    w.address = c.a[0];
    w.bytes = c.op == kWriteValue32 ? 4 : 8;
    w.value = w.bytes == 4 ? (c.a[1] & 0xFFFFFFFFu) : c.a[1];
    w.flags = w.bytes == 8 ? static_cast<uint32_t>(c.a[3]) : 0;
    out.push_back(w);
  }
  steps_before(end);
}

// ---- the frame's summary ----

struct FrameLog {
  std::mutex lock;
  uint64_t frame = 0;
  uint32_t lists = 0, commands = 0;
  uint32_t counts[kMaxSlots] = {};
  std::string clears;     // the first frames' render-target clears, described
  std::string pipelines;  // and their pipelines and draws, in order
};

FrameLog& frame_log() {
  static FrameLog* const f = new FrameLog;
  return *f;
}

}  // namespace
extern std::atomic<uint64_t> g_trace_from;
namespace {

// A world frame described in full: the first traced frame (AMERICAS_TRACE_FRAMES), and the
// frame two after the first with over 100 lists (the world's; loading screens have about 5).
std::atomic<uint64_t> g_world_summary{UINT64_MAX};
bool traced_summary(uint64_t frame) {
  return frame == g_trace_from.load(std::memory_order_relaxed) || frame == g_world_summary.load(std::memory_order_relaxed);
}
bool summarized(uint64_t frame) { return frame <= 3 || frame % 300 == 0 || traced_summary(frame); }
// Whether the frame being recorded now is the world frame the summary describes (the frame after
// the last one presented; read without the summary's lock, from recording threads).
std::atomic<uint64_t> g_summary_frame{0};  // FrameLog::frame, readable without its lock
bool world_frame_recording() { return traced_summary(g_summary_frame.load(std::memory_order_relaxed) + 1); }

// The render targets a SetRenderTargets binds: size, format and the resource (to follow a target
// from the pass that draws it to the ones that read it).
std::string describe_targets(const Recording& r, const Command& c) {
  const uint32_t count = std::min<uint32_t>(static_cast<uint32_t>(c.a[0]), 8);
  const bool range = (c.a[2] & 0xFF) != 0;
  const size_t given = range ? (count ? 1 : 0) : count;
  if (given * 8 > c.data_size) return " targets(?)";
  const uint64_t* handles = reinterpret_cast<const uint64_t*>(r.data.data() + c.data_at);
  std::string text = " targets(";
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t console = range ? handles[0] + uint64_t{i} * descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : handles[i];
    ViewInfo v;
    D3D12_RESOURCE_DESC d{};
    char one[96];
    uint64_t at = 0;
    if (read_view(console, v) && resource_memory(reinterpret_cast<const void*>(v.resource), &d, &at)) {
      std::snprintf(one, sizeof one, "%s%llux%u f%u #%04llx", i ? " " : "", static_cast<unsigned long long>(d.Width), d.Height,
                    v.format ? v.format : d.Format, static_cast<unsigned long long>((static_cast<uint64_t>(v.resource) >> 4) & 0xFFFF));
      // The dump's label also says where the target is (to match T#s by address).
      note_frame_target(host_texture(reinterpret_cast<const void*>(v.resource), false), static_cast<DXGI_FORMAT>(v.format ? v.format : d.Format),
                        std::string(one[0] == ' ' ? one + 1 : one) + " at 0x" + hex(at));
    } else {
      std::snprintf(one, sizeof one, "%s?", i ? " " : "");
    }
    text += one;
  }
  // The depth target after the colour ones, when given.
  if (c.a[3] && c.data_size >= given * 8 + 8) {
    ViewInfo v;
    D3D12_RESOURCE_DESC d{};
    char one[96];
    uint64_t at = 0;
    if (read_view(handles[given], v) && resource_memory(reinterpret_cast<const void*>(v.resource), &d, &at)) {
      std::snprintf(one, sizeof one, " depth %llux%u f%u #%04llx", static_cast<unsigned long long>(d.Width), d.Height, v.format ? v.format : d.Format,
                    static_cast<unsigned long long>((static_cast<uint64_t>(v.resource) >> 4) & 0xFFFF));
      text += one;
      note_frame_target(host_texture(reinterpret_cast<const void*>(v.resource), false),
                        static_cast<DXGI_FORMAT>(v.format ? v.format : d.Format), std::string(one + 1) + " at 0x" + hex(at));
    } else {
      text += " depth ?";
    }
  }
  return text + ")";
}

std::string describe_clear(const Recording& r, const Command& c) {
  float color[4] = {};
  if (c.data_size >= sizeof color) std::memcpy(color, r.data.data() + c.data_at, sizeof color);
  char text[256];
  ViewInfo v;
  D3D12_RESOURCE_DESC d{};
  if (read_view(c.a[0], v) && resource_memory(reinterpret_cast<const void*>(v.resource), &d, nullptr)) {
    std::snprintf(text, sizeof text, " [%llux%u format %u: %.3g %.3g %.3g %.3g]", static_cast<unsigned long long>(d.Width),
                  d.Height, v.format ? v.format : d.Format, color[0], color[1], color[2], color[3]);
  } else {
    std::snprintf(text, sizeof text, " [descriptor 0x%llx: %.3g %.3g %.3g %.3g]", static_cast<unsigned long long>(c.a[0]),
                  color[0], color[1], color[2], color[3]);
  }
  return text;
}

}  // namespace

const char* op_name(uint16_t op) {
  switch (op) {
    case kClose: return "Close";
    case 80: return "DispatchX";
    case 101: return "DriverHintX";
    case 129: return "DispatchMesh";
    case kResourceBarrier: return "ResourceBarrier";
    case kDrawInstanced: return "DrawInstanced";
    case kDrawIndexedInstanced: return "DrawIndexedInstanced";
    case kDispatch: return "Dispatch";
    case kCopyBufferRegion: return "CopyBufferRegion";
    case kCopyTextureRegion: return "CopyTextureRegion";
    case kCopyResource: return "CopyResource";
    case kCopyTiles: return "CopyTiles";
    case kResolveSubresource: return "ResolveSubresource";
    case kSetPrimitiveTopology: return "IASetPrimitiveTopology";
    case kSetViewports: return "RSSetViewports";
    case kSetScissorRects: return "RSSetScissorRects";
    case kSetBlendFactor: return "OMSetBlendFactor";
    case kSetStencilRef: return "OMSetStencilRef";
    case kSetPipelineState: return "SetPipelineState";
    case kSetDescriptorHeaps: return "SetDescriptorHeaps";
    case kSetComputeRootSignature: return "SetComputeRootSignature";
    case kSetGraphicsRootSignature: return "SetGraphicsRootSignature";
    case kSetComputeRootDescriptorTable: return "SetComputeRootDescriptorTable";
    case kSetGraphicsRootDescriptorTable: return "SetGraphicsRootDescriptorTable";
    case kSetComputeRoot32BitConstant: return "SetComputeRoot32BitConstant";
    case kSetGraphicsRoot32BitConstant: return "SetGraphicsRoot32BitConstant";
    case kSetComputeRoot32BitConstants: return "SetComputeRoot32BitConstants";
    case kSetGraphicsRoot32BitConstants: return "SetGraphicsRoot32BitConstants";
    case kSetComputeRootCbv: return "SetComputeRootConstantBufferView";
    case kSetGraphicsRootCbv: return "SetGraphicsRootConstantBufferView";
    case kSetComputeRootSrv: return "SetComputeRootShaderResourceView";
    case kSetGraphicsRootSrv: return "SetGraphicsRootShaderResourceView";
    case kSetComputeRootUav: return "SetComputeRootUnorderedAccessView";
    case kSetGraphicsRootUav: return "SetGraphicsRootUnorderedAccessView";
    case kSetIndexBuffer: return "IASetIndexBuffer";
    case kSetVertexBuffers: return "IASetVertexBuffers";
    case kSetStreamOutputTargets: return "SOSetTargets";
    case kSetRenderTargets: return "OMSetRenderTargets";
    case kClearDepthStencilView: return "ClearDepthStencilView";
    case kClearRenderTargetView: return "ClearRenderTargetView";
    case kClearUavUint: return "ClearUnorderedAccessViewUint";
    case kClearUavFloat: return "ClearUnorderedAccessViewFloat";
    case kDiscardResource: return "DiscardResource";
    case kBeginQuery: return "BeginQuery";
    case kEndQuery: return "EndQuery";
    case kResolveQueryData: return "ResolveQueryData";
    case kSetPredication: return "SetPredication";
    case kSetMarker: return "SetMarker";
    case kBeginEvent: return "BeginEvent";
    case kEndEvent: return "EndEvent";
    case kExecuteIndirect: return "ExecuteIndirect";
    case kSetDepthBounds: return "OMSetDepthBoundsX";
    case kInsertGpuMarker: return "InsertGpuMarker";
    case kInsertTimingMarker: return "InsertTimingMarker";
    case kCopyMemoryToMemory: return "CopyMemoryToMemoryX";
    case kFillMemory32: return "FillMemoryWith32BitValueX";
    case kSetPixelShaderZOrder: return "SetPixelShaderDepthForceZOrderX";
    case kSetShadingRate: return "RSSetShadingRate";
    case kSyncTopOfPipe: return "SyncTopOfPipeX";
    case kSyncBottomOfPipe: return "SyncBottomOfPipeX";
    case kSetQuadSampleMask: return "OMSetSampleMaskX";
    case kWriteValue32: return "Write32BitValueBottomOfPipeX";
    case kWriteValue64: return "Write64BitValueBottomOfPipeX";
    case kWaitValue32: return "Wait32BitValueX";
    case kWaitValue64: return "Wait64BitValueX";
    case kReset: return "ResetX";
    case kBarrier: return "Barrier";
    case kHostStep: return "HostStep";
    default: return nullptr;
  }
}

const Recording* recording_of(const void* list) {
  Object* o = object_of_kind(list, list_kind());
  return o ? &static_cast<CommandList*>(o)->rec : nullptr;
}

bool record_host_step(
    void* list, const char* what, const std::vector<std::pair<const void*, D3D12_RESOURCE_STATES>>& resources,
    const std::function<void(ID3D12GraphicsCommandList*, const std::vector<ID3D12Resource*>&, std::vector<std::shared_ptr<void>>& keep)>& run) {
  Object* o = object_of_kind(list, list_kind());
  if (!o) return false;
  CommandList* l = static_cast<CommandList*>(o);
  Command c;
  c.op = kHostStep;
  l->rec.commands.push_back(c);
  note_state(l->host, l->rec.commands.back(), static_cast<uint32_t>(l->rec.commands.size() - 1));
  present::GpuUse use;
  if (!use.ok()) return false;
  ID3D12GraphicsCommandList* host = host_begin(l);
  if (!host) return false;
  HostList& h = l->host;
  if (h.replay) {
    h.replay = false;
    replay_state(l);
  }
  std::vector<ID3D12Resource*> textures;
  for (const auto& [resource, state] : resources) {
    ID3D12Resource* t = resource ? host_texture(resource) : nullptr;
    if (t) host_use(h, t, state);
    textures.push_back(t);
  }
  const int64_t timed = timing_begin(host, [&] { return "ours: " + std::string(what); });
  run(host, textures, h.lease->keep);
  timing_end(host, timed);
  // What the step bound is not the list's: its root signatures and heaps are set again.
  h.bound = h.mesh_bound = h.heaps_set = h.compute_bound = false;
  h.native_heaps[0] = h.native_heaps[1] = nullptr;
  h.native_compute_root = h.native_graphics_root = nullptr;
  return true;
}

std::atomic<uint64_t> g_last_submitted{0};  // the host fence of the latest submission

bool list_waits_ready(const void* list) {
  const Recording* r = recording_of(list);
  if (!r) return true;
  for (const Command& c : r->commands) {
    if ((c.op == kWaitValue32 || c.op == kWaitValue64) && !wait_ready(c)) return false;
  }
  return true;
}

void after_submitted_work(void (*reach)(void* object, uint64_t value), void* object, uint64_t value) {
  // Nothing in flight (the host GPU has run every submission, no write is pending): at once, as
  // an idle console queue's signal lands.
  const uint64_t last = g_last_submitted.load(std::memory_order_acquire);
  present::HostGpu* gpu = present::host_gpu();
  if ((!last || !gpu || gpu->done(last)) && value_writer().idle()) {
    reach(object, value);
    return;
  }
  ValueWrite w;
  w.reach = reach;
  w.object = object;
  w.value = value;
  value_writer().add(last, {w});
}

namespace {

void frame_record(const Recording& r);

// One list's part of a submission: its recording (copies and value writes run on the host) and
// its closed host list, if any.
struct Piece {
  const Recording* rec = nullptr;
  ID3D12GraphicsCommandList* host = nullptr;
  AllocatorLease* lease = nullptr;  // given back with the submission's fence once sent
  const std::vector<std::string>* dispatched = nullptr;
  const CopyBackWrites* wrote = nullptr;  // what it may have written of the copied-back textures
  uint32_t from = 0, to = UINT32_MAX;  // its commands (a part of the list)
  bool counted = true;                 // the list's first piece: in the frame's summary
  uint32_t generation = 0;             // the device its host list was made on
};

Piece piece_of(const Recording& r, Part& part, bool counted) {
  Piece p;
  p.rec = &r;
  p.host = part.host.Get();
  p.lease = &part.lease;
  p.dispatched = &part.dispatched;
  p.wrote = &part.wrote;
  p.from = part.from;
  p.to = part.to;
  p.counted = counted;
  p.generation = part.generation;
  return p;
}

void submit_pieces(const std::vector<Piece>& pieces) {
  // AMERICAS_REPLAY: the frame lab's capture (each part, in order), under the order lock below, so
  // its order is the host queue's: noted before it, two threads' parts could be noted in one order
  // and reach the GPU in the other (the lock is not first come, first served), and a replay then
  // ran them in an order the frame never had.
  const auto note_pieces = [&] {
    for (const Piece& p : pieces) {
      if (p.rec) replay_note_piece(*p.rec, p.from);
    }
  };
  // A lost device (until the reattach) runs nothing; host lists made on one since lost are
  // dropped: the copies and value writes still happen (on the host), so queues go on.
  present::GpuUse use;
  present::HostGpu* gpu = use.ok() ? present::host_gpu() : nullptr;
  const uint32_t generation = present::gpu_generation();
  std::vector<ID3D12CommandList*> host_lists;
  std::vector<const Piece*> sent;
  std::vector<ValueWrite> writes;
  const uint64_t c0 = cpu_timing_on() ? cpu_ticks() : 0;
  for (const Piece& p : pieces) {
    if (p.counted) frame_record(*p.rec);
    run_copies(*p.rec, p.from, p.to);  // in title memory, before the uploads below read it
    collect_writes(*p.rec, writes, p.from, p.to);
    if (gpu && p.host && p.generation == generation) {
      host_lists.push_back(p.host);
      sent.push_back(&p);
    }
  }
  // The upkeep runs ahead of the title's lists: the page table's changes, textures whose memory
  // the title wrote before submitting, the binding table. It is made and submitted under one
  // lock, so the GPU runs upkeeps in the order they were made and its tables only move forward
  // (several threads submit: the title's queues, held queues' thread). The value writes go to the
  // writer under it too, so they land in submission order: added after the lock, a thread's
  // older writes could land after another's newer ones (2244 over 2245 at the same address).
  if (c0) cpu_timing_add(kMaxSlots + 4, cpu_ticks() - c0);
  static std::mutex order;
  if (host_lists.empty()) {
    std::lock_guard in_order(order);
    note_pieces();
    if (!writes.empty()) value_writer().add(0, std::move(writes));  // nothing runs on the host: in order, now
    return;
  }
  const bool traced = frame_traced();
  LARGE_INTEGER t0{}, t1{}, t2{}, t3{};
  if (traced) QueryPerformanceCounter(&t0);
  std::unique_lock in_order(order);
  note_pieces();
  host_lookups_new_submission();
  if (traced) QueryPerformanceCounter(&t1);
  const uint64_t u0 = c0 ? cpu_ticks() : 0;
  // The host heaps' slots the title changed since (slots read by heap index too),
  // before the upkeep, which uploads the textures new views name.
  native_make_written();
  const uint64_t scanned = c0 ? cpu_ticks() : 0;
  ID3D12CommandList* uploads = upkeep_for_submission();
  if (uploads) host_lists.insert(host_lists.begin(), uploads);
  // Behind the title's lists: the textures they may have written that the title's CPU reads, copied
  // into their title memory (copy_back.h); the title's value writes land after them.
  CopyBackWork back;
  {
    std::vector<const CopyBackWrites*> wrote;
    for (const Piece* p : sent) wrote.push_back(p->wrote);
    if (copy_back_record(wrote, back)) host_lists.push_back(back.list.Get());
  }
  const uint64_t u1 = c0 ? cpu_ticks() : 0;
  if (c0) cpu_timing_add(kMaxSlots + 7 + kCpuScans, scanned - u0);  // (until 2026-12-09 counted in the upkeep's)
  if (c0) cpu_timing_add(kMaxSlots + 5, u1 - scanned);
  if (traced) QueryPerformanceCounter(&t2);
  const uint64_t done = gpu->submit(static_cast<UINT>(host_lists.size()), host_lists.data());
  copy_back_submitted(back, done);
  if (c0) cpu_timing_add(kMaxSlots + 6, cpu_ticks() - u1);
  if (traced) {
    QueryPerformanceCounter(&t3);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const auto ms = [&](LARGE_INTEGER a, LARGE_INTEGER b) { return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart); };
    std::string w;
    size_t n = 0;
    for (const ValueWrite& v : writes) {
      if (!v.reach && !v.query && n++ < 4) w += " 0x" + hex(v.address) + "=" + std::to_string(v.value);
    }
    trace_frame_event("submission %llu: %zu host lists; waited %.3f ms for the order lock, upkeep %.3f ms, submit %.3f ms; writes%s%s",
                      static_cast<unsigned long long>(done), host_lists.size(), ms(t0, t1), ms(t1, t2), ms(t2, t3), w.c_str(), n > 4 ? " ..." : "");
  }
  if (uploads) {
    page_table_submitted(done, uploads);
    bindings_submitted(done, uploads);
  }
  if (!writes.empty()) value_writer().add(done, std::move(writes));
  g_last_submitted.store(done, std::memory_order_release);
  in_order.unlock();
  {
    std::vector<std::string> programs;
    for (const Piece* p : sent) {
      if (!p->dispatched) continue;
      for (const std::string& m : *p->dispatched) {
        if (std::find(programs.begin(), programs.end(), m) == programs.end()) programs.push_back(m);
      }
    }
    note_submitted(done, std::move(programs));
  }
  for (const Piece* p : sent) {
    if (p->lease) p->lease->submitted(done);
  }
}

}  // namespace

void submit_lists(UINT count, void* const* lists) {
  if (!lists) return;
  present::GpuUse use;  // the host lists' spares too
  const bool gpu = present::host_gpu() != nullptr;
  std::vector<Piece> pieces;
  std::vector<HostList*> owners;
  std::vector<Part*> given;  // parts whose host lists go now
  for (UINT i = 0; i < count; ++i) {
    Object* o = object_of_kind(lists[i], list_kind());
    if (!o) continue;
    CommandList* l = static_cast<CommandList*>(o);
    note_list(l, &ListNote::executed);
    note_list(l, &ListNote::submitted);
    HostList& h = l->host;
    if (gpu && h.open) {  // the title submits only closed lists; be safe
      flush_held(l);
      queries_pause(l);
      host_close(h);
    }
    // Its parts before its waits (all met: queue.cpp holds a list whose waits are not), in order.
    for (Part& part : h.parts) {
      pieces.push_back(piece_of(l->rec, part, pieces.empty() || pieces.back().rec != &l->rec));
      if (part.host) given.push_back(&part);
    }
    Piece p;
    p.rec = &l->rec;
    p.from = h.part_from;
    p.counted = h.parts.empty();
    if (gpu && h.ready) {
      p.host = h.list.Get();
      p.lease = &h.lease;
      p.dispatched = &h.dispatched;
      p.wrote = &h.wrote;
      p.generation = h.generation;
      owners.push_back(&h);
    }
    pieces.push_back(p);
  }
  submit_pieces(pieces);
  for (HostList* h : owners) {  // executed: free to record into again
    h->ready = false;
    give_host_list(std::move(h->list), h->generation);
  }
  for (Part* part : given) give_host_list(std::move(part->host), part->generation);
}

uint64_t oldest_held_list_epoch() {
  std::lock_guard g(g_held_epochs_lock);
  return g_held_epochs.empty() ? UINT64_MAX : *g_held_epochs.begin();
}

bool list_closed(const void* list) {
  Object* o = object_of_kind(list, list_kind());
  if (!o) return true;
  CommandList* l = static_cast<CommandList*>(o);
  std::lock_guard g(l->work_lock);
  return l->rec.closed;
}

std::shared_ptr<ListWork> take_list_work(void* list) {
  auto w = std::make_shared<ListWork>();
  Object* o = object_of_kind(list, list_kind());
  if (!o) {
    w->closed.store(true);
    return w;
  }
  CommandList* l = static_cast<CommandList*>(o);
  add_ref(l);
  w->list = l;
  note_list(l, &ListNote::executed);
  note_list(l, &ListNote::held);
  ++g_works_taken;
  std::lock_guard g(l->work_lock);
  if (l->rec.closed) {
    take_closed(l, *w);
  } else {
    l->awaiting.push_back(w);
    const uint64_t n = ++g_executed_open;
    if (n <= 4) logf("d3d12x: a list was executed before its Close (%llu so far): its queue waits for the Close", static_cast<unsigned long long>(n));
  }
  return w;
}

bool list_work_closed(const ListWork& w) { return w.closed.load(std::memory_order_acquire); }

struct AfterBatch {
  void (*f)(void* object, uint64_t value);
  void* object;
  uint64_t value;
};
thread_local std::vector<AfterBatch> t_after_batch;

void begin_part_batch() {
  static thread_local std::vector<BatchedPart> batch;
  t_part_batch = &batch;
}

bool part_batch_open() { return t_part_batch != nullptr; }

void after_part_batch(void (*f)(void* object, uint64_t value), void* object, uint64_t value) {
  t_after_batch.push_back({f, object, value});
}

void flush_part_batch() {
  // What waits for the gathered parts (queues' signals) right after they are submitted.
  struct After {
    ~After() {
      std::vector<AfterBatch> todo;
      todo.swap(t_after_batch);
      for (const AfterBatch& a : todo) a.f(a.object, a.value);
    }
  } after;
  if (!t_part_batch || t_part_batch->empty()) return;
  std::vector<Piece> pieces;
  pieces.reserve(t_part_batch->size());
  for (const BatchedPart& b : *t_part_batch) pieces.push_back(piece_of(b.work->rec, b.work->parts[b.part], b.counted));
  submit_pieces(pieces);
  const uint64_t now = GetTickCount64();
  for (BatchedPart& b : *t_part_batch) {
    ListWork& w = *b.work;
    Part& part = w.parts[b.part];
    if (w.list) {
      std::lock_guard n(g_notes_lock);
      ListNote& note = g_list_notes[w.list];
      note.submitted = now;
      ++note.parts_sent;
    }
    if (part.host) {
      release_epoch(part.epoch);
      give_host_list(std::move(part.host), part.generation);  // executed: the list may record into it again
    }
  }
  t_part_batch->clear();  // the works it kept alive may go now
  t_batch_writes.clear();
}

void end_part_batch() {
  flush_part_batch();
  t_part_batch = nullptr;
}

size_t submit_list_work_parts(const std::shared_ptr<ListWork>& work) {
  ListWork& w = *work;
  size_t sent = 0;
  while (w.next < w.parts.size()) {
    Part& part = w.parts[w.next];
    const bool gated = part.gate != UINT32_MAX && part.gate < w.rec.commands.size() && w.let_go != w.next;
    if (gated && !wait_ready(w.rec.commands[part.gate])) break;
    if (t_part_batch) {
      // Gathered: submitted with the others at flush_part_batch.
      t_part_batch->push_back({work, w.next, !w.counted});
      collect_writes(w.rec, t_batch_writes, part.from, part.to);
      w.counted = true;
      ++w.next;
      ++sent;
      continue;
    }
    // One part at a time: the next one's wait may be met by this one's writes.
    submit_pieces({piece_of(w.rec, part, !w.counted)});
    w.counted = true;
    if (w.list) {
      std::lock_guard n(g_notes_lock);
      ListNote& note = g_list_notes[w.list];
      note.submitted = GetTickCount64();
      ++note.parts_sent;
    }
    if (part.host) {
      release_epoch(part.epoch);
      give_host_list(std::move(part.host), part.generation);  // executed: the list may record into it again
    }
    ++w.next;
    ++sent;
  }
  return sent;
}

bool list_work_done(const ListWork& w) { return w.next >= w.parts.size(); }

std::string describe_list_work(const ListWork& w) {
  std::string text = "list " + hex(reinterpret_cast<uint64_t>(w.list)) + (w.closed.load() ? "" : " (open)") + " part " +
                     std::to_string(w.next) + " of " + std::to_string(w.parts.size());
  if (w.next < w.parts.size()) {
    const uint32_t gate = w.parts[w.next].gate;
    if (gate < w.rec.commands.size()) {
      const Command& c = w.rec.commands[gate];
      const uint32_t bytes = c.op == kWaitValue32 ? 4 : 8;
      text += " waits at 0x" + hex(c.a[0]) + " (comparison " + std::to_string(c.a[1]) + ", reference " +
              std::to_string(bytes == 4 ? (c.a[2] & 0xFFFFFFFFu) : c.a[2]) + ", now " + std::to_string(read_value(c.a[0], bytes)) + ")";
    }
  }
  return text;
}

void let_go_list_work_wait(ListWork& w) {
  if (w.next >= w.parts.size()) return;
  const uint32_t gate = w.parts[w.next].gate;
  if (gate < w.rec.commands.size()) log_unmet_wait(w.rec.commands[gate]);
  w.let_go = w.next;
}

namespace {

// A submitted list's commands, counted (and the first frames' described) for the frame's summary.
void frame_record(const Recording& rec) {
  const Recording* r = &rec;
  FrameLog& f = frame_log();
  std::lock_guard g(f.lock);
  ++f.lists;
  f.commands += static_cast<uint32_t>(r->commands.size());
  const bool world = traced_summary(f.frame + 1);
  // The world frame in full (its last passes, the composite and the image shown, come last; a
  // length limit cut them off, and with them their targets from AMERICAS_DUMP_TARGETS); other
  // summarized frames in brief.
  const bool describe = summarized(f.frame + 1) && (world || f.clears.size() + f.pipelines.size() < 4000u);
  if (describe && world) f.pipelines += " | list";
  for (const Command& c : r->commands) {
    if (c.op < kMaxSlots) ++f.counts[c.op];
    if (describe && world && c.op == kSetRenderTargets) f.pipelines += describe_targets(*r, c);
    if (describe && world && c.op == kClearDepthStencilView) {
      char text[64];
      std::snprintf(text, sizeof text, " cleardepth(flags %llu, %.3g, stencil %llu)", static_cast<unsigned long long>(c.a[1]), c.f[0],
                    static_cast<unsigned long long>(c.a[3]));
      f.pipelines += text;
    }
    if (describe && world && c.op == kExecuteIndirect) f.pipelines += " indirect(" + std::to_string(c.a[1] & 0xFFFFFFFF) + ")";
    if (describe && world && c.op == 129) f.pipelines += " mesh(" + std::to_string(c.a[0] & 0xFFFFFFFF) + ")";
    if (describe && world && c.op == kDispatch) {
      f.pipelines += " dispatch(" + std::to_string(c.a[0] & 0xFFFFFFFF) + "," + std::to_string(c.a[1] & 0xFFFFFFFF) + "," +
                     std::to_string(c.a[2] & 0xFFFFFFFF) + ")";
    }
    if (describe && c.op == kClearRenderTargetView) f.clears += describe_clear(*r, c);
    if (describe && c.op == kSetPipelineState) f.pipelines += " [" + describe_pipeline(reinterpret_cast<const void*>(c.a[0])) + "]";
    if (describe && (c.op == kDrawInstanced || c.op == kDrawIndexedInstanced)) {
      f.pipelines += " " + std::string(c.op == kDrawInstanced ? "draw" : "indexed draw") + "(" + std::to_string(c.a[0] & 0xFFFFFFFF) +
                     " x " + std::to_string(c.a[1] & 0xFFFFFFFF) + ")";
    }
  }
}

}  // namespace

// Where memory goes: the process's commit (video memory allocations count too), the title's own
// physical pages in use, the GPU's local and shared memory against their budgets, and what each
// kind of host resource has made.
void log_memory(uint64_t frame) {
  PROCESS_MEMORY_COUNTERS_EX pm{};
  pm.cb = sizeof pm;
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
  std::string gpu_text = "no GPU";
  if (present::HostGpu* gpu = present::host_gpu()) {
    Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
    if (SUCCEEDED(gpu->adapter.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
        SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) {
      gpu_text = "GPU local " + format_bytes(local.CurrentUsage) + " of " + format_bytes(local.Budget) + ", shared " +
                 format_bytes(shared.CurrentUsage) + " of " + format_bytes(shared.Budget);
      // What the ledger does not hold (pipelines, descriptor heaps, the driver's own, the lab's).
      const uint64_t ours = ledger_video_bytes();
      gpu_text += " (not in the ledger " + format_bytes(local.CurrentUsage > ours ? local.CurrentUsage - ours : 0) + ")";
    }
  }
  const mem::MemoryStats ts = mem::title_memory().stats();
  MEMORYSTATUSEX ram{};  // the PC's RAM: shared GPU memory and our working set come out of it
  ram.dwLength = sizeof ram;
  GlobalMemoryStatusEx(&ram);
  // Windows' commit across every process, with its limit: a run ends with "bad allocation" when
  // it runs out (play-one-home, frame 9000), whatever RAM is free.
  logf("frame %llu: memory: process commit %s, working set %s; title physical pages %s in use, %s touched, in %llu views; %s; RAM %s free of %s; "
       "Windows' commit %s free of %s; made: %s",
       static_cast<unsigned long long>(frame), format_bytes(pm.PrivateUsage).c_str(), format_bytes(pm.WorkingSetSize).c_str(),
       format_bytes(ts.physical_allocated).c_str(), format_bytes(ts.physical_committed).c_str(), static_cast<unsigned long long>(ts.views),
       gpu_text.c_str(),
       format_bytes(ram.ullAvailPhys).c_str(), format_bytes(ram.ullTotalPhys).c_str(), format_bytes(ram.ullAvailPageFile).c_str(),
       format_bytes(ram.ullTotalPageFile).c_str(), host_memory_counts().c_str());
  if (const std::string census = mem::title_memory().census_line(); !census.empty()) {
    logf("frame %llu: %s", static_cast<unsigned long long>(frame), census.c_str());
  }
  if (const std::string homes = mem::title_memory().card_homes_line(); !homes.empty()) {
    logf("frame %llu: %s", static_cast<unsigned long long>(frame), homes.c_str());
  }
  logf("frame %llu: native: %s", static_cast<unsigned long long>(frame), native_counts().c_str());
  if (const std::string rt = rt_counts(); !rt.empty()) logf("frame %llu: ray tracing: %s", static_cast<unsigned long long>(frame), rt.c_str());
}

// Who commits the ~16 MiB blocks that make commit run away during loading: once commit grows,
// VirtualAlloc is watched in every loaded module (the driver's included) and the stacks of the
// first commits of 15-17 MiB are logged.
using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
VirtualAllocFn g_virtual_alloc = nullptr;

LPVOID WINAPI watched_virtual_alloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
  LPVOID r = g_virtual_alloc(address, size, type, protect);
  // Also write-combined commits of 32 MiB and more (run 35's world load: 128 MiB ones among the
  // 15.8 MiB). The first 6 of each, then every 64th: the world load's, not only the boot's.
  const bool combined = (protect & PAGE_WRITECOMBINE) && size >= (32u << 20);
  if ((type & MEM_COMMIT) && ((size >= (15u << 20) && size <= (17u << 20)) || combined)) {
    static std::atomic<int> told[2] = {0, 0};
    const int n = told[combined].fetch_add(1, std::memory_order_relaxed);
    if (n < 6 || n % 64 == 0) {
      void* frames[14] = {};
      const USHORT got = RtlCaptureStackBackTrace(1, 14, frames, nullptr);
      std::string text;
      for (USHORT k = 0; k < got; ++k) {
        text += " " + (process() ? process()->describe_address(reinterpret_cast<uint64_t>(frames[k])) : std::string("?"));
      }
      logf("memory: VirtualAlloc commit of %s (protect 0x%lx) from%s", format_bytes(size).c_str(), protect, text.c_str());
    }
  }
  return r;
}

// The heap's live bytes by caller, sampled (AMERICAS_WATCH_COMMITS): run 36 caught no ~16 MiB
// heap block nor VirtualAlloc commit while commit ran away, so its 15.8 MiB allocations are heap
// segments grown by many small blocks. One allocation in every kSample bytes allocated (on each
// thread) is sampled with its stack and stands for kSample bytes (or its own size, if larger),
// live until it is freed (RtlFreeHeap, RtlReAllocateHeap); log_heap_profile prints the stacks
// holding most. Blocks freed by a module whose imports were not patched stay counted.
namespace heap_profile {
constexpr int64_t kSample = int64_t{1} << 20;
constexpr int kFrames = 48;  // deep enough to leave a driver compiler's recursion (run 38: 12 stayed inside amdxc64.dll)
constexpr uint32_t kStacks = 8192;         // distinct stacks kept (more are counted as dropped)
constexpr uint32_t kLive = uint32_t{1} << 21;  // sampled blocks alive at once (open addressing)
constexpr uint64_t kEmpty = 0, kGone = 1, kWriting = 2;
struct Stack {
  std::atomic<uint32_t> hash{0};
  std::atomic<bool> ready{false};
  void* frames[kFrames] = {};
  int frame_count = 0;
  std::atomic<int64_t> live{0}, total{0};
  int64_t printed = 0;  // live at the last print (the printing thread's)
};
struct Block {
  std::atomic<uint64_t> address{kEmpty};
  uint32_t stack = 0;
  int64_t bytes = 0;
};
Stack* g_stacks = nullptr;  // kStacks, made when the watch starts
Block* g_blocks = nullptr;  // kLive
std::atomic<bool> g_on{false};
std::atomic<uint64_t> g_dropped_stacks{0}, g_dropped_blocks{0};
thread_local int64_t t_left = kSample;

uint32_t slot_of(uint64_t address) { return static_cast<uint32_t>((address >> 4) * 0x9E3779B97F4A7C15ull >> 43) & (kLive - 1); }

void sample(void* block, SIZE_T size) {
  void* frames[kFrames] = {};
  ULONG hash = 0;
  const int got = RtlCaptureStackBackTrace(2, kFrames, frames, &hash);
  if (!hash) hash = 1;
  uint32_t index = UINT32_MAX;
  for (uint32_t k = 0; k < 64; ++k) {
    Stack& st = g_stacks[(hash + k) & (kStacks - 1)];
    uint32_t seen = st.hash.load(std::memory_order_acquire);
    if (seen == 0) {
      if (st.hash.compare_exchange_strong(seen, hash, std::memory_order_acq_rel)) {
        std::memcpy(st.frames, frames, sizeof frames);
        st.frame_count = got;
        st.ready.store(true, std::memory_order_release);
        index = (hash + k) & (kStacks - 1);
        break;
      }
    }
    if (seen == hash) {
      index = (hash + k) & (kStacks - 1);
      break;
    }
  }
  if (index == UINT32_MAX) {
    g_dropped_stacks.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const int64_t bytes = std::max<int64_t>(static_cast<int64_t>(size), kSample);
  const uint64_t address = reinterpret_cast<uint64_t>(block);
  const uint32_t home = slot_of(address);
  for (uint32_t k = 0; k < 64; ++k) {
    Block& b = g_blocks[(home + k) & (kLive - 1)];
    uint64_t seen = b.address.load(std::memory_order_relaxed);
    if ((seen == kEmpty || seen == kGone) && b.address.compare_exchange_strong(seen, kWriting, std::memory_order_acquire)) {
      b.stack = index;
      b.bytes = bytes;
      b.address.store(address, std::memory_order_release);
      g_stacks[index].live.fetch_add(bytes, std::memory_order_relaxed);
      g_stacks[index].total.fetch_add(bytes, std::memory_order_relaxed);
      return;
    }
  }
  g_dropped_blocks.fetch_add(1, std::memory_order_relaxed);
}

void allocated(void* block, SIZE_T size) {
  if (!block || !g_on.load(std::memory_order_relaxed)) return;
  t_left -= static_cast<int64_t>(size);
  if (t_left > 0) return;
  t_left = kSample;
  sample(block, size);
}

void freed(void* block) {
  if (!block || !g_on.load(std::memory_order_relaxed)) return;
  const uint64_t address = reinterpret_cast<uint64_t>(block);
  const uint32_t home = slot_of(address);
  for (uint32_t k = 0; k < 64; ++k) {
    Block& b = g_blocks[(home + k) & (kLive - 1)];
    uint64_t seen = b.address.load(std::memory_order_acquire);
    if (seen == kEmpty) return;
    if (seen == address && b.address.compare_exchange_strong(seen, kWriting, std::memory_order_acquire)) {
      g_stacks[b.stack].live.fetch_sub(b.bytes, std::memory_order_relaxed);
      b.address.store(kGone, std::memory_order_release);
      return;
    }
  }
}

}  // namespace heap_profile

// The same for heap blocks (malloc and HeapAlloc of ~16 MiB are served by the heap straight from
// the kernel, without VirtualAlloc).
using HeapAllocFn = PVOID(NTAPI*)(PVOID, ULONG, SIZE_T);
HeapAllocFn g_heap_alloc = nullptr;
using HeapFreeFn = BOOLEAN(NTAPI*)(PVOID, ULONG, PVOID);
HeapFreeFn g_heap_free = nullptr;
using HeapReAllocFn = PVOID(NTAPI*)(PVOID, ULONG, PVOID, SIZE_T);
HeapReAllocFn g_heap_realloc = nullptr;

BOOLEAN NTAPI watched_heap_free(PVOID heap, ULONG flags, PVOID block) {
  heap_profile::freed(block);
  return g_heap_free(heap, flags, block);
}

PVOID NTAPI watched_heap_realloc(PVOID heap, ULONG flags, PVOID block, SIZE_T size) {
  PVOID r = g_heap_realloc(heap, flags, block, size);
  if (r) {
    heap_profile::freed(block);
    heap_profile::allocated(r, size);
  }
  return r;
}

PVOID NTAPI watched_heap_alloc(PVOID heap, ULONG flags, SIZE_T size) {
  PVOID r = g_heap_alloc(heap, flags, size);
  heap_profile::allocated(r, size);
  if (size >= (15u << 20) && size <= (17u << 20)) {
    static std::atomic<int> told{0};
    if (const int n = told.fetch_add(1, std::memory_order_relaxed); n < 6 || n % 64 == 0) {
      void* frames[14] = {};
      const USHORT got = RtlCaptureStackBackTrace(1, 14, frames, nullptr);
      std::string text;
      for (USHORT k = 0; k < got; ++k) {
        text += " " + (process() ? process()->describe_address(reinterpret_cast<uint64_t>(frames[k])) : std::string("?"));
      }
      logf("memory: heap block of %s from%s", format_bytes(size).c_str(), text.c_str());
    }
  }
  return r;
}

void watch_large_commits() {
  // AMERICAS_WATCH_COMMITS=1 (diagnosis): it costs a check on every heap allocation and free.
  if (!GetEnvironmentVariableA("AMERICAS_WATCH_COMMITS", nullptr, 0)) return;
  static std::once_flag heap_once;
  std::call_once(heap_once, [] {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    void* original = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlAllocateHeap")) : nullptr;
    void* free_original = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlFreeHeap")) : nullptr;
    void* realloc_original = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlReAllocateHeap")) : nullptr;
    if (!original || !free_original || !realloc_original) return;
    heap_profile::g_stacks = new heap_profile::Stack[heap_profile::kStacks];
    heap_profile::g_blocks = new heap_profile::Block[heap_profile::kLive];
    g_heap_alloc = reinterpret_cast<HeapAllocFn>(original);
    g_heap_free = reinterpret_cast<HeapFreeFn>(free_original);
    g_heap_realloc = reinterpret_cast<HeapReAllocFn>(realloc_original);
    // Frees and reallocations first: a block sampled is freed through a patched import.
    const size_t frees = patch_loaded_imports(free_original, reinterpret_cast<void*>(&watched_heap_free));
    const size_t reallocs = patch_loaded_imports(realloc_original, reinterpret_cast<void*>(&watched_heap_realloc));
    heap_profile::g_on.store(true, std::memory_order_release);
    const size_t patched = patch_loaded_imports(original, reinterpret_cast<void*>(&watched_heap_alloc));
    logf("memory: watching heap blocks of ~16 MiB in %zu import slots; the heap's live bytes sampled every %s (frees in %zu slots, "
         "reallocations in %zu)",
         patched, format_bytes(heap_profile::kSample).c_str(), frees, reallocs);
  });
  // Modules loaded since (the driver's compiler, ...): their imports too.
  if (g_heap_alloc && g_heap_free && g_heap_realloc) {
    patch_loaded_imports(reinterpret_cast<void*>(g_heap_free), reinterpret_cast<void*>(&watched_heap_free));
    patch_loaded_imports(reinterpret_cast<void*>(g_heap_realloc), reinterpret_cast<void*>(&watched_heap_realloc));
    patch_loaded_imports(reinterpret_cast<void*>(g_heap_alloc), reinterpret_cast<void*>(&watched_heap_alloc));
  }
  static std::once_flag once;
  std::call_once(once, [] {
    HMODULE base = GetModuleHandleW(L"kernelbase.dll");
    void* original = base ? reinterpret_cast<void*>(GetProcAddress(base, "VirtualAlloc")) : nullptr;
    if (!original) return;
    g_virtual_alloc = reinterpret_cast<VirtualAllocFn>(original);
    const size_t patched = patch_loaded_imports(original, reinterpret_cast<void*>(&watched_virtual_alloc));
    logf("memory: watching VirtualAlloc commits of ~16 MiB in %zu import slots", patched);
  });
}

// The sampled heap's stacks holding most (AMERICAS_WATCH_COMMITS), with what each gained since
// the last print: their frames as module+offset (scripts\symbolize.py names ours from the map).
void log_heap_profile() {
  using namespace heap_profile;
  if (!g_on.load(std::memory_order_acquire) || !g_stacks) return;
  std::vector<uint32_t> order;
  int64_t live = 0;
  for (uint32_t k = 0; k < kStacks; ++k) {
    if (!g_stacks[k].ready.load(std::memory_order_acquire)) continue;
    const int64_t l = g_stacks[k].live.load(std::memory_order_relaxed);
    live += l;
    if (l > 0) order.push_back(k);
  }
  std::sort(order.begin(), order.end(), [](uint32_t a, uint32_t b) {
    return g_stacks[a].live.load(std::memory_order_relaxed) > g_stacks[b].live.load(std::memory_order_relaxed);
  });
  logf("memory: heap live (sampled every %s): %s in %zu stacks (stacks not kept %llu, blocks not kept %llu); the most:",
       format_bytes(kSample).c_str(), format_bytes(static_cast<uint64_t>(std::max<int64_t>(live, 0))).c_str(), order.size(),
       static_cast<unsigned long long>(g_dropped_stacks.load()), static_cast<unsigned long long>(g_dropped_blocks.load()));
  for (size_t k = 0; k < order.size() && k < 12; ++k) {
    Stack& st = g_stacks[order[k]];
    const int64_t l = st.live.load(std::memory_order_relaxed);
    // The first 4 frames, then each frame where the module changes and every one of ours (the
    // way from a driver's depths out to the call of ours that led there).
    std::string text, module_before;
    int shown = 0;
    bool skipped = false;
    for (int f = 0; f < st.frame_count && shown < 28; ++f) {
      const std::string frame = process() ? process()->describe_address(reinterpret_cast<uint64_t>(st.frames[f])) : std::string("?");
      const std::string module = frame.substr(0, frame.find('+'));
      if (f < 4 || module != module_before || module == "americas_rt.dll") {
        text += (skipped ? " .. " : " ") + frame;
        skipped = false;
        ++shown;
      } else {
        skipped = true;
      }
      module_before = module;
    }
    logf("memory:   %s live (%s%s since the last look, %s allocated in all) from%s", format_bytes(static_cast<uint64_t>(l)).c_str(),
         l >= st.printed ? "+" : "-", format_bytes(static_cast<uint64_t>(l >= st.printed ? l - st.printed : st.printed - l)).c_str(),
         format_bytes(static_cast<uint64_t>(st.total.load(std::memory_order_relaxed))).c_str(), text.c_str());
  }
  for (uint32_t k = 0; k < kStacks; ++k) {
    if (g_stacks[k].ready.load(std::memory_order_acquire)) g_stacks[k].printed = g_stacks[k].live.load(std::memory_order_relaxed);
  }
}

std::atomic<uint64_t> g_frames_presented{0};

uint64_t frames_presented() { return g_frames_presented.load(std::memory_order_relaxed); }

// "auto": from 20 frames after the first wait let go (the world's frames).
std::atomic<uint64_t> g_trace_from{UINT64_MAX};
// AMERICAS_TRACE_FRAMES=world+N: N frames after the world's (the frame summary's world frame, the
// 30th frame of over 100 lists): its frame number moves between runs with the loading time.
std::atomic<uint64_t> g_trace_after_world{UINT64_MAX};
// AMERICAS_TRACE_FRAMES=fps:N: from the frame after the first 5-second window of frame pacing at
// N frames a second or more (log_frame_pacing): the frames of steady play, after the world's
// loading (fps under 6 for minutes) and its menus (30).
double g_trace_at_fps = 0;

void start_frame_trace_soon() {
  frame_traced();  // reads the setting
  uint64_t expected = UINT64_MAX - 1;
  g_trace_from.compare_exchange_strong(expected, g_frames_presented.load() + 20);
}

bool frame_traced() {
  static const bool asked = [] {
    char text[24] = {};
    if (!GetEnvironmentVariableA("AMERICAS_TRACE_FRAMES", text, sizeof text)) return false;
    if (std::strncmp(text, "world+", 6) == 0) {
      g_trace_after_world = std::strtoull(text + 6, nullptr, 10);
      g_trace_from = UINT64_MAX - 1;  // set when the world comes
    } else if (std::strncmp(text, "fps:", 4) == 0) {
      g_trace_at_fps = std::strtod(text + 4, nullptr);
      g_trace_from = UINT64_MAX - 1;  // set by the frame pacing
    } else {
      g_trace_from = std::strcmp(text, "auto") == 0 ? UINT64_MAX - 1 : std::strtoull(text, nullptr, 10);
    }
    return true;
  }();
  if (!asked) return false;
  const uint64_t from = g_trace_from.load(std::memory_order_relaxed);
  const uint64_t f = g_frames_presented.load(std::memory_order_relaxed);
  return from < UINT64_MAX - 1 && f >= from && f < from + 3;
}

void trace_frame_event(const char* format, ...) {
  if (!frame_traced()) return;
  static LARGE_INTEGER frequency{}, start{};
  static std::once_flag once;
  std::call_once(once, [] {
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
  });
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  char text[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(text, sizeof text, format, args);
  va_end(args);
  logf("trace: %9.3f [%5lu] %s", 1000.0 * static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(frequency.QuadPart),
       GetCurrentThreadId(), text);
}

// Frame pacing, every 5 s of presents: how many, per second, the longest frame (from one present
// to the next) and how many took over 66.7 ms (under 15 a second). The runs' measure of playable.
static void log_frame_pacing() {
  static const int64_t frequency = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  static std::mutex lock;
  static int64_t last = 0, window = 0;
  static uint64_t frames = 0, slow = 0;
  static double longest = 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  std::lock_guard g(lock);
  if (last) {
    const double ms = 1000.0 * static_cast<double>(now.QuadPart - last) / static_cast<double>(frequency);
    longest = std::max(longest, ms);
    slow += ms > 1000.0 / 15.0;
    ++frames;
  } else {
    window = now.QuadPart;
  }
  last = now.QuadPart;
  const double span = static_cast<double>(now.QuadPart - window) / static_cast<double>(frequency);
  if (span < 5.0) return;
  logf("frames: %llu in %.1f s (%.1f a second), the longest %.0f ms, %llu over 66.7 ms (under 15 a second); at %.1f s", static_cast<unsigned long long>(frames),
       span, static_cast<double>(frames) / span, longest, static_cast<unsigned long long>(slow), run_seconds());
  // AMERICAS_TRACE_FRAMES=fps:N: in the world (the world frame seen) and at N a second or more.
  frame_traced();  // reads the setting
  if (g_trace_at_fps > 0 && static_cast<double>(frames) / span >= g_trace_at_fps && g_world_summary.load() != UINT64_MAX) {
    uint64_t expected = UINT64_MAX - 1;
    if (g_trace_from.compare_exchange_strong(expected, g_frames_presented.load() + 1)) {
      logf("trace: %.1f frames a second: the next 3 frames traced (AMERICAS_TRACE_FRAMES=fps:%g)", static_cast<double>(frames) / span, g_trace_at_fps);
    }
  }
  frames = slow = 0;
  longest = 0;
  window = now.QuadPart;
}

// The frame summaries' thread: what the presents report (the memory line, the library saved,
// the counts and the frame's pipelines and draws) is written here, not in the present: that runs
// as the graphics queue's op with the queue's lock held, and the queue took no work while a
// summary ran (run 1218-0437's trace: nothing submitted for 1,123 ms at frame 1348's summary).
void post_summary(std::function<void()> job) {
  struct Summaries {
    std::mutex lock;
    std::condition_variable posted;
    std::deque<std::function<void()>> jobs;
  };
  static Summaries* const s = [] {
    auto* made = new Summaries;
    std::thread([made] {
      for (;;) {
        std::function<void()> next;
        {
          std::unique_lock g(made->lock);
          made->posted.wait(g, [&] { return !made->jobs.empty(); });
          next = std::move(made->jobs.front());
          made->jobs.pop_front();
        }
        next();
      }
    }).detach();
    return made;
  }();
  {
    std::lock_guard g(s->lock);
    s->jobs.push_back(std::move(job));
  }
  s->posted.notify_one();
}

void frame_present() {
  g_frames_presented.fetch_add(1, std::memory_order_relaxed);
  log_frame_pacing();
  debug_buffer_ready();  // AMERICAS_DEBUG_BUFFER: made at the first present
  report_indirect();
  report_watch_writes();  // AMERICAS_WATCH_WRITES
  bindings_frame_ended();
  timing_frame(false);
  FrameLog& f = frame_log();
  {
    // The memory thread: the memory line every 2 s while commit grows by 1 GiB or more (during
    // loading the title presents no frames for long stretches, and commit jumped there unseen), and
    // who holds the process's memory (log_memory_owners, a walk of the address space) when a commit
    // is refused for the memory limit. The walk every 60 s and at each 1 GiB only with
    // AMERICAS_MEMORY_OWNERS=1: each is ~200,000 regions, 0.5-0.9 s of a core (run 1218-1734: 2.0%
    // of the CPU's running samples in the stress flight).
    static std::once_flag once;
    std::call_once(once, [] {
      std::thread([] {
        uint64_t logged_at = 0;
        ULONGLONG owners_at = 0;
        const bool owners = GetEnvironmentVariableA("AMERICAS_MEMORY_OWNERS", nullptr, 0) != 0;
        for (;;) {
          const bool limit = WaitForSingleObject(mem::memory_limit_event(), 2000) == WAIT_OBJECT_0;
          PROCESS_MEMORY_COUNTERS_EX pm{};
          pm.cb = sizeof pm;
          GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
          const bool grew = pm.PrivateUsage >= logged_at + (uint64_t{1} << 30);
          if (grew) {
            logged_at = pm.PrivateUsage;
            log_memory(frame_log().frame);
            watch_large_commits();
            log_heap_profile();
          }
          if (limit || (owners && (grew || GetTickCount64() >= owners_at + 60000))) {
            owners_at = GetTickCount64();
            log_memory_owners(limit ? "a commit refused for the memory limit" : grew ? "commit grew 1 GiB" : nullptr);
            if (limit) Sleep(5000);  // one breakdown per refusal burst
          }
        }
      }).detach();
    });
  }
  std::lock_guard g(f.lock);
  ++f.frame;
  g_summary_frame.store(f.frame, std::memory_order_relaxed);
  {
    // Commit can jump within seconds (one run went from 15 to 25 GB between two summaries): the
    // memory line also goes out at every 2 GiB more than when it last did.
    static uint64_t logged_at = 0;
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
    if (pm.PrivateUsage >= logged_at + (uint64_t{2} << 30)) {
      logged_at = pm.PrivateUsage;
      post_summary([frame = f.frame] { log_memory(frame); });
    }
  }
  if (summarized(f.frame) && traced_summary(f.frame)) {
    // At the frame's end, with the GPU's state as the frame left it (diagnosis settings only).
    report_pipeline_stats();  // AMERICAS_PIPELINE_STATS
    report_debug_buffer();    // AMERICAS_DEBUG_BUFFER
    dump_frame_targets();     // AMERICAS_DUMP_TARGETS
  }
  if (summarized(f.frame)) {
    std::string ops;
    for (int op = 0; op < kMaxSlots; ++op) {
      if (!f.counts[op]) continue;
      const char* name = op_name(static_cast<uint16_t>(op));
      ops += (ops.empty() ? "" : ", ") + (name ? std::string(name) : "slot " + std::to_string(op)) + " " +
             std::to_string(f.counts[op]);
    }
    post_summary([frame = f.frame, lists = f.lists, commands = f.commands, ops = std::move(ops), clears = std::move(f.clears),
                  pipelines = std::move(f.pipelines)] {
      logf("frame %llu: %u lists, %u commands: %s; draws so far on the GPU %llu, waiting for shaders %llu; dispatches %llu, "
           "waiting %llu; list waits let go %llu; ExecuteIndirect run %llu, not run %llu; lists executed before Close %llu, "
           "taken by held queues %llu",
           static_cast<unsigned long long>(frame), lists, commands, ops.c_str(),
           static_cast<unsigned long long>(g_draws_run.load()), static_cast<unsigned long long>(g_draws_skipped.load()),
           static_cast<unsigned long long>(g_dispatches_run.load()),
           static_cast<unsigned long long>(g_dispatches_skipped.load()), static_cast<unsigned long long>(g_waits_let_go.load()),
           static_cast<unsigned long long>(g_indirect_run.load()), static_cast<unsigned long long>(g_indirect_skipped.load()),
           static_cast<unsigned long long>(g_executed_open.load()), static_cast<unsigned long long>(g_works_taken.load()));
      log_memory(frame);
      save_pipeline_cache();  // what this run compiled, for the next one
      logf("frame %llu: %s", static_cast<unsigned long long>(frame), pipeline_cache_counts().c_str());
      logf("frame %llu: compute pipelines %s; copies done on the GPU %llu, in title memory %llu, not done %llu; UAV clears done %llu, "
           "not done %llu; copies, clears and argument copies over lazy-pool pages without a tile when recorded %llu (%llu pages)",
           static_cast<unsigned long long>(frame), compute_pipeline_counts().c_str(),
           static_cast<unsigned long long>(g_gpu_copies.load() + g_texel_copies.load()),
           static_cast<unsigned long long>(copies_done()), static_cast<unsigned long long>(copies_skipped()), static_cast<unsigned long long>(g_clears_done.load()),
           static_cast<unsigned long long>(g_clears_skipped.load()), static_cast<unsigned long long>(g_untiled_helpers.load()),
           static_cast<unsigned long long>(g_untiled_helper_pages.load()));
      logf("frame %llu: lifted pipelines: %s", static_cast<unsigned long long>(frame), lifted_pipeline_counts().c_str());
      logf("frame %llu: %s", static_cast<unsigned long long>(frame), copy_back_report().c_str());
      logf("frame %llu: occlusion queries: begun %llu, counted in %llu segments (most open at once %llu), resolved %llu (%llu with samples)",
           static_cast<unsigned long long>(frame), static_cast<unsigned long long>(g_queries_begun.load()),
           static_cast<unsigned long long>(g_query_segments.load()), static_cast<unsigned long long>(g_queries_open_most.load()),
           static_cast<unsigned long long>(g_queries_resolved.load()), static_cast<unsigned long long>(g_queries_seen.load()));
      logf("frame %llu: skipped so far: %s", static_cast<unsigned long long>(frame), skip_counts().c_str());
      if (!clears.empty()) logf("frame %llu: render-target clears:%s", static_cast<unsigned long long>(frame), clears.c_str());
      // In pieces: a log line holds 2 KiB, a world frame's description hundreds.
      for (size_t at = 0, part = 1; at < pipelines.size(); at += 1800, ++part) {
        logf("frame %llu: pipelines and draws (%zu):%s", static_cast<unsigned long long>(frame), part, pipelines.substr(at, 1800).c_str());
      }
    });
  }
  // The world's frames have 150-250 lists; the last loading screens already over 100.
  static uint32_t busy_frames = 0;
  if (f.lists > 100 && ++busy_frames == 30 && g_world_summary.load(std::memory_order_relaxed) == UINT64_MAX) {
    g_world_summary = f.frame + 2;
    frame_traced();  // reads AMERICAS_TRACE_FRAMES
    if (const uint64_t after = g_trace_after_world.load(); after != UINT64_MAX) g_trace_from = f.frame + 2 + after;
  }
  f.lists = f.commands = 0;
  std::memset(f.counts, 0, sizeof f.counts);
  f.clears.clear();
  f.pipelines.clear();
}

HRESULT create_allocator(uint32_t type, const GUID* riid, void** out) {
  if (!out) return E_POINTER;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 8) logf("d3d12x: CreateCommandAllocator(type %u, iid %s)", type, riid ? guid_text(*riid).c_str() : "null");
  Allocator* a = make_object<Allocator>(allocator_kind());
  a->type = type;
  *out = a;
  return S_OK;
}

HRESULT create_command_list(const uint32_t* desc, Object* allocator, Object* pipeline, const GUID* riid, void** out) {
  if (!out) return E_POINTER;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 8) {
    logf("d3d12x: CreateCommandListX(desc %08x %08x %08x %08x, allocator %p, pipeline %p, iid %s)", desc ? desc[0] : 0,
         desc ? desc[1] : 0, desc ? desc[2] : 0, desc ? desc[3] : 0, static_cast<void*>(allocator),
         static_cast<void*>(pipeline), riid ? guid_text(*riid).c_str() : "null");
  }
  CommandList* l = make_object<CommandList>(list_kind());
  if (desc) std::memcpy(l->desc, desc, sizeof l->desc);
  l->allocator = allocator;
  *out = l;
  return S_OK;
}

// ---- the frame lab (replay.cpp) ----

uint64_t world_frame_number() { return g_world_summary.load(std::memory_order_relaxed); }

void report_debug_buffer_now() { report_debug_buffer(); }

bool arm_draw_counts(const std::string& text) {
  DrawCounts& d = draw_counts();
  std::lock_guard g(d.lock);
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return false;
  if (!d.occlusion) {
    D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_OCCLUSION, DrawCounts::kMax, 0};
    D3D12_QUERY_HEAP_DESC s{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, DrawCounts::kMax, 0};
    D3D12_HEAP_PROPERTIES rb{};
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    const uint64_t bytes = uint64_t{DrawCounts::kMax} * (8 + sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
    D3D12_RESOURCE_DESC b{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                          D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(gpu->device->CreateQueryHeap(&q, IID_PPV_ARGS(&d.occlusion))) || FAILED(gpu->device->CreateQueryHeap(&s, IID_PPV_ARGS(&d.stats))) ||
        FAILED(gpu->device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&d.back)))) {
      d.occlusion.Reset();
      return false;
    }
  }
  d.text = text;
  d.names.clear();
  d.armed = true;
  return true;
}

void arm_op_limit(uint64_t k) {
  std::lock_guard g(g_op_lock);
  g_op_last.clear();
  g_op_next.clear();
  g_ops_seen = g_ops_ran = g_op_commands = 0;
  g_op_last_rank = 0;
  g_op_next_rank = UINT64_MAX;
  g_op_limit = k;
}

void arm_replay_taps(std::vector<ReplayTap> taps) {
  std::lock_guard g(g_op_lock);
  g_taps = std::move(taps);
  g_taps_taken = 0;
}

size_t replay_taps_taken() {
  std::lock_guard g(g_op_lock);
  g_taps.clear();
  return g_taps_taken;
}

std::string op_limit_report() {
  const uint64_t limit = g_op_limit.exchange(UINT64_MAX);
  std::lock_guard g(g_op_lock);
  return "ran " + std::to_string(g_ops_ran) + " of " + std::to_string(g_ops_seen) + " draws and dispatches (commands up to the " +
         std::to_string(std::min(limit, g_op_commands)) + "th of " + std::to_string(g_op_commands) + " in the GPU's order); the last run: " +
         (g_op_last.empty() ? "-" : g_op_last) + "; the next: " + (g_op_next.empty() ? "-" : g_op_next);
}

// After a replay or a live capture (the GPU idle): each counted draw's results, in the order
// recorded; disarms.
void report_draw_counts(bool last) {
  DrawCounts& d = draw_counts();
  std::lock_guard g(d.lock);
  if (!d.armed) return;
  d.armed = false;
  const uint8_t* p = nullptr;
  if (!d.back || FAILED(d.back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) return;
  uint64_t none = 0;
  const size_t from = last && d.names.size() > 400 ? d.names.size() - 400 : 0;
  for (size_t i = 0; i < d.names.size(); ++i) {
    uint64_t samples = 0;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS s{};
    std::memcpy(&samples, p + i * 8, 8);
    std::memcpy(&s, p + uint64_t{DrawCounts::kMax} * 8 + i * sizeof s, sizeof s);
    none += samples == 0;
    if (i >= from && i < from + 400) {
      logf("lab count %zu: samples passed %llu, VS runs %llu, primitives %llu -> rasterized %llu, PS runs %llu: %s", i,
           static_cast<unsigned long long>(samples), static_cast<unsigned long long>(s.VSInvocations),
           static_cast<unsigned long long>(s.CInvocations), static_cast<unsigned long long>(s.CPrimitives),
           static_cast<unsigned long long>(s.PSInvocations), d.names[i].c_str());
    }
  }
  const D3D12_RANGE nothing{0, 0};
  d.back->Unmap(0, &nothing);
  logf("lab: %zu draws counted, %llu of them passed no sample", d.names.size(), static_cast<unsigned long long>(none));
}

void note_recording_targets(const Recording& r) {
  for (const Command& c : r.commands) {
    if (c.op == kSetRenderTargets) describe_targets(r, c);
  }
}

namespace {
// Each command's place in the order the GPU runs a frame's lists, from 1 (UINT64_MAX: none); the
// count in `total`. A list's parts begin at its start and after each memory-value wait
// (cut_at_wait); they go in the frame's order of submission (steps), then those it did not
// submit, list by list (as replay_recordings submits them).
std::vector<std::vector<uint64_t>> gpu_order(const std::vector<std::shared_ptr<Recording>>& recordings,
                                             const std::vector<std::pair<size_t, uint32_t>>& steps, uint64_t* total) {
  std::vector<std::vector<uint64_t>> rank(recordings.size());
  std::vector<std::vector<uint32_t>> starts(recordings.size());
  for (size_t i = 0; i < recordings.size(); ++i) {
    const std::vector<Command>& cs = recordings[i]->commands;
    rank[i].assign(cs.size(), UINT64_MAX);
    starts[i].push_back(0);
    for (uint32_t c = 0; c < cs.size(); ++c) {
      if (cs[c].op == kWaitValue32 || cs[c].op == kWaitValue64) starts[i].push_back(c + 1);
    }
  }
  uint64_t next = 0;
  const auto place = [&](size_t i, uint32_t from) {
    const std::vector<uint32_t>& st = starts[i];
    const auto it = std::find(st.begin(), st.end(), from);
    if (it == st.end()) return;
    const uint32_t to = it + 1 == st.end() ? static_cast<uint32_t>(rank[i].size()) : *(it + 1);
    for (uint32_t c = from; c < to && c < rank[i].size(); ++c) {
      if (rank[i][c] == UINT64_MAX) rank[i][c] = ++next;
    }
  };
  for (const auto& [i, from] : steps) {
    if (i < recordings.size()) place(i, from);
  }
  for (size_t i = 0; i < recordings.size(); ++i) {
    for (const uint32_t from : starts[i]) place(i, from);
  }
  *total = next;
  return rank;
}
}  // namespace

size_t write_frame_commands(const std::vector<std::shared_ptr<Recording>>& recordings, const std::vector<std::pair<size_t, uint32_t>>& steps,
                            const std::string& path) {
  uint64_t total = 0;
  const std::vector<std::vector<uint64_t>> rank = gpu_order(recordings, steps, &total);
  std::vector<std::tuple<uint64_t, size_t, uint32_t>> order;
  for (size_t i = 0; i < rank.size(); ++i) {
    for (uint32_t c = 0; c < rank[i].size(); ++c) order.emplace_back(rank[i][c], i, c);
  }
  std::sort(order.begin(), order.end());
  std::ofstream f(path, std::ios::binary);
  f << "# the frame's commands that bind targets and pipelines, draw, dispatch, copy, clear, wait, write or order (barriers, syncs), in the GPU's order of "
    << total << " (\"upto k\" runs the draws and dispatches numbered up to k): number, list, command, what\n";
  size_t lines = 0;
  const auto args = [](const Command& c, int n) {
    std::string text;
    for (int k = 0; k < n; ++k) text += " 0x" + hex(c.a[k]);
    return text;
  };
  for (const auto& [k, i, c] : order) {
    const Recording& r = *recordings[i];
    const Command& cmd = r.commands[c];
    std::string what;
    switch (cmd.op) {
      case kSetRenderTargets: what = describe_targets(r, cmd); break;
      case kSetPipelineState: {
        const void* p = reinterpret_cast<const void*>(cmd.a[0]);
        const std::string marker = compute_marker_of(p);  // (a compute pipeline's blocks name no program)
        what = " [" + describe_pipeline(p) + (marker.empty() ? std::string() : " program " + marker.substr(0, 16)) + "]";
        break;
      }
      case kDrawInstanced:
      case kDrawIndexedInstanced:
        what = " (" + std::to_string(cmd.a[0] & 0xFFFFFFFF) + " x " + std::to_string(cmd.a[1] & 0xFFFFFFFF) + ")";
        break;
      case kDispatch:
        what = " (" + std::to_string(cmd.a[0] & 0xFFFFFFFF) + "," + std::to_string(cmd.a[1] & 0xFFFFFFFF) + "," + std::to_string(cmd.a[2] & 0xFFFFFFFF) + ")";
        break;
      case kExecuteIndirect: what = " (at most " + std::to_string(cmd.a[1] & 0xFFFFFFFF) + ")" + args(cmd, 4); break;
      case 129: what = " (" + std::to_string(cmd.a[0] & 0xFFFFFFFF) + ")"; break;
      case kClearRenderTargetView: what = describe_clear(r, cmd); break;
      case kClearDepthStencilView:
      case kClearUavUint:
      case kClearUavFloat:
      case kDiscardResource:
      case kCopyBufferRegion:
      case kCopyTextureRegion:
      case kCopyResource:
      case kCopyTiles:
      case kCopyMemoryToMemory:
      case kResolveSubresource:
      case kWaitValue32:
      case kWaitValue64:
      case kWriteValue32:
      case kWriteValue64:
      case kResourceBarrier:
      case kBarrier:
      case kSyncTopOfPipe:
      case kSyncBottomOfPipe: what = args(cmd, 4); break;
      default: continue;
    }
    f << k << '\t' << i << '\t' << c << '\t' << op_name(cmd.op) << what << '\n';
    ++lines;
  }
  return lines;
}

// Each recording translated again into a list of ours (made once, reset each time), command by
// command as the title recorded it, and closed; then their parts (cut at their memory-value waits)
// submitted in the order the frame submitted them (`steps`: recording, the part's first command),
// so work another queue's list waited for comes before it, as in the frame. The title stands still
// meanwhile (its render thread is in the lab), so what the commands name is alive.
void replay_recordings(const std::vector<std::shared_ptr<Recording>>& recordings, const std::vector<std::pair<size_t, uint32_t>>& steps,
                       std::vector<void*>& lists) {
  // "upto": each command's place in the GPU's order (gpu_order).
  std::vector<std::vector<uint64_t>> rank;
  bool taps = false;
  {
    std::lock_guard g(g_op_lock);
    taps = !g_taps.empty();
  }
  if (taps || g_op_limit.load(std::memory_order_relaxed) != UINT64_MAX) {
    uint64_t total = 0;
    rank = gpu_order(recordings, steps, &total);
    std::lock_guard g(g_op_lock);
    g_op_commands = total;
  }
  for (size_t i = 0; i < recordings.size(); ++i) {
    if (lists.size() <= i) lists.push_back(make_object<CommandList>(list_kind()));
    auto* l = static_cast<CommandList*>(lists[i]);
    const bool timed = cpu_timing_on();
    uint64_t t0 = timed ? cpu_ticks() : 0;
    list_reset(l, nullptr, nullptr);
    if (timed) cpu_timing_add(kMaxSlots + 1, cpu_ticks() - t0);
    const Recording& r = *recordings[i];
    l->rec.data = r.data;
    l->rec.commands.reserve(r.commands.size());
    // Each command where it stands in the GPU's order; AMERICAS_INDIRECT_PER_CALL=1 (the lab's
    // `set`, diagnosis): each indirect call's copy and barrier where the call stands, to measure
    // the batches against.
    char per_call[4] = {};
    t_hold_off = !rank.empty() || (GetEnvironmentVariableA("AMERICAS_INDIRECT_PER_CALL", per_call, sizeof per_call) == 1 && per_call[0] == '1');
    for (size_t c = 0; c < r.commands.size(); ++c) {
      l->rec.commands.push_back(r.commands[c]);
      if (!rank.empty()) t_op_rank = rank[i][c];
      forward(l, l->rec.commands.back());
      if (taps) take_taps(l->host, rank[i][c]);
    }
    t_op_rank = UINT64_MAX;
    t_hold_off = false;
    t0 = timed ? cpu_ticks() : 0;
    list_close(l);
    if (timed) cpu_timing_add(kMaxSlots + 2, cpu_ticks() - t0);
  }
  const bool gpu = present::host_gpu() != nullptr;
  std::vector<std::vector<bool>> sent(recordings.size());
  const auto submit_part = [&](size_t i, uint32_t from) {
    auto* l = static_cast<CommandList*>(lists[i]);
    HostList& h = l->host;
    std::vector<bool>& done = sent[i];
    done.resize(h.parts.size() + 1);
    for (size_t k = 0; k < h.parts.size(); ++k) {
      if (h.parts[k].from != from || done[k]) continue;
      done[k] = true;
      const uint64_t t0 = cpu_timing_on() ? cpu_ticks() : 0;
      submit_pieces({piece_of(l->rec, h.parts[k], from == 0)});
      if (t0) cpu_timing_add(kMaxSlots + 3, cpu_ticks() - t0);
      return;
    }
    if (h.part_from == from && !done.back()) {  // the part after its last wait
      done.back() = true;
      Piece p;
      p.rec = &l->rec;
      p.from = h.part_from;
      p.counted = h.parts.empty();
      if (gpu && h.ready) {
        p.host = h.list.Get();
        p.lease = &h.lease;
        p.dispatched = &h.dispatched;
        p.wrote = &h.wrote;
        p.generation = h.generation;
      }
      const uint64_t t0 = cpu_timing_on() ? cpu_ticks() : 0;
      submit_pieces({p});
      if (t0) cpu_timing_add(kMaxSlots + 3, cpu_ticks() - t0);
    }
  };
  for (const auto& [i, from] : steps) {
    if (i < recordings.size()) submit_part(i, from);
  }
  // Parts the frame did not submit (its lists' later parts went after its present): in order now.
  for (size_t i = 0; i < recordings.size(); ++i) {
    auto* l = static_cast<CommandList*>(lists[i]);
    HostList& h = l->host;
    for (const Part& part : h.parts) submit_part(i, part.from);
    submit_part(i, h.part_from);
    h.ready = false;
    give_host_list(std::move(h.list), h.generation);
    for (Part& part : h.parts) give_host_list(std::move(part.host), part.generation);
  }
}

// The frame lab: the GPU timing of a replay, reported at once (replay.cpp).
namespace {
void cpu_timing_report(bool now) {
  const uint64_t at = GetTickCount64();
  uint64_t since = g_cpu_timing.since.load(std::memory_order_relaxed);
  if (!since) {
    g_cpu_timing.since.compare_exchange_strong(since, at);
    if (!now) return;
  }
  if (!now && at - since < 5000) return;
  if (!g_cpu_timing.since.compare_exchange_strong(since, at)) return;  // another thread reports
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  const double per_ms = static_cast<double>(f.QuadPart) / 1000.0;
  std::vector<std::pair<double, size_t>> top;
  double all = 0;
  uint64_t calls = 0;
  std::vector<uint64_t> n(CpuTiming::kSlots), ticks(CpuTiming::kSlots);
  {
    std::lock_guard g(g_cpu_timing.blocks_lock);
    for (const auto& b : g_cpu_timing.blocks) {
      for (size_t k = 0; k < CpuTiming::kSlots; ++k) {
        ticks[k] += b->ticks[k].exchange(0, std::memory_order_relaxed);
        n[k] += b->calls[k].exchange(0, std::memory_order_relaxed);
      }
    }
  }
  for (size_t k = 0; k < CpuTiming::kSlots; ++k) {
    const double ms = static_cast<double>(ticks[k]) / per_ms;
    if (!n[k]) continue;
    all += ms;
    calls += n[k];
    top.push_back({ms, k});
  }
  if (top.empty()) return;
  std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
  std::string line;
  for (size_t k = 0; k < top.size() && k < 40; ++k) {
    const size_t slot = top[k].second;
    static const char* const extra[CpuTiming::kExtra] = {"(host list closes)", "(lab: list resets)", "(lab: list closes)", "(lab: submissions)",
                                                            "(submit: copies)", "(submit: upkeep)", "(submit: ExecuteCommandLists)",
                                                            // the CpuPart order (cpu_timing.h)
                                                            "(upkeep: page table)", "(upkeep: end_upkeep)", "(end_upkeep: reclaim)",
                                                            "(end_upkeep: title writes)", "(end_upkeep: CPU writes)",
                                                            "(end_upkeep: uploads)", "(submit: scans)", "(upkeep: shadows)",
                                                            "(uploads: choose)", "(uploads: CPU reads)", "(uploads: GPU commands)",
                                                            "(uploads: levels grown)", "(uploads: lazy-pool copies)", "(dispatch: pipeline lookups)",
                                                            "(bind: native tables)", "(native tables: lock wait)", "(bind: heaps, roots)",
                                                            "(indirect: setup)", "(indirect: argument copy)",
                                                            "(page table: lock wait)", "(page table: tiles)", "(page table: lazy pages taken)",
                                                            "(page table: entries' upload)", "(page table: rebuilt copies)",
                                                            "(page table: lazy-pool copies)", "(lazy copies: upload buffer)",
                                                            "(lazy copies: views watched)", "(lazy copies: bytes copied)",
                                                            "(lazy copies: GPU copies recorded)", "(native tables: the look)",
                                                            "(native tables: shadows)", "(native lock alone: scans, maker)",
                                                            "(native lock alone: shadows given back)", "(native lock alone: heap lookups)",
                                                            "(native lock alone: samplers)", "(native lock alone: a bind)",
                                                            "(table fills: slots copied or made)", "(table fills: a slot's users noted)",
                                                            "(indirect: pages wanted)", "(indirect: DRED names)", "(table fills: lock wait)",
                                                            "(uploads: dirty walk)", "(uploads: held levels found)", "(native tables: shadows' copies)",
                                                            "(lazy copies: views found)", "(page table: tile calls, the lock let go)", "(structure views: lock wait)",
                                                            "(structures: lock held planning)", "(structures: lock held for finished builds)",
                                                            "(card pages: read back for a fault)", "(reclaim: buffers done)", "(reclaim: dropped textures)",
                                                            "(reclaim: objects let go)", "(reclaim: pools trimmed)"};
    static_assert(CpuTiming::kExtra == 7 + kCpuParts, "a name for every part");
    const char* name = slot >= kMaxSlots ? extra[slot - kMaxSlots] : op_name(static_cast<uint16_t>(slot));
    char part[160];
    std::snprintf(part, sizeof part, "%s%s %.1f ms / %llu (%.1f us)", line.empty() ? "" : "; ", name ? name : "?", top[k].first,
                  static_cast<unsigned long long>(n[slot]), 1000.0 * top[k].first / static_cast<double>(n[slot]));
    line += part;
  }
  logf("cpu timing: %.0f ms in %llu commands and closes: %s", all, static_cast<unsigned long long>(calls), line.c_str());
}
}  // namespace
uint64_t cpu_timing_start() { return cpu_timing_on() ? cpu_ticks() : 0; }
void cpu_timing_stop(CpuPart part, uint64_t started) {
  if (started) cpu_timing_add(kMaxSlots + 7 + part, cpu_ticks() - started);
}
void cpu_timing_span(CpuPart part, uint64_t ticks) { cpu_timing_add(kMaxSlots + 7 + part, ticks); }
void lab_timing_report() {
  timing_frame(true);
  if (cpu_timing_on()) cpu_timing_report(true);
}

void lab_switches_changed() { g_lab_switches.fetch_add(1, std::memory_order_release); }

}  // namespace am::rt::d3d12x

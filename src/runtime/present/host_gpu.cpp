#include "runtime/present/host_gpu.h"

#include <d3d12sdklayers.h>
#include <winternl.h>  // NTSTATUS, for d3dkmthk.h
#include <d3dkmthk.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <string>

#include "core/text.h"
#include "runtime/log.h"
#include "runtime/memory/region_sites.h"
#include "runtime/present/removal_watch.h"

namespace am::rt::present {

using Microsoft::WRL::ComPtr;

bool card_memory(uint64_t& size, uint64_t& resident) {
  size = resident = 0;
  // The adapter's LUID and its local (non-aperture) segments, found once: the adapter stays the
  // same across a reattach.
  struct Card {
    LUID luid{};
    std::vector<UINT> segments;
  };
  static const Card card = [] {
    Card c;
    HostGpu* gpu = host_gpu();
    DXGI_ADAPTER_DESC1 d{};
    if (!gpu || !gpu->adapter || FAILED(gpu->adapter->GetDesc1(&d))) return c;
    c.luid = d.AdapterLuid;
    D3DKMT_QUERYSTATISTICS q{};
    q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    q.AdapterLuid = c.luid;
    if (D3DKMTQueryStatistics(&q) < 0) return c;
    for (UINT i = 0; i < q.QueryResult.AdapterInformation.NbSegments; ++i) {
      D3DKMT_QUERYSTATISTICS s{};
      s.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
      s.AdapterLuid = c.luid;
      s.QuerySegment.SegmentId = i;
      if (D3DKMTQueryStatistics(&s) >= 0 && !s.QueryResult.SegmentInformation.Aperture) c.segments.push_back(i);
    }
    logf("gpu: the card's local memory: %zu segment(s) (D3DKMTQueryStatistics)", c.segments.size());
    return c;
  }();
  for (const UINT i : card.segments) {
    D3DKMT_QUERYSTATISTICS s{};
    s.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
    s.AdapterLuid = card.luid;
    s.QuerySegment.SegmentId = i;
    if (D3DKMTQueryStatistics(&s) < 0) return false;
    size += s.QueryResult.SegmentInformation.CommitLimit;
    resident += s.QueryResult.SegmentInformation.BytesResident;
  }
  return size != 0;
}

uint64_t HostGpu::signal() {
  std::lock_guard g(submit_lock);
  const uint64_t v = next_++;
  queue->Signal(fence.Get(), v);
  return v;
}

struct HostGpu::Busy {
  static constexpr uint32_t kSlots = 4096;  // submissions in flight at most (the ring)
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> readback;
  const uint64_t* stamps = nullptr;
  ComPtr<ID3D12CommandAllocator> allocator;
  std::vector<ComPtr<ID3D12GraphicsCommandList>> starts, ends;  // recorded once, run again
  std::vector<uint64_t> fence_of = std::vector<uint64_t>(kSlots, 0);
  std::vector<uint32_t> waiting;  // stamped slots not read yet, in submission order
  uint32_t next = 0;
  int64_t slot_now = -1;  // the slot of the submission being made
  double ticks_per_ms = 1;
  uint64_t last_end = 0, busy = 0, span_first = 0, submissions = 0, unstamped = 0;
  uint64_t taken = 0;  // busy ticks since the last take_busy_ms
  uint64_t since = 0;  // GetTickCount64 at the report's start
};

void HostGpu::execute(UINT count, ID3D12CommandList* const* lists) {
  static const bool on = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("AMERICAS_GPU_BUSY", v, sizeof v) && v[0] == '1';
  }();
  if (on && !busy) {
    auto* b = new Busy;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Busy::kSlots * 2, 0};
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, uint64_t{Busy::kSlots} * 16, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    UINT64 frequency = 0;
    bool made = SUCCEEDED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&b->heap))) &&
                SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&b->readback))) &&
                SUCCEEDED(b->readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint64_t**>(&b->stamps)))) &&
                SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency &&
                SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&b->allocator)));
    for (uint32_t k = 0; made && k < Busy::kSlots; ++k) {
      for (const bool end : {false, true}) {
        ComPtr<ID3D12GraphicsCommandList> l;
        made = SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, b->allocator.Get(), nullptr, IID_PPV_ARGS(&l)));
        if (!made) break;
        l->EndQuery(b->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * k + (end ? 1 : 0));
        if (end) l->ResolveQueryData(b->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * k, 2, b->readback.Get(), uint64_t{k} * 16);
        made = SUCCEEDED(l->Close());
        (end ? b->ends : b->starts).push_back(l);
      }
    }
    b->ticks_per_ms = static_cast<double>(frequency) / 1000.0;
    b->since = GetTickCount64();
    logf(made ? "gpu busy: on (each submission between two timestamps)" : "gpu busy: not on (its query heap or lists could not be made)");
    busy = b;
    if (!made) b->starts.clear();
  }
  Busy* b = busy && !busy->starts.empty() ? busy : nullptr;
  if (b) b->slot_now = -1;
  if (!count) return;
  if (!b || (b->fence_of[b->next % Busy::kSlots] && !done(b->fence_of[b->next % Busy::kSlots]))) {
    if (b) ++b->unstamped;
    queue->ExecuteCommandLists(count, lists);
    return;
  }
  const uint32_t k = b->next++ % Busy::kSlots;
  std::vector<ID3D12CommandList*> all;
  all.reserve(count + 2);
  all.push_back(b->starts[k].Get());
  all.insert(all.end(), lists, lists + count);
  all.push_back(b->ends[k].Get());
  queue->ExecuteCommandLists(static_cast<UINT>(all.size()), all.data());
  b->slot_now = k;
}

// The submissions the GPU has finished, in order: each one's span past the end of the one before.
void HostGpu::busy_read(Busy* b) {
  size_t read = 0;
  for (; read < b->waiting.size() && done(b->fence_of[b->waiting[read]]); ++read) {
    const uint32_t k = b->waiting[read];
    const uint64_t start = b->stamps[2 * k], end = b->stamps[2 * k + 1];
    if (!b->span_first) b->span_first = start;
    const uint64_t from = std::max(start, b->last_end);  // (a submission the GPU began before the last ended: its rest)
    if (end > from) b->busy += end - from, b->taken += end - from;
    b->last_end = std::max(b->last_end, end);
    ++b->submissions;
  }
  b->waiting.erase(b->waiting.begin(), b->waiting.begin() + static_cast<std::ptrdiff_t>(read));
}

double HostGpu::take_busy_ms() {
  std::lock_guard g(submit_lock);
  Busy* b = busy && !busy->starts.empty() ? busy : nullptr;
  if (!b) return -1;
  busy_read(b);
  const double ms = static_cast<double>(b->taken) / b->ticks_per_ms;
  b->taken = 0;
  return ms;
}

void HostGpu::busy_signalled(uint64_t value) {
  Busy* b = busy && !busy->starts.empty() ? busy : nullptr;
  if (!b) return;
  if (b->slot_now >= 0) {
    b->fence_of[b->slot_now] = value;
    b->waiting.push_back(static_cast<uint32_t>(b->slot_now));
    b->slot_now = -1;
  }
  busy_read(b);
  const uint64_t now = GetTickCount64();
  if (now - b->since >= 5000 && b->submissions) {
    const double span = static_cast<double>(b->last_end - b->span_first) / b->ticks_per_ms;
    const double busy_ms = static_cast<double>(b->busy) / b->ticks_per_ms;
    logf("gpu busy: %.0f ms of the %.0f ms from the first submission's start to the last one's end (%.0f%%), %llu submissions (%llu not "
         "stamped: the ring full)",
         busy_ms, span, span > 0 ? 100.0 * busy_ms / span : 0.0, static_cast<unsigned long long>(b->submissions),
         static_cast<unsigned long long>(b->unstamped));
    b->busy = b->submissions = b->unstamped = 0;
    b->span_first = 0;
    b->since = now;
  }
}

uint64_t HostGpu::submit(UINT count, ID3D12CommandList* const* lists) {
  std::lock_guard g(submit_lock);
  check_removed(device.Get(), "the submissions before this one", [] { return std::string("(found at a submission)"); });
  execute(count, lists);
  check_removed(device.Get(), "ExecuteCommandLists", [&] { return describe_lists(count, lists); });
  const uint64_t v = next_++;
  queue->Signal(fence.Get(), v);
  busy_signalled(v);
  if (FAILED(device->GetDeviceRemovedReason())) note_gpu_lost(device.Get());
  return v;
}

uint64_t HostGpu::submit_then(UINT count, ID3D12CommandList* const* lists, const std::function<void(ID3D12CommandQueue*)>& after) {
  std::lock_guard g(submit_lock);
  check_removed(device.Get(), "the submissions before this one", [] { return std::string("(found at a submission)"); });
  execute(count, lists);
  check_removed(device.Get(), "ExecuteCommandLists", [&] { return describe_lists(count, lists); });
  after(queue.Get());
  const uint64_t v = next_++;
  queue->Signal(fence.Get(), v);
  busy_signalled(v);
  if (FAILED(device->GetDeviceRemovedReason())) note_gpu_lost(device.Get());
  return v;
}

bool dred_enabled() {
  static const bool on = GetEnvironmentVariableA("AMERICAS_D3D12_DRED", nullptr, 0) != 0;
  return on;
}

const std::string& gbv_programs() {
  static const std::string programs = [] {
    char text[1024] = {};
    const DWORD n = GetEnvironmentVariableA("AMERICAS_D3D12_GBV", text, sizeof text);
    return n && n < sizeof text ? std::string(text, n) : std::string();
  }();
  return programs;
}

bool gbv_program_wanted(const std::string& marker) {
  const std::string& p = gbv_programs();
  if (p.empty() || p == "all") return false;  // none, or every list already
  for (size_t at = 0; at < p.size();) {
    size_t end = p.find(',', at);
    if (end == std::string::npos) end = p.size();
    const std::string prefix = p.substr(at, end - at);
    if (!prefix.empty() && marker.compare(0, prefix.size(), prefix) == 0) return true;
    at = end + 1;
  }
  return false;
}

void gbv_validate_list(ID3D12GraphicsCommandList* list) {
  ComPtr<ID3D12DebugCommandList1> d;
  if (!list || FAILED(list->QueryInterface(IID_PPV_ARGS(&d)))) return;
  D3D12_DEBUG_COMMAND_LIST_GPU_BASED_VALIDATION_SETTINGS s{D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_GUARDED_VALIDATION};
  d->SetDebugParameter(D3D12_DEBUG_COMMAND_LIST_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &s, sizeof s);
}

namespace {

const char* breadcrumb_name(D3D12_AUTO_BREADCRUMB_OP op) {
  switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "marker";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DispatchMesh";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    default: return nullptr;
  }
}

}  // namespace

// With AMERICAS_D3D12_DRED, the device keeps breadcrumbs (each list's operations and how far the
// GPU got) and page faults; on device loss they go to the log, once.
std::atomic<DispatchNamer> g_dispatch_namer{nullptr};
void set_dispatch_namer(DispatchNamer namer) { g_dispatch_namer = namer; }
std::atomic<DispatchNamer> g_indirect_namer{nullptr};
void set_indirect_namer(DispatchNamer namer) { g_indirect_namer = namer; }
std::atomic<DispatchNamer> g_mesh_namer{nullptr};
void set_mesh_namer(DispatchNamer namer) { g_mesh_namer = namer; }
std::atomic<DispatchNamer> g_draw_namer{nullptr}, g_indexed_draw_namer{nullptr};
void set_draw_namers(DispatchNamer draws, DispatchNamer indexed_draws) {
  g_draw_namer = draws;
  g_indexed_draw_namer = indexed_draws;
}
std::atomic<ReachNamer> g_reach_namer{nullptr};
void set_reach_namer(ReachNamer namer) { g_reach_namer = namer; }
std::atomic<FaultNamer> g_fault_namer{nullptr};
void set_fault_namer(FaultNamer namer) { g_fault_namer = namer; }
// Each reporter set, in the order set (the indirect trace, the describer's snapshots, ...).
std::atomic<LossReporter> g_loss_reporters[8] = {};
void set_loss_reporter(LossReporter reporter) {
  for (std::atomic<LossReporter>& r : g_loss_reporters) {
    LossReporter none = nullptr;
    if (r.load() == reporter || r.compare_exchange_strong(none, reporter)) return;
  }
}
std::atomic<UnfinishedNamer> g_unfinished_namer{nullptr};
void set_unfinished_namer(UnfinishedNamer namer) { g_unfinished_namer = namer; }

std::string wall_clock() {
  SYSTEMTIME t{};
  GetLocalTime(&t);
  char text[32];
  std::snprintf(text, sizeof text, "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  return text;
}
std::mutex g_named_traces_lock;
std::vector<uint64_t> g_named_traces;  // filled by report_dred
std::vector<uint64_t> dred_named_traces() {
  std::lock_guard g(g_named_traces_lock);
  return g_named_traces;
}

void report_dred(ID3D12Device* device);

void report_device_removed(ID3D12Device* device) {
  note_gpu_lost(device);
}

namespace {
void report_loss_state(ID3D12Device* device);

// Once per device: the report, then the reattach.
void report_loss_once(ID3D12Device* device) {
  static std::mutex lock;
  static std::vector<ID3D12Device*> told;
  {
    std::lock_guard g(lock);
    if (std::find(told.begin(), told.end(), device) != told.end()) return;
    told.push_back(device);
  }
  report_dred(device);
  report_loss_state(device);
  for (const std::atomic<LossReporter>& r : g_loss_reporters) {
    if (const LossReporter more = r.load()) more();
  }
}
}  // namespace

void report_dred(ID3D12Device* device) {
  logf("gpu: the device was lost (0x%08lx)%s", static_cast<unsigned long>(device->GetDeviceRemovedReason()),
       dred_enabled() ? "; DRED follows" : "; set AMERICAS_D3D12_DRED=1 for where");
  ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
  if (!dred_enabled() || FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) return;
  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
  if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&crumbs))) {
    // Every list DRED kept (a split dispatch alone records hundreds): the unfinished ones shown.
    int stopped = 0, lists = 0;
    for (const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n && stopped < 8 && lists < 100000; n = n->pNext, ++lists) {
      const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
      if (done >= n->BreadcrumbCount) continue;  // finished: not the culprit
      ++stopped;
      logf("gpu: DRED: list %p (%s) stopped after %u of %u operations", static_cast<const void*>(n->pCommandList),
           n->pCommandListDebugNameW ? narrow(n->pCommandListDebugNameW).c_str() : "no name", done, n->BreadcrumbCount);
      const UINT from = done > 6 ? done - 6 : 0, to = std::min<UINT>(n->BreadcrumbCount, done + 4);
      // Our name (HostList::dred_name, "am list N"): the debug layer reports a list it patched for
      // ExecuteIndirect as "am list N (debug layer indirect)", with the same operations.
      std::string list_name = n->pCommandListDebugNameW ? narrow(n->pCommandListDebugNameW) : std::string();
      if (const size_t cut = list_name.find(" ("); cut != std::string::npos) list_name.resize(cut);
      // Every context text DRED kept near the stop (markers name the work after them).
      for (UINT c = 0; c < n->BreadcrumbContextsCount; ++c) {
        const UINT at = n->pBreadcrumbContexts[c].BreadcrumbIndex;
        if (at + 12 >= done && at <= done + 2 && n->pBreadcrumbContexts[c].pContextString) {
          logf("gpu: DRED:   context at %u: %s", at, narrow(n->pBreadcrumbContexts[c].pContextString).c_str());
        }
      }
      for (UINT i = from; i < to; ++i) {
        const char* name = breadcrumb_name(n->pCommandHistory[i]);
        std::string context;
        for (UINT c = 0; c < n->BreadcrumbContextsCount; ++c) {
          if (n->pBreadcrumbContexts[c].BreadcrumbIndex == i && n->pBreadcrumbContexts[c].pContextString) {
            context = narrow(n->pBreadcrumbContexts[c].pContextString);
          }
        }
        if (n->pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_DISPATCH && context.empty()) {
          // Which program: the list's dispatches are counted up to this one.
          uint32_t nth = 0;
          for (UINT j = 0; j < i; ++j) nth += n->pCommandHistory[j] == D3D12_AUTO_BREADCRUMB_OP_DISPATCH;
          if (const DispatchNamer namer = g_dispatch_namer.load()) context = namer(list_name, nth);
        }
        if (n->pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH && context.empty()) {
          uint32_t nth = 0;
          for (UINT j = 0; j < i; ++j) nth += n->pCommandHistory[j] == D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH;
          if (const DispatchNamer namer = g_mesh_namer.load()) context = namer(list_name, nth);
        }
        for (const auto [op, namer] : {std::pair{D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED, g_draw_namer.load()},
                                       std::pair{D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED, g_indexed_draw_namer.load()}}) {
          if (n->pCommandHistory[i] != op || !context.empty() || !namer) continue;
          uint32_t nth = 0;
          for (UINT j = 0; j < i; ++j) nth += n->pCommandHistory[j] == op;
          context = namer(list_name, nth);
        }
        if (n->pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT && context.empty()) {
          uint32_t nth = 0;
          for (UINT j = 0; j < i; ++j) nth += n->pCommandHistory[j] == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT;
          if (const DispatchNamer namer = g_indirect_namer.load()) context = namer(list_name, nth);
        }
        logf("gpu: DRED:   %s%u %s%s%s", i == done ? "-> " : "   ", i, name ? name : ("op " + std::to_string(n->pCommandHistory[i])).c_str(),
             context.empty() ? "" : ": ", context.c_str());
        // The stopped operation's root views: what of their memory the host shows.
        if (const ReachNamer reach = g_reach_namer.load(); i == done && reach) {
          for (size_t at = context.find("title 0x"); at != std::string::npos; at = context.find("title 0x", at + 8)) {
            const unsigned long long title = std::strtoull(context.c_str() + at + 8, nullptr, 16);
            logf("gpu: DRED:        title 0x%llx: %s", title, reach(title).c_str());
          }
        }
        // The indirect trace's calls these markers name ("trace N"): the loss reporter lists them.
        if (const size_t at = context.find("trace "); at != std::string::npos) {
          const unsigned long long traced = std::strtoull(context.c_str() + at + 6, nullptr, 10);
          std::lock_guard g(g_named_traces_lock);
          g_named_traces.push_back(traced);
        }
      }
    }
    logf("gpu: DRED: %d lists looked at, %d unfinished shown", lists, stopped);
  }
  D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
  if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA) {
    logf("gpu: DRED: page fault at GPU address 0x%s", hex(fault.PageFaultVA).c_str());
    auto list = [](const char* what, const D3D12_DRED_ALLOCATION_NODE1* n) {
      for (int k = 0; n && k < 16; n = n->pNext, ++k) {
        logf("gpu: DRED:   %s allocation: type %d, %s", what, static_cast<int>(n->AllocationType),
             n->ObjectNameW ? narrow(n->ObjectNameW).c_str() : n->ObjectNameA ? n->ObjectNameA : "(no name)");
      }
    };
    list("live", fault.pHeadExistingAllocationNode);
    list("freed", fault.pHeadRecentFreedAllocationNode);
    if (const FaultNamer name = g_fault_namer.load()) {
      const std::string where = name(fault.PageFaultVA);
      logf("gpu: DRED:   the address against our own objects: %s", where.empty() ? "near none of them" : where.c_str());
    }
  }
  // Every list that had not finished, and the last operations of the rest.
  int shown = 0;
  for (const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n && shown < 6; n = n->pNext) {
    const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
    if (done < n->BreadcrumbCount || !n->BreadcrumbCount) continue;
    ++shown;
    std::string last;
    for (UINT c = 0; c < n->BreadcrumbContextsCount; ++c) {
      if (n->pBreadcrumbContexts[c].pContextString) last = narrow(n->pBreadcrumbContexts[c].pContextString);
    }
    logf("gpu: DRED: finished list %p (%u operations), last marker: %s", static_cast<const void*>(n->pCommandList),
         n->BreadcrumbCount, last.empty() ? "(none)" : last.c_str());
  }
}

bool HostGpu::wait_for(uint64_t value, unsigned ms) {
  if (done(value)) return true;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  fence->SetEventOnCompletion(value, event);
  const bool ok = WaitForSingleObject(event, ms) == WAIT_OBJECT_0;
  CloseHandle(event);
  return ok || done(value);
}

void HostGpu::wait(uint64_t value) {
  if (done(value)) return;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  fence->SetEventOnCompletion(value, event);
  WaitForSingleObject(event, INFINITE);
  CloseHandle(event);
}

namespace {

// AMERICAS_D3D12_DEBUG: D3D12's debug layer, its warnings and errors in our log.
void CALLBACK on_debug_message(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR text, void*) {
  // Warnings: the first 5 of each id (some come every frame). Errors: the first 10 of each id,
  // then a count at each power of two, 300 lines in all (one failed allocation after another
  // filled the console with the same line).
  static std::atomic<int> errors{0};
  static std::atomic<uint8_t> warnings[4096]{};
  static std::atomic<uint32_t> error_ids[4096]{};
  if (severity > D3D12_MESSAGE_SEVERITY_WARNING) return;
  if (severity == D3D12_MESSAGE_SEVERITY_WARNING) {
    if (warnings[static_cast<unsigned>(id) % 4096].fetch_add(1, std::memory_order_relaxed) >= 5) return;
  } else {
    const uint32_t n = error_ids[static_cast<unsigned>(id) % 4096].fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 10 && (n & (n - 1)) != 0) return;
    if (errors.fetch_add(1, std::memory_order_relaxed) >= 300) return;
    if (n > 10) {
      logf("d3d12 debug (error, id %d): %u times so far", static_cast<int>(id), n);
      return;
    }
  }
  logf("d3d12 debug (%s, id %d): %s", severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", static_cast<int>(id), text);
}

std::atomic<bool> g_debug_layer{false};  // AMERICAS_D3D12_DEBUG (or GPU-based validation) is on

// (Diagnosis, with the debug layer) What still holds a lost device 10 s after its reattach: its
// live objects (ReportLiveDeviceObjects) counted by type and debug name, digits folded, in one
// line. Lost devices' memory is freed only with their last object.
struct LiveCount {
  std::mutex lock;
  std::map<std::string, uint64_t> by_kind;
};

void CALLBACK count_live(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY, D3D12_MESSAGE_ID, LPCSTR text, void* context) {
  auto* c = static_cast<LiveCount*>(context);
  const std::string t = text ? text : "";
  if (t.rfind("Live ", 0) != 0) return;  // "Live ID3D12Resource at 0x..., Name: x, Refcount: n, IntRef: m"
  std::string key = t.substr(5, t.find(' ', 5) - 5);
  if (const size_t at = t.find("Name: "); at != std::string::npos) {
    std::string name = t.substr(at + 6, t.find(", Refcount", at) - at - 6);
    std::string folded;
    for (const char ch : name) {
      if (ch >= '0' && ch <= '9') {
        if (folded.empty() || folded.back() != '#') folded += '#';
      } else {
        folded += ch;
      }
    }
    key += " \"" + folded.substr(0, 48) + "\"";
  }
  std::lock_guard g(c->lock);
  ++c->by_kind[key];
}

// The process's video memory on `adapter` (local and shared, use of budget): said at a reattach
// and again 10 s on, to see whether the lost devices' memory was given back (run 1203-0259: the
// third device refused buffers, pipelines and lists with the removed reason S_OK).
void report_video_memory(Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter, const char* when) {
  Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
  if (!adapter || FAILED(adapter.As(&a3)) || FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
      FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) {
    return;
  }
  logf("gpu: reattach: video memory %s: GPU local %s of %s, shared %s of %s", when, format_bytes(local.CurrentUsage).c_str(),
       format_bytes(local.Budget).c_str(), format_bytes(shared.CurrentUsage).c_str(), format_bytes(shared.Budget).c_str());
}

void report_live_after(Microsoft::WRL::ComPtr<ID3D12Device> device, uint32_t generation) {
  std::thread([device, generation] {
    Sleep(10000);
    Microsoft::WRL::ComPtr<ID3D12InfoQueue1> q;
    Microsoft::WRL::ComPtr<ID3D12DebugDevice> dd;
    if (FAILED(device.As(&q)) || FAILED(device.As(&dd))) return;
    LiveCount c;
    DWORD cookie = 0;
    if (FAILED(q->RegisterMessageCallback(&count_live, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, &c, &cookie))) return;
    dd->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL);
    q->UnregisterMessageCallback(cookie);
    std::vector<std::pair<uint64_t, std::string>> rows;
    uint64_t all = 0;
    {
      std::lock_guard g(c.lock);
      for (const auto& [k, n] : c.by_kind) {
        rows.emplace_back(n, k);
        all += n;
      }
    }
    std::sort(rows.rbegin(), rows.rend());
    std::string text;
    for (size_t i = 0; i < rows.size() && i < 24; ++i) text += (i ? "; " : "") + std::to_string(rows[i].first) + " " + rows[i].second;
    logf("gpu: the lost device of generation %u still has %llu live objects 10 s after its reattach: %s", generation,
         static_cast<unsigned long long>(all), text.c_str());
  }).detach();
}

// d3d12.h's CLSIDs (CLSID_D3D12DeviceFactory, CLSID_D3D12DeviceRemovedExtendedData), kept here
// so this file needs no initguid.h.
constexpr GUID kDeviceFactory = {0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
constexpr GUID kDredConfig = {0x4a75bbc4, 0x9ff4, 0x4ad8, {0x9f, 0x18, 0xab, 0xae, 0x84, 0xdc, 0x5f, 0xf2}};

// The first device (old: null), or the one that replaces a lost `old` (a reattach): made by a
// device factory that keeps no singleton, so the lost device, still referenced by objects of
// ours, is not handed back; its fence continues `old`'s values (all of those read as done).
HostGpu* make(const HostGpu* old) {
  if (!old && dred_enabled()) {
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> d;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
      d->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      d->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      d->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
      logf("gpu: DRED on (breadcrumbs, page faults)");
    }
  }
  const bool gbv = !gbv_programs().empty();
  const bool debug = gbv || GetEnvironmentVariableA("AMERICAS_D3D12_DEBUG", nullptr, 0) != 0;
  if (debug && !old) {
    ComPtr<ID3D12Debug> d;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
      d->EnableDebugLayer();
      ComPtr<ID3D12Debug1> d1;
      if (gbv && SUCCEEDED(d.As(&d1))) d1->SetEnableGPUBasedValidation(TRUE);
      // Without resource state tracking: it keeps state for every subresource of tens of thousands
      // of resources, and with it the GPU's shared memory ran out before the world. The descriptor
      // checks (heap bounds, descriptors of resources gone) are what is wanted.
      ComPtr<ID3D12Debug3> d3;
      if (gbv && SUCCEEDED(d.As(&d3))) d3->SetGPUBasedValidationFlags(D3D12_GPU_BASED_VALIDATION_FLAGS_DISABLE_STATE_TRACKING);
    } else {
      logf("gpu: no D3D12 debug layer (install Windows' Graphics Tools)");
    }
  }
  auto* g = new HostGpu;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&g->factory)))) {
    logf("gpu: no DXGI factory");
    return nullptr;
  }
  ComPtr<IDXGIFactory6> f6;
  if (SUCCEEDED(g->factory.As(&f6))) {
    f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&g->adapter));
  }
  if (!g->adapter) g->factory->EnumAdapters1(0, &g->adapter);
  // The device: an independent one from the device factory, not the process's singleton. With
  // the singleton (D3D12CreateDevice), a lost device makes D3D12 refuse every new device
  // (DXGI_ERROR_DEVICE_REMOVED) until all its objects are released; an independent device's loss
  // does not, so the reattach can make the new one while the lost one's objects are still alive
  // (both tried on this PC's driver with ID3D12Device5::RemoveDevice, 2026-12-03). The factory
  // takes the debug layer and DRED as set above (InitializeFromGlobalState). D3D12CreateDevice
  // where there is no factory (a loss is then for good).
  HRESULT hr = E_NOINTERFACE;
  {
    ComPtr<ID3D12DeviceFactory> df;
    hr = D3D12GetInterface(kDeviceFactory, IID_PPV_ARGS(&df));
    if (SUCCEEDED(hr)) {
      df->InitializeFromGlobalState();  // may be refused by an older D3D12Core: its defaults then
      df->SetFlags(D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON);
      if (dred_enabled()) {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> d;
        if (SUCCEEDED(df->GetConfigurationInterface(kDredConfig, IID_PPV_ARGS(&d)))) {
          d->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
          d->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
          d->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
      }
      hr = df->CreateDevice(g->adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g->device));
    }
  }
  if (old) {
    if (FAILED(hr) || !g->device || g->device.Get() == old->device.Get()) {
      logf("gpu: reattach: no new device yet (0x%08lx)", static_cast<unsigned long>(hr));
      return nullptr;
    }
    g->generation = old->generation + 1;
    g->next_ = old->next_;
  } else if (FAILED(hr) || !g->device) {
    logf("gpu: no device from the device factory (0x%08lx): the process's own (a lost device is then for good)", static_cast<unsigned long>(hr));
    g->device.Reset();
    if (FAILED(D3D12CreateDevice(g->adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g->device)))) {
      logf("gpu: no D3D12 device; frames are counted but not drawn");
      return nullptr;
    }
  }
  mem::region_sites_hook();  // the driver's modules are loaded now (AMERICAS_REGION_SITES)
  if (debug) {
    ComPtr<ID3D12InfoQueue1> q;
    DWORD cookie = 0;
    if (SUCCEEDED(g->device.As(&q)) &&
        SUCCEEDED(q->RegisterMessageCallback(&on_debug_message, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie))) {
      logf("gpu: D3D12 debug layer on; its messages follow in this log");
      g_debug_layer = true;
    }
  }
  if (gbv) {
    // GPU-based validation patches shaders to check each descriptor access (kind, state, a
    // destroyed resource) and skips the bad ones. For all programs it costs every pipeline a
    // second compile, so by default none is patched and only lists that run the named programs
    // are (gbv_list_wanted).
    ComPtr<ID3D12DebugDevice1> dd;
    D3D12_DEBUG_DEVICE_GPU_BASED_VALIDATION_SETTINGS s{};
    s.MaxMessagesPerCommandList = 64;
    s.DefaultShaderPatchMode = gbv_programs() == "all" ? D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_GUARDED_VALIDATION
                                                       : D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_NONE;
    s.PipelineStateCreateFlags = D3D12_GPU_BASED_VALIDATION_PIPELINE_STATE_CREATE_FLAG_NONE;
    if (SUCCEEDED(g->device.As(&dd)) && SUCCEEDED(dd->SetDebugParameter(D3D12_DEBUG_DEVICE_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &s, sizeof s))) {
      logf("gpu: GPU-based validation on (%s)", gbv_programs().c_str());
    } else {
      logf("gpu: GPU-based validation asked for, not available");
    }
  }
  D3D12_COMMAND_QUEUE_DESC qd{};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(g->device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g->queue))) ||
      FAILED(g->device->CreateFence(g->next_ - 1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g->fence)))) {
    logf("gpu: no command queue or fence");
    return nullptr;
  }
  DXGI_ADAPTER_DESC1 ad{};
  g->adapter->GetDesc1(&ad);
  logf("gpu: D3D12 on %s%s", narrow(ad.Description).c_str(), old ? " (a new device after the loss)" : "");
  return g;
}

}  // namespace

namespace {

std::atomic<HostGpu*> g_current{nullptr};
std::once_flag g_made;
std::atomic<bool> g_lost{false};
std::atomic<uint32_t> g_generation{0};

// The host fence's progress, seen by a thread of its own every 50 ms: the last completed value
// and when it last changed (a removed device's fence reads UINT64_MAX: not progress). For the
// loss report: a fence that stood still for TdrDelay (8 s here) is a timeout of our work; one that
// moved just before is a reset from elsewhere (docs/notes/gpu-resets-analysis.md, kinds A and B).
std::atomic<uint64_t> g_fence_seen{0};
std::atomic<uint64_t> g_fence_moved_at{0};
void watch_fence() {
  std::thread([] {
    const HostGpu* watched = nullptr;
    for (;;) {
      const HostGpu* gpu = g_current.load(std::memory_order_acquire);
      const uint64_t now = GetTickCount64();
      if (gpu != watched) {
        watched = gpu;
        g_fence_moved_at.store(now, std::memory_order_relaxed);
      }
      if (gpu && gpu->fence) {
        const uint64_t v = gpu->fence->GetCompletedValue();
        if (v != UINT64_MAX && v != g_fence_seen.load(std::memory_order_relaxed)) {
          g_fence_seen.store(v, std::memory_order_relaxed);
          g_fence_moved_at.store(now, std::memory_order_relaxed);
        }
      }
      Sleep(50);
    }
  }).detach();
}

// The state at a loss, one line, then the programs the GPU had not finished.
void report_loss_state(ID3D12Device* device) {
  HostGpu* gpu = g_current.load(std::memory_order_acquire);
  if (!gpu || gpu->device.Get() != device) gpu = nullptr;
  const uint64_t completed = g_fence_seen.load(std::memory_order_relaxed);
  const uint64_t still_ms = GetTickCount64() - g_fence_moved_at.load(std::memory_order_relaxed);
  const uint64_t last = gpu ? std::atomic_ref<uint64_t>(gpu->next_).load(std::memory_order_relaxed) - 1 : 0;
  std::string video = "video memory not known";
  Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
  if (gpu && gpu->adapter && SUCCEEDED(gpu->adapter.As(&a3)) &&
      SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
      SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) {
    video = "GPU local " + format_bytes(local.CurrentUsage) + " of " + format_bytes(local.Budget) + ", shared " +
            format_bytes(shared.CurrentUsage) + " of " + format_bytes(shared.Budget);
  }
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof ram;
  GlobalMemoryStatusEx(&ram);
  logf("gpu: at the loss: %s (device generation %u); host fence completed %llu of %llu signalled, it last moved %llu ms before; "
       "%s; RAM %s free of %s, commit %s free of %s",
       wall_clock().c_str(), gpu ? gpu->generation : 0u, static_cast<unsigned long long>(completed), static_cast<unsigned long long>(last),
       static_cast<unsigned long long>(still_ms), video.c_str(), format_bytes(ram.ullAvailPhys).c_str(),
       format_bytes(ram.ullTotalPhys).c_str(), format_bytes(ram.ullAvailPageFile).c_str(), format_bytes(ram.ullTotalPageFile).c_str());
  if (const UnfinishedNamer name = g_unfinished_namer.load(); name && last > completed) {
    logf("gpu: at the loss: the unfinished submissions' programs:%s", name(completed, last).c_str());
  }
}

// GpuUse: one counter per thread (its open scopes), so entering a scope touches no shared line.
struct UseSlot {
  std::atomic<int> depth{0};
  DWORD thread = GetCurrentThreadId();
};
std::mutex g_slots_lock;
std::vector<UseSlot*> g_slots;  // one per thread that ever used the GPU (kept: threads are few)
thread_local UseSlot* t_slot = nullptr;

UseSlot* my_slot() {
  if (!t_slot) {
    t_slot = new UseSlot;
    std::lock_guard g(g_slots_lock);
    g_slots.push_back(t_slot);
  }
  return t_slot;
}

struct Forget {
  int order;
  void (*forget)();
};
std::mutex g_forget_lock;
std::vector<Forget> g_forgets;

// AMERICAS_REATTACH=1: on (off by default until every part of the back end forgets its host
// objects: bindings, pipelines, targets and the presenter still keep the lost device's).
// -1: not read yet (AMERICAS_REATTACH), else 0 or 1 (set_gpu_reattach: tests).
std::atomic<int> g_reattach{-1};

bool reattach_wanted() {
  int on = g_reattach.load(std::memory_order_acquire);
  if (on < 0) {
    char text[8] = {};
    const int from_env = GetEnvironmentVariableA("AMERICAS_REATTACH", text, sizeof text) && text[0] == '1' ? 1 : 0;
    g_reattach.compare_exchange_strong(on, from_env, std::memory_order_acq_rel);
    on = g_reattach.load(std::memory_order_acquire);
  }
  return on == 1;
}

// The reattach, on a thread of its own: host work stopped and drained, the back end's host
// objects forgotten, a new device made (tried again while the adapter is still resetting).
void reattach(HostGpu* lost) {
  const uint64_t t0 = GetTickCount64();
  logf("gpu: reattach: the device was lost; host work stops, a new device follows");
  uint64_t told = t0;
  for (;;) {
    std::vector<DWORD> busy;
    {
      std::lock_guard g(g_slots_lock);
      for (UseSlot* s : g_slots) {
        if (s->depth.load(std::memory_order_seq_cst) > 0) busy.push_back(s->thread);
      }
    }
    if (busy.empty()) break;
    if (GetTickCount64() - told >= 5000) {
      told = GetTickCount64();
      std::string list;
      for (DWORD id : busy) list += " " + std::to_string(id);
      logf("gpu: reattach: threads still in host GPU work after %llu s:%s", static_cast<unsigned long long>((told - t0) / 1000), list.c_str());
    }
    Sleep(1);
  }
  std::vector<Forget> forgets;
  {
    std::lock_guard g(g_forget_lock);
    forgets = g_forgets;
  }
  std::stable_sort(forgets.begin(), forgets.end(), [](const Forget& a, const Forget& b) { return a.order < b.order; });
  const uint64_t drained = GetTickCount64();
  logf("gpu: reattach: host work drained in %llu ms", static_cast<unsigned long long>(drained - t0));
  for (const Forget& f : forgets) {  // each said when done (a step that hangs: the one after the last said)
    const uint64_t at = GetTickCount64();
    f.forget();
    logf("gpu: reattach: forget step %d done in %llu ms", f.order, static_cast<unsigned long long>(GetTickCount64() - at));
  }
  const uint64_t forgotten = GetTickCount64();
  HostGpu* fresh = nullptr;
  for (int attempt = 0; !fresh; ++attempt) {
    fresh = make(lost);
    if (!fresh) {
      if (attempt % 5 == 0) logf("gpu: reattach: no new device yet (attempt %d, %llu ms after the forgets)", attempt + 1,
                                 static_cast<unsigned long long>(GetTickCount64() - forgotten));
      Sleep(attempt < 10 ? 500 : 2000);
    }
  }
  logf("gpu: reattach: the new device made in %llu ms", static_cast<unsigned long long>(GetTickCount64() - forgotten));
  g_current.store(fresh, std::memory_order_seq_cst);
  g_generation.store(fresh->generation, std::memory_order_seq_cst);
  g_lost.store(false, std::memory_order_seq_cst);
  logf("gpu: reattach: generation %u on a new device, %.1f s after the loss (%zu parts forgot their host objects)", fresh->generation,
       static_cast<double>(GetTickCount64() - t0) / 1000.0, forgets.size());
  // The lost device's HostGpu is kept: threads may still hold it (its fence reads every value
  // as done, so their waits end).
  if (g_debug_layer) report_live_after(lost->device, lost->generation);
  report_video_memory(fresh->adapter, "at the new device");
  std::thread([adapter = fresh->adapter] {
    Sleep(10000);
    report_video_memory(adapter, "10 s on");
  }).detach();
}

}  // namespace

// Counted only while reattach is on (nothing to wait for otherwise). A scope that finds the
// device lost does not count: the reattach waits only for those that began before it.
GpuUse::GpuUse() {
  if (!reattach_wanted()) {
    ok_ = host_gpu() != nullptr;
    return;
  }
  UseSlot* s = my_slot();
  s->depth.fetch_add(1, std::memory_order_seq_cst);
  if (g_lost.load(std::memory_order_seq_cst)) {
    s->depth.fetch_sub(1, std::memory_order_seq_cst);
    return;
  }
  counted_ = true;
  ok_ = host_gpu() != nullptr;
}

GpuUse::~GpuUse() {
  if (counted_) t_slot->depth.fetch_sub(1, std::memory_order_seq_cst);
}

uint32_t gpu_generation() { return g_generation.load(std::memory_order_acquire); }

bool gpu_lost() { return g_lost.load(std::memory_order_acquire); }

bool gpu_reattach_on() { return reattach_wanted(); }

void set_gpu_reattach(bool on) { g_reattach.store(on ? 1 : 0, std::memory_order_release); }

void on_gpu_reattach(int order, void (*forget)()) {
  std::lock_guard g(g_forget_lock);
  g_forgets.push_back({order, forget});
}

void note_gpu_lost(ID3D12Device* device) {
  report_loss_once(device);
  HostGpu* current = g_current.load(std::memory_order_acquire);
  if (!current || current->device.Get() != device || !reattach_wanted()) return;
  // One reattach per lost device: the first to see it starts it.
  static std::mutex lock;
  static std::vector<ID3D12Device*> started;
  {
    std::lock_guard g(lock);
    if (std::find(started.begin(), started.end(), device) != started.end()) return;
    started.push_back(device);
  }
  g_lost.store(true, std::memory_order_seq_cst);
  std::thread([current] { reattach(current); }).detach();
}

HostGpu* host_gpu() {
  std::call_once(g_made, [] {
    g_current.store(make(nullptr), std::memory_order_seq_cst);
    watch_fence();
  });
  return g_current.load(std::memory_order_acquire);
}

}  // namespace am::rt::present

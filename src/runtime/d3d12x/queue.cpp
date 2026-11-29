// Command queues and fences. Each console queue runs its work in order, as on the console: a
// queue's Signal reaches its fence once the host GPU has run the work submitted before it; a
// queue's Wait, and a list's memory-value wait (Wait32/64BitValueX), hold that queue's later work
// only. All console queues submit to the host's one queue: work goes at once unless its queue is
// held; a held queue's work waits here and a thread of ours submits it, in order, once the wait
// is met (a signal another queue issues, a value submitted work writes). A list's wait not met in
// 2 s is let go, and a queue's Wait in 10 s, both logged. A list executed before its Close holds
// its queue until the Close, as the console's asynchronous execution does (its later work backs
// up behind it). Held lists are kept as their work (take_list_work), so the title may Reset and
// record a list again before its queue gets to it.
//
// Slot numbers: D3D12's order where the game's calls agree with it (ID3D12Fence, the start of
// ID3D12CommandQueue); the rest stay probes until the game shows what they are. Implemented slots
// log their first calls too, so a wrong guess shows in the log.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/object.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"

namespace am::rt::d3d12x {
namespace {

// ---- fence ----

// The fence's value is a 64-bit word in memory, as on the console, where the GPU writes it and
// title code reads it directly (slot 12 gives its address).
struct Fence : Object {
  explicit Fence(uint64_t initial) : value(initial), issued(initial) {}
  std::mutex lock;
  std::atomic<uint64_t> value;
  std::atomic<uint64_t> issued;  // the highest value a signal is issued for (reached, or after submitted work)
  void issue(uint64_t v) {
    uint64_t was = issued.load();
    while (was < v && !issued.compare_exchange_weak(was, v)) {
    }
  }
  std::vector<std::pair<uint64_t, HANDLE>> waits;  // events to set when the value is reached

  void signal(uint64_t v) {
    issue(v);
    std::vector<HANDLE> ready;
    {
      std::lock_guard g(lock);
      value = v;
      for (auto it = waits.begin(); it != waits.end();) {
        if (it->first <= v) {
          ready.push_back(it->second);
          it = waits.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (HANDLE e : ready) SetEvent(e);
  }
};

static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t));

UINT64 WINAPI fence_get_completed_value(Fence* self) { return self->value.load(); }

// Slot 12: the address of the fence's value. The game's wait loop reads it until the value it
// waits for arrives.
const volatile uint64_t* WINAPI fence_value_address(Fence* self) {
  trace(self, 12, "GetGpuAddressX", reinterpret_cast<uint64_t>(&self->value), 0, 0);
  return reinterpret_cast<const volatile uint64_t*>(&self->value);
}

HRESULT WINAPI fence_set_event_on_completion(Fence* self, UINT64 value, HANDLE event) {
  trace(self, 9, "SetEventOnCompletion", value, reinterpret_cast<uint64_t>(event), 0);
  {
    std::lock_guard g(self->lock);
    if (self->value < value) {
      // Not reached yet: the event is set when something signals the value. A null event asks
      // to block until then; in the null back end nothing is pending, so it returns at once.
      if (event) self->waits.emplace_back(value, event);
      return S_OK;
    }
  }
  if (event) SetEvent(event);
  return S_OK;
}

HRESULT WINAPI fence_signal(Fence* self, UINT64 value) {
  trace(self, 10, "Signal", value, 0, 0);
  self->signal(value);  // the CPU's: at once
  queue_values_changed();
  return S_OK;
}

// A queue's signal reaching its fence (after_submitted_work), which was kept alive until now.
void fence_reach(void* object, uint64_t value) {
  auto* f = static_cast<Fence*>(object);
  f->signal(value);
  release(f);
  queue_values_changed();
}

const Kind& fence_kind() {
  static const Kind k("fence", 32, {
      {8, "GetCompletedValue", reinterpret_cast<void*>(&fence_get_completed_value)},
      {9, "SetEventOnCompletion", reinterpret_cast<void*>(&fence_set_event_on_completion)},
      {10, "Signal", reinterpret_cast<void*>(&fence_signal)},
      {12, "GetGpuAddressX", reinterpret_cast<void*>(&fence_value_address)},
  });
  return k;
}

// ---- command queue ----

// A queue's work in order: lists to submit, a signal, a wait.
struct QueueOp {
  enum Kind : uint8_t { kExecute, kSignal, kWait } kind = kExecute;
  std::vector<void*> lists;  // kExecute, run at once: still to submit
  std::vector<std::shared_ptr<ListWork>> works;  // kExecute, held: their work, still to submit
  Fence* fence = nullptr;    // kSignal, kWait (referenced while held)
  uint64_t value = 0;
  uint64_t held_since = 0;   // the tick its head list's waits were first not met
  uint64_t open_since = 0;   // the tick its head list was first found not closed
};

struct Queue : Object {
  Queue(const void* desc, size_t size) {
    std::memcpy(this->desc, desc, size < sizeof this->desc ? size : sizeof this->desc);
  }
  uint32_t desc[8] = {};
  std::mutex lock;
  std::deque<QueueOp> held;  // work behind a wait not met yet, in order
};

std::atomic<uint64_t> g_queue_holds{0};  // ops held behind a wait (for the log)

// AMERICAS_LIST_WAIT_MS (diagnosis): how long a list's unmet wait holds its queue before it is let
// go (2000 ms; the console's waits hold as long as it takes).
uint64_t list_wait_let_go_ms() {
  static const uint64_t ms = [] {
    char text[16] = {};
    return GetEnvironmentVariableA("AMERICAS_LIST_WAIT_MS", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 2000ull;
  }();
  return ms;
}

// A held op's lists, part by part (each list is cut at its memory-value waits): a part goes to
// the host GPU as soon as the wait before it is met; the parts before it went already, so work
// another queue waits for is not held behind this queue's wait. A wait not met in the let-go
// time is let go (logged). False while it waits.
bool run_held_lists(QueueOp& op, uint64_t now) {
  while (!op.works.empty()) {
    ListWork& w = *op.works.front();
    if (!list_work_closed(w)) {
      // Executed before its Close: the queue waits for it (the title closes it).
      if (!op.open_since) op.open_since = now;
      if (now - op.open_since >= 10000) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("d3d12x: a list executed before its Close is still open after 10 s");
        op.open_since = now;
      }
      return false;
    }
    op.open_since = 0;
    const size_t sent = submit_list_work_parts(w);
    if (list_work_done(w)) {
      op.works.erase(op.works.begin());
      op.held_since = 0;
      continue;
    }
    if (sent || !op.held_since) op.held_since = now;  // waits from now (or since its last part went)
    if (now - op.held_since < list_wait_let_go_ms()) return false;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("d3d12x: a list's wait held its queue %llu ms: let go", static_cast<unsigned long long>(now - op.held_since));
    }
    let_go_list_work_wait(w);
    op.held_since = 0;
  }
  return true;
}

// Runs `op` as far as it can (the queue's lock held); false while it waits.
bool run_op(QueueOp& op) {
  const uint64_t now = GetTickCount64();
  switch (op.kind) {
    case QueueOp::kSignal:
      op.fence->issue(op.value);
      add_ref(op.fence);  // until it reaches the value
      after_submitted_work(&fence_reach, op.fence, op.value);
      return true;
    case QueueOp::kWait: {
      if (op.fence->issued.load() >= op.value) return true;  // the host queue's order does the rest
      if (!op.held_since) op.held_since = now;
      if (now - op.held_since < 10000) return false;
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("d3d12x: a queue waits for fence value %llu (issued %llu): not met in 10 s, let go", static_cast<unsigned long long>(op.value),
             static_cast<unsigned long long>(op.fence->issued.load()));
      }
      return true;
    }
    case QueueOp::kExecute: {
      if (!op.works.empty()) return run_held_lists(op, now);
      // Straight from the title: the lists that are closed and whose every wait is met go now;
      // from the first that is not, the queue holds them (queue_op), to go part by part.
      size_t ready = 0;
      while (ready < op.lists.size() && list_closed(op.lists[ready]) && list_waits_ready(op.lists[ready])) ++ready;
      if (ready) {
        submit_lists(static_cast<unsigned>(ready), op.lists.data());
        op.lists.erase(op.lists.begin(), op.lists.begin() + static_cast<std::ptrdiff_t>(ready));
      }
      return op.lists.empty();
    }
  }
  return true;
}

// The held queues, and the thread that runs their work once it can.
std::mutex g_held_lock;
std::condition_variable g_held_wake;
std::set<Queue*> g_held;  // referenced while in here
bool g_held_changed = false;

void release_op(QueueOp& op, bool referenced) {
  if (!referenced) return;
  if (op.fence) release(op.fence);  // a held op's works hold their own lists
}

void run_held_queues() {
  for (;;) {
    std::vector<Queue*> queues;
    {
      std::unique_lock g(g_held_lock);
      g_held_wake.wait_for(g, std::chrono::milliseconds(g_held.empty() ? 1000 : 1), [] { return g_held_changed; });
      g_held_changed = false;
      queues.assign(g_held.begin(), g_held.end());
    }
    for (Queue* q : queues) {
      bool empty = false;
      {
        std::lock_guard g(q->lock);
        while (!q->held.empty() && run_op(q->held.front())) {
          release_op(q->held.front(), true);
          q->held.pop_front();
        }
        empty = q->held.empty();
      }
      if (empty) {
        std::lock_guard g(g_held_lock);
        if (g_held.erase(q)) release(q);
      }
    }
  }
}

// A queue's next op from the title: run at once when the queue holds nothing and it can run,
// else held (in order) for run_held_queues.
void queue_op(Queue* q, QueueOp op) {
  std::lock_guard g(q->lock);
  if (q->held.empty() && run_op(op)) return;
  // Held: its lists' work is taken now (or at their Close), as the title may reset them.
  for (void* l : op.lists) op.works.push_back(take_list_work(l));
  op.lists.clear();
  if (op.fence) add_ref(op.fence);
  q->held.push_back(std::move(op));
  ++g_queue_holds;
  static std::once_flag started;
  std::call_once(started, [] { std::thread(run_held_queues).detach(); });
  std::lock_guard h(g_held_lock);
  if (g_held.insert(q).second) add_ref(q);
  g_held_changed = true;
  g_held_wake.notify_one();
}

HRESULT WINAPI queue_signal(Queue* self, Object* fence, UINT64 value) {
  trace(self, 16, "Signal", reinterpret_cast<uint64_t>(fence), value, 0);
  Object* f = object_of_kind(fence, fence_kind());
  if (!f) return E_INVALIDARG;
  QueueOp op;
  op.kind = QueueOp::kSignal;
  op.fence = static_cast<Fence*>(f);
  op.value = value;
  queue_op(self, std::move(op));
  return S_OK;
}

HRESULT WINAPI queue_wait(Queue* self, Object* fence, UINT64 value) {
  trace(self, 17, "Wait", reinterpret_cast<uint64_t>(fence), value, 0);
  Object* f = object_of_kind(fence, fence_kind());
  if (!f) return E_INVALIDARG;
  QueueOp op;
  op.kind = QueueOp::kWait;
  op.fence = static_cast<Fence*>(f);
  op.value = value;
  queue_op(self, std::move(op));
  return S_OK;
}

HRESULT WINAPI queue_get_timestamp_frequency(Queue* self, UINT64* frequency) {
  trace(self, 18, "GetTimestampFrequency", reinterpret_cast<uint64_t>(frequency), 0, 0);
  if (!frequency) return E_POINTER;
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  *frequency = static_cast<UINT64>(f.QuadPart);
  return S_OK;
}

// Slot 10, D3D12's ExecuteCommandLists(count, lists): as ExecuteCommandLists2X without its frame
// token.
void WINAPI queue_execute_command_lists(Queue* self, UINT count, void* const* lists) {
  trace(self, 10, "ExecuteCommandLists", count, reinterpret_cast<uint64_t>(lists), 0);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("d3d12x: ExecuteCommandLists (slot 10) with %u lists", count);
  if (!lists || !count) return;
  QueueOp op;
  op.lists.assign(lists, lists + count);
  queue_op(self, std::move(op));
}

// Slot 35, ExecuteCommandLists2X(count, lists, frame token, flags): the game
// submits its frame's lists here twice a frame.
void WINAPI queue_execute_command_lists_x(Queue* self, UINT count, void* const* lists, uint64_t token, UINT flags) {
  trace(self, 35, "ExecuteCommandLists2X", count, token, flags);
  if (!lists || !count) return;
  QueueOp op;
  op.lists.assign(lists, lists + count);
  queue_op(self, std::move(op));
}

// Slot 31: CopyPageMappingsBatchX(batch count, batches, pool, pool pages, flags). The pool is
// memory the title mapped physical pages into; each batch maps some of them at its destination
// address for the GPU, range by range (64 KiB pages): kind 0 maps pool pages [start, start +
// count) in a row, 1 maps pool page `start` `count` times, 2 unmaps, 3 leaves the pages as they
// are. The game streams textures into pool pages and maps them into its tiled heaps this way.
// These are the GPU's mappings only: what the CPU sees at those addresses does not change. Done
// at once (ahead of the GPU work queued before it).
struct PageRange {
  uint32_t kind, start, count;
};
struct PageBatch {
  uint64_t destination;
  uint32_t count;
  const PageRange* ranges;
};

HRESULT WINAPI queue_copy_page_mappings(Queue* self, UINT count, const PageBatch* batches, uint64_t pool, UINT pool_pages,
                                        UINT flags) {
  trace(self, 31, "CopyPageMappingsBatchX", count, pool, pool_pages);
  (void)flags;
  if (count && !batches) return E_INVALIDARG;
  constexpr uint64_t kPage = 64 << 10;
  const mem::TitleMemory& memory = mem::title_memory();
  static std::atomic<int> refused{0};
  std::vector<int64_t> pages;
  for (UINT b = 0; b < count; ++b) {
    uint64_t at = batches[b].destination;
    for (uint32_t r = 0; batches[b].ranges && r < batches[b].count; ++r) {
      const PageRange range = batches[b].ranges[r];
      const bool valid = range.kind == 2 || range.kind == 3 ||
                         (range.kind == 0 && uint64_t{range.start} + range.count <= pool_pages) ||
                         (range.kind == 1 && range.start < pool_pages);
      if (!valid) {
        if (refused.fetch_add(1, std::memory_order_relaxed) < 8) {
          logf("d3d12x: page mapping (kind %u, pool page %u, %u pages) at 0x%s refused", range.kind, range.start, range.count,
               hex(at).c_str());
        }
      } else if (range.kind != 3) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < (GetEnvironmentVariableA("AMERICAS_TRACE_MAPS", nullptr, 0) ? 1000000 : 16)) {
          logf("d3d12x: page mapping kind %u, pool page %u, %u pages at 0x%s", range.kind, range.start, range.count, hex(at).c_str());
        }
        pages.assign(range.count, -1);
        if (range.kind == 0) memory.gpu_pages_at(pool + uint64_t{range.start} * kPage, range.count, pages.data());
        if (range.kind == 1 && range.count) {
          memory.gpu_pages_at(pool + uint64_t{range.start} * kPage, 1, pages.data());
          std::fill(pages.begin(), pages.end(), pages[0]);
        }
        map_gpu_pages(at, pages.data(), range.count, range.kind == 2 ? 0 : pool + uint64_t{range.start} * kPage,
                      range.kind == 0 ? kPage : 0);
        // What textures there show changed: uploaded again, and checked at every submission
        // for a while (the title fills newly mapped pages: a video's planes).
        notify_title_write(at, uint64_t{range.count} * kPage, true);
      }
      at += uint64_t{range.count} * kPage;
    }
  }
  return S_OK;
}

const Kind& queue_kind() {
  static const Kind k("command queue", 64, {
      {10, "ExecuteCommandLists", reinterpret_cast<void*>(&queue_execute_command_lists)},
      // D3D12's Signal, Wait and GetTimestampFrequency, two slots later than in D3D12: the game
      // signals fences through slot 16 and asks the frequency through 18.
      {16, "Signal", reinterpret_cast<void*>(&queue_signal)},
      {17, "Wait", reinterpret_cast<void*>(&queue_wait)},
      {18, "GetTimestampFrequency", reinterpret_cast<void*>(&queue_get_timestamp_frequency)},
      {32, "PresentX", reinterpret_cast<void*>(&queue_present_x)},
      {35, "ExecuteCommandLists2X", reinterpret_cast<void*>(&queue_execute_command_lists_x)},
      {31, "CopyPageMappingsBatchX", reinterpret_cast<void*>(&queue_copy_page_mappings)},
  });
  return k;
}

}  // namespace

void queue_values_changed() {
  std::lock_guard g(g_held_lock);
  if (g_held.empty()) return;
  g_held_changed = true;
  g_held_wake.notify_one();
}

HRESULT create_queue(const void* desc, size_t desc_size, const GUID* riid, void** out, const char* how) {
  if (!out) return E_POINTER;
  const auto* d = static_cast<const uint32_t*>(desc);
  if (d) {
    logf("d3d12x: %s(desc %08x %08x %08x %08x %08x %08x, iid %s)", how, d[0], d[1], d[2], d[3],
         desc_size > 16 ? d[4] : 0, desc_size > 16 ? d[5] : 0, riid ? guid_text(*riid).c_str() : "null");
  }
  *out = make_object<Queue>(queue_kind(), desc, d ? desc_size : 0);
  return S_OK;
}

HRESULT create_fence(uint64_t initial, uint32_t flags, const GUID* riid, void** out) {
  if (!out) return E_POINTER;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 8) {
    logf("d3d12x: CreateFence(initial %llu, flags %u, iid %s)", static_cast<unsigned long long>(initial), flags,
         riid ? guid_text(*riid).c_str() : "null");
  }
  *out = make_object<Fence>(fence_kind(), initial);
  return S_OK;
}

}  // namespace am::rt::d3d12x

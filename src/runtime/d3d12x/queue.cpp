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
#include <cstdio>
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
#include "runtime/hle/wait_trace.h"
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
  // Events to set when the value is reached; when each was asked for, and the value issued then.
  struct EventWait {
    uint64_t value;
    HANDLE event;
    uint64_t since;
    uint64_t issued_then;
  };
  std::vector<EventWait> waits;
  std::atomic<uint32_t> signaller{UINT32_MAX};  // the type of the console queue that last signals it (0 direct, 2 compute, 3 copy)

  void signal(uint64_t v) {
    issue(v);
    std::vector<HANDLE> ready;
    const uint64_t now = GetTickCount64();
    {
      std::lock_guard g(lock);
      value = v;
      for (auto it = waits.begin(); it != waits.end();) {
        if (it->value <= v) {
          ready.push_back(it->event);
          // The title's long waits for a fence (its CPU blocked on our queues): which fence, which
          // value, the queue that signals it, and whether that signal was issued when it asked.
          if (now - it->since >= 250) {
            static std::atomic<int> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
              const uint32_t q = signaller.load();
              logf("d3d12x: the title waited %llu ms for fence %p to reach %llu (signalled by a %s queue; reached %llu now; when it asked, "
                   "issued %llu%s)",
                   static_cast<unsigned long long>(now - it->since), static_cast<void*>(this), static_cast<unsigned long long>(it->value),
                   q == 0 ? "direct" : q == 2 ? "compute" : q == 3 ? "copy" : "CPU (Signal)", static_cast<unsigned long long>(v),
                   static_cast<unsigned long long>(it->issued_then), it->issued_then >= it->value ? ": the signal was issued, behind work" : ": no signal issued yet");
            }
          }
          it = waits.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (HANDLE e : ready) {
      hle::wait_trace_note_set(e, "d3d12x: a fence reaching its value");
      SetEvent(e);
    }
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
  if (event && hle::wait_trace_on()) {
    char what[96];
    std::snprintf(what, sizeof what, "fence %p value %llu (signalled by queue type %u)", static_cast<void*>(self),
                  static_cast<unsigned long long>(value), self->signaller.load());
    hle::wait_trace_note_purpose(event, what);
  }
  {
    std::lock_guard g(self->lock);
    if (self->value < value) {
      trace_frame_event("the title asks to be told when fence %p reaches %llu (now %llu, issued %llu)", static_cast<void*>(self),
                        static_cast<unsigned long long>(value), static_cast<unsigned long long>(self->value.load()),
                        static_cast<unsigned long long>(self->issued.load()));
      // Not reached yet: the event is set when something signals the value. A null event asks
      // to block until then; in the null back end nothing is pending, so it returns at once.
      if (event) self->waits.push_back({value, event, GetTickCount64(), self->issued.load()});
      return S_OK;
    }
  }
  if (event) {
    hle::wait_trace_note_set(event, "d3d12x: SetEventOnCompletion, value already reached");
    SetEvent(event);
  }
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
  trace_frame_event("fence %p reached %llu", object, static_cast<unsigned long long>(value));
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
  bool forced = false;       // kWait: let go at a present
};

struct Queue : Object {
  Queue(const void* desc, size_t size) {
    std::memcpy(this->desc, desc, size < sizeof this->desc ? size : sizeof this->desc);
  }
  uint32_t desc[8] = {};
  std::mutex lock;
  std::deque<QueueOp> held;  // work behind a wait not met yet, in order
  // The title's ops that came while `lock` was busy (the held thread submitting this queue's
  // parts, upkeep and all): they go behind `held` without the title waiting for the lock. The
  // title's thread waited up to seconds there, so the list another queue's held wait needed was
  // not executed until the hold broke: the world at ~1 fps with the GPU idle (run 1202-0315,
  // "the title waits for its lock"). Moved into `held` (intake_into_held) by whoever takes `lock`.
  std::mutex intake_lock;
  std::deque<QueueOp> intake;
};

// The queue's intake into its held work, in order (its `lock` held).
void intake_into_held(Queue* q) {
  std::lock_guard g(q->intake_lock);
  while (!q->intake.empty()) {
    q->held.push_back(std::move(q->intake.front()));
    q->intake.pop_front();
  }
}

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

std::string describe_held_queues(const Queue* holding);
thread_local const Queue* t_locked_queue = nullptr;  // the queue whose lock this thread holds (for the log)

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
    const size_t sent = submit_list_work_parts(op.works.front());
    if (sent) trace_frame_event("queue %p: %zu held parts sent; now %s", static_cast<const void*>(t_locked_queue), sent, describe_list_work(w).c_str());
    if (list_work_done(w)) {
      op.works.erase(op.works.begin());
      op.held_since = 0;
      continue;
    }
    if (sent || !op.held_since) op.held_since = now;  // waits from now (or since its last part went)
    if (now - op.held_since < list_wait_let_go_ms()) return false;
    static std::atomic<int> told{0};
    const int n = told.fetch_add(1, std::memory_order_relaxed);
    if (n < 16) {
      logf("d3d12x: a list's wait held its queue %llu ms: let go (%s)%s", static_cast<unsigned long long>(now - op.held_since),
           describe_list_work(w).c_str(), n < 8 ? describe_held_queues(t_locked_queue).c_str() : "");
    }
    trace_frame_event("queue %p: wait let go (%s)", static_cast<const void*>(t_locked_queue), describe_list_work(w).c_str());
    frame_traced();  // reads the setting
    start_frame_trace_soon();
    let_go_list_work_wait(w);
    op.held_since = 0;
  }
  return true;
}

// A signal: the fence issued and reached once the host GPU has run the work submitted before it.
void issue_signal(void* fence, uint64_t value) {
  Fence* f = static_cast<Fence*>(fence);
  f->issue(value);
  after_submitted_work(&fence_reach, f, value);
}

// Signals gathered into this thread's part batch, issued when it is submitted: a fence wait of a
// later part of the batch is met by one (the host queue runs the batch in order).
thread_local std::vector<std::pair<const Fence*, uint64_t>> t_batch_signals;

void issue_batch_signal(void* fence, uint64_t value) {
  std::erase(t_batch_signals, std::pair<const Fence*, uint64_t>(static_cast<const Fence*>(fence), value));
  issue_signal(fence, value);
}

bool batch_signal_meets(const Fence* fence, uint64_t value) {
  for (const auto& [f, v] : t_batch_signals) {
    if (f == fence && v >= value) return true;
  }
  return false;
}

// Runs `op` as far as it can (the queue's lock held); false while it waits.
bool run_op(QueueOp& op) {
  const uint64_t now = GetTickCount64();
  switch (op.kind) {
    case QueueOp::kSignal:
      add_ref(op.fence);  // until it reaches the value
      if (part_batch_open()) {
        // After the work gathered before it, without cutting the batch: a submission (and its
        // upkeep) a signal made each hop between queues cost (run 163: ~20 a frame).
        t_batch_signals.emplace_back(op.fence, op.value);
        after_part_batch(&issue_batch_signal, op.fence, op.value);
        return true;
      }
      issue_signal(op.fence, op.value);
      return true;
    case QueueOp::kWait: {
      if (op.fence->issued.load() >= op.value || op.forced || batch_signal_meets(op.fence, op.value)) return true;  // the host queue's order does the rest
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

// For the log: each held queue's ops (other queues' locks tried, not waited for).
std::string describe_held_queues(const Queue* holding) {
  std::vector<Queue*> queues;
  {
    std::unique_lock g(g_held_lock, std::try_to_lock);
    if (!g.owns_lock()) return "";
    queues.assign(g_held.begin(), g_held.end());
  }
  std::string text;
  for (Queue* q : queues) {
    std::unique_lock g(q->lock, std::defer_lock);
    const bool locked = q == holding || g.try_lock();
    text += "\n    queue " + hex(reinterpret_cast<uint64_t>(q)) + " (type " + std::to_string(q->desc[0]) + "):";
    if (!locked) {
      text += " busy";
      continue;
    }
    size_t k = 0;
    for (const QueueOp& op : q->held) {
      if (k++ >= 6) {
        text += " ...(" + std::to_string(q->held.size()) + " ops)";
        break;
      }
      switch (op.kind) {
        case QueueOp::kSignal: text += " [signal " + std::to_string(op.value) + "]"; break;
        case QueueOp::kWait: text += " [wait fence for " + std::to_string(op.value) + ", issued " + std::to_string(op.fence->issued.load()) + "]"; break;
        case QueueOp::kExecute:
          text += " [execute " + std::to_string(op.works.size()) + " lists";
          if (!op.works.empty()) text += ": " + describe_list_work(*op.works.front());
          text += "]";
          break;
      }
    }
  }
  return text;
}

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
    // Every held queue in one batch, passed over until none moves: a part met by another queue's
    // gathered writes or signals goes in the same submission (the host queue runs it after them).
    // A batch a queue made a submission, with its whole upkeep, each hop between queues (run 163:
    // ~20 hops a frame, 556 ms from present to present). Their locks in one order (no other thread
    // holds two), until the batch is submitted: each queue's later work comes after it.
    std::sort(queues.begin(), queues.end());
    std::vector<bool> emptied(queues.size());
    {
      std::vector<std::unique_lock<std::mutex>> locks;
      locks.reserve(queues.size());
      for (Queue* q : queues) locks.emplace_back(q->lock);
      begin_part_batch();
      for (bool moved = true; moved;) {
        moved = false;
        for (Queue* q : queues) {
          t_locked_queue = q;
          intake_into_held(q);
          while (!q->held.empty() && run_op(q->held.front())) {
            release_op(q->held.front(), true);
            q->held.pop_front();
            moved = true;
          }
        }
      }
      end_part_batch();
      for (size_t k = 0; k < queues.size(); ++k) {
        t_locked_queue = queues[k];
        intake_into_held(queues[k]);  // what came meanwhile: run at the next pass
        emptied[k] = queues[k]->held.empty();
      }
      t_locked_queue = nullptr;
    }
    for (size_t k = 0; k < queues.size(); ++k) {
      Queue* q = queues[k];
      if (emptied[k]) {
        // Not while its intake holds ops that came after the pass (they would wait for nobody).
        std::lock_guard g(g_held_lock);
        bool intake_empty;
        {
          std::lock_guard i(q->intake_lock);
          intake_empty = q->intake.empty();
        }
        if (intake_empty && g_held.erase(q)) release(q);
      }
    }
  }
}

// AMERICAS_WAIT_FORCE=0 (diagnosis): a present does not run what queues hold.
bool present_forces() {
  static const bool on = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_WAIT_FORCE", text, sizeof text) && text[0] == '0');
  }();
  return on;
}

// Forces the front op of `q` past what it waits for (its queue's lock held): a fence wait is
// passed, a list's memory-value wait let go. False if nothing could be (an open list).
bool force_front(Queue* q) {
  if (q->held.empty()) return false;
  QueueOp& op = q->held.front();
  if (op.kind == QueueOp::kWait) {
    op.forced = true;
    return true;
  }
  if (op.kind != QueueOp::kExecute || op.works.empty()) return false;
  ListWork& w = *op.works.front();
  if (!list_work_closed(w) || list_work_done(w)) return false;
  let_go_list_work_wait(w);
  op.held_since = 0;
  return true;
}

// Runs the queues' held ops that can run, in each queue's order, until none moves; whether every
// queue is empty after.
bool run_held_once(const std::vector<Queue*>& queues) {
  bool moved = true, empty = true;
  while (moved) {
    moved = false;
    empty = true;
    for (Queue* q : queues) {
      std::lock_guard g(q->lock);
      t_locked_queue = q;
      intake_into_held(q);
      begin_part_batch();
      while (!q->held.empty() && run_op(q->held.front())) {
        release_op(q->held.front(), true);
        q->held.pop_front();
        moved = true;
      }
      end_part_batch();
      t_locked_queue = nullptr;
      empty = empty && q->held.empty();
    }
  }
  return empty;
}

}  // namespace

// At a present, what the queues still hold runs now, whatever it waits for: a wait is not kept
// across frames (the frame's image is drawn by that work, and the title's next frame does not
// meet a wait of this one's). Each queue's work keeps its order; waits are forced one at a time
// (the oldest queue's front first), so whatever a forced part writes meets the others' waits in
// the normal way.
void run_held_queues_for_present() {
  if (!present_forces()) return;
  std::vector<Queue*> queues;
  {
    std::lock_guard g(g_held_lock);
    for (Queue* q : g_held) {
      add_ref(q);
      queues.push_back(q);
    }
  }
  if (queues.empty()) return;
  static std::atomic<uint64_t> forced_count{0};
  uint64_t forced = 0;
  for (int step = 0; step < 4096 && !run_held_once(queues); ++step) {
    bool any = false;
    for (Queue* q : queues) {
      std::lock_guard g(q->lock);
      if (force_front(q)) {
        any = true;
        ++forced;
        break;
      }
    }
    if (!any) break;  // only open lists left: their queues wait for the Close
  }
  if (forced) {
    start_frame_trace_soon();  // AMERICAS_TRACE_FRAMES=auto
    const uint64_t total = forced_count.fetch_add(forced, std::memory_order_relaxed) + forced;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("d3d12x: a present ran what its queues held: %llu waits passed unmet (%llu so far)", static_cast<unsigned long long>(forced),
           static_cast<unsigned long long>(total));
    }
  }
  for (Queue* q : queues) release(q);
  queue_values_changed();
}

namespace {

// A queue's next op from the title: run at once when the queue holds nothing and it can run,
// else held (in order) for run_held_queues.
// Makes `q` known to the held thread (and starts it).
void note_held(Queue* q) {
  static std::once_flag started;
  std::call_once(started, [] { std::thread(run_held_queues).detach(); });
  std::lock_guard h(g_held_lock);
  if (g_held.insert(q).second) add_ref(q);
  g_held_changed = true;
  g_held_wake.notify_one();
}

void queue_op(Queue* q, QueueOp op) {
  std::unique_lock g(q->lock, std::try_to_lock);
  if (!g.owns_lock()) {
    // Busy: the op goes behind the queue's work through its intake, and the title goes on.
    trace_frame_event("queue %p (type %u): %s: into the intake (the queue is busy)", static_cast<void*>(q), q->desc[0],
                      op.kind == QueueOp::kExecute ? "execute" : op.kind == QueueOp::kSignal ? "signal" : "wait");
    for (void* l : op.lists) op.works.push_back(take_list_work(l));
    op.lists.clear();
    if (op.fence) add_ref(op.fence);
    {
      std::lock_guard i(q->intake_lock);
      q->intake.push_back(std::move(op));
    }
    ++g_queue_holds;
    note_held(q);
    return;
  }
  t_locked_queue = q;
  intake_into_held(q);  // what came while the queue was busy goes first
  const bool was_held = !q->held.empty();
  const size_t lists = op.lists.size();
  const auto kind = op.kind;
  const uint64_t value = op.value;
  const bool ran = !was_held && run_op(op);
  t_locked_queue = nullptr;
  trace_frame_event("queue %p (type %u): %s%s: %s", static_cast<void*>(q), q->desc[0],
                    kind == QueueOp::kExecute ? ("execute " + std::to_string(lists) + " lists").c_str()
                    : kind == QueueOp::kSignal ? ("signal " + std::to_string(value)).c_str()
                                               : ("wait for fence value " + std::to_string(value)).c_str(),
                    "", ran ? "done now" : was_held ? ("held behind " + std::to_string(q->held.size()) + " ops").c_str() : "held (not ready)");
  if (ran) return;
  // Held: its lists' work is taken now (or at their Close), as the title may reset them.
  for (void* l : op.lists) op.works.push_back(take_list_work(l));
  op.lists.clear();
  if (op.fence) add_ref(op.fence);
  q->held.push_back(std::move(op));
  ++g_queue_holds;
  note_held(q);
}

HRESULT WINAPI queue_signal(Queue* self, Object* fence, UINT64 value) {
  trace(self, 16, "Signal", reinterpret_cast<uint64_t>(fence), value, 0);
  Object* f = object_of_kind(fence, fence_kind());
  if (!f) return E_INVALIDARG;
  QueueOp op;
  op.kind = QueueOp::kSignal;
  op.fence = static_cast<Fence*>(f);
  op.value = value;
  op.fence->signaller = self->desc[0];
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
          logf("d3d12x: page mapping kind %u, pool page %u (0x%s), %u pages at 0x%s", range.kind, range.start,
               hex(pool + uint64_t{range.start} * kPage).c_str(), range.count, hex(at).c_str());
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

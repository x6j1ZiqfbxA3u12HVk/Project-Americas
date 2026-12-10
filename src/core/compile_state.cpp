#include "core/compile_state.h"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace am::core {
namespace {

struct Programs {
  std::mutex lock;
  std::condition_variable changed;
  bool expected = false, known = false, finished = false;
  std::map<std::string, std::string> failed;  // name -> why
  std::map<std::string, bool> pending;        // name -> (pending)
  uint64_t generation = 0;
};
Programs& programs() {
  static Programs* const p = new Programs;
  return *p;
}

struct Slots {
  std::mutex lock;
  std::condition_variable freed;
  // A slot a hardware thread, game runs too: two left the world's first compute pipelines (10 to
  // 20 KiB of DXIL) queued 75 to 260 s behind graphics compiles, their dispatches skipped, and
  // the game stood at its loading (2026-12-09). The commit one compile adds, measured over 251
  // slow ones: mostly under 1 GiB, at most 3.7 GiB; programs over 1 MiB compile alone.
  int size = std::max(2, static_cast<int>(std::thread::hardware_concurrency())), used = 0;
  std::multiset<int64_t> waiting;  // the request order of each thread waiting for a slot
};

struct Orders {
  std::mutex lock;
  std::map<std::string, int64_t> of;
};
Orders& orders() {
  static Orders* const o = new Orders;
  return *o;
}
thread_local int64_t t_order = kUnrequested;
Slots& slots() {
  static Slots* const s = new Slots;
  return *s;
}

}  // namespace

void programs_expected() {
  std::lock_guard g(programs().lock);
  programs().expected = true;
}

void programs_pending(const std::vector<std::string>& names) {
  Programs& p = programs();
  std::lock_guard g(p.lock);
  for (const std::string& n : names) p.pending[n] = true;
  ++p.generation;
}

void programs_known() {
  Programs& p = programs();
  {
    std::lock_guard g(p.lock);
    p.known = true;
    ++p.generation;
  }
  p.changed.notify_all();
}

void program_done(const std::string& name, bool ok, const std::string& why) {
  Programs& p = programs();
  {
    std::lock_guard g(p.lock);
    p.pending.erase(name);
    if (!ok) p.failed[name] = why;
    ++p.generation;
  }
  p.changed.notify_all();
}

void programs_finished() {
  Programs& p = programs();
  {
    std::lock_guard g(p.lock);
    for (const auto& [name, unused] : p.pending) p.failed.emplace(name, "its shader compile did not finish");
    p.pending.clear();
    p.known = p.finished = true;
    ++p.generation;
  }
  p.changed.notify_all();
}

void wait_programs_known() {
  Programs& p = programs();
  std::unique_lock g(p.lock);
  p.changed.wait(g, [&] { return !p.expected || p.known; });
}

ProgramState program_state(const std::string& name, std::string* why) {
  Programs& p = programs();
  std::lock_guard g(p.lock);
  if (p.pending.count(name)) return ProgramState::kPending;
  if (const auto it = p.failed.find(name); it != p.failed.end()) {
    if (why) *why = it->second;
    return ProgramState::kFailed;
  }
  return ProgramState::kReady;
}

void wait_program_change(uint64_t& seen) {
  Programs& p = programs();
  std::unique_lock g(p.lock);
  p.changed.wait(g, [&] { return p.generation != seen || p.pending.empty(); });
  seen = p.generation;
}

bool programs_pending_any() {
  std::lock_guard g(programs().lock);
  return !programs().pending.empty();
}

void set_compile_slot_count(int n) {
  {
    std::lock_guard g(slots().lock);
    slots().size = std::max(1, n);
  }
  slots().freed.notify_all();
}

int compile_slot_count() {
  std::lock_guard g(slots().lock);
  return slots().size;
}

void acquire_compile_slots(int n) {
  Slots& s = slots();
  std::unique_lock g(s.lock);
  // One at a time, each kept as it frees (a large compile asking for all of them gathers them
  // while the small ones finish, instead of waiting for a moment when all are free at once).
  // A free slot goes to the waiting thread whose item was asked for first.
  const int64_t order = t_order;
  for (int k = 0; k < std::min(n, s.size); ++k) {
    const auto me = s.waiting.insert(order);
    s.freed.wait(g, [&] { return s.used < s.size && *s.waiting.begin() >= order; });
    s.waiting.erase(me);
    ++s.used;
  }
  s.freed.notify_all();  // (the next in order may take another free slot)
}

void set_request_order(const std::string& key, int64_t position) {
  std::lock_guard g(orders().lock);
  const auto [it, fresh] = orders().of.emplace(key, position);
  if (!fresh) it->second = std::min(it->second, position);
}

int64_t request_order(const std::string& key) {
  std::lock_guard g(orders().lock);
  const auto it = orders().of.find(key);
  return it == orders().of.end() ? kUnrequested : it->second;
}

void set_current_order(int64_t position) { t_order = position; }

void release_compile_slots(int n) {
  Slots& s = slots();
  {
    std::lock_guard g(s.lock);
    s.used = std::max(0, s.used - std::min(n, s.size));
  }
  s.freed.notify_all();
}

}  // namespace am::core

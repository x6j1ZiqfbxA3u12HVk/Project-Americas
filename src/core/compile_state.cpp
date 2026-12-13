#include "core/compile_state.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace am::core {
namespace {

struct Slots {
  std::mutex lock;
  std::condition_variable freed;
  // A slot a hardware thread, game runs too: two left the world's first compute pipelines (10 to
  // 20 KiB of DXIL) queued 75 to 260 s behind graphics compiles, their dispatches skipped, and
  // the game stood at its loading (2026-12-09). The commit one compile adds, measured over 251
  // slow ones: mostly under 1 GiB, at most 3.7 GiB; programs over 1 MiB compile alone.
  int size = std::max(2, static_cast<int>(std::thread::hardware_concurrency())), used = 0;
};
Slots& slots() {
  static Slots* const s = new Slots;
  return *s;
}

}  // namespace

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
  for (int k = 0; k < std::min(n, s.size); ++k) {
    s.freed.wait(g, [&] { return s.used < s.size; });
    ++s.used;
  }
  s.freed.notify_all();  // (another waiting thread may take another free slot)
}

void release_compile_slots(int n) {
  Slots& s = slots();
  {
    std::lock_guard g(s.lock);
    s.used = std::max(0, s.used - std::min(n, s.size));
  }
  s.freed.notify_all();
}

}  // namespace am::core

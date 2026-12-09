#pragma once
// Live heap bytes by who allocated them, for the memory line's owners: our runtime's C++
// allocations (americas_rt.dll's operator new, runtime_new.cpp) and the game's CRT heap calls
// (hle\malloc_trace.cpp). Both land in the process heap with the driver's and Windows' own, and
// asking the heap (HeapSummary walks every block under its lock: 0.4 s for 3 million blocks)
// would stall every thread that allocates; so the allocating calls count instead. Sizes are the
// heap's own (_msize), counted at the allocation and again at the free.

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace am::rt::mem {

enum class HeapUser { Runtime, Title, Count };

// Striped by thread: the game's threads allocate at once and must not fight over one line.
struct HeapStripe {
  std::atomic<int64_t> bytes{0};
  char pad[64 - sizeof(std::atomic<int64_t>)];
};
inline constexpr int kHeapStripes = 64;
alignas(64) extern HeapStripe g_heap_stripes[static_cast<int>(HeapUser::Count)][kHeapStripes];
extern std::atomic<bool> g_heap_counted[static_cast<int>(HeapUser::Count)];

inline void count_heap(HeapUser who, int64_t bytes) {
  g_heap_stripes[static_cast<int>(who)][(GetCurrentThreadId() >> 2) & (kHeapStripes - 1)].bytes.fetch_add(bytes, std::memory_order_relaxed);
}
// Live bytes now (0 when nothing counts them: the runtime's in tests and tools).
uint64_t heap_bytes(HeapUser who);
// Whether this user's calls are counted at all (the runtime's: only in americas_rt.dll).
inline bool heap_counted(HeapUser who) { return g_heap_counted[static_cast<int>(who)].load(std::memory_order_relaxed); }
inline void set_heap_counted(HeapUser who) { g_heap_counted[static_cast<int>(who)].store(true, std::memory_order_relaxed); }

}  // namespace am::rt::mem

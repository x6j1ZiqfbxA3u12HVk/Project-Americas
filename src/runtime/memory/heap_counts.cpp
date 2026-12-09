#include "runtime/memory/heap_counts.h"

#include <algorithm>

namespace am::rt::mem {

alignas(64) HeapStripe g_heap_stripes[static_cast<int>(HeapUser::Count)][kHeapStripes];
std::atomic<bool> g_heap_counted[static_cast<int>(HeapUser::Count)];

uint64_t heap_bytes(HeapUser who) {
  int64_t sum = 0;
  for (const HeapStripe& s : g_heap_stripes[static_cast<int>(who)]) sum += s.bytes.load(std::memory_order_relaxed);
  return static_cast<uint64_t>(std::max<int64_t>(sum, 0));
}

}  // namespace am::rt::mem

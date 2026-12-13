#pragma once

// Writes to title memory, seen as they happen. A watched range is read-only until the title's
// first write to it: the fault handler makes it writable again, lets the write through and
// reports the range as written (once; it is then no longer watched). The lazy pool's copies in
// video memory use it (gpu_memory.cpp record_lazy_copies): a page the title's CPU wrote after its
// copy is copied again, and the texture copies over it are uploaded again (take_cpu_writes).
//
// Whole 4 KiB pages of committed read-write memory are watched. The title may write physical
// pages through any of their views: the caller watches every view (TitleMemory::views_of_pages).
// Writes by the kernel (ReadFile into a watched buffer) do not fault but fail: code that has the
// kernel write title memory releases the range first (release_for_host_write).

#include <cstdint>
#include <utility>
#include <vector>

namespace am::rt::mem {

// Watches [address, address + size) (rounded out to whole pages), a view of physical pages whose
// every view the caller watches; false when it cannot, and then nothing is watched. Overlapping
// watches merge.
bool watch_view_writes(uint64_t address, uint64_t size);
// Writes that faulted on a watched page another thread's write had just let go, tried again
// (so far): they used to crash the title.
uint64_t retried_watched_writes();
// The ranges written since the last call, as [first, end) pairs; they are no longer watched.
void take_written(std::vector<std::pair<uint64_t, uint64_t>>& out);
// The kernel is about to write [address, address + size): watched ranges over it are made
// writable and reported written.
void release_for_host_write(const void* address, uint64_t size);

}  // namespace am::rt::mem

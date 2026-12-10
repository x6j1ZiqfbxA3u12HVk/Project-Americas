#include "runtime/memory/write_watch.h"

#include "runtime/memory/title_memory.h"

#include <windows.h>

#include <atomic>
#include <map>
#include <mutex>
#include <vector>

namespace am::rt::mem {
namespace {

constexpr uint64_t kPage = 4096;

struct Watches {
  std::mutex lock;
  std::map<uint64_t, uint64_t> ranges;  // first -> end; they do not overlap
  std::vector<std::pair<uint64_t, uint64_t>> written;
};

std::atomic<uint64_t> g_retried_writes{0};  // writes let through again (on_write): the memory line

Watches& watches() {
  static Watches* const w = new Watches;
  return *w;
}

// Under the lock: the watched range holding `address`, or end().
std::map<uint64_t, uint64_t>::iterator range_at(Watches& w, uint64_t address) {
  auto it = w.ranges.upper_bound(address);
  if (it == w.ranges.begin()) return w.ranges.end();
  --it;
  return address < it->second ? it : w.ranges.end();
}

// Under the lock: makes the range writable again and reports it.
void release(Watches& w, std::map<uint64_t, uint64_t>::iterator it) {
  DWORD old = 0;
  VirtualProtect(reinterpret_cast<void*>(it->first), it->second - it->first, PAGE_READWRITE, &old);
  w.written.emplace_back(it->first, it->second);
  w.ranges.erase(it);
}

// The title's first write to a watched range: let through. And an access that met a page while
// watch() had it read-only for a moment: watch() protects the pages asked for first and puts back
// those that were not read-write, both under the lock, so with the lock had the page is as it was
// and the access runs again. Run 80 crashed so: an execute violation at game+0x14c640, a page of
// PAGE_EXECUTE_READ again by the time the crash filter looked (a watch asked over the title's code).
LONG CALLBACK on_write(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* e = info->ExceptionRecord;
  if (e->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const ULONG_PTR kind = e->ExceptionInformation[0];  // 1 write, 8 execute
  if (kind != 1 && kind != 8) return EXCEPTION_CONTINUE_SEARCH;
  Watches& w = watches();
  std::lock_guard g(w.lock);
  if (kind == 1) {
    if (auto it = range_at(w, e->ExceptionInformation[1]); it != w.ranges.end()) {
      release(w, it);
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  }
  // Not watched (or no longer): two threads that write a watched page at once both fault; the
  // first one's handler lets the range go (writable again), and the second finds no watch: its
  // write is simply tried again. Before, it went on to the crash filter: the title's "access
  // violation writing" at committed read-write pages of the lazy pool's views (run 1203-0815,
  // writing 0x5ce60a7b0; runs 1202-2210, 2230, 1203-0334 and 0721 at 0x58...-0x59...).
  MEMORY_BASIC_INFORMATION mbi{};
  const DWORD allows = kind == 1 ? PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY
                                 : PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  if (VirtualQuery(reinterpret_cast<const void*>(e->ExceptionInformation[1]), &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
      (mbi.Protect & allows) && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
    if (kind == 1) ++g_retried_writes;
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

namespace {
bool watch(uint64_t address, uint64_t size, bool views);
}

bool watch_writes(uint64_t address, uint64_t size) { return watch(address, size, false); }
bool watch_view_writes(uint64_t address, uint64_t size) { return watch(address, size, true); }

namespace {

bool watch(uint64_t address, uint64_t size, bool views) {
  if (!size) return false;
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &on_write); });
  const uint64_t asked_first = address / kPage * kPage, asked_end = (address + size + kPage - 1) / kPage * kPage;
  uint64_t first = asked_first, end = asked_end;
  // Not views of physical pages (the title may write them through another view) unless the
  // caller watches all of them: title memory's own map says, before the lock (title memory calls
  // in here under its own lock).
  const TitleMemory& memory = title_memory();
  if (!views &&
      (memory.in_physical_view(reinterpret_cast<const void*>(first)) || memory.in_physical_view(reinterpret_cast<const void*>(end - 1)))) {
    return false;
  }
  Watches& w = watches();
  std::lock_guard g(w.lock);
  const bool first_ours = range_at(w, first) != w.ranges.end();
  // Merged with the watches it overlaps.
  std::vector<std::pair<uint64_t, uint64_t>> merged;
  for (auto it = range_at(w, first) != w.ranges.end() ? range_at(w, first) : w.ranges.lower_bound(first);
       it != w.ranges.end() && it->first < end;) {
    merged.emplace_back(it->first, it->second);
    first = std::min(first, it->first);
    end = std::max(end, it->second);
    it = w.ranges.erase(it);
  }
  // Only the pages asked for change: the merged watches' are read-only already. Protected
  // directly, without asking Windows first what the memory is (VirtualQuery walks the page
  // tables to the end of the allocation: on the title's 1.1 GB one, milliseconds a texture,
  // most of the submitting thread's time in the world). Uncommitted pages fail the protect.
  DWORD old = 0;
  const bool done = VirtualProtect(reinterpret_cast<void*>(asked_first), asked_end - asked_first, PAGE_READONLY, &old) != 0;
  const bool writable_before = old == PAGE_READWRITE || (old == PAGE_READONLY && first_ours);
  if (!done || !writable_before) {
    // Nothing is watched; pages a merged watch had protected are writable again (as written).
    // Memory that was neither read-write nor ours keeps what it had.
    if (done && !writable_before) VirtualProtect(reinterpret_cast<void*>(asked_first), asked_end - asked_first, old, &old);
    for (const auto& [from, to] : merged) {
      VirtualProtect(reinterpret_cast<void*>(from), to - from, PAGE_READWRITE, &old);
      w.written.emplace_back(from, to);
    }
    return false;
  }
  w.ranges[first] = end;
  return true;
}

}  // namespace

uint64_t retried_watched_writes() { return g_retried_writes.load(); }

void take_written(std::vector<std::pair<uint64_t, uint64_t>>& out) {
  Watches& w = watches();
  std::lock_guard g(w.lock);
  out.insert(out.end(), w.written.begin(), w.written.end());
  w.written.clear();
}

void release_for_host_write(const void* address, uint64_t size) {
  if (!size) return;
  const uint64_t first = reinterpret_cast<uint64_t>(address), end = first + size;
  Watches& w = watches();
  std::lock_guard g(w.lock);
  if (w.ranges.empty()) return;
  auto it = range_at(w, first);
  if (it == w.ranges.end()) it = w.ranges.lower_bound(first);
  while (it != w.ranges.end() && it->first < end) {
    auto next = std::next(it);
    release(w, it);
    it = next;
  }
}

}  // namespace am::rt::mem

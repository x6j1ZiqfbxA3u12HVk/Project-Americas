#include "runtime/memory/title_memory.h"
#include "runtime/memory/write_watch.h"

#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <bit>
#include <cstdio>
#include <chrono>
#include <mutex>
#include <string>
#include <shared_mutex>
#include <vector>

#include "core/text.h"
#include "runtime/log.h"

namespace am::rt::mem {
namespace {

constexpr uint64_t kPage = kPage64K;
constexpr uint64_t kFramesPerPage = kPage / kPage4K;
// Page numbers shifted right by 4 must fit in 21 bits (the game stores them so).
constexpr uint64_t kMaxPages = (uint64_t{1} << 21) - 2;

// The pool's bitmaps change under the shared lock too (page commits): every access is atomic.
std::atomic_ref<uint64_t> bit_word(const std::vector<uint64_t>& bits, uint64_t i) {
  return std::atomic_ref<uint64_t>(const_cast<uint64_t&>(bits[i >> 6]));
}
bool test_bit(const std::vector<uint64_t>& bits, uint64_t i) { return (bit_word(bits, i).load() >> (i & 63)) & 1; }
void set_bit(std::vector<uint64_t>& bits, uint64_t i) { bit_word(bits, i).fetch_or(uint64_t{1} << (i & 63)); }
void clear_bit(std::vector<uint64_t>& bits, uint64_t i) { bit_word(bits, i).fetch_and(~(uint64_t{1} << (i & 63))); }
// Sets the bit; whether it was clear (this caller claimed it).
bool claim_bit(std::vector<uint64_t>& bits, uint64_t i) {
  const uint64_t mask = uint64_t{1} << (i & 63);
  return !(bit_word(bits, i).fetch_or(mask) & mask);
}

void* ptr(uint64_t address) { return reinterpret_cast<void*>(address); }

// Placeholders (Windows 10 1803 and later) are in the umbrella import libraries only, which do
// not mix with kernel32.lib: found at run time instead.
struct PlaceholderApi {
  decltype(&::VirtualAlloc2) virtual_alloc2 = nullptr;
  decltype(&::MapViewOfFile3) map_view = nullptr;
  decltype(&::UnmapViewOfFile2) unmap_view = nullptr;
};

const PlaceholderApi& placeholders() {
  static const PlaceholderApi api = [] {
    PlaceholderApi a;
    if (HMODULE k = GetModuleHandleW(L"kernelbase.dll")) {
      a.virtual_alloc2 = reinterpret_cast<decltype(a.virtual_alloc2)>(GetProcAddress(k, "VirtualAlloc2"));
      a.map_view = reinterpret_cast<decltype(a.map_view)>(GetProcAddress(k, "MapViewOfFile3"));
      a.unmap_view = reinterpret_cast<decltype(a.unmap_view)>(GetProcAddress(k, "UnmapViewOfFile2"));
    }
    return a;
  }();
  return api;
}

}  // namespace

HANDLE memory_limit_event() {
  static const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  return event;
}

namespace {

uint64_t private_commit() {
  PROCESS_MEMORY_COUNTERS_EX counters{};
  counters.cb = sizeof counters;
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof counters);
  return counters.PrivateUsage;
}

bool process_runs(const wchar_t* exe) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof entry;
  bool found = false;
  for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry)) {
    found = _wcsicmp(entry.szExeFile, exe) == 0;
  }
  CloseHandle(snapshot);
  return found;
}

// A memory trace records the run (run-game.ps1 -MemoryTrace sets AMERICAS_RMV_TRACE to its file):
// dumped at the first commit refused for the memory limit, when the memory is at its height (run
// 222's title crashed three lines after its first refusal, before its stop asked for the dump, and
// the trace was lost: the driver saves nothing once the game is gone). The recorder (am-rmv
// --record) dumps when <trace>.dump appears and deletes it when the trace is saved or failed; this
// thread waits for that, so the trace shows the memory as it was at the refusal.
void dump_memory_trace_at_limit() {
  static std::atomic<bool> asked{false};
  if (asked.exchange(true)) return;
  const DWORD length = GetEnvironmentVariableW(L"AMERICAS_RMV_TRACE", nullptr, 0);
  if (!length) return;
  std::wstring request(length, L'\0');
  request.resize(GetEnvironmentVariableW(L"AMERICAS_RMV_TRACE", request.data(), length));
  request += L".dump";
  // Opened, not made new: scripts\stop-run-when.ps1 may have asked already.
  HANDLE file = CreateFileW(request.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    logf("memory: no memory trace dump asked for at the memory limit (%s: error %lu)", narrow(request).c_str(), GetLastError());
    return;
  }
  CloseHandle(file);
  logf("memory: the memory trace is dumped at the memory limit (%s)", narrow(request).c_str());
  const ULONGLONG start = GetTickCount64();
  while (GetFileAttributesW(request.c_str()) != INVALID_FILE_ATTRIBUTES && process_runs(L"am-rmv.exe")) Sleep(250);
  logf("memory: the memory trace's dump ended after %.1f s", (GetTickCount64() - start) / 1000.0);
}

// The size of the host allocation that starts at `base`; 0 when none starts there.
uint64_t allocation_extent(uint64_t base) {
  uint64_t p = base;
  MEMORY_BASIC_INFORMATION mbi;
  while (VirtualQuery(ptr(p), &mbi, sizeof mbi) == sizeof mbi && mbi.State != MEM_FREE &&
         reinterpret_cast<uint64_t>(mbi.AllocationBase) == base) {
    p = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
  }
  return p - base;
}

// The committed bytes of [at, at + size).
uint64_t committed_in(uint64_t at, uint64_t size) {
  uint64_t bytes = 0;
  const uint64_t end = at + size;
  MEMORY_BASIC_INFORMATION mbi;
  for (uint64_t p = at; p < end && VirtualQuery(ptr(p), &mbi, sizeof mbi) == sizeof mbi;) {
    const uint64_t next = std::min(end, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
    if (mbi.State == MEM_COMMIT) bytes += next - p;
    if (next <= p) break;
    p = next;
  }
  return bytes;
}

void log_commit_failure(uint64_t bytes, DWORD error) {
  PERFORMANCE_INFORMATION perf{};
  perf.cb = sizeof perf;
  GetPerformanceInfo(&perf, sizeof perf);
  logf("memory: cannot commit %s of physical pages (error %lu); system commit %s of %s",
       format_bytes(bytes).c_str(), error, format_bytes(uint64_t{perf.CommitTotal} * perf.PageSize).c_str(),
       format_bytes(uint64_t{perf.CommitLimit} * perf.PageSize).c_str());
}

// Whether a code address is the game's (set_title_code_test): whose access a fault was.
std::atomic<bool (*)(uint64_t)> g_title_code_test{nullptr};

// ---- the mapping history (crash reports: TitleMemory::explain) ----
//
// The last 32,768 changes to what title addresses show: the title's maps, unmaps, decommits and
// releases, and our own remaps (moves to the card, fills back, views cut around a page). A crash
// report sets each register naming title memory against them (issue #23: objects at page bases
// whose memory held zeros or other data when the game deleted them, with card pages on and off).
// One relaxed store sequence a change, its own entry; a reader skips an entry being written.
enum MapOp : uint32_t {
  kOpTitleMap = 1,
  kOpTitleUnmap,
  kOpTitleDecommit,
  kOpTitleRelease,
  kOpTitleReleaseShown,  // a physical-page reservation released with pages still mapped in it
  kOpTitleFreeShown,     // a physical page freed while still mapped
  kOpOurMove,
  kOpOurFillSlot,
  kOpOurFillInPlace,
  kOpOurCut,
};
const char* map_op_name(uint32_t op) {
  switch (op) {
    case kOpTitleMap: return "the title mapped pages at";
    case kOpTitleUnmap: return "the title unmapped";
    case kOpTitleDecommit: return "the title decommitted";
    case kOpTitleRelease: return "the title released the reservation";
    case kOpTitleReleaseShown: return "the title released the physical-page reservation, pages still mapped in it,";
    case kOpTitleFreeShown: return "the title freed a physical page still mapped at";
    case kOpOurMove: return "we moved the page to the card (its views mapped from another slot) at";
    case kOpOurFillSlot: return "we filled the page back from the card into another slot at";
    case kOpOurFillInPlace: return "we filled the page back from the card in place at";
    case kOpOurCut: return "we cut a larger view around a change, its rest mapped again:";
    default: return "?";
  }
}
struct MapEvent {
  std::atomic<uint64_t> n{0};  // 0 while written; else its number + 1
  uint64_t at = 0, size = 0, slot = 0, rip = 0, ms = 0;
  uint32_t op = 0, thread = 0;
};
constexpr size_t kMapEvents = size_t{1} << 15;
MapEvent g_map_events[kMapEvents];
std::atomic<uint64_t> g_map_event_count{0};

// The title's code that asked (its first frame on this thread's stack), 0 for none.
uint64_t title_caller() {
  const auto test = g_title_code_test.load(std::memory_order_acquire);
  if (!test) return 0;
  void* frames[24];
  const USHORT got = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
  for (USHORT k = 0; k < got; ++k) {
    if (test(reinterpret_cast<uint64_t>(frames[k]))) return reinterpret_cast<uint64_t>(frames[k]);
  }
  return 0;
}

void note_map_event(uint32_t op, uint64_t at, uint64_t size, uint64_t slot, bool title) {
  const uint64_t n = g_map_event_count.fetch_add(1, std::memory_order_relaxed);
  MapEvent& e = g_map_events[n % kMapEvents];
  e.n.store(0, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  e.at = at;
  e.size = size;
  e.slot = slot;
  e.rip = title ? title_caller() : 0;
  e.ms = GetTickCount64();
  e.op = op;
  e.thread = GetCurrentThreadId();
  e.n.store(n + 1, std::memory_order_release);
}

// A card page's bytes read by a fault before the lock is had alone (fault_in for
// fill_into_idle_slot): the slot, its write count then, and the bytes.
struct Refill {
  uint64_t slot = UINT64_MAX;
  uint32_t gen = 0;
  std::unique_ptr<uint8_t[]> bytes;
};
thread_local Refill t_refill;
// Views mapped again over the same bytes (remapping_same_bytes), on this thread.
thread_local bool t_same_bytes = false;

// Microseconds since `start`, added to `to` (the remaps' parts: TitleMemory::remap_us_).
void add_us(std::atomic<uint64_t>& to, std::chrono::steady_clock::time_point start) {
  to.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()),
               std::memory_order_relaxed);
}

// Every live TitleMemory, for the fault handler (tests make several).
std::shared_mutex g_instances_mutex;  // shared in the fault handler
std::vector<TitleMemory*> g_instances;

LONG CALLBACK on_access_violation(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* e = info->ExceptionRecord;
  if (e->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  std::shared_lock lock(g_instances_mutex);
  for (TitleMemory* m : g_instances) {
    if (m->commit_on_fault(e->ExceptionInformation[1], e->ExceptionInformation[0], info->ContextRecord->Rip, info->ContextRecord)) {
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// The first frame of the faulting thread outside the C runtime and ntdll (the access is usually in
// their memcpy): the code that asked for it. Walked from the fault's context.
// One frame up from `c`.
void unwind_once(CONTEXT& c) {
  DWORD64 image = 0;
  PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
  if (!f) {  // a leaf: its return address on top of the stack
    c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
    c.Rsp += 8;
    return;
  }
  void* data = nullptr;
  DWORD64 frame = 0;
  RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, f, &c, &data, &frame, nullptr);
}

// `parent`: the frame that called it (the copy helpers the access is often in are shared by many).
uint64_t caller_of(const CONTEXT* context, uint64_t* parent = nullptr) {
  if (parent) *parent = 0;
  if (!context) return 0;
  static const HMODULE skip[] = {GetModuleHandleW(L"vcruntime140.dll"), GetModuleHandleW(L"ucrtbase.dll"), GetModuleHandleW(L"ntdll.dll")};
  CONTEXT c = *context;
  for (int depth = 0; depth < 8 && c.Rip; ++depth) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(c.Rip),
                       &module);
    if (!module || std::find(std::begin(skip), std::end(skip), module) == std::end(skip)) {
      const uint64_t rip = c.Rip;
      if (parent && module) {
        unwind_once(c);
        *parent = c.Rip;
      }
      return rip;
    }
    unwind_once(c);
  }
  return c.Rip;
}

bool access_allowed(uint32_t protection, uint64_t kind) {
  const uint32_t p = protection & 0xFF;
  if (protection & PAGE_GUARD) return false;
  if (kind == 1) return p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
  if (kind == 8) return p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
  return p != PAGE_NOACCESS && p != PAGE_EXECUTE;
}

}  // namespace

bool host_supports_placeholders() {
  const PlaceholderApi& a = placeholders();
  return a.virtual_alloc2 && a.map_view && a.unmap_view;
}

void* allocate_title_range(uint64_t size, uint32_t type, uint32_t protect) {
  if (!host_supports_placeholders()) return VirtualAlloc(nullptr, size, type, protect);
  MEM_ADDRESS_REQUIREMENTS requirements{};
  requirements.LowestStartingAddress = ptr(kTitleLowest);
  requirements.HighestEndingAddress = ptr(kTitleHighest);
  MEM_EXTENDED_PARAMETER parameter{};
  parameter.Type = MemExtendedParameterAddressRequirements;
  parameter.Pointer = &requirements;
  return placeholders().virtual_alloc2(GetCurrentProcess(), nullptr, size, type, protect, &parameter, 1);
}

TitleMemory::TitleMemory(MemoryOptions options) : options_(options) {
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &on_access_violation); });
  view_slots_ = static_cast<std::atomic<uint64_t>*>(VirtualAlloc(nullptr, kTableEntries * sizeof(uint64_t), MEM_RESERVE, PAGE_READWRITE));
  if (!view_slots_) logf("memory: no room for the views' table (error %lu): views are asked under the lock", GetLastError());
  view_slots_made_.reset(new std::atomic<uint64_t>[kTableEntries / kTablePageEntries / 64]());
  physical_bits_.reset(new std::atomic<uint64_t>[kTableEntries / 64]());
  std::unique_lock lock(g_instances_mutex);
  g_instances.push_back(this);
}

// Without the lock: the slot + 1 of the view over `address` (0: none, or the table is not there:
// then the callers ask views_ under the lock).
uint64_t TitleMemory::view_slot_at(uint64_t address) const {
  const uint64_t entry = address / kPage;
  if (!view_slots_ || entry >= kTableEntries) return 0;
  const uint64_t page = entry / kTablePageEntries;
  if (!((view_slots_made_[page / 64].load(std::memory_order_acquire) >> (page % 64)) & 1)) return 0;
  return view_slots_[entry].load(std::memory_order_acquire);
}

// Under the lock alone: the table's entries for a view mapped (its slots from `first`) or
// unmapped.
void TitleMemory::note_view_slots(uint64_t at, uint64_t pages, uint64_t first, bool mapped) {
  if (!view_slots_ || !pages) return;
  const uint64_t from = at / kPage, to = std::min(from + pages, kTableEntries);
  for (uint64_t page = from / kTablePageEntries; page * kTablePageEntries < to; ++page) {
    std::atomic<uint64_t>& bits = view_slots_made_[page / 64];
    const uint64_t bit = uint64_t{1} << (page % 64);
    if (bits.load(std::memory_order_relaxed) & bit) continue;
    if (!mapped) continue;  // never made: nothing to clear
    if (!VirtualAlloc(view_slots_ + page * kTablePageEntries, 4096, MEM_COMMIT, PAGE_READWRITE)) {
      logf("memory: the views' table cannot grow (error %lu)", GetLastError());
      return;
    }
    bits.fetch_or(bit, std::memory_order_release);
  }
  for (uint64_t e = from; e < to; ++e) {
    const uint64_t page = e / kTablePageEntries;
    if (!((view_slots_made_[page / 64].load(std::memory_order_relaxed) >> (page % 64)) & 1)) continue;
    view_slots_[e].store(mapped ? first + (e - from) + 1 : 0, std::memory_order_release);
  }
}

TitleMemory::~TitleMemory() {
  {
    std::unique_lock lock(g_instances_mutex);
    std::erase(g_instances, this);
  }
  std::unique_lock lock(mutex_);
  const auto regions = regions_;
  for (const auto& [base, r] : regions) {
    if (r.physical) release_physical(base, r.size);
    else VirtualFree(ptr(base), 0, MEM_RELEASE);
  }
  for (const auto& [at, v] : views_) placeholders().unmap_view(GetCurrentProcess(), ptr(at), 0);
  if (lazy_view_) UnmapViewOfFile(lazy_view_);
  if (gpu_view_) UnmapViewOfFile(gpu_view_);
  if (section_) CloseHandle(section_);
  if (gpu_section_) CloseHandle(gpu_section_);
  if (view_slots_) VirtualFree(view_slots_, 0, MEM_RELEASE);
}

// ---- allocations ----

const TitleMemory::Region* TitleMemory::region_at(uint64_t address, uint64_t* base) const {
  auto it = regions_.upper_bound(address);
  if (it == regions_.begin()) return nullptr;
  --it;
  if (address - it->first >= it->second.size) return nullptr;
  *base = it->first;
  return &it->second;
}

// Under the lock alone: the physical-page reservations' bits over [base, base + size).
void TitleMemory::note_physical(uint64_t base, uint64_t size, bool on) {
  if (!physical_bits_ || !size) return;
  const uint64_t from = base / kPage, to = std::min((base + size + kPage - 1) / kPage, kTableEntries);
  for (uint64_t e = from; e < to; ++e) {
    const uint64_t bit = uint64_t{1} << (e % 64);
    if (on) physical_bits_[e / 64].fetch_or(bit, std::memory_order_release);
    else physical_bits_[e / 64].fetch_and(~bit, std::memory_order_release);
  }
}

bool TitleMemory::in_physical_reservation(uint64_t address) const {
  const uint64_t e = address / kPage;
  return physical_bits_ && e < kTableEntries && ((physical_bits_[e / 64].load(std::memory_order_acquire) >> (e % 64)) & 1);
}

void TitleMemory::cut_regions(uint64_t base, uint64_t size) {
  const uint64_t end = base + size;
  auto it = regions_.upper_bound(base);
  if (it != regions_.begin() && std::prev(it)->first + std::prev(it)->second.size > base) --it;
  while (it != regions_.end() && it->first < end) {
    const uint64_t at = it->first;
    const Region r = it->second;
    it = regions_.erase(it);
    if (r.physical) note_physical(std::max(at, base), std::min(at + r.size, end) - std::max(at, base), false);
    if (at < base) {
      Region before = r;
      before.size = base - at;
      regions_.emplace(at, before);
    }
    if (at + r.size > end) {
      Region after = r;
      after.size = at + r.size - end;
      it = regions_.emplace(end, after).first;
      ++it;
    }
  }
}

void TitleMemory::add_region(uint64_t base, const Region& region) {
  cut_regions(base, region.size);
  regions_[base] = region;
  if (region.physical) note_physical(base, region.size, true);
}

void* TitleMemory::allocate(const ConsoleRequest& request) {
  const HostRequest h = translate(request);
  std::unique_lock lock(mutex_);
  if (h.action == Action::Refuse) {
    ++refused_;
    SetLastError(ERROR_INVALID_PARAMETER);
    return nullptr;
  }
  Region region;
  region.size = h.size;
  region.page_size = h.page_size;
  region.xmem_flags = request.xmem_flags;
  region.cpu_protect = h.cpu_protect;
  region.gpu_access = h.gpu_access;
  region.caching = h.dropped_protect;
  region.physical = h.physical_reservation;

  if (h.action == Action::KeepPlaceholder) {
    // A piece the title split off a placeholder of its own: it still is one on the host.
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr(request.address), &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_RESERVE ||
        reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize < request.address + h.size) {
      ++refused_;
      SetLastError(ERROR_INVALID_ADDRESS);
      return nullptr;
    }
    uint64_t was = 0;
    if (const Region* old = region_at(request.address, &was)) {
      region.origin = old->origin, region.origin_size = old->origin_size;
    } else {
      region.origin = request.address, region.origin_size = h.size;
    }
    add_region(request.address, region);
    return ptr(request.address);
  }
  if (request.address && (h.type & MEM_COMMIT)) {
    uint64_t base = 0;
    if (const Region* r = region_at(request.address, &base); r && r->physical) {
      // The game never commits into a physical-page reservation; a placeholder cannot be.
      logf("memory: refused a commit at 0x%s inside a physical-page reservation", hex(request.address).c_str());
      ++refused_;
      SetLastError(ERROR_INVALID_ADDRESS);
      return nullptr;
    }
  }
  MEM_ADDRESS_REQUIREMENTS requirements{};
  MEM_EXTENDED_PARAMETER parameter{};
  ULONG parameters = 0;
  if (!request.address) {
    requirements.LowestStartingAddress = ptr(h.lowest);
    requirements.HighestEndingAddress = ptr(h.highest);
    requirements.Alignment = h.alignment;
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    parameters = 1;
  }
  // The commit this call adds to the title's own allocations (committed_bytes), measured over its
  // whole pages before and after: part of them may be committed already.
  const bool commits = (h.type & MEM_COMMIT) != 0;
  const uint64_t lo = request.address & ~uint64_t{4095}, hi = (request.address + h.size + 4095) & ~uint64_t{4095};
  const uint64_t before = commits && request.address ? committed_in(lo, hi - lo) : 0;
  void* p = placeholders().virtual_alloc2(GetCurrentProcess(), ptr(request.address), h.size, h.type, h.protect,
                          parameters ? &parameter : nullptr, parameters);
  if (!p) {
    ++refused_;
    return nullptr;
  }
  if (commits) {
    private_commits_.fetch_add(1, std::memory_order_acq_rel);
    const uint64_t after = request.address ? committed_in(lo, hi - lo) : committed_in(reinterpret_cast<uint64_t>(p), (h.size + 4095) & ~uint64_t{4095});
    virtual_committed_.fetch_add(static_cast<int64_t>(after) - static_cast<int64_t>(before), std::memory_order_relaxed);
  }
  region.origin = reinterpret_cast<uint64_t>(p), region.origin_size = h.size;
  if (h.type & MEM_RESERVE) add_region(reinterpret_cast<uint64_t>(p), region);
  return p;
}

bool TitleMemory::free(void* address, uint64_t size, uint32_t type) {
  const uint64_t a = reinterpret_cast<uint64_t>(address);
  std::unique_lock lock(mutex_);
  if (!(type & MEM_RELEASE) || (type & (MEM_PRESERVE_PLACEHOLDER | MEM_COALESCE_PLACEHOLDERS))) {
    if (!(type & MEM_DECOMMIT)) return VirtualFree(address, size, type) != 0;
    // A decommit: what it takes off the title's own allocations (committed_bytes). Size 0 is the
    // whole allocation from its base.
    const uint64_t lo = size ? a & ~uint64_t{4095} : a, hi = size ? (a + size + 4095) & ~uint64_t{4095} : a + allocation_extent(a);
    const uint64_t before = committed_in(lo, hi - lo);
    if (!VirtualFree(address, size, type)) return false;
    note_map_event(kOpTitleDecommit, lo, hi - lo, 0, true);
    virtual_committed_.fetch_sub(static_cast<int64_t>(before) - static_cast<int64_t>(committed_in(lo, hi - lo)), std::memory_order_relaxed);
    return true;
  }
  if (auto it = regions_.find(a); it != regions_.end() && it->second.physical) {
    const uint64_t region_size = it->second.size;
    if (size && size != region_size) {
      SetLastError(ERROR_INVALID_PARAMETER);
      return false;
    }
    regions_.erase(it);
    note_physical(a, region_size, false);
    // Pages still mapped in it: unmapped first (release_physical), but the title's pointers into
    // it go on naming an address Windows may give out again (pengvin's #226 saw the same).
    uint64_t shown = 0;
    {
      auto v = views_.upper_bound(a);
      if (v != views_.begin() && std::prev(v)->first + std::prev(v)->second.size > a) --v;
      for (; v != views_.end() && v->first < a + region_size; ++v) {
        shown += (std::min(v->first + v->second.size, a + region_size) - std::max(v->first, a)) / kPage;
      }
    }
    note_map_event(shown ? kOpTitleReleaseShown : kOpTitleRelease, a, region_size, shown, true);
    if (shown) {
      const uint64_t n = ++releases_shown_;
      if (n <= 16 || (n & (n - 1)) == 0) {
        logf("memory: the title releases its physical-page reservation 0x%s +0x%s with %llu pages still mapped in it (unmapped "
             "first; %llu such releases so far)",
             hex(a).c_str(), hex(region_size).c_str(), static_cast<unsigned long long>(shown), static_cast<unsigned long long>(n));
      }
    }
    return release_physical(a, region_size);
  }
  const uint64_t extent = allocation_extent(a);
  if (size && size == extent) size = 0;  // the console accepts the allocation's own size
  const uint64_t held = committed_in(a, extent);
  if (!VirtualFree(address, size, type)) return false;
  note_map_event(kOpTitleRelease, a, extent, 0, true);
  virtual_committed_.fetch_sub(static_cast<int64_t>(held), std::memory_order_relaxed);
  if (extent) cut_regions(a, extent);
  return true;
}

bool TitleMemory::release_physical(uint64_t base, uint64_t size) {
  unmap(base, size);
  const uint64_t end = base + size;
  bool ok = true;
  for (uint64_t p = base; p < end;) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr(p), &mbi, sizeof mbi) != sizeof mbi) break;
    const uint64_t piece = reinterpret_cast<uint64_t>(mbi.BaseAddress);
    const uint64_t next = std::min(end, piece + mbi.RegionSize);
    if (mbi.State == MEM_RESERVE) {
      // Each split of the placeholder is a host allocation of its own; one reaching past the
      // reservation's edges is cut there first.
      if (reinterpret_cast<uint64_t>(mbi.AllocationBase) < p || piece + mbi.RegionSize > end) {
        VirtualFree(ptr(p), next - p, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
      }
      if (!VirtualFree(ptr(p), 0, MEM_RELEASE)) ok = false;
    } else if (mbi.State != MEM_FREE) {
      logf("memory: 0x%s in a physical-page reservation is neither a placeholder nor ours", hex(p).c_str());
      ok = false;
    }
    p = next;
  }
  return ok;
}

bool TitleMemory::protect(void* address, uint64_t size, uint32_t new_protect, uint32_t* old_protect) {
  // The page census's guards come off first: the title must not be told our protection as its old
  // one (run 217: it put a guard's PAGE_NOACCESS back after the guard was gone, and read there).
  if (!census_guard_.empty() && size) {
    const uint64_t a = reinterpret_cast<uint64_t>(address);
    std::shared_lock lock(mutex_);
    for (uint64_t page = a / kPage, last = (a + size - 1) / kPage; page <= last; ++page) {
      uint64_t at = 0;
      const View* v = view_at(page * kPage, &at);
      if (!v) continue;
      const uint64_t slot = v->first + (page * kPage - at) / kPage, bit = uint64_t{1} << (slot % 64);
      if (slot / 64 >= census_guard_.size()) continue;
      std::lock_guard g(census_lock_);
      if (!(std::atomic_ref<uint64_t>(census_guard_[slot / 64]).load() & bit)) continue;
      census_protect(slot, false, nullptr);
      std::atomic_ref<uint64_t>(census_guard_[slot / 64]).fetch_and(~bit);
      ++census_protected_;
    }
  }
  // So do the write watches' read-only ranges (reported written: the title changes the
  // protection to touch the memory).
  release_for_host_write(address, size);
  DWORD old = 0;
  const BOOL ok = VirtualProtect(address, size, host_protection(new_protect), &old);
  if (old_protect) *old_protect = old;
  return ok != 0;
}

uint64_t TitleMemory::xmem_flags(const void* address) const {
  const uint64_t a = reinterpret_cast<uint64_t>(address);
  {
    std::shared_lock lock(mutex_);
    uint64_t base = 0;
    if (const Region* r = region_at(a, &base)) return r->xmem_flags;
  }
  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(address, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT) return kXMemCpu;
  return 0;
}

bool TitleMemory::is_allocation(const void* address) const {
  std::shared_lock lock(mutex_);
  return regions_.count(reinterpret_cast<uint64_t>(address)) != 0;
}

// ---- physical pages ----

bool TitleMemory::ensure_pool() {
  if (section_) return true;
  capacity_ = std::min(options_.physical_bytes / kPage, kMaxPages);
  if (!capacity_) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return false;
  }
  // The committed pool comes on top of the console's budget, which stays whole in the lazy pool:
  // the game asks for most of its budget in one allocation (6.1 GiB of a Series S's 7.6 GiB),
  // which must fit even when its small batches sit in the lazy pool too. At most half the
  // budget, and never more than the cap leaves room for.
  uint64_t gpu_pages = std::min(options_.gpu_pool_bytes / kPage, capacity_ / 2);
  if (options_.commit_cap && gpu_pages * kPage > options_.commit_cap / 4) gpu_pages = options_.commit_cap / 4 / kPage;
  if (capacity_ + gpu_pages > kMaxPages) gpu_pages = kMaxPages - capacity_;
  lazy_pages_ = capacity_;
  capacity_ += gpu_pages;
  // Reserved only (pages commit as they are touched): its pages past lazy_pages_ back mirrored
  // committed-pool pages (mirrored_), so the whole pool's length.
  const uint64_t bytes = capacity_ * kPage;
  section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                static_cast<DWORD>(bytes >> 32), static_cast<DWORD>(bytes), nullptr);
  if (!section_) {
    logf("memory: cannot create the physical page pool of %s (error %lu)", format_bytes(bytes).c_str(), GetLastError());
    capacity_ = 0;
    return false;
  }
  if (gpu_pages) {
    const uint64_t gbytes = gpu_pages * kPage;
    gpu_section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                      static_cast<DWORD>(gbytes >> 32), static_cast<DWORD>(gbytes), nullptr);
    if (!gpu_section_) {
      logf("memory: no committed page pool of %s (error %lu); all pages commit on touch", format_bytes(gbytes).c_str(),
           GetLastError());
      capacity_ = lazy_pages_;
    }
  } else {
    capacity_ = lazy_pages_;
  }
  // Our own views of the sections (write_pages): address space only, the pages commit as written.
  lazy_view_ = static_cast<uint8_t*>(MapViewOfFile(section_, FILE_MAP_WRITE, 0, 0, bytes));
  gpu_view_ = capacity_ > lazy_pages_ ? static_cast<uint8_t*>(MapViewOfFile(gpu_section_, FILE_MAP_WRITE, 0, 0, (capacity_ - lazy_pages_) * kPage))
                                      : nullptr;
  if (!lazy_view_ || (capacity_ > lazy_pages_ && !gpu_view_)) {
    logf("memory: cannot map our view of the physical page pool (error %lu)", GetLastError());
    if (lazy_view_) UnmapViewOfFile(lazy_view_);
    if (gpu_view_) UnmapViewOfFile(gpu_view_);
    lazy_view_ = gpu_view_ = nullptr;
    if (gpu_section_) CloseHandle(gpu_section_);
    CloseHandle(section_);
    section_ = gpu_section_ = nullptr;
    capacity_ = lazy_pages_ = 0;
    return false;
  }
  allocated_.assign((capacity_ + 63) / 64, 0);
  committed_.assign((slot_end() + 63) / 64, 0);
  homed_.assign((slot_end() + 63) / 64, 0);
  first_commit_.assign(slot_end(), 0);
  if (GetEnvironmentVariableA("AMERICAS_PAGE_CENSUS", nullptr, 0)) {
    census_guard_.assign((slot_end() + 63) / 64, 0);
    census_by_address_.assign((slot_end() + 63) / 64, 0);
  }
  fresh_.assign((capacity_ + 63) / 64, 0);
  mirrored_.assign((capacity_ + 63) / 64, 0);
  lazy_slot_.resize(lazy_pages_);
  for (uint64_t i = 0; i < lazy_pages_; ++i) lazy_slot_[i] = static_cast<uint32_t>(i);
  lazy_page_of_ = lazy_slot_;
  home_gen_.assign(lazy_pages_, 0);
  {
    std::lock_guard index(slot_views_lock_);
    slot_views_.assign(slot_end(), {});
  }
  slot_of_.resize(capacity_ - lazy_pages_);
  owner_of_.resize(capacity_ - lazy_pages_);
  for (uint64_t k = 0; k < capacity_ - lazy_pages_; ++k) slot_of_[k] = owner_of_[k] = static_cast<uint32_t>(k);
  for (uint64_t i = lazy_pages_; i < capacity_; ++i) set_bit(committed_, i);  // committed with the section
  committed_count_ += capacity_ - lazy_pages_;
  logf("memory: physical page pool of %s (%llu pages of 64 KiB), %s of them committed for the GPU",
       format_bytes(capacity_ * kPage).c_str(), static_cast<unsigned long long>(capacity_),
       format_bytes((capacity_ - lazy_pages_) * kPage).c_str());
  return true;
}

uint64_t TitleMemory::slot(uint64_t index) const {
  if (index < lazy_pages_) return lazy_slot_[index];
  if (test_bit(mirrored_, index)) return capacity_ + (index - lazy_pages_);
  return lazy_pages_ + slot_of_[index - lazy_pages_];
}

HANDLE TitleMemory::section_of(uint64_t slot, uint64_t* offset) const {
  switch (slot_kind(slot)) {
    case 0:
      *offset = slot * kPage;
      return section_;
    case 1:
      *offset = (slot - lazy_pages_) * kPage;
      return gpu_section_;
    default:
      *offset = (slot - capacity_ + lazy_pages_) * kPage;
      return section_;
  }
}

HANDLE TitleMemory::gpu_pool_section() const {
  std::shared_lock lock(mutex_);
  return capacity_ > lazy_pages_ ? gpu_section_ : nullptr;
}

int64_t TitleMemory::pool_page_code(uint64_t index) const {
  // (`index` is a slot.) Mirrored slots are the lazy section's pages after its own.
  switch (slot_kind(index)) {
    case 0: return -2 - static_cast<int64_t>(index);
    case 1: return static_cast<int64_t>(index - lazy_pages_);
    default: return -2 - static_cast<int64_t>(index - capacity_ + lazy_pages_);
  }
}

HANDLE TitleMemory::lazy_pool_section(uint64_t* pages) const {
  std::shared_lock lock(mutex_);
  if (pages) *pages = capacity_;  // its own pages, then the mirrored ones'
  return section_;
}

uint64_t TitleMemory::gpu_pool_pages() const {
  std::shared_lock lock(mutex_);
  return capacity_ - lazy_pages_;
}

void TitleMemory::set_view_listener(ViewListener listener) {
  std::unique_lock lock(mutex_);
  listener_ = listener;
  if (!listener) return;
  for (const auto& [at, v] : views_) {
    listener(at, v.size / kPage, pool_page_code(v.first), slot_kind(v.first) == 2);
  }
}

bool TitleMemory::page_index(uint64_t number, uint64_t* index) const {
  if (number % kFramesPerPage || number < kFramesPerPage) return false;
  const uint64_t i = number / kFramesPerPage - 1;
  if (i >= capacity_ || !test_bit(allocated_, i)) return false;
  *index = i;
  return true;
}

bool TitleMemory::is_allocated_page(uint64_t number) const {
  std::shared_lock lock(mutex_);
  uint64_t i = 0;
  return page_index(number, &i);
}

bool TitleMemory::allocate_pages(uint64_t flags, uint64_t count, uint64_t* pages) {
  if (!count || !pages) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  std::unique_lock lock(mutex_);
  if (!ensure_pool()) return false;
  if (count > capacity_ - allocated_count_) {
    logf("memory: %llu physical pages asked for, %llu free", static_cast<unsigned long long>(count),
         static_cast<unsigned long long>(capacity_ - allocated_count_));
    ++refused_;
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return false;
  }
  // Pages without flag 0x100 (the game's small batches: descriptors, per-frame data) come from
  // the committed pool while it has room; the rest (the streaming heap) from the lazy pool. An
  // allocation of the committed pool may still be mirrored at its first mapping (place_fresh).
  uint64_t lo = 0, hi = lazy_pages_;
  uint64_t free_gpu = 0;
  if (!(flags & 0x100) && capacity_ > lazy_pages_) {
    for (uint64_t i = lazy_pages_; i < capacity_; ++i) free_gpu += !test_bit(allocated_, i);
    if (free_gpu >= count) lo = lazy_pages_, hi = capacity_;
  }
  uint64_t free_here = 0;
  if (hi == lazy_pages_) {
    for (uint64_t i = 0; i < lazy_pages_; i += 64) {
      for (uint64_t k = i; k < std::min(i + 64, lazy_pages_); ++k) free_here += !test_bit(allocated_, k);
    }
    if (free_here < count) {
      logf("memory: %llu physical pages asked for, %llu free in the pool for them", static_cast<unsigned long long>(count),
           static_cast<unsigned long long>(free_here));
      ++refused_;
      SetLastError(ERROR_NOT_ENOUGH_MEMORY);
      return false;
    }
  }
  uint64_t& hint = lo ? hint_gpu_ : hint_;
  uint64_t i = std::max(hint, lo), given = 0;
  // The whole request on one free run of the pool when there is one: a run is mapped as one view,
  // and the title's large buffers (its 174 MiB indirect/UAV buffer) reach the GPU through the pool
  // window only over consecutive pool pages. Otherwise the first free pages from the hint.
  if (count > 1) {
    auto find_run = [&](uint64_t from, uint64_t to) -> uint64_t {
      uint64_t run = 0;
      for (uint64_t k = from; k < to;) {
        if ((k & 63) == 0 && k + 64 <= to) {
          const uint64_t w = allocated_[k >> 6];
          if (w == ~uint64_t{0}) { run = 0; k += 64; continue; }
          if (w == 0) {
            run += 64;
            k += 64;
            if (run >= count) return k - run;
            continue;
          }
        }
        if (test_bit(allocated_, k)) run = 0;
        else if (++run == count) return k + 1 - count;
        ++k;
      }
      return UINT64_MAX;
    };
    uint64_t at = find_run(i, hi);
    if (at == UINT64_MAX && i > lo) at = find_run(lo, hi);
    if (at != UINT64_MAX) {
      for (uint64_t k = at; k < at + count; ++k) {
        set_bit(allocated_, k);
        pages[given++] = (k + 1) * kFramesPerPage;
      }
      i = at + count;
      if (lo) {
        for (uint64_t k = at; k < at + count; ++k) set_bit(fresh_, k);
        // Records of earlier allocations over these (freed) pages are stale.
        auto g = groups_.upper_bound(at);
        if (g != groups_.begin() && std::prev(g)->first + std::prev(g)->second.count > at) --g;
        while (g != groups_.end() && g->first < at + count) g = groups_.erase(g);
        groups_[at] = Group{count};
        normalize_group(at, count);
      }
    }
  }
  while (given < count) {
    if (i >= hi) i = lo;
    if ((i & 63) == 0 && i + 64 <= hi && allocated_[i >> 6] == ~uint64_t{0}) {
      i += 64;
      continue;
    }
    if (!test_bit(allocated_, i)) {
      set_bit(allocated_, i);
      if (i >= lazy_pages_) set_bit(fresh_, i);
      pages[given++] = (i + 1) * kFramesPerPage;
    }
    ++i;
  }
  hint = i;
  allocated_count_ += count;
  peak_ = std::max(peak_, allocated_count_.load());
  logf("memory: %s of physical pages (flags 0x%s), %s in use", format_bytes(count * kPage).c_str(), hex(flags).c_str(),
       format_bytes(allocated_count_ * kPage).c_str());
  return true;
}

bool TitleMemory::free_pages(uint64_t count, const uint64_t* pages) {
  if (!pages && count) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  std::unique_lock lock(mutex_);
  bool ok = true;
  for (uint64_t k = 0; k < count; ++k) {
    uint64_t i = 0;
    if (!page_index(pages[k], &i)) {
      ok = false;
      continue;
    }
    // Views still showing the page keep showing it until unmapped, as on the console. A card
    // page is given back: the GPU side keeps its tile as the page's copy while the page table
    // names the page.
    if (const uint64_t s = slot(i); !homed_.empty() && test_bit(homed_, s)) {
      clear_bit(homed_, s);
      --homed_count_;
      std::vector<std::pair<uint64_t, uint64_t>> views;
      cpu_views_of_slot(s, views);
      if (const CardHomes* homes = homes_.load(std::memory_order_acquire)) homes->moved(pool_page_code(s), false, views);
    }
    if (const uint64_t s = slot(i); s < slot_views_.size() && !slot_views_[s].empty()) {
      note_map_event(kOpTitleFreeShown, slot_views_[s].front(), kPage, s, true);
    }
    clear_bit(allocated_, i);
    clear_bit(fresh_, i);
    clear_bit(mirrored_, i);  // (its views keep their slots until unmapped)
    --allocated_count_;
    spare_none_ = false;  // its slot may be one a move can take
    idle_none_ = false;   // or one a fill can
  }
  if (!ok) SetLastError(ERROR_INVALID_PARAMETER);
  return ok;
}

void TitleMemory::swap_slots(uint64_t i, uint64_t j) {
  const uint64_t a = i - lazy_pages_, b = j - lazy_pages_;
  std::swap(slot_of_[a], slot_of_[b]);
  owner_of_[slot_of_[a]] = static_cast<uint32_t>(a);
  owner_of_[slot_of_[b]] = static_cast<uint32_t>(b);
  ++moved_;
}

// A new allocation's pages back on their own slots where earlier moves left them elsewhere:
// swapped with the slot's owner when that page is free or fresh too.
void TitleMemory::normalize_group(uint64_t start, uint64_t count) {
  for (uint64_t i = start; i < start + count; ++i) {
    const uint64_t want = i - lazy_pages_;
    if (slot_of_[want] == want) continue;
    const uint64_t j = lazy_pages_ + owner_of_[want];
    if (test_bit(allocated_, j) && !test_bit(fresh_, j)) continue;
    swap_slots(i, j);
  }
}

// Fresh pages of one allocation take its slots in the order of the title addresses they are
// mapped at: from the start of the reservation when the allocation fits there from it (the
// title maps an allocation into a reservation of its size, in parts and out of order), else
// from this mapping's start.
void TitleMemory::place_fresh(uint64_t address, const std::vector<uint64_t>& index) {
  const uint64_t count = index.size();
  if (!count || index[0] < lazy_pages_) return;
  auto g = groups_.upper_bound(index[0]);
  if (g == groups_.begin()) return;
  --g;
  const uint64_t start = g->first, n = g->second.count;
  if (index[0] >= start + n) return;
  // The whole reservation the title cut this piece from (it maps one allocation across pieces).
  uint64_t base = 0, region = 0, piece = 0, flags = 0;
  uint32_t cpu = 0, gpu = 0, caching = 0;
  if (const Region* r = region_at(address, &piece)) {
    base = r->origin, region = r->origin_size, flags = r->xmem_flags, cpu = r->cpu_protect, gpu = r->gpu_access, caching = r->caching;
  }
  if (test_bit(mirrored_, start)) return;
  if (g->second.anchor == UINT64_MAX && test_bit(fresh_, index[0])) {
    // The first mapping, every page fresh: an allocation mapped into a reservation larger than
    // itself is one the title places resources in by mapping its pages anywhere (its 297 MiB GPU
    // page heap, a page a call into 1.8 GiB); no slot order follows it, so the GPU sees it
    // through the mirror (mirrored_). One mapped into a reservation of its own size (the 185 MiB
    // view heap, whose GPU-written descriptors the native scan reads on the CPU) stays in the
    // committed pool, in its slots.
    if (region > n * kPage) {
      bool fresh = true;
      for (uint64_t i = start; i < start + n && fresh; ++i) fresh = test_bit(fresh_, i);
      if (fresh) {
        for (uint64_t i = start; i < start + n; ++i) set_bit(mirrored_, i);
        mirrored_count_ += n;
        logf("memory: %s of physical pages first mapped at 0x%s, in a reservation of %s (0x%s): shown to the GPU through the mirror",
             format_bytes(n * kPage).c_str(), hex(address).c_str(), format_bytes(region).c_str(), hex(base).c_str());
        return;
      }
    }
    g->second.anchor = region && address >= base && (address - base) / kPage + count <= n ? base : address;
  }
  const uint64_t anchor = g->second.anchor, moved = moved_;
  uint64_t stale = 0, outside = 0, busy = 0;
  for (uint64_t k = 0; anchor != UINT64_MAX && k < count; ++k) {
    const uint64_t i = index[k], at = address + k * kPage;
    if (i < start || i >= start + n || !test_bit(fresh_, i)) {
      ++stale;
      continue;
    }
    const uint64_t want = at >= anchor ? start + (at - anchor) / kPage : UINT64_MAX;
    if (want >= start + n) {
      ++outside;
      continue;
    }
    clear_bit(fresh_, i);  // placed (a page mapped twice in one call stays where it went first)
    if (slot(i) == want) continue;
    const uint64_t j = lazy_pages_ + owner_of_[want - lazy_pages_];
    if (!test_bit(fresh_, j)) {
      ++busy;
      continue;
    }
    swap_slots(i, j);
  }
  // The large allocations' mappings, the first ones (how the title maps them).
  static std::atomic<int> told{0};
  if (n >= 1024 && told.fetch_add(1, std::memory_order_relaxed) < 48) {
    logf("memory: %llu pages mapped at 0x%s: from page %llu of an allocation of %llu (anchor 0x%s; reservation 0x%s of %s, XMem flags 0x%s, "
         "CPU protection 0x%x, caching 0x%x, GPU access 0x%x); moved %llu, not fresh %llu, outside %llu, slot taken %llu",
         static_cast<unsigned long long>(count), hex(address).c_str(), static_cast<unsigned long long>(index[0] - start),
         static_cast<unsigned long long>(n), anchor == UINT64_MAX ? "none" : hex(anchor).c_str(), hex(base).c_str(),
         format_bytes(region).c_str(), hex(flags).c_str(), cpu, caching, gpu, static_cast<unsigned long long>(moved_ - moved),
         static_cast<unsigned long long>(stale), static_cast<unsigned long long>(outside), static_cast<unsigned long long>(busy));
  }
}

bool TitleMemory::commit_room_for(uint64_t fresh) {
  if (!fresh) return true;
  // What Windows has left to commit now (its commit limit less what every process committed, a
  // job's limit included), read at each commit: a limit taken at start goes stale as other
  // programs commit and let go (run 1215-1335 was refused at its start's 20.0 GiB with 23.7 GiB
  // free soon after and 5.8 GiB of RAM unused: video memory is charged to commit, not RAM). The
  // check only says so first (the log, the memory thread's breakdown, a memory trace): Windows
  // refuses the same commit itself.
  const uint64_t need = fresh * kPage;
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof status;
  const bool windows = !GlobalMemoryStatusEx(&status) || need <= status.ullAvailPageFile;
  const bool cap = !options_.commit_cap || private_commit() + (committed_count_ + fresh) * kPage <= options_.commit_cap;
  if (windows && cap) return true;
  if (!windows) {
    logf("memory: committing %s more would pass what Windows has left to commit, %s", format_bytes(need).c_str(),
         format_bytes(status.ullAvailPageFile).c_str());
  } else {
    logf("memory: committing %s more would pass the memory limit of %s", format_bytes(need).c_str(),
         format_bytes(options_.commit_cap).c_str());
  }
  SetEvent(memory_limit_event());
  dump_memory_trace_at_limit();
  SetLastError(ERROR_COMMITMENT_LIMIT);
  return false;
}

bool TitleMemory::map_view(uint64_t at, uint64_t pages, uint64_t first, bool same) {
  const uint64_t len = pages * kPage;
  // Make [at, at + len) a placeholder of its own; fails harmlessly when it already is one.
  auto t0 = std::chrono::steady_clock::now();
  VirtualFree(ptr(at), len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
  add_us(remap_us_[kRemapSplit], t0);
  t0 = std::chrono::steady_clock::now();
  uint64_t offset = 0;
  HANDLE section = section_of(first, &offset);
  void* view = placeholders().map_view(section, GetCurrentProcess(), ptr(at), offset, len, MEM_REPLACE_PLACEHOLDER,
                              PAGE_READWRITE, nullptr, 0);
  add_us(remap_us_[kRemapMap], t0);
  if (view != ptr(at)) {
    logf("memory: cannot map %s of physical pages at 0x%s (error %lu): not a placeholder?", format_bytes(len).c_str(),
         hex(at).c_str(), GetLastError());
    if (view) placeholders().unmap_view(GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER);
    return false;
  }
  views_[at] = View{len, first};
  if (!same) {
    std::lock_guard index(slot_views_lock_);
    for (uint64_t k = 0; k < pages && first + k < slot_views_.size(); ++k) slot_views_[first + k].push_back(at + k * kPage);
  }
  if (!same) note_view_slots(at, pages, first, true);
  t0 = std::chrono::steady_clock::now();
  if (!same && listener_) listener_(at, pages, pool_page_code(first), slot_kind(first) == 2);
  add_us(remap_us_[kRemapListener], t0);
  t0 = std::chrono::steady_clock::now();
  uint64_t low = views_low_.load(), high = views_high_.load();
  while (at < low && !views_low_.compare_exchange_weak(low, at)) {
  }
  while (at + len > high && !views_high_.compare_exchange_weak(high, at + len)) {
  }
  // Pages touched before show at once (commit belongs to the section) and get the reservation's
  // protection here; the others get it when first touched.
  const uint32_t protection = view_protection(at);
  if (protection != PAGE_READWRITE) {
    for (uint64_t k = 0; k < pages;) {
      if (!test_bit(committed_, first + k)) {
        ++k;
        continue;
      }
      uint64_t run = 1;
      while (k + run < pages && test_bit(committed_, first + k + run)) ++run;
      DWORD old = 0;
      if (!VirtualProtect(ptr(at + k * kPage), run * kPage, protection, &old)) {
        logf("memory: protection 0x%s for physical pages at 0x%s refused (error %lu)", hex(protection).c_str(),
             hex(at + k * kPage).c_str(), GetLastError());
      }
      k += run;
    }
  }
  add_us(remap_us_[kRemapProtect], t0);
  return true;
}

std::string TitleMemory::explain(uint64_t address, const std::function<std::string(uint64_t)>& describe) const {
  std::string text;
  bool known = false;
  const uint64_t page = address & ~(kPage - 1);
  std::shared_lock lock(mutex_, std::try_to_lock);
  if (lock.owns_lock()) {
    uint64_t base = 0, at = 0;
    if (const Region* r = region_at(address, &base)) {
      known = true;
      text += "\n    in the reservation 0x" + hex(base) + " +0x" + hex(r->size) + (r->physical ? " (physical pages)" : "");
      if (r->origin) text += ", cut from 0x" + hex(r->origin) + " +0x" + hex(r->origin_size);
    }
    if (const View* v = view_at(address, &at)) {
      known = true;
      const uint64_t s = v->first + (page - at) / kPage;
      static const char* const kKinds[] = {"lazy pool", "committed pool", "spare"};
      text += "\n    in our view 0x" + hex(at) + " +0x" + hex(v->size) + ", its page at slot " + std::to_string(s) + " (" +
              kKinds[slot_kind(s)] + "), " + (s < slot_end() && test_bit(committed_, s) ? "committed" : "not committed");
      if (!homed_.empty() && s < slot_end() && test_bit(homed_, s)) text += ", living on the card";
    } else if (known) {
      text += "\n    no physical page mapped there";
    }
  } else {
    text += "\n    (the memory lock is held: the reservation and view not looked up)";
  }
  // The history, newest first: entries still being written (n == 0) or overwritten are skipped.
  const uint64_t count = g_map_event_count.load(std::memory_order_acquire);
  const uint64_t now = GetTickCount64();
  int shown = 0;
  for (uint64_t k = 0; k < count && k < kMapEvents && shown < 12; ++k) {
    const uint64_t n = count - 1 - k;
    const MapEvent& e = g_map_events[n % kMapEvents];
    if (e.n.load(std::memory_order_acquire) != n + 1) continue;
    const MapEvent copy{.at = e.at, .size = e.size, .slot = e.slot, .rip = e.rip, .ms = e.ms, .op = e.op, .thread = e.thread};
    if (e.n.load(std::memory_order_acquire) != n + 1) continue;
    if (page + kPage <= copy.at || page >= copy.at + copy.size) continue;
    if (shown++ == 0) text += "\n    its page's mapping changes, newest first:";
    text += "\n      " + std::to_string(now >= copy.ms ? now - copy.ms : 0) + " ms before: " + map_op_name(copy.op) + " 0x" +
            hex(copy.at) + " +0x" + hex(copy.size);
    if (copy.op == kOpTitleMap || copy.op >= kOpOurMove) text += " (slot " + std::to_string(copy.slot) + ")";
    if (copy.op == kOpTitleReleaseShown) text += " (" + std::to_string(copy.slot) + " pages)";
    text += ", thread " + std::to_string(copy.thread);
    if (copy.rip) text += ", from " + describe(copy.rip);
  }
  return known || shown ? text : std::string();
}

uint32_t TitleMemory::view_protection(uint64_t at) const {
  uint64_t base = 0;
  const Region* r = region_at(at, &base);
  return r && r->cpu_protect ? r->cpu_protect : PAGE_READWRITE;
}

const TitleMemory::View* TitleMemory::view_at(uint64_t address, uint64_t* at) const {
  auto it = views_.upper_bound(address);
  if (it == views_.begin()) return nullptr;
  --it;
  if (address - it->first >= it->second.size) return nullptr;
  *at = it->first;
  return &it->second;
}

// Under the shared lock (or alone): the page is claimed in committed_ before it is committed, so
// two threads never commit one page; a thread that finds it claimed waits for the claimer's commit
// (or its claim given back). True once the page is committed.
bool TitleMemory::commit_page(uint64_t at, const View& view, uint64_t page, bool gate) {
  const uint64_t index = view.first + page;
  void* p = ptr(at + page * kPage);
  ++commits_in_flight_;
  for (;;) {
    if (claim_bit(committed_, index)) break;
    if (commits_in_flight_.load() == 1 && test_bit(committed_, index)) {
      // No commit but ours under way, the bit still set: its claimer committed the page.
      --commits_in_flight_;
      return !gate;
    }
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT) {
      --commits_in_flight_;
      return !gate;
    }
    if (!test_bit(committed_, index)) continue;  // its claim was given back: try ours
    SwitchToThread();
  }
  if (!commit_room_for(1) || !VirtualAlloc(p, kPage, MEM_COMMIT, gate ? PAGE_NOACCESS : PAGE_READWRITE)) {
    const DWORD error = GetLastError();
    clear_bit(committed_, index);
    --commits_in_flight_;
    if (error != ERROR_COMMITMENT_LIMIT) log_commit_failure(kPage, error);
    SetLastError(error);
    return false;
  }
  ++committed_count_;
  --commits_in_flight_;
  if (gate) return true;
  const uint32_t protection = view_protection(at);
  if (protection != PAGE_READWRITE) {
    DWORD old = 0;
    VirtualProtect(p, kPage, protection, &old);
  }
  return true;
}

bool TitleMemory::commit_on_fault(uint64_t address, uint64_t kind, uint64_t rip, const CONTEXT* context) {
  if (address < views_low_.load(std::memory_order_relaxed) || address >= views_high_.load(std::memory_order_relaxed)) {
    return false;
  }
  const int done = fault_in(address, kind, rip, context, true);
  if (done != 2) return done == 1;
  // A card page: back to RAM in a committed slot a move left, if there is one (fill_into_idle_slot);
  // else in its own slot, as before.
  if (const int filled = fill_into_idle_slot(address, rip, context); filled >= 0) return filled == 1;
  return fault_in(address, kind, rip, context, false) == 1;
}

// Under no lock: commit_on_fault's work under the lock (shared). 1 the access may run again, 0 a
// real fault; 2 (only with `reuse`) the page lives on the card and nothing was done.
int TitleMemory::fault_in(uint64_t address, uint64_t kind, uint64_t rip, const CONTEXT* context, bool reuse) {
  std::shared_lock lock(mutex_);
  uint64_t at = 0;
  const View* v = view_at(address, &at);
  if (!v) return false;
  const uint64_t page = (address - at) / kPage;
  const uint64_t slot = v->first + page;
  if (!census_guard_.empty() && census_fault(slot, kind, rip)) return true;
  const auto committed = [&] {
    // Claimed already: committed by another thread (the access can run again) or being committed
    // by one now (commit_page waits for it), or the page's protection refuses this access (a
    // real fault).
    MEMORY_BASIC_INFORMATION mbi;
    if (!commit_page(at, *v, page)) return false;
    return VirtualQuery(ptr(address), &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT && access_allowed(mbi.Protect, kind);
  };
  const bool homing = !homed_.empty();
  if (test_bit(committed_, slot) && !(homing && test_bit(homed_, slot))) return committed();
  if (reuse && homing && slot_kind(slot) == 0 && test_bit(homed_, slot) && !single_page_views(slot)) {
    // fill_into_idle_slot's rule, told here, before the lock is asked for alone: filled in place.
    ++refills_in_large_views_;
    reuse = false;
  }
  if (reuse && homing && slot_kind(slot) == 0 && test_bit(homed_, slot) && homes_.load(std::memory_order_acquire)) {
    // The card page's bytes read here, with the lock shared (the card read is slow), under its home
    // lock (no write half done) with its write count: fill_into_idle_slot uses them if none since.
    std::lock_guard home(home_lock(slot));
    if (test_bit(homed_, slot)) {
      if (!t_refill.bytes) t_refill.bytes.reset(new uint8_t[kPage]);
      t_refill.slot = slot;
      t_refill.gen = home_gen(slot);
      homes_.load(std::memory_order_acquire)->read(pool_page_code(slot), t_refill.bytes.get());
      return 2;
    }
  }
  // A page that may live on the card: decided under its home lock (write_card_page).
  std::unique_lock<std::mutex> home;
  if (homes_.load(std::memory_order_acquire)) home = std::unique_lock(home_lock(slot));
  if (homing && test_bit(homed_, slot)) return fill_from_card(at, *v, page, rip, context);
  if (test_bit(committed_, slot)) return committed();
  if (!commit_page(at, *v, page)) return false;
  // The page's first touch: whose (the census of what keeps pages off the card).
  const auto test = g_title_code_test.load(std::memory_order_acquire);
  const bool game = test && test(rip);
  note_first_commit(slot, game ? kByGame : kByUs);
  if (!game) first_commit_sites_.add(context);
  return true;
}

void TitleMemory::views_of_pages(const std::vector<uint64_t>& indices, std::vector<std::pair<uint64_t, uint64_t>>& out) const {
  out.clear();
  if (indices.empty()) return;
  // Not mutex_: the moves hold it over their unmaps and maps, and with it this call took 11.9 ms
  // (run slot-views). lazy_pages_ and capacity_ are set once, before any view.
  std::unique_lock index(slot_views_lock_);
  // The lazy section's pages as slots: its own are theirs, those after them mirrored slots (the
  // order stays sorted).
  std::vector<uint64_t> slots(indices);
  for (uint64_t& p : slots) {
    if (p >= lazy_pages_) p += capacity_ - lazy_pages_;
  }
  // Each slot's own views (slot_views_): the cost is the pages', not every view's (a walk of all of
  // them took 10 ms a call once moves had cut the views to 89,000: run one-home).
  std::vector<uint64_t> at;
  for (const uint64_t s : slots) {
    if (s < slot_views_.size()) at.insert(at.end(), slot_views_[s].begin(), slot_views_[s].end());
  }
  index.unlock();
  std::sort(at.begin(), at.end());
  for (const uint64_t from : at) {
    if (!out.empty() && out.back().second == from) {
      out.back().second += kPage;
    } else {
      out.emplace_back(from, from + kPage);
    }
  }
}

bool TitleMemory::commit_range(const void* address, uint64_t size) {
  const uint64_t a = reinterpret_cast<uint64_t>(address);
  if (!size || a + size <= views_low_.load(std::memory_order_relaxed) ||
      a >= views_high_.load(std::memory_order_relaxed)) {
    return true;
  }
  std::shared_lock lock(mutex_);
  const uint64_t end = a + size;
  auto it = views_.upper_bound(a);
  if (it != views_.begin() && std::prev(it)->first + std::prev(it)->second.size > a) --it;
  for (; it != views_.end() && it->first < end; ++it) {
    const uint64_t at = it->first;
    const uint64_t from = (std::max(a, at) - at) / kPage;
    const uint64_t to = (std::min(end, at + it->second.size) - at + kPage - 1) / kPage;
    for (uint64_t page = from; page < to; ++page) {
      const uint64_t slot = it->second.first + page;
      const bool homing = !homed_.empty();
      if (test_bit(committed_, slot) && !(homing && test_bit(homed_, slot))) continue;
      // A page on the card is filled from it (a kernel call writing part of it keeps the rest);
      // decided under its home lock (write_card_page).
      std::unique_lock<std::mutex> home;
      if (homes_.load(std::memory_order_acquire)) home = std::unique_lock(home_lock(slot));
      if (homing && test_bit(homed_, slot)) {
        if (!fill_from_card(at, it->second, page, 0)) return false;
        continue;
      }
      const bool fresh = !test_bit(committed_, slot);
      if (!commit_page(at, it->second, page)) return false;
      if (fresh) note_first_commit(slot, kByKernel);
    }
  }
  return true;
}

bool TitleMemory::in_physical_view(const void* address, uint32_t* protection) const {
  const uint64_t a = reinterpret_cast<uint64_t>(address);
  if (a < views_low_.load(std::memory_order_relaxed) || a >= views_high_.load(std::memory_order_relaxed)) return false;
  if (!protection && view_slots_ && a / kPage < kTableEntries) return view_slot_at(a) != 0;
  std::shared_lock lock(mutex_);
  uint64_t at = 0;
  if (!view_at(a, &at)) return false;
  if (protection) *protection = view_protection(at);
  return true;
}

void TitleMemory::unmap(uint64_t base, uint64_t size) {
  if (!size) return;
  const uint64_t end = base + size;
  auto it = views_.upper_bound(base);
  if (it != views_.begin() && std::prev(it)->first + std::prev(it)->second.size > base) --it;
  std::vector<std::pair<uint64_t, View>> hit;
  for (; it != views_.end() && it->first < end; ++it) hit.push_back(*it);
  for (const auto& [at, v] : hit) {
    views_.erase(at);
    // What goes: the pages of the view inside the range. Only they leave the slots' views, the
    // views' table and the listener; the parts outside it show the same slots at the same
    // addresses before and after (Windows unmaps a view whole, so they are mapped again, `same`).
    // Telling the listener the whole view went made every page cut out of a large view end the
    // ray-tracing structures and texture copies over all of it, and held the lock alone for it
    // (run 1216-1710: 0.7 ms a move, 4.6 ms a fill).
    const uint64_t cut = std::max(base, at), cut_end = std::min(end, at + v.size);
    const uint64_t cut_first = v.first + (cut - at) / kPage, cut_pages = (cut_end - cut) / kPage;
    {
      std::lock_guard index(slot_views_lock_);
      for (uint64_t k = 0; k < cut_pages && cut_first + k < slot_views_.size(); ++k) {
        std::vector<uint64_t>& l = slot_views_[cut_first + k];
        if (const auto found = std::find(l.begin(), l.end(), cut + k * kPage); found != l.end()) {
          *found = l.back();
          l.pop_back();
        }
      }
    }
    note_view_slots(cut, cut_pages, cut_first, false);
    auto t0 = std::chrono::steady_clock::now();
    if (listener_) listener_(cut, cut_pages, -1, false);
    add_us(remap_us_[kRemapListener], t0);
    t0 = std::chrono::steady_clock::now();
    placeholders().unmap_view(GetCurrentProcess(), ptr(at), MEM_PRESERVE_PLACEHOLDER);
    add_us(remap_us_[kRemapUnmap], t0);
    if (at < base || at + v.size > end) {
      ++remap_cuts_;
      note_map_event(kOpOurCut, at, v.size, v.first, false);
    }
    if (at < base) map_aligned_blocks(at, base, at, v.first);
    if (at + v.size > end) map_aligned_blocks(end, at + v.size, at, v.first);
  }
}

// The parts of a cut view mapped again (unmap), as the largest blocks aligned to their own size in
// pages. Windows unmaps a view whole, its time growing with the view's pages in RAM (about 6 us
// each in a lone process, 97 ms for a 1 GiB view all touched; a map is 2-20 us whatever its size),
// and every page of it the title touches again faults back in. Mapped again as one view, each
// later cut paid for all of it again (run 1216-1820: 18,130 cuts, Windows' unmaps 72 s); in
// aligned blocks a later cut redoes only the block it falls in, at most half the last one.
// (A view of its own for every lazy-pool page, run 1216-1839, moved that cost into the title's own
// maps: as much of Windows' time per storage request, and fewer requests done.)
void TitleMemory::map_aligned_blocks(uint64_t from, uint64_t to, uint64_t view_at, uint64_t view_first) {
  for (uint64_t at = from; at < to;) {
    const uint64_t page = at / kPage, left = (to - at) / kPage;
    uint64_t block = page ? (page & (~page + 1)) : (uint64_t{1} << 62);  // the alignment of `at`
    while (block > left) block >>= 1;
    map_view(at, block, view_first + (at - view_at) / kPage, true);
    ++remap_blocks_;
    at += block * kPage;
  }
}

void* TitleMemory::map_pages(void* address, uint64_t count, const uint64_t* pages) {
  const uint64_t a = reinterpret_cast<uint64_t>(address);
  if (a % kPage || count > (uint64_t{1} << 40) / kPage) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return nullptr;
  }
  if (!count) return address;
  std::unique_lock lock(mutex_);
  ++map_calls_;
  // The title's map and unmap calls hold the lock alone: their time, beside the moves' and fills'.
  struct Held {
    std::atomic<uint64_t>& us;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~Held() { add_us(us, t0); }
  } held{pages ? title_maps_us_ : title_unmaps_us_};
  (pages ? title_map_pages_ : title_unmap_pages_) += count;
  ++(pages ? title_map_calls_ : title_unmap_calls_);
  static const bool traced = GetEnvironmentVariableA("AMERICAS_TRACE_MAPS", nullptr, 0) != 0;  // (once: every map call asked)
  if (traced) {
    logf("memory: map %s %llu pages at 0x%s", pages ? "in" : "out", static_cast<unsigned long long>(count), hex(a).c_str());
  }
  if (!pages) {
    note_map_event(kOpTitleUnmap, a, count * kPage, 0, true);
    unmap(a, count * kPage);
    return address;
  }
  std::vector<uint64_t> index(count);
  for (uint64_t k = 0; k < count; ++k) {
    if (!page_index(pages[k], &index[k])) {
      logf("memory: XMemMapPhysicalPages at 0x%s: page 0x%s is not allocated", hex(a).c_str(), hex(pages[k]).c_str());
      ++refused_;
      SetLastError(ERROR_INVALID_PARAMETER);
      return nullptr;
    }
  }
  unmap(a, count * kPage);
  place_fresh(a, index);
  std::vector<uint64_t> at(count);
  for (uint64_t k = 0; k < count; ++k) {
    at[k] = slot(index[k]);
    if (index[k] >= lazy_pages_) clear_bit(fresh_, index[k]);
  }
  uint64_t runs = 0;
  for (uint64_t k = 0; k < count;) {
    uint64_t run = 1;
    while (k + run < count && at[k + run] == at[k] + run && slot_kind(at[k]) == slot_kind(at[k + run])) ++run;
    if (!map_view(a + k * kPage, run, at[k])) {
      unmap(a, k * kPage);
      ++refused_;
      return nullptr;
    }
    k += run;
    ++runs;
  }
  note_map_event(kOpTitleMap, a, count * kPage, at[0], true);
  // Large mappings in parts of the committed pool: the GPU reaches such a range through the pool
  // window only up to the first break.
  static std::atomic<int> told{0};
  if (runs > 1 && count >= 64 && slot_kind(at[0]) == 1 && told.fetch_add(1, std::memory_order_relaxed) < 16) {
    std::string parts;
    for (uint64_t k = 0, shown = 0; k < count && shown < 6; ++shown) {
      uint64_t run = 1;
      while (k + run < count && at[k + run] == at[k] + run) ++run;
      parts += (shown ? ", " : "") + std::to_string(k) + "+" + std::to_string(run) + " at slot " + std::to_string(at[k] - lazy_pages_);
      k += run;
    }
    logf("memory: %llu committed-pool pages mapped at 0x%s in %llu runs (%s)", static_cast<unsigned long long>(count),
         hex(a).c_str(), static_cast<unsigned long long>(runs), parts.c_str());
  }
  return address;
}

void TitleMemory::gpu_pages_at(uint64_t address, uint64_t count, int64_t* out) const {
  if (view_slots_ && (address + count * kPage) / kPage <= kTableEntries) {
    for (uint64_t k = 0; k < count; ++k) {
      const uint64_t slot = view_slot_at(address + k * kPage);
      out[k] = slot ? pool_page_code(slot - 1) : -1;
    }
    return;
  }
  std::shared_lock lock(mutex_);
  for (uint64_t k = 0; k < count; ++k) {
    uint64_t at = 0;
    const uint64_t a = address + k * kPage;
    const View* v = view_at(a, &at);
    const uint64_t index = v ? v->first + (a - at) / kPage : 0;
    out[k] = v ? pool_page_code(index) : -1;
  }
}

bool TitleMemory::map_pages_scatter(void* const* addresses, uint64_t count, const uint64_t* pages) {
  if (!addresses && count) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  for (uint64_t k = 0; k < count; ++k) {
    const uint64_t page = pages ? pages[k] : 0;
    if (!map_pages(addresses[k], 1, page ? &page : nullptr)) return false;
  }
  return true;
}


bool TitleMemory::write_pages(const uint64_t* pages, uint64_t page_count, uint64_t offset, const uint8_t* data,
                              uint64_t size) {
  if (!size) return true;
  if (!pages || offset > page_count * kPage || size > page_count * kPage - offset) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  const uint64_t first = offset / kPage, last = (offset + size - 1) / kPage;
  std::vector<uint64_t> index(last - first + 1), page(index.size());
  std::vector<int64_t> codes(index.size());
  // Card homes (CardHomes): a lazy-section page whose RAM page was never committed goes to the
  // card, if the GPU side takes it; the others are committed and written here.
  const CardHomes* homes = homes_.load(std::memory_order_acquire);
  std::vector<uint8_t> card(index.size(), 0);
  // Where page k's bytes lie in `data`, and how many.
  const auto part = [&](size_t k, uint64_t* within, uint64_t* done) {
    *within = k ? 0 : offset % kPage;
    *done = k ? kPage - offset % kPage + (k - 1) * kPage : 0;
    return std::min(kPage - *within, size - *done);
  };
  {
    std::shared_lock lock(mutex_);
    for (uint64_t k = first; k <= last; ++k) {
      if (!page_index(pages[k], &page[k - first])) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
      }
      // Written: no longer fresh, so its slot stays (place_fresh moves fresh pages only) and the
      // copy below may run outside the lock.
      if (page[k - first] >= lazy_pages_) clear_bit(fresh_, page[k - first]);
      index[k - first] = slot(page[k - first]);  // (slots from here on)
    }
    for (size_t k = 0; k < index.size(); ++k) codes[k] = pool_page_code(index[k]);
  }
  // The card pages first, page by page under the lock (shared: a view mapped or unmapped meanwhile
  // is told by the listener, the GPU side knowing the page is homed already); those it has no card
  // page for are written to RAM with the rest.
  if (homes) {
    std::vector<size_t> in_ram;
    for (size_t k = 0; k < index.size(); ++k) {
      uint64_t within = 0, done = 0;
      const uint64_t n = part(k, &within, &done);
      std::shared_lock lock(mutex_);
      // The page's slot now: a fill (fill_into_idle_slot, under the lock alone) may have taken it
      // off the card since the slots were read, its old slot a free page's from then on. Written
      // there, the bytes homed the free page and the page itself never had them (run
      // 1218-1751-objtable: the title's object read as zeros at game+0x4e8b4be, 0 ms after a fill).
      if (const uint64_t s = slot(page[k]); s != index[k]) {
        index[k] = s;
        codes[k] = pool_page_code(s);
      }
      card[k] = write_card_page(homes, index[k], within, data + done, n, true);
      if (!card[k] && slot_kind(index[k]) == 0 && test_bit(committed_, index[k])) in_ram.push_back(k);
    }
    // One home (memory-plan.md 11, the move): a lazy page in RAM goes to the card, under the lock
    // alone (its views change), all of this write's at once.
    // The GPU side busy (its lock held by the upkeep): the lock let go, waited for with none held,
    // and tried again; past a few tries the page stays in RAM this time.
    for (int tries = 0; !in_ram.empty(); ++tries) {
      std::vector<size_t> busy;
      {
        std::unique_lock lock(mutex_);
        const auto held = std::chrono::steady_clock::now();
        for (const size_t k : in_ram) {
          uint64_t within = 0, done = 0;
          const uint64_t n = part(k, &within, &done);
          const int moved = move_to_card(homes, page[k], within, data + done, n, &index[k]);
          if (moved < 0) busy.push_back(k);
          card[k] = moved > 0;
          codes[k] = pool_page_code(index[k]);
        }
        moves_held_us_ += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - held).count());
        ++move_batches_;
      }
      moves_busy_ += busy.size();
      if (busy.empty() || tries == 3) {
        moves_busy_gave_up_ += busy.size();
        break;
      }
      homes->wait();
      in_ram = std::move(busy);
    }
  }
  std::vector<uint64_t> ram;
  for (size_t k = 0; k < index.size(); ++k) {
    if (!card[k]) ram.push_back(index[k]);
  }
  if (!ram.empty()) {
    std::shared_lock lock(mutex_);
    uint64_t fresh = 0;
    for (uint64_t i : ram) fresh += !test_bit(committed_, i);
    if (!commit_room_for(fresh)) return false;
    // Pages new to commit, committed through our view (the section's page, for every view).
    // A page another thread claimed may still be under way: committed through ours too then (a
    // commit of a committed page changes nothing).
    ++commits_in_flight_;
    for (uint64_t i : ram) {
      if (slot_kind(i) != 1) ++ram_writes_by_[i < first_commit_.size() ? std::atomic_ref<uint8_t>(first_commit_[i]).load() : 0];
      const bool claimed = claim_bit(committed_, i);
      if (claimed) note_first_commit(i, kByStorage);
      if (!claimed && (slot_kind(i) == 1 || commits_in_flight_.load() == 1)) continue;
      if (!VirtualAlloc(host_view_of(i), kPage, MEM_COMMIT, PAGE_READWRITE)) {
        const DWORD error = GetLastError();
        if (claimed) clear_bit(committed_, i);
        --commits_in_flight_;
        log_commit_failure(kPage, error);
        SetLastError(error);
        return false;
      }
      if (claimed) ++committed_count_;
    }
    --commits_in_flight_;
  }
  // The RAM pages' copies outside the lock (they are large), page by page through our views. A lazy
  // page's under the lock (shared): another storage thread may have moved it to the card meanwhile
  // (move_to_card, under the lock alone), its old slot then another page's; its bytes go where the
  // page is now.
  for (size_t k = 0; k < index.size(); ++k) {
    if (card[k]) continue;
    uint64_t within = 0, done = 0;
    const uint64_t n = part(k, &within, &done);
    if (slot_kind(index[k]) != 0) {
      std::memcpy(host_view_of(index[k]) + within, data + done, n);
      continue;
    }
    std::shared_lock lock(mutex_);
    if (const uint64_t s = slot(page[k]); s != index[k]) {
      index[k] = s;
      codes[k] = pool_page_code(s);
      if (homes && write_card_page(homes, s, within, data + done, n, true)) continue;
      if (!commit_slot(s)) return false;
    }
    std::memcpy(host_view_of(index[k]) + within, data + done, n);
  }
  if (pages_written_) pages_written_(codes.data(), codes.size());
  if (!census_guard_.empty() && !ram.empty()) census_guard(ram, false);
  return true;
}

// Under the lock (shared): a storage write's RAM page committed through our view, if it is not (as
// write_pages commits its pages: a page another thread claimed may still be under way, so it is
// committed through ours too then).
bool TitleMemory::commit_slot(uint64_t s) {
  const bool fresh = !test_bit(committed_, s);
  if (fresh && !commit_room_for(1)) return false;
  ++commits_in_flight_;
  const bool claimed = claim_bit(committed_, s);
  if (claimed) note_first_commit(s, kByStorage);
  if ((claimed || commits_in_flight_.load() != 1) && !VirtualAlloc(host_view_of(s), kPage, MEM_COMMIT, PAGE_READWRITE)) {
    const DWORD error = GetLastError();
    if (claimed) clear_bit(committed_, s);
    --commits_in_flight_;
    log_commit_failure(kPage, error);
    SetLastError(error);
    return false;
  }
  if (claimed) ++committed_count_;
  --commits_in_flight_;
  return true;
}

// Under the lock alone. A free lazy page for a move to swap with: its slot never committed (every
// access through a view of it faults), not on the card, in no view. From where the last search
// stopped; none found is remembered until a page is freed.
uint64_t TitleMemory::free_page_with_fresh_slot() {
  if (spare_none_ || !lazy_pages_) return UINT64_MAX;
  for (uint64_t n = 0; n < lazy_pages_; ++n) {
    const uint64_t j = (spare_hint_ + n) % lazy_pages_;
    if ((j & 63) == 0 && j + 64 <= lazy_pages_ && allocated_[j >> 6] == ~uint64_t{0}) {
      n += 63;
      continue;
    }
    if (test_bit(allocated_, j)) continue;
    const uint64_t s = lazy_slot_[j];
    if (test_bit(committed_, s) || test_bit(homed_, s) || !slot_views_[s].empty()) continue;
    spare_hint_ = j + 1;
    return j;
  }
  spare_none_ = true;
  return UINT64_MAX;
}

bool TitleMemory::single_page_views(uint64_t slot) const {
  if (slot >= slot_views_.size()) return false;
  for (const uint64_t view : slot_views_[slot]) {
    uint64_t start = 0;
    const View* w = view_at(view, &start);
    if (!w || w->size != kPage) return false;
  }
  return true;
}

uint64_t TitleMemory::free_page_with_idle_slot() {
  if (idle_none_ || !lazy_pages_) return UINT64_MAX;
  for (uint64_t n = 0; n < lazy_pages_; ++n) {
    const uint64_t j = (idle_hint_ + n) % lazy_pages_;
    if ((j & 63) == 0 && j + 64 <= lazy_pages_ && allocated_[j >> 6] == ~uint64_t{0}) {
      n += 63;
      continue;
    }
    if (test_bit(allocated_, j)) continue;
    const uint64_t s = lazy_slot_[j];
    if (!test_bit(committed_, s) || test_bit(homed_, s) || !slot_views_[s].empty()) continue;
    idle_hint_ = j + 1;
    return j;
  }
  idle_none_ = true;
  return UINT64_MAX;
}

int TitleMemory::fill_into_idle_slot(uint64_t address, uint64_t rip, const CONTEXT* context) {
  const CardHomes* homes = homes_.load(std::memory_order_acquire);
  if (!homes || !homes->give_back) return -1;
  // The lock alone, not waited for: the faulting thread may hold it shared already.
  std::unique_lock lock(mutex_, std::try_to_lock);
  for (int k = 0; k < 64 && !lock.owns_lock(); ++k) {
    SwitchToThread();
    if (lock.try_lock()) break;
  }
  if (!lock.owns_lock()) {
    ++refills_busy_;
    return -1;
  }
  const auto held = std::chrono::steady_clock::now();
  auto t0 = held;
  uint64_t at = 0;
  const View* v = view_at(address, &at);
  if (!v) return 0;
  const uint64_t from = v->first + (address - at) / kPage;
  // Filled meanwhile by another thread's fault: the caller's way finds it in RAM.
  if (slot_kind(from) != 0 || !test_bit(homed_, from)) return -1;
  // Only a page a move took to the card (its views cut to one page each, and its RAM slot left idle
  // with a free page): a page storage homed while never touched sits in the title's large views,
  // and cutting it out maps all of a view again (run 1216-1710: 5 ms a fill, 35 s of the lock
  // held alone in 8 minutes); its fill in its own slot is its first commit, and leaves no slot idle.
  if (!single_page_views(from)) return -1;
  const uint64_t j = free_page_with_idle_slot();
  add_us(refill_us_[0], t0);
  if (j == UINT64_MAX) {
    ++refills_no_slot_;
    return -1;
  }
  t0 = std::chrono::steady_clock::now();
  const uint64_t to = lazy_slot_[j], index = lazy_page_of_[from];
  // The card page's bytes into `to`'s RAM page: those read before the lock if no write came since,
  // else read now (by the GPU side, under its lock). Then entries naming `from` name `to`: the GPU
  // side's next flush uploads `to` from RAM, after the bytes are there.
  const bool read_before = t_refill.slot == from && t_refill.bytes && t_refill.gen == home_gen(from);
  if (read_before) std::memcpy(host_view_of(to), t_refill.bytes.get(), kPage);
  t_refill.slot = UINT64_MAX;
  std::vector<std::pair<uint64_t, uint64_t>> cpu_views;
  cpu_views_of_slot(from, cpu_views);
  const int given = homes->give_back(pool_page_code(from), pool_page_code(to), read_before ? nullptr : host_view_of(to), cpu_views);
  add_us(refill_us_[1], t0);
  if (given <= 0) {
    ++(given < 0 ? refills_busy_ : refills_refused_);
    return -1;
  }
  t0 = std::chrono::steady_clock::now();
  clear_bit(homed_, from);
  --homed_count_;
  lazy_slot_[index] = static_cast<uint32_t>(to);
  lazy_slot_[j] = static_cast<uint32_t>(from);
  lazy_page_of_[to] = static_cast<uint32_t>(index);
  lazy_page_of_[from] = static_cast<uint32_t>(j);
  spare_none_ = false;  // `from`, never committed, is free page j's now: a move can take it
  // The page's views mapped from `to` (with their reservation's protection: the page is committed).
  // The bytes there do not change: what reads them (ray-tracing structures, texture copies) is not
  // told the memory went, and the views' entries were set by give_back (remapping_same_bytes).
  const std::vector<uint64_t> views = slot_views_[from];  // (a copy: unmap changes the list)
  t_same_bytes = true;
  for (const uint64_t view : views) {
    note_map_event(kOpOurFillSlot, view, kPage, to, false);
    unmap(view, kPage);
    if (!map_view(view, 1, to)) logf("memory: a view of a page back from the card was not mapped again at 0x%s", hex(view).c_str());
  }
  t_same_bytes = false;
  add_us(refill_us_[2], t0);
  refills_read_before_ += read_before;
  const auto test = g_title_code_test.load(std::memory_order_acquire);
  const bool game = test && test(rip);
  ++fills_[game ? 1 : 0];
  if (!game) fill_sites_.add(context);
  ++refills_;
  refills_held_us_ += static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - held).count());
  return 1;
}

int TitleMemory::move_to_card(const CardHomes* homes, uint64_t index, uint64_t within, const uint8_t* data, uint64_t n, uint64_t* slot_now) {
  // Where the page is now: another storage thread's move may have taken it to the card already
  // (then this write goes there), or the title freed it meanwhile (its bytes go to RAM, as before).
  if (index >= lazy_pages_ || !test_bit(allocated_, index)) return false;
  const uint64_t from = lazy_slot_[index];
  *slot_now = from;
  if (test_bit(homed_, from) || !test_bit(committed_, from)) return write_card_page(homes, from, within, data, n, true);
  using clock = std::chrono::steady_clock;
  const auto us = [](clock::time_point a, clock::time_point b) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count());
  };
  const auto t0 = clock::now();
  const uint64_t j = free_page_with_fresh_slot();
  const auto t1 = clock::now();
  move_part_us_[0] += us(t0, t1);
  if (j == UINT64_MAX) {
    ++moves_no_slot_;
    return false;
  }
  const uint64_t to = lazy_slot_[j];
  // The whole page: the RAM page's bytes with the write's over them (a write of all of it reads none).
  const bool whole = within == 0 && n == kPage;
  thread_local std::unique_ptr<uint8_t[]> bytes;
  const uint8_t* page_bytes = data;
  if (!whole) {
    if (!bytes) bytes.reset(new uint8_t[kPage]);
    std::memcpy(bytes.get(), host_view_of(from), kPage);
    std::memcpy(bytes.get() + within, data, n);
    page_bytes = bytes.get();
  }
  const int moved = homes->move(pool_page_code(from), pool_page_code(to), page_bytes, whole);
  const auto t2 = clock::now();
  move_part_us_[1] += us(t1, t2);
  if (moved <= 0) {
    if (moved == 0) ++moves_refused_;
    return moved;
  }
  set_bit(homed_, to);
  ++homed_count_;
  home_written(to);
  ++homed_written_;
  homed_bytes_written_ += n;
  lazy_slot_[index] = static_cast<uint32_t>(to);
  lazy_slot_[j] = static_cast<uint32_t>(from);
  lazy_page_of_[to] = static_cast<uint32_t>(index);
  lazy_page_of_[from] = static_cast<uint32_t>(j);
  idle_none_ = false;  // `from`, committed, is free page j's now: a fill can take it
  *slot_now = to;
  // Its views mapped from the new slot, page by page (cut around it): every CPU access faults now,
  // whatever any protection says, and fill_from_card brings the page back. The census's guard on
  // the old slot goes with its views.
  if (!census_guard_.empty() && from / 64 < census_guard_.size()) {
    std::atomic_ref<uint64_t>(census_guard_[from / 64]).fetch_and(~(uint64_t{1} << (from % 64)));
  }
  std::vector<std::pair<uint64_t, uint64_t>> views;
  for (const uint64_t at : slot_views_[from]) views.emplace_back(at, 0);  // (a copy: unmap changes the list)
  // The views' entries are the GPU side's to set (moved, below), not the view listener's: it would
  // take the GPU side's locks with this lock held alone (remapping_same_bytes).
  t_same_bytes = true;
  for (auto& [at, end] : views) {
    note_map_event(kOpOurMove, at, kPage, to, false);
    unmap(at, kPage);
    if (!map_view(at, 1, to)) logf("memory: a view of a page moved to the card was not mapped again at 0x%s", hex(at).c_str());
    end = at + kPage;
  }
  t_same_bytes = false;
  homes->moved(pool_page_code(to), true, views);
  const auto t3 = clock::now();
  move_part_us_[2] += us(t2, t3);
  // The old slot's RAM given back (the probe: VirtualUnlock on every view of it, then MEM_RESET; the
  // title's views of it are gone, the GPU side let its mirror's page go): its commit stays, for the
  // free page that now has it.
  uint8_t* old_page = host_view_of(from);
  VirtualUnlock(old_page, kPage);
  VirtualAlloc(old_page, kPage, MEM_RESET, PAGE_READWRITE);
  move_part_us_[3] += us(t3, clock::now());
  ++moves_;
  return true;
}

// Under the lock. The title's CPU-only views of `slot`: views of the mirror's slots (kind 2) are
// the GPU's too, and their entries are there already (the listener's gpu_view).
void TitleMemory::cpu_views_of_slot(uint64_t slot, std::vector<std::pair<uint64_t, uint64_t>>& out) const {
  out.clear();
  if (slot_kind(slot) != 0 || slot >= slot_views_.size()) return;
  for (const uint64_t page_at : slot_views_[slot]) out.emplace_back(page_at, page_at + kPage);
  std::sort(out.begin(), out.end());
}

bool TitleMemory::write_card_page(const CardHomes* homes, uint64_t slot, uint64_t within, const uint8_t* data, uint64_t n, bool may_home) {
  if (slot_kind(slot) == 1) return false;
  std::lock_guard home(home_lock(slot));
  const bool homed = test_bit(homed_, slot);
  if (!homed && (!may_home || test_bit(committed_, slot))) return false;
  const int64_t code = pool_page_code(slot);
  std::vector<std::pair<uint64_t, uint64_t>> views;
  if (!homes->write(code, within, data, n)) {
    // A card page the GPU side no longer has (its device lost): the page goes to RAM.
    if (homed) {
      clear_bit(homed_, slot);
      --homed_count_;
      cpu_views_of_slot(slot, views);
      homes->moved(code, false, views);
    }
    return false;
  }
  if (!homed) {
    set_bit(homed_, slot);
    ++homed_count_;
    cpu_views_of_slot(slot, views);
    homes->moved(code, true, views);
  }
  home_written(slot);
  ++homed_written_;
  homed_bytes_written_ += n;
  return true;
}

void TitleMemory::write_to_card(uint64_t address, const uint8_t* data, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>& left) {
  left.clear();
  if (!size) return;
  const CardHomes* homes = homes_.load(std::memory_order_acquire);
  if (!homes || address < views_low_.load(std::memory_order_relaxed) || address + size > views_high_.load(std::memory_order_relaxed)) {
    left.emplace_back(0, size);
    return;
  }
  const uint64_t first = address / kPage, last = (address + size - 1) / kPage;
  std::vector<uint64_t> slots(last - first + 1);
  {
    std::shared_lock lock(mutex_);
    for (uint64_t k = 0; k < slots.size(); ++k) {
      uint64_t at = 0;
      const View* v = view_at((first + k) * kPage, &at);
      if (!v) {
        left.emplace_back(0, size);
        return;
      }
      slots[k] = v->first + ((first + k) * kPage - at) / kPage;
    }
  }
  uint64_t done = 0, within = address % kPage;
  for (uint64_t k = 0; k < slots.size(); ++k) {
    const uint64_t n = std::min(kPage - within, size - done);
    bool card = false;
    {
      // A page never touched stays for RAM: the game's code reads most pages written to addresses
      // (run 215 homed them all: it brought 16,331 of 27,000 back, 2 ms each).
      std::shared_lock lock(mutex_);
      // The slot read again under this lock: a fill or a move since may have given the one read
      // above to another page (as write_pages).
      uint64_t at = 0;
      if (const View* v = view_at((first + k) * kPage, &at)) {
        slots[k] = v->first + ((first + k) * kPage - at) / kPage;
        card = write_card_page(homes, slots[k], within, data + done, n, false);
      }
    }
    if (!card) {
      if (!left.empty() && left.back().second == done) {
        left.back().second += n;
      } else {
        left.emplace_back(done, done + n);
      }
    }
    done += n;
    within = 0;
  }
}

bool TitleMemory::no_ram_page(uint64_t address) const {
  if (address < views_low_.load(std::memory_order_relaxed) || address >= views_high_.load(std::memory_order_relaxed)) return false;
  uint64_t s = 0;
  if (view_slots_ && address / kPage < kTableEntries) {
    s = view_slot_at(address);
    if (!s) return false;
    --s;
  } else {
    std::shared_lock lock(mutex_);
    uint64_t at = 0;
    const View* v = view_at(address, &at);
    if (!v) return false;
    s = v->first + (address - at) / kPage;
  }
  if (s < homed_.size() * 64 && test_bit(homed_, s)) return true;
  return slot_kind(s) != 1 && !test_bit(committed_, s);
}

bool TitleMemory::card_homed(uint64_t address) const {
  if (homed_count_.load(std::memory_order_relaxed) == 0) return false;
  if (address < views_low_.load(std::memory_order_relaxed) || address >= views_high_.load(std::memory_order_relaxed)) return false;
  if (view_slots_ && address / kPage < kTableEntries) {
    const uint64_t s = view_slot_at(address);
    return s && test_bit(homed_, s - 1);
  }
  std::shared_lock lock(mutex_);
  uint64_t at = 0;
  const View* v = view_at(address, &at);
  return v && test_bit(homed_, v->first + (address - at) / kPage);
}

bool TitleMemory::card_homed_any(uint64_t address, uint64_t size) const {
  if (!size || homed_count_.load(std::memory_order_relaxed) == 0) return false;
  for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last; ++page) {
    if (card_homed(page * kPage)) return true;
  }
  return false;
}

// Under the shared lock and the page's home lock: the access faulted on a card-homed page (its RAM
// page uncommitted). A commit shows the page in every view of it at once (a section's pages have
// no protection of their own before it), so before, another thread's access between the commit
// and the copy read zeros: the title's objects at page bases read a null vtable (run 1218-1241,
// game+0x10823c `call [rax]`; issue #23). Now the page is committed through the faulting view
// with no access, the title's other views of it lose theirs, the bytes go in through our own view,
// and then the views get their protection back, before the page stops being on the card: an
// access meanwhile faults, waits here for the home lock, finds the page in RAM and runs again.
bool TitleMemory::fill_from_card(uint64_t at, const View& view, uint64_t page, uint64_t rip, const CONTEXT* context) {
  const uint64_t slot = view.first + page;
  const CardHomes* homes = homes_.load(std::memory_order_acquire);
  if (!homes) return false;
  thread_local std::unique_ptr<uint8_t[]> bytes;
  if (!bytes) bytes.reset(new uint8_t[kPage]);
  const int64_t code = pool_page_code(slot);
  homes->read(code, bytes.get());
  const uint64_t gate = at + page * kPage;
  note_map_event(kOpOurFillInPlace, gate, kPage, slot, false);
  if (!commit_page(at, view, page, true)) return false;
  std::vector<std::pair<uint64_t, uint64_t>> views;
  cpu_views_of_slot(slot, views);
  DWORD old = 0;
  bool aliased = false;
  for (const auto& [from, end] : views) {
    if (from == gate) continue;
    VirtualProtect(ptr(from), kPage, PAGE_NOACCESS, &old);
    aliased = true;
  }
  fills_aliased_ += aliased;
  std::memcpy(host_view_of(slot), bytes.get(), kPage);
  VirtualProtect(ptr(gate), kPage, view_protection(gate), &old);
  for (const auto& [from, end] : views) {
    if (from != gate) VirtualProtect(ptr(from), kPage, view_protection(from), &old);
  }
  clear_bit(homed_, slot);
  --homed_count_;
  homes->moved(code, false, views);
  const auto test = g_title_code_test.load(std::memory_order_acquire);
  const bool game = test && test(rip);
  ++fills_[game ? 1 : 0];
  note_first_commit(slot, kByFill);
  if (!game) fill_sites_.add(context);
  return true;
}

// A site is its two addresses; the slot is claimed by its first (a slot whose parent is not yet
// written is skipped by others until it is).
void TitleMemory::Sites::add(uint64_t rip, uint64_t parent) {
  if (!rip) return;
  for (Site& s : site) {
    uint64_t seen = s.rip.load(std::memory_order_acquire);
    if (!seen) {
      if (s.rip.compare_exchange_strong(seen, ~uint64_t{0})) {
        s.parent.store(parent, std::memory_order_relaxed);
        s.rip.store(rip, std::memory_order_release);
        ++s.count;
        return;
      }
    }
    if (seen == rip && s.parent.load(std::memory_order_relaxed) == parent) {
      ++s.count;
      return;
    }
  }
}

void TitleMemory::Sites::add(const CONTEXT* context) {
  uint64_t parent = 0;
  const uint64_t rip = caller_of(context, &parent);
  add(rip, parent);
}

std::string TitleMemory::Sites::line() const {
  const auto where = [](uint64_t rip) {
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = {};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(rip), &module) &&
        GetModuleFileNameW(module, name, MAX_PATH)) {
      const wchar_t* base = wcsrchr(name, L'\\');
      return narrow(base ? base + 1 : name) + "+0x" + hex(rip - reinterpret_cast<uint64_t>(module));
    }
    return "0x" + hex(rip);
  };
  std::string out;
  for (const Site& s : site) {
    const uint64_t rip = s.rip.load();
    if (!rip) break;
    if (rip == ~uint64_t{0}) continue;
    const uint64_t parent = s.parent.load();
    out += (out.empty() ? "" : ", ") + where(rip) + (parent ? " from " + where(parent) : "") + " x" + std::to_string(s.count.load());
  }
  return out;
}

std::string TitleMemory::card_homes_line() const {
  const uint64_t written = homed_written_.load();
  if (!written && !homes_.load()) return {};
  const std::string fills = fill_sites_.line(), firsts = first_commit_sites_.line();
  const auto n = [](const std::atomic<uint64_t>& v) { return std::to_string(v.load()); };
  return "card pages: " + n(homed_count_) + " title pages on the card now (" + format_bytes(homed_count_.load() * kPage) + "), " +
         std::to_string(written) + " storage writes there (" + format_bytes(homed_bytes_written_.load()) +
         "); brought back to RAM by a fault: the game's code " + n(fills_[1]) + ", ours " + n(fills_[0]) +
         ", of pages at more than one address " + n(fills_aliased_) +
         (fills.empty() ? "" : " (" + fills + ")") + "; pages first committed by: the game's code " + n(first_commits_[kByGame]) +
         ", our code " + n(first_commits_[kByUs]) + (firsts.empty() ? "" : " (" + firsts + ")") + ", storage writes to RAM " +
         n(first_commits_[kByStorage]) + ", kernel calls " + n(first_commits_[kByKernel]) + ", fills " + n(first_commits_[kByFill]) +
         "; storage writes that found a lazy page in RAM, first committed by: nobody (no card page for it) " + n(ram_writes_by_[kByNobody]) +
         ", the game " + n(ram_writes_by_[kByGame]) + ", us " + n(ram_writes_by_[kByUs]) + ", storage " + n(ram_writes_by_[kByStorage]) +
         ", kernel calls " + n(ram_writes_by_[kByKernel]) + ", fills " + n(ram_writes_by_[kByFill]) +
         "; moved from RAM to the card by storage writes over them (memory-plan 11) " + n(moves_) + " (" + format_bytes(moves_.load() * kPage) +
         " of RAM given back; " + n(move_batches_) + " batches held the lock " + std::to_string(moves_held_us_.load() / 1000) +
         " ms: the partner's search " + std::to_string(move_part_us_[0].load() / 1000) + " ms, the GPU side " + std::to_string(move_part_us_[1].load() / 1000) +
         " ms, views mapped again " + std::to_string(move_part_us_[2].load() / 1000) + " ms, RAM given back " + std::to_string(move_part_us_[3].load() / 1000) +
         " ms; the GPU side busy " + n(moves_busy_) + " times, left in RAM after tries " + n(moves_busy_gave_up_) +
         "), not moved for want of a free fresh slot " + n(moves_no_slot_) + ", refused by the GPU side " + n(moves_refused_) +
         "; fills into a committed slot a move left " + n(refills_) + " (read before the lock " + n(refills_read_before_) + "; the lock held " + std::to_string(refills_held_us_.load() / 1000) +
         " ms), filled in their own slot instead: in a larger view " + n(refills_in_large_views_) + ", the lock or the GPU side busy " + n(refills_busy_) + ", no such slot " +
         n(refills_no_slot_) + ", refused by the GPU side " + n(refills_refused_) + "; the fills' parts: the slot's search " +
         std::to_string(refill_us_[0].load() / 1000) + " ms, bytes and the GPU side " + std::to_string(refill_us_[1].load() / 1000) +
         " ms, views " + std::to_string(refill_us_[2].load() / 1000) + " ms; every remap's parts: Windows' unmaps " +
         std::to_string(remap_us_[kRemapUnmap].load() / 1000) + " ms (" + n(remap_cuts_) + " cut a larger view, its rest mapped again in " + n(remap_blocks_) + " aligned blocks), placeholder splits " + std::to_string(remap_us_[kRemapSplit].load() / 1000) + " ms, maps " +
         std::to_string(remap_us_[kRemapMap].load() / 1000) + " ms, the listener " + std::to_string(remap_us_[kRemapListener].load() / 1000) +
         " ms, protection " + std::to_string(remap_us_[kRemapProtect].load() / 1000) + " ms; the title's calls held the lock alone: maps " +
         std::to_string(title_maps_us_.load() / 1000) + " ms (" + n(title_map_calls_) + " calls, " + n(title_map_pages_) + " pages), unmaps " +
         std::to_string(title_unmaps_us_.load() / 1000) + " ms (" + n(title_unmap_calls_) + " calls, " + n(title_unmap_pages_) + " pages)";
}


void set_title_code_test(bool (*test)(uint64_t address)) { g_title_code_test.store(test, std::memory_order_release); }

bool remapping_same_bytes() { return t_same_bytes; }

// Every view of `slot` made inaccessible (guard) or given its region's protection back; the
// views counted into `views`.
void TitleMemory::census_protect(uint64_t slot, bool guard, uint64_t* views) {
  if (slot >= slot_views_.size()) return;
  for (const uint64_t page_at : slot_views_[slot]) {
    DWORD old = 0;
    VirtualProtect(ptr(page_at), kPage, guard ? PAGE_NOACCESS : view_protection(page_at), &old);
    if (views) ++*views;
  }
}

void TitleMemory::census_guard(const std::vector<uint64_t>& slots, bool by_address) {
  std::shared_lock lock(mutex_);
  for (const uint64_t s : slots) {
    if (s % 16 || s / 64 >= census_guard_.size()) continue;  // one page in 16
    if (test_bit(homed_, s)) continue;                       // on the card: its fills are counted
    ++census_written_[by_address];
    const uint64_t bit = uint64_t{1} << (s % 64);
    (by_address ? std::atomic_ref<uint64_t>(census_by_address_[s / 64]).fetch_or(bit)
                : std::atomic_ref<uint64_t>(census_by_address_[s / 64]).fetch_and(~bit));
    // The bit first: a fault on a guarded view finds it set (census_fault).
    std::atomic_ref<uint64_t>(census_guard_[s / 64]).fetch_or(bit);
    uint64_t views = 0;
    {
      std::lock_guard g(census_lock_);
      census_protect(s, true, &views);
    }
    census_views_ += views;
    if (!views) {
      ++census_no_view_[by_address];
      std::atomic_ref<uint64_t>(census_guard_[s / 64]).fetch_and(~bit);
    } else if (by_address) {
      std::lock_guard g(census_lock_);
      if (CensusRegion* r = census_region_of_slot(s)) ++r->written;
    }
  }
}

// Under the shared lock and census_lock_: the census's count for the reservation the slot's first
// view lies in (null: none).
TitleMemory::CensusRegion* TitleMemory::census_region_of_slot(uint64_t slot) {
  if (slot >= slot_views_.size() || slot_views_[slot].empty()) return nullptr;
  const std::vector<uint64_t>& l = slot_views_[slot];
  uint64_t base = 0;
  const Region* r = region_at(*std::min_element(l.begin(), l.end()), &base);
  if (!r) return nullptr;
  const uint64_t origin = r->origin ? r->origin : base;
  CensusRegion& c = census_regions_[origin];
  c.size = r->origin_size ? r->origin_size : r->size;
  c.xmem_flags = r->xmem_flags;
  c.gpu_access = r->gpu_access;
  c.caching = r->caching;
  return &c;
}

void TitleMemory::census_written(uint64_t address, uint64_t size) {
  if (census_guard_.empty() || !size) return;
  std::vector<uint64_t> slots;
  {
    std::shared_lock lock(mutex_);
    for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last; ++page) {
      uint64_t at = 0;
      if (const View* v = view_at(page * kPage, &at)) slots.push_back(v->first + (page * kPage - at) / kPage);
    }
  }
  census_guard(slots, true);
}

// Under the shared lock. A fault on a guarded slot: its views given their protection back, then
// the guard's bit cleared, under census_lock_ (another thread's fault there waits, then finds the
// bit clear and the page open).
bool TitleMemory::census_fault(uint64_t slot, uint64_t kind, uint64_t rip) {
  if (slot / 64 >= census_guard_.size()) return false;
  const uint64_t bit = uint64_t{1} << (slot % 64);
  std::lock_guard g(census_lock_);
  if (!(std::atomic_ref<uint64_t>(census_guard_[slot / 64]).load() & bit)) return false;
  census_protect(slot, false, nullptr);
  std::atomic_ref<uint64_t>(census_guard_[slot / 64]).fetch_and(~bit);
  const auto test = g_title_code_test.load(std::memory_order_acquire);
  const bool game = test && test(rip);
  const bool by_address = (std::atomic_ref<uint64_t>(census_by_address_[slot / 64]).load() & bit) != 0;
  ++census_touched_[by_address][game ? 1 : 0][kind == 1 ? 1 : 0];
  if (by_address) {
    if (game) census_game_sites_.add(rip);
    if (CensusRegion* r = census_region_of_slot(slot)) ++(game ? r->game : r->ours);
  }
  return true;
}

std::string TitleMemory::staging_census(const std::vector<uint64_t>& indices, const std::vector<uint64_t>& any,
                                        const std::vector<uint64_t>& all) const {
  if (!lazy_pages_) return {};
  // Pages (unique) of a list: all of them, and those in RAM (committed, not on the card).
  const auto count = [&](const std::vector<uint64_t>& list, uint64_t* in_ram) {
    std::vector<uint64_t> seen((lazy_pages_ + 63) / 64, 0);
    uint64_t pages = 0;
    *in_ram = 0;
    for (const uint64_t s : list) {
      if (s >= lazy_pages_ || test_bit(seen, s)) continue;
      set_bit(seen, s);
      ++pages;
      *in_ram += test_bit(committed_, s) && !test_bit(homed_, s);
    }
    return pages;
  };
  uint64_t any_ram = 0, all_ram = 0;
  const uint64_t any_pages = count(any, &any_ram), all_pages = count(all, &all_ram);
  std::vector<uint64_t> covered((lazy_pages_ + 63) / 64, 0);
  uint64_t pages = 0;
  for (const uint64_t s : indices) {
    if (s >= lazy_pages_ || !test_bit(committed_, s) || test_bit(homed_, s) || test_bit(covered, s)) continue;
    set_bit(covered, s);
    ++pages;
  }
  uint64_t in_ram = 0;
  for (uint64_t s = 0; s < lazy_pages_; ++s) in_ram += test_bit(committed_, s) && !test_bit(homed_, s);
  // Whole chunks: every slot covered or without a RAM page, one covered at least.
  const auto chunks = [&](uint64_t n) {
    uint64_t given = 0;
    for (uint64_t c = 0; c + n <= lazy_pages_; c += n) {
      uint64_t k = 0, cov = 0;
      for (; k < n; ++k) {
        const uint64_t s = c + k;
        if (test_bit(covered, s)) ++cov;
        else if (test_bit(committed_, s) && !test_bit(homed_, s)) break;
      }
      if (k == n) given += cov;
    }
    return given;
  };
  const uint64_t by16 = chunks(16), by32 = chunks(32);
  return "the PC's way (a texture's RAM bytes its staging): of the lazy pool's " + format_bytes(in_ram * kPage) +
         " in RAM, pages holding only bytes of whole, current texture copies " + format_bytes(pages * kPage) + "; in whole 1 MiB chunks " +
         format_bytes(by16 * kPage) + ", 2 MiB chunks " + format_bytes(by32 * kPage) + "; whole pages under any texture's copied levels " +
         format_bytes(any_pages * kPage) + " (in RAM " + format_bytes(any_ram * kPage) + "), under any texture " + format_bytes(all_pages * kPage) +
         " (in RAM " + format_bytes(all_ram * kPage) + ")";
}

std::string TitleMemory::census_line() const {
  if (census_guard_.empty()) return {};
  uint64_t guarded_now = 0;
  for (const uint64_t& w : census_guard_) guarded_now += std::popcount(std::atomic_ref<uint64_t>(const_cast<uint64_t&>(w)).load());
  const auto part = [&](int a) {
    char text[384];
    std::snprintf(text, sizeof text,
                  "%llu written, %llu with no CPU view; touched after the write: by the game %llu reads, %llu writes; by us %llu reads, "
                  "%llu writes",
                  static_cast<unsigned long long>(census_written_[a].load()), static_cast<unsigned long long>(census_no_view_[a].load()),
                  static_cast<unsigned long long>(census_touched_[a][1][0].load()),
                  static_cast<unsigned long long>(census_touched_[a][1][1].load()),
                  static_cast<unsigned long long>(census_touched_[a][0][0].load()),
                  static_cast<unsigned long long>(census_touched_[a][0][1].load()));
    return std::string(text);
  };
  const std::string sites = census_game_sites_.line();
  std::string regions;
  {
    // The reservations that took the most, with their console attributes.
    std::lock_guard g(census_lock_);
    std::vector<std::pair<uint64_t, uint64_t>> order;
    for (const auto& [origin, r] : census_regions_) order.emplace_back(r.written, origin);
    std::sort(order.rbegin(), order.rend());
    for (size_t k = 0; k < order.size() && k < 16; ++k) {
      const CensusRegion& r = census_regions_.at(order[k].second);
      char text[256];
      std::snprintf(text, sizeof text, "%s0x%llx (%s, XMem 0x%llx, GPU 0x%x, caching 0x%x): %llu written, the game %llu, us %llu",
                    regions.empty() ? "" : "; ", static_cast<unsigned long long>(order[k].second), format_bytes(r.size).c_str(),
                    static_cast<unsigned long long>(r.xmem_flags), r.gpu_access, r.caching, static_cast<unsigned long long>(r.written),
                    static_cast<unsigned long long>(r.game), static_cast<unsigned long long>(r.ours));
      regions += text;
    }
  }
  return "page census (1 storage-written page in 16): to pages by number: " + part(0) + "; to addresses: " + part(1) +
         (sites.empty() ? "" : " (the game's first accesses at " + sites + ")") + "; " + std::to_string(census_views_.load()) +
         " CPU views guarded, still untouched " + std::to_string(guarded_now) + ", guards taken off for the title's protection changes " +
         std::to_string(census_protected_.load()) + (regions.empty() ? "" : "; writes to addresses by reservation: " + regions);
}

uint8_t* TitleMemory::host_view_of(uint64_t slot) const {
  uint64_t offset = 0;
  const HANDLE section = section_of(slot, &offset);
  return (section == gpu_section_ ? gpu_view_ : lazy_view_) + offset;
}

int64_t TitleMemory::commit_room() const {
  // Card-homed pages are not among those still to commit: their commit is the card page's,
  // already in the process's (video memory costs commit on this driver).
  const uint64_t homed = homed_count_.load(std::memory_order_relaxed);
  const uint64_t all = allocated_count_.load(std::memory_order_relaxed), committed = committed_count_.load(std::memory_order_relaxed);
  const uint64_t allocated = all > homed ? all - homed : 0;
  // What Windows has left to commit now, less the pages the game holds and has not touched yet
  // (they commit on touch). The limit set at start (free commit then) does not see what other
  // processes commit since: run 210 was 5.2 GiB under it with 2.7 GiB left in the system, and the
  // GPU stopped with RAM nearly gone.
  int64_t room = INT64_MAX;
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof status;
  if (GlobalMemoryStatusEx(&status)) {
    room = static_cast<int64_t>(status.ullAvailPageFile) - static_cast<int64_t>((allocated > committed ? allocated - committed : 0) * kPage);
  }
  if (options_.commit_cap) {
    const uint64_t pages = std::max(allocated, committed);
    room = std::min(room, static_cast<int64_t>(options_.commit_cap) - static_cast<int64_t>(private_commit() + pages * kPage));
  }
  return room;
}

void TitleMemory::allocation_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) const {
  std::shared_lock lock(mutex_);
  out.clear();
  out.reserve(regions_.size());
  for (const auto& [base, r] : regions_) out.emplace_back(base, base + r.size);
}

uint64_t TitleMemory::physical_allocated() const { return allocated_count_.load(std::memory_order_relaxed) * kPage; }

uint64_t TitleMemory::committed_bytes() const {
  return static_cast<uint64_t>(std::max<int64_t>(virtual_committed_.load(std::memory_order_relaxed), 0));
}

MemoryStats TitleMemory::stats() const {
  std::shared_lock lock(mutex_);
  MemoryStats s;
  s.physical_capacity = (capacity_ ? capacity_ : std::min(options_.physical_bytes / kPage, kMaxPages)) * kPage;
  s.physical_allocated = allocated_count_ * kPage;
  s.physical_peak = peak_ * kPage;
  s.physical_committed = committed_count_ * kPage;
  s.views = views_.size();
  s.map_calls = map_calls_;
  s.refused = refused_;
  for (const auto& [base, r] : regions_) {
    ++s.regions;
    s.reservations += r.physical;
  }
  return s;
}

// ---- the process's ----

namespace {
MemoryOptions g_options;
}

void configure_title_memory(const MemoryOptions& options) { g_options = options; }

TitleMemory& title_memory() {
  // Never destroyed: title threads may still run while the process ends.
  static TitleMemory* const memory = new TitleMemory(g_options);
  return *memory;
}

}  // namespace am::rt::mem

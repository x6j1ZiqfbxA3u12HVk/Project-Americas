// xmem.dll and the console's VirtualAlloc family (plan, section 5.2): title memory with console
// attributes, physical pages, and XMemAlloc through the title's own allocator hooks.

#include <windows.h>
#include <intrin.h>
#include <psapi.h>

#include <atomic>
#include <variant>

#include "core/text.h"
#include "runtime/console.h"
#include "runtime/hle/registry.h"
#include "runtime/memory/heap_counts.h"
#include "runtime/hle/xmem.h"
#include "runtime/log.h"
#include "runtime/memory/default_alloc.h"
#include "runtime/memory/title_memory.h"
#include "runtime/memory/write_watch.h"
#include "runtime/process.h"
#include "runtime/script.h"

namespace am::rt::hle {
namespace {

using mem::title_memory;

bool is_self(HANDLE process) { return process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId(); }

// ---- virtual memory ----

void* WINAPI my_XMemVirtualAlloc(void* address, SIZE_T size, DWORD type, ULONG64 flags, DWORD protect) {
  mem::ConsoleRequest r;
  r.address = reinterpret_cast<uint64_t>(address);
  r.size = size;
  r.type = type;
  r.xmem_flags = flags;
  r.protect = protect;
  void* p = title_memory().allocate(r);
  // New allocations are rare (the game's code has 23 call sites): each is worth a line.
  static std::atomic<int> logged{0};
  if ((!address || !p) && logged.fetch_add(1, std::memory_order_relaxed) < 200) {
    logf("XMemVirtualAlloc(0x%s, %s, type 0x%s, flags 0x%s, protect 0x%s) = 0x%s%s", hex(r.address).c_str(),
         format_bytes(size).c_str(), hex(type).c_str(), hex(flags).c_str(), hex(protect).c_str(),
         hex(reinterpret_cast<uint64_t>(p)).c_str(), p ? "" : (" error " + std::to_string(GetLastError())).c_str());
  }
  return p;
}

// What XMemVirtualQuery fills: the host's MEMORY_BASIC_INFORMATION, then the allocation's XMem
// flags. The ray-tracing BVH builder checks State, Protect and the flags' low two bits.
struct XMemBasicInformation {
  MEMORY_BASIC_INFORMATION host;
  ULONG64 flags;
  ULONG64 tag;  // ours: always 0
};
static_assert(offsetof(XMemBasicInformation, flags) == 0x30 && sizeof(XMemBasicInformation) == 0x40);

// Mapped physical pages commit on first touch (memory/title_memory.h); to the title they are
// committed from the moment they are mapped, as on the console.
void show_physical_pages_committed(MEMORY_BASIC_INFORMATION& m) {
  uint32_t protection = 0;
  if (m.State == MEM_RESERVE && title_memory().in_physical_view(m.BaseAddress, &protection)) {
    m.State = MEM_COMMIT;
    m.Protect = protection;
  }
}

BOOL WINAPI my_XMemVirtualQuery(HANDLE process, const void* address, XMemBasicInformation* out) {
  if (!out) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (!VirtualQueryEx(process, address, &out->host, sizeof out->host)) return FALSE;
  if (is_self(process)) show_physical_pages_committed(out->host);
  out->flags = out->host.State == MEM_FREE ? 0 : title_memory().xmem_flags(address);
  out->tag = 0;
  return TRUE;
}

LPVOID WINAPI my_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
  mem::ConsoleRequest r;
  r.address = reinterpret_cast<uint64_t>(address);
  r.size = size;
  r.type = type;
  r.xmem_flags = mem::kXMemCpu;
  r.protect = protect;
  return title_memory().allocate(r);
}
LPVOID WINAPI my_VirtualAllocEx(HANDLE process, LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
  if (!is_self(process)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return nullptr;
  }
  return my_VirtualAlloc(address, size, type, protect);
}
BOOL WINAPI my_VirtualFree(LPVOID address, SIZE_T size, DWORD type) { return title_memory().free(address, size, type); }
BOOL WINAPI my_VirtualFreeEx(HANDLE process, LPVOID address, SIZE_T size, DWORD type) {
  if (!is_self(process)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  return my_VirtualFree(address, size, type);
}
BOOL WINAPI my_VirtualProtect(LPVOID address, SIZE_T size, DWORD protect, PDWORD old) {
  uint32_t previous = 0;
  const bool ok = title_memory().protect(address, size, protect, &previous);
  if (old) *old = previous;
  return ok;
}
BOOL WINAPI my_VirtualProtectEx(HANDLE process, LPVOID address, SIZE_T size, DWORD protect, PDWORD old) {
  if (!is_self(process)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  return my_VirtualProtect(address, size, protect, old);
}
// The host's answers. Physical pages mapped into a reservation show as mapped views, committed.
SIZE_T WINAPI my_VirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION out, SIZE_T size) {
  const SIZE_T n = VirtualQuery(address, out, size);
  if (n == sizeof(MEMORY_BASIC_INFORMATION)) show_physical_pages_committed(*out);
  return n;
}
SIZE_T WINAPI my_VirtualQueryEx(HANDLE process, LPCVOID address, PMEMORY_BASIC_INFORMATION out, SIZE_T size) {
  const SIZE_T n = VirtualQueryEx(process, address, out, size);
  if (n == sizeof(MEMORY_BASIC_INFORMATION) && is_self(process)) show_physical_pages_committed(*out);
  return n;
}

// ---- file reads and writes ----

// The kernel reads and writes these buffers itself, where a never-touched physical page cannot
// fault in: their pages are committed first.
bool commit_buffer(const void* buffer, DWORD size) {
  if (title_memory().commit_range(buffer, size)) return true;
  SetLastError(ERROR_NOT_ENOUGH_MEMORY);
  return false;
}

// How a handle was opened, as the kernel keeps it (FileModeInformation): unbuffered (0x8: the
// buffer, size and offset must be sector-aligned) and synchronous (0x10 / 0x20; neither: an
// overlapped handle, which a read without an OVERLAPPED fails with error 87).
ULONG file_mode(HANDLE file) {
  struct Status {
    LONG status;
    ULONG_PTR information;
  };
  using Query = LONG(NTAPI*)(HANDLE, Status*, void*, ULONG, int);
  static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
  ULONG mode = 0;
  Status io{};
  if (!query || query(file, &io, &mode, sizeof mode, 16 /* FileModeInformation */) < 0) return ~0u;
  return mode;
}

// The first failures are logged: the game retries some reads forever (Sleep(1) on any error but
// 6, 38 and 87), so a read that keeps failing stalls it silently. The file, the offset asked and
// the handle's mode say which rule the read broke.
void note_read_failure(const char* where, HANDLE file, LPVOID buffer, DWORD size, const OVERLAPPED* overlapped, DWORD error) {
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) >= 8) return;
  wchar_t path[MAX_PATH * 2] = L"?";
  if (const DWORD n = GetFinalPathNameByHandleW(file, path, static_cast<DWORD>(std::size(path)), FILE_NAME_NORMALIZED); !n || n >= std::size(path)) {
    path[0] = L'?';
    path[1] = 0;
  }
  LARGE_INTEGER at{};
  const bool here = !overlapped && SetFilePointerEx(file, {}, &at, FILE_CURRENT);
  const uint64_t offset = overlapped ? (uint64_t{overlapped->OffsetHigh} << 32 | overlapped->Offset) : here ? static_cast<uint64_t>(at.QuadPart) : ~uint64_t{0};
  logf("files: ReadFile failed (%s) into %p, %lu bytes at offset 0x%llx%s of %s (mode 0x%lx): error %lu", where, buffer,
       static_cast<unsigned long>(size), static_cast<unsigned long long>(offset), overlapped ? " (overlapped)" : "", narrow(path).c_str(),
       static_cast<unsigned long>(file_mode(file)), static_cast<unsigned long>(error));
}

BOOL WINAPI my_ReadFile(HANDLE file, LPVOID buffer, DWORD size, LPDWORD read, LPOVERLAPPED overlapped) {
  if (!commit_buffer(buffer, size)) {
    note_read_failure("committing the buffer", file, buffer, size, overlapped, GetLastError());
    return FALSE;
  }
  mem::release_for_host_write(buffer, size);  // the kernel's write would not fault: it would fail
  rt::script_on_load();                       // AMERICAS_SCRIPT's "next" waits for loading to stop
  const BOOL ok = ReadFile(file, buffer, size, read, overlapped);
  if (!ok) {
    const DWORD error = GetLastError();
    note_read_failure("the read", file, buffer, size, overlapped, error);
    SetLastError(error);
  }
  return ok;
}
BOOL WINAPI my_ReadFileEx(HANDLE file, LPVOID buffer, DWORD size, LPOVERLAPPED overlapped,
                          LPOVERLAPPED_COMPLETION_ROUTINE done) {
  if (!commit_buffer(buffer, size)) return FALSE;
  mem::release_for_host_write(buffer, size);
  return ReadFileEx(file, buffer, size, overlapped, done);
}
BOOL WINAPI my_WriteFile(HANDLE file, LPCVOID buffer, DWORD size, LPDWORD written, LPOVERLAPPED overlapped) {
  if (!commit_buffer(buffer, size)) return FALSE;
  return WriteFile(file, buffer, size, written, overlapped);
}
BOOL WINAPI my_WriteFileEx(HANDLE file, LPCVOID buffer, DWORD size, LPOVERLAPPED overlapped,
                           LPOVERLAPPED_COMPLETION_ROUTINE done) {
  if (!commit_buffer(buffer, size)) return FALSE;
  return WriteFileEx(file, buffer, size, overlapped, done);
}

// ---- XMemAlloc ----

// The executable may export `__XMemAllocationHooks__`: its allocate and free routines, which
// XMemAlloc and XMemFree call for every module of the title. The game's hooks dispatch on the
// attributes' allocator id and fall back to XMemAllocDefault.
using AllocHook = void*(WINAPI*)(SIZE_T, ULONG64);
using FreeHook = void(WINAPI*)(void*, ULONG64);

void* const* hook_table() {
  static void* const* const table = [] {
    void* const* t = nullptr;
    if (TitleProcess* p = process(); p && p->executable()) {
      const MappedImage::Export e = p->executable()->find_export("__XMemAllocationHooks__");
      if (void* const* at = std::get_if<void*>(&e)) t = static_cast<void* const*>(*at);
    }
    logf("xmem: XMemAlloc %s", t ? "goes to the title's allocation hooks" : "uses the default allocator");
    return t;
  }();
  return table;
}

void* WINAPI my_XMemAllocDefault(SIZE_T size, ULONG64 attributes) {
  return mem::default_allocator().allocate(size, attributes);
}
void WINAPI my_XMemFreeDefault(void* address, ULONG64 attributes) { mem::default_allocator().free(address, attributes); }

void* WINAPI my_XMemAlloc(SIZE_T size, ULONG64 attributes) {
  void* p = nullptr;
  if (void* const* t = hook_table(); t && t[0] && t[1]) p = reinterpret_cast<AllocHook>(t[0])(size, attributes);
  else p = my_XMemAllocDefault(size, attributes);
  static const bool traced = GetEnvironmentVariableA("AMERICAS_TRACE_MAPS", nullptr, 0) != 0;  // (once: every allocation asked)
  if (traced) {
    logf("XMemAlloc(%s, attributes 0x%s) = %p (from %p)", format_bytes(size).c_str(), hex(attributes).c_str(), p, _ReturnAddress());
  }
  return p;
}
void WINAPI my_XMemFree(void* address, ULONG64 attributes) {
  if (void* const* t = hook_table(); t && t[0] && t[1]) return reinterpret_cast<FreeHook>(t[1])(address, attributes);
  my_XMemFreeDefault(address, attributes);
}

// ---- physical pages ----

// `count` is in and out: pages wanted, pages given (all or none here).
BOOL WINAPI my_XMemAllocatePhysicalPages(ULONG64 flags, ULONG64* count, ULONG64* pages) {
  if (!count) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (!title_memory().allocate_pages(flags, *count, pages)) {
    *count = 0;
    return FALSE;
  }
  return TRUE;
}
BOOL WINAPI my_XMemFreePhysicalPages(ULONG64 count, const ULONG64* pages) { return title_memory().free_pages(count, pages); }
// The title's streaming thread, which maps the pages it loads, asks below normal priority (as on
// the console, where its seven cores are the title's own); on a PC every busy thread of the
// title's and ours runs above it, and loads wait (run 1217-1853: 15-20 MiB/s while flying). It is
// lifted to above normal when it maps, as ref\pengvin does (pengvin-hle xmem.rs lift_thread): a
// thread the title asked below normal for (its asked level: the title's levels are kept, not
// passed on, system.cpp), once.
void lift_streaming_thread() {
  const int asked = title_thread_priority();
  if (asked >= THREAD_PRIORITY_NORMAL || asked < THREAD_PRIORITY_LOWEST) return;
  if (GetThreadPriority(GetCurrentThread()) >= THREAD_PRIORITY_ABOVE_NORMAL) return;  // lifted already
  if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)) {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) logf("xmem: the thread mapping the title's loads (thread %lu) lifted above normal priority", GetCurrentThreadId());
  }
}
void* WINAPI my_XMemMapPhysicalPages(void* address, ULONG64 count, const ULONG64* pages) {
  lift_streaming_thread();
  return title_memory().map_pages(address, count, pages);
}
BOOL WINAPI my_XMemMapPhysicalPagesScatter(void* const* addresses, ULONG64 count, const ULONG64* pages) {
  lift_streaming_thread();
  return title_memory().map_pages_scatter(addresses, count, pages);
}

// ---- budget ----

// The leading fields every version shares; callers pass larger, zeroed structures (the game
// 0x78 bytes) and read title_limit, title_used, and in a tools-memory path the tools fields.
struct WorkingSetStatistics {
  ULONG64 title_limit;
  ULONG64 title_used;
  ULONG64 tools_limit;
  ULONG64 tools_used;
  ULONG stack_used;
  ULONG physical_pages;
  ULONG64 gpu_optimal_limit;
  ULONG64 gpu_optimal_used;
  ULONG64 tools_gpu_optimal_limit;
  ULONG64 tools_gpu_optimal_used;
  ULONG kernel_pool_used;
  ULONG kernel_pool_limit;
};
static_assert(sizeof(WorkingSetStatistics) == 0x50);

}  // namespace

uint64_t title_budget_used() {
  return title_memory().physical_allocated() + title_memory().committed_bytes() + mem::heap_bytes(mem::HeapUser::Title);
}

uint64_t title_budget_left() {
  const uint64_t limit = current_console().title_memory, used = title_budget_used();
  return limit > used ? limit - used : 0;
}

namespace {

// The console's title memory as the budget, and what the title holds of it: its physical pages,
// the commit of its own allocations and its CRT heap's live bytes (the console takes all three
// from title memory). Our process's commit is no part of it: it was before 2026-12-09, our video
// memory and heaps included, so the title read 16 GiB and more used of a 13.5 GiB budget
// (ref\larp-main's XMemGetWorkingSetStatistics names the same trap). No tools memory: a retail
// console.
BOOL WINAPI my_XMemGetWorkingSetStatistics(DWORD /*which*/, WorkingSetStatistics* out) {
  if (!out) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  const ConsoleProfile& console = current_console();
  WorkingSetStatistics s{};
  s.title_limit = console.title_memory;
  s.title_used = title_budget_used();
  static std::atomic<uint64_t> asked{0};
  if (asked.fetch_add(1, std::memory_order_relaxed) % 1024 == 0) {
    logf("xmem: the title asked how much memory it uses: %s of %s (%llu times)", format_bytes(s.title_used).c_str(),
         format_bytes(s.title_limit).c_str(), static_cast<unsigned long long>(asked.load()));
  }
  s.gpu_optimal_limit = console.gpu_optimal;
  *out = s;
  return TRUE;
}

BOOL WINAPI my_XMemIsToolsMemAvailable() { return FALSE; }

// Moves memory between the title and tools pools. A retail console has no tools memory; the
// game calls this only on a path that asserts tools memory first.
BOOL WINAPI my_XMemTransferMemory(DWORD kind, SIZE_T size) {
  logf("XMemTransferMemory(%lu, %s) refused: no tools memory", kind, format_bytes(size).c_str());
  SetLastError(ERROR_NOT_SUPPORTED);
  return FALSE;
}

#define AM_XMEM(name) Function{"xmem.dll", #name, reinterpret_cast<void*>(&my_##name)}
#define AM_WRAP(name) Function{nullptr, #name, reinterpret_cast<void*>(&my_##name)}

}  // namespace

void* xmem_alloc(size_t size, uint64_t attributes) { return my_XMemAlloc(size, attributes); }
void xmem_free(void* address, uint64_t attributes) { my_XMemFree(address, attributes); }

void add_memory(std::vector<Function>& out) {
  out.insert(out.end(), {
      AM_XMEM(XMemVirtualAlloc), AM_XMEM(XMemVirtualQuery), AM_XMEM(XMemAlloc), AM_XMEM(XMemFree),
      AM_XMEM(XMemAllocDefault), AM_XMEM(XMemFreeDefault), AM_XMEM(XMemAllocatePhysicalPages),
      AM_XMEM(XMemFreePhysicalPages), AM_XMEM(XMemMapPhysicalPages), AM_XMEM(XMemMapPhysicalPagesScatter),
      AM_XMEM(XMemGetWorkingSetStatistics), AM_XMEM(XMemIsToolsMemAvailable), AM_XMEM(XMemTransferMemory),
      AM_WRAP(VirtualAlloc), AM_WRAP(VirtualAllocEx), AM_WRAP(VirtualFree), AM_WRAP(VirtualFreeEx),
      AM_WRAP(VirtualProtect), AM_WRAP(VirtualProtectEx), AM_WRAP(VirtualQuery), AM_WRAP(VirtualQueryEx),
      AM_WRAP(ReadFile), AM_WRAP(ReadFileEx), AM_WRAP(WriteFile), AM_WRAP(WriteFileEx),
  });
}

}  // namespace am::rt::hle

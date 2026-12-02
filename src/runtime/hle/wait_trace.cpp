// AMERICAS_TRACE_WAITS=<ms> (diagnosis; unset: off, 1: 200 ms): the title's waits on kernel
// objects (WaitForSingleObject(Ex), WaitForMultipleObjects(Ex)) that take longer than that are
// logged with the caller, the handles and their kind (event, semaphore, thread, ...). For "the
// world runs at ~1 fps with the CPU and the GPU idle": the game's main thread waits in
// WaitForSingleObject(INFINITE) (run 1202-0356) for a handle this names.

#include <windows.h>
#include <winternl.h>
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

uint32_t g_threshold_ms = 200;
std::atomic<int> g_told{0};
constexpr int kMaxLines = 400;

using WaitOne = DWORD(WINAPI*)(HANDLE, DWORD);
using WaitOneEx = DWORD(WINAPI*)(HANDLE, DWORD, BOOL);
using WaitMany = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD);
using WaitManyEx = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD, BOOL);

template <typename F>
F host(const char* name) {
  return reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), name));
}

// The kernel object's type name ("Event", "Semaphore", "Thread", "IoCompletion", ...).
std::string kind_of(HANDLE h) {
  using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
  static const Query query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  if (!query) return "?";
  alignas(8) unsigned char buffer[512] = {};
  ULONG got = 0;
  if (query(h, 2 /* ObjectTypeInformation */, buffer, sizeof buffer, &got) < 0) return "?";
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer);
  std::string text;
  for (USHORT k = 0; k < name->Length / 2 && k < 40; ++k) text += static_cast<char>(name->Buffer[k]);
  return text;
}

std::string caller(void* p) {
  char text[48];
  const auto a = reinterpret_cast<uint64_t>(p);
  if (a >= 0x140000000ull && a < 0x150000000ull) std::snprintf(text, sizeof text, "game+0x%llx", static_cast<unsigned long long>(a - 0x140000000ull));
  else std::snprintf(text, sizeof text, "%p", p);
  return text;
}

void report(void* from, DWORD count, const HANDLE* handles, DWORD timeout, DWORD result, uint64_t ms) {
  if (ms < g_threshold_ms || g_told.fetch_add(1, std::memory_order_relaxed) >= kMaxLines) return;
  std::string which;
  for (DWORD k = 0; k < count && k < 6; ++k) {
    char h[32];
    std::snprintf(h, sizeof h, "%s%p", k ? ", " : "", handles[k]);
    which += h;
    which += " (" + kind_of(handles[k]) + ")";
  }
  logf("wait: thread %lu waited %llu ms at %s for %lu handle(s) [%s], timeout %s, result 0x%lx", GetCurrentThreadId(),
       static_cast<unsigned long long>(ms), caller(from).c_str(), count, which.c_str(),
       timeout == INFINITE ? "infinite" : std::to_string(timeout).c_str(), result);
}

DWORD WINAPI my_wait_one(HANDLE h, DWORD timeout) {
  static const WaitOne real = host<WaitOne>("WaitForSingleObject");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(h, timeout);
  report(_ReturnAddress(), 1, &h, timeout, r, GetTickCount64() - t0);
  return r;
}

DWORD WINAPI my_wait_one_ex(HANDLE h, DWORD timeout, BOOL alertable) {
  static const WaitOneEx real = host<WaitOneEx>("WaitForSingleObjectEx");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(h, timeout, alertable);
  report(_ReturnAddress(), 1, &h, timeout, r, GetTickCount64() - t0);
  return r;
}

DWORD WINAPI my_wait_many(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout) {
  static const WaitMany real = host<WaitMany>("WaitForMultipleObjects");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(count, handles, all, timeout);
  report(_ReturnAddress(), count, handles, timeout, r, GetTickCount64() - t0);
  return r;
}

DWORD WINAPI my_wait_many_ex(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout, BOOL alertable) {
  static const WaitManyEx real = host<WaitManyEx>("WaitForMultipleObjectsEx");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(count, handles, all, timeout, alertable);
  report(_ReturnAddress(), count, handles, timeout, r, GetTickCount64() - t0);
  return r;
}

}  // namespace

void add_wait_trace(std::vector<Function>& out) {
  char text[16] = {};
  if (!GetEnvironmentVariableA("AMERICAS_TRACE_WAITS", text, sizeof text)) return;
  const unsigned long ms = std::strtoul(text, nullptr, 10);
  g_threshold_ms = ms > 1 ? static_cast<uint32_t>(ms) : 200;
  logf("wait: the title's kernel waits over %u ms are logged", g_threshold_ms);
  for (const char* dll : {"kernel32.dll", "KERNEL32.dll", "kernelbase.dll", "KERNELBASE.dll", "api-ms-win-core-synch-l1-1-0.dll",
                          "api-ms-win-core-synch-l1-2-0.dll"}) {
    out.push_back(Function{dll, "WaitForSingleObject", reinterpret_cast<void*>(&my_wait_one)});
    out.push_back(Function{dll, "WaitForSingleObjectEx", reinterpret_cast<void*>(&my_wait_one_ex)});
    out.push_back(Function{dll, "WaitForMultipleObjects", reinterpret_cast<void*>(&my_wait_many)});
    out.push_back(Function{dll, "WaitForMultipleObjectsEx", reinterpret_cast<void*>(&my_wait_many_ex)});
  }
}

}  // namespace am::rt::hle

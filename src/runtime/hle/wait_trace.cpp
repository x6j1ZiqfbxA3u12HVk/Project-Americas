// AMERICAS_TRACE_WAITS=<ms> (diagnosis; unset: off, 1: 200 ms): the title's waits on kernel
// objects (WaitForSingleObject(Ex), WaitForMultipleObjects(Ex)) that take longer than that are
// logged with the caller, the handles and their kind (event, semaphore, thread, ...), and the
// chain behind them: who created the handle, which thread last released it (SetEvent,
// ReleaseSemaphore, or our own code: a fence's SetEventOnCompletion event) and where, and what that
// thread waited for or slept in before it released it, three links deep. For "the world runs at
// ~1 fps with the CPU and the GPU idle": the game's main thread waits in WaitForSingleObject
// (INFINITE) at game+0x56a0d (run 1202-0356), a loop over one handle of a semaphore pool
// (game+0x569f0 waits it `count` times; game+0x4e7f340 picks it by index), whose releaser this
// names.
//
// Each wait site logs its first 12 long waits in full, then every 50th with the site's total.

#include "runtime/hle/wait_trace.h"

#include <windows.h>
#include <winternl.h>
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

bool g_on = false;
uint32_t g_threshold_ms = 200;
std::atomic<int> g_told{0};
constexpr int kMaxLines = 2000;

// What is known of a title's handle. Indexed by the handle's value; a later handle with the same
// index takes the entry (races between threads only blur a diagnosis).
struct HandleRecord {
  std::atomic<uint64_t> handle{0};
  uint32_t created_by = 0;
  void* created_at = nullptr;
  uint32_t releases = 0;
  uint32_t released_by = 0;
  void* released_at = nullptr;
  const char* released_how = nullptr;  // our code's note, when it was ours
  uint64_t released_tick = 0;
  // The releasing thread's last wait (2 ms or more) before that release, and its sleeps since.
  uint64_t before_handle = 0;
  void* before_at = nullptr;
  uint64_t before_ms = 0, before_end = 0;
  uint64_t before_slept_ms = 0;
  uint32_t before_sleeps = 0;
  void* before_sleep_at = nullptr;
  char purpose[96] = {};
};
constexpr size_t kHandles = 1 << 16;
HandleRecord* g_handles = nullptr;

// Each thread's last wait of 2 ms or more and its sleeps since.
struct ThreadRecord {
  std::atomic<uint32_t> tid{0};
  uint64_t wait_handle = 0;
  void* wait_at = nullptr;
  uint64_t wait_ms = 0, wait_end = 0;
  uint64_t slept_ms = 0;
  uint32_t sleeps = 0;
  void* sleep_at = nullptr;
};
constexpr size_t kThreads = 1 << 12;
ThreadRecord* g_threads = nullptr;

HandleRecord* handle_record(HANDLE h, bool claim) {
  const auto v = reinterpret_cast<uint64_t>(h);
  if (!g_handles || !v || v >= 0xFFFFFFFFFFFFFF00ull) return nullptr;  // null, pseudo-handles
  HandleRecord& r = g_handles[(v >> 2) & (kHandles - 1)];
  if (r.handle.load(std::memory_order_acquire) == v) return &r;
  if (!claim) return nullptr;
  r.created_by = 0;
  r.created_at = nullptr;
  r.releases = 0;
  r.released_by = 0;
  r.released_at = nullptr;
  r.released_how = nullptr;
  r.released_tick = 0;
  r.before_handle = 0;
  r.purpose[0] = 0;
  r.handle.store(v, std::memory_order_release);
  return &r;
}

ThreadRecord* thread_record() {
  if (!g_threads) return nullptr;
  const uint32_t tid = GetCurrentThreadId();
  ThreadRecord& t = g_threads[(tid >> 2) & (kThreads - 1)];
  if (t.tid.load(std::memory_order_relaxed) != tid) {
    t.tid.store(tid, std::memory_order_relaxed);
    t.wait_handle = 0;
    t.wait_at = nullptr;
    t.wait_ms = t.wait_end = 0;
    t.slept_ms = 0;
    t.sleeps = 0;
    t.sleep_at = nullptr;
  }
  return &t;
}

using WaitOne = DWORD(WINAPI*)(HANDLE, DWORD);
using WaitOneEx = DWORD(WINAPI*)(HANDLE, DWORD, BOOL);
using WaitMany = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD);
using WaitManyEx = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD, BOOL);
using CreateEventA_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCSTR);
using CreateEventW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
using CreateEventExW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using CreateSemaphoreExW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR, DWORD, DWORD);
using CreateSemaphoreW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LONG, LONG, LPCWSTR);
using SetEvent_t = BOOL(WINAPI*)(HANDLE);
using ReleaseSemaphore_t = BOOL(WINAPI*)(HANDLE, LONG, LPLONG);
using Sleep_t = void(WINAPI*)(DWORD);
using SleepEx_t = DWORD(WINAPI*)(DWORD, BOOL);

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

// "game+0x56a0d", "americas_rt.dll+0x1234" (scripts\symbolize.py names those), or the address.
std::string where(const void* p) {
  char text[96];
  const auto a = reinterpret_cast<uint64_t>(p);
  if (!a) return "?";
  if (a >= 0x140000000ull && a < 0x150000000ull) {
    std::snprintf(text, sizeof text, "game+0x%llx", static_cast<unsigned long long>(a - 0x140000000ull));
    return text;
  }
  HMODULE m = nullptr;
  wchar_t path[MAX_PATH];
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(p), &m) &&
      GetModuleFileNameW(m, path, MAX_PATH)) {
    const wchar_t* base = path;
    for (const wchar_t* c = path; *c; ++c) {
      if (*c == L'\\' || *c == L'/') base = c + 1;
    }
    std::string name;
    for (const wchar_t* c = base; *c && name.size() < 48; ++c) name += static_cast<char>(*c);
    std::snprintf(text, sizeof text, "%s+0x%llx", name.c_str(), static_cast<unsigned long long>(a - reinterpret_cast<uint64_t>(m)));
    return text;
  }
  std::snprintf(text, sizeof text, "%p", p);
  return text;
}

std::string hexh(uint64_t h) {
  char text[24];
  std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(h));
  return text;
}

// A handle and the chain behind it: its kind, purpose, creator, last releaser and what the
// releaser waited for before (as known now), `depth` links on.
std::string chain(uint64_t handle, int depth) {
  const HANDLE h = reinterpret_cast<HANDLE>(handle);
  std::string text = hexh(handle) + " (" + kind_of(h) + ")";
  const HandleRecord* r = handle_record(h, false);
  if (!r) return text + " [not seen created or released]";
  if (r->purpose[0]) text += " {" + std::string(r->purpose) + "}";
  if (r->created_at) text += " made by thread " + std::to_string(r->created_by) + " at " + where(r->created_at);
  if (!r->releases) return text + "; never released through the title's imports or a note of ours";
  const uint64_t now = GetTickCount64();
  text += "; released " + std::to_string(r->releases) + "x, last by thread " + std::to_string(r->released_by) + " at " +
          (r->released_how ? std::string(r->released_how) : where(r->released_at)) + " " + std::to_string(now - r->released_tick) + " ms ago";
  if (r->before_handle) {
    text += "; that thread had waited " + std::to_string(r->before_ms) + " ms at " + where(r->before_at) + ", ending " +
            std::to_string(r->released_tick - r->before_end) + " ms before the release, for ";
    text += depth < 3 ? "<" + chain(r->before_handle, depth + 1) + ">" : hexh(r->before_handle);
  }
  if (r->before_sleeps) {
    text += "; it slept " + std::to_string(r->before_slept_ms) + " ms in " + std::to_string(r->before_sleeps) + " sleeps since (last at " +
            where(r->before_sleep_at) + ")";
  }
  return text;
}

struct Site {
  const void* at;
  uint64_t count, total_ms;
};
std::mutex g_sites_lock;
std::vector<Site> g_sites;

void note_release(HANDLE h, void* at, const char* how) {
  HandleRecord* r = handle_record(h, true);
  if (!r) return;
  const ThreadRecord* t = thread_record();
  r->releases++;
  r->released_by = GetCurrentThreadId();
  r->released_at = at;
  r->released_how = how;
  r->released_tick = GetTickCount64();
  r->before_handle = t ? t->wait_handle : 0;
  r->before_at = t ? t->wait_at : nullptr;
  r->before_ms = t ? t->wait_ms : 0;
  r->before_end = t ? t->wait_end : 0;
  r->before_slept_ms = t ? t->slept_ms : 0;
  r->before_sleeps = t ? t->sleeps : 0;
  r->before_sleep_at = t ? t->sleep_at : nullptr;
}

void note_created(HANDLE h, void* at) {
  if (HandleRecord* r = handle_record(h, true)) {
    r->created_by = GetCurrentThreadId();
    r->created_at = at;
  }
}

void waited(void* from, DWORD count, const HANDLE* handles, BOOL all, DWORD timeout, DWORD result, uint64_t t0) {
  const uint64_t end = GetTickCount64(), ms = end - t0;
  // The handle that ended the wait (the first for a wait for all, or a timeout).
  const DWORD index = !all && result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count ? result - WAIT_OBJECT_0 : 0;
  const uint64_t which = count ? reinterpret_cast<uint64_t>(handles[index]) : 0;
  if (ms >= 2) {
    if (ThreadRecord* t = thread_record()) {
      t->wait_handle = which;
      t->wait_at = from;
      t->wait_ms = ms;
      t->wait_end = end;
      t->slept_ms = 0;
      t->sleeps = 0;
      t->sleep_at = nullptr;
    }
  }
  if (ms < g_threshold_ms) return;
  uint64_t site_count = 0, site_total = 0;
  {
    std::lock_guard g(g_sites_lock);
    Site* s = nullptr;
    for (Site& k : g_sites) {
      if (k.at == from) s = &k;
    }
    if (!s) {
      g_sites.push_back({from, 0, 0});
      s = &g_sites.back();
    }
    site_count = ++s->count;
    site_total = s->total_ms += ms;
  }
  if (site_count > 12 && site_count % 50 != 0) return;
  if (g_told.fetch_add(1, std::memory_order_relaxed) >= kMaxLines) return;
  if (site_count > 12) {
    logf("wait: site %s: %llu long waits, %llu ms in all; this one in full:", where(from).c_str(), static_cast<unsigned long long>(site_count),
         static_cast<unsigned long long>(site_total));
  }
  std::string others;
  for (DWORD k = 0; k < count && k < 6; ++k) {
    if (k == index) continue;
    others += (others.empty() ? "; with " : ", ") + hexh(reinterpret_cast<uint64_t>(handles[k])) + " (" + kind_of(handles[k]) + ")";
  }
  logf("wait: thread %lu waited %llu ms at %s (timeout %s, result 0x%lx%s) for %s%s", GetCurrentThreadId(), static_cast<unsigned long long>(ms),
       where(from).c_str(), timeout == INFINITE ? "infinite" : std::to_string(timeout).c_str(), result, all && count > 1 ? ", all" : "",
       chain(which, 0).c_str(), others.c_str());
}

DWORD WINAPI my_wait_one(HANDLE h, DWORD timeout) {
  static const WaitOne real = host<WaitOne>("WaitForSingleObject");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(h, timeout);
  waited(_ReturnAddress(), 1, &h, FALSE, timeout, r, t0);
  return r;
}

DWORD WINAPI my_wait_one_ex(HANDLE h, DWORD timeout, BOOL alertable) {
  static const WaitOneEx real = host<WaitOneEx>("WaitForSingleObjectEx");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(h, timeout, alertable);
  waited(_ReturnAddress(), 1, &h, FALSE, timeout, r, t0);
  return r;
}

DWORD WINAPI my_wait_many(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout) {
  static const WaitMany real = host<WaitMany>("WaitForMultipleObjects");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(count, handles, all, timeout);
  waited(_ReturnAddress(), count, handles, all, timeout, r, t0);
  return r;
}

DWORD WINAPI my_wait_many_ex(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout, BOOL alertable) {
  static const WaitManyEx real = host<WaitManyEx>("WaitForMultipleObjectsEx");
  const uint64_t t0 = GetTickCount64();
  const DWORD r = real(count, handles, all, timeout, alertable);
  waited(_ReturnAddress(), count, handles, all, timeout, r, t0);
  return r;
}

HANDLE WINAPI my_create_event_a(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL initial, LPCSTR name) {
  static const CreateEventA_t real = host<CreateEventA_t>("CreateEventA");
  const HANDLE h = real(sa, manual, initial, name);
  note_created(h, _ReturnAddress());
  return h;
}

HANDLE WINAPI my_create_event_w(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL initial, LPCWSTR name) {
  static const CreateEventW_t real = host<CreateEventW_t>("CreateEventW");
  const HANDLE h = real(sa, manual, initial, name);
  note_created(h, _ReturnAddress());
  return h;
}

HANDLE WINAPI my_create_event_ex_w(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access) {
  static const CreateEventExW_t real = host<CreateEventExW_t>("CreateEventExW");
  const HANDLE h = real(sa, name, flags, access);
  note_created(h, _ReturnAddress());
  return h;
}

HANDLE WINAPI my_create_semaphore_ex_w(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name, DWORD flags, DWORD access) {
  static const CreateSemaphoreExW_t real = host<CreateSemaphoreExW_t>("CreateSemaphoreExW");
  const HANDLE h = real(sa, initial, maximum, name, flags, access);
  note_created(h, _ReturnAddress());
  return h;
}

HANDLE WINAPI my_create_semaphore_w(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name) {
  static const CreateSemaphoreW_t real = host<CreateSemaphoreW_t>("CreateSemaphoreW");
  const HANDLE h = real(sa, initial, maximum, name);
  note_created(h, _ReturnAddress());
  return h;
}

BOOL WINAPI my_set_event(HANDLE h) {
  static const SetEvent_t real = host<SetEvent_t>("SetEvent");
  note_release(h, _ReturnAddress(), nullptr);
  return real(h);
}

BOOL WINAPI my_release_semaphore(HANDLE h, LONG count, LPLONG previous) {
  static const ReleaseSemaphore_t real = host<ReleaseSemaphore_t>("ReleaseSemaphore");
  note_release(h, _ReturnAddress(), nullptr);
  return real(h, count, previous);
}

void slept(void* from, DWORD ms) {
  if (ThreadRecord* t = thread_record()) {
    t->slept_ms += ms;
    t->sleeps++;
    t->sleep_at = from;
  }
}

void WINAPI my_sleep(DWORD ms) {
  static const Sleep_t real = host<Sleep_t>("Sleep");
  real(ms);
  slept(_ReturnAddress(), ms);
}

DWORD WINAPI my_sleep_ex(DWORD ms, BOOL alertable) {
  static const SleepEx_t real = host<SleepEx_t>("SleepEx");
  const DWORD r = real(ms, alertable);
  slept(_ReturnAddress(), ms);
  return r;
}

}  // namespace

bool wait_trace_on() { return g_on; }

void wait_trace_note_set(void* handle, const char* by) {
  if (g_on) note_release(static_cast<HANDLE>(handle), _ReturnAddress(), by);
}

void wait_trace_note_purpose(void* handle, const char* text) {
  if (!g_on) return;
  if (HandleRecord* r = handle_record(static_cast<HANDLE>(handle), true)) {
    std::snprintf(r->purpose, sizeof r->purpose, "%s", text);
  }
}

void add_wait_trace(std::vector<Function>& out) {
  char text[16] = {};
  if (!GetEnvironmentVariableA("AMERICAS_TRACE_WAITS", text, sizeof text)) return;
  const unsigned long ms = std::strtoul(text, nullptr, 10);
  g_threshold_ms = ms > 1 ? static_cast<uint32_t>(ms) : 200;
  g_handles = new HandleRecord[kHandles];
  g_threads = new ThreadRecord[kThreads];
  g_on = true;
  logf("wait: the title's kernel waits over %u ms are logged, with who released what they waited for", g_threshold_ms);
  for (const char* dll : {"kernel32.dll", "KERNEL32.dll", "kernelbase.dll", "KERNELBASE.dll", "api-ms-win-core-synch-l1-1-0.dll",
                          "api-ms-win-core-synch-l1-2-0.dll"}) {
    out.push_back(Function{dll, "WaitForSingleObject", reinterpret_cast<void*>(&my_wait_one)});
    out.push_back(Function{dll, "WaitForSingleObjectEx", reinterpret_cast<void*>(&my_wait_one_ex)});
    out.push_back(Function{dll, "WaitForMultipleObjects", reinterpret_cast<void*>(&my_wait_many)});
    out.push_back(Function{dll, "WaitForMultipleObjectsEx", reinterpret_cast<void*>(&my_wait_many_ex)});
    out.push_back(Function{dll, "CreateEventA", reinterpret_cast<void*>(&my_create_event_a)});
    out.push_back(Function{dll, "CreateEventW", reinterpret_cast<void*>(&my_create_event_w)});
    out.push_back(Function{dll, "CreateEventExW", reinterpret_cast<void*>(&my_create_event_ex_w)});
    out.push_back(Function{dll, "CreateSemaphoreExW", reinterpret_cast<void*>(&my_create_semaphore_ex_w)});
    out.push_back(Function{dll, "CreateSemaphoreW", reinterpret_cast<void*>(&my_create_semaphore_w)});
    out.push_back(Function{dll, "SetEvent", reinterpret_cast<void*>(&my_set_event)});
    out.push_back(Function{dll, "ReleaseSemaphore", reinterpret_cast<void*>(&my_release_semaphore)});
    out.push_back(Function{dll, "Sleep", reinterpret_cast<void*>(&my_sleep)});
    out.push_back(Function{dll, "SleepEx", reinterpret_cast<void*>(&my_sleep_ex)});
  }
}

}  // namespace am::rt::hle

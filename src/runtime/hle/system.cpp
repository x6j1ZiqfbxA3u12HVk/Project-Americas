// Threads and system information. For now these forward to the host unchanged and are marked
// `passthrough`: threads and topology still lack the console-to-host processor mapping, and the
// memory status still reports the host's (plan, section 5.3). Memory is in xmem.cpp.
// Thread start and exit already reach title modules through the launcher's TLS callback.

#include <windows.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "runtime/console.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

// The device type (the SDK's XSystemGetDeviceType page: Series S is XboxScarlettLockhart, Series
// X XboxScarlettAnaconda, a PC Pc). It is no runtime call: code linked into the title reads the
// console's ConsoleMode from HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM through
// RegOpenKeyW and RegQueryValueExW (the only registry functions the game imports, with
// RegCloseKey), and a missing value means a PC. The key, the value and its numbers (0x60 Series S,
// 0x64 Series X) as ref\larp-main reads them (crates\larp-hle\src\modules\xsystem.rs,
// device_type). Unanswered, the game read this PC's registry, took it for a PC and sized itself as
// a Series X whatever the console setting said: 4K targets, 11.4 GiB of its own memory (run 60).
constexpr wchar_t kOemKey[] = LR"(Software\Microsoft\Windows NT\CurrentVersion\OEM)";
constexpr wchar_t kConsoleMode[] = L"ConsoleMode";
char g_oem_key_tag;  // our key's handle is its address: never a host handle
HKEY oem_key() { return reinterpret_cast<HKEY>(&g_oem_key_tag); }

DWORD console_mode() { return current_console().console == Console::SeriesX ? 0x64 : 0x60; }

LSTATUS WINAPI my_RegOpenKeyW(HKEY root, LPCWSTR sub, PHKEY out) {
  if (root == oem_key()) return ERROR_FILE_NOT_FOUND;  // it has no subkeys
  if (root == HKEY_LOCAL_MACHINE && sub && out && _wcsicmp(sub, kOemKey) == 0) {
    *out = oem_key();
    return ERROR_SUCCESS;
  }
  return RegOpenKeyW(root, sub, out);
}

LSTATUS WINAPI my_RegQueryValueExW(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data, LPDWORD size) {
  if (key != oem_key()) return RegQueryValueExW(key, name, reserved, type, data, size);
  if (!name || _wcsicmp(name, kConsoleMode) != 0) return ERROR_FILE_NOT_FOUND;
  if (data && !size) return ERROR_INVALID_PARAMETER;
  if (type) *type = REG_DWORD;
  static std::atomic<bool> told{false};
  if (!told.exchange(true)) logf("system: the game read the device type: %s (ConsoleMode 0x%lx)", current_console().name, console_mode());
  if (!size) return ERROR_SUCCESS;
  const DWORD room = *size;
  *size = sizeof(DWORD);
  if (!data) return ERROR_SUCCESS;
  if (room < sizeof(DWORD)) return ERROR_MORE_DATA;
  const DWORD mode = console_mode();
  std::memcpy(data, &mode, sizeof mode);
  return ERROR_SUCCESS;
}

LSTATUS WINAPI my_RegCloseKey(HKEY key) { return key == oem_key() ? ERROR_SUCCESS : RegCloseKey(key); }

// Thread placement (2026-12-14). On the console a title owns seven cores, fourteen processors, and
// pins its threads to them (the GDK's "Floating threads" page: a thread that floats onto a
// title-critical core stalls it); ref\larp (crates\larp-hle\src\modules\placement.rs) reads
// the title's only placement call as SetThreadGroupAffinity over those fourteen numbers, the five
// recording threads sharing 8-12, and the video library's SetThreadAffinityMask with one
// processor. On a PC the processors are shared with the system, other programs and our own
// threads (submissions, scans, uploads), and Windows numbers a core's two hardware threads next to
// each other: a console mask pins a title thread to one hardware thread it cannot leave while ours
// run there (ref\larp, kernel traces: the twin of a recording thread's processor busy 76-84% of
// its running time), and masks past the PC's processors fail. So a title's mask is not passed on:
// the thread keeps every processor the process has and Windows places it, as ref\larp does on a
// host whose cores are all alike (its default). Each mask is logged once.
void note_placement(const char* call, uint64_t mask) {
  static std::mutex lock;
  static std::vector<uint64_t> said;
  std::lock_guard g(lock);
  if (std::find(said.begin(), said.end(), mask) != said.end()) return;
  said.push_back(mask);
  logf("system: %s places a thread on console processors (mask 0x%llx): not passed on, Windows places it", call,
       static_cast<unsigned long long>(mask));
}

DWORD_PTR WINAPI my_SetThreadAffinityMask(HANDLE thread, DWORD_PTR mask) {
  if (!mask) return SetThreadAffinityMask(thread, mask);  // invalid as it is: the host's answer
  note_placement("SetThreadAffinityMask", mask);
  GROUP_AFFINITY now{};
  if (!GetThreadGroupAffinity(thread, &now)) return 0;  // not a thread handle: the call's failure
  return now.Mask;  // the mask it had, as the call would have answered
}

BOOL WINAPI my_SetThreadGroupAffinity(HANDLE thread, const GROUP_AFFINITY* affinity, PGROUP_AFFINITY previous) {
  if (!affinity || !affinity->Mask) return SetThreadGroupAffinity(thread, affinity, previous);
  note_placement("SetThreadGroupAffinity", affinity->Mask);
  GROUP_AFFINITY now{};
  if (!GetThreadGroupAffinity(thread, &now)) return FALSE;
  if (previous) *previous = now;
  return TRUE;
}

// Thread priorities (2026-12-17). On the console a title's threads share its own cores only, so
// its levels rank them against each other. On a PC they rank them against everything else too: the
// title asks time-critical for 8 threads and highest for 14 (this PC has 8 hardware threads), and
// our threads that its frames wait on (the storage workers, the tile mapper, the pipeline makers)
// waited for a ready one to block or end its quantum: storage requests waited 10-45 ms for an idle
// worker (runs 1217-1853, -1913, -2037: workers 1-25% busy) whatever level they ran at. ref\pengvin
// records the level (crates\pengvin-win32\src\thread.rs, SetThreadPriority: "record-only") and
// leaves every title thread at the host's normal level, and runs 90 fps. So here: the level is kept
// for GetThreadPriority, the thread stays as Windows made it. Kept by thread id with the thread's
// creation time, so a later thread given the same id is not answered for. Background mode (asked
// of the current thread only) is kept the same way.
struct Asked {
  int priority = THREAD_PRIORITY_NORMAL;
  bool background = false;
  FILETIME created{};
};
std::mutex g_asked_lock;
std::unordered_map<DWORD, Asked> g_asked;  // by thread id

bool created_at(HANDLE thread, FILETIME* created) {
  FILETIME exited, kernel, user;
  return GetThreadTimes(thread, created, &exited, &kernel, &user) != 0;
}

bool same_time(const FILETIME& a, const FILETIME& b) { return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime; }

// The entry for `thread` (one made now if missing or another thread's), or null: not a thread.
Asked* asked_for(HANDLE thread, DWORD* id) {
  *id = GetThreadId(thread);
  FILETIME created{};
  if (!*id || !created_at(thread, &created)) return nullptr;
  Asked& a = g_asked[*id];
  if (!same_time(a.created, created)) {
    a = Asked{};
    a.priority = GetThreadPriority(thread);  // (the level Windows has: normal unless we set it)
    if (a.priority == THREAD_PRIORITY_ERROR_RETURN) a.priority = THREAD_PRIORITY_NORMAL;
    a.created = created;
  }
  return &a;
}

BOOL WINAPI my_SetThreadPriority(HANDLE thread, int priority) {
  const bool begin = priority == THREAD_MODE_BACKGROUND_BEGIN, end = priority == THREAD_MODE_BACKGROUND_END;
  if (!begin && !end && priority != THREAD_PRIORITY_IDLE && priority != THREAD_PRIORITY_TIME_CRITICAL &&
      (priority < THREAD_PRIORITY_LOWEST || priority > THREAD_PRIORITY_HIGHEST)) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  DWORD id = 0;
  {
    std::lock_guard g(g_asked_lock);
    Asked* a = asked_for(thread, &id);
    if (!a) {
      SetLastError(ERROR_INVALID_HANDLE);
      return FALSE;
    }
    if (begin || end) {
      if (id != GetCurrentThreadId()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
      }
      if (a->background == begin) {
        SetLastError(begin ? ERROR_THREAD_MODE_ALREADY_BACKGROUND : ERROR_THREAD_MODE_NOT_BACKGROUND);
        return FALSE;
      }
      a->background = begin;
    } else {
      a->priority = priority;
    }
  }
  static std::mutex lock;
  static std::vector<int> said;
  std::lock_guard g(lock);
  if (std::find(said.begin(), said.end(), priority) == said.end()) {
    said.push_back(priority);
    logf("system: the game asks thread priority %d: kept for GetThreadPriority, not passed on (its threads run at the host's normal level)", priority);
  }
  return TRUE;
}

int WINAPI my_GetThreadPriority(HANDLE thread) {
  std::lock_guard g(g_asked_lock);
  DWORD id = 0;
  const Asked* a = asked_for(thread, &id);
  if (!a) return GetThreadPriority(thread);  // not a thread: the host's failure
  return a->priority;
}

}  // namespace

int title_thread_priority() { return my_GetThreadPriority(GetCurrentThread()); }

void add_system(std::vector<Function>& out) {
#define AM_PASS(name) Function{nullptr, #name, reinterpret_cast<void*>(&::name), true}
  out.insert(out.end(), {
      AM_PASS(CreateThread), AM_PASS(ExitThread), AM_PASS(_beginthreadex), AM_PASS(_beginthread),
      AM_PASS(_endthreadex), AM_PASS(GetThreadGroupAffinity), AM_PASS(SetThreadIdealProcessor), AM_PASS(SetThreadIdealProcessorEx),
      AM_PASS(GetThreadIdealProcessorEx), AM_PASS(SetThreadSelectedCpuSets), AM_PASS(SetProcessAffinityMask),
      AM_PASS(GetProcessAffinityMask), AM_PASS(GlobalMemoryStatusEx), AM_PASS(GetLogicalProcessorInformation),
      AM_PASS(GetLogicalProcessorInformationEx), AM_PASS(GetSystemInfo), AM_PASS(GetNativeSystemInfo),
      AM_PASS(GetSystemCpuSetInformation), AM_PASS(GetActiveProcessorCount), AM_PASS(GetMaximumProcessorCount),
  });
#undef AM_PASS
  out.push_back(Function{nullptr, "SetThreadAffinityMask", reinterpret_cast<void*>(&my_SetThreadAffinityMask)});
  out.push_back(Function{nullptr, "SetThreadGroupAffinity", reinterpret_cast<void*>(&my_SetThreadGroupAffinity)});
  out.push_back(Function{nullptr, "SetThreadPriority", reinterpret_cast<void*>(&my_SetThreadPriority)});
  out.push_back(Function{nullptr, "GetThreadPriority", reinterpret_cast<void*>(&my_GetThreadPriority)});
  out.push_back(Function{"advapi32.dll", "RegOpenKeyW", reinterpret_cast<void*>(&my_RegOpenKeyW)});
  out.push_back(Function{"advapi32.dll", "RegQueryValueExW", reinterpret_cast<void*>(&my_RegQueryValueExW)});
  out.push_back(Function{"advapi32.dll", "RegCloseKey", reinterpret_cast<void*>(&my_RegCloseKey)});
}

}  // namespace am::rt::hle

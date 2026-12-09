// Threads and system information. For now these forward to the host unchanged and are marked
// `passthrough`: threads and topology still lack the console-to-host processor mapping, and the
// memory status still reports the host's (plan, section 5.3). Memory is in xmem.cpp.
// Thread start and exit already reach title modules through the launcher's TLS callback.

#include <windows.h>
#include <process.h>

#include <atomic>
#include <cstring>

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

}  // namespace

void add_system(std::vector<Function>& out) {
#define AM_PASS(name) Function{nullptr, #name, reinterpret_cast<void*>(&::name), true}
  out.insert(out.end(), {
      AM_PASS(CreateThread), AM_PASS(ExitThread), AM_PASS(_beginthreadex), AM_PASS(_beginthread),
      AM_PASS(_endthreadex), AM_PASS(SetThreadAffinityMask), AM_PASS(SetThreadGroupAffinity),
      AM_PASS(GetThreadGroupAffinity), AM_PASS(SetThreadIdealProcessor), AM_PASS(SetThreadIdealProcessorEx),
      AM_PASS(GetThreadIdealProcessorEx), AM_PASS(SetThreadSelectedCpuSets), AM_PASS(SetProcessAffinityMask),
      AM_PASS(GetProcessAffinityMask), AM_PASS(GlobalMemoryStatusEx), AM_PASS(GetLogicalProcessorInformation),
      AM_PASS(GetLogicalProcessorInformationEx), AM_PASS(GetSystemInfo), AM_PASS(GetNativeSystemInfo),
      AM_PASS(GetSystemCpuSetInformation), AM_PASS(GetActiveProcessorCount), AM_PASS(GetMaximumProcessorCount),
  });
#undef AM_PASS
  out.push_back(Function{"advapi32.dll", "RegOpenKeyW", reinterpret_cast<void*>(&my_RegOpenKeyW)});
  out.push_back(Function{"advapi32.dll", "RegQueryValueExW", reinterpret_cast<void*>(&my_RegQueryValueExW)});
  out.push_back(Function{"advapi32.dll", "RegCloseKey", reinterpret_cast<void*>(&my_RegCloseKey)});
}

}  // namespace am::rt::hle

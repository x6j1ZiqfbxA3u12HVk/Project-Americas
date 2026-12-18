// americas_rt.dll: parses the launcher's command line, loads the title and runs it.
//
//   americas [--title <exe>] [--force-relocation] [--unimplemented zero|trap]
//            [--allow-missing-cpu-features] [--console auto|series_s|series_x]
//            [--memory-limit <MiB>] [--timeout <seconds>]
//            [--compile [lifted | lifted-used]] [-- <title arguments>]
//
// --memory-limit caps the process's committed memory (a job object, which counts private memory;
// the physical page pool holds itself to the same cap); --timeout ends the run after that many
// seconds, report written. Both are for unattended test runs. --console overrides americas.ini.
// --compile makes the lifted compute pipelines before a run and ends, the title not run, with a
// live view of the progress (compile.h); `lifted-used` (the default): the programs the last runs
// dispatched (cache\d3d12\used.txt); `lifted`: every installed lifted compute program, with the
// title root signatures runs kept (cache\d3d12\title-roots).
//
// Without --title it runs the executable MicrosoftGame.Config names in game_dir (americas.ini).

#include <windows.h>
#include <timeapi.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/config.h"
#include "core/progress.h"
#include "core/text.h"
#include "host/system.h"
#include "runtime/compile.h"
#include "runtime/console.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/host.h"
#include "runtime/files/console_paths.h"
#include "runtime/hle/registry.h"
#include "runtime/launcher_api.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"
#include "runtime/process.h"
#include "runtime/title_config.h"

// The TLS carriers (runtime/tls.h): imported, so Windows loads them with their slots.
extern "C" __declspec(dllimport) void* am_tls_carrier_1();
extern "C" __declspec(dllimport) void* am_tls_carrier_2();
extern "C" __declspec(dllimport) void* am_tls_carrier_3();
extern "C" __declspec(dllimport) void* am_tls_carrier_4();

namespace {

using namespace am;

int usage() {
  std::fprintf(stderr,
               "usage: americas [--title <exe>] [--force-relocation] [--unimplemented zero|trap]\n"
               "                [--allow-missing-cpu-features] [--console auto|series_s|series_x]\n"
               "                [--memory-limit <MiB>] [--timeout <seconds>]\n"
               "                [--compile [lifted | lifted-used]] [-- <title arguments>]\n");
  return 2;
}

void thread_hook(void* /*module*/, unsigned long reason) {
  if (rt::TitleProcess* p = rt::process()) p->on_thread(reason);
}

rt::TitleProcess* g_title = nullptr;

bool limit_memory(uint64_t mib) {
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) return false;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
  limits.ProcessMemoryLimit = static_cast<SIZE_T>(mib) << 20;
  return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) &&
         AssignProcessToJobObject(job, GetCurrentProcess());
}

DWORD WINAPI watchdog(void* seconds) {
  Sleep(static_cast<DWORD>(reinterpret_cast<uintptr_t>(seconds)) * 1000);
  rt::logf("timeout: ending the run after %llu s", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(seconds)));
  if (g_title) {
    g_title->dump_threads();
    g_title->write_report();
  }
  TerminateProcess(GetCurrentProcess(), 3);
  return 0;
}

// A hang: once frames are presented, none for kHangSeconds (the GPU or the title stopped for good:
// runs 1218-0245 and 1218-0257 sat with the GPU idle and the log going on, until ended by hand).
// Every thread's stack to hang.txt, the report, and the run ended, as at the timeout. A long load
// presents its loading screen meanwhile; a pipeline the driver compiles holds a frame 5 s at most.
DWORD WINAPI hang_watch(void*) {
  constexpr uint64_t kHangSeconds = 90;
  uint64_t seen = 0, since = GetTickCount64();
  for (;;) {
    Sleep(5000);
    const uint64_t now = rt::d3d12x::frames_presented();
    if (now != seen) {
      seen = now;
      since = GetTickCount64();
      continue;
    }
    if (seen < 100 || GetTickCount64() - since < kHangSeconds * 1000) continue;  // (armed once frames go)
    rt::logf("hang: no frame presented for %llu s (after frame %llu): every thread's stack to hang.txt, the run ended",
             static_cast<unsigned long long>(kHangSeconds), static_cast<unsigned long long>(seen));
    if (g_title) {
      g_title->dump_threads();
      g_title->write_report();
    }
    TerminateProcess(GetCurrentProcess(), 4);
    return 0;
  }
}

}  // namespace

extern "C" __declspec(dllexport) int am_launch(const rt::LauncherInfo* info) {
  if (!info || info->version != 2) return 2;
  volatile void* carriers[] = {am_tls_carrier_1(), am_tls_carrier_2(), am_tls_carrier_3(), am_tls_carrier_4()};
  (void)carriers;
  std::vector<std::string> warnings;
  const Config config = load_config(warnings);

  rt::RunOptions options;
  uint64_t memory_limit_mib = 0, timeout_s = 0;
  std::string compile;
  std::string console_setting = config.console;
  options.logs_dir = config.logs_dir();
  options.cache_dir = config.cache_dir();
  options.image_window = info->image_window;
  for (int i = 1; i < info->argc; ++i) {
    const std::wstring a = info->argv[i];
    if (a == L"--title" && i + 1 < info->argc) {
      options.title = info->argv[++i];
    } else if (a == L"--console" && i + 1 < info->argc) {
      console_setting = narrow(info->argv[++i]);
    } else if (a == L"--force-relocation") {
      options.force_relocation = true;
    } else if (a == L"--compile") {
      // --compile [lifted | lifted-used]: an optional word after it.
      compile = "lifted-used";
      if (i + 1 < info->argc && (std::wstring(info->argv[i + 1]) == L"all" || std::wstring(info->argv[i + 1]) == L"used" ||
                                 std::wstring(info->argv[i + 1]) == L"lifted" || std::wstring(info->argv[i + 1]) == L"lifted-used")) {
        compile = narrow(info->argv[++i]);
      }
    } else if (a == L"--allow-missing-cpu-features") {
      options.allow_missing_cpu_features = true;
    } else if (a == L"--memory-limit" && i + 1 < info->argc) {
      memory_limit_mib = wcstoull(info->argv[++i], nullptr, 10);
      if (!memory_limit_mib) return usage();
    } else if (a == L"--timeout" && i + 1 < info->argc) {
      timeout_s = wcstoull(info->argv[++i], nullptr, 10);
      if (!timeout_s) return usage();
    } else if (a == L"--unimplemented" && i + 1 < info->argc) {
      const std::wstring mode = info->argv[++i];
      if (mode == L"zero") options.unimplemented = rt::UnimplementedMode::Zero;
      else if (mode == L"trap") options.unimplemented = rt::UnimplementedMode::Trap;
      else return usage();
    } else if (a == L"--") {
      for (++i; i < info->argc; ++i) options.args.push_back(info->argv[i]);
    } else {
      return usage();
    }
  }
  if (!compile.empty()) return rt::compile_everything(compile, options.cache_dir, options.logs_dir);
  if (options.title.empty()) {
    if (config.game_dir.empty()) {
      std::fprintf(stderr, "no --title and no game_dir in %s\n", narrow(config.ini_path.wstring()).c_str());
      return usage();
    }
    options.title = rt::read_title_config(config.game_dir).executable;
    if (options.title.empty()) {
      std::fprintf(stderr, "MicrosoftGame.Config in %s names no executable\n", narrow(config.game_dir.wstring()).c_str());
      return 1;
    }
  }

  rt::log_open(options.logs_dir / L"run.log");
  // Pipelines the run has to compile itself: a progress line in its console every few seconds.
  core::Progress::get().set_sink(&rt::log_line);
  for (const std::string& w : warnings) rt::logf("warning: %s", w.c_str());
  rt::logf("title %s", narrow(options.title.wstring()).c_str());
  rt::set_title_config(rt::read_title_config(options.title.parent_path()));
  rt::files::configure({options.title.parent_path(), config.userdata_dir() / L"persistent", config.userdata_dir() / L"temp"});
  if (const rt::TitleConfig& tc = rt::title_config(); tc.title_id) {
    rt::logf("title id %08X, %s %s", tc.title_id, tc.identity_name.c_str(), tc.version.c_str());
  }
  if (memory_limit_mib) {
    if (!limit_memory(memory_limit_mib)) rt::logf("cannot limit memory: error %lu", GetLastError());
    else rt::logf("memory limited to %llu MiB", static_cast<unsigned long long>(memory_limit_mib));
  }
  if (!rt::mem::host_supports_placeholders()) {
    rt::logf("this Windows lacks placeholder memory (VirtualAlloc2, MapViewOfFile3): Windows 10 1803 or later is needed");
    return 1;
  }
  const host::MemoryInfo host_memory = host::memory_info();
  rt::Console console = rt::Console::SeriesS;
  if (!rt::choose_console(console_setting, host_memory.total_physical, &console)) return usage();
  rt::set_console(console);
  const rt::ConsoleProfile& profile = rt::current_console();
  rt::mem::MemoryOptions memory;
  memory.physical_bytes = profile.title_memory;
  memory.commit_cap = memory_limit_mib << 20;
  rt::mem::configure_title_memory(memory);
  rt::logf("console %s (setting %s): title memory %s; host RAM %s, commit limit %s", profile.name,
           console_setting.c_str(), format_bytes(profile.title_memory).c_str(),
           format_bytes(host_memory.total_physical).c_str(), format_bytes(host_memory.commit_limit).c_str());
  if (timeout_s) {
    CloseHandle(CreateThread(nullptr, 0, &watchdog, reinterpret_cast<void*>(static_cast<uintptr_t>(timeout_s)), 0, nullptr));
  }

  CloseHandle(CreateThread(nullptr, 0, &hang_watch, nullptr, 0, nullptr));

  // The system timer at 1 ms, as the console's: the title calls the system's Sleep and waits with
  // timeouts itself (a Sleep(1) retry loop in its job code, game+0x4b01), and at Windows' default
  // of 15.6 ms each such sleep lasted 15 times the console's. Kept when the window is covered or
  // minimized (Windows 11 drops a process's resolution then unless told otherwise).
  {
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    throttling.StateMask = 0;  // (not ignored)
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling);
    const MMRESULT timer = timeBeginPeriod(1);
    rt::logf("system timer: 1 ms asked (%s)", timer == TIMERR_NOERROR ? "set" : "refused");
  }

  g_title = new rt::TitleProcess(options);  // lives until the process ends
  std::string error;
  if (!g_title->load(error)) {
    rt::logf("load failed: %s", error.c_str());
    g_title->write_report();
    return 1;
  }
  *info->thread_hook = &thread_hook;
  if (char text[16] = {}; GetEnvironmentVariableA("AMERICAS_SAMPLE", text, sizeof text)) {
    g_title->start_sampler(static_cast<unsigned>(std::strtoul(text, nullptr, 10)));
  }
  const int code = g_title->run();
  rt::logf("%s returned %d", g_title->executable()->name.c_str(), code);
  g_title->write_report();
  return code;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
  // The title usually ends the process itself (exit): keep its report.
  if (reason == DLL_PROCESS_DETACH && reserved && g_title) g_title->write_report();
  return TRUE;
}

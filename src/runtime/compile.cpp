#include "runtime/compile.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <fstream>
#include <thread>
#include <map>
#include <atomic>
#include <set>
#include <string>
#include <vector>

#include "core/compile_state.h"
#include "core/progress.h"
#include "core/text.h"
#include "host/system.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/log.h"
#include "shader/translate.h"

namespace am::rt {
namespace {

namespace fs = std::filesystem;

constexpr const char* kWorkerEnv = "AMERICAS_COMPILE_WORKER";
// One item alone (a suspect after a crash): its name as the log gives it.
constexpr const char* kOneEnv = "AMERICAS_COMPILE_ONE";

void log_sink(const std::string& line) { log_line(line); }

// The worker's exit code after a caught crash of the driver's compiler: start a new worker.
constexpr DWORD kRestart = 4;
fs::path g_failures_file;
void after_compiler_crash() {
  d3d12x::save_pipeline_cache();
  if (!g_failures_file.empty()) core::Progress::get().write_failures(g_failures_file);
  logf("compile: the driver's compiler crashed (the pipeline is on compiler-crashes.txt): this worker ends, a new one goes on");
  std::fflush(stdout);
  TerminateProcess(GetCurrentProcess(), kRestart);
}

std::string env(const char* name) {
  char text[2048] = {};
  const DWORD n = GetEnvironmentVariableA(name, text, sizeof text);
  return n && n < sizeof text ? std::string(text, n) : std::string();
}

// ---- the worker: the compiles themselves ----

// Lifted programs are compiled already (am-shaders lift --install): only the driver's part, the
// compute pipelines the game will ask for (prebuild_lifted_compute), then the graphics and mesh
// pipelines runs made (prebuild_lifted_graphics: their recipes). `lifted`: every installed
// lifted compute program; `lifted-used`: those game runs dispatched (the last run's used.txt first, then every run's pairs.txt), after a
// re-lift (user, 2026-12-08: not every lifted program with every root signature).
int work(const std::string& mode, const fs::path& cache, const fs::path& logs) {
  log_console(false);  // the console shows the progress view; the log file has every line
  log_open(logs / "compile.log");
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  core::Progress& progress = core::Progress::get();
  progress.set_sink(&log_sink);
  progress.use_dashboard(true);
  const std::wstring cache_w = cache.wstring();

  const std::string one = env(kOneEnv);
  if (!one.empty()) {
    // A suspect alone: "lifted <marker> with <title root>", "graphics <hash>" or "mesh <hash>".
    logf("compile: %s alone", one.c_str());
    progress.line("compile: trying " + one + " alone");
    if (one.rfind("graphics ", 0) == 0 || one.rfind("mesh ", 0) == 0) {
      const int failed = d3d12x::prebuild_lifted_graphics(cache_w, one);
      progress.dashboard(true);
      return failed ? 1 : 0;
    }
    if (one.rfind("lifted ", 0) != 0) {
      logf("compile: %s is not a lifted pipeline", one.c_str());
      return 1;
    }
    const std::string marker = one.substr(7, one.find(' ', 7) == std::string::npos ? std::string::npos : one.find(' ', 7) - 7);
    const int failed = d3d12x::prebuild_lifted_compute(cache_w, marker);
    progress.dashboard(true);
    return failed ? 1 : 0;
  }

  if (mode != "lifted" && mode != "lifted-used") {
    logf("compile: no such mode \"%s\" (lifted, lifted-used)", mode.c_str());
    std::printf("compile: no such mode \"%s\" (lifted, lifted-used)\n", mode.c_str());
    return 2;
  }
  logf("compile: %s", mode.c_str());
  const fs::path failures_file = logs / "compile-failures.txt";
  g_failures_file = failures_file;
  d3d12x::set_after_compiler_crash(&after_compiler_crash);
  progress.set_activity("starting");
  const bool used_only = mode == "lifted-used";
  progress.set_phase(used_only ? "lifted compute pipelines: the compute programs game runs used, with the title's root signatures runs used"
                               : "lifted compute pipelines: every lifted compute program with the title's root signatures runs used");
  d3d12x::prebuild_lifted_compute(cache_w, std::string(), used_only);
  // Then the graphics and mesh pipelines runs made (their recipes), with the programs installed now.
  progress.set_phase("lifted graphics and mesh pipelines: those runs made, with the programs installed now");
  d3d12x::prebuild_lifted_graphics(cache_w);
  const size_t failures = progress.write_failures(failures_file);
  progress.set_phase("finished");
  progress.set_activity(failures ? "finished: " + std::to_string(failures) + " items failed (logs\\compile-failures.txt); this window can be closed"
                                 : "finished: every lifted compute, graphics and mesh pipeline is made; this window can be closed");
  progress.dashboard(true);
  logf("compile: %s: finished, %zu failed", mode.c_str(), failures);
  return 0;
}

// ---- the supervisor: runs the worker, and finds what crashed it ----

// The items the last worker started and did not finish, from its log: "prebuild: building X",
// then "prebuild: X: ..." or "prebuild: X (...)" when done.
std::vector<std::string> unfinished(const fs::path& log) {
  std::vector<std::string> started;
  std::set<std::string> finished;
  std::ifstream in(log);
  const std::string building = "prebuild: building ";
  for (std::string line; std::getline(in, line);) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.rfind(building, 0) == 0) {
      started.push_back(line.substr(building.size()));
    } else if (line.rfind("prebuild: ", 0) == 0) {
      const std::string rest = line.substr(10);
      for (const std::string& s : started) {
        if (rest.size() > s.size() && rest.compare(0, s.size(), s) == 0 && (rest[s.size()] == ':' || rest[s.size()] == ' ')) finished.insert(s);
      }
    }
  }
  std::vector<std::string> out;
  for (const std::string& s : started) {
    if (!finished.count(s)) out.push_back(s);
  }
  return out;
}

// The skip list takes lifted compute programs as "lifted <marker>" (with any title root signature).
void add_to_skip_list(const fs::path& cache, const std::string& item) {
  const std::string name = item.rfind("lifted ", 0) == 0 ? item.substr(0, item.find(' ', 7)) : item;
  d3d12x::add_to_skip_list(cache, name);  // with the time: it stands while its programs are unchanged
  logf("compile: %s goes on the skip list (the compiler crashed on it, or it ran out of memory)", name.c_str());
  std::printf("compile: %s goes on the skip list (the compiler crashed on it, or it ran out of memory)\n", name.c_str());
}

// Runs the worker (this executable, the same arguments) and waits; true when it finished. Its
// private memory past the PC's physical memory ends it (`killed`).
bool run_worker(const std::string& one, bool& killed, DWORD* exit_code = nullptr) {
  killed = false;
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring command = GetCommandLineW();
  SetEnvironmentVariableA(kWorkerEnv, "1");
  SetEnvironmentVariableA(kOneEnv, one.empty() ? nullptr : one.c_str());
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    std::printf("compile: cannot start the worker (error %lu)\n", GetLastError());
    return false;
  }
  CloseHandle(pi.hThread);
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof m;
  GlobalMemoryStatusEx(&m);
  const uint64_t limit = m.ullTotalPhys;
  while (WaitForSingleObject(pi.hProcess, 500) == WAIT_TIMEOUT) {
    PROCESS_MEMORY_COUNTERS_EX pm{};
    if (GetProcessMemoryInfo(pi.hProcess, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm) && pm.PrivateUsage > limit) {
      TerminateProcess(pi.hProcess, 3);
      killed = true;
    }
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  if (exit_code) *exit_code = code;
  return !killed && (code == 0 || (!one.empty() && code == 1));  // alone: a failed build is not a crash
}

int supervise(const fs::path& cache, const fs::path& logs) {  // the worker gets the same command line
  log_open(logs / "compile-supervisor.log");
  const fs::path worker_log = logs / "compile.log";
  for (int round = 0; round < 1000; ++round) {
    bool killed = false;
    DWORD code = 0;
    if (run_worker("", killed, &code)) return 0;
    if (!killed && code == kRestart) {  // a caught compiler crash: the next worker goes on
      std::printf("\ncompile: the driver's compiler crashed on a pipeline (now on compiler-crashes.txt); a new worker goes on\n");
      logf("compile: a worker ended after a compiler crash; starting a new one");
      continue;
    }
    std::vector<std::string> suspects = unfinished(worker_log);
    std::printf("\ncompile: the worker %s; %zu items were being built\n", killed ? "used more memory than the PC has" : "crashed",
                suspects.size());
    logf("compile: the worker %s; %zu items were being built", killed ? "ran out of memory" : "crashed", suspects.size());
    if (suspects.empty()) return 1;  // not in a pipeline build (a shader compile?): see the log
    if (suspects.size() == 1) {
      add_to_skip_list(cache, suspects[0]);
      continue;
    }
    // Each alone: the one that crashes alone goes on the skip list.
    for (const std::string& s : suspects) {
      bool alone_killed = false;
      if (!run_worker(s, alone_killed)) add_to_skip_list(cache, s);
    }
  }
  return 1;
}

}  // namespace

int compile_everything(const std::string& mode, const fs::path& cache_dir, const fs::path& logs_dir) {
  if (!env(kWorkerEnv).empty()) return work(mode, cache_dir, logs_dir);
  return supervise(cache_dir, logs_dir);
}

}  // namespace am::rt

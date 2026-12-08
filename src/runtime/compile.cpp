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
#include "shader/service.h"
#include "shader/translate.h"
#include "tools/am-shaders/survey.h"

namespace am::rt {
namespace {

namespace fs = std::filesystem;

constexpr const char* kWorkerEnv = "AMERICAS_COMPILE_WORKER";
// One item alone (a suspect after a crash): its name as the log gives it.
constexpr const char* kOneEnv = "AMERICAS_COMPILE_ONE";

void log_sink(const std::string& line) { log_line(line); }

// The worker's exit code after a caught crash of the driver's compiler: start a new worker.
constexpr DWORD kRestart = 4;
// Its exit code when pipelines on the crash list put their programs on current-form.txt: the
// next worker compiles those programs in today's form, then their pipelines.
constexpr DWORD kAgain = 5;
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

int work(const std::string& mode, const fs::path& cache, const fs::path& logs) {
  log_console(false);  // the console shows the progress view; the log file has every line
  log_open(logs / "compile.log");
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  core::Progress& progress = core::Progress::get();
  progress.set_sink(&log_sink);
  progress.use_dashboard(true);
  const std::wstring cache_w = cache.wstring();
  const fs::path pack = cache / "shaders" / "pack", runtime = cache / "shaders" / "runtime";
  const fs::path dxil = cache / "shaders" / "dxil" / ("rt" + std::to_string(shader::kTranslatorVersion));
  int failed = 0;

  const std::string one = env(kOneEnv);
  if (!one.empty()) {
    // A suspect alone: a graphics or mesh pipeline (by its recipe's name), or a compute program.
    logf("compile: %s alone", one.c_str());
    progress.line("compile: trying " + one + " alone");
    if (one.rfind("lifted ", 0) == 0) {  // "lifted <marker> with <title root>"
      const std::string marker = one.substr(7, one.find(' ', 7) == std::string::npos ? std::string::npos : one.find(' ', 7) - 7);
      failed = d3d12x::prebuild_lifted_compute(cache_w, marker);
    } else if (one.rfind("graphics ", 0) == 0 || one.rfind("mesh ", 0) == 0) {
      const fs::path only = logs / "compile-one.txt";
      std::ofstream(only) << one << '\n';
      SetEnvironmentVariableA("AMERICAS_PREBUILD_ONLY", only.string().c_str());
      SetEnvironmentVariableA("AMERICAS_PREBUILD_JOBS", "1");
      failed = d3d12x::prebuild_graphics_pipelines(cache_w);
    } else {
      failed = d3d12x::prebuild_compute_pipelines(one.substr(0, one.find(' ')), cache_w);
    }
    progress.dashboard(true);
    return failed ? 1 : 0;
  }

  logf("compile: %s", mode.c_str());
  const fs::path failures_file = logs / "compile-failures.txt";
  g_failures_file = failures_file;
  d3d12x::set_after_compiler_crash(&after_compiler_crash);
  progress.set_activity("starting");
  if (mode == "lifted" || mode == "lifted-used") {
    // Lifted mode's programs are compiled already (am-shaders lift --install): only the driver's
    // part, the compute pipelines the game will ask for (prebuild_lifted_compute). lifted-used:
    // only the programs game runs dispatched (used.txt), after a re-lift (user, 2026-12-08: not
    // every lifted program with every root signature).
    const bool used_only = mode == "lifted-used";
    progress.set_phase(used_only ? "lifted compute pipelines: the compute programs game runs used, with the title's root signatures runs used"
                                 : "lifted compute pipelines: every lifted compute program with the title's root signatures runs used");
    failed = d3d12x::prebuild_lifted_compute(cache_w, std::string(), used_only);
    const size_t failures = progress.write_failures(failures_file);
    progress.set_phase("finished");
    progress.set_activity(failures ? "finished: " + std::to_string(failures) + " items failed (logs\\compile-failures.txt); this window can be closed"
                                   : "finished: every lifted compute pipeline is made; this window can be closed");
    progress.dashboard(true);
    logf("compile: lifted: finished, %zu failed", failures);
    return 0;
  }
  // `used`: only what the last game run used (cache\d3d12\used.txt, note_used), in that order:
  // its pipelines (graphics and mesh by recipe name, compute by program) and their programs.
  const bool used_only = mode == "used";
  std::set<std::string> used_programs;
  std::string used_compute;  // comma list of compute markers
  if (used_only) {
    std::ifstream in(cache / "d3d12" / "used.txt");
    std::set<std::string> pipelines;
    int64_t at = 0;
    for (std::string l; std::getline(in, l); ++at) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      if (l.rfind("pipeline ", 0) == 0) {
        pipelines.insert(l.substr(9));
        core::set_request_order(l, at);
      } else if (l.rfind("compute ", 0) == 0) {
        const std::string m = l.substr(8);
        used_programs.insert(m);
        used_compute += (used_compute.empty() ? "" : ",") + m;
        core::set_request_order("compute " + m, at);
        core::set_request_order("program " + m, at);
      }
    }
    std::error_code ec;
    for (const d3d12x::GraphicsRecipe& r : d3d12x::read_graphics_recipes(cache / "d3d12" / "graphics-recipes.bin")) {
      const std::string name = d3d12x::graphics_recipe_name(r);
      if (!pipelines.count(name)) continue;
      const int64_t o = core::request_order("pipeline " + name);
      for (const std::string* p : {&r.vs, &r.ps, &r.ms}) {
        if (p->empty()) continue;
        used_programs.insert(*p);
        core::set_request_order("program " + *p, o);
      }
      // A mesh recipe's pixel program linked to its mesh program, as the runs make it.
      if (r.mesh && !r.ps.empty() && r.ps.find('~') == std::string::npos && fs::exists(dxil / (r.ps + "~" + r.ms + ".dxil"), ec)) {
        used_programs.insert(r.ps + "~" + r.ms);
        core::set_request_order("program " + r.ps + "~" + r.ms, o);
      }
    }
    const fs::path only = logs / "compile-used-pipelines.txt";
    {
      std::ofstream out(only);
      for (const std::string& n : pipelines) out << n << '\n';
    }
    SetEnvironmentVariableA("AMERICAS_PREBUILD_ONLY", only.string().c_str());
    // prebuild.ps1 -What used -TodaysForm (AMERICAS_TODAYS_FORM=1): every program used takes
    // today's translation in every part ("<name> all" on current-form.txt), the older forms the
    // refresh otherwise keeps included; the programs not used keep theirs (no mass recompile).
    if (env("AMERICAS_TODAYS_FORM") == "1") {
      const fs::path file = dxil / shader::kCurrentFormFile;
      std::set<std::string> listed;
      {
        std::ifstream cur(file);
        for (std::string l; std::getline(cur, l);) {
          while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
          if (l.size() > 4 && l.compare(l.size() - 4, 4, " all") == 0) listed.insert(l.substr(0, l.size() - 4));
        }
      }
      std::ofstream out(file, std::ios::app);
      size_t added = 0;
      for (const std::string& m : used_programs) {
        if (listed.count(m)) continue;
        out << m << " all\n";
        ++added;
      }
      logf("compile: today's form for every program used: %zu added to current-form.txt", added);
      progress.line("compile: today's form for the " + std::to_string(used_programs.size()) + " programs used (" + std::to_string(added) +
                    " newly listed)");
    }
    logf("compile: used: %zu pipelines, %zu compute programs, %zu programs in all (cache\\d3d12\\used.txt)", pipelines.size(),
         static_cast<size_t>(std::count(used_compute.begin(), used_compute.end(), ',') + (used_compute.empty() ? 0 : 1)),
         used_programs.size());
    progress.line("compile: only what the last run used: " + std::to_string(pipelines.size()) + " pipelines, " +
                  std::to_string(used_programs.size()) + " programs");
  }
  // The order the game asked for things, across kinds (requests.txt): pipelines in that order,
  // and each program at the place of the first pipeline that uses it.
  if (!used_only) {
    std::ifstream in(cache / "d3d12" / "requests.txt");
    int64_t at = 0;
    std::map<std::string, int64_t> pipelines;
    for (std::string l; std::getline(in, l); ++at) {
      while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
      core::set_request_order(l, at);
      if (l.rfind("compute ", 0) == 0) core::set_request_order("program " + l.substr(8), at);
      if (l.rfind("pipeline ", 0) == 0) pipelines.emplace(l.substr(9), at);
    }
    if (!pipelines.empty()) {
      for (const d3d12x::GraphicsRecipe& r : d3d12x::read_graphics_recipes(cache / "d3d12" / "graphics-recipes.bin")) {
        const auto it = pipelines.find(d3d12x::graphics_recipe_name(r));
        if (it == pipelines.end()) continue;
        for (const std::string* p : {&r.vs, &r.ps, &r.ms}) {
          if (!p->empty()) core::set_request_order("program " + *p, it->second);
        }
      }
    }
    logf("compile: %lld requests in the game's order (requests.txt)", static_cast<long long>(at));
  }
  // The three steps together: the shaders step compiles programs while the pipeline steps build
  // each pipeline as soon as its programs are there (one waiting for a program is built when it
  // is written). One pool of slots, a hardware thread each, for DXC and the driver; a free slot
  // goes to the item the game asked for first, whatever its kind.
  core::programs_expected();
  core::set_compile_slot_count(std::max(2, static_cast<int>(std::thread::hardware_concurrency())));
  progress.set_phase(std::string("shaders, compute, graphics and mesh pipelines together, in the order the game asked for them ") +
                     "(a pipeline as soon as its programs are compiled)" + (mode == "all" ? "; then every other program" : ""));
  std::atomic<int> step_failures{0};
  std::thread shaders([&] {
    // `refresh`: every program translated again and checked against the key its DXIL was made
    // from (a translator change makes only the programs it changes stale; seconds on every core).
    tools::precompile(pack, runtime, dxil, mode == "all", {}, true, used_only ? &used_programs : nullptr);
    progress.write_failures(failures_file);
  });
  std::thread compute([&] {
    if (used_only && used_compute.empty()) return;  // (prebuild_compute_pipelines reads no empty list)
    step_failures += d3d12x::prebuild_compute_pipelines(used_only ? used_compute : mode == "all" ? "all" : "wanted", cache_w);
    progress.write_failures(failures_file);
  });
  std::thread graphics([&] {
    step_failures += d3d12x::prebuild_graphics_pipelines(cache_w);
    progress.write_failures(failures_file);
  });
  shaders.join();
  compute.join();
  graphics.join();
  failed += step_failures.load();
  const size_t failures = progress.write_failures(failures_file);
  progress.set_phase("finished");
  progress.set_activity(failures ? "finished: " + std::to_string(failures) + " items failed (logs\\compile-failures.txt); this window can be closed"
                                 : "finished: every shader and pipeline is made; this window can be closed");
  progress.dashboard(true);
  progress.line("compile: finished (logs\\compile.log has every item, logs\\compile-failures.txt every failure)");
  logf("compile: finished, %zu failed (%d by the steps' own count)", failures, failed);
  if (const int added = d3d12x::current_form_added()) {
    logf("compile: %d programs of crashed pipelines take today's translation (current-form.txt): compiling again", added);
    progress.line("compile: " + std::to_string(added) + " programs of crashed pipelines take today's translation: one more round");
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), kAgain);
  }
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

// The skip list takes compute programs by marker and pipelines by their recipe's name.
void add_to_skip_list(const fs::path& cache, const std::string& item) {
  std::string name = item;
  if (name.rfind("lifted ", 0) == 0) {
    name = name.substr(0, name.find(' ', 7));  // "lifted <marker>" (with any title root signature)
  } else if (name.rfind("graphics ", 0) != 0 && name.rfind("mesh ", 0) != 0) {
    name = name.substr(0, name.find(' '));  // "marker part 2"
  }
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
    if (!killed && code == kAgain) {
      std::printf("\ncompile: programs of crashed pipelines take today's translation; one more round\n");
      logf("compile: one more round (current-form.txt grew)");
      continue;
    }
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

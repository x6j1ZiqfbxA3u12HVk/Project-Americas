// am-rmv: where a process's video memory is, from Radeon Memory Visualizer traces
// (docs/notes/memory-plan.md, step 3; HANDOFF section 2, run-game.ps1 -MemoryTrace).
//
//   am-rmv <trace.rmv> [--top N] [--made-within S]
//                                         what the trace's process had where at the dump, and what it
//                                         made in its last S seconds (report.cpp)
//   am-rmv --record <trace> --cli <RadeonDeveloperPanelCLI.exe> [--process americas] [--minutes N]
//          [--mode memory|profiling]      records one run's memory trace (.rmv), or with profiling a GPU
//                                         profile of one frame (.rgp) (record.cpp); run-game.ps1 starts it

#include "am_rmv.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

namespace {

int usage() {
  std::fprintf(stderr,
               "usage: am-rmv <trace.rmv> [--top N] [--made-within S]\n"
               "       am-rmv --record <trace> --cli <RadeonDeveloperPanelCLI.exe> [--process americas] [--minutes N]\n"
               "              [--mode memory|profiling]\n");
  return 2;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const wchar_t* trace = nullptr;
  const wchar_t* cli = nullptr;
  const wchar_t* process = L"americas";
  const wchar_t* mode = L"memory";
  bool recording = false;
  unsigned minutes = 60;
  size_t top = 30;
  double made_within = 0;
  for (int i = 1; i < argc; ++i) {
    const std::wstring arg = argv[i];
    const bool has_value = i + 1 < argc;
    if (arg == L"--record" && has_value) {
      recording = true;
      trace = argv[++i];
    } else if (arg == L"--cli" && has_value) {
      cli = argv[++i];
    } else if (arg == L"--process" && has_value) {
      process = argv[++i];
    } else if (arg == L"--mode" && has_value) {
      mode = argv[++i];
      if (std::wcscmp(mode, L"memory") != 0 && std::wcscmp(mode, L"profiling") != 0) return usage();
    } else if (arg == L"--minutes" && has_value) {
      minutes = static_cast<unsigned>(std::wcstoul(argv[++i], nullptr, 10));
    } else if (arg == L"--made-within" && has_value) {
      made_within = std::wcstod(argv[++i], nullptr);
    } else if (arg == L"--top" && has_value) {
      top = static_cast<size_t>(std::wcstoull(argv[++i], nullptr, 10));
    } else if (!trace && arg.rfind(L"--", 0) != 0) {
      trace = argv[i];
    } else {
      return usage();
    }
  }
  if (!trace || (recording && !cli)) return usage();
  if (recording) return record(cli, trace, process, minutes, mode);

  // RMV opens files by narrow (ANSI) paths.
  const int n = WideCharToMultiByte(CP_ACP, 0, trace, -1, nullptr, 0, nullptr, nullptr);
  std::string path(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
  if (n > 1) WideCharToMultiByte(CP_ACP, 0, trace, -1, path.data(), n, nullptr, nullptr);
  return report(path.c_str(), top, made_within, stdout);
}

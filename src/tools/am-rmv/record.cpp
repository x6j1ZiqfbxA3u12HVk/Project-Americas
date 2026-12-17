// am-rmv's recorder: a Radeon Memory Visualizer trace of one run, or a Radeon GPU Profiler capture of
// one of its frames, taken with AMD's RadeonDeveloperPanelCLI in memory or profiling mode. Both modes
// say the same words at the three states below (the CLI's strings: "feature enabled", "Process
// connected: ", "Trace saved to: ", "Capture failed"; read from the binary, 2026-12-17).
//
// The CLI runs under a pseudo console of ours: to a pipe it writes its words only in buffered blocks
// (all of them at its exit), so its state could not be followed; to a console it writes them as they
// happen. Three of its states matter, each measured on 2026-12-12 with a test program:
//  - "feature enabled": a program that creates its device after this is traced. One that connects
//    between the CLI taking its port and this makes the CLI fail ("Failed to enable") and exit.
//  - "Process connected": `c` dumps the trace. A dump asked for after the program has closed reports
//    success and writes nothing, so the dump is asked for while the game still runs, before
//    scripts\stop-run-when.ps1 ends it.
//  - "Trace saved to:": the file is written.

#include "am_rmv.h"

#include <windows.h>
#include <share.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// The CLI's words as they come, with the console's escape sequences taken out, kept for matching
// and written to its log.
class Words {
 public:
  explicit Words(std::FILE* log) : log_(log) {}

  void add(const char* data, size_t n) {
    std::lock_guard lock(mutex_);
    const size_t before = text_.size();
    for (size_t i = 0; i < n; ++i) take(static_cast<unsigned char>(data[i]));
    if (log_ && text_.size() > before) {
      std::fwrite(text_.data() + before, 1, text_.size() - before, log_);
      std::fflush(log_);
    }
  }

  // Where the words end now: a later has() from here sees only what comes after.
  size_t mark() {
    std::lock_guard lock(mutex_);
    return text_.size();
  }

  bool has(const char* needle, size_t from = 0) {
    std::lock_guard lock(mutex_);
    return text_.find(needle, from) != std::string::npos;
  }

 private:
  enum class State { kText, kEscape, kCsi, kOsc, kOscEscape, kOneMore };

  void newline() {
    if (!text_.empty() && text_.back() != '\n') text_ += '\n';
  }

  // VT output as the pseudo console writes it: text, CSI (ESC [ ... final), OSC (ESC ] ... BEL or
  // ESC \), and two- or three-byte escapes. A cursor move to a new place ends a line.
  void take(unsigned char c) {
    switch (state_) {
      case State::kText:
        if (c == 0x1b) state_ = State::kEscape;
        else if (c == '\n') newline();
        else if (c >= 0x20 || c == '\t') text_ += static_cast<char>(c);
        break;
      case State::kEscape:
        state_ = c == '[' ? State::kCsi : c == ']' ? State::kOsc : (c == '(' || c == ')') ? State::kOneMore : State::kText;
        break;
      case State::kCsi:
        if (c >= 0x40 && c <= 0x7e) {
          if (c == 'H' || c == 'f') newline();
          state_ = State::kText;
        }
        break;
      case State::kOsc:
        if (c == 0x07) state_ = State::kText;
        else if (c == 0x1b) state_ = State::kOscEscape;
        break;
      case State::kOscEscape:
      case State::kOneMore:
        state_ = State::kText;
        break;
    }
  }

  std::mutex mutex_;
  std::string text_;
  State state_ = State::kText;
  std::FILE* log_;
};

bool running(const std::wstring& exe) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  bool found = false;
  for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry)) {
    found = _wcsicmp(entry.szExeFile, exe.c_str()) == 0;
  }
  CloseHandle(snapshot);
  return found;
}

std::string narrow(const std::wstring& wide) {
  const int n = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
  if (n > 1) WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, out.data(), n, nullptr, nullptr);
  return out;
}

// Opened so that others may read it while it is written (the CLI's log during a run).
std::FILE* open_file(const fs::path& path) { return _wfsopen(path.c_str(), L"wb", _SH_DENYNO); }

void say(std::FILE* log, const char* text) {
  if (!log) return;
  std::fprintf(log, "\nam-rmv: %s\n", text);
  std::fflush(log);
}

}  // namespace

int record(const wchar_t* cli, const wchar_t* trace, const wchar_t* process, unsigned minutes, const wchar_t* mode) {
  const bool memory = std::wcscmp(mode, L"memory") == 0;
  const fs::path trace_path(trace);
  const fs::path ready = fs::path(trace_path).concat(L".ready");
  const fs::path request = fs::path(trace_path).concat(L".dump");
  const fs::path log_path = fs::path(trace_path).replace_extension(L".cli.txt");
  const fs::path report_path = fs::path(trace_path).replace_extension(L".txt");
  std::error_code ignored;
  fs::create_directories(trace_path.parent_path(), ignored);
  for (const fs::path& stale : {ready, request, trace_path}) fs::remove(stale, ignored);

  std::FILE* log = open_file(log_path);
  Words words(log);

  // The pseudo console and the CLI under it.
  HANDLE input_read = nullptr, input_write = nullptr, output_read = nullptr, output_write = nullptr;
  if (!CreatePipe(&input_read, &input_write, nullptr, 0) || !CreatePipe(&output_read, &output_write, nullptr, 0)) {
    say(log, "no pipes for the pseudo console");
    return 1;
  }
  HPCON console = nullptr;
  // Wide enough that the CLI's lines (paths included) are not wrapped.
  if (FAILED(CreatePseudoConsole(COORD{512, 64}, input_read, output_write, 0, &console))) {
    say(log, "no pseudo console");
    return 1;
  }
  CloseHandle(input_read);    // the pseudo console holds its own
  CloseHandle(output_write);

  std::thread reader([&] {
    char buffer[4096];
    DWORD got = 0;
    while (ReadFile(output_read, buffer, sizeof(buffer), &got, nullptr) && got) words.add(buffer, got);
  });

  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  SIZE_T attribute_bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
  std::vector<unsigned char> attributes(attribute_bytes);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attribute_bytes);
  UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console),
                            nullptr, nullptr);
  std::wstring command = L"\"" + std::wstring(cli) + L"\" -m " + mode + L" -p " + process + L" -o \"" + trace + L"\" --verbose";
  PROCESS_INFORMATION child{};
  const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                                      nullptr, nullptr, &startup.StartupInfo, &child);
  DeleteProcThreadAttributeList(startup.lpAttributeList);

  auto send = [&](const char* keys) {
    DWORD wrote = 0;
    WriteFile(input_write, keys, static_cast<DWORD>(std::strlen(keys)), &wrote, nullptr);
  };
  auto cli_ended = [&](DWORD wait_ms) { return WaitForSingleObject(child.hProcess, wait_ms) == WAIT_OBJECT_0; };

  bool saved = false;
  if (!started) {
    say(log, "the CLI did not start");
  } else {
    // Ready once it traces programs that start (run-game.ps1 starts the game after this).
    bool enabled = false;
    while (!cli_ended(100)) {
      if (words.has("Failed to enable")) break;
      if (words.has("feature enabled")) {
        enabled = true;
        break;
      }
    }
    if (enabled) {
      if (std::FILE* f = open_file(ready)) {
        std::fprintf(f, "%lu\n", child.dwProcessId);
        std::fclose(f);
      }
      const std::wstring exe = std::wstring(process) + L".exe";
      const auto deadline = Clock::now() + std::chrono::minutes(minutes);
      bool seen = false;
      while (!cli_ended(250)) {
        if (fs::exists(request, ignored)) {
          if (words.has("Process connected")) {
            const size_t from = words.mark();
            send("c\r");
            while (!cli_ended(250) && running(exe)) {
              if (words.has("Trace saved to:", from)) {
                saved = true;
                break;
              }
              if (words.has("Failed to write trace file", from) || words.has("Capture failed", from) ||
                  words.has("trace failed", from))
                break;
            }
          } else {
            say(log, "a dump was asked for, but the game never connected");
          }
          fs::remove(request, ignored);
          break;
        }
        if (running(exe)) {
          seen = true;
        } else if (seen) {
          say(log, "the game ended before a dump was asked for: its trace is lost");
          break;
        } else if (Clock::now() > deadline) {
          say(log, "no game came");
          break;
        }
      }
    }
    // The driver tells the tool when the game's device is made (POSTDEVICEINIT). In runs 220 and
    // 224 (2026-12-12) it never did: the game's D3D12CreateDevice waited inside amdxc64 for the
    // tool's handshake (for good in 220, about 7 minutes in 224, then the game went on untraced
    // from its start). Such a run's window stays black; the trace, if any, lacks the device's start.
    if (words.has("Process connected") && !words.has("POSTDEVICEINIT")) {
      say(log, "the driver never reached POSTDEVICEINIT: the game's device creation waited in AMD's driver for the "
               "tool's handshake (an AMD stall seen in runs 220 and 224); start the run again");
    }
    // Quit: `q` once a program connected; with none, only Ctrl+C ends it.
    if (!cli_ended(0)) {
      send("q\r");
      if (!cli_ended(10000)) {
        send("\x03");
        if (!cli_ended(10000)) TerminateProcess(child.hProcess, 1);
      }
    }
    DWORD code = 0;
    GetExitCodeProcess(child.hProcess, &code);
    char line[64];
    std::snprintf(line, sizeof(line), "the CLI exited with code %lu", code);
    say(log, line);
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
  }

  ClosePseudoConsole(console);  // its output pipe ends: the reader returns
  reader.join();
  CloseHandle(input_write);
  CloseHandle(output_read);
  fs::remove(ready, ignored);
  fs::remove(request, ignored);

  if (saved && !memory) {
    say(log, "trace saved");
  } else if (saved) {
    say(log, "trace saved; the report follows in its .txt");
    if (std::FILE* out = open_file(report_path)) {
      report(narrow(trace_path.wstring()).c_str(), 30, 0, out);
      std::fclose(out);
    }
  } else {
    say(log, "no trace saved");
  }
  if (log) std::fclose(log);
  return saved ? 0 : 1;
}

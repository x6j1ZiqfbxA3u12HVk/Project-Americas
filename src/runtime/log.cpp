#include "runtime/log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "runtime/script.h"

namespace am::rt {
namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_file = INVALID_HANDLE_VALUE;

// The console gets the lines from a thread of its own: a console that stops taking output (a
// window paused or busy) blocked the writer while it held the log's lock, and with it every
// thread that logs, the title's included: a game run froze in the menus so, its watchdog too.
// Lines wait in a queue of at most kConsoleBacklog; past it the oldest are dropped (counted).
// The log file is written in order as before.
constexpr size_t kConsoleBacklog = 20000;
struct ConsoleOut {
  std::mutex lock;
  std::condition_variable ready;
  std::deque<std::string> lines;
  uint64_t dropped = 0;
  uint64_t unwritten = 0;  // queued or being written
};

uint64_t lines_in(const std::string& text) {
  uint64_t n = 0;
  for (const char c : text) n += c == '\n';
  return n;
}

ConsoleOut& console_out() {
  static ConsoleOut* const c = [] {
    auto* out = new ConsoleOut;
    std::thread([out] {
      for (;;) {
        std::string text;
        uint64_t dropped = 0;
        {
          std::unique_lock g(out->lock);
          out->ready.wait(g, [out] { return !out->lines.empty(); });
          // (the exit wait shares the condition: notify_all wakes it)
          while (!out->lines.empty() && text.size() < (64u << 10)) {
            text += out->lines.front();
            out->lines.pop_front();
          }
          dropped = out->dropped;
          out->dropped = 0;
        }
        if (dropped) {
          const std::string note = "(log: " + std::to_string(dropped) + " lines not shown here: the console fell behind; the log file has them)\n";
          std::fwrite(note.data(), 1, note.size(), stderr);
        }
        std::fwrite(text.data(), 1, text.size(), stderr);
        std::fflush(stderr);
        std::lock_guard g(out->lock);
        out->unwritten -= std::min(out->unwritten, lines_in(text));
        out->ready.notify_all();
      }
    }).detach();
    // At exit the last lines still reach the console (a second at most: it may be stuck).
    std::atexit([] {
      ConsoleOut& o = console_out();
      std::unique_lock g(o.lock);
      o.ready.wait_for(g, std::chrono::seconds(1), [&o] { return o.unwritten == 0; });
    });
    return out;
  }();
  return *c;
}

}  // namespace

void log_open(const std::filesystem::path& file) {
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  AcquireSRWLockExclusive(&g_lock);
  if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
  g_file = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                       nullptr);
  ReleaseSRWLockExclusive(&g_lock);
}

std::atomic<bool> g_console{true};

void log_console(bool on) { g_console = on; }

void log_line(const std::string& line) {
  script_on_log(line);  // a scripted step may wait for it
  const std::string text = line + "\n";
  AcquireSRWLockExclusive(&g_lock);
  if (g_file != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(g_file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
  }
  if (g_console) {
    ConsoleOut& out = console_out();
    std::lock_guard g(out.lock);
    out.lines.push_back(text);
    ++out.unwritten;
    if (out.lines.size() > kConsoleBacklog) {
      out.lines.pop_front();
      ++out.dropped;
      --out.unwritten;
    }
    out.ready.notify_all();
  }
  ReleaseSRWLockExclusive(&g_lock);
}

double run_seconds() {
  static const uint64_t created = [] {
    FILETIME c{}, e{}, k{}, u{};
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return (uint64_t{c.dwHighDateTime} << 32) | c.dwLowDateTime;
  }();
  FILETIME now{};
  GetSystemTimePreciseAsFileTime(&now);
  const uint64_t t = (uint64_t{now.dwHighDateTime} << 32) | now.dwLowDateTime;
  return t > created ? static_cast<double>(t - created) / 1e7 : 0.0;
}

void logf(const char* format, ...) {
  // Lines of any length (the frame's memory line passed 2,048 bytes and lost its tail: what
  // the targets' title memory is and the ledger's largest reasons).
  char buf[2048];
  va_list args;
  va_start(args, format);
  va_list again;
  va_copy(again, args);
  const int n = std::vsnprintf(buf, sizeof buf, format, args);
  va_end(args);
  if (n >= static_cast<int>(sizeof buf)) {
    std::string long_line(static_cast<size_t>(n) + 1, '\0');
    std::vsnprintf(long_line.data(), long_line.size(), format, again);
    long_line.resize(static_cast<size_t>(n));
    va_end(again);
    log_line(long_line);
    return;
  }
  va_end(again);
  log_line(buf);
}

}  // namespace am::rt

#include "core/progress.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace am::core {

namespace {

using Clock = std::chrono::steady_clock;

void to_stdout(const std::string& line) {
  std::fputs(line.c_str(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

// The console window's width in columns (0: not a console).
int console_width() {
  CONSOLE_SCREEN_BUFFER_INFO info{};
  if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return 0;
  return info.srWindow.Right - info.srWindow.Left + 1;
}

// Text the view shows, with control characters (a zero byte, a line break) as '?': one in a
// name broke the view's rows (a list file with a power loss's zero bytes, 2026-12-02).
std::string printable(std::string text) {
  for (char& ch : text) {
    if (static_cast<unsigned char>(ch) < 0x20) ch = '?';
  }
  return text;
}

}  // namespace

struct Progress::State {
  mutable std::mutex lock;
  Sink sink = &to_stdout;
  bool dashboard = false;
  struct Count {
    // done = compiled + before + failed + lost.
    size_t total = 0, done = 0, compiled = 0, before = 0, failed = 0, lost = 0, fresh = 0;
    std::deque<Clock::time_point> recent;  // when items finished (the last two minutes)
  };
  Count kinds[kKinds];
  Clock::time_point started = Clock::now(), last_report{}, last_draw{};
  struct Running {
    Kind kind;
    std::string what;
    uint64_t bytes = 0;
    Clock::time_point since;
  };
  std::map<uint64_t, Running> running;
  uint64_t next_id = 1;
  std::vector<std::string> notes;  // lines shown above the dashboard (since the last draw)
  std::string activity, phase;
  int workers = 0;
  std::deque<std::string> finished;  // the last items done: what, how, time
  struct Failure {
    Kind kind;
    std::string what, why;
  };
  std::vector<Failure> failures;
  bool ticking = false;
  int drawn_rows = 0;
};

const char* Progress::kind_name(Kind k) {
  switch (k) {
    case kShaders: return "shaders";
    case kCompute: return "compute pipelines";
    case kGraphics: return "graphics pipelines";
    case kMesh: return "mesh pipelines";
    default: return "?";
  }
}

Progress& Progress::get() {
  static Progress* const p = new Progress;
  return *p;
}

Progress::State& Progress::s() const {
  auto* self = const_cast<Progress*>(this);
  if (!self->s_) self->s_ = new State;
  return *self->s_;
}

void Progress::set_sink(Sink sink) {
  std::lock_guard g(s().lock);
  s().sink = sink ? sink : &to_stdout;
}

void Progress::set_activity(const std::string& text) {
  {
    std::lock_guard g(s().lock);
    s().activity = text;
  }
  update(true);
}

void Progress::set_phase(const std::string& text) {
  {
    std::lock_guard g(s().lock);
    s().phase = text;
  }
  update(true);
}

void Progress::set_workers(int n) {
  std::lock_guard g(s().lock);
  s().workers = n;
}

void Progress::use_dashboard(bool on) {
  std::lock_guard g(s().lock);
  s().dashboard = on;
  // Redrawn every second on its own: between items (long reads, a long compile) it shows the
  // time going on, and what the job does.
  if (on && !s().ticking) {
    s().ticking = true;
    std::thread([this] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        dashboard(true);
      }
    }).detach();
  }
  if (on) {
    // Escape sequences for redrawing in place.
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(out, &mode)) SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
  }
}

void Progress::set_total(Kind k, size_t total) {
  std::lock_guard g(s().lock);
  s().kinds[k].total = std::max(total, s().kinds[k].done);
}

void Progress::add_total(Kind k, size_t more) {
  std::lock_guard g(s().lock);
  s().kinds[k].total += more;
}

void Progress::drop(Kind k, size_t items) {
  std::lock_guard g(s().lock);
  State::Count& c = s().kinds[k];
  c.total = std::max(c.total > items ? c.total - items : 0, c.done);
}

void Progress::set_new(Kind k, size_t items) {
  std::lock_guard g(s().lock);
  s().kinds[k].fresh = items;
}

uint64_t Progress::begin(Kind k, const std::string& what, uint64_t bytes) {
  State& st = s();
  std::lock_guard g(st.lock);
  const uint64_t id = st.next_id++;
  st.running[id] = {k, printable(what), bytes, Clock::now()};
  return id;
}

void Progress::end(uint64_t id, Result result, const std::string& why) {
  State& st = s();
  {
    std::lock_guard g(st.lock);
    auto it = st.running.find(id);
    if (it == st.running.end()) return;
    State::Count& c = st.kinds[it->second.kind];
    const Clock::time_point now = Clock::now();
    const double took = std::chrono::duration<double>(now - it->second.since).count();
    std::string how;
    if (result == kCompiled) {
      ++c.compiled;
      how = " compiled in " + duration_text(took);
    } else if (result == kBuiltBefore) {
      ++c.before;
      how = " built before";
    } else if (result == kLost) {
      ++c.lost;
      how = " not made (device lost)";
    } else {
      ++c.failed;
      how = " FAILED";
      st.failures.push_back({it->second.kind, it->second.what, printable(why)});
    }
    st.finished.push_back(it->second.what + how);
    if (st.finished.size() > 3) st.finished.pop_front();
    st.running.erase(it);
    ++c.done;
    c.total = std::max(c.total, c.done);  // never past 100 %: an item the total did not count grows it
    c.recent.push_back(now);
  }
  update(false);
}

void Progress::built_before(Kind k, size_t items) {
  State& st = s();
  std::lock_guard g(st.lock);
  st.kinds[k].done += items;
  st.kinds[k].before += items;
  st.kinds[k].total = std::max(st.kinds[k].total, st.kinds[k].done);
}

void Progress::failed_item(Kind k, const std::string& what, const std::string& why) {
  State& st = s();
  {
    std::lock_guard g(st.lock);
    State::Count& c = st.kinds[k];
    ++c.done;
    ++c.failed;
    c.total = std::max(c.total, c.done);
    st.failures.push_back({k, printable(what), printable(why)});
  }
  update(false);
}

size_t Progress::done(Kind k) const {
  std::lock_guard g(s().lock);
  return s().kinds[k].done;
}
size_t Progress::failed(Kind k) const {
  std::lock_guard g(s().lock);
  return s().kinds[k].failed;
}
size_t Progress::total(Kind k) const {
  std::lock_guard g(s().lock);
  return s().kinds[k].total;
}

size_t Progress::write_failures(const std::filesystem::path& file) const {
  std::lock_guard g(s().lock);
  std::ofstream out(file, std::ios::binary);
  out << "# Every item the compile did not make, with its reason (kind, item, reason).\n";
  for (const State::Failure& f : s().failures) out << kind_name(f.kind) << '\t' << f.what << '\t' << f.why << '\n';
  return s().failures.size();
}

void Progress::update(bool force) {
  bool board;
  {
    std::lock_guard g(s().lock);
    board = s().dashboard;
  }
  // The board redraws on its own once a second (use_dashboard's thread); items ending do not
  // redraw it as well: a Windows Terminal tab took 12 % of the CPU redrawing it (2026-12-02).
  if (board) {
    if (force) dashboard(true);
  } else {
    report(force);
  }
}

namespace {

// Time left of a kind from the last two minutes' rate (negative: not known).
double seconds_left(std::deque<Clock::time_point>& recent, size_t left, Clock::time_point now, Clock::time_point started) {
  while (!recent.empty() && now - recent.front() > std::chrono::minutes(2)) recent.pop_front();
  if (!left) return 0;
  if (recent.size() < 3) return -1;
  const double span = std::max(1.0, std::chrono::duration<double>(now - std::max(recent.front(), started)).count());
  return static_cast<double>(left) / (static_cast<double>(recent.size()) / span);
}

std::string bar(size_t done, size_t total, int width) {
  const int full = total ? static_cast<int>(static_cast<double>(width) * static_cast<double>(done) / static_cast<double>(total)) : width;
  return "[" + std::string(std::min(full, width), '#') + std::string(width - std::min(full, width), '-') + "]";
}

std::string now_text(const std::map<uint64_t, Progress::State::Running>& running, Clock::time_point now, size_t shown) {
  std::vector<const Progress::State::Running*> rs;
  for (const auto& [id, r] : running) rs.push_back(&r);
  std::sort(rs.begin(), rs.end(), [](auto* a, auto* b) { return a->since < b->since; });  // the longest first
  std::string text;
  for (size_t k = 0; k < rs.size() && k < shown; ++k) {
    if (!text.empty()) text += " | ";
    text += rs[k]->what;
    if (rs[k]->bytes) text += " (" + size_text(rs[k]->bytes) + ")";
    text += " " + duration_text(std::chrono::duration<double>(now - rs[k]->since).count());
  }
  if (rs.size() > shown) text += " | +" + std::to_string(rs.size() - shown);
  return text.empty() ? "nothing" : text;
}

}  // namespace

void Progress::report(bool force) {
  State& st = s();
  std::string text;
  Sink sink;
  {
    std::lock_guard g(st.lock);
    const Clock::time_point now = Clock::now();
    if (!force && (st.running.empty() || now - st.last_report < std::chrono::seconds(3))) return;
    st.last_report = now;
    // Most of what is counted here comes from the pipeline library in milliseconds (no compile):
    // said as such, so a line of "N of M" does not read as compiling (the user, 2026-12-02).
    text = "pipelines being made:";
    double worst = 0;
    bool unknown = false;
    for (int k = 0; k < kKinds; ++k) {
      State::Count& c = st.kinds[k];
      if (!c.total) continue;
      const size_t left = c.total > c.done ? c.total - c.done : 0;
      const double t = seconds_left(c.recent, left, now, st.started);
      if (t < 0) unknown = true;
      else worst += t;
      char one[192];
      const size_t other = c.compiled + c.failed + c.lost;
      const size_t from_library = c.done > other ? c.done - other : 0;
      std::snprintf(one, sizeof one, " %s %zu of %zu (%zu from the library, %zu compiled now, %zu failed", kind_name(static_cast<Kind>(k)), c.done,
                    c.total, from_library, c.compiled, c.failed);
      text += one;
      if (c.lost) text += ", " + std::to_string(c.lost) + " not made: device lost";
      text += ");";
    }
    text += " now: " + now_text(st.running, now, 2);
    text += unknown ? " | time left not known yet" : " | about " + duration_text(worst) + " left";
    sink = st.sink;
  }
  sink(text);
}

void Progress::dashboard(bool force) {
  State& st = s();
  std::string out;
  {
    std::lock_guard g(st.lock);
    const Clock::time_point now = Clock::now();
    if (!force && now - st.last_draw < std::chrono::seconds(1)) return;
    st.last_draw = now;
    // Each row cut to the window (one column spare): a row that wraps takes two lines, and the
    // redraw, which goes back by rows, then left copies of the first rows behind.
    const int width = console_width();
    const size_t cols = width > 1 ? static_cast<size_t>(width - 1) : 4096;
    if (st.drawn_rows) out += "\x1b[" + std::to_string(st.drawn_rows) + "F";  // back to the board's first row
    int rows = 0;
    const auto put = [&](std::string text) {
      if (text.size() > cols) text.resize(cols);
      out += "\x1b[2K" + text + "\n";
      ++rows;
    };
    for (const std::string& n : st.notes) put(n);
    const int notes_shown = rows;
    st.notes.clear();
    put("Project Americas: compiling shaders and pipelines   " + duration_text(std::chrono::duration<double>(now - st.started).count()) +
        " so far" + (st.workers ? ", " + std::to_string(st.running.size()) + " of " + std::to_string(st.workers) + " threads busy" : std::string()));
    put(st.phase.empty() ? std::string() : "  " + st.phase);
    char row[256];
    std::snprintf(row, sizeof row, "  %-20s %-26s %13s %7s %7s %7s  %s", "", "", "done", "new", "before", "failed", "time left");
    put(row);
    size_t all_done = 0, all_total = 0, all_new = 0, all_before = 0, all_failed = 0;
    double all_left = 0;
    bool all_unknown = false;
    std::string fresh;
    for (int k = 0; k < kKinds; ++k) {
      State::Count& c = st.kinds[k];
      const size_t left = c.total > c.done ? c.total - c.done : 0;
      const double t = seconds_left(c.recent, left, now, st.started);
      bool active = false;
      for (const auto& [id, r] : st.running) active = active || r.kind == k;
      const std::string when = !c.total ? "nothing to do" : !left ? "done" : t >= 0 ? duration_text(t) : active ? "starting" : "waiting";
      if (t < 0 && left) all_unknown = true;
      else all_left += t;
      char counts[32];
      std::snprintf(counts, sizeof counts, "%zu/%zu", c.done, c.total);
      std::snprintf(row, sizeof row, "  %-20s %s %13s %7zu %7zu %7zu  %s", kind_name(static_cast<Kind>(k)), bar(c.done, c.total, 24).c_str(),
                    counts, c.compiled, c.before, c.failed, when.c_str());
      put(row);
      all_done += c.done;
      all_total += c.total;
      all_new += c.compiled;
      all_before += c.before;
      all_failed += c.failed;
      if (c.fresh) fresh += (fresh.empty() ? "" : ", ") + std::string(kind_name(static_cast<Kind>(k))) + " " + std::to_string(c.fresh);
    }
    char counts[32];
    std::snprintf(counts, sizeof counts, "%zu/%zu", all_done, all_total);
    std::snprintf(row, sizeof row, "  %-20s %s %13s %7zu %7zu %7zu  %s", "total", bar(all_done, all_total, 24).c_str(), counts, all_new,
                  all_before, all_failed, all_done >= all_total ? "done" : all_unknown ? "not known yet" : duration_text(all_left).c_str());
    put(row);
    put("  new since the last compile: " + (fresh.empty() ? std::string("none known") : fresh + " (built first)"));
    put("  now:  " + (st.running.empty() && !st.activity.empty() ? st.activity : now_text(st.running, now, 3)));
    std::string last;
    for (auto it = st.finished.rbegin(); it != st.finished.rend(); ++it) last += (last.empty() ? "" : " | ") + *it;
    put("  last: " + (last.empty() ? std::string("nothing yet") : last));
    put(st.failures.empty() ? "  failed: none"
                            : "  failed: " + std::to_string(st.failures.size()) + ", each with its reason in logs\\compile-failures.txt; last: " +
                                  st.failures.back().what + " (" + st.failures.back().why + ")");
    // Only the board's own rows are redrawn next time (the notes printed above it stay).
    st.drawn_rows = rows - notes_shown;
  }
  std::fputs(out.c_str(), stdout);
  std::fflush(stdout);
}

void Progress::line(const std::string& text) {
  Sink sink;
  bool board;
  {
    std::lock_guard g(s().lock);
    sink = s().sink;
    board = s().dashboard;
    if (board) {
      s().notes.push_back(printable(text));
      if (s().notes.size() > 20) s().notes.erase(s().notes.begin());
    }
  }
  if (board) dashboard(true);
  sink(text);  // (the log file: americas --compile keeps the console for the dashboard)
}

std::string size_text(uint64_t bytes) {
  char text[32];
  if (bytes >= (uint64_t{1} << 20)) std::snprintf(text, sizeof text, "%.1f MiB", static_cast<double>(bytes) / (1 << 20));
  else std::snprintf(text, sizeof text, "%llu KiB", static_cast<unsigned long long>((bytes + 1023) >> 10));
  return text;
}

std::string duration_text(double seconds) {
  char text[32];
  const auto s = static_cast<unsigned long long>(std::max(0.0, seconds) + 0.5);
  if (s < 60) std::snprintf(text, sizeof text, "%llu s", s);
  else if (s < 3600) std::snprintf(text, sizeof text, "%llu min", (s + 30) / 60);
  else std::snprintf(text, sizeof text, "%llu h %llu min", s / 3600, (s % 3600 + 30) / 60);
  return text;
}

}  // namespace am::core

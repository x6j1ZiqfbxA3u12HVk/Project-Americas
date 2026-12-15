#pragma once

// Progress of compiling shaders and pipelines, by kind (shaders, compute, graphics and mesh
// pipelines). Every item ends one of three ways:
// - compiled now (DXC for a shader, AMD's driver for a pipeline),
// - built before (a shader's DXIL on disk, a pipeline in the pipeline library: kept for good),
// - failed, with its reason (every failure is listed: logs\compile-failures.txt).
// Nothing is "skipped": an item not tried counts as failed and says why.
// The time left comes from the rate of the last two minutes (built-before items take
// milliseconds, compiles seconds, so an average over the whole job misleads).
//
// Two ways to show it:
// - dashboard(): the console redrawn in place (americas --compile owns its window), one row per
//   kind, each cut to the window's width (a wrapped row broke the redraw):
//
//     Project Americas: compiling                     5 min so far, 8 of 8 threads busy
//     step 3 of 3: graphics and mesh pipelines (each pair of programs with its draw states)
//     kind                 progress                      done        new  before  failed  left
//     shaders              [########################]  12402/12402     0   12402      0  done
//     compute pipelines    [########################]   1224/1224      0    1224      0  done
//     graphics pipelines   [###############---------]   2293/3615    192    2097      4  22 min
//     mesh pipelines       [###############---------]   5287/8082     83    5171     33  9 min
//     total                [####################----]  21206/25323   275   20894     37  31 min
//     new since the last compile: graphics 120, mesh 40 (built first)
//     now:  mesh ddf980d5/df3b80d5 (385 KiB) 5 s | mesh c2ce80d5/5f2180d5 (404 KiB) 5 s | +5
//     last: graphics 0b05/c866 compiled in 4 s | graphics e6a6/c805 built before
//     failed: 37, each with its reason in logs\compile-failures.txt; last: mesh 6f86/e087 (...)
//
// - report(): one line every few seconds through the sink (a game run's log, shown in its
//   console among the other lines), only while something is being compiled.
//
// Workers call begin() and end() from any thread.

#include <cstdint>
#include <filesystem>
#include <string>

namespace am::core {

class Progress {
 public:
  using Sink = void (*)(const std::string& line);
  static Progress& get();

  // The kinds, in their display order.
  enum Kind { kShaders, kCompute, kGraphics, kMesh, kKinds };
  static const char* kind_name(Kind k);
  // kLost: not made because the GPU device was lost (no failure of the item: counted apart).
  enum Result { kCompiled, kBuiltBefore, kFailed, kLost };

  void set_sink(Sink sink);
  // How many items a kind has in all (it may grow while the job runs: add_total).
  void set_total(Kind k, size_t total);
  void add_total(Kind k, size_t more);
  // Items counted in the total that are not of this kind after all (a graphics program in the
  // compute list): taken out of it.
  void drop(Kind k, size_t items = 1);
  // An item started: what it is ("graphics 40b080d5/522580d5") and its size in bytes (0: none).
  // Returns its id for end().
  uint64_t begin(Kind k, const std::string& what, uint64_t bytes);
  // It finished; a failure says why.
  void end(uint64_t id, Result result, const std::string& why = std::string());
  // Items found built before (no time), and an item that failed without being started.
  void built_before(Kind k, size_t items = 1);
  void failed_item(Kind k, const std::string& what, const std::string& why);
  // New since the last compile (shown; they are built first).
  void set_new(Kind k, size_t items);

  // The in-place console view (at most every second unless `force`).
  void dashboard(bool force = false);
  // One status line through the sink (at most every 3 s unless `force`; none when idle).
  void report(bool force = false);
  // What the job does between items ("reading the game's pipeline list"): shown on the
  // dashboard's "now" row while nothing is being compiled. Empty: none.
  void set_activity(const std::string& text);
  // The step the job is on ("step 2 of 3: compute pipelines (...)").
  void set_phase(const std::string& text);
  // How many items are built at once (shown in the header; 0: not said).
  void set_workers(int n);
  // A plain line through the sink, or above the dashboard.
  void line(const std::string& text);
  // Use the dashboard (true) or report lines (false) when workers call update().
  void use_dashboard(bool on);
  void update(bool force = false);
  // Every failure, one a line ("kind<TAB>item<TAB>reason"), into `file`; how many.
  size_t write_failures(const std::filesystem::path& file) const;

  size_t done(Kind k) const;
  size_t failed(Kind k) const;
  size_t total(Kind k) const;

  struct State;  // (defined in progress.cpp)

 private:
  Progress() = default;
  State* s_ = nullptr;
  State& s() const;
};

// "187 KiB", "2.4 MiB".
std::string size_text(uint64_t bytes);
// "45 s", "12 min", "2 h 10 min".
std::string duration_text(double seconds);

}  // namespace am::core

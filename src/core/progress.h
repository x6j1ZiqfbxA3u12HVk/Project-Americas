#pragma once

// Progress of compiling shaders and pipelines, by kind (shaders, compute, graphics and mesh
// pipelines): how many of each are done of how many, how many failed, what is being compiled now
// (its kind, name and size) and the time left. The time left comes from the rate of the last two
// minutes: items found in a cache take milliseconds and compiles take seconds, so an average over
// the whole job misleads.
//
// Two ways to show it:
// - dashboard(): the console redrawn in place (americas --compile owns its window):
//
//     Project Americas: compiling                                      12 min 40 s
//     shaders             [##########----------]  3120 of  6214  50 %   2 failed   about 9 min
//     compute pipelines   [####----------------]   540 of  2702  20 %              about 31 min
//     graphics pipelines  [--------------------]     0 of  9011   0 %              waiting
//     mesh pipelines      [--------------------]     0 of  2686   0 %              waiting
//     total               [####----------------] 3660 of 20613  18 %              about 2 h 10 min
//     now: PS 630380d5 (493 KiB) 14 s | CS 2dcd80d5 (922 KiB) 9 s | +6 more
//
// - report(): one line every few seconds through the sink (a game run's log, shown in its
//   console among the other lines), only while something is being compiled.
//
// Workers call begin() and end() from any thread.

#include <cstdint>
#include <string>

namespace am::core {

class Progress {
 public:
  using Sink = void (*)(const std::string& line);
  static Progress& get();

  // The kinds, in their display order.
  enum Kind { kShaders, kCompute, kGraphics, kMesh, kKinds };
  static const char* kind_name(Kind k);

  void set_sink(Sink sink);
  // How many items a kind has in all (it may grow while the job runs: add_total).
  void set_total(Kind k, size_t total);
  void add_total(Kind k, size_t more);
  // An item started: what it is ("graphics 40b080d5/522580d5") and its size in bytes (0: none).
  // Returns its id for end().
  uint64_t begin(Kind k, const std::string& what, uint64_t bytes);
  // It finished (`ok` false: failed).
  void end(uint64_t id, bool ok = true);
  // Items found done already (in a cache), or not to be made: counted as done, no time.
  void skip(Kind k, size_t items = 1);

  // The in-place console view (at most every second unless `force`).
  void dashboard(bool force = false);
  // One status line through the sink (at most every 3 s unless `force`; none when idle).
  void report(bool force = false);
  // What the job does between items ("reading the game's pipeline list"): shown on the
  // dashboard's "now" row while nothing is being compiled. Empty: none.
  void set_activity(const std::string& text);
  // The step the job is on ("step 2 of 3: compute pipelines (...)"), shown in the header.
  void set_phase(const std::string& text);
  // How many items are built at once (shown in the header; 0: not said).
  void set_workers(int n);
  // A plain line through the sink, or above the dashboard.
  void line(const std::string& text);
  // Use the dashboard (true) or report lines (false) when workers call update().
  void use_dashboard(bool on);
  void update(bool force = false);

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

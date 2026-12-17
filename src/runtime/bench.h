#pragma once

// The benchmark: a scripted camera flies a fixed route through the city while the frames shown are
// timed (docs/notes/benchmark-plan.md). How the title is driven was read in ref\pengvin
// (crates/pengvin-loader/src/script_hook.rs, route/flight.rs) and every address again in our own
// disassembly of 1.0.2.1; the code is ours.
//
// AMERICAS_BENCH=<route file> turns it on (scripts\run-game.ps1 -Bench <route>). The route file:
//   area NAME              an area starts; the camera cuts to its first pose
//   player X Y Z           (optional) where the player stands during the area (feet, world metres)
//   NAME X Y Z HEADING PITCH SECONDS
//                          a pose (degrees; heading 0 looks along +y, -90 along +x); SECONDS from
//                          the previous pose, or for an area's first pose the hold there (the place
//                          loads; not measured)
// `#` starts a comment. Results: a `bench: result {json}` line in the run log, then `bench: done`.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace am::rt::bench {

struct Pose {
  float at[3] = {};
  float heading = 0, pitch = 0;  // degrees
  double seconds = 0;
};

struct Area {
  std::string name;
  bool has_player = false;
  float player[3] = {};
  std::vector<Pose> poses;  // at least two
};

// False with a reason (its line) when the text is not a route.
bool parse_route(std::string_view text, std::vector<Area>& areas, std::string& error);

// Where the camera is `t` seconds into the flight.
struct Placed {
  float at[3] = {};
  float velocity[3] = {};  // metres per second
  float heading = 0, pitch = 0;
  size_t area = 0;
  bool holding = false;  // in the area's hold (not measured)
  bool done = false;     // past the route's end
};
Placed pose_at(const std::vector<Area>& areas, double t);
double route_seconds(const std::vector<Area>& areas);

// Over frame intervals in milliseconds. Lows: the reciprocal of the mean of the slowest 1% (0.1%),
// valid from 100 (1,000) intervals, else negative. Percentiles by nearest rank.
struct Stats {
  size_t frames = 0;
  double seconds = 0, mean_fps = 0, low1_fps = -1, low01_fps = -1;
  double median_ms = 0, p99_ms = 0, p999_ms = 0, max_ms = 0;
};
Stats frame_stats(std::vector<double> intervals_ms);

// The title's side, when AMERICAS_BENCH names a route: hooks script_call and the script camera's
// stop in the image at `base` (not yet run). Logs and does nothing when a site is not this build's.
void install(uint8_t* base, size_t size);

// From the presenter, after each Present: timed while a measured segment flies.
void frame_presented();

// A picture the flight asked for (the start and middle of each area's moving part): its name
// (bench-<area>-start, -mid), once; the presenter saves the next frame shown as logs\<name>.bmp.
bool wants_capture(std::string& name);

}  // namespace am::rt::bench

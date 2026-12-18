#include "runtime/bench.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <sstream>

#include "runtime/d3d12x/pipeline_cache.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"
#include "runtime/title_hooks.h"

namespace am::rt::bench {

// ---------------------------------------------------------------------------------------------
// The route, the timeline and the statistics (no title).

bool parse_route(std::string_view text, std::vector<Area>& areas, std::string& error) {
  areas.clear();
  size_t line_number = 0;
  while (!text.empty()) {
    const size_t end = text.find('\n');
    std::string line(text.substr(0, end));
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    ++line_number;
    if (const size_t hash = line.find('#'); hash != std::string::npos) line.resize(hash);
    std::istringstream in(line);
    std::string word;
    if (!(in >> word)) continue;
    const auto bad = [&](const char* why) {
      error = "line " + std::to_string(line_number) + ": " + why;
      return false;
    };
    if (word == "area") {
      Area a;
      if (!(in >> a.name)) return bad("an area without a name");
      areas.push_back(std::move(a));
    } else if (word == "player") {
      if (areas.empty()) return bad("a player line before any area");
      Area& a = areas.back();
      if (!(in >> a.player[0] >> a.player[1] >> a.player[2])) return bad("a player line without x y z");
      a.has_player = true;
    } else {
      if (areas.empty()) return bad("a pose before any area");
      Pose p;
      if (!(in >> p.at[0] >> p.at[1] >> p.at[2] >> p.heading >> p.pitch >> p.seconds)) {
        return bad("a pose is: name x y z heading pitch seconds");
      }
      if (!std::isfinite(p.seconds) || p.seconds < 0 || (!areas.back().poses.empty() && p.seconds <= 0)) {
        return bad("a pose's seconds: a hold of 0 or more for an area's first, more than 0 after");
      }
      areas.back().poses.push_back(p);
    }
  }
  if (areas.empty()) {
    error = "no area";
    return false;
  }
  for (const Area& a : areas) {
    if (a.poses.size() < 2) {
      error = "area " + a.name + ": fewer than two poses";
      return false;
    }
  }
  return true;
}

double route_seconds(const std::vector<Area>& areas) {
  double s = 0;
  for (const Area& a : areas) {
    for (const Pose& p : a.poses) s += p.seconds;
  }
  return s;
}

Placed pose_at(const std::vector<Area>& areas, double t) {
  Placed out;
  const auto put = [&](const Pose& p) {
    std::memcpy(out.at, p.at, sizeof out.at);
    out.heading = p.heading;
    out.pitch = p.pitch;
  };
  for (size_t k = 0; k < areas.size(); ++k) {
    const std::vector<Pose>& poses = areas[k].poses;
    out.area = k;
    if (t < poses[0].seconds) {
      put(poses[0]);
      out.holding = true;
      return out;
    }
    t -= poses[0].seconds;
    for (size_t i = 1; i < poses.size(); ++i) {
      const Pose& a = poses[i - 1];
      const Pose& b = poses[i];
      if (t < b.seconds) {
        const float f = static_cast<float>(t / b.seconds);
        for (int c = 0; c < 3; ++c) {
          out.at[c] = a.at[c] + (b.at[c] - a.at[c]) * f;
          out.velocity[c] = static_cast<float>((b.at[c] - a.at[c]) / b.seconds);
        }
        // The heading the short way round.
        const float turn = std::fmod(b.heading - a.heading + 540.0f, 360.0f) - 180.0f;
        out.heading = a.heading + turn * f;
        out.pitch = a.pitch + (b.pitch - a.pitch) * f;
        return out;
      }
      t -= b.seconds;
    }
  }
  put(areas.back().poses.back());
  out.done = true;
  return out;
}

Stats frame_stats(std::vector<double> ms) {
  Stats s;
  s.frames = ms.size();
  if (ms.empty()) return s;
  std::sort(ms.begin(), ms.end());
  const size_t n = ms.size();
  double sum = 0;
  for (const double v : ms) sum += v;
  s.seconds = sum / 1000;
  s.mean_fps = sum > 0 ? 1000.0 * static_cast<double>(n) / sum : 0;
  const auto low = [&](size_t share) {
    const size_t k = std::max<size_t>(1, n / share);
    double slow = 0;
    for (size_t i = n - k; i < n; ++i) slow += ms[i];
    return slow > 0 ? 1000.0 * static_cast<double>(k) / slow : 0;
  };
  if (n >= 100) s.low1_fps = low(100);
  if (n >= 1000) s.low01_fps = low(1000);
  const auto rank = [&](double p) { return ms[std::min(n - 1, static_cast<size_t>(std::ceil(p * static_cast<double>(n))) - 1)]; };
  s.median_ms = rank(0.5);
  s.p99_ms = rank(0.99);
  s.p999_ms = rank(0.999);
  s.max_ms = ms.back();
  return s;
}

// ---------------------------------------------------------------------------------------------
// The title (1.0.2.1 only; docs/notes/benchmark-plan.md, "Read in our dump").

namespace {

constexpr uint32_t kScriptCall = 0x3de1f10;
constexpr uint32_t kFrameCounter = 0xa9437ac, kFrameIncrement = 0x24747c0;
constexpr uint32_t kPlayerPed = 0xab56e38;
constexpr uint32_t kTlsScriptThread = 0x1478, kTlsScriptId = 0xf38, kTlsVmReady = 0xf48;
constexpr uint32_t kThreadInstance = 0x8, kThreadCalls = 0x60, kInstanceId = 0x348;
constexpr uint32_t kDirector = 0x4ee7630, kCreate = 0x5a734c0, kCreateBody = kCreate + 0xf, kCreateAllowed = 0xab7f998;
constexpr uint32_t kDestroy = 0x57f3240, kStart = 0x5b7edc0, kStop = 0x18edfa0, kHeldCall = 0x18edde1, kHeldFrom = 0x18edde6;
constexpr uint32_t kFocus = 0x275ff60, kClearFocus = 0x5885500, kFocusState = 0xab56f20;
constexpr uint32_t kLockEnter = 0x4b40, kLockLeave = 0x4d9dab0, kScriptLock = 0xaad44e0, kLockLea = 0x3cd64af;
constexpr uint32_t kRenderState = 0x258;
constexpr uint32_t kScriptedCamera = 0x019286a9;  // DEFAULT_SCRIPTED_CAMERA
constexpr float kFov = 60.0f;
constexpr double kSettleSeconds = 20, kLogEvery = 5;
constexpr double kArriveMetres = 5;    // the player is at the start within this
// A player the title put elsewhere once the place loaded (its save position) is not sent again:
// every second send faulted in the title's own code (runs 1217-2008, -2013, -2245). The flight
// does not need them at the start (the camera and the streaming focus are ours): after
// kElsewhereSeconds loaded, it begins with the player where the title keeps them.
constexpr double kElsewhereSeconds = 5;
// The first send waits until the title has placed the player itself: standing within kStillMetres
// for kStillSeconds with the collision around them loaded. Runs 1217-2008 and 2013 sent them while
// the title was still moving them to their save position: it moved them back as the teleport
// ended, refused the sends after it and faulted.
constexpr double kStillSeconds = 10, kStillMetres = 1;
// A teleport or a load at the start that takes longer ends the run with that verdict, never a wait
// for good (run 1217-2050 waited 460 s, sending the player about while the user played).
constexpr double kStartLimitSeconds = 120;
// Each area is measured once it has loaded: the camera held at its first pose, the flight's clock
// stopped, until the title's storage requests have been quiet for kQuietSeconds (it asks for what
// the view needs as it sees it), at most kAreaLoadLimit. The wait is the area's load time, a result
// of its own; frames while loading are not counted (a half-loaded world draws fast and says nothing).
constexpr double kQuietSeconds = 3, kAreaLoadLimit = 90;
constexpr double kElsewhereMetres = 30;  // the rendered camera this far from every recent placed pose: not ours

enum NativeId : uint32_t {
  kSetCamActive, kSetCamCoord, kSetCamRot, kSetCamFov, kRenderedCamCoord, kPlayerPedId, kFreeze, kRequestCollision,
  kSetMaxWanted, kSetInvincible, kSetClockTime, kSetWeatherType, kStartTeleport, kUpdateTeleport, kStopTeleport, kEntityCoords,
  kCollisionLoaded, kCamExists, kNativeCount
};
struct NativeSite {
  const char* name;
  uint64_t hash;
  uint32_t rva;
};
constexpr NativeSite kNatives[kNativeCount] = {
    {"SET_CAM_ACTIVE", 0x9EC7FF3778D6A435, 0x3CD64A0},
    {"SET_CAM_COORD", 0x611B6219061182BE, 0x3CD6540},
    {"SET_CAM_ROT", 0xF52878E69C20597E, 0x3CD67E0},
    {"SET_CAM_FOV", 0x77262BD6D89991A6, 0x3CD6640},
    {"GET_FINAL_RENDERED_CAM_COORD", 0x13D4BE90ACAD1FDA, 0x3CD2F10},
    {"PLAYER_PED_ID", 0x6471F11FF69D8A77, 0x4504480},
    {"FREEZE_ENTITY_POSITION", 0x294E68AB82610485, 0x3C08A00},
    {"REQUEST_COLLISION_AT_COORD", 0x9D5FCC36F5C8DF0E, 0x4469E80},
    {"SET_MAX_WANTED_LEVEL", 0x11DC91E6D75B42D3, 0x3E90B70},
    {"SET_ENTITY_INVINCIBLE", 0x3BD903475A3C78C9, 0x3C14370},
    {"SET_CLOCK_TIME", 0x04D21127C5AD3A60, 0x3CD69A0},
    {"SET_WEATHER_TYPE", 0x01F6A4A5A6E8B0E5, 0x3E920D0},
    {"START_PLAYER_TELEPORT", 0xA12259A42077DD3A, 0x4509330},
    {"UPDATE_PLAYER_TELEPORT", 0x8D34043E3C6231B9, 0x450AC70},
    {"STOP_PLAYER_TELEPORT", 0xB99FE417F7A7479E, 0x45093D0},
    {"GET_ENTITY_COORDS", 0x6C660BB25792A0F9, 0x3C09D00},
    {"HAS_COLLISION_LOADED_AROUND_ENTITY", 0xAD4630A3414E9FF6, 0x3C0CE60},
    {"DOES_CAM_EXIST", 0x89B028FBEAC52BA8, 0x3CD0250},
};

// A handler's argument: {cells, result cells, count, result count}.
struct Context {
  uint64_t* args;
  uint64_t* ret;
  int32_t argc;
  uint32_t retc;
};
struct Cells {
  alignas(16) uint64_t v[16] = {};
};

uint8_t* g_base = nullptr;
std::vector<Area> g_areas;

using ScriptCall = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
using Stop = uint64_t (*)(uint64_t, uint64_t, uint64_t);
ScriptCall g_script_call = nullptr;
Stop g_stop = nullptr;
using CreatePast = int32_t (*)(uint64_t director, uint32_t kind, uint64_t body);
CreatePast g_create_past = nullptr;

std::atomic<uint32_t> g_last_frame{UINT32_MAX};
std::atomic<bool> g_busy{false}, g_finished{false};
std::atomic<uint64_t> g_guarded{0};
std::atomic<uint32_t> g_held_back{0};

template <typename T>
T title(uint32_t rva) {
  return reinterpret_cast<T>(g_base + rva);
}

Cells call(NativeId id, std::initializer_list<uint64_t> args, uint32_t retc) {
  Cells in, out;
  size_t n = 0;
  for (const uint64_t a : args) in.v[n++] = a;
  Context c{in.v, retc ? out.v : nullptr, static_cast<int32_t>(n), retc};
  title<void (*)(Context*)>(kNatives[id].rva)(&c);
  return out;
}

uint64_t bits(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return u;
}
float from_bits(uint64_t v) {
  const uint32_t u = static_cast<uint32_t>(v);
  float f = 0;
  std::memcpy(&f, &u, 4);
  return f;
}
// A vector's two cells: x | y << 32, then z.
void vector_cells(const float at[3], uint64_t& a, uint64_t& b) {
  a = bits(at[0]) | bits(at[1]) << 32;
  b = bits(at[2]);
}

uint32_t joaat(const char* s) {
  uint32_t h = 0;
  for (; *s; ++s) {
    h += static_cast<uint8_t>(*s >= 'A' && *s <= 'Z' ? *s - 'A' + 'a' : *s);
    h += h << 10;
    h ^= h >> 6;
  }
  h += h << 3;
  h ^= h >> 11;
  h += h << 15;
  return h;
}

double now_seconds() {
  static const double per = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1.0 / static_cast<double>(f.QuadPart);
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return static_cast<double>(c.QuadPart) * per;
}

// The process's CPU time in seconds, all of it or (`kernel_only`) the part spent in the kernel
// (system calls, page faults, the graphics kernel's work for the driver).
double process_cpu_seconds(bool kernel_only = false) {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
  const auto v = [](FILETIME f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
  return static_cast<double>(v(kernel) + (kernel_only ? 0 : v(user))) * 1e-7;
}

// ---- the frames shown, from the presenter

std::atomic<uint32_t> g_measuring{0};  // the measured area + 1; 0: none
std::mutex g_frames_lock;
std::vector<double> g_intervals;
uint32_t g_last_segment = 0;
double g_last_shown = 0;

// ---- the flight (the script thread only)

struct AreaResult {
  Stats stats;
  std::vector<double> intervals;
  double cpu_seconds = 0;
  double kernel_seconds = 0;  // of cpu_seconds, in the kernel
  uint64_t compiles = 0;
  uint32_t retakes = 0;
  uint32_t elsewhere = 0;  // ticks the rendered camera was not ours
  double load_seconds = 0;   // its wait for the title's storage to go quiet
  bool loaded = false;       // quiet within kAreaLoadLimit
};

enum class State { kWaiting, kTeleporting, kLoading, kFlying, kDone };
struct Flight {
  State state = State::kWaiting;
  double settle_since = 0, started = 0, logged = 0;
  uint64_t director = 0;
  int32_t camera = -1;
  uint64_t ped[2] = {};
  size_t area = SIZE_MAX;
  double phase_since = 0;  // when the teleport or the load began
  uint32_t retakes = 0;
  uint32_t sends = 0;  // teleports asked (one at the start)
  // The area loading (kQuietSeconds): since when, the last change of the storage count and the
  // count then; the flight's clock stopped meanwhile (paused: seconds taken out of it).
  bool loading_area = false;
  double load_since = 0, quiet_since = 0, frozen_at = 0, paused = 0;
  uint64_t last_requests = 0, load_requests = 0;
  double still_since = 0;  // the player standing at still_at since (kStillSeconds)
  double still_at[3] = {};
  // The rendered camera against the last poses placed (it shows a frame or two late).
  float placed[4][3] = {};
  uint32_t placed_count = 0;
  uint32_t elsewhere = 0;
  bool captured_mid = false;
  // The open segment.
  uint32_t segment = 0;
  double segment_cpu = 0;
  double segment_kernel = 0;
  uint64_t segment_compiles = 0;
  uint32_t segment_retakes = 0;
  uint32_t segment_elsewhere = 0;
  std::vector<AreaResult> results;
};
Flight g_flight;

void locked(void (*f)(void*), void* arg) {
  title<void (*)(uint64_t)>(kLockEnter)(reinterpret_cast<uint64_t>(g_base + kScriptLock));
  f(arg);
  title<void (*)(uint64_t)>(kLockLeave)(reinterpret_cast<uint64_t>(g_base + kScriptLock));
}

void render(uint64_t director, bool on) { title<void (*)(uint64_t, uint32_t, uint8_t)>(on ? kStart : kStop)(director, 0, 1); }

void focus(const Placed& p) {
  alignas(16) float at[4] = {p.at[0], p.at[1], p.at[2], 0};
  alignas(16) float velocity[4] = {p.velocity[0], p.velocity[1], p.velocity[2], 0};
  title<void (*)(const float*, const float*)>(kFocus)(at, velocity);
}

void place(int32_t camera, const Placed& p) {
  uint64_t a = 0, b = 0;
  vector_cells(p.at, a, b);
  call(kSetCamCoord, {static_cast<uint32_t>(camera), a, b, 0}, 0);
  constexpr float kRadians = 3.14159265358979f / 180.0f;
  const float rot[3] = {p.pitch * kRadians, 0, p.heading * kRadians};  // pitch, roll, heading
  vector_cells(rot, a, b);
  call(kSetCamRot, {static_cast<uint32_t>(camera), a, b, 2, 0}, 0);  // rotation order 2
}

void conditions(Flight& f, bool on) {
  call(kSetInvincible, {f.ped[0], f.ped[1], on ? 1u : 0u}, 0);
  if (!on) {
    call(kFreeze, {f.ped[0], f.ped[1], 0}, 0);
    return;
  }
  call(kSetMaxWanted, {0}, 0);
  call(kSetWeatherType, {joaat("sunny"), 1, 1, 0, 0, 0, 0}, 0);  // instant, held
}

// A picture of the next frame shown (logs\<name>.bmp), taken by the presenter (wants_capture).
std::mutex g_capture_lock;
std::string g_capture;
std::atomic<bool> g_capture_wanted{false};

void capture(const std::string& name) {
  std::lock_guard g(g_capture_lock);
  g_capture = name;
  g_capture_wanted.store(true, std::memory_order_release);
}

// A GPU profile of one frame (run-game.ps1 -GpuProfile sets AMERICAS_RGP_PROFILE to its file): asked
// of the recorder (am-rmv --record --mode profiling) by <profile>.dump, once, at the midpoint of the
// first area whose load ended quiet (fixed work, the area loaded), where the "-mid" picture is taken. The recorder
// captures the next frame and deletes the request; the flight does not wait for it.
void ask_gpu_profile(const std::string& area) {
  static bool asked = false;
  if (asked) return;
  asked = true;
  const DWORD length = GetEnvironmentVariableW(L"AMERICAS_RGP_PROFILE", nullptr, 0);
  if (!length) return;
  std::wstring request(length, L'\0');
  request.resize(GetEnvironmentVariableW(L"AMERICAS_RGP_PROFILE", request.data(), length));
  request += L".dump";
  HANDLE file = CreateFileW(request.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    logf("bench: no GPU profile asked for in %s (error %lu)", area.c_str(), GetLastError());
    return;
  }
  CloseHandle(file);
  logf("bench: a GPU profile of the next frame asked for in %s", area.c_str());
}

void open_segment(Flight& f, uint32_t segment) {
  {
    std::lock_guard g(g_frames_lock);
    g_intervals.clear();
    g_last_segment = 0;
  }
  f.segment = segment;
  f.segment_cpu = process_cpu_seconds();
  f.segment_kernel = process_cpu_seconds(true);
  f.segment_compiles = d3d12x::pipelines_compiled();
  f.segment_retakes = f.retakes;
  f.segment_elsewhere = f.elsewhere;
  g_measuring.store(segment, std::memory_order_release);
}

void close_segment(Flight& f) {
  if (!f.segment) return;
  g_measuring.store(0, std::memory_order_release);
  AreaResult& r = f.results[f.segment - 1];
  {
    std::lock_guard g(g_frames_lock);
    r.intervals = std::move(g_intervals);
    g_intervals = {};
  }
  r.stats = frame_stats(r.intervals);
  r.cpu_seconds = process_cpu_seconds() - f.segment_cpu;
  r.kernel_seconds = process_cpu_seconds(true) - f.segment_kernel;
  r.compiles = d3d12x::pipelines_compiled() - f.segment_compiles;
  r.retakes = f.retakes - f.segment_retakes;
  r.elsewhere = f.elsewhere - f.segment_elsewhere;
  logf("bench: %s: loaded in %.1f s%s; %zu frames, %.1f fps (1%% low %.1f), median %.1f ms, p99 %.1f ms, max %.1f ms; CPU %.1f ms a frame (%.1f of it in the kernel); %llu compiles; "
       "the camera elsewhere %u ticks",
       g_areas[f.segment - 1].name.c_str(), r.load_seconds, r.loaded ? "" : " (not quiet: measured anyway)", r.stats.frames, r.stats.mean_fps, r.stats.low1_fps, r.stats.median_ms, r.stats.p99_ms,
       r.stats.max_ms, r.stats.frames ? 1000.0 * r.cpu_seconds / static_cast<double>(r.stats.frames) : 0.0,
       r.stats.frames ? 1000.0 * r.kernel_seconds / static_cast<double>(r.stats.frames) : 0.0, static_cast<unsigned long long>(r.compiles), r.elsewhere);
  f.segment = 0;
}

std::string json_stats(const Stats& s) {
  char t[400];
  const auto opt = [](double v, char* out, size_t n) {
    if (v < 0) std::snprintf(out, n, "null");
    else std::snprintf(out, n, "%.2f", v);
  };
  char l1[32], l01[32];
  opt(s.low1_fps, l1, sizeof l1);
  opt(s.low01_fps, l01, sizeof l01);
  std::snprintf(t, sizeof t,
                "\"frames\":%zu,\"seconds\":%.2f,\"mean_fps\":%.2f,\"low1_fps\":%s,\"low01_fps\":%s,\"median_ms\":%.2f,"
                "\"p99_ms\":%.2f,\"p999_ms\":%.2f,\"max_ms\":%.2f",
                s.frames, s.seconds, s.mean_fps, l1, l01, s.median_ms, s.p99_ms, s.p999_ms, s.max_ms);
  return t;
}

void end_camera(Flight& f) {
  g_guarded.store(0, std::memory_order_release);
  if (f.camera >= 0) {
    render(f.director, false);
    struct Arg {
      uint64_t director;
      int32_t camera;
    } arg{f.director, f.camera};
    locked([](void* p) {
      auto* a = static_cast<Arg*>(p);
      title<void (*)(uint64_t, int32_t)>(kDestroy)(a->director, a->camera);
    }, &arg);
    f.camera = -1;
  }
  title<void (*)()>(kClearFocus)();
}

void finish(Flight& f, const char* failed) {
  close_segment(f);
  if (f.state == State::kTeleporting) call(kStopTeleport, {}, 0);
  if (f.state == State::kFlying) end_camera(f);
  if (f.state != State::kWaiting) conditions(f, false);
  f.state = State::kDone;
  g_finished.store(true);
  if (failed) {
    logf("bench: failed: %s", failed);
  } else {
    std::vector<double> all;
    double cpu = 0;
    uint64_t compiles = 0;
    uint32_t retakes = 0, elsewhere = 0;
    std::string areas;
    for (size_t k = 0; k < f.results.size(); ++k) {
      const AreaResult& r = f.results[k];
      all.insert(all.end(), r.intervals.begin(), r.intervals.end());
      cpu += r.cpu_seconds;
      compiles += r.compiles;
      retakes += r.retakes;
      elsewhere += r.elsewhere;
      char extra[240];
      std::snprintf(extra, sizeof extra, ",\"cpu_ms_per_frame\":%.2f,\"compiles\":%llu,\"retakes\":%u,\"elsewhere\":%u,\"load_s\":%.1f,\"loaded\":%s",
                    r.stats.frames ? 1000.0 * r.cpu_seconds / static_cast<double>(r.stats.frames) : 0.0,
                    static_cast<unsigned long long>(r.compiles), r.retakes, r.elsewhere, r.load_seconds, r.loaded ? "true" : "false");
      areas += std::string(k ? "," : "") + "{\"area\":\"" + g_areas[k].name + "\"," + json_stats(r.stats) + extra + "}";
    }
    const Stats total = frame_stats(all);
    std::string verdict;
    if (retakes) verdict += "camera retaken; ";
    if (elsewhere) verdict += "the camera rendered elsewhere; ";
    if (compiles) verdict += "pipelines compiled while measured; ";
    if (total.frames < 100) verdict += "fewer than 100 frames; ";
    if (verdict.empty()) verdict = "counts";
    else verdict.resize(verdict.size() - 2);
    char extra[240];
    std::snprintf(extra, sizeof extra, ",\"cpu_ms_per_frame\":%.2f,\"compiles\":%llu,\"retakes\":%u,\"elsewhere\":%u,\"held_back\":%u",
                  total.frames ? 1000.0 * cpu / static_cast<double>(total.frames) : 0.0, static_cast<unsigned long long>(compiles),
                  retakes, elsewhere, g_held_back.load());
    logf("bench: total: %zu frames, %.1f fps (1%% low %.1f, 0.1%% low %.1f), median %.1f ms, p99 %.1f ms, max %.1f ms; %s",
         total.frames, total.mean_fps, total.low1_fps, total.low01_fps, total.median_ms, total.p99_ms, total.max_ms, verdict.c_str());
    logf("bench: result {\"total\":{%s%s},\"verdict\":\"%s\",\"areas\":[%s]}", json_stats(total).c_str(), extra, verdict.c_str(),
         areas.c_str());
  }
  logf("bench: done");
}

void player(Flight& f) {
  const Cells ped = call(kPlayerPedId, {}, 2);
  f.ped[0] = ped.v[0];
  f.ped[1] = ped.v[1];
}

// The player, once, to the first area's place (pengvin's benchmark does the same: the player stays
// there for the whole flight); the camera is made only once the place has loaded around them.
void teleport(Flight& f) {
  const Area& a = g_areas[0];
  uint64_t v0 = 0, v1 = 0;
  vector_cells(a.player, v0, v1);
  player(f);  // (the title may have made the player's ped again since the last send)
  call(kFreeze, {f.ped[0], f.ped[1], 0}, 0);
  ++f.sends;
  call(kStartTeleport, {0, v0, v1, bits(a.poses[0].heading * 3.14159265358979f / 180.0f), 0, 0, 0, 0, 0}, 0);
  f.state = State::kTeleporting;
  f.phase_since = f.logged = now_seconds();
  logf("bench: the player sent to (%.1f, %.1f, %.1f)", a.player[0], a.player[1], a.player[2]);
}

void position(const Flight& f, double out[3]) {
  const Cells at = call(kEntityCoords, {f.ped[0], f.ped[1], 1}, 2);
  out[0] = from_bits(at.v[0]);
  out[1] = from_bits(at.v[0] >> 32);
  out[2] = from_bits(at.v[1]);
}

double from_start(const Flight& f) {
  double at[3];
  position(f, at);
  const double dx = at[0] - g_areas[0].player[0], dy = at[1] - g_areas[0].player[1], dz = at[2] - g_areas[0].player[2];
  return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void begin(Flight& f) {
  f.director = title<uint64_t (*)()>(kDirector)();
  if (f.director < 0x10000) return finish(f, "no script camera director");
  struct Arg {
    uint64_t director;
    int32_t camera;
  } arg{f.director, -1};
  // CreateCamera's body, past its check of a byte the world runs with at 0 (it is not read after).
  locked([](void* p) {
    auto* a = static_cast<Arg*>(p);
    a->camera = g_create_past(a->director, kScriptedCamera, reinterpret_cast<uint64_t>(g_base + kCreateBody));
  }, &arg);
  if (arg.camera < 0) return finish(f, "the title made no script camera");
  f.camera = arg.camera;
  f.results.assign(g_areas.size(), {});
  f.state = State::kFlying;
  call(kFreeze, {f.ped[0], f.ped[1], 1}, 0);
  const Placed p = pose_at(g_areas, 0);
  call(kSetCamFov, {static_cast<uint32_t>(f.camera), bits(kFov)}, 0);
  place(f.camera, p);
  call(kSetCamActive, {static_cast<uint32_t>(f.camera), 1}, 0);
  g_held_back.store(0);
  g_guarded.store(f.director, std::memory_order_release);
  render(f.director, true);
  focus(p);
  f.started = f.logged = now_seconds();
  logf("bench: flying %zu areas, %.0f s, camera %d", g_areas.size(), route_seconds(g_areas), f.camera);
}

void start_area(Flight& f, size_t k, double now) {
  f.area = k;
  f.captured_mid = false;
  call(kSetClockTime, {12, 0, 0, 0}, 0);
  logf("bench: area %s", g_areas[k].name.c_str());
  f.loading_area = true;
  f.load_since = f.quiet_since = now;
  f.frozen_at = now - f.started - f.paused;
  f.last_requests = f.load_requests = storage::requests_made();
}

// The area's load (kQuietSeconds): true once over, the clock going again.
bool area_loaded(Flight& f, double now) {
  const uint64_t n = storage::requests_made();
  if (n != f.last_requests) f.last_requests = n, f.quiet_since = now;
  const bool quiet = now - f.quiet_since >= kQuietSeconds;
  if (!quiet && now - f.load_since < kAreaLoadLimit) return false;
  AreaResult& r = f.results[f.area];
  r.load_seconds = quiet ? f.quiet_since - f.load_since : now - f.load_since;
  r.loaded = quiet;
  logf("bench: %s %s after %.1f s (%llu storage requests)", g_areas[f.area].name.c_str(), quiet ? "loaded" : "still loading",
       r.load_seconds, static_cast<unsigned long long>(n - f.load_requests));
  f.paused += now - f.load_since;
  f.loading_area = false;
  return true;
}

// Whether the frame's rendered camera is one of the last poses placed (it shows them a frame or two
// late); else the title rendered from another camera.
bool rendered_ours(Flight& f, const Placed& p, float seen[3]) {
  const Cells c = call(kRenderedCamCoord, {}, 2);
  seen[0] = from_bits(c.v[0]);
  seen[1] = from_bits(c.v[0] >> 32);
  seen[2] = from_bits(c.v[1]);
  bool ours = f.placed_count == 0;
  for (uint32_t k = 0; k < std::min<uint32_t>(f.placed_count, 4); ++k) {
    const double dx = seen[0] - f.placed[k][0], dy = seen[1] - f.placed[k][1], dz = seen[2] - f.placed[k][2];
    ours = ours || dx * dx + dy * dy + dz * dz <= kElsewhereMetres * kElsewhereMetres;
  }
  std::memcpy(f.placed[f.placed_count++ % 4], p.at, sizeof p.at);
  return ours;
}

void fly(Flight& f) {
  const double now = now_seconds();
  if ((call(kCamExists, {static_cast<uint32_t>(f.camera)}, 1).v[0] & 0xFF) == 0) {
    f.camera = -1;
    return finish(f, "the title removed the script camera");
  }
  Placed p = pose_at(g_areas, f.loading_area ? f.frozen_at : now - f.started - f.paused);
  if (p.done) return finish(f, nullptr);
  if (p.area != f.area) {
    close_segment(f);
    start_area(f, p.area, now);
  }
  if (f.loading_area && area_loaded(f, now)) p = pose_at(g_areas, now - f.started - f.paused);
  float seen[3];
  if (!rendered_ours(f, p, seen) && f.segment) {
    if (++f.elsewhere <= 10) {
      logf("bench: %s %.1f s: the title rendered from (%.1f, %.1f, %.1f), not our camera at (%.1f, %.1f, %.1f); the director's state %u",
           g_areas[p.area].name.c_str(), now - f.started, seen[0], seen[1], seen[2], p.at[0], p.at[1], p.at[2],
           *reinterpret_cast<const volatile uint32_t*>(f.director + kRenderState));
    }
  }
  if (!p.holding && !f.segment && !f.loading_area) {
    open_segment(f, static_cast<uint32_t>(p.area + 1));
    capture("bench-" + g_areas[p.area].name + "-start");
  }
  if (f.segment && !f.captured_mid) {
    // Halfway through the area's moving part.
    double hold_end = 0, area_end = 0;
    for (size_t k = 0; k <= p.area; ++k) {
      hold_end = area_end + g_areas[k].poses[0].seconds;
      for (const Pose& q : g_areas[k].poses) area_end += q.seconds;
    }
    if (now - f.started - f.paused >= (hold_end + area_end) / 2) {
      f.captured_mid = true;
      capture("bench-" + g_areas[p.area].name + "-mid");
      if (p.area < f.results.size() && f.results[p.area].loaded) ask_gpu_profile(g_areas[p.area].name);
    }
  }
  place(f.camera, p);
  focus(p);
  if (*reinterpret_cast<const volatile uint32_t*>(f.director + kRenderState) > 1) {
    render(f.director, true);
    if (++f.retakes <= 5) logf("bench: the title stopped the script camera; taken back (%u)", f.retakes);
  }
  if (now - f.logged >= kLogEvery) {
    f.logged = now;
    logf("bench: %s %.0f s: placed (%.1f, %.1f, %.1f), rendered from (%.1f, %.1f, %.1f)%s", g_areas[p.area].name.c_str(),
         now - f.started, p.at[0], p.at[1], p.at[2], seen[0], seen[1], seen[2], p.holding ? ", holding" : "");
  }
}

void tick(uint32_t frame) {
  Flight& f = g_flight;
  const double now = now_seconds();
  switch (f.state) {
    case State::kWaiting: {
      const uint64_t ped = *reinterpret_cast<const volatile uint64_t*>(g_base + kPlayerPed);
      if (!ped) {
        f.settle_since = 0;
        return;
      }
      if (!f.settle_since) {
        f.settle_since = now;
        logf("bench: the player is in the world (title frame %u, at %.1f s); the benchmark starts in %.0f s", frame, run_seconds(), kSettleSeconds);
      }
      if (now - f.settle_since < kSettleSeconds) return;
      player(f);
      if (g_areas[0].has_player) {
        double at[3];
        position(f, at);
        const double dx = at[0] - f.still_at[0], dy = at[1] - f.still_at[1], dz = at[2] - f.still_at[2];
        const bool loaded = (call(kCollisionLoaded, {f.ped[0], f.ped[1]}, 1).v[0] & 0xFF) != 0;
        if (!f.still_since || !loaded || std::sqrt(dx * dx + dy * dy + dz * dz) > kStillMetres) {
          f.still_since = now;
          std::copy(at, at + 3, f.still_at);
          return;
        }
        if (now - f.still_since < kStillSeconds) return;
        logf("bench: the player has stood at (%.1f, %.1f, %.1f) for %.0f s, %.0f s after entering the world", at[0], at[1], at[2],
             now - f.still_since, now - f.settle_since);
      }
      conditions(f, true);
      // Standing at the start already (a save made there: run 1217-2050), the flight begins: a
      // teleport to where they stand had the title move them 5.6 km away.
      if (g_areas[0].has_player && from_start(f) > kArriveMetres) return teleport(f);
      return begin(f);
    }
    case State::kTeleporting:
      if ((call(kUpdateTeleport, {0}, 1).v[0] & 0xFF) != 0) {
        call(kStopTeleport, {}, 0);
        uint64_t v0 = 0, v1 = 0;
        vector_cells(g_areas[0].player, v0, v1);
        call(kRequestCollision, {v0, v1}, 0);
        logf("bench: the teleport ended after %.1f s; waiting for the place to load", now - f.phase_since);
        f.state = State::kLoading;
        f.phase_since = now;
      } else if (now - f.phase_since >= kStartLimitSeconds) {
        return finish(f, "the teleport to the start did not end");
      } else if (now - f.logged >= kLogEvery) {
        f.logged = now;
        logf("bench: teleporting, %.0f s", now - f.phase_since);
      }
      return;
    case State::kLoading: {
      player(f);  // the ped the title has now, not the one at the send
      const bool loaded = (call(kCollisionLoaded, {f.ped[0], f.ped[1]}, 1).v[0] & 0xFF) != 0;
      const double off = from_start(f);
      if (loaded && off <= kArriveMetres) {
        logf("bench: the place loaded after %.1f s (the player %.1f m from it)", now - f.phase_since, off);
        return begin(f);
      }
      if (loaded && now - f.phase_since >= kElsewhereSeconds) {  // the title put the player elsewhere (its save position)
        logf("bench: the player is %.0f m from the start once loaded (the title placed them): the flight begins without them", off);
        return begin(f);
      }
      if (now - f.phase_since >= kStartLimitSeconds) return finish(f, "the start did not load");
      if (now - f.logged >= kLogEvery) {
        f.logged = now;
        logf("bench: loading the start, %.0f s (the player %.1f m from it)", now - f.phase_since, off);
      }
      return;
    }
    case State::kFlying:
      return fly(f);
    case State::kDone:
      return;
  }
}

// On the script thread, before the title's call: a tick once a title frame, on an outermost call.
void maybe_tick(uint64_t thread, uint32_t frame) {
  if (!thread || g_busy.exchange(true, std::memory_order_acquire)) return;
  auto** slots = reinterpret_cast<uint8_t**>(__readgsqword(0x58));
  uint8_t* block = slots ? slots[0] : nullptr;
  const auto calls = [](uint64_t t) { return *reinterpret_cast<const uint32_t*>(t + kThreadCalls); };
  if (block && block[kTlsVmReady]) {
    auto* current = reinterpret_cast<uint64_t*>(block + kTlsScriptThread);
    auto* id = reinterpret_cast<uint32_t*>(block + kTlsScriptId);
    const uint64_t instance = *reinterpret_cast<const uint64_t*>(thread + kThreadInstance);
    if (instance && calls(thread) == 0 && (!*current || calls(*current) == 0)) {
      const uint64_t current_was = *current;
      const uint32_t id_was = *id;
      *current = thread;
      *id = *reinterpret_cast<const uint32_t*>(instance + kInstanceId);
      g_last_frame.store(frame, std::memory_order_relaxed);
      tick(frame);
      *id = id_was;
      *current = current_was;
    }
  }
  g_busy.store(false, std::memory_order_release);
}

uint64_t script_called(uint64_t thread, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const uint32_t frame = *reinterpret_cast<const volatile uint32_t*>(g_base + kFrameCounter);
  if (frame != g_last_frame.load(std::memory_order_relaxed) && !g_finished.load(std::memory_order_relaxed)) maybe_tick(thread, frame);
  return g_script_call(thread, b, c, d, e, f);
}

// camBaseDirector::StopRendering(director, blend, flag): the title's own stop of the script camera,
// made when its list of rendering scripts is empty (none is: the camera is ours), is held back.
uint64_t stop_called(uint64_t director, uint64_t blend, uint64_t flag) {
  if (director && director == g_guarded.load(std::memory_order_acquire)) {
    const uint64_t from = reinterpret_cast<uint64_t>(_ReturnAddress()) - reinterpret_cast<uint64_t>(g_base);
    if (from == kHeldFrom) {
      if (g_held_back.fetch_add(1) < 5) logf("bench: held back the title's stop of the script camera");
      return 0;
    }
    logf("bench: let through a stop of the script camera from +0x%llx", static_cast<unsigned long long>(from));
  }
  return g_stop(director, blend, flag);
}

// ---- the checks at install

bool bytes_at(uint32_t rva, std::initializer_list<int> want) {
  uint32_t k = 0;
  for (const int b : want) {
    if (b >= 0 && g_base[rva + k] != b) return false;
    ++k;
  }
  return true;
}
// The target of the RIP-relative operand whose displacement is at `disp` in the instruction at
// `rva`, `length` bytes long.
uint32_t rip_target(uint32_t rva, uint32_t disp, uint32_t length) {
  int32_t d = 0;
  std::memcpy(&d, g_base + rva + disp, 4);
  return static_cast<uint32_t>(static_cast<int64_t>(rva) + length + d);
}

const char* check_sites(size_t size) {
  if (size < kPlayerPed + 8) return "the image is not this title's";
  if (!bytes_at(kFrameIncrement, {0xFF, 0x05}) || rip_target(kFrameIncrement, 2, 6) != kFrameCounter) return "the frame counter";
  if (!bytes_at(kDirector, {0x48, 0x8B, 0x05, -1, -1, -1, -1, 0xC3})) return "GetScriptCamDirector";
  if (!bytes_at(kCreate, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x80, 0x3D, -1, -1, -1, -1, 0x01, 0x75, -1, 0x48, 0x89, 0xCF, 0x89, 0xD1}) ||
      rip_target(kCreate + 6, 2, 7) != kCreateAllowed) {
    return "CreateCamera";
  }
  if (!bytes_at(kDestroy, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x89, 0xCE, 0x89, 0xD1})) return "DestroyCamera";
  if (!bytes_at(kStart, {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x85, 0xD2, 0x75, -1, 0xC7, 0x81, 0x58, 0x02, 0, 0, 1, 0, 0, 0})) {
    return "StartRendering";
  }
  if (!bytes_at(kStop + 0xC, {0x85, 0xD2, 0x75, -1, 0xC7, 0x81, 0x58, 0x02, 0, 0, 3, 0, 0, 0})) return "StopRendering";
  if (!bytes_at(kHeldCall, {0xE8}) || rip_target(kHeldCall, 1, 5) != kStop || kHeldCall + 5 != kHeldFrom) return "the held stop's call";
  if (!bytes_at(kFocus, {0xC7, 0x05, -1, -1, -1, -1, 2, 0, 0, 0, 0xC5, 0xF8, 0x28, 0x01}) || rip_target(kFocus, 2, 10) != kFocusState) {
    return "Streaming_SetFocusPosAndVel";
  }
  if (!bytes_at(kClearFocus, {0xC7, 0x05, -1, -1, -1, -1, 0, 0, 0, 0, 0xC3}) || rip_target(kClearFocus, 2, 10) != kFocusState) {
    return "Streaming_ClearFocus";
  }
  if (!bytes_at(kLockEnter, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x69, 0x1C})) return "the lock's enter";
  if (!bytes_at(kLockLeave, {0x48, 0x8B, 0x01, 0xFF, 0x49, 0x10})) return "the lock's leave";
  if (!bytes_at(kLockLea, {0x48, 0x8D, 0x3D}) || rip_target(kLockLea, 3, 7) != kScriptLock) return "the script lock";
  for (const NativeSite& n : kNatives) {
    const uint8_t* at = g_base + n.rva;
    const uint8_t shape[4] = {0x83, 0x79, 0x10, 0x00};  // cmp dword [rcx+10h], 0
    uint8_t pattern[10] = {0x48, 0xB9};                 // mov rcx, hash
    std::memcpy(pattern + 2, &n.hash, 8);
    if (std::search(at, at + 12, shape, shape + 4) == at + 12 || std::search(at, at + 0x100, pattern, pattern + 10) == at + 0x100) {
      return n.name;
    }
  }
  return nullptr;
}

}  // namespace

void frame_presented() {
  const uint32_t m = g_measuring.load(std::memory_order_acquire);
  if (!m) return;
  const double now = now_seconds();
  std::lock_guard g(g_frames_lock);
  if (m == g_last_segment) g_intervals.push_back(1000.0 * (now - g_last_shown));
  g_last_segment = m;
  g_last_shown = now;
}

bool wants_capture(std::string& name) {
  if (!g_capture_wanted.load(std::memory_order_acquire)) return false;
  std::lock_guard g(g_capture_lock);
  if (!g_capture_wanted.exchange(false)) return false;
  name = g_capture;
  return true;
}

void install(uint8_t* base, size_t size) {
  char path[MAX_PATH] = {};
  if (!GetEnvironmentVariableA("AMERICAS_BENCH", path, sizeof path) || !path[0]) return;
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    logf("bench: no route at %s: off", path);
    return;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string error;
  if (!parse_route(text, g_areas, error)) {
    logf("bench: the route %s: %s: off", path, error.c_str());
    return;
  }
  g_base = base;
  if (const char* wrong = check_sites(size)) {
    logf("bench: %s is not where build 1.0.2.1 has it: off", wrong);
    return;
  }
  // CreateCamera's prologue, then on to its body (r8): push rsi; push rdi; sub rsp, 28h; jmp r8.
  static constexpr uint8_t kPast[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x41, 0xFF, 0xE0};
  auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, sizeof kPast, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  DWORD old = 0;
  if (!stub) return;
  std::memcpy(stub, kPast, sizeof kPast);
  VirtualProtect(stub, sizeof kPast, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), stub, sizeof kPast);
  g_create_past = reinterpret_cast<CreatePast>(stub);
  static constexpr uint8_t kScriptCallEntry[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30};
  static constexpr uint8_t kStopEntry[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};
  if (!detour(base, size, {"camBaseDirector::StopRendering", kStop, kStopEntry}, reinterpret_cast<const void*>(&stop_called),
              reinterpret_cast<void**>(&g_stop))) {
    logf("bench: the script camera's stop not hooked: off");
    return;
  }
  if (!detour(base, size, {"script_call", kScriptCall, kScriptCallEntry}, reinterpret_cast<const void*>(&script_called),
              reinterpret_cast<void**>(&g_script_call))) {
    logf("bench: script_call not hooked: off");
    return;
  }
  logf("bench: route %s: %zu areas, %.0f s; the flight starts %.0f s after the player is in the world", path, g_areas.size(),
       route_seconds(g_areas), kSettleSeconds);
}

}  // namespace am::rt::bench

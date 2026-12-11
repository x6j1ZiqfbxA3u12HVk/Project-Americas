#pragma once

// What one structure walk does, in D3D's terms (docs/notes/decompile-rt.md, "Recognition by
// running the walk"): the walk is run on a battery of small structures that vary each thing D3D's
// rules look at (the triangle's facing, the instance's flags, the geometry's opacity, the
// instance's mask, one or two triangles, the hit's distance) and the D3D ray flags, instance
// mask, t min and first-hit choice that predict every run are found. A walk none predicts is not
// replaced.

#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "shader/dxil/dxil.h"

namespace am::shader::dxil {

struct WalkFit {
  bool ok = false;
  std::string error;
  // The ray flags: `flags`, or with `dyn_flags` the title's own flags word: flags | (word &
  // dyn_pass).
  uint32_t flags = 0;
  Value dyn_flags = kNone;
  uint32_t dyn_pass = 0;
  // The instance mask: `mask`, or the title's value `dyn_mask`.
  uint32_t mask = 0xFF;
  Value dyn_mask = kNone;
  // t min: `tmin` (a float's bits), or the title's value `dyn_tmin`.
  uint32_t tmin = 0;
  Value dyn_tmin = kNone;
  // The any-hit body: run for non-opaque candidates (`body`); whether it accepts the probe's
  // candidate, by the candidate's facing (the title's code can decide by HitKind), and whether it
  // leaves state of its own in the walk's outputs.
  bool body = false;
  bool accepts_front = false, accepts_back = false;
  bool body_state = false;
  // The edge the walk leaves by after a commit and without one.
  Block hit_from = kNone, hit_to = kNone, miss_from = kNone, miss_to = kNone;
  // What an output holds after a commit (`hit`) and without one (`miss`), found by running the
  // walk on probes that change one getter at a time.
  enum class Src : uint8_t {
    Unknown,
    Same,      // (hit) as without a commit
    Const,     // the constant `c`
    Input,     // (miss) the value `v` from before the walk
    Entry,     // (miss) its value on entry, carried from before the walk
    Count,     // the iteration count (`c` in one probe), read only by the iteration limit's compares
    RayT, BaryX, BaryY, InstanceIndex, InstanceID, Contribution, GeometryIndex, PrimitiveIndex,
    FrontFace,         // 1 front, 0 back
    HitKind,           // 0xFE front, 0xFF back
    CommittedHitKind,  // (body input) 0xFE / 0xFF after an earlier commit, 0 before any
    Pointer,           // the committed node's pointer (`c`), read only as hit or not
    State,             // (body input) the body's own state variable `c` (body_state_vars)
    // (Node reads after the walk, ray_query.cpp: a field read's `shift` says which.)
    Position,          // the committed triangle's vertex positions: byte shift (vertex * 12 + 4 * axis)
    ObjectToWorld,     // the committed instance's object-to-world 3x4: shift row * 4 + column
  };
  struct Meaning {
    Src hit = Src::Unknown, miss = Src::Unknown;
    uint64_t hit_c = 0, miss_c = 0;
    Value miss_v = kNone;
  };
  std::map<Value, Meaning> meanings;
  // The any-hit body: its blocks, entered at `body_entry`, left by one edge; `decision` (an i1 it
  // makes) commits the candidate when it is `decision_commits`. `body_inputs`: the values it
  // reads from the walk, or makes from the candidate's node fields, as candidate getters (or a
  // constant: a node pointer's test against 0).
  std::set<Block> body_blocks;
  Block body_entry = kNone, body_exit_from = kNone, body_exit_to = kNone;
  Value decision = kNone;
  bool decision_commits = true;
  // Or, where the body's paths decide differently, one decision for each edge into the exit
  // block: `v` (an i1 of the block it leaves) commits when it is `commits`; without `v`, the edge
  // always commits (`commits`) or never.
  struct DecisionEdge {
    Block from = kNone;
    Value v = kNone;
    bool commits = true;
  };
  std::vector<DecisionEdge> decision_edges;
  // The structure descriptors the walk's runs read (its root and base come from them).
  std::set<Value> descs;
  struct Input {
    Src s = Src::Unknown;
    uint64_t c = 0;
    Value v = kNone;  // CommittedHitKind: the value before the walk, read before a commit (kNone: 0)
  };
  std::map<Value, Input> body_inputs;
  // The body's own state: a variable of the walk only the body changes (the nearest t of some
  // rejected classes): its phis in the walk, its value on entry, and the body's new value at its
  // exit (kNone: the body only reads it).
  struct StateVar {
    std::set<Value> phis;
    Value entry = kNone, exit = kNone;
  };
  std::vector<StateVar> body_state_vars;
};
const char* src_name(WalkFit::Src s);

class WalkRun;

// `ray`: the walk's t max, origin and direction on entry; `limits`: its iteration limit's
// compares, forced as with no limit; `outputs`: the values code after the walk reads.
WalkFit fit_walk(const Module& m, const std::set<Block>& walk, Block entry, Block pred, const std::array<Value, 7>& ray,
                 const std::map<Value, uint64_t>& limits, const std::set<Value>& outputs, bool report);

}  // namespace am::shader::dxil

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
    FrontFace,  // 1 front, 0 back
    HitKind,    // 0xFE front, 0xFF back
    Pointer,    // the committed node's pointer (`c`), read only as hit or not
  };
  struct Meaning {
    Src hit = Src::Unknown, miss = Src::Unknown;
    uint64_t hit_c = 0, miss_c = 0;
    Value miss_v = kNone;
  };
  std::map<Value, Meaning> meanings;
};
const char* src_name(WalkFit::Src s);

class WalkRun;

// `ray`: the walk's t max, origin and direction on entry; `limits`: its iteration limit's
// compares, forced as with no limit; `outputs`: the values code after the walk reads.
WalkFit fit_walk(const Module& m, const std::set<Block>& walk, Block entry, Block pred, const std::array<Value, 7>& ray,
                 const std::map<Value, uint64_t>& limits, const std::set<Value>& outputs, bool report);

}  // namespace am::shader::dxil

#pragma once

// Running one structure walk of a lifted program (docs/notes/decompile-rt.md, "Recognition by
// running the walk"): an interpreter over the walk's blocks for one lane, on a small structure
// the caller lays out. Ray queries read what the walk does from it: which instance masks,
// facings and opacities it commits, whether a commit ends it, which of its values hold what.

#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "shader/dxil/dxil.h"

namespace am::shader::dxil {

// The structure a run walks: memory by byte address (the low 32 bits; the walks keep their
// structures below 4 GiB here), the structure descriptor's words, and what the node test gives
// for each node address it is asked about.
struct WalkWorld {
  std::map<uint32_t, uint32_t> memory;
  std::array<uint32_t, 8> descriptor{};
  std::map<uint64_t, std::array<uint32_t, 4>> tests;  // node byte address: the test's result
  // Values from outside the walk: those set here, the rest `outside`.
  std::map<Value, uint64_t> inputs;
  uint64_t outside = 0;
  // Values of the walk forced to these (the iteration limit's compares: never reached).
  std::map<Value, uint64_t> forced;
  // The any-hit body's resource reads: texture samples and buffer loads give this.
  uint32_t resource_value = 0;
};

// What a run did.
struct WalkTrace {
  bool ok = false;
  std::string error;               // why it stopped (ok false)
  Block from = kNone, to = kNone;  // the edge it left by
  std::vector<uint64_t> tested;    // node addresses, in order
  std::vector<float> extents;      // the ray extent passed to each node test, in order
  std::map<Value, uint64_t> values;  // the last value of every value the walk defines
  uint32_t steps = 0;              // blocks run
  std::set<Block> visited;         // the blocks run
  std::vector<std::pair<Value, bool>> branches;  // the first conditions taken (the report)
  uint32_t resources = 0;          // the title's resources read (the any-hit body ran)
  std::set<Value> defaulted;       // values from before the walk it read and the world did not set
  std::set<Value> descs;           // the structure descriptors (am.rt.desc) it evaluated, in or before the walk
};

class WalkRun {
 public:
  WalkRun(const Module& m, const std::set<Block>& walk, Block entry, Block pred) : m_(m), walk_(walk), entry_(entry), pred_(pred) {}
  WalkTrace run(const WalkWorld& world) const;
  // The values from before the walk its instructions read (the ray, t min, flags, ...).
  std::vector<Value> outside_reads() const;
  // Values from before the walk where the title's own flags, mask or t min can be: reads that
  // come from title values (not structure loads or wave lane masks alone), plus single integer
  // roots feeding bitwise flag arithmetic, stopping at `set`.
  std::vector<Value> outside_candidates(const std::map<Value, uint64_t>& set) const;
  // Whether `v` (outside the walk) is computed from `target` through pure instructions.
  bool depends_on(Value v, Value target) const;

 private:
  bool pure_inst(const Inst& in) const;
  const Module& m_;
  const std::set<Block>& walk_;
  Block entry_, pred_;
};

}  // namespace am::shader::dxil

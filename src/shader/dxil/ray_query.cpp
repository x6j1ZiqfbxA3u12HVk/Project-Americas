// The walks of the console's ray-tracing structures, back to RayQuery (docs/notes/decompile-rt.md).
//
// The lifter carries each walk as the console code has it, with three internal operations
// (am.rt.desc, am.rt.load, am.rt.test32 / am.rt.test64). Here a walk is the set of blocks that
// reach each other (a strongly connected part of the control flow) holding node tests; its entry
// is its one block entered from outside, its exits the edges leaving it, its outputs the values
// it defines that code after it reads. This first part finds them and describes the outputs
// (AMERICAS_RT_REPORT=1); the replacement by RayQuery follows from what they turn out to be.

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "shader/dxil/dxil.h"
#include "shader/dxil/walk_fit.h"
#include "shader/dxil/walk_run.h"

namespace am::shader::dxil {

bool Module::ray_queries(std::string& error) {
  // The internal operations' calls.
  const auto callee = [&](const Inst& in) -> const std::string* {
    if (in.op != Op::Call) return nullptr;
    const ValueInfo& f = values_[in.ops[0]];
    if (f.kind != ValueKind::Function) return nullptr;
    return &functions_[f.bits].name;
  };
  bool any = false;
  for (const Inst& in : insts_) {
    if (const std::string* n = callee(in); n && n->starts_with("am.rt.")) any = true;
  }
  if (!any) return true;
  const bool report = GetEnvironmentVariableA("AMERICAS_RT_REPORT", nullptr, 0) != 0;

  // Each live instruction's block; each block's successors.
  std::vector<Block> block_of(insts_.size(), UINT32_MAX);
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) block_of[ii] = b;
    }
  }
  const auto succs = [&](Block b) {
    std::vector<Block> out;
    const Inst& t = insts_[blocks_[b].insts.back()];
    if (t.op == Op::Br) out.push_back(t.ops[0]);
    else if (t.op == Op::CondBr) out = {t.ops[1], t.ops[2]};
    else if (t.op == Op::Switch) {
      out.push_back(t.ops[1]);
      for (size_t k = 3; k < t.ops.size(); k += 2) out.push_back(t.ops[k]);
    }
    return out;
  };
  const auto def = [&](Value v) -> int64_t {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst ? static_cast<int64_t>(values_[v].bits) : -1;
  };

  // Strongly connected parts of `domain` without `skip` (Tarjan, explicit stack).
  const auto sccs_of = [&](const std::vector<Block>& domain, Block skip) {
    std::set<Block> dom(domain.begin(), domain.end());
    dom.erase(skip);
    std::map<Block, uint32_t> index, low;
    std::set<Block> on;
    std::vector<Block> stack;
    std::vector<std::vector<Block>> out;
    uint32_t counter = 0;
    for (Block root : domain) {
      if (!dom.count(root) || index.count(root)) continue;
      std::vector<std::pair<Block, size_t>> work{{root, 0}};
      index[root] = low[root] = counter++;
      stack.push_back(root);
      on.insert(root);
      while (!work.empty()) {
        auto& [b, k] = work.back();
        const std::vector<Block> s = succs(b);
        if (k < s.size()) {
          const Block w = s[k++];
          if (!dom.count(w)) continue;
          if (!index.count(w)) {
            index[w] = low[w] = counter++;
            stack.push_back(w);
            on.insert(w);
            work.push_back({w, 0});
          } else if (on.count(w)) {
            low[b] = std::min(low[b], index[w]);
          }
          continue;
        }
        const Block done = b;
        work.pop_back();
        if (!work.empty()) low[work.back().first] = std::min(low[work.back().first], low[done]);
        if (low[done] == index[done]) {
          std::vector<Block> part;
          Block w;
          do {
            w = stack.back();
            stack.pop_back();
            on.erase(w);
            part.push_back(w);
          } while (w != done);
          out.push_back(part);
        }
      }
    }
    return out;
  };
  const auto cyclic = [&](const std::vector<Block>& part) {
    if (part.size() > 1) return true;
    if (part.empty()) return false;
    const std::vector<Block> s = succs(part[0]);
    return std::find(s.begin(), s.end(), part[0]) != s.end();
  };
  const auto tests_in = [&](const std::vector<Block>& part) {
    uint32_t n = 0;
    for (Block b : part) {
      for (uint32_t ii : blocks_[b].insts) {
        if (const std::string* c = callee(insts_[ii]); c && c->starts_with("am.rt.test")) ++n;
      }
    }
    return n;
  };
  // Peel outer shader loops around walks: when removing an SCC's single entry leaves every node
  // test inside cyclic sub-SCCs, that entry is an outer loop header, not the walk's own header.
  std::vector<std::vector<Block>> parts;
  std::function<void(const std::vector<Block>&)> collect_walks = [&](const std::vector<Block>& part) {
    if (!cyclic(part)) return;
    const uint32_t t = tests_in(part);
    if (!t) return;
    const std::set<Block> in_part(part.begin(), part.end());
    std::set<Block> entries;
    for (Block b : part) {
      for (Block p : blocks_[b].preds) {
        if (!in_part.count(p)) entries.insert(b);
      }
    }
    if (entries.size() == 1) {
      const std::vector<std::vector<Block>> subs = sccs_of(part, *entries.begin());
      uint32_t sub_tests = 0;
      for (const auto& sub : subs) {
        if (cyclic(sub)) sub_tests += tests_in(sub);
      }
      if (sub_tests == t) {
        for (const auto& sub : subs) collect_walks(sub);
        return;
      }
    }
    parts.push_back(part);
  };
  for (const auto& part : sccs_of(order_, kNone)) collect_walks(part);

  // An instruction described to a depth (the report).
  std::function<std::string(Value, int, const std::set<Block>&)> describe = [&](Value v, int depth, const std::set<Block>& walk) -> std::string {
    v = resolve(v);
    const ValueInfo& vi = values_[v];
    if (vi.kind == ValueKind::Int) return std::to_string(static_cast<int64_t>(static_cast<int32_t>(vi.bits)));
    if (vi.kind == ValueKind::Float) return "f" + std::to_string(vi.bits);
    if (vi.kind == ValueKind::Undef) return "undef";
    if (vi.kind != ValueKind::Inst) return "?";
    const Inst& in = insts_[vi.bits];
    const bool inside = walk.count(block_of[vi.bits]) != 0;
    std::string name;
    static const char* kOps[] = {"bin", "cast", "cmp", "select", "call", "load", "store", "gep", "alloca", "extract", "phi", "rmw", "cmpxchg", "insert"};
    static const char* kBins[] = {"add", "sub", "mul", "udiv", "sdiv", "urem", "srem", "shl", "lshr", "ashr", "and", "or", "xor"};
    if (in.op == Op::Bin) name = kBins[in.code];
    else if (in.op == Op::Call) {
      const std::string* n = callee(in);
      name = n ? *n : "call";
      if (name.starts_with("dx.op.") && in.ops.size() > 1 && values_[in.ops[1]].kind == ValueKind::Int) name += "#" + std::to_string(values_[in.ops[1]].bits);
    } else if (static_cast<size_t>(in.op) < std::size(kOps)) {
      name = kOps[static_cast<size_t>(in.op)];
    } else {
      name = "op" + std::to_string(static_cast<int>(in.op));
    }
    if (in.op == Op::Cmp) name += std::to_string(in.code);
    if (in.op == Op::Extract) name += "." + std::to_string(in.ops.size() > 1 ? in.ops[1] : 0);
    name += inside ? "@W" : "";
    name += "%" + std::to_string(v);
    if (depth == 0) return name;
    std::string s = name + "(";
    const size_t first = in.op == Op::Call ? (name.starts_with("dx.op.") ? 2 : 1) : 0;
    const size_t step = in.op == Op::Phi ? 2 : 1;
    const size_t end = in.op == Op::Extract ? 1 : in.ops.size();
    for (size_t k = first; k < end; k += step) {
      if (k > first) s += ", ";
      s += describe(in.ops[k], in.op == Op::Phi ? 0 : depth - 1, walk);
    }
    return s + ")";
  };

  // (Lab: AMERICAS_RT_SHOW=<value>,<value>... describes those values.)
  if (char show[256] = {}; report && GetEnvironmentVariableA("AMERICAS_RT_SHOW", show, sizeof show)) {
    for (char* p = show; *p;) {
      const Value v = static_cast<Value>(std::strtoul(p, &p, 10));
      if (v < values_.size()) std::fprintf(stderr, "RT show %%%u = %s\n", v, describe(v, 7, {}).c_str());
      while (*p == ',') ++p;
    }
  }
  // (Lab: AMERICAS_RT_BLOCKS=<block>,<block>... prints those blocks' instructions.)
  if (char show[512] = {}; report && GetEnvironmentVariableA("AMERICAS_RT_BLOCKS", show, sizeof show)) {
    for (char* p = show; *p;) {
      const Block b = static_cast<Block>(std::strtoul(p, &p, 10));
      while (*p == ',') ++p;
      if (b >= blocks_.size()) continue;
      std::fprintf(stderr, "RT block %u (preds", b);
      for (Block q : blocks_[b].preds) std::fprintf(stderr, " %u", q);
      std::fprintf(stderr, ")\n");
      for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
        for (uint32_t ii : *list) {
          const Inst& in = insts_[ii];
          if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
          if (in.result != kNone) {
            std::fprintf(stderr, "  %s\n", describe(in.result, 2, {}).c_str());
          } else if (in.op == Op::Br) {
            std::fprintf(stderr, "  br %u\n", in.ops[0]);
          } else if (in.op == Op::CondBr) {
            std::fprintf(stderr, "  br %s ? %u : %u\n", describe(in.ops[0], 1, {}).c_str(), in.ops[1], in.ops[2]);
          } else {
            std::fprintf(stderr, "  op %d%s\n", static_cast<int>(in.op), callee(in) ? (" " + *callee(in)).c_str() : "");
          }
        }
      }
    }
  }
  // Each walk's replacement, made once every walk is understood (the probes run the code as it
  // is).
  struct Plan {
    std::set<Block> walk;
    Block entry = kNone, pred = kNone;
    std::array<Value, 7> ray{};
    WalkFit fit;
    std::set<Value> outputs;
    std::map<Value, Value> entry_values;  // an output's value on entry (Src::Entry), kNone if none
    Value handle = kNone;                 // the structure the walk's node tests read
  };
  std::set<Block> all_walks;
  for (const std::vector<Block>& part : parts) {
    if (cyclic(part) && tests_in(part)) all_walks.insert(part.begin(), part.end());
  }
  std::map<Value, std::vector<uint32_t>> pre_readers;
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
        const size_t first = in.op == Op::Call ? 1 : 0;
        const size_t end = in.op == Op::Br ? 0
                           : in.op == Op::CondBr || in.op == Op::Switch || in.op == Op::Extract ? 1
                           : in.op == Op::Insert                                             ? 2
                                                                                             : in.ops.size();
        for (size_t k = first; k < end; k += in.op == Op::Phi ? 2 : 1) {
          const Value v = resolve(in.ops[k]);
          if (values_[v].kind == ValueKind::Inst) pre_readers[v].push_back(ii);
        }
      }
    }
  }
  const auto dead_after_walks = [&](Value o) {
    std::set<Value> seen;
    std::vector<Value> work{o};
    while (!work.empty()) {
      const Value v = work.back();
      work.pop_back();
      if (!seen.insert(v).second) continue;
      for (uint32_t ii : pre_readers[v]) {
        if (all_walks.count(block_of[ii])) continue;
        if (insts_[ii].op != Op::Phi) return false;
        work.push_back(insts_[ii].result);
      }
    }
    return true;
  };
  std::vector<Plan> plans;
  std::string first_error;
  uint32_t walks = 0;
  for (const std::vector<Block>& part : parts) {
    const std::set<Block> walk(part.begin(), part.end());
    if (part.size() == 1) {
      const std::vector<Block> s = succs(part[0]);
      if (std::find(s.begin(), s.end(), part[0]) == s.end()) continue;
    }
    uint32_t tests = 0;
    for (Block b : part) {
      for (uint32_t ii : blocks_[b].insts) {
        if (const std::string* n = callee(insts_[ii]); n && n->starts_with("am.rt.test")) ++tests;
      }
    }
    if (!tests) continue;
    ++walks;
    std::set<Block> entries, exits;
    for (Block b : part) {
      for (Block p : blocks_[b].preds) {
        if (!walk.count(p)) entries.insert(b);
      }
      for (Block s : succs(b)) {
        if (!walk.count(s)) exits.insert(s);
      }
    }
    // Outputs: values made in the walk that an instruction after it reads.
    std::set<Value> outputs;
    for (Block b : order_) {
      if (walk.count(b)) continue;
      for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
        for (uint32_t ii : *list) {
          const Inst& in = insts_[ii];
          if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;  // dead
          const bool phi = in.op == Op::Phi;
          const size_t first = in.op == Op::Call ? 1 : 0;
          const size_t end = in.op == Op::Br ? 0 : in.op == Op::CondBr || in.op == Op::Switch ? 1 : in.op == Op::Extract ? 1 : in.ops.size();
          for (size_t k = first; k < end; k += phi ? 2 : 1) {
            const int64_t d = def(in.ops[k]);
            if (d >= 0 && walk.count(block_of[static_cast<size_t>(d)])) outputs.insert(resolve(in.ops[k]));
          }
        }
      }
    }
    // An output the walk only carries: through its phis (inside the walk) every value is the
    // same one from outside (or the phis themselves); that value, else kNone.
    const auto carried = [&](Value o) -> Value {
      std::set<Value> seen;
      std::vector<Value> work{resolve(o)};
      Value outside = kNone;
      while (!work.empty()) {
        const Value v = resolve(work.back());
        work.pop_back();
        if (!seen.insert(v).second) continue;
        const int64_t d = def(v);
        if (d < 0 || !walk.count(block_of[static_cast<size_t>(d)])) {
          if (outside != kNone && outside != v) return kNone;
          outside = v;
          continue;
        }
        const Inst& in = insts_[static_cast<size_t>(d)];
        if (in.op != Op::Phi) return kNone;
        for (size_t k = 0; k < in.ops.size(); k += 2) work.push_back(in.ops[k]);
      }
      return outside;
    };
    // The values a computed output's phis take inside the walk (the updates).
    const auto updates = [&](Value o) {
      std::set<Value> seen, out;
      std::vector<Value> work{resolve(o)};
      while (!work.empty()) {
        const Value v = resolve(work.back());
        work.pop_back();
        if (!seen.insert(v).second) continue;
        const int64_t d = def(v);
        if (d >= 0 && walk.count(block_of[static_cast<size_t>(d)]) && insts_[static_cast<size_t>(d)].op == Op::Phi) {
          const Inst& in = insts_[static_cast<size_t>(d)];
          for (size_t k = 0; k < in.ops.size(); k += 2) work.push_back(in.ops[k]);
        } else {
          out.insert(v);
        }
      }
      return out;
    };
    // The walk's one entry and the edge into it.
    if (entries.size() != 1) {
      error = "ray queries: a walk with " + std::to_string(entries.size()) + " entries";
      return false;
    }
    const Block entry = *entries.begin();
    Block pred = kNone;
    for (Block p : blocks_[entry].preds) {
      if (walk.count(p)) continue;
      if (pred != kNone && pred != p) {
        error = "ray queries: a walk entered from two blocks";
        return false;
      }
      pred = p;
    }
    // A test operand's value on entry: back through copies, selects and phis inside the walk to
    // what it starts from, an entry phi's value on the edge in or a value made before the walk;
    // that value if it is one (kNone: none, or several).
    const auto on_entry = [&](Value v) -> Value {
      std::set<Value> seen, sources;
      std::vector<Value> work{resolve(v)};
      while (!work.empty()) {
        const Value x = resolve(work.back());
        work.pop_back();
        if (!seen.insert(x).second) continue;
        const int64_t d = def(x);
        if (d < 0 || !walk.count(block_of[static_cast<size_t>(d)])) {
          sources.insert(x);
          continue;
        }
        const Inst& in = insts_[static_cast<size_t>(d)];
        if (in.op == Op::Phi) {
          if (block_of[static_cast<size_t>(d)] == entry) {
            for (size_t k = 0; k + 1 < in.ops.size(); k += 2) {
              if (in.ops[k + 1] == pred) sources.insert(resolve(in.ops[k]));
              else work.push_back(in.ops[k]);
            }
            continue;
          }
          for (size_t k = 0; k < in.ops.size(); k += 2) work.push_back(in.ops[k]);
        } else if (in.op == Op::Select) {
          // (A constant arm beside one that is not: the console's legacy multiply, 0 where an
          // operand is, the product otherwise; the product is what the ray is made of.)
          const bool c1 = is_constant(resolve(in.ops[1])), c2 = is_constant(resolve(in.ops[2]));
          if (!c1 || c2) work.push_back(in.ops[1]);
          if (!c2 || c1) work.push_back(in.ops[2]);
        } else if (in.op == Op::Cast && in.code == static_cast<uint8_t>(Cast::Bitcast)) {
          work.push_back(in.ops[0]);
        } else {
          continue;  // computed in the walk: an instance's transformed ray
        }
      }
      return sources.size() == 1 ? *sources.begin() : kNone;
    };
    // The ray: the first node test whose ray operands all have a value on entry. t max, origin,
    // direction.
    std::array<Value, 7> ray;
    ray.fill(kNone);
    for (Block b : part) {
      for (uint32_t ii : blocks_[b].insts) {
        const std::string* n = callee(insts_[ii]);
        if (!n || !n->starts_with("am.rt.test") || ray[0] != kNone) continue;
        const size_t first = *n == "am.rt.test64" ? 3 : 2;
        std::array<Value, 7> r;
        bool all = true;
        for (size_t k = 0; k < 7; ++k) {
          r[k] = on_entry(insts_[ii].ops[first + k]);
          all = all && r[k] != kNone;
        }
        if (report) std::fprintf(stderr, "RT test %%%u: extent %s on entry %s\n", insts_[ii].result, describe(insts_[ii].ops[first], 3, walk).c_str(), r[0] == kNone ? "-" : describe(r[0], 2, walk).c_str());
        if (all) ray = r;
      }
    }
    if (ray[0] == kNone) {
      if (report) {
        for (Block b : part) {
          for (uint32_t ii : blocks_[b].insts) {
            const std::string* n = callee(insts_[ii]);
            if (!n || !n->starts_with("am.rt.test")) continue;
            std::fprintf(stderr, "RT noray test:");
            for (size_t k = 1; k < insts_[ii].ops.size(); ++k) std::fprintf(stderr, " [%zu] %s\n", k, describe(insts_[ii].ops[k], 3, walk).c_str());
          }
        }
      }
      error = "ray queries: a walk whose node tests take no ray from its entry";
      return false;
    }
    if (report) {
      std::fprintf(stderr, "RT ray: t max %s, origin %s %s %s, direction %s %s %s\n", describe(ray[0], 2, walk).c_str(), describe(ray[1], 1, walk).c_str(),
                   describe(ray[2], 1, walk).c_str(), describe(ray[3], 1, walk).c_str(), describe(ray[4], 1, walk).c_str(), describe(ray[5], 1, walk).c_str(),
                   describe(ray[6], 1, walk).c_str());
    }
    // The iteration count (the GDK's CurrentNumIterations): a closed web of phis and `+ 1` adds
    // inside the walk starting from an entry phi that enters at 0 (covering inner BLAS loop phis
    // too). Its compares with a value from before the walk (SetMaxNumIterations' limit) are forced
    // to what they are with no limit: count 0 against the largest limit.
    std::set<Value> counts;
    for (uint32_t ii : blocks_[entry].phis) {
      const Inst& phi = insts_[ii];
      bool count = true, grows = false;
      std::set<Value> seen{phi.result};
      std::vector<Value> work;
      for (size_t k = 0; k + 1 < phi.ops.size() && count; k += 2) {
        const Value v = resolve(phi.ops[k]);
        if (phi.ops[k + 1] == pred) count = values_[v].kind == ValueKind::Int && values_[v].bits == 0;
        else work.push_back(v);
      }
      while (!work.empty() && count) {
        const Value x = resolve(work.back());
        work.pop_back();
        if (!seen.insert(x).second) continue;
        const int64_t d = def(x);
        if (d < 0 || !walk.count(block_of[static_cast<size_t>(d)])) {
          count = false;
          break;
        }
        const Inst& in = insts_[static_cast<size_t>(d)];
        if (in.op == Op::Phi) {
          const bool at_entry = block_of[static_cast<size_t>(d)] == entry;
          for (size_t j = 0; j + 1 < in.ops.size() && count; j += 2) {
            const Value v = resolve(in.ops[j]);
            if (at_entry && in.ops[j + 1] == pred) count = values_[v].kind == ValueKind::Int && values_[v].bits == 0;
            else work.push_back(v);
          }
        } else if (in.op == Op::Bin && in.code == static_cast<uint8_t>(Bin::Add) &&
                   values_[resolve(in.ops[1])].kind == ValueKind::Int && values_[resolve(in.ops[1])].bits == 1) {
          grows = true;
          work.push_back(in.ops[0]);
        } else {
          count = false;
        }
      }
      if (count && grows) counts.insert(seen.begin(), seen.end());
    }
    const auto unlane = [&](Value v) {
      v = resolve(v);
      const int64_t d = def(v);
      if (d >= 0) {
        const Inst& in = insts_[static_cast<size_t>(d)];
        if (const std::string* n = callee(in); n && n->starts_with("dx.op.") && in.ops.size() > 2 &&
            values_[in.ops[1]].kind == ValueKind::Int && values_[in.ops[1]].bits == 118) {
          return resolve(in.ops[2]);
        }
      }
      return v;
    };
    std::map<Value, uint64_t> limits;  // the count's compares, as with no limit
    for (Block b : part) {
      for (uint32_t ii : blocks_[b].insts) {
        const Inst& in = insts_[ii];
        if (in.op != Op::Cmp || in.result == kNone) continue;
        const auto counted = [&](Value v) {
          v = unlane(v);
          if (counts.count(v)) return true;
          const int64_t d = def(v);
          if (d < 0) return false;
          const Inst& a = insts_[static_cast<size_t>(d)];
          return a.op == Op::Bin && a.code == static_cast<uint8_t>(Bin::Add) && counts.count(unlane(a.ops[0])) &&
                 values_[resolve(a.ops[1])].kind == ValueKind::Int;
        };
        const auto before = [&](Value v) {
          const int64_t d = def(unlane(v));
          return d < 0 || !walk.count(block_of[static_cast<size_t>(d)]);
        };
        const Pred p = static_cast<Pred>(in.code);
        bool r;
        if (counted(in.ops[0]) && before(in.ops[1])) {
          r = p == Pred::IUlt || p == Pred::IUle || p == Pred::INe || p == Pred::ISlt || p == Pred::ISle;  // 0 against the largest
        } else if (counted(in.ops[1]) && before(in.ops[0])) {
          r = p == Pred::IUgt || p == Pred::IUge || p == Pred::INe || p == Pred::ISgt || p == Pred::ISge;
        } else {
          continue;
        }
        limits[in.result] = r ? 1 : 0;
      }
    }
    std::set<Value> fit_outputs;
    for (const Value o : outputs) {
      if (!dead_after_walks(o)) fit_outputs.insert(o);
    }
    const WalkFit fit = fit_walk(*this, walk, entry, pred, ray, limits, fit_outputs, report);
    if (!fit.ok) {
      if (report) std::fprintf(stderr, "RT walk %u: %s\n", walks, fit.error.c_str());
      else {
        error = fit.error;
        return false;
      }
      if (first_error.empty()) first_error = fit.error;
    } else {
      Plan plan;
      plan.walk = walk;
      plan.entry = entry;
      plan.pred = pred;
      plan.ray = ray;
      plan.fit = fit;
      plan.outputs = outputs;
      for (const auto& [o, mn] : fit.meanings) {
        if (mn.miss == WalkFit::Src::Entry) plan.entry_values[o] = on_entry(o);
      }
      plans.push_back(std::move(plan));
    }
    if (report) {
      std::fprintf(stderr, "RT walk %u: %zu blocks, %u tests, %zu entries, %zu exits, %zu outputs\n", walks, part.size(), tests, entries.size(), exits.size(),
                   outputs.size());
      std::map<std::string, uint32_t> ops;
      for (Block b : part) {
        for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
          for (uint32_t ii : *list) {
            const Inst& in = insts_[ii];
            if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
            std::string k;
            if (const std::string* n = callee(in)) {
              k = *n;
              if (k.starts_with("dx.op.") && in.ops.size() > 1 && values_[in.ops[1]].kind == ValueKind::Int) k += "#" + std::to_string(values_[in.ops[1]].bits);
            } else {
              k = "op" + std::to_string(static_cast<int>(in.op)) + "." + std::to_string(in.code) + "." + std::to_string(static_cast<int>(types_[in.type].kind));
            }
            ++ops[k];
          }
        }
      }
      for (const auto& [k, n] : ops) std::fprintf(stderr, "  inst %s %u\n", k.c_str(), n);
      for (const Value o : outputs) {
        if (carried(o) != kNone) {
          std::fprintf(stderr, "  carried %%%u = %s\n", o, describe(carried(o), 1, walk).c_str());
          continue;
        }
        std::fprintf(stderr, "  out %%%u:\n", o);
        for (const Value u : updates(o)) std::fprintf(stderr, "      <- %s\n", describe(u, 4, walk).c_str());
        // Its readers after the walk (through phis), followed one step on.
        std::function<void(Value, int, std::set<Value>&)> readers = [&](Value v, int depth, std::set<Value>& seen) {
          for (Block b : order_) {
            if (walk.count(b)) continue;
            for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
              for (uint32_t ii : *list) {
                const Inst& in = insts_[ii];
                if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;  // dead
                bool reads = false;
                for (size_t k = 0; k < in.ops.size(); ++k) {
                  if (in.op == Op::Phi && (k & 1)) continue;
                  if (resolve(in.ops[k]) == v) reads = true;
                }
                if (!reads) continue;
                const Value r = in.result;
                if (in.op == Op::Phi) {
                  if (seen.insert(r).second) readers(r, depth, seen);
                  continue;
                }
                std::string what = r == kNone ? (in.op == Op::Store ? "store" : in.op == Op::CondBr ? "branch" : "op" + std::to_string(static_cast<int>(in.op))) : describe(r, 1, walk);
                std::fprintf(stderr, "      %*s-> %s\n", 2 * (2 - depth), "", what.c_str());
                if (depth > 1 && r != kNone) readers(r, depth - 1, seen);
              }
            }
          }
        };
        std::set<Value> seen;
        readers(o, 2, seen);
      }
    }
  }
  if (!first_error.empty()) {
    error = first_error;
    return false;
  }

  // ---- The replacement: each walk becomes a RayQuery ----
  //
  // Before the walk: AllocateRayQuery and TraceRayInline with the walk's ray and what the fit
  // found; then Proceed until it is done; after it, the values the code after the walk reads,
  // from the query's committed getters (a hit) or what the walk leaves without one (a miss).
  std::set<Block> in_walks, all_bodies;
  for (const Plan& p : plans) {
    in_walks.insert(p.walk.begin(), p.walk.end());
    all_bodies.insert(p.fit.body_blocks.begin(), p.fit.body_blocks.end());
  }
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  // Each value's readers in reachable blocks.
  std::map<Value, std::vector<uint32_t>> readers;
  std::vector<Block> where(insts_.size(), kNone);
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        where[ii] = b;
        const Inst& in = insts_[ii];
        if (!live(in)) continue;
        const size_t first = in.op == Op::Call ? 1 : 0;
        const size_t end = in.op == Op::Br ? 0
                           : in.op == Op::CondBr || in.op == Op::Switch || in.op == Op::Extract ? 1
                           : in.op == Op::Insert                                             ? 2
                                                                                             : in.ops.size();
        for (size_t k = first; k < end; k += in.op == Op::Phi ? 2 : 1) {
          const Value v = resolve(in.ops[k]);
          if (values_[v].kind == ValueKind::Inst) readers[v].push_back(ii);
        }
      }
    }
  }
  const auto in_walk_def = [&](Value v) {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst && values_[v].bits < where.size() && in_walks.count(where[values_[v].bits]) != 0;
  };
  // Read only inside deleted walk blocks (through phis after them): dies with the walks.
  const auto dead_after = [&](Value o) {
    std::set<Value> seen;
    std::vector<Value> work{o};
    while (!work.empty()) {
      const Value v = work.back();
      work.pop_back();
      if (!seen.insert(v).second) continue;
      for (uint32_t ii : readers[v]) {
        if (in_walks.count(where[ii]) && !all_bodies.count(where[ii])) continue;
        if (insts_[ii].op != Op::Phi) return false;
        work.push_back(insts_[ii].result);
      }
    }
    return true;
  };
  using Src = WalkFit::Src;
  // ---- Reads of the committed hit's nodes after the walk ----
  //
  // Code after a walk may read the hit's instance and triangle nodes through the node pointers the
  // walk leaves (the title's material lookup: contribution + geometry index). Such a read is an
  // am.rt.load at ((P >> 3) << 6) + base + offset, P a walk's pointer output or phis of them and
  // 0; by the node's kind and the offset it is a committed getter (GDK's node layout, as
  // ref\larp-main bvh.rs: instance +48 ID | mask << 24, +52 contribution | flags << 24, +112
  // InstanceIndex; triangle +48 GeometryIndex << 8 | opaque, +52 (+56 for the pair's second)
  // PrimitiveIndex), read only in the bits the getter gives. Anything else stays an am.rt.load
  // and stops the lift below (the coordinator's Q4).
  struct FieldRead {
    uint32_t load = 0;
    Value ptr = kNone;
    Src src = Src::Unknown;
    uint32_t shift = 0;
    std::set<Value> leaves;
  };
  std::vector<FieldRead> field_reads;
  std::set<uint32_t> field_loads;
  // Every node load's pointer and offset (a vertex's index read from the triangle's +60), and the
  // triangle vertex reads whose vertex is known once all are seen.
  std::map<Value, std::pair<Value, uint64_t>> node_at;
  struct VertexRead {
    FieldRead fr;
    Value index;   // the node vertex's number (times 12 in the address)
    uint64_t off;  // its axis' byte
  };
  std::vector<VertexRead> vertex_reads;
  // Reads of a bottom level's header word +60 (its base the instance's +60 word << 8): the scale
  // of its nodes' vertex positions (above 0xFFFFFF: three exponent bytes, the title multiplies
  // the positions back). The host's positions are the input's, unscaled: 0 there.
  std::vector<uint32_t> scale_loads;
  std::map<Value, size_t> pointer_plan;  // a walk's node pointer output -> its plan
  for (size_t pi = 0; pi < plans.size(); ++pi) {
    for (const auto& [o, mn] : plans[pi].fit.meanings) {
      if (mn.hit == Src::Pointer) pointer_plan[o] = pi;
    }
  }
  // An output that is 0 with a hit and without one (a pointer of the other kind's path).
  const auto zero_output = [&](Value v) {
    for (const Plan& p : plans) {
      const auto it = p.fit.meanings.find(v);
      if (it == p.fit.meanings.end()) continue;
      const WalkFit::Meaning& mn = it->second;
      return mn.miss == Src::Const && mn.miss_c == 0 && (mn.hit == Src::Same || (mn.hit == Src::Const && mn.hit_c == 0));
    }
    return false;
  };
  std::map<Value, std::vector<uint32_t>> tree_phis;  // the pointer trees' phis: their incoming, resolved now
  std::function<bool(Value, std::set<Value>&, std::set<Value>&)> pointer_tree = [&](Value v, std::set<Value>& seen, std::set<Value>& leaves) -> bool {
    v = resolve(v);
    if (!seen.insert(v).second) return true;
    uint64_t c = 1;
    if (constant_int(v, c)) return c == 0;
    if (pointer_plan.count(v)) {
      leaves.insert(v);
      return true;
    }
    if (zero_output(v)) return true;
    const int64_t d = def(v);
    if (d < 0 || in_walk_def(v) || insts_[static_cast<size_t>(d)].op != Op::Phi) return false;
    std::vector<uint32_t> ops = insts_[static_cast<size_t>(d)].ops;
    for (size_t k = 0; k < ops.size(); k += 2) {
      ops[k] = resolve(ops[k]);
      if (!pointer_tree(ops[k], seen, leaves)) return false;
    }
    tree_phis[v] = ops;
    return true;
  };
  // Whether the code after the walk reads `v` only in the bits of `mask`.
  std::function<bool(Value, uint32_t, std::set<Value>&)> reads_only = [&](Value v, uint32_t mask, std::set<Value>& seen) -> bool {
    if (mask == 0xFFFFFFFFu || !seen.insert(v).second) return true;
    const bool low = (mask & (mask + 1)) == 0;  // the bits below one
    for (uint32_t ii : readers[v]) {
      const Inst& in = insts_[ii];
      if (in_walks.count(where[ii])) continue;
      if (in.op == Op::Phi) {
        if (!reads_only(in.result, mask, seen)) return false;
        continue;
      }
      if (in.op != Op::Bin) return false;
      uint64_t c = 0;
      const bool c1 = constant_int(resolve(in.ops[1]), c);
      const bool c0 = !c1 && constant_int(resolve(in.ops[0]), c);
      const Bin b = static_cast<Bin>(in.code);
      if (b == Bin::And && (c0 || c1) && (c & ~uint64_t{mask} & 0xFFFFFFFFu) == 0) continue;
      if (b == Bin::LShr && c1 && resolve(in.ops[0]) == v && c < 32) {
        const uint32_t m2 = mask >> c | ~(0xFFFFFFFFu >> c);  // (the bits shifted in are 0)
        if (reads_only(in.result, m2, seen)) continue;
        return false;
      }
      if (low && (b == Bin::Add || b == Bin::Sub || b == Bin::Mul)) {
        if (reads_only(in.result, mask, seen)) continue;
        return false;
      }
      return false;
    }
    return true;
  };
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      const std::string* n = callee(in);
      uint64_t imm = 0;
      if (in_walks.count(b) || !live(in) || !n || *n != "am.rt.load" || in.ops.size() != 5 || !constant_int(resolve(in.ops[4]), imm)) continue;
      // The address: ((P >> 3) << 6) + base, | or + an offset.
      const auto skip_casts = [&](Value v) {
        int64_t d = def(v);
        while (d >= 0 && insts_[static_cast<size_t>(d)].op == Op::Cast) d = def(insts_[static_cast<size_t>(d)].ops[0]);
        return d;
      };
      const auto bin_const = [&](int64_t d, Bin op, uint64_t& c) -> const Inst* {
        if (d < 0) return nullptr;
        const Inst& x = insts_[static_cast<size_t>(d)];
        if (x.op != Op::Bin || static_cast<Bin>(x.code) != op || !constant_int(resolve(x.ops[1]), c)) return nullptr;
        return &x;
      };
      // The address as a sum: constants (the offset), the node's ((P >> 3) << 6), the pair's
      // offset by the pointer's kind (select(kind < 2, 52 + 4 * kind, 52): its primitive index),
      // and the base (descriptor words, the bottom structure's base: not read here).
      uint64_t off = imm;
      Value ptr = kNone, vtx = kNone, bottom = kNone;
      bool pair = false, other_ptr = false;
      std::function<void(Value)> term = [&](Value v) {
        v = resolve(v);
        uint64_t c = 0;
        if (constant_int(v, c)) {
          off += c;
          return;
        }
        int64_t d = skip_casts(v);
        if (d < 0) return;
        const Inst& x = insts_[static_cast<size_t>(d)];
        if (x.op != Op::Bin && x.op != Op::Select) return;
        if (x.op == Op::Bin && (static_cast<Bin>(x.code) == Bin::Add || static_cast<Bin>(x.code) == Bin::Or)) {
          term(x.ops[0]);
          term(x.ops[1]);
          return;
        }
        uint64_t s6 = 0, s3 = 0;
        if (const Inst* sh = bin_const(d, Bin::Shl, s6); sh && s6 == 6) {
          if (const Inst* lr = bin_const(def(sh->ops[0]), Bin::LShr, s3); lr && s3 == 3) {
            const Value p = resolve(lr->ops[0]);
            if (ptr != kNone && ptr != p) other_ptr = true;
            ptr = p;
          }
          return;
        }
        // A bottom level's base: an instance's +60 word << 8.
        if (uint64_t s8 = 0; bin_const(d, Bin::Shl, s8) && s8 == 8) {
          if (const auto it = node_at.find(resolve(x.ops[0])); it != node_at.end() && it->second.second == 60) bottom = it->second.first;
          return;
        }
        // A triangle's vertex: its number in the node (0-4) times 12.
        if (uint64_t m12 = 0; bin_const(d, Bin::Mul, m12) && m12 == 12) {
          if (vtx != kNone) other_ptr = true;
          vtx = resolve(x.ops[0]);
          return;
        }
        if (x.op == Op::Select) {
          // select(kind < 2, ((P & 7) << 2) + 52, 52)
          uint64_t c52 = 0, s2 = 0, a52 = 0, m7 = 0;
          const int64_t ad = skip_casts(x.ops[1]);
          const Inst* add = ad >= 0 ? bin_const(ad, Bin::Add, a52) : nullptr;
          const Inst* sh = add ? bin_const(def(add->ops[0]), Bin::Shl, s2) : nullptr;
          const Inst* an = sh ? bin_const(def(sh->ops[0]), Bin::And, m7) : nullptr;
          if (constant_int(resolve(x.ops[2]), c52) && c52 == 52 && a52 == 52 && s2 == 2 && an && m7 == 7) {
            const Value p = resolve(an->ops[0]);
            if (ptr != kNone && ptr != p) other_ptr = true;
            ptr = p;
            pair = true;
          }
        }
      };
      term(in.ops[1]);
      if (other_ptr) continue;
      if (ptr == kNone && bottom != kNone && vtx == kNone && !pair && off == 60) {
        if (report) std::fprintf(stderr, "RT node read %%%u (bottom level of %%%u, +60): its positions' scale, none\n", in.result, bottom);
        scale_loads.push_back(ii);
        field_loads.insert(ii);
        continue;
      }
      if (ptr == kNone) continue;
      if (vtx == kNone && !pair) node_at[in.result] = {ptr, off};
      FieldRead fr;
      fr.load = ii;
      fr.ptr = ptr;
      std::set<Value> seen;
      const auto skip = [&](const char* why) {
        if (report) std::fprintf(stderr, "RT node read %%%u (pointer %%%u, +%llu): %s\n", in.result, ptr, static_cast<unsigned long long>(off), why);
      };
      if (!pointer_tree(ptr, seen, fr.leaves) || fr.leaves.empty()) {
        skip("not a walk's pointer");
        continue;
      }
      std::set<uint64_t> kinds;
      for (Value l : fr.leaves) kinds.insert(plans[pointer_plan[l]].fit.meanings.at(l).hit_c & 7);
      if (kinds.size() != 1) {
        skip("pointers of several kinds");
        continue;
      }
      const uint64_t kind = *kinds.begin();
      uint32_t mask = 0xFFFFFFFFu;
      if (pair && (kind >= 2 || off != 0)) {
        skip("a pair's offset on a node not a triangle, or more");
        continue;
      }
      if (pair) fr.src = Src::PrimitiveIndex;
      else if (kind == 6 && off == 48) fr.src = Src::InstanceID, mask = 0xFFFFFF;
      else if (kind == 6 && off == 52) fr.src = Src::Contribution, mask = 0xFFFFFF;
      else if (kind == 6 && off == 112) fr.src = Src::InstanceIndex;
      else if (kind < 2 && off == 48) fr.src = Src::GeometryIndex, fr.shift = 8, mask = ~0xFFu;
      else if (kind < 2 && off == 52 + 4 * kind) fr.src = Src::PrimitiveIndex;
      // The instance's object-to-world 3x4 (rows at +0, +16, +32; world-to-object at +64).
      else if (kind == 6 && vtx == kNone && off < 48 && off % 16 != 12) fr.src = Src::ObjectToWorld, fr.shift = static_cast<uint32_t>(off / 16 * 4 + off % 16 / 4);
      else if (kind < 4 && vtx != kNone && off < 12 && off % 4 == 0) {
        // A vertex's axis: which vertex once every node load is known (below).
        if (report) std::fprintf(stderr, "RT node read %%%u (pointer %%%u, vertex %%%u, +%llu): Position\n", in.result, ptr, vtx, static_cast<unsigned long long>(off));
        vertex_reads.push_back({std::move(fr), vtx, off});
        continue;
      }
      else {
        skip(kind == 6 ? "an instance field no getter gives" : "a triangle field no getter gives");
        continue;
      }
      std::set<Value> rseen;
      if (!reads_only(in.result, mask, rseen)) {
        skip("read beyond the getter's bits");
        continue;
      }
      if (report) std::fprintf(stderr, "RT node read %%%u (pointer %%%u, +%llu): %s\n", in.result, ptr, static_cast<unsigned long long>(off), src_name(fr.src));
      field_loads.insert(ii);
      field_reads.push_back(std::move(fr));
    }
  }
  // Which of the triangle's vertices a vertex read reads, as the build's input names them: its
  // number in the node, evaluated for each triangle of the node (k, the pointer's kind) and each
  // vertex order the +60 byte can give, is the node's vertex TRIANGLE_VERTICES[k][p]; bits 1:0 of
  // the byte name the p barycentric I weighs (the input's second vertex), bits 3:2 J's (its
  // third), the other p is its first (ref\larp-main bvh.rs). One input vertex for all, or none.
  {
    static const uint32_t tri[4][3] = {{0, 1, 2}, {1, 3, 2}, {2, 3, 4}, {2, 4, 0}};
    std::function<bool(Value, Value, uint64_t, uint64_t, uint64_t&, int)> eval = [&](Value v, Value ptr, uint64_t pv, uint64_t word, uint64_t& out, int depth) -> bool {
      v = resolve(v);
      if (depth > 64) return false;
      if (constant_int(v, out)) return true;
      if (v == ptr) return out = pv, true;
      if (const auto it = node_at.find(v); it != node_at.end()) {
        if (it->second.first != ptr || it->second.second != 60) return false;
        return out = word, true;
      }
      const int64_t d = def(v);
      if (d < 0) return false;
      const Inst& x = insts_[static_cast<size_t>(d)];
      const auto bits = [&](uint64_t z) { const uint32_t n = types_[type_of(v)].n; return n >= 64 ? z : z & ((uint64_t{1} << n) - 1); };
      uint64_t a = 0, b = 0, c = 0;
      switch (x.op) {
        case Op::Cast:
          if (!eval(x.ops[0], ptr, pv, word, a, depth + 1)) return false;
          return out = bits(a), true;
        case Op::Bin:
          if (!eval(x.ops[0], ptr, pv, word, a, depth + 1) || !eval(x.ops[1], ptr, pv, word, b, depth + 1)) return false;
          switch (static_cast<Bin>(x.code)) {
            case Bin::Add: c = a + b; break;
            case Bin::Sub: c = a - b; break;
            case Bin::Mul: c = a * b; break;
            case Bin::Shl: c = a << (b & 31); break;
            case Bin::LShr: c = (a & 0xFFFFFFFFu) >> (b & 31); break;
            case Bin::And: c = a & b; break;
            case Bin::Or: c = a | b; break;
            case Bin::Xor: c = a ^ b; break;
            default: return false;
          }
          return out = bits(c), true;
        case Op::Cmp: {
          if (!eval(x.ops[0], ptr, pv, word, a, depth + 1) || !eval(x.ops[1], ptr, pv, word, b, depth + 1)) return false;
          const int64_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
          switch (static_cast<Pred>(x.code)) {
            case Pred::IEq: c = a == b; break;
            case Pred::INe: c = a != b; break;
            case Pred::IUgt: c = a > b; break;
            case Pred::IUge: c = a >= b; break;
            case Pred::IUlt: c = a < b; break;
            case Pred::IUle: c = a <= b; break;
            case Pred::ISgt: c = sa > sb; break;
            case Pred::ISge: c = sa >= sb; break;
            case Pred::ISlt: c = sa < sb; break;
            case Pred::ISle: c = sa <= sb; break;
            default: return false;
          }
          return out = c, true;
        }
        case Op::Select:
          if (!eval(x.ops[0], ptr, pv, word, a, depth + 1)) return false;
          return eval((a & 1) ? x.ops[1] : x.ops[2], ptr, pv, word, out, depth + 1);
        default: return false;
      }
    };
    const auto input_vertex = [&](Value index, Value ptr, uint32_t kinds) -> int {
      int found = -1;
      for (uint32_t k = 0; k < kinds; ++k) {
        for (uint32_t i = 0; i < 3; ++i) {
          for (uint32_t j = 0; j < 3; ++j) {
            if (i == j) continue;
            // (The other triangles' bytes another order: the read must take its own.)
            uint64_t word = 0;
            for (uint32_t t = 0; t < 4; ++t) word |= static_cast<uint64_t>(t == k ? (i | j << 2) : (j | i << 2)) << (8 * t);
            uint64_t n = 0;
            if (!eval(index, ptr, k, word, n, 0)) return -1;
            int p = -1;
            for (int q = 0; q < 3; ++q) {
              if (tri[k][q] == n) p = q;
            }
            if (p < 0) return -1;
            const int v = p == static_cast<int>(i) ? 1 : p == static_cast<int>(j) ? 2 : 0;
            if (found >= 0 && found != v) return -1;
            found = v;
          }
        }
      }
      return found;
    };
    for (VertexRead& vr : vertex_reads) {
      const Value r = insts_[vr.fr.load].result;
      // (All four triangles of a node; else the two of a pair, as the builder may keep.)
      int v = input_vertex(vr.index, vr.fr.ptr, 4);
      if (v < 0) v = input_vertex(vr.index, vr.fr.ptr, 2);
      if (v < 0) {
        if (report) std::fprintf(stderr, "RT node read %%%u (pointer %%%u): a vertex whose number is not one of the triangle's\n", r, vr.fr.ptr);
        continue;
      }
      vr.fr.src = Src::Position;
      vr.fr.shift = static_cast<uint32_t>(v * 12 + vr.off);
      if (report) std::fprintf(stderr, "RT node read %%%u (pointer %%%u): vertex %d, +%llu\n", r, vr.fr.ptr, v, static_cast<unsigned long long>(vr.off));
      field_loads.insert(vr.fr.load);
      field_reads.push_back(std::move(vr.fr));
    }
  }
  // A node pointer's address arithmetic: read on only into node loads (the field reads, and the
  // loads of the bottom structure's base that only address them).
  std::map<Value, bool> addressing_memo;
  std::vector<std::pair<uint32_t, Value>> stale_merges;  // (phi, the address it merges): 0 there after the walks
  std::function<bool(Value)> addressing = [&](Value v) -> bool {
    if (const auto it = addressing_memo.find(v); it != addressing_memo.end()) return it->second;
    addressing_memo[v] = true;
    for (uint32_t ii : readers[v]) {
      const Inst& in = insts_[ii];
      if (in_walks.count(where[ii]) || field_loads.count(ii)) continue;
      const std::string* n = callee(in);
      const bool node_load = n && *n == "am.rt.load";
      if (!node_load && in.op != Op::Bin && in.op != Op::Cast && in.op != Op::Cmp && in.op != Op::Select && in.op != Op::Phi) {
        if (report) std::fprintf(stderr, "RT addressing %%%u read by %%%u (op %d%s%s)\n", v, in.result, static_cast<int>(in.op), n ? " " : "", n ? n->c_str() : "");
        return addressing_memo[v] = false;
      }
      // A phi merging the address with other values: a register the console compiler reuses
      // (the address on paths that do not read it as data). Cut there, at the first merge: 0 in
      // its place after the walks (where the phi is only an address, nothing reads it then).
      if (in.op == Op::Phi) {
        std::set<Value> incoming;
        for (size_t k = 0; k < in.ops.size(); k += 2) incoming.insert(resolve(in.ops[k]));
        if (incoming.size() > 1) {
          if (report) std::fprintf(stderr, "RT addressing %%%u merged with other values in %%%u (a reused register)\n", v, in.result);
          stale_merges.push_back({ii, v});
          continue;
        }
      }
      if (!addressing(in.result)) {
        if (report) std::fprintf(stderr, "RT addressing chain %%%u -> %%%u (op %d%s)\n", v, in.result, static_cast<int>(in.op), node_load ? " load" : "");
        return addressing_memo[v] = false;
      }
    }
    return true;
  };
  // A node pointer read only as "hit or not" (== 0, != 0, and with the kind bits then == 0).
  uint32_t status_reader = UINT32_MAX;  // (the reader that is not, for the error)
  const auto status_only = [&](Value o) {
    const auto zero = [&](Value v) {
      uint64_t c = 1;
      return constant_int(resolve(v), c) && c == 0;
    };
    const auto is_test = [&](const Inst& in) {
      const Pred p = static_cast<Pred>(in.code);
      return in.op == Op::Cmp && (p == Pred::IEq || p == Pred::INe) && (zero(in.ops[0]) || zero(in.ops[1]));
    };
    std::set<Value> seen;
    std::vector<Value> work{o};
    while (!work.empty()) {
      const Value v = work.back();
      work.pop_back();
      if (!seen.insert(v).second) continue;
      for (uint32_t ii : readers[v]) {
        const Inst& in = insts_[ii];
        if (in_walks.count(where[ii]) || is_test(in)) continue;
        if (in.op == Op::Phi) {
          work.push_back(in.result);
          continue;
        }
        uint64_t c = 0;
        // A node's address, read on only into node loads that become getters.
        if (in.op == Op::Bin && static_cast<Bin>(in.code) == Bin::LShr && constant_int(resolve(in.ops[1]), c) && c == 3 && addressing(in.result)) continue;
        // Its kind (P & 7), read on only into node loads: a pair's offset (its primitive index).
        // Or compared with a constant (a triangle's kind < 4): the same for every hit's pointer.
        if (in.op == Op::Bin && static_cast<Bin>(in.code) == Bin::And && constant_int(resolve(in.ops[1]), c) && c == 7) {
          bool ok = true;
          for (uint32_t jj : readers[in.result]) {
            const Inst& r = insts_[jj];
            if (in_walks.count(where[jj])) continue;
            // (One answer for all four triangle kinds.)
            bool compare = false;
            if (uint64_t k = 0; r.op == Op::Cmp && (constant_int(resolve(r.ops[1]), k) || constant_int(resolve(r.ops[0]), k))) {
              const bool kind_first = resolve(r.ops[0]) == in.result;
              std::set<bool> answers;
              for (uint64_t t = 0; t < 4; ++t) {
                const uint64_t a = kind_first ? t : k, b = kind_first ? k : t;
                switch (static_cast<Pred>(r.code)) {
                  case Pred::IEq: answers.insert(a == b); break;
                  case Pred::INe: answers.insert(a != b); break;
                  case Pred::IUgt: case Pred::ISgt: answers.insert(a > b); break;
                  case Pred::IUge: case Pred::ISge: answers.insert(a >= b); break;
                  case Pred::IUlt: case Pred::ISlt: answers.insert(a < b); break;
                  case Pred::IUle: case Pred::ISle: answers.insert(a <= b); break;
                  default: answers = {false, true};
                }
              }
              compare = answers.size() == 1;
            }
            ok = ok && (compare || (r.result != kNone && addressing(r.result)));
          }
          if (ok) continue;
        }
        // The procedural bit (kind 6/7): 0 for every triangle's pointer, as for the stand-in, so any
        // compare of it with a constant agrees.
        const auto is_compare = [&](const Inst& r) { return r.op == Op::Cmp && (is_constant(resolve(r.ops[0])) || is_constant(resolve(r.ops[1]))); };
        if (in.op == Op::Bin && static_cast<Bin>(in.code) == Bin::And &&
            (constant_int(resolve(in.ops[1]), c) || constant_int(resolve(in.ops[0]), c)) && c == 4) {
          // (Its readers compare it, through phis that merge it.)
          std::set<Value> bit_seen;
          std::vector<Value> bits{in.result};
          while (!bits.empty()) {
            const Value bv = bits.back();
            bits.pop_back();
            if (!bit_seen.insert(bv).second) continue;
            for (uint32_t jj : readers[bv]) {
              if (in_walks.count(where[jj]) || is_compare(insts_[jj])) continue;
              if (insts_[jj].op == Op::Phi) {
                bits.push_back(insts_[jj].result);
                continue;
              }
              status_reader = jj;
              return false;
            }
          }
          continue;
        }
        status_reader = ii;
        return false;
      }
    }
    return true;
  };
  // `v` as type `t`: itself, its bits as the other number type, or an i1 widened.
  const auto as_type = [&](Value v, Type t) -> Value {
    if (v == kNone || type_of(v) == t) return v;
    const TypeKind a = types_[type_of(v)].kind, b = types_[t].kind;
    if ((a == TypeKind::Int || a == TypeKind::Float) && (b == TypeKind::Int || b == TypeKind::Float) && types_[type_of(v)].n == types_[t].n) {
      return bitcast(v, t);
    }
    if (type_of(v) == i1_ && b == TypeKind::Int) return cast(Cast::ZExt, v, t);
    if (type_of(v) == i32_ && t == f32_) return bitcast(v, t);
    if (type_of(v) == f32_ && t == i32_) return bitcast(v, t);
    return kNone;
  };
  const auto number = [&](Type t, uint64_t bits) -> Value {
    if (types_[t].kind == TypeKind::Float) return const_float(t, bits);
    if (types_[t].kind == TypeKind::Int) return const_int(t, types_[t].n >= 64 ? bits : bits & ((uint64_t{1} << types_[t].n) - 1));
    return kNone;
  };
  std::set<Block> bodies;  // the any-hit bodies' blocks, kept in the Proceed loops
  std::vector<Block> x_of(plans.size(), kNone);  // each walk's block after its Proceed loop
  // The hit triangles' vertex positions (docs/notes/ray-tracing.md, "Hit-triangle positions"):
  // the run's positions arena, a ByteAddressBuffer at t0 space 2 (absolute offsets), and per
  // structure register k (in register order) its top level's instance table at t<k + 1> space 2.
  std::map<uint32_t, uint32_t> positions_resource;  // register in space 2 -> declared resource
  const auto space2 = [&](uint32_t reg) {
    if (!positions_resource.count(reg)) positions_resource[reg] = declare_resource({ResourceClass::Srv, ResourceKind::RawBuffer, 2, reg});
    return annotate(resource_handle(positions_resource[reg]), positions_resource[reg]);
  };
  const auto positions = [&](Value structure) -> Value {  // the structure's instance table
    const int64_t an = def(structure);
    if (an < 0 || insts_[static_cast<size_t>(an)].ops.size() < 3) return kNone;
    const int64_t cr = def(insts_[static_cast<size_t>(an)].ops[2]);
    const std::string* cn = cr >= 0 ? callee(insts_[static_cast<size_t>(cr)]) : nullptr;
    uint64_t reg = 0;
    if (!cn || !cn->starts_with("dx.op.createHandleFromBinding") || !constant_int(resolve(insts_[static_cast<size_t>(cr)].ops[3]), reg)) return kNone;
    std::vector<std::pair<uint32_t, uint32_t>> regs;  // (space, register) of each structure
    bool found = false;
    for (const Resource& r : resources_) {
      if (r.kind != ResourceKind::RTAccelerationStructure) continue;
      regs.push_back({r.space, r.reg});
      found = found || r.reg == reg;
    }
    if (!found) return kNone;
    std::sort(regs.begin(), regs.end());
    uint32_t k = 0;
    while (regs[k].second != reg) ++k;
    return space2(k + 1);
  };
  std::map<std::tuple<size_t, Src, uint32_t>, Value> field_getters;  // (plan, getter, shift) -> value in its x
  for (Plan& p : plans) {
    const size_t pi = static_cast<size_t>(&p - plans.data());
    const WalkFit& f = p.fit;
    const auto failed = [&](const std::string& why) {
      error = "ray queries: " + why;
      return false;
    };
    // The structure: the descriptor the walk's values from before it come from (its root pointer
    // and base; the node tests' own descriptor words carry no base, the pointers do), back
    // through what is made outside every walk to the am.rt.desc calls (keyed by descriptor index
    // so two handle annotations of one structure count as one).
    const auto desc_key = [&](const Inst& in) -> uint64_t {
      uint64_t di = 0;
      if (constant_int(resolve(in.ops[1]), di)) return di;
      return (uint64_t{1} << 32) | resolve(in.ops[1]);
    };
    std::set<uint64_t> struct_keys;
    std::map<uint64_t, Value> handle_of;
    // The descriptors the walk reads itself (the view whose base it addresses nodes from).
    for (Block b : p.walk) {
      if (f.body_blocks.count(b)) continue;
      for (uint32_t ii : blocks_[b].insts) {
        const Inst& in = insts_[ii];
        const std::string* n = callee(in);
        if (!live(in) || !n || *n != "am.rt.desc") continue;
        if (in.ops.size() != 4) return failed("a structure descriptor without its handle");
        const uint64_t key = desc_key(in);
        struct_keys.insert(key);
        handle_of.try_emplace(key, resolve(in.ops[3]));
      }
    }
    // Else the ones its node tests' operands come from (below) that its runs read too: the
    // operands' dataflow also reaches registers the walk only carries (its short stack's slots
    // hold another site's structure on entry), and the runs also read views the walk reads
    // besides its structure (its instances'); the walk reads its structure in both.
    std::set<uint64_t> run_keys;
    const bool own = !struct_keys.empty();
    if (!own) {
      for (const Value dv : f.descs) {
        const int64_t d = def(dv);
        if (d < 0) continue;
        const Inst& in = insts_[static_cast<size_t>(d)];
        if (in.ops.size() != 4) return failed("a structure descriptor without its handle");
        const uint64_t key = desc_key(in);
        run_keys.insert(key);
        handle_of.try_emplace(key, resolve(in.ops[3]));
        if (report) {
          uint64_t di = 99, dk = 99;
          constant_int(resolve(in.ops[1]), di);
          constant_int(resolve(in.ops[2]), dk);
          std::fprintf(stderr, "RT run structure %%%u (desc %%%u: index %llu word %llu, block %u)\n", resolve(in.ops[3]), dv, static_cast<unsigned long long>(di),
                       static_cast<unsigned long long>(dk), where[static_cast<size_t>(d)]);
        }
      }
    }
    if (struct_keys.empty()) {
      std::set<Value> seen;
      std::vector<Value> work;
      std::map<Value, Value> reached_from;  // (report)
      const auto push = [&](Value o, Value from) {
        const Value r = resolve(o);
        if (!reached_from.count(r)) reached_from[r] = from;
        work.push_back(o);
      };
      for (Block b : p.walk) {
        if (f.body_blocks.count(b)) continue;  // (the body reads the candidate's nodes by its own descriptors)
        for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
          for (uint32_t ii : *list) {
            // The node tests' and node loads' operands (not the registers the walk only carries).
            const Inst& in = insts_[ii];
            const std::string* n = callee(in);
            if (!live(in) || !n || !(n->starts_with("am.rt.test") || *n == "am.rt.load")) continue;
            for (size_t k = 1; k < in.ops.size(); ++k) work.push_back(in.ops[k]);
          }
        }
      }
      while (!work.empty()) {
        const Value v = resolve(work.back());
        work.pop_back();
        if (!seen.insert(v).second) continue;
        const int64_t d = def(v);
        // (Back through the walk's own values, as its node pointer's phis to the root it starts at;
        // not into another walk.)
        if (d < 0 || static_cast<size_t>(d) >= where.size()) continue;
        if (const Block wb = where[static_cast<size_t>(d)]; in_walks.count(wb) && (!p.walk.count(wb) || f.body_blocks.count(wb))) continue;
        const Inst& x = insts_[static_cast<size_t>(d)];
        const std::string* xn = callee(x);
        if (xn && *xn == "am.rt.desc") {
          if (x.ops.size() != 4) return failed("a structure descriptor without its handle");
          const uint64_t key = desc_key(x);
          struct_keys.insert(key);
          handle_of.try_emplace(key, resolve(x.ops[3]));
          if (report) {
            // (Report: how the walk reaches this descriptor.)
            uint64_t di = 99, dk = 99;
            constant_int(resolve(x.ops[1]), di);
            constant_int(resolve(x.ops[2]), dk);
            std::fprintf(stderr, "RT structure %%%u (desc %%%u: index %llu word %llu, in block %u):", resolve(x.ops[3]), v, static_cast<unsigned long long>(di),
                         static_cast<unsigned long long>(dk), where[static_cast<size_t>(d)]);
            for (Value c = v; c != kNone && reached_from.count(c); c = reached_from[c]) std::fprintf(stderr, " <- %%%u op %d", reached_from[c], reached_from[c] < values_.size() && def(reached_from[c]) >= 0 ? static_cast<int>(insts_[static_cast<size_t>(def(reached_from[c]))].op) : -1);
            std::fprintf(stderr, "\n");
          }
        } else if (xn && *xn == "am.rt.load") {
          for (size_t k = 1; k < x.ops.size(); ++k) push(x.ops[k], v);
        } else if (x.op == Op::Bin || x.op == Op::Cast) {
          for (const uint32_t o : x.ops) push(o, v);
        } else if (x.op == Op::Select) {
          // (The values chosen, not the condition: an address is not made of a compare.)
          push(x.ops[1], v);
          push(x.ops[2], v);
        } else if (x.op == Op::Phi) {
          for (size_t k = 0; k < x.ops.size(); k += 2) push(x.ops[k], v);
        }
      }
    }
    if (!own && struct_keys.size() > 1) {
      std::set<uint64_t> both;
      for (const uint64_t k : struct_keys) {
        if (run_keys.count(k)) both.insert(k);
      }
      struct_keys = both;
    }
    if (struct_keys.size() != 1) {
      std::string list;
      for (const uint64_t k : struct_keys) list += " %" + std::to_string(handle_of[k]);
      return failed("a walk (entry block " + std::to_string(p.entry) + ") over " + std::to_string(struct_keys.size()) + " structures" + (list.empty() ? "" : " (" + list.substr(1) + ")"));
    }
    const Value struct_handle = handle_of.at(*struct_keys.begin());
    // What TraceRayInline takes must be made before every walk.
    for (const Value v : {p.ray[0], p.ray[1], p.ray[2], p.ray[3], p.ray[4], p.ray[5], p.ray[6], f.dyn_flags, f.dyn_mask, f.dyn_tmin}) {
      if (v != kNone && in_walk_def(v)) return failed("a ray made by another walk");
    }
    if (blocks_[p.pred].insts.empty() || (insts_[blocks_[p.pred].insts.back()].op != Op::Br && insts_[blocks_[p.pred].insts.back()].op != Op::CondBr)) {
      return failed("a walk entered by a switch");
    }

    // `done`: the Proceed loop's exit, where CommittedStatus is read; then the committed
    // getters (any_hit, tri_hit), made only where D3D defines them (Raytracing.html, RayQuery intrinsics: with nothing
    // committed only the ray's own values; the triangle's front face and barycentrics only for a
    // triangle hit; other calls are undefined, and an instance read through no instance hangs
    // the GPU); `x` merges them with 0.
    const Block r = block(), loop = block(), done = block(), any_hit = block(), tri_hit = block(), x = block();
    std::map<Value, Value> state_values;  // the walk's phis of the body's state -> the loop's
    retarget(p.pred, p.entry, r);
    at(r);
    const Value q = dx_call(178, "allocateRayQuery", kNone, i32_, {i32_}, Attr::None, {u32(f.flags)});
    Value flags = u32(f.flags);
    if (f.dyn_flags != kNone) flags = or_(and_(as_type(f.dyn_flags, i32_), u32(f.dyn_pass)), flags);
    const Value mask = f.dyn_mask != kNone ? and_(as_type(f.dyn_mask, i32_), u32(0xFF)) : u32(f.mask);
    const Value tmin = f.dyn_tmin != kNone ? as_type(f.dyn_tmin, f32_) : const_float(f32_, f.tmin);
    std::array<Value, 7> ray;
    for (size_t k = 0; k < 7; ++k) {
      ray[k] = as_type(p.ray[k], f32_);
      if (ray[k] == kNone) return failed("a ray value that is not a float");
    }
    if (tmin == kNone || mask == kNone) return failed("a t min or mask of another type");
    dx_call(179, "rayQuery_TraceRayInline", kNone, void_, {i32_, handle_, i32_, i32_, f32_, f32_, f32_, f32_, f32_, f32_, f32_, f32_}, Attr::None,
            {q, struct_handle, flags, mask, ray[1], ray[2], ray[3], tmin, ray[4], ray[5], ray[6], ray[0]});
    br(loop);
    at(loop);
    const Value more = dx_call(180, "rayQuery_Proceed", i1_, i1_, {i32_}, Attr::None, {q});
    if (f.body) {
      // The any-hit body: the title's own blocks run for each non-opaque triangle candidate, what
      // they read of the walk now the candidate's getters; their exit commits by the decision.
      const Block candidate = block(), decide = block(), commit = block();
      Block enter = block();
      // The body's own state: phis of the Proceed loop (its value on entry, then the body's).
      std::vector<uint32_t> state_phis;
      for (const WalkFit::StateVar& sv : f.body_state_vars) {
        Inst phi;
        phi.op = Op::Phi;
        phi.type = type_of(sv.entry);
        phi.result = add_value(ValueKind::Inst, phi.type, insts_.size());
        const Value lv = phi.result;
        const Value exit = sv.exit != kNone ? sv.exit : lv;
        phi.ops = {resolve(sv.entry), r, lv, candidate, exit, decide, exit, commit};
        state_phis.push_back(add_inst(std::move(phi)));
        blocks_[loop].phis.push_back(state_phis.back());
        for (const Value v : sv.phis) state_values[v] = lv;
      }
      cond_br(more, candidate, done);
      at(candidate);
      const Value type = dx_call(185, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});  // CandidateType
      cond_br(cmp(Pred::IEq, type, u32(0)), enter, loop);
      at(enter);
      std::map<Value, Value> inputs;
      for (const auto& [v, in] : f.body_inputs) {
        static const std::map<Src, std::pair<uint32_t, int>> ops = {
            {Src::RayT, {199, -1}}, {Src::BaryX, {193, 0}}, {Src::BaryY, {193, 1}}, {Src::InstanceIndex, {201, -2}}, {Src::InstanceID, {202, -2}},
            {Src::GeometryIndex, {203, -2}}, {Src::PrimitiveIndex, {204, -2}}, {Src::Contribution, {214, -2}}, {Src::FrontFace, {191, -3}},
            {Src::HitKind, {191, -3}},
        };
        const Type t = type_of(v);
        Value g = kNone;
        if (in.s == Src::Const) {
          g = number(t, in.c);
        } else if (in.s == Src::State) {
          g = as_type(insts_[state_phis.at(static_cast<size_t>(in.c))].result, t);
        } else if (in.s == Src::CommittedHitKind) {
          // (The committed front face only where a triangle is committed: D3D defines it there.)
          const Value st = dx_call(184, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});
          const Block face = block(), join = block();
          cond_br(cmp(Pred::IEq, st, u32(1)), face, join);
          at(face);
          const Value ff = dx_call(192, "rayQuery_StateScalar", i1_, i1_, {i32_}, Attr::ReadOnly, {q});
          const Value kind = select(ff, u32(0xFE), u32(0xFF));
          br(join);
          at(join);
          Inst phi;
          phi.op = Op::Phi;
          phi.type = i32_;
          phi.result = add_value(ValueKind::Inst, i32_, insts_.size());
          phi.ops = {kind, face, in.v != kNone ? as_type(in.v, i32_) : u32(0), enter};
          g = as_type(phi.result, t);
          blocks_[join].phis.push_back(add_inst(std::move(phi)));
          enter = join;
        } else if (const auto it = ops.find(in.s); it != ops.end()) {
          const auto [op, form] = it->second;
          if (form >= 0) g = dx_call(op, "rayQuery_StateVector", f32_, f32_, {i32_, i8_}, Attr::ReadOnly, {q, u8(static_cast<uint8_t>(form))});
          else if (form == -1) g = dx_call(op, "rayQuery_StateScalar", f32_, f32_, {i32_}, Attr::ReadOnly, {q});
          else if (form == -2) g = dx_call(op, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});
          else g = dx_call(op, "rayQuery_StateScalar", i1_, i1_, {i32_}, Attr::ReadOnly, {q});
          if (in.s == Src::HitKind) g = select(g, u32(0xFE), u32(0xFF));
          g = as_type(g, t);
        }
        if (g == kNone) return failed(std::string("an any-hit body input (") + src_name(in.s) + ") of another type");
        inputs[resolve(v)] = g;
      }
      for (const auto& [v, lv] : state_values) {
        if (!inputs.count(v)) inputs[v] = as_type(lv, type_of(v));
      }
      br(f.body_entry);
      // The body's reads of the walk become the getters; its entry's phis enter from `enter`.
      for (Block b : f.body_blocks) {
        for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
          for (uint32_t ii : *list) {
            Inst& in = insts_[ii];
            if (!live(in)) continue;
            const size_t first = in.op == Op::Call ? 1 : 0;
            const size_t end = in.op == Op::Br ? 0 : in.op == Op::CondBr || in.op == Op::Switch ? 1 : in.ops.size();
            for (size_t k = first; k < end; k += in.op == Op::Phi ? 2 : 1) {
              if (const auto it = inputs.find(resolve(in.ops[k])); it != inputs.end()) in.ops[k] = it->second;
            }
            if (in.op != Op::Phi) continue;
            std::vector<uint32_t> kept;
            bool entered = false;
            for (size_t k = 0; k + 1 < in.ops.size(); k += 2) {
              if (f.body_blocks.count(in.ops[k + 1])) {
                kept.push_back(in.ops[k]);
                kept.push_back(in.ops[k + 1]);
              } else if (!entered) {
                // (The body is entered once: one value from outside it.)
                if (in_walk_def(in.ops[k]) && !f.body_blocks.count(where[values_[resolve(in.ops[k])].bits])) {
                  return failed("an any-hit body entered with a value of the walk (%" + std::to_string(resolve(in.ops[k])) + ")");
                }
                kept.push_back(in.ops[k]);
                kept.push_back(enter);
                entered = true;
              }
            }
            in.ops = kept;
          }
        }
      }
      retarget(f.body_exit_from, f.body_exit_to, decide);
      Value decision = f.decision;
      if (const auto in_it = decision != kNone ? inputs.find(resolve(decision)) : inputs.end(); in_it != inputs.end()) decision = in_it->second;
      bool commits = f.decision_commits;
      if (decision == kNone) {
        // One decision for each edge into the exit block: an i1 phi there of whether it commits.
        std::vector<uint32_t> ops;
        for (const WalkFit::DecisionEdge& e : f.decision_edges) {
          Value c = boolean(e.commits);
          if (e.v != kNone) {
            // (A decision the body reads from the walk is its getter now.)
            const auto in_it = inputs.find(resolve(e.v));
            c = in_it != inputs.end() ? in_it->second : e.v;
            if (!e.commits) {
              const uint32_t end = open_end(e.from);
              at(e.from);
              c = xor_(c, boolean(true));
              close_end(e.from, end);
            }
          }
          ops.push_back(c);
          ops.push_back(e.from);
        }
        Inst phi;
        phi.op = Op::Phi;
        phi.type = i1_;
        phi.result = add_value(ValueKind::Inst, i1_, insts_.size());
        decision = phi.result;
        phi.ops = ops;
        blocks_[f.body_exit_from].phis.push_back(add_inst(std::move(phi)));
        commits = true;
      }
      at(decide);
      if (commits) cond_br(decision, commit, loop);
      else cond_br(decision, loop, commit);
      at(commit);
      dx_call(182, "rayQuery_CommitNonOpaqueTriangleHit", kNone, void_, {i32_}, Attr::None, {q});
      br(loop);
      bodies.insert(f.body_blocks.begin(), f.body_blocks.end());
    } else if ((f.flags & 1) == 0 && (f.accepts_front || f.accepts_back)) {
      // No body, and non-opaque triangles can reach it (no FORCE_OPAQUE: the title's flags word may
      // cull them instead): the walk commits each, as the fit found (both facings: one facing
      // only is a body).
      if (!(f.accepts_front && f.accepts_back)) return failed("a walk without a body that commits one facing");
      const Block candidate = block(), commit = block();
      cond_br(more, candidate, done);
      at(candidate);
      const Value type = dx_call(185, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});  // CandidateType
      cond_br(cmp(Pred::IEq, type, u32(0)), commit, loop);
      at(commit);
      dx_call(182, "rayQuery_CommitNonOpaqueTriangleHit", kNone, void_, {i32_}, Attr::None, {q});
      br(loop);
    } else {
      cond_br(more, loop, done);
    }
    at(done);
    const Value status = dx_call(184, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});
    const Value hit = cmp(Pred::INe, status, u32(0));
    cond_br(hit, any_hit, x);
    at(any_hit);
    cond_br(cmp(Pred::IEq, status, u32(1)), tri_hit, x);
    at(tri_hit);
    br(x);
    at(x);
    // A committed getter: made in `any` (or `tri`, triangle only), 0 in `x` where it is not.
    const auto guarded = [&](bool triangle, auto make) -> Value {
      const Block home = triangle ? tri_hit : any_hit;
      const Block here = current();
      const uint32_t end = open_end(home);
      at(home);
      const Value g = make();
      close_end(home, end);
      at(here);
      Inst phi;
      phi.op = Op::Phi;
      phi.type = type_of(g);
      phi.result = add_value(ValueKind::Inst, phi.type, insts_.size());
      const Value zero_v = number(phi.type, 0);
      phi.ops = triangle ? std::vector<uint32_t>{zero_v, done, zero_v, any_hit, g, tri_hit} : std::vector<uint32_t>{zero_v, done, g, any_hit, g, tri_hit};
      blocks_[x].phis.push_back(add_inst(std::move(phi)));
      return insts_[blocks_[x].phis.back()].result;
    };
    std::map<uint32_t, Value> getters;
    const auto getter = [&](Src s) -> Value {
      static const std::map<Src, std::pair<uint32_t, int>> ops = {
          {Src::RayT, {200, -1}}, {Src::BaryX, {194, 0}}, {Src::BaryY, {194, 1}}, {Src::InstanceIndex, {207, -2}}, {Src::InstanceID, {208, -2}},
          {Src::GeometryIndex, {209, -2}}, {Src::PrimitiveIndex, {210, -2}}, {Src::Contribution, {215, -2}}, {Src::FrontFace, {192, -3}},
      };
      const auto [op, form] = ops.at(s);
      const uint32_t key = op * 4 + (form >= 0 ? static_cast<uint32_t>(form) : 3);
      if (const auto it = getters.find(key); it != getters.end()) return it->second;
      // (CommittedRayT is defined with nothing committed too: t max.)
      if (op == 200) return getters[key] = dx_call(op, "rayQuery_StateScalar", f32_, f32_, {i32_}, Attr::ReadOnly, {q});
      const Value g = guarded(op == 192 || op == 194, [&] {
        if (form >= 0) return dx_call(op, "rayQuery_StateVector", f32_, f32_, {i32_, i8_}, Attr::ReadOnly, {q, u8(static_cast<uint8_t>(form))});
        if (form == -2) return dx_call(op, "rayQuery_StateScalar", i32_, i32_, {i32_}, Attr::ReadOnly, {q});
        return dx_call(op, "rayQuery_StateScalar", i1_, i1_, {i32_}, Attr::ReadOnly, {q});
      });
      return getters[key] = g;
    };
    // The node reads after the walk that read this walk's pointers.
    x_of[pi] = x;
    for (const FieldRead& fr : field_reads) {
      for (const Value l : fr.leaves) {
        if (pointer_plan[l] != pi || field_getters.count({pi, fr.src, fr.shift})) continue;
        if (fr.src == Src::ObjectToWorld) {
          const Value g = guarded(false, [&] {
            return dx_call(188, "rayQuery_StateMatrix", f32_, f32_, {i32_, i32_, i8_}, Attr::ReadOnly, {q, u32(fr.shift / 4), u8(static_cast<uint8_t>(fr.shift % 4))});
          });
          field_getters[{pi, fr.src, fr.shift}] = as_type(g, i32_);
          continue;
        }
        if (fr.src == Src::Position) {
          const Value instances = positions(struct_handle);
          if (instances == kNone) return failed("vertex positions of a structure not bound by register");
          const Value arena = space2(0);
          // The instance table's dword InstanceIndex: the instance's geometry table in the arena
          // (all ones: none); its dword GeometryIndex: the geometry's positions, 36 bytes a
          // primitive, three float3 in the input's order.
          const auto word = [&](Value buffer, Value at) { return extract(raw_load(i32_, buffer, at, 1, 4), 0); };
          const Value table = word(instances, shl(getter(Src::InstanceIndex), u32(2)));
          // (No positions: both reads at 0xFFFFFFF0, in the arena's last tile, never mapped, which
          // reads 0; the table read too, or 0xFFFFFFFF + 4 * GeometryIndex reads past the arena's end.)
          const Value none = cmp(Pred::IEq, table, u32(0xFFFFFFFFu));
          const Value geometry = word(arena, select(none, u32(0xFFFFFFF0u), add(table, shl(getter(Src::GeometryIndex), u32(2)))));
          const Value at = add(add(geometry, mul(getter(Src::PrimitiveIndex), u32(36))), u32(fr.shift));
          field_getters[{pi, fr.src, fr.shift}] = word(arena, select(none, u32(0xFFFFFFF0u), at));
          continue;
        }
        const Value g = getter(fr.src);
        field_getters[{pi, fr.src, fr.shift}] = fr.shift ? shl(g, u32(fr.shift)) : g;
      }
    }
    // An output's value after a commit (`committed`) or without one; kNone with `why` set if it
    // has none.
    std::string why;
    const auto value_for = [&](Value o, bool committed) -> Value {
      o = resolve(o);
      const auto it = f.meanings.find(o);
      // The body's own state: as the loop leaves it, unless the probes found a committed getter
      // in it (the committed node and t, which D3D's commit keeps the same).
      if (const auto sv = state_values.find(o);
          sv != state_values.end() && (it == f.meanings.end() || it->second.hit == Src::Same || it->second.hit == Src::Unknown)) {
        return as_type(sv->second, type_of(o));
      }
      if (!in_walk_def(o) || !p.walk.count(where[values_[o].bits])) return o;
      const Type t = type_of(o);
      if (dead_after(o)) return undef(t);
      Src s = it == f.meanings.end() ? Src::Unknown : committed ? it->second.hit : it->second.miss;
      if (committed && s == Src::Same) {
        committed = false;
        s = it->second.miss;
      }
      if (s == Src::Unknown) {
        why = "an output (%" + std::to_string(o) + ") of unknown meaning " + (committed ? "after a commit" : "without one");
        return kNone;
      }
      const WalkFit::Meaning& mn = it->second;
      switch (s) {
        case Src::Const: return number(t, committed ? mn.hit_c : mn.miss_c);
        case Src::Count: return number(t, mn.hit_c);
        case Src::Input: return as_type(mn.miss_v, t);
        case Src::Entry: {
          const auto e = p.entry_values.find(o);
          if (e == p.entry_values.end() || e->second == kNone) {
            why = "an output (%" + std::to_string(o) + ") whose value on entry has no one source";
            return kNone;
          }
          return as_type(e->second, t);
        }
        case Src::Pointer:
          // A hit kind the probes see constant (the other facing is culled): D3D's hit kind.
          if (mn.hit_c == 0xFE || mn.hit_c == 0xFF) return committed ? as_type(select(getter(Src::FrontFace), u32(0xFE), u32(0xFF)), t) : number(t, mn.miss_c);
          if (!status_only(o)) {
            why = "a node pointer (%" + std::to_string(o) + ") read as more than hit or not (by %" +
                  std::to_string(status_reader < insts_.size() ? insts_[status_reader].result : kNone) + ", op " +
                  std::to_string(status_reader < insts_.size() ? static_cast<int>(insts_[status_reader].op) : -1) + ")";
            return kNone;
          }
          return number(t, mn.hit_c);
        case Src::HitKind: return as_type(select(getter(Src::FrontFace), u32(0xFE), u32(0xFF)), t);
        default: return as_type(getter(s), t);
      }
    };
    const auto both = [&](Value o) -> Value {
      const Value h = value_for(o, true), m = value_for(o, false);
      if (h == kNone || m == kNone) return kNone;
      return h == m ? h : select(hit, h, m);
    };
    // The exits' phis: their values from the walk's blocks become values from `x`.
    std::set<Block> exits;
    for (Block b : p.walk) {
      for (Block s : succs(b)) {
        if (!p.walk.count(s)) exits.insert(s);
      }
    }
    for (Block e : exits) {
      for (uint32_t ii : blocks_[e].phis) {
        Inst& phi = insts_[ii];
        if (!live(phi)) continue;
        Value hv = kNone, mv = kNone;
        std::vector<uint32_t> kept;
        for (size_t k = 0; k + 1 < phi.ops.size(); k += 2) {
          const Block from = phi.ops[k + 1];
          if (!p.walk.count(from)) {
            kept.push_back(phi.ops[k]);
            kept.push_back(from);
            continue;
          }
          if (from == f.hit_from && e == f.hit_to) hv = phi.ops[k];
          if (from == f.miss_from && e == f.miss_to) mv = phi.ops[k];
        }
        if (e == f.hit_to || e == f.miss_to) {
          Value nv;
          if (e == f.hit_to && e == f.miss_to) {
            const Value h = value_for(hv, true), m = value_for(mv, false);
            nv = h == kNone || m == kNone ? kNone : h == m ? h : select(hit, h, m);
          } else {
            nv = e == f.hit_to ? value_for(hv, true) : value_for(mv, false);
          }
          if (nv == kNone) return failed(why);
          kept.push_back(nv);
          kept.push_back(x);
        }
        insts_[ii].ops = kept;
      }
    }
    // Other readers after the walk (including phis in downstream join blocks outside `exits`).
    std::map<Value, Value> forward;
    for (const Value o : p.outputs) {
      bool read = false;
      for (uint32_t ii : readers[o]) {
        if (p.walk.count(where[ii])) continue;
        const Inst& u = insts_[ii];
        if (!live(u)) continue;
        if (u.op != Op::Phi) {
          read = true;
        } else {
          for (size_t k = 0; k + 1 < u.ops.size(); k += 2) {
            if (resolve(u.ops[k]) == o && (!in_walks.count(u.ops[k + 1]) || all_bodies.count(u.ops[k + 1]))) read = true;
          }
        }
      }
      if (!read) continue;
      const Value v = both(o);
      if (v == kNone) return failed(why);
      forward[o] = v;
    }
    if (f.hit_to == f.miss_to) br(f.hit_to);
    else cond_br(hit, f.hit_to, f.miss_to);
    forward_.resize(values_.size(), kNone);
    for (const auto& [o, v] : forward) forward_[o] = v;
  }
  // The node reads after the walks: their pointers' phis mirrored as phis of the getters (an
  // edge from a walk comes from its x now, once; 0 and the other kind's path give 0).
  std::map<Block, size_t> plan_of_block;
  for (size_t pi = 0; pi < plans.size(); ++pi) {
    for (Block b : plans[pi].walk) plan_of_block[b] = pi;
  }
  std::map<std::tuple<Value, Src, uint32_t>, Value> mirrored;
  std::function<Value(Value, const FieldRead&)> field = [&](Value v, const FieldRead& fr) -> Value {
    if (const auto it = pointer_plan.find(v); it != pointer_plan.end()) return field_getters.at({it->second, fr.src, fr.shift});
    const auto ph = tree_phis.find(v);
    if (ph == tree_phis.end()) return u32(0);  // 0, or a zero output
    if (const auto it = mirrored.find({v, fr.src, fr.shift}); it != mirrored.end()) return it->second;
    const Block home = where[values_[v].bits];
    Inst phi;
    phi.op = Op::Phi;
    phi.type = i32_;
    phi.result = add_value(ValueKind::Inst, i32_, insts_.size());
    const Value r = phi.result;
    const uint32_t at_inst = add_inst(std::move(phi));
    blocks_[home].phis.push_back(at_inst);
    mirrored[{v, fr.src, fr.shift}] = r;
    std::vector<uint32_t> ops;
    std::set<size_t> from_walks;
    const std::vector<uint32_t> in = ph->second;
    for (size_t k = 0; k + 1 < in.size(); k += 2) {
      const auto w = plan_of_block.find(in[k + 1]);
      if (w == plan_of_block.end()) {
        const Value fv = field(in[k], fr);
        ops.push_back(fv);
        ops.push_back(in[k + 1]);
        continue;
      }
      const size_t pi = w->second;
      if (from_walks.count(pi) || (home != plans[pi].fit.hit_to && home != plans[pi].fit.miss_to)) continue;
      from_walks.insert(pi);
      Value fv = u32(0);
      for (size_t j = 0; j + 1 < in.size(); j += 2) {
        const auto wj = plan_of_block.find(in[j + 1]);
        if (wj != plan_of_block.end() && wj->second == pi && pointer_plan.count(in[j])) fv = field(in[j], fr);
      }
      ops.push_back(fv);
      ops.push_back(x_of[pi]);
    }
    insts_[at_inst].ops = ops;
    return r;
  };
  for (const auto& [ii, v] : stale_merges) {
    Inst& phi = insts_[ii];
    for (size_t k = 0; k < phi.ops.size(); k += 2) {
      if (resolve(phi.ops[k]) == v) phi.ops[k] = number(type_of(v), 0);
    }
  }
  for (const uint32_t ii : scale_loads) {
    forward_.resize(values_.size(), kNone);
    forward_[insts_[ii].result] = u32(0);
  }
  for (const FieldRead& fr : field_reads) {
    forward_.resize(values_.size(), kNone);
    const Value v = field(fr.ptr, fr);
    forward_.resize(values_.size(), kNone);
    forward_[insts_[fr.load].result] = v;
  }
  // The walks' blocks are left unreachable (but the bodies'); what only they read goes with them.
  for (Block b : bodies) in_walks.erase(b);
  if (!compute_order(error)) return false;
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].phis) {
      Inst& phi = insts_[ii];
      std::vector<uint32_t> kept;
      for (size_t k = 0; k + 1 < phi.ops.size(); k += 2) {
        if (in_walks.count(phi.ops[k + 1])) continue;
        kept.push_back(phi.ops[k]);
        kept.push_back(phi.ops[k + 1]);
      }
      phi.ops = kept;
    }
  }
  // A structure's root pointer read before its walk (the header's +48), tested only against 0:
  // a root not above 0 (an empty structure) skips the walk as a miss. The RayQuery misses on an
  // empty structure itself, so the test sees a root and the query runs.
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      const std::string* n = callee(in);
      uint64_t imm = 0;
      if (!live(in) || !n || *n != "am.rt.load" || in.ops.size() != 5 || !constant_int(resolve(in.ops[4]), imm)) continue;
      // +48: in the immediate, or put into the address (base | 48, base + 48; the base is 256-byte
      // aligned).
      if (imm != 48) {
        int64_t d = def(in.ops[1]);
        while (d >= 0 && insts_[static_cast<size_t>(d)].op == Op::Cast) d = def(insts_[static_cast<size_t>(d)].ops[0]);
        uint64_t c = 0;
        const Inst* a = d >= 0 ? &insts_[static_cast<size_t>(d)] : nullptr;
        if (imm != 0 || !a || a->op != Op::Bin || (static_cast<Bin>(a->code) != Bin::Or && static_cast<Bin>(a->code) != Bin::Add) ||
            !constant_int(resolve(a->ops[1]), c) || c != 48) {
          continue;
        }
      }
      bool tested = true;
      for (Block c : order_) {
        for (const auto* list : {&blocks_[c].phis, &blocks_[c].insts}) {
          for (uint32_t jj : *list) {
            const Inst& u = insts_[jj];
            if (!live(u) || jj == ii) continue;
            bool reads = false;
            for (size_t k = u.op == Op::Call ? 1 : 0; k < u.ops.size(); ++k) reads = reads || resolve(u.ops[k]) == in.result;
            if (!reads) continue;
            uint64_t z = 1;
            const bool zero = u.op == Op::Cmp && ((constant_int(resolve(u.ops[0]), z) && z == 0) || (constant_int(resolve(u.ops[1]), z) && z == 0));
            tested = tested && zero;
          }
        }
      }
      if (!tested) continue;
      forward_.resize(values_.size(), kNone);
      forward_[in.result] = u32(1);
    }
  }
  remove_dead();
  // A body reads nothing of the walk now but the getters.
  for (Block b : bodies) {
    if (std::find(order_.begin(), order_.end(), b) == order_.end()) {
      if (report) std::fprintf(stderr, "RT body block %u unreachable after the replacement\n", b);
      continue;
    }
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (!live(in)) continue;
        const size_t end = in.op == Op::Br ? 0 : in.op == Op::CondBr || in.op == Op::Switch ? 1 : in.ops.size();
        for (size_t k = in.op == Op::Call ? 1 : 0; k < end; k += in.op == Op::Phi ? 2 : 1) {
          if (in_walk_def(in.ops[k])) {
            error = "ray queries: an any-hit body reading %" + std::to_string(resolve(in.ops[k])) + " of the walk after the replacement (by %" +
                    std::to_string(in.result) + ", op " + std::to_string(static_cast<int>(in.op)) + ", block " + std::to_string(b) + ")";
            if (report) {
              // (Report: what keeps it, by readers on to an effect.)
              std::map<Value, std::pair<Value, Block>> by;
              std::vector<Value> q{in.result};
              by[in.result] = {kNone, b};
              while (!q.empty()) {
                const Value v = q.front();
                q.erase(q.begin());
                for (Block c : order_) {
                  for (const auto* ulist : {&blocks_[c].phis, &blocks_[c].insts}) {
                    for (uint32_t jj : *ulist) {
                      const Inst& u = insts_[jj];
                      if (!live(u)) continue;
                      bool reads = false;
                      for (size_t k2 = u.op == Op::Call ? 1 : 0; k2 < u.ops.size(); k2 += u.op == Op::Phi ? 2 : 1) reads = reads || resolve(u.ops[k2]) == v;
                      if (!reads) continue;
                      if (u.result == kNone || u.op == Op::CondBr) {
                        std::fprintf(stderr, "RT kept by op %d in block %u:", static_cast<int>(u.op), c);
                        for (Value w = v; w != kNone; w = by[w].first) std::fprintf(stderr, " %%%u(b%u)", w, by[w].second);
                        std::fprintf(stderr, "\n");
                        q.clear();
                        goto shown;
                      }
                      if (!by.count(u.result)) {
                        by[u.result] = {v, c};
                        q.push_back(u.result);
                      }
                    }
                  }
                }
              }
              std::fprintf(stderr, "RT kept by nothing found; reached");
              for (const auto& [w, f] : by) std::fprintf(stderr, " %%%u(b%u)", w, f.second);
              std::fprintf(stderr, "\n");
            shown:;
            }
            return false;
          }
        }
      }
    }
  }
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const std::string* n = callee(insts_[ii]);
      if (live(insts_[ii]) && n && n->starts_with("am.rt.")) {
        error = "ray queries: " + *n + " left after the walks (a structure read outside a walk: %" + std::to_string(insts_[ii].result) + ")";
        if (report) {
          // (Report: what reads it, three steps on.)
          std::function<void(Value, int)> show = [&](Value v, int depth) {
            for (Block c : order_) {
              for (const auto* list : {&blocks_[c].phis, &blocks_[c].insts}) {
                for (uint32_t jj : *list) {
                  const Inst& u = insts_[jj];
                  if (!live(u) || u.op == Op::Br || u.op == Op::Switch) continue;
                  const size_t end = u.op == Op::CondBr ? 1 : u.ops.size();
                  bool reads = false;
                  for (size_t k = u.op == Op::Call ? 1 : 0; k < end; k += u.op == Op::Phi ? 2 : 1) reads = reads || resolve(u.ops[k]) == v;
                  if (!reads) continue;
                  const std::string* un = callee(u);
                  std::fprintf(stderr, "  RT left: %*s%%%u op %d %s\n", 2 * (14 - depth), "", u.result, static_cast<int>(u.op), un ? un->c_str() : "");
                  if (depth > 0 && u.result != kNone) show(u.result, depth - 1);
                }
              }
            }
          };
          show(insts_[ii].result, 14);
        }
        return false;
      }
    }
  }
  return true;
}

}  // namespace am::shader::dxil

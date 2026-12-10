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
          work.push_back(in.ops[1]);
          work.push_back(in.ops[2]);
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
    const WalkFit fit = fit_walk(*this, walk, entry, pred, ray, limits, outputs, report);
    if (!fit.ok) {
      if (report) std::fprintf(stderr, "RT walk %u: %s\n", walks, fit.error.c_str());
      else {
        error = fit.error;
        return false;
      }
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
  error = "ray queries: " + std::to_string(walks) + " walks found, their replacement by RayQuery not made yet";
  return false;
}

}  // namespace am::shader::dxil

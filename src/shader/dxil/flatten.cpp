// Control flow the PC's compiler cannot structurize, rewritten into structured form (the PC form,
// after every other pass; docs/notes/flatten.md).
//
// The console's compiler emits control flow that needs no structure: 24ea80d5
// (CS_ScreenProbes_ActivateRays) is a decision tree of 10,922 blocks inside two loops, one block
// joined from 1,930 places. The lift carries it as it is; AMD's D3D12 compiler, which must
// structurize it, runs out of memory (E_OUTOFMEMORY after 550 s). A level of the program (a loop's
// body with its inner loops as single nodes, or the program outside every loop) whose most joined
// node has at least kJoinsToFlatten incoming edges is rewritten as one `if` per node, in an order
// every edge goes forward in:
//
//     n0 (the loop's header or the entry); next = where n0 went
//     if (next == 1) { n1; next = where n1 went }
//     ...
//     if (next == k) { nk; ... }
//     loop: next == continue ? back to n0 : to the exit next names
//
// Each lane follows one path, so it runs exactly the nodes it ran before, in the same order, and
// every node runs with the same lanes as before (a node's lanes are the lanes whose path reaches it).
// Before that, the values that cross blocks in such a level go through local variables: each phi
// of its blocks (and of its loops' exits) is stored by each predecessor and loaded at the block's
// start, each value used in another block stored where it is made and loaded where it is used
// (handles, which cannot be stored, are made again there). Values never live at once on the
// program's own paths share a variable (coloured as registers are), so the new form keeps what the
// program kept live. The PC's compiler turns the variables back into registers.
//
// Programs whose levels have smaller joins keep their form: AMD's compiler takes them (measured:
// docs/notes/flatten.md). AMERICAS_FLATTEN_JOINS=<n> sets the rule for a lab lift.

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "shader/dxil/dxil.h"

namespace am::shader::dxil {

namespace {
template <typename F>
void successors_of(const Inst& t, F&& f) {
  switch (t.op) {
    case Op::Br: f(t.ops[0]); break;
    case Op::CondBr: f(t.ops[1]); f(t.ops[2]); break;
    case Op::Switch:
      f(t.ops[1]);
      for (size_t k = 3; k < t.ops.size(); k += 2) f(t.ops[k]);
      break;
    default: break;
  }
}
}  // namespace

bool Module::flatten_unstructured(std::string& error) {
  uint32_t joins_to_flatten = kJoinsToFlatten;
  {
    char v[32] = {};
    const DWORD n = GetEnvironmentVariableA("AMERICAS_FLATTEN_JOINS", v, sizeof v);
    if (n && n < sizeof v) joins_to_flatten = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
  }
  if (!compute_order(error)) return false;
  forward_.resize(values_.size(), kNone);
  const auto live = [&](const Inst& in) { return in.result == kNone || resolve(in.result) == in.result; };
  const auto succs = [&](Block b) {
    std::vector<Block> s;
    successors_of(insts_[blocks_[b].insts.back()], [&](uint32_t x) { s.push_back(x); });
    return s;
  };

  // ---- Loops (natural loops of the back edges; the program is reducible, as DXIL requires) ----
  std::vector<uint32_t> pos(blocks_.size(), UINT32_MAX);
  for (size_t i = 0; i < order_.size(); ++i) pos[order_[i]] = static_cast<uint32_t>(i);
  const std::vector<Block> idom = idoms();
  const auto dominates = [&](Block a, Block b) {
    while (true) {
      if (a == b) return true;
      if (b == order_[0] || idom[b] == kNone || idom[b] == b) return false;
      b = idom[b];
    }
  };
  struct Loop {
    Block header;
    std::vector<Block> blocks;  // its body; then the blocks the rewrite adds to it
    int parent = -1;
    int depth = 0;
  };
  std::vector<Loop> loops;
  {
    std::unordered_map<Block, size_t> by_header;
    for (Block b : order_) {
      for (Block h : succs(b)) {
        if (pos[h] > pos[b]) continue;
        if (!dominates(h, b)) return true;  // irreducible: left as it is (DXIL refuses it anyway)
        auto [it, fresh] = by_header.try_emplace(h, loops.size());
        if (fresh) loops.push_back({h, {}, -1, 0});
        // The body: what reaches the latch without passing the header.
        Loop& l = loops[it->second];
        std::unordered_set<Block> in(l.blocks.begin(), l.blocks.end());
        if (in.insert(h).second) l.blocks.push_back(h);
        std::vector<Block> work{b};
        while (!work.empty()) {
          const Block x = work.back();
          work.pop_back();
          if (!in.insert(x).second) continue;
          l.blocks.push_back(x);
          for (Block p : blocks_[x].preds) work.push_back(p);
        }
      }
    }
  }
  std::vector<int> loop_of(blocks_.size(), -1);  // the innermost loop of each block
  {
    std::vector<size_t> by_size(loops.size());
    for (size_t i = 0; i < loops.size(); ++i) by_size[i] = i;
    std::stable_sort(by_size.begin(), by_size.end(), [&](size_t a, size_t b) { return loops[a].blocks.size() > loops[b].blocks.size(); });
    for (size_t li : by_size) {
      Loop& l = loops[li];
      l.parent = loop_of[l.header];
      l.depth = l.parent < 0 ? 1 : loops[l.parent].depth + 1;
      for (Block b : l.blocks) loop_of[b] = static_cast<int>(li);
    }
  }
  // Level L's node of block b: b itself where L is its innermost loop, else L's child loop holding b
  // (as -2 - child). -1: b is not in L.
  const auto node_of = [&](int level, Block b) -> int {
    int l = loop_of[b];
    if (l == level) return static_cast<int>(b);
    while (l >= 0 && loops[l].parent != level) l = loops[l].parent;
    return l < 0 ? -1 : -2 - l;
  };
  const auto in_level = [&](int level, Block b) {
    for (int l = loop_of[b]; l >= 0; l = loops[l].parent) {
      if (l == level) return true;
    }
    return level < 0;
  };

  // ---- Which levels: those with a node joined from at least joins_to_flatten edges ----
  std::vector<int> flat;  // levels to rewrite (-1: the top)
  for (int level = -1; level < static_cast<int>(loops.size()); ++level) {
    std::unordered_map<int, uint32_t> joins;
    uint32_t most = 0;
    for (Block b : order_) {
      if (!in_level(level, b)) continue;
      const int from = node_of(level, b);
      for (Block t : succs(b)) {
        if (!in_level(level, t) || (level >= 0 && t == loops[level].header)) continue;
        const int to = node_of(level, t);
        if (to == from) continue;
        most = std::max(most, ++joins[to]);
      }
    }
    if (most >= joins_to_flatten) flat.push_back(level);
  }
  if (flat.empty()) return true;

  // Blocks whose phis and crossing values go through variables: every flattened level's, and the
  // blocks its loops exit to.
  std::vector<uint8_t> phi_block(blocks_.size(), 0);
  for (int level : flat) {
    for (Block b : order_) {
      if (!in_level(level, b)) continue;
      phi_block[b] = 1;
      if (level >= 0) {
        for (Block t : succs(b)) {
          if (!in_level(level, t)) phi_block[t] = 1;
        }
      }
    }
  }

  // ---- Instructions placed at a block's start or before its end ----
  const Block scratch = block();
  loop_of.push_back(-1);
  std::vector<std::vector<uint32_t>> head(blocks_.size()), tail(blocks_.size());
  const auto made_at = [&](std::vector<std::vector<uint32_t>>& where, Block b) {
    // What was just emitted into the scratch block, moved to b's list.
    if (where.size() <= b) where.resize(b + 1);
    for (uint32_t ii : blocks_[scratch].insts) where[b].push_back(ii);
    blocks_[scratch].insts.clear();
  };
  const auto splice = [&]() {
    for (Block b = 0; b < head.size() && b < blocks_.size(); ++b) {
      auto& list = blocks_[b].insts;
      if (!head[b].empty()) {
        // After the entry's allocas (which all uses follow).
        size_t at = 0;
        while (b == 0 && at < list.size() && insts_[list[at]].op == Op::Alloca) ++at;
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(at), head[b].begin(), head[b].end());
        head[b].clear();
      }
    }
    for (Block b = 0; b < tail.size() && b < blocks_.size(); ++b) {
      auto& list = blocks_[b].insts;
      if (!tail[b].empty()) {
        list.insert(list.end() - 1, tail[b].begin(), tail[b].end());
        tail[b].clear();
      }
    }
  };
  // Variables: i1 kept as i32 (as DXC keeps bools in memory).
  const auto storable = [&](Type t) {
    const TypeKind k = types_[t].kind;
    return k == TypeKind::Int || k == TypeKind::Half || k == TypeKind::Float || k == TypeKind::Double;
  };
  const auto slot = [&](Type t) { return alloca_(t == i1_ ? i32_ : t, t == i64_ || t == f64_ ? 8 : 4); };
  const auto put = [&](Value s, Value v) {  // emitted into the scratch block
    if (type_of(v) == i1_) v = cast(Cast::ZExt, v, i32_);
    store(s, v, type_of(v) == i64_ || type_of(v) == f64_ ? 8 : 4);
  };
  const auto get = [&](Value s, Type t) {
    if (t == i1_) return cmp(Pred::INe, load(i32_, s, 4), u32(0));
    return load(t, s, t == i64_ || t == f64_ ? 8 : 4);
  };
  cur_ = scratch;

  // ---- 1. Values that cross blocks there: through variables, one per colour ----
  // The rewrite keeps each lane's order of blocks (a lane runs only the blocks it ran before), so one
  // variable can carry values that are never live at once on the program's own paths. They are
  // coloured on the program as it is, as registers are: liveness by block (a variable is read at a
  // block's start and written before its end), colours in dominance order. What the new form keeps
  // across its nodes is then what the program kept live, not every crossing value at once (one
  // variable per value: 256 VGPRs and 113,840 bytes of scratch a thread on RDNA4, 24ea80d5).
  // Crossing: each phi of those blocks as its incoming value (written by each predecessor, read at
  // the block's start, where it becomes the phi) and each value made in one of them that another
  // block reads, a phi's result too (written at its block's end, read at the start of each reader;
  // a phi's operand is read by its predecessor). Handles are made again where they are used (step 4).
  {
    std::vector<Block> def_of(insts_.size(), kNone);
    for (Block b : order_) {
      for (uint32_t ii : blocks_[b].phis) def_of[ii] = b;
      for (uint32_t ii : blocks_[b].insts) def_of[ii] = b;
    }
    const auto def_block = [&](Value v) -> Block {
      if (v >= values_.size() || values_[v].kind != ValueKind::Inst) return kNone;
      const uint64_t ii = values_[v].bits;
      return ii < def_of.size() ? def_of[ii] : kNone;
    };
    // The operands an instruction reads as values (not its blocks, cases or callee).
    const auto operand_range = [&](const Inst& in, size_t& first, size_t& n) {
      first = in.op == Op::Call ? 1 : 0;
      n = in.ops.size();
      if (in.op == Op::Br) n = 0;
      if (in.op == Op::CondBr || in.op == Op::Switch || in.op == Op::Extract) n = 1;
      if (in.op == Op::Insert) n = 2;
    };
    // Two kinds: a value (an instruction's or a phi's result) read in another block, and a phi's
    // incoming value, as each predecessor leaves it. They are kept apart: where a predecessor also
    // goes elsewhere and that path still reads the phi (a loop's exit reading its header's phi), the
    // predecessor's store of the next value must not be the one the exit reads (the lost copy).
    std::unordered_map<Value, uint32_t> id;        // the values
    std::unordered_map<Value, uint32_t> incoming;  // the phis' incoming values, by phi
    std::vector<Value> crossing;
    std::vector<uint8_t> is_in;  // a phi's incoming value
    std::vector<Block> home;     // the value's block; the phi's block
    std::vector<std::vector<uint32_t>> reads(blocks_.size()), writes(blocks_.size());
    const auto add = [&](Value v, bool in, Block b) {
      crossing.push_back(v);
      is_in.push_back(in ? 1 : 0);
      home.push_back(b);
      return static_cast<uint32_t>(crossing.size() - 1);
    };
    // A value read in block u: crossing when made in one of those blocks, other than u.
    const auto read_in = [&](Value v, Block u) {
      const Block d = def_block(v);
      if (d == kNone || d == u || !phi_block[d] || !storable(values_[v].type)) return;
      const auto it = id.find(v);
      const uint32_t x = it != id.end() ? it->second : id.emplace(v, add(v, false, d)).first->second;
      reads[u].push_back(x);
      writes[d].push_back(x);
    };
    for (Block b : order_) {
      if (!phi_block[b]) continue;
      for (uint32_t pi : blocks_[b].phis) {
        const Inst& p = insts_[pi];
        if (!live(p)) continue;
        if (!storable(values_[p.result].type)) {
          error = "flatten: a phi of a type no variable holds";
          return false;
        }
        const uint32_t x = add(p.result, true, b);
        incoming.emplace(p.result, x);
        reads[b].push_back(x);
        for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
          if (pos[p.ops[k + 1]] != UINT32_MAX) writes[p.ops[k + 1]].push_back(x);
        }
      }
    }
    for (Block u : order_) {
      for (uint32_t pi : blocks_[u].phis) {
        const Inst& p = insts_[pi];
        if (!live(p)) continue;
        for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
          if (pos[p.ops[k + 1]] != UINT32_MAX) read_in(resolve(p.ops[k]), p.ops[k + 1]);
        }
      }
      for (uint32_t ii : blocks_[u].insts) {
        const Inst& in = insts_[ii];
        if (in.op == Op::Read || in.op == Op::Write || !live(in)) continue;
        size_t first = 0, n = 0;
        operand_range(in, first, n);
        for (size_t k = first; k < n; ++k) read_in(resolve(in.ops[k]), u);
      }
    }
    for (auto* lists : {&reads, &writes}) {
      for (auto& l : *lists) {
        std::sort(l.begin(), l.end());
        l.erase(std::unique(l.begin(), l.end()), l.end());
      }
    }
    const size_t nx = crossing.size(), words = (nx + 63) / 64;
    // ---- liveness of the variables, by block ----
    std::vector<std::vector<uint64_t>> live_in(blocks_.size()), live_out(blocks_.size());
    for (Block b : order_) {
      live_in[b].assign(words, 0);
      live_out[b].assign(words, 0);
    }
    std::vector<uint64_t> kill(words), gen(words);
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t i = order_.size(); i-- > 0;) {
        const Block b = order_[i];
        std::vector<uint64_t> out(words, 0);
        for (Block t : succs(b)) {
          if (pos[t] == UINT32_MAX) continue;
          for (size_t w = 0; w < words; ++w) out[w] |= live_in[t][w];
        }
        std::fill(kill.begin(), kill.end(), 0);
        std::fill(gen.begin(), gen.end(), 0);
        for (uint32_t x : writes[b]) kill[x >> 6] |= uint64_t{1} << (x & 63);
        for (uint32_t x : reads[b]) gen[x >> 6] |= uint64_t{1} << (x & 63);
        bool diff = out != live_out[b];
        for (size_t w = 0; w < words; ++w) {
          const uint64_t in_w = gen[w] | (out[w] & ~kill[w]);
          if (in_w != live_in[b][w]) {
            live_in[b][w] = in_w;
            diff = true;
          }
        }
        if (diff) {
          live_out[b] = std::move(out);
          changed = true;
        }
      }
    }
    // ---- colours: a palette per stored type, lowest free colour in dominance order ----
    const auto stored_type = [&](uint32_t x) {
      const Type t = values_[crossing[x]].type;
      return t == i1_ ? i32_ : t;
    };
    std::vector<uint32_t> colour(nx, UINT32_MAX);
    std::unordered_map<Type, uint32_t> colours;  // palette -> colours used
    std::vector<uint32_t> taken;  // stamp per colour of the current palette
    uint32_t stamp = 0;
    const auto mark_set = [&](const std::vector<uint64_t>& set, Type t) {
      for (size_t w = 0; w < words; ++w) {
        for (uint64_t bits = set[w]; bits; bits &= bits - 1) {
          const uint32_t y = static_cast<uint32_t>(w * 64 + static_cast<unsigned>(std::countr_zero(bits)));
          if (colour[y] == UINT32_MAX || stored_type(y) != t) continue;
          if (taken.size() <= colour[y]) taken.resize(colour[y] + 1, 0);
          taken[colour[y]] = stamp;
        }
      }
    };
    std::vector<std::vector<uint32_t>> defined_at(blocks_.size());
    for (uint32_t x = 0; x < nx; ++x) defined_at[home[x]].push_back(x);
    for (Block b : order_) {
      // (The phis' incoming values first, then the values in their order.)
      std::stable_sort(defined_at[b].begin(), defined_at[b].end(), [&](uint32_t a, uint32_t c) { return is_in[a] > is_in[c]; });
      for (uint32_t x : defined_at[b]) {
        const Type t = stored_type(x);
        ++stamp;
        if (is_in[x]) {
          mark_set(live_in[b], t);
          for (Block p : blocks_[b].preds) {
            if (pos[p] != UINT32_MAX) mark_set(live_out[p], t);
          }
        } else {
          mark_set(live_out[b], t);
        }
        uint32_t c = 0;
        while (c < taken.size() && taken[c] == stamp) ++c;
        colour[x] = c;
        uint32_t& used = colours[t];
        used = std::max(used, c + 1);
      }
    }
    // Check every block's sets; a clash (where dominance order did not see it) takes a new colour.
    for (bool clash = true; clash;) {
      clash = false;
      std::unordered_map<uint64_t, uint32_t> seen;
      for (Block b : order_) {
        for (const auto* set : {&live_in[b], &live_out[b]}) {
          seen.clear();
          for (size_t w = 0; w < words; ++w) {
            for (uint64_t bits = (*set)[w]; bits; bits &= bits - 1) {
              const uint32_t y = static_cast<uint32_t>(w * 64 + static_cast<unsigned>(std::countr_zero(bits)));
              const uint64_t key = (uint64_t{stored_type(y)} << 32) | colour[y];
              if (seen.emplace(key, y).second) continue;
              colour[y] = colours[stored_type(y)]++;
              clash = true;
            }
          }
        }
      }
    }
    // ---- the rewrite: a load at each reader's start, a store before each writer's end ----
    std::unordered_map<uint64_t, uint32_t> var;  // (palette, colour) -> variable
    const auto var_of = [&](uint32_t x) {
      const uint64_t key = (uint64_t{stored_type(x)} << 32) | colour[x];
      auto [it, fresh] = var.try_emplace(key, 0);
      if (fresh) it->second = slot(stored_type(x));
      return it->second;
    };
    std::vector<std::unordered_map<uint32_t, Value>> local(blocks_.size());
    for (Block b : order_) {
      for (uint32_t x : reads[b]) {
        cur_ = scratch;
        local[b][x] = get(var_of(x), values_[crossing[x]].type);
        made_at(head, b);
      }
    }
    const auto in_block = [&](Value v, Block u) -> Value {
      const auto it = id.find(v);
      if (it == id.end()) return v;
      const uint32_t x = it->second;
      if (home[x] == u) return v;  // made here: itself (a phi: its incoming value, loaded at the start)
      const auto l = local[u].find(x);
      return l == local[u].end() ? v : l->second;
    };
    for (Block u : order_) {
      for (uint32_t pi : blocks_[u].phis) {
        Inst& p = insts_[pi];
        if (!live(p) || phi_block[u]) continue;
        for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
          if (pos[p.ops[k + 1]] != UINT32_MAX) p.ops[k] = in_block(resolve(p.ops[k]), p.ops[k + 1]);
        }
      }
      for (uint32_t ii : blocks_[u].insts) {
        Inst& in = insts_[ii];
        if (in.op == Op::Read || in.op == Op::Write || !live(in)) continue;
        size_t first = 0, n = 0;
        operand_range(in, first, n);
        for (size_t k = first; k < n; ++k) in.ops[k] = in_block(resolve(in.ops[k]), u);
      }
    }
    for (Block b : order_) {
      for (uint32_t x : writes[b]) {
        Value v = crossing[x];
        if (is_in[x]) {  // the phi's operand for this predecessor
          const Inst& p = insts_[values_[v].bits];
          v = kNone;
          for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
            if (p.ops[k + 1] == b) {
              v = in_block(resolve(p.ops[k]), b);
              break;
            }
          }
          if (v == kNone) continue;
        } else if (const auto in = incoming.find(v); in != incoming.end()) {
          v = local[b].at(in->second);  // a phi read elsewhere: its incoming value, loaded at the start
        }
        cur_ = scratch;
        put(var_of(x), v);
        made_at(tail, b);
      }
    }
    forward_.resize(values_.size(), kNone);
    for (Block b : order_) {
      if (!phi_block[b]) continue;
      for (uint32_t pi : blocks_[b].phis) {
        const Inst& p = insts_[pi];
        if (!live(p)) continue;
        const auto l = local[b].find(incoming.at(p.result));
        if (l != local[b].end()) forward_[p.result] = l->second;
      }
      blocks_[b].phis.clear();
    }
    size_t vars = 0;
    for (const auto& [t, n] : colours) vars += n;
    std::fprintf(stderr, "flatten: %zu values cross blocks, in %zu variables\n", nx, vars);
  }
  splice();

  // ---- 3. Each level as one if per node, innermost first ----
  std::stable_sort(flat.begin(), flat.end(), [&](int a, int b) { return (a < 0 ? 0 : loops[a].depth) > (b < 0 ? 0 : loops[b].depth); });
  std::vector<double> key(blocks_.size(), 1e300);
  for (size_t i = 0; i < order_.size(); ++i) key[order_[i]] = static_cast<double>(i);
  const auto add_block = [&](int owner) {
    const Block b = block();
    loop_of.push_back(owner);
    key.push_back(1e300);
    for (int l = owner; l >= 0; l = loops[l].parent) loops[l].blocks.push_back(b);
    return b;
  };
  for (int level : flat) {
    // The level's nodes, in an order every edge goes forward in (original reverse postorder).
    std::vector<int> nodes;
    std::unordered_map<int, uint32_t> index;
    std::vector<Block> all;
    for (Block b = 0; b < blocks_.size(); ++b) {
      // Reachable blocks of the program and the blocks the rewrite added.
      if (b != scratch && in_level(level, b) && (b >= pos.size() || pos[b] != UINT32_MAX)) all.push_back(b);
    }
    std::vector<std::pair<double, int>> keyed;
    for (Block b : all) {
      const int n = node_of(level, b);
      if (n >= 0) keyed.push_back({key[b], n});
      else if (loops[-2 - n].header == b) keyed.push_back({key[b], n});
    }
    std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& kn : keyed) {
      index.emplace(kn.second, static_cast<uint32_t>(nodes.size()));
      nodes.push_back(kn.second);
    }
    if (nodes.empty()) continue;
    const Block entry = level >= 0 ? loops[level].header : 0;
    if (nodes[0] != static_cast<int>(entry)) {
      error = "flatten: a level whose first node is not its entry";
      return false;
    }
    const uint32_t k = static_cast<uint32_t>(nodes.size());
    // Targets beyond the nodes: continue (a loop), the exits, the end (a lane's return).
    const uint32_t kContinue = k;
    std::vector<Block> exits;
    std::unordered_map<Block, uint32_t> exit_index;
    Block ret_block = kNone;
    const auto target = [&](Block t) -> uint32_t {
      if (level >= 0 && t == loops[level].header) return kContinue;
      if (in_level(level, t)) {
        const int n = node_of(level, t);
        const auto it = index.find(n);
        if (it == index.end() || (n < 0 && loops[-2 - n].header != t)) return UINT32_MAX;
        return it->second;
      }
      auto [it, fresh] = exit_index.try_emplace(t, k + 1 + static_cast<uint32_t>(exits.size()));
      if (fresh) exits.push_back(t);
      return it->second;
    };
    const auto end_target = [&]() -> uint32_t {
      if (level < 0) return k;  // the top's tail returns
      if (ret_block == kNone) {
        ret_block = add_block(loops[level].parent);
        cur_ = ret_block;
        ret();
      }
      return target(ret_block);
    };
    const Value next = slot(i32_);
    // Each node inside the region of the node that dominates it (the level's dominator tree), its
    // children in node order: `n; if (next == c1) { c1 ... }; if (next == c2) { ... }`. A lane tests
    // only the children of the nodes it runs and of their dominators, and a value reaches its uses
    // as in the program (its uses are in nodes it dominates: inside its node's region), so only the
    // joins' phis go through variables. (A flat chain of one test per node made every lane pass
    // all ~5,400 tests and every value live at once: 24ea80d5, 1.2 s a dispatch.)
    std::vector<std::vector<uint32_t>> node_preds(k);
    {
      for (uint32_t i = 0; i < k; ++i) {
        std::vector<Block> from;
        if (nodes[i] >= 0) {
          from.push_back(static_cast<Block>(nodes[i]));
        } else {
          from = loops[-2 - nodes[i]].blocks;
        }
        const std::unordered_set<Block> mine(from.begin(), from.end());
        std::unordered_set<uint32_t> to;
        for (Block x : from) {
          if (!terminated(x)) continue;
          for (Block t : succs(x)) {
            if (nodes[i] < 0 && mine.count(t)) continue;
            const uint32_t r = target(t);
            if (r < k && r != i) to.insert(r);
          }
        }
        for (uint32_t r : to) node_preds[r].push_back(i);
      }
    }
    std::vector<uint32_t> parent(k, UINT32_MAX);
    parent[0] = 0;
    for (uint32_t i = 1; i < k; ++i) {
      uint32_t d = UINT32_MAX;
      for (uint32_t p : node_preds[i]) {
        if (p >= i || parent[p] == UINT32_MAX) continue;  // (edges go forward in node order)
        if (d == UINT32_MAX) {
          d = p;
          continue;
        }
        uint32_t x = p, y = d;
        while (x != y) {
          while (x > y) x = parent[x];
          while (y > x) y = parent[y];
        }
        d = x;
      }
      parent[i] = d == UINT32_MAX ? 0 : d;
    }
    std::vector<std::vector<uint32_t>> children(k);
    for (uint32_t i = 1; i < k; ++i) children[parent[i]].push_back(i);
    const Block last = add_block(level);
    std::vector<Block> test(k, kNone), cont(k, kNone), after(k, kNone);
    for (uint32_t i = 1; i < k; ++i) test[i] = add_block(level);
    cont[0] = last;
    for (uint32_t i = 0; i < k; ++i) {
      const auto& ch = children[i];
      for (size_t j = 0; j < ch.size(); ++j) cont[ch[j]] = j + 1 < ch.size() ? test[ch[j + 1]] : cont[i];
      after[i] = ch.empty() ? cont[i] : test[ch[0]];
    }
    const auto entry_of = [&](uint32_t i) { return nodes[i] >= 0 ? static_cast<Block>(nodes[i]) : loops[-2 - nodes[i]].header; };
    for (uint32_t i = 1; i < k; ++i) {
      cur_ = test[i];
      cond_br(cmp(Pred::IEq, load(i32_, next, 4), u32(i)), entry_of(i), cont[i]);
    }
    bool bad = false;
    for (uint32_t i = 0; i < k; ++i) {
      const int n = nodes[i];
      const Block to_after = after[i];
      if (n >= 0) {
        const Block b = static_cast<Block>(n);
        const Inst t = insts_[blocks_[b].insts.back()];
        blocks_[b].insts.pop_back();
        cur_ = b;
        Value to = kNone;
        const auto idx = [&](Block x) {
          const uint32_t r = target(x);
          if (r == UINT32_MAX) bad = true;
          return u32(r);
        };
        switch (t.op) {
          case Op::Br: to = idx(t.ops[0]); break;
          case Op::CondBr: to = t.ops[1] == t.ops[2] ? idx(t.ops[1]) : select(resolve(t.ops[0]), idx(t.ops[1]), idx(t.ops[2])); break;
          case Op::Switch: {
            to = idx(t.ops[1]);
            for (size_t c = 2; c + 1 < t.ops.size(); c += 2) to = select(cmp(Pred::IEq, resolve(t.ops[0]), t.ops[c]), idx(t.ops[c + 1]), to);
            break;
          }
          default: to = u32(end_target()); break;  // ret, unreachable
        }
        store(next, to, 4);
        br(to_after);
      } else {
        // An inner loop: its edges out go through one block that sets `next`.
        const int l = -2 - n;
        const std::unordered_set<Block> mine(loops[l].blocks.begin(), loops[l].blocks.end());
        const Block out = add_block(level);
        cur_ = out;
        br(to_after);
        const std::vector<Block> members = loops[l].blocks;
        for (Block s : members) {
          if (!terminated(s)) continue;
          Inst& t = insts_[blocks_[s].insts.back()];
          if (t.op == Op::Ret || t.op == Op::Unreachable) {
            blocks_[s].insts.pop_back();
            cur_ = s;
            store(next, u32(end_target()), 4);
            br(out);
            continue;
          }
          std::unordered_map<Block, Block> stub;
          const size_t first = t.op == Op::Br ? 0 : 1;
          for (size_t c = first; c < insts_[blocks_[s].insts.back()].ops.size(); ++c) {
            Inst& tt = insts_[blocks_[s].insts.back()];
            if (tt.op == Op::Switch && c >= 2 && (c & 1) == 0) continue;  // a case value
            if (tt.op == Op::CondBr && c == 0) continue;
            const Block x = tt.ops[c];
            if (mine.count(x)) continue;
            auto [it, fresh] = stub.try_emplace(x, kNone);
            if (fresh) {
              const uint32_t r = target(x);
              if (r == UINT32_MAX) bad = true;
              it->second = add_block(level);
              cur_ = it->second;
              store(next, u32(r), 4);
              br(out);
            }
            insts_[blocks_[s].insts.back()].ops[c] = it->second;
          }
        }
      }
    }
    if (bad) {
      error = "flatten: an edge into the middle of an inner loop";
      return false;
    }
    cur_ = last;
    if (level < 0) {
      ret();
    } else {
      const Value v = load(i32_, next, 4);
      std::vector<Block> chain;
      for (size_t j = 0; j + 1 < exits.size(); ++j) chain.push_back(add_block(level));
      const Block first_exit = exits.empty() ? loops[level].header : chain.empty() ? exits[0] : chain[0];
      if (exits.empty()) br(loops[level].header);
      else cond_br(cmp(Pred::IEq, v, u32(kContinue)), loops[level].header, first_exit);
      for (size_t j = 0; j < chain.size(); ++j) {
        cur_ = chain[j];
        cond_br(cmp(Pred::IEq, v, u32(k + 1 + static_cast<uint32_t>(j))), exits[j], j + 1 < chain.size() ? chain[j + 1] : exits[j + 1]);
      }
    }
    std::fprintf(stderr, "flatten: level %d (%zu blocks) as %u nodes\n", level, level >= 0 ? loops[level].blocks.size() : order_.size(), k);
  }
  // ---- 4. Values whose uses the new form no longer lets them reach (not dominated) ----
  if (!compute_order(error)) return false;
  const std::vector<Block> idom2 = idoms();
  std::vector<uint32_t> pre(blocks_.size(), 0), post(blocks_.size(), 0);
  {
    std::vector<std::vector<Block>> kids(blocks_.size());
    for (Block b : order_) {
      if (b != order_[0] && idom2[b] != kNone) kids[idom2[b]].push_back(b);
    }
    uint32_t clock = 0;
    std::vector<std::pair<Block, size_t>> st{{order_[0], 0}};
    pre[order_[0]] = ++clock;
    while (!st.empty()) {
      auto& [b, n] = st.back();
      if (n < kids[b].size()) {
        const Block c = kids[b][n++];
        pre[c] = ++clock;
        st.push_back({c, 0});
      } else {
        post[b] = ++clock;
        st.pop_back();
      }
    }
  }
  const auto reaches = [&](Block d, Block u) { return pre[d] && pre[u] && pre[d] <= pre[u] && post[u] <= post[d]; };
  std::vector<Block> def_block(insts_.size(), kNone);  // (blocks the rewrite made: their instructions too)
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].phis) def_block[ii] = b;
    for (uint32_t ii : blocks_[b].insts) def_block[ii] = b;
  }
  const auto defined_in = [&](Value v) -> Block {
    if (v >= values_.size() || values_[v].kind != ValueKind::Inst) return kNone;
    const uint64_t ii = values_[v].bits;
    return ii < def_block.size() ? def_block[ii] : kNone;
  };
  std::unordered_map<Value, Value> var_of;  // value -> its variable
  std::unordered_map<uint64_t, Value> here;  // (block, value) -> the value in that block
  bool failed = false;
  // The value `v` (made in a flattened block) as block `u` reads it.
  std::function<Value(Value, Block)> in_block = [&](Value v, Block u) -> Value {
    const Block d = defined_in(v);
    if (d == kNone || d == u || reaches(d, u)) return v;
    const uint64_t key = (uint64_t{u} << 32) | v;
    if (const auto it = here.find(key); it != here.end()) return it->second;
    const Type t = values_[v].type;
    Value r = kNone;
    if (storable(t)) {
      auto [it, fresh] = var_of.try_emplace(v, kNone);
      if (fresh) {
        it->second = slot(t);
        cur_ = scratch;
        put(it->second, v);
        made_at(tail, d);
      }
      cur_ = scratch;
      r = get(it->second, t);
      made_at(head, u);
    } else {
      // Made again in u: only what reads no memory (handles).
      const Inst& def = insts_[values_[v].bits];
      const bool pure = def.op == Op::Call ? functions_[values_[def.ops[0]].bits].attr == Attr::ReadNone
                                           : def.op == Op::Extract || def.op == Op::Insert || def.op == Op::Cast;
      if (!pure) {
        failed = true;
        return v;
      }
      Inst copy = def;
      for (size_t k = def.op == Op::Call ? 1 : 0; k < copy.ops.size(); ++k) {
        if ((def.op == Op::Extract && k > 0) || (def.op == Op::Insert && k > 1)) break;
        copy.ops[k] = in_block(resolve(copy.ops[k]), u);
      }
      const uint32_t ci = add_inst(copy);
      r = add_value(ValueKind::Inst, t, ci);
      insts_[ci].result = r;
      if (head.size() <= u) head.resize(u + 1);
      head[u].push_back(ci);
    }
    here[key] = r;
    return r;
  };
  for (Block u : order_) {
    for (const auto* list : {&blocks_[u].phis, &blocks_[u].insts}) {
      for (uint32_t ii : *list) {
        // (in_block adds instructions: insts_ is indexed again after each.)
        const Op op = insts_[ii].op;
        if (op == Op::Read || op == Op::Write || !live(insts_[ii])) continue;
        if (op == Op::Phi) {
          for (size_t k = 0; k + 1 < insts_[ii].ops.size(); k += 2) {
            const Value v = resolve(insts_[ii].ops[k]);
            const Block d = defined_in(v), from = insts_[ii].ops[k + 1];
            if (d != kNone && d != from && !reaches(d, from)) {
              // Loaded in the predecessor (before its end).
              const Value r = in_block(v, from);
              insts_[ii].ops[k] = r;
            }
          }
          continue;
        }
        size_t n = insts_[ii].ops.size();
        if (op == Op::Br) n = 0;
        if (op == Op::CondBr || op == Op::Switch) n = 1;
        if (op == Op::Extract) n = 1;
        if (op == Op::Insert) n = 2;
        for (size_t k = op == Op::Call ? 1 : 0; k < n; ++k) {
          const Value v = resolve(insts_[ii].ops[k]);
          const Block d = defined_in(v);
          if (d == kNone || d == u || reaches(d, u)) continue;
          const Value r = in_block(v, u);
          insts_[ii].ops[k] = r;
        }
      }
    }
  }
  if (failed) {
    error = "flatten: a value crossing blocks that no variable holds and that reads memory";
    return false;
  }
  splice();

  cur_ = scratch;
  unreachable();  // the scratch block, unreachable: compute_order leaves it out
  if (!compute_order(error)) return false;
  layout_.clear();
  return true;
}

}  // namespace am::shader::dxil

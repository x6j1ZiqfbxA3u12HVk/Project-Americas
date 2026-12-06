// The decompile: console programs back to DXIL (lift.h, docs/notes/decompile.md).

#include "shader/lift.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <string_view>
#include <unordered_set>

#include "shader/rdna2.h"

namespace am::shader {
namespace {

namespace rd = rdna2;
using dxil::kNone;
using dxil::Value;
using rd::Field;

// What a scalar register holds.
enum class SKind : uint8_t {
  Unknown,    // nothing the lifter models (yet)
  Value,      // a uniform 32-bit value (v: i32)
  Mask,       // a lane mask's low half (v: the lane's bit, i1); MaskHi: its high half (wave64)
  MaskHi,
  TableLo,    // a root table's address (a: the root parameter); TableHi: its high half
  TableHi,
  Desc,       // dword b of the descriptor of used resource a
  RootLo,     // a 64-bit root descriptor's address (a: the root parameter); RootHi: its high half
  RootHi,
  RootConst,  // dword b of root parameter a's 32-bit constants
  Heap,       // a directly indexed heap's address (a: 5 resources, 6 samplers)
};

struct S {
  SKind kind = SKind::Unknown;
  Value v = kNone;
  uint32_t a = 0, b = 0;
};

constexpr uint32_t kVcc = 106, kNull = 125, kExecLo = 126, kExecHi = 127, kLiteral = 255;

// HWREG ids (s_setreg / s_getreg).
constexpr uint32_t kHwRegFlatScratchLo = 20, kHwRegFlatScratchHi = 21;

// The Xbox front end's intrinsics the lifter writes in the console form: name and opcode (its
// first argument), as the GDK's dxc emits them.
struct XboxOp {
  const char* name;
  uint32_t opcode;
};
constexpr XboxOp kMed3F32{"xbox.Med3_F32", 10};

// PSV0's resource types by the console's classes (0 SRV, 1 sampler, 2 CBV, 3 UAV).
bool same_class(uint32_t psv_type, uint8_t console_kind) {
  switch (console_kind) {
    case 0: return psv_type >= 3 && psv_type <= 5;
    case 1: return psv_type == 1;
    case 2: return psv_type == 2;
    case 3: return psv_type >= 6 && psv_type <= 9;
    default: return false;
  }
}

// The PSV0 resource a used resource is (same class, its register in the range); nullptr if none
// or several (registers of one class in two spaces).
const LiftResource* psv_for(const LiftInfo& info, uint8_t console_kind, uint32_t reg) {
  const LiftResource* found = nullptr;
  for (const LiftResource& r : info.resources) {
    if (same_class(r.type, console_kind) && reg >= r.lo && reg <= r.hi) {
      if (found) return nullptr;
      found = &r;
    }
  }
  return found;
}

uint32_t count_of(std::string_view name) {
  return name.ends_with("x16") ? 16 : name.ends_with("x8") ? 8 : name.ends_with("x4") || name.ends_with("xyzw") ? 4
       : name.ends_with("x3") || name.ends_with("xyz")    ? 3
       : name.ends_with("x2") || name.ends_with("xy")     ? 2
                                                          : 1;
}

struct Lifter {
  const NativeProgram& p;
  std::span<const uint32_t> code;
  const LiftInfo& info;
  const LiftForm form;
  dxil::Module& m;
  std::string& error;

  std::array<S, 128> s{};
  std::array<Value, 256> v{};
  bool wave64 = true;
  Value scc = kNone;  // the scalar condition (i1), where an instruction set it as the lifter models
  // Per PSV0 resource: its declaration in the module and its handle (made at the entry).
  std::vector<uint32_t> decl;
  std::vector<Value> handle;
  std::vector<Value> shared;  // its one annotateHandle, where DXC writes one for all uses (use())
  std::vector<dxil::Block> shared_at;  // the block it is in
  // Constant buffer rows read since the last write (the block each is in, the row).
  std::map<std::pair<Value, Value>, std::pair<dxil::Block, Value>> rows;
  // Per VGPR: last set by a v_mov from an immediate. Stores of such registers only were single
  // dword stores in the source, merged by the console compiler (it puts the constants of one
  // store of several dwords in scalar registers first).
  std::array<bool, 256> v_imm{};
  // Scalar registers spilled to a lane of a vector register (lane_spill), by vgpr * 64 + lane.
  std::map<uint32_t, S> spills;
  // Values the same in every lane (scalar registers, constants, and what is made only of them).
  std::unordered_set<Value> uniform_values;
  bool last_uniform = false;  // the operands vop_sources read last were all uniform
  // x << c by its result (to read a register offset back as the index it was made from).
  std::map<Value, std::pair<Value, uint32_t>> shifted;

  Lifter(const NativeProgram& prog, std::span<const uint32_t> c, const LiftInfo& i, LiftForm f, dxil::Module& mod, std::string& e)
      : p(prog), code(c), info(i), form(f), m(mod), error(e) {
    v.fill(kNone);
  }

  bool fail(std::string what) {
    if (error.empty()) error = std::move(what);
    return false;
  }

  // ---- values ----

  Value f32(Value i) { return m.bitcast(i, m.f32()); }
  Value i32(Value f) { return m.bitcast(f, m.i32()); }
  bool uniform(Value x) const { return m.is_constant(x) || uniform_values.count(x) != 0; }
  Value mark(Value x, bool is_uniform) {
    if (is_uniform) uniform_values.insert(x);
    return x;
  }
  bool constant(Value x, uint32_t& c) const {
    uint64_t w = 0;
    if (!m.constant_int(x, w)) return false;
    c = static_cast<uint32_t>(w);
    return true;
  }

  // A shift as HLSL writes it: a constant amount as it is, a variable one masked to 0-31.
  Value shift(dxil::Bin op, Value a, Value b) {
    uint32_t c = 0;
    if (constant(b, c)) {
      const Value r = m.bin(op, a, m.u32(c & 31));
      if (op == dxil::Bin::Shl) shifted[r] = {a, c & 31};
      return r;
    }
    return m.bin(op, a, m.and_(b, m.u32(31)));
  }

  // dx.op calls on i32 or f32 values.
  Value dx_i32(uint32_t opcode, const char* klass, const std::vector<Value>& args) {
    return m.dx_call(opcode, klass, m.i32(), m.i32(), std::vector<dxil::Type>(args.size(), m.i32()), dxil::Attr::ReadNone, args);
  }
  Value dx_f32(uint32_t opcode, const std::vector<Value>& args) {
    const char* kl = args.size() == 1 ? "unary" : args.size() == 2 ? "binary" : "tertiary";
    return m.dx_call(opcode, kl, m.f32(), m.f32(), std::vector<dxil::Type>(args.size(), m.f32()), dxil::Attr::ReadNone, args);
  }
  // An Xbox intrinsic (console form only), declared as the front end declares it.
  Value xbox_call(const XboxOp& op, dxil::Type result, const std::vector<Value>& args) {
    std::vector<dxil::Type> params{m.i32()};
    for (const Value a : args) params.push_back(m.type_of(a));
    const Value fn = m.declare(op.name, m.function(result, params), dxil::Attr::ReadNone);
    std::vector<Value> all{m.u32(op.opcode)};
    all.insert(all.end(), args.begin(), args.end());
    return m.call(fn, all);
  }

  // The value a scalar register holds (reading root constants where they are used).
  bool scalar(uint32_t r, Value& out) {
    if (r >= s.size()) return fail("scalar register " + std::to_string(r));
    S& x = s[r];
    if (x.kind == SKind::Value) {
      out = x.v;
      return true;
    }
    if (x.kind == SKind::Heap) return fail(std::string("the ") + (x.a == 6 ? "sampler" : "resource") + " heap (not lifted yet)");
    if (x.kind == SKind::RootConst) {
      uint32_t index = 0;
      if (!root_constants(x.a, index)) return false;
      const Value h = use(index, dxil::ResourceKind::CBuffer);
      if (h == kNone) return false;
      // (The register stays a root constant: read where it is used, the row shared where it
      // dominates; a read on one path of a branch does not make it a value of that path.)
      out = mark(m.extract(cb_row(h, m.u32(x.b / 4)), x.b % 4), true);
      return true;
    }
    if (x.kind == SKind::TableHi) {
      // A table's address is 32 bits; its high half reads as 0.
      out = m.u32(0);
      return true;
    }
    return fail("s" + std::to_string(r) + " read as data (kind " + std::to_string(static_cast<int>(x.kind)) + ")");
  }

  // A 9-bit source operand (SSRC, SRC0..2): registers, inline constants, the literal.
  bool source(uint32_t f, const rd::Instruction& x, Value& out) {
    if (f < kVcc) {
      if (!scalar(f, out)) return false;
      mark(out, true);
      return true;
    }
    if (f >= 256) {
      out = v[f - 256];
      if (out == kNone) return fail("v" + std::to_string(f - 256) + " read before written");
      return true;
    }
    if (f == kNull) {
      out = m.u32(0);
      return true;
    }
    if (f >= 128 && f <= 192) {
      out = m.u32(f - 128);
      return true;
    }
    if (f >= 193 && f <= 208) {
      out = m.u32(static_cast<uint32_t>(-static_cast<int32_t>(f - 192)));
      return true;
    }
    // 0.5, -0.5, 1, -1, 2, -2, 4, -4, 1 / (2 pi)
    static const uint32_t floats[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000,
                                      0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
    if (f >= 240 && f <= 248) {
      out = m.u32(floats[f - 240]);
      return true;
    }
    if (f == kLiteral) {
      out = m.u32(x.literal());
      return true;
    }
    if (f == kVcc || f == kExecLo) return fail(std::string(f == kVcc ? "VCC" : "EXEC") + " read as data");
    return fail("source operand " + std::to_string(f));
  }

  // A lane mask operand (VCC, EXEC, an SGPR pair, or 0 / -1): the lane's bit.
  bool is_mask(uint32_t f) const { return f < s.size() && s[f].kind == SKind::Mask; }
  bool mask(uint32_t f, Value& out) {
    if (is_mask(f)) {
      out = s[f].v;
      return true;
    }
    if (f == 128 || f == 193) {
      out = m.boolean(f == 193);
      return true;
    }
    return fail("s" + std::to_string(f) + " used as a lane mask");
  }

  void set_mask(uint32_t r, Value bit) {
    s[r] = {SKind::Mask, bit};
    if (wave64 && r + 1 < s.size()) s[r + 1] = {SKind::MaskHi};
  }

  // ---- lane masks: a lane's bit (i1), folded as the lifter goes ----
  // EXEC's bit is true wherever a thread runs; the masks LLVM's control flow keeps (the saved
  // EXEC, the else lanes) fold to constants and to the branch's condition, so the DXIL keeps
  // only the conditions DXC had.

  std::unordered_map<Value, Value> not_of;  // x -> !x, both ways
  bool known(Value b, bool& out) const {
    uint64_t k = 0;
    if (!m.constant_int(b, k)) return false;
    out = k != 0;
    return true;
  }
  bool complements(Value a, Value b) const {
    const auto it = not_of.find(a), jt = not_of.find(b);
    return (it != not_of.end() && it->second == b) || (jt != not_of.end() && jt->second == a);
  }
  std::unordered_map<Value, dxil::Block> not_at;  // the block each `xor x, true` is in
  Value b_not(Value a) {
    bool k;
    if (known(a, k)) return m.boolean(!k);
    if (const auto it = not_of.find(a); it != not_of.end()) {
      // Reused where it dominates (the module's CSE joins the rest).
      const auto at = not_at.find(it->second);
      if (at == not_at.end() || dominates(at->second, m.current())) return it->second;
    }
    // A compare's opposite is the compare with the opposite predicate (as LLVM folds the xor).
    Value r = kNone;
    if (const dxil::ValueInfo& vi = m.value(a); vi.kind == dxil::ValueKind::Inst) {
      const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
      if (in.op == dxil::Op::Cmp) {
        const auto pr = static_cast<dxil::Pred>(in.code);
        dxil::Pred q;
        switch (pr) {
          case dxil::Pred::IEq: q = dxil::Pred::INe; break;
          case dxil::Pred::INe: q = dxil::Pred::IEq; break;
          case dxil::Pred::IUgt: q = dxil::Pred::IUle; break;
          case dxil::Pred::IUle: q = dxil::Pred::IUgt; break;
          case dxil::Pred::IUge: q = dxil::Pred::IUlt; break;
          case dxil::Pred::IUlt: q = dxil::Pred::IUge; break;
          case dxil::Pred::ISgt: q = dxil::Pred::ISle; break;
          case dxil::Pred::ISle: q = dxil::Pred::ISgt; break;
          case dxil::Pred::ISge: q = dxil::Pred::ISlt; break;
          case dxil::Pred::ISlt: q = dxil::Pred::ISge; break;
          default: q = static_cast<dxil::Pred>(15 - static_cast<uint8_t>(pr)); break;  // floats: ordered <-> unordered
        }
        r = mark(m.cmp(q, in.ops[0], in.ops[1], in.aux), uniform(a));
      }
    }
    if (r == kNone) r = mark(m.xor_(a, m.boolean(true)), uniform(a));
    not_at[r] = m.current();
    // The first pair stays (`a`'s complement found from either side).
    if (!not_of.count(a)) {
      not_of[a] = r;
      not_of[r] = a;
    } else {
      not_of[r] = a;
    }
    return r;
  }
  Value b_and(Value a, Value b) {
    bool k;
    if (known(a, k)) return k ? b : m.boolean(false);
    if (known(b, k)) return k ? a : m.boolean(false);
    if (a == b) return a;
    if (complements(a, b)) return m.boolean(false);
    return mark(m.and_(a, b), uniform(a) && uniform(b));
  }
  Value b_or(Value a, Value b) {
    bool k;
    if (known(a, k)) return k ? m.boolean(true) : b;
    if (known(b, k)) return k ? m.boolean(true) : a;
    if (a == b) return a;
    if (complements(a, b)) return m.boolean(true);
    return mark(m.or_(a, b), uniform(a) && uniform(b));
  }
  Value b_xor(Value a, Value b) {
    bool k;
    if (known(a, k)) return k ? b_not(b) : b;
    if (known(b, k)) return k ? b_not(a) : a;
    if (a == b) return m.boolean(false);
    if (complements(a, b)) return m.boolean(true);
    return mark(m.xor_(a, b), uniform(a) && uniform(b));
  }
  // What `x` is where `c` is `value` (true, false, or kNone if it depends on more).
  int assume(Value x, Value c, bool value, int depth = 0) {
    bool k;
    if (known(x, k)) return k;
    if (x == c) return value;
    if (complements(x, c)) return !value;
    if (depth > 6) return -1;
    const auto it = parts_of.find(x);
    if (it == parts_of.end()) return -1;
    const auto [op, a, b] = it->second;
    const int l = assume(a, c, value, depth + 1), r = assume(b, c, value, depth + 1);
    if (op == 'a') return (l == 0 || r == 0) ? 0 : (l == 1 && r == 1) ? 1 : -1;
    if (op == 'o') return (l == 1 || r == 1) ? 1 : (l == 0 && r == 0) ? 0 : -1;
    return (l < 0 || r < 0) ? -1 : (l ^ r);
  }
  std::unordered_map<Value, std::tuple<char, Value, Value>> parts_of;  // and/or/xor of masks
  Value b_op(char op, Value a, Value b) {
    const Value r = op == 'a' ? b_and(a, b) : op == 'o' ? b_or(a, b) : b_xor(a, b);
    if (r != a && r != b && !m.is_constant(r) && !parts_of.count(r) && !not_of.count(r)) parts_of[r] = {op, a, b};
    return r;
  }
  bool exec_true() const {
    bool k;
    return s[kExecLo].kind == SKind::Mask && known(s[kExecLo].v, k) && k;
  }

  // ---- control flow ----
  // Branches are forward only so far. A block that starts at a code offset gets its paths in
  // (`Edge`: the block each leaves and what the registers hold on it) as the lift reaches the
  // branches; arriving there, registers that differ between paths become phis.
  // EXEC narrowed (LLVM's SI_IF / SI_ELSE: s_and_saveexec, v_cmpx, s_xor exec) is first only a
  // bit (scalar work goes on for every thread). The paths split where it matters: at an
  // s_cbranch_execz (the threads left out take it to the region's end) or at the first vector
  // instruction (a region: the threads left out wait at its end, the EXEC write that brings them
  // back, LLVM's SI_END_CF). Inside, EXEC is true. What the registers hold on the skip path is
  // what they held at the split: LLVM's code is right whether or not the wave skips the region.

  struct State {
    std::array<S, 128> s;
    std::array<Value, 256> v;
    std::array<bool, 256> v_imm;
    Value scc;
    std::map<uint32_t, S> spills;
  };
  struct Edge {
    dxil::Block from;
    State st;
    Value cond = kNone;  // a region's skip edge: the region's condition (false on it)
    uint32_t region = 0;
  };
  struct Target {
    dxil::Block block = kNone;
    std::vector<Edge> in;
  };
  struct Region {
    Value cond;
    dxil::Block from, then;  // `from` ends with the branch once the skip edge's block is known
    State skip;
    uint32_t id;
    std::array<bool, 128> dirty{};  // scalar registers written since the split
  };
  std::map<size_t, Target> targets;  // by code offset (dwords)
  std::vector<Region> open;          // regions whose skip edge has no block yet, innermost last
  uint32_t region_ids = 0;
  bool reachable = true;             // false after an unconditional branch, until a target
  std::vector<dxil::Block> idom;     // each block's immediate dominator (as the lift makes them)

  State capture() const { return {s, v, v_imm, scc, spills}; }
  void restore(const State& st) {
    s = st.s;
    v = st.v;
    v_imm = st.v_imm;
    scc = st.scc;
    spills = st.spills;
  }
  size_t pos = 0;  // the code offset a block made now starts at (its place in the function)
  dxil::Block new_block(dxil::Block dominator) {
    const dxil::Block b = m.block();
    if (idom.size() <= b) idom.resize(b + 1, kNone);
    idom[b] = dominator;
    m.set_layout(b, pos);
    return b;
  }
  bool dominates(dxil::Block a, dxil::Block b) const {
    for (dxil::Block x = b;; x = idom[x]) {
      if (x == a) return true;
      if (x >= idom.size() || idom[x] == kNone || idom[x] == x) return false;
    }
  }
  dxil::Block common_dominator(dxil::Block a, dxil::Block b) const {
    for (dxil::Block x = a;; x = idom[x]) {
      if (dominates(x, b)) return x;
      if (x >= idom.size() || idom[x] == kNone || idom[x] == x) return x;
    }
  }
  dxil::Block block_at(size_t offset) {
    Target& t = targets[offset];
    if (t.block == kNone) {
      t.block = new_block(kNone);
      m.set_layout(t.block, offset);
    }
    return t.block;
  }

  // The innermost open region's skip edge goes to `join` (made now, or a code offset's block).
  void close_branch(Region& r, dxil::Block join) {
    const dxil::Block here = m.current();
    m.at(r.from);
    m.cond_br(r.cond, r.then, join);
    m.at(here);
  }

  // The paths into the current block (`at` it already) become one state: equal values stay,
  // others become phis; a mask that differs only by a region's condition becomes that condition.
  bool merge(std::vector<Edge>& in) {
    if (in.empty()) return fail("a block no path reaches");
    dxil::Block dom = in[0].from;
    for (const Edge& e : in) dom = common_dominator(dom, e.from);
    idom[m.current()] = dom;
    if (in.size() == 1) {
      restore(in[0].st);
      return true;
    }
    // One region's skip edge, every other path from inside that region.
    size_t skip = in.size();
    for (size_t k = 0; k < in.size(); ++k) {
      if (in[k].cond == kNone) continue;
      if (skip != in.size()) {
        skip = in.size() + 1;
        break;
      }
      skip = k;
    }
    const Value c = skip < in.size() ? in[skip].cond : kNone;
    const bool divergent = skip != in.size();
    State out = in[0].st;
    const auto phi = [&](dxil::Type t, auto get) {
      const uint32_t var = m.variable(t);
      bool all_uniform = !divergent;
      for (const Edge& e : in) {
        const Value x = get(e.st);
        all_uniform = all_uniform && x != kNone && uniform(x);
        m.write_before_end(e.from, var, x == kNone ? m.undef(t) : x);
      }
      return mark(m.read(var), all_uniform);
    };
    for (size_t r = 0; r < v.size(); ++r) {
      bool same = true, imm = true;
      for (const Edge& e : in) {
        same = same && e.st.v[r] == in[0].st.v[r];
        imm = imm && e.st.v_imm[r];
      }
      out.v_imm[r] = imm;
      if (same) continue;
      out.v[r] = phi(m.i32(), [&](const State& st) { return st.v[r]; });
    }
    for (size_t r = 0; r < s.size(); ++r) {
      const S& first = in[0].st.s[r];
      bool same = true, values = true, masks = true;
      for (const Edge& e : in) {
        const S& x = e.st.s[r];
        same = same && x.kind == first.kind && x.v == first.v && x.a == first.a && x.b == first.b;
        values = values && x.kind == SKind::Value;
        masks = masks && x.kind == SKind::Mask;
      }
      if (same) continue;
      if (values) {
        out.s[r] = {SKind::Value, phi(m.i32(), [&](const State& st) { return st.s[r].v; })};
      } else if (masks) {
        // Paths from inside a region against its skip edge: what each is there, by the condition.
        Value merged = kNone;
        if (skip < in.size()) {
          int t = -2;
          for (size_t k = 0; k < in.size() && t != -1; ++k) {
            if (k == skip) continue;
            const int x = assume(in[k].st.s[r].v, c, true);
            t = t == -2 ? x : t == x ? t : -1;
          }
          const int f = assume(in[skip].st.s[r].v, c, false);
          if (t == 1 && f == 0) merged = c;
          else if (t == 0 && f == 1) merged = b_not(c);
          else if (t >= 0 && t == f) merged = m.boolean(t == 1);
        }
        out.s[r] = {SKind::Mask, merged != kNone ? merged : phi(m.i1(), [&](const State& st) { return st.s[r].v; })};
      } else if (first.kind == SKind::MaskHi) {
        out.s[r] = first;
      } else {
        out.s[r] = {SKind::Unknown};
      }
    }
    // Spill slots: kept where every path holds the same; a value that differs becomes a phi.
    out.spills.clear();
    for (const auto& [slot, first] : in[0].st.spills) {
      bool same = true, values = true;
      for (const Edge& e : in) {
        const auto it = e.st.spills.find(slot);
        if (it == e.st.spills.end()) {
          same = values = false;
          break;
        }
        const S& x = it->second;
        same = same && x.kind == first.kind && x.v == first.v && x.a == first.a && x.b == first.b;
        values = values && x.kind == SKind::Value;
      }
      if (same) out.spills[slot] = first;
      else if (values) out.spills[slot] = {SKind::Value, phi(m.i32(), [&](const State& st) { return st.spills.at(slot).v; })};
    }
    bool scc_same = true, scc_known = true;
    for (const Edge& e : in) {
      scc_same = scc_same && e.st.scc == in[0].st.scc;
      scc_known = scc_known && e.st.scc != kNone;
    }
    if (!scc_same) out.scc = scc_known ? phi(m.i1(), [&](const State& st) { return st.scc; }) : kNone;
    restore(out);
    return true;
  }

  // Arriving at code offset `at`: the block that starts there, if a branch goes to it.
  bool arrive(size_t at) {
    const auto it = targets.find(at);
    if (it == targets.end()) return true;
    Target t = std::move(it->second);
    targets.erase(it);
    for (const Edge& e : t.in) {
      for (const Region& r : open) {
        if (e.cond != kNone && r.id > e.region) return fail("a region still open where an outer one ends");
      }
      // Into an open region: only from inside it.
      if (!open.empty() && e.cond == kNone && !dominates(open.back().then, e.from)) return fail("a branch into a region");
      if (!open.empty() && e.cond != kNone && e.region < open.back().id) return fail("a branch into a region");
    }
    if (reachable) {
      t.in.push_back({m.current(), capture()});
      m.br(t.block);
    }
    m.at(t.block);
    reachable = true;
    return merge(t.in);
  }

  // The innermost open region ends here (EXEC widened, or the program's end): its skip edge and
  // the path through it meet in a new block.
  bool join_open_region() {
    Region r = std::move(open.back());
    open.pop_back();
    const dxil::Block join = new_block(r.from);
    close_branch(r, join);
    std::vector<Edge> in{{r.from, r.skip, r.cond, r.id}};
    if (reachable) {
      in.push_back({m.current(), capture()});
      m.br(join);
    }
    m.at(join);
    reachable = true;
    return merge(in);
  }

  // EXEC becomes `e` (a thread's bit; the paths split later, see above).
  bool set_exec(Value e) {
    bool k;
    if (known(e, k) && !k) return fail("EXEC emptied");
    set_mask(kExecLo, e);
    return true;
  }

  // The paths split on EXEC's bit: the threads it leaves out go on in the state of now (`skip`),
  // the rest in a new block where EXEC is true and the masks fold.
  Region split() {
    Region r;
    r.cond = s[kExecLo].v;
    r.from = m.current();
    r.id = ++region_ids;
    r.skip = capture();
    r.then = new_block(r.from);
    m.at(r.then);
    for (size_t k = 0; k < s.size(); ++k) {
      if (s[k].kind != SKind::Mask) continue;
      const int a = assume(s[k].v, r.cond, true);
      if (a >= 0) s[k].v = m.boolean(a == 1);
    }
    set_mask(kExecLo, m.boolean(true));
    return r;
  }

  // An instruction that writes EXEC, `compute` giving the new bit (it runs more than once). An
  // open region ends where its skipped threads come back: the new EXEC as they see it (EXEC
  // false, the registers written since the split unknown) is true. The paths meet, and the
  // instruction runs again on the merged state.
  template <typename F>
  bool write_exec(F compute) {
    while (!open.empty()) {
      const State keep = capture();
      const Region& r = open.back();
      restore(r.skip);
      for (size_t k = 0; k < s.size(); ++k) {
        if (r.dirty[k]) s[k] = {SKind::Unknown};
      }
      set_mask(kExecLo, m.boolean(false));
      const std::string kept_error = error;
      Value e = kNone;
      const bool ok = compute(e);
      error = kept_error;
      restore(keep);
      bool k;
      if (!ok || (known(e, k) && !k)) break;  // they stay out (an inner region's end)
      if (!known(e, k)) return fail("EXEC widened to part of a region's skipped threads");
      if (!join_open_region()) return false;
    }
    Value e;
    if (!compute(e)) return false;
    scc = kNone;  // SCC: whether any lane is left (a wave property)
    return set_exec(e);
  }

  bool set_scalar(uint32_t r, Value val) {
    if (r == kNull) return true;
    if (r == kExecLo || r == kExecHi) return fail("a scalar value written to EXEC");
    if (r > kVcc + 1) return fail("scalar destination " + std::to_string(r));
    s[r] = {SKind::Value, mark(val, true)};
    return true;
  }

  // ---- resources ----

  bool root_constants(uint32_t slot, uint32_t& index) {
    for (uint32_t k = 0; k < p.used.size(); ++k) {
      if (p.used[k].root == 0 && p.used[k].slot == slot) {
        index = k;
        return true;
      }
    }
    return fail("root constants of parameter " + std::to_string(slot) + " not among the used resources");
  }

  // The used resource whose descriptor `dwords` scalar registers hold (a V#, T# or S#), or the
  // root descriptor whose address they hold.
  bool descriptor(uint32_t first, uint32_t dwords, uint32_t& index) {
    const S& w0 = s[first];
    if (w0.kind == SKind::Desc) {
      if (w0.b != 0) return fail("a descriptor from the middle of another");
      for (uint32_t k = 1; k < dwords; ++k) {
        const S& w = s[first + k];
        if (w.kind != SKind::Desc || w.a != w0.a || w.b != k) return fail("a descriptor made of words of several");
      }
      index = w0.a;
      return true;
    }
    if (w0.kind == SKind::RootLo) {
      for (uint32_t k = 0; k < p.used.size(); ++k) {
        if (p.used[k].root == 1 && p.used[k].slot == w0.a) {
          index = k;
          return true;
        }
      }
      return fail("root descriptor " + std::to_string(w0.a) + " not among the used resources");
    }
    return fail("s[" + std::to_string(first) + ":" + std::to_string(first + dwords - 1) + "] not a descriptor the lifter knows");
  }

  const LiftResource* psv_of(uint32_t index) {
    const UsedResource& u = p.used[index];
    const LiftResource* r = psv_for(info, u.kind, u.reg);
    if (!r) {
      fail("used resource " + std::to_string(index) + " (class " + std::to_string(u.kind) + ", register " + std::to_string(u.reg) +
           ") is not one PSV0 resource");
      return nullptr;
    }
    if (r->lo != r->hi) {
      fail("a resource array (registers " + std::to_string(r->lo) + "-" + std::to_string(r->hi) + ")");
      return nullptr;
    }
    return r;
  }

  // The handle of used resource `index`, annotated for this use, if PSV0 says it is of `kind`.
  Value use(uint32_t index, dxil::ResourceKind kind) {
    const LiftResource* r = psv_of(index);
    if (!r) return kNone;
    if (r->kind != static_cast<uint32_t>(kind)) {
      fail("PSV0 kind " + std::to_string(r->kind) + " where the code accesses kind " + std::to_string(static_cast<int>(kind)));
      return kNone;
    }
    const size_t k = static_cast<size_t>(r - info.resources.data());
    // As DXC annotates: a ByteAddressBuffer at each method call; a structured or typed buffer
    // once, at its first use (subscripts); a constant buffer once, at the entry.
    if (r->kind == static_cast<uint32_t>(dxil::ResourceKind::RawBuffer)) return m.annotate(handle[k], decl[k]);
    // (Shared where the first one dominates; past a branch, a new one.)
    if (shared[k] == kNone || !dominates(shared_at[k], m.current())) {
      shared[k] = m.annotate(handle[k], decl[k]);
      shared_at[k] = m.current();
    }
    return shared[k];
  }

  // A constant buffer's row: one load until something is written (DXC's loads are read-only
  // calls; a store between two keeps them apart), where the load dominates.
  Value cb_row(Value h, Value row) {
    const auto key = std::make_pair(h, row);
    if (const auto it = rows.find(key); it != rows.end() && dominates(it->second.first, m.current())) return it->second.second;
    const Value r = m.cbuffer_row(h, row);
    rows[key] = {m.current(), r};
    return r;
  }
  void wrote() { rows.clear(); }

  uint32_t kind_of(uint32_t index) {
    const LiftResource* r = psv_of(index);
    return r ? r->kind : 0;
  }

  // Every resource PSV0 lists, declared in its order (DXIL's ids), and their handles made at the
  // entry, the last first (as DXC lays them out).
  bool declare_resources() {
    for (const LiftResource& r : info.resources) {
      dxil::Module::Resource d;
      d.space = r.space;
      d.reg = r.lo;
      d.kind = static_cast<dxil::ResourceKind>(r.kind);
      if (r.type == 1) {
        d.c = dxil::ResourceClass::Sampler;
      } else if (r.type == 2) {
        d.c = dxil::ResourceClass::CBuffer;
        // Root constants: their count; a buffer: the largest a CBV can be (the code reads within it).
        d.bytes = 65536;
        for (const UsedResource& u : p.used) {
          if (u.kind != 2 || u.root != 0 || u.reg < r.lo || u.reg > r.hi) continue;
          for (const RootArrival& a : p.root_layout) {
            if (a.root == 0 && a.slot == u.slot) d.bytes = a.sgprs * 4u;
          }
        }
      } else if (r.type >= 3 && r.type <= 8) {
        d.c = r.type <= 5 ? dxil::ResourceClass::Srv : dxil::ResourceClass::Uav;
        if (r.kind == static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
          for (const UsedResource& u : p.used) {
            if (same_class(r.type, u.kind) && u.reg >= r.lo && u.reg <= r.hi) d.bytes = u.stride;
          }
          if (d.bytes == 0) return fail("a structured buffer's stride");
        } else if (r.kind == 0 || r.kind > static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
          return fail("PSV0 resource kind " + std::to_string(r.kind));
        }
        // A typed resource's elements are not in the program (the descriptor's format converts): f32 x 4.
      } else {
        return fail("PSV0 resource type " + std::to_string(r.type));
      }
      decl.push_back(m.declare_resource(d));
    }
    handle.assign(decl.size(), kNone);
    shared.assign(decl.size(), kNone);
    shared_at.assign(decl.size(), m.current());
    for (size_t k = decl.size(); k-- > 0;) handle[k] = m.resource_handle(decl[k]);
    // Constant buffers annotated once, right after the handles (before the system values).
    for (size_t k = decl.size(); k-- > 0;) {
      if (info.resources[k].kind == static_cast<uint32_t>(dxil::ResourceKind::CBuffer)) shared[k] = m.annotate(handle[k], decl[k]);
    }
    return true;
  }

  // ---- the program's start ----

  bool start() {
    if (p.stage != HwStage::Cs) return fail(std::string("stage ") + hw_stage_name(p.stage) + " (compute only so far)");
    wave64 = !p.wave32;
    m.set_compute(p.cs_threads[0], p.cs_threads[1], p.cs_threads[2], p.wave32 ? 32 : 64);
    // The console compiler takes wave32 from the front end's options, not WaveSize: the
    // GDK's `-D__XBOX_ENABLE_WAVE32=1` (gpu-overview.md, "Xbox shader compiler directive") is
    // `!xbox.compiler.options = !{!{!"__XBOX_ENABLE_WAVE32", !"1"}}` in the DXIL, read under the
    // console front end's triple, "dxil-ms-xb2" (bf7a876d).
    if (form == LiftForm::Console) {
      m.set_triple("dxil-ms-xb2");
      if (p.wave32) m.named_metadata("xbox.compiler.options", {m.md_node({m.md_string("__XBOX_ENABLE_WAVE32"), m.md_string("1")})});
    }
    if (!declare_resources()) return false;
    // Every lane runs at the start: EXEC's bit is true.
    set_mask(kExecLo, m.boolean(true));
    // Root parameters: where each arrives (console_program.h, RootArrival).
    for (const RootArrival& r : p.root_layout) {
      if (r.root == 4 || r.sgprs == 0) continue;
      if (r.user + r.sgprs > kVcc) return fail("root parameter past the scalar registers");
      switch (r.root) {
        case 3:
          s[r.user] = {SKind::TableLo, kNone, r.slot};
          if (r.sgprs > 1) s[r.user + 1] = {SKind::TableHi, kNone, r.slot};
          break;
        case 0:
          for (uint32_t k = 0; k < r.sgprs; ++k) s[r.user + k] = {SKind::RootConst, kNone, r.slot, k};
          break;
        case 1:
          s[r.user] = {SKind::RootLo, kNone, r.slot};
          s[r.user + 1] = {SKind::RootHi, kNone, r.slot};
          break;
        case 5:
        case 6:
          for (uint32_t k = 0; k < r.sgprs; ++k) s[r.user + k] = {SKind::Heap, kNone, r.root};
          break;
        default:
          return fail("root type " + std::to_string(r.root));
      }
    }
    // COMPUTE_PGM_RSRC2: the user SGPRs, then the group ids enabled (x, y, z), then the group
    // info; the thread ids in v0 (x), v1 (y), v2 (z) as TIDIG_COMP_CNT enables them.
    const uint32_t rsrc2 = p.cs_rsrc2;
    uint32_t next = (rsrc2 >> 1) & 31;
    for (uint32_t axis = 0; axis < 3; ++axis) {
      if ((rsrc2 >> (7 + axis)) & 1) s[next++] = {SKind::Value, mark(gid_v[axis] = m.group_id(axis), true)};
    }
    if ((rsrc2 >> 10) & 1) s[next++] = {SKind::Unknown};
    const uint32_t tid = (rsrc2 >> 11) & 3;
    for (uint32_t axis = 0; axis <= tid && axis < 3; ++axis) v[axis] = tid_v[axis] = m.thread_id_in_group(axis);
    // SV_DispatchThreadID: the console compiler writes it as group id * group size + thread id
    // (add() reads that back; 02421fab). Made here, as DXC has it, in axis order; unused ones go.
    for (uint32_t axis = 0; axis < 3; ++axis) {
      if (gid_v[axis] != kNone && tid_v[axis] != kNone) dispatch_v[axis] = m.thread_id(axis);
    }
    return true;
  }

  // A scalar register kept in a lane of a vector register (the console compiler's spills:
  // `v_writelane_b32 v128, s16, 0` ... `v_readlane_b32 s16, v128, 0`): the lane is a register of
  // its own. A lane chosen by a register is a wave operation (not lifted yet).
  bool lane_spill(const rd::Instruction& x, std::string_view name) {
    const uint32_t lane_f = x.field(Field::SRC1);
    if (lane_f < 128 || lane_f > 191) return fail(std::string(name) + " at a lane a register chooses");
    const uint32_t lane = lane_f - 128;
    if (name == "v_writelane_b32") {
      const uint32_t src = x.field(Field::SRC0), vd = x.field(Field::VDST);
      S val;
      if (src < kVcc || (src < s.size() && (s[src].kind == SKind::Mask || s[src].kind == SKind::MaskHi))) {
        val = s[src];
      } else {
        Value c;
        if (!source(src, x, c)) return false;
        val = {SKind::Value, mark(c, true)};
      }
      spills[vd * 64 + lane] = val;
      return true;
    }
    const uint32_t src = x.field(Field::SRC0), sd = x.field(Field::VDST);
    if (src < 256) return fail("v_readlane_b32 of a scalar operand");
    const auto it = spills.find((src - 256) * 64 + lane);
    if (it == spills.end()) return fail("v_readlane_b32 of a lane no v_writelane_b32 wrote");
    if (sd >= kVcc) return fail("v_readlane_b32 to s" + std::to_string(sd));
    s[sd] = it->second;
    return true;
  }

  // x + y, or SV_DispatchThreadID's axis where that is what it adds up to.
  std::array<Value, 3> gid_v{kNone, kNone, kNone}, tid_v{kNone, kNone, kNone}, dispatch_v{kNone, kNone, kNone};
  bool bin_of(Value x, dxil::Bin op, Value& a, Value& b) const {
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Bin || in.code != static_cast<uint8_t>(op)) return false;
    a = in.ops[0];
    b = in.ops[1];
    return true;
  }
  Value add(Value x, Value y) {
    for (int turn = 0; turn < 2; ++turn, std::swap(x, y)) {
      for (uint32_t axis = 0; axis < 3; ++axis) {
        if (dispatch_v[axis] == kNone || y != tid_v[axis]) continue;
        const uint32_t n = p.cs_threads[axis];
        Value a, b;
        uint32_t c = 0;
        if (bin_of(x, dxil::Bin::Shl, a, b) && a == gid_v[axis] && constant(b, c) && c < 32 && (1u << c) == n) return dispatch_v[axis];
        if (bin_of(x, dxil::Bin::Mul, a, b) && ((a == gid_v[axis] && constant(b, c)) || (b == gid_v[axis] && constant(a, c))) && c == n) {
          return dispatch_v[axis];
        }
      }
    }
    return m.add(x, y);
  }

  // ---- scalar instructions ----

  // Copies keep what a register holds (a table's address, a descriptor's words, a mask).
  bool copyable(uint32_t src) const { return src < kVcc || is_mask(src) || (src < s.size() && s[src].kind == SKind::MaskHi); }

  bool sop1(const rd::Instruction& x, std::string_view name) {
    const uint32_t dst = x.field(Field::SDST), src = x.field(Field::SSRC0);
    const std::string_view width = wave64 ? "_b64" : "_b32";
    // EXEC saved and changed in one (LLVM's SI_IF: s_and_saveexec; SI_ELSE: s_or_saveexec):
    // D = EXEC, EXEC = S <op> EXEC.
    if (name.ends_with("_saveexec" + std::string(width)) || name.ends_with("_wrexec" + std::string(width))) {
      const std::string_view op = name.substr(2, name.find('_', 2) - 2);
      const bool wrexec = name.find("_wrexec") != std::string_view::npos;
      return write_exec([&, op, wrexec](Value& e) {
        Value sv, ex;
        if (!mask(src, sv) || !mask(kExecLo, ex)) return false;
        if (op == "and") e = b_op('a', sv, ex);
        else if (op == "or") e = b_op('o', sv, ex);
        else if (op == "xor") e = b_op('x', sv, ex);
        else if (op == "andn2") e = b_op('a', sv, b_not(ex));
        else if (op == "orn2") e = b_op('o', sv, b_not(ex));
        else if (op == "andn1") e = b_op('a', b_not(sv), ex);
        else if (op == "orn1") e = b_op('o', b_not(sv), ex);
        else if (op == "nand") e = b_not(b_op('a', sv, ex));
        else if (op == "nor") e = b_not(b_op('o', sv, ex));
        else if (op == "xnor") e = b_not(b_op('x', sv, ex));
        else return fail(std::string(name));
        if (dst != kNull) set_mask(dst, wrexec ? e : ex);
        return true;
      });
    }
    // Whole quad mode: every lane of a quad with a lane running. A thread that runs is its own
    // lane, so its bit stays (compute has no helper lanes).
    if (name == "s_wqm" + std::string(width) && is_mask(src)) {
      Value a;
      if (!mask(src, a)) return false;
      if (dst == kExecLo) return write_exec([&](Value& e) { return mask(src, e); });
      set_mask(dst, a);
      scc = kNone;
      return true;
    }
    if ((name == "s_mov_b32" || name == "s_mov_b64") && (dst == kExecLo || dst == kExecHi - 1u) &&
        name == "s_mov" + std::string(width)) {
      if (dst != kExecLo) return fail(std::string(name) + " to EXEC's high half");
      return write_exec([&](Value& e) { return mask(src, e); });
    }
    if ((name == "s_mov_b32" || name == "s_mov_b64") && copyable(src)) {
      if (dst >= kExecLo - (name == "s_mov_b64" ? 1u : 0u) && dst <= kExecHi) return fail(std::string(name) + " to EXEC");
      if (dst > kExecHi) return fail("scalar destination " + std::to_string(dst));
      s[dst] = s[src];
      if (name == "s_mov_b64") s[dst + 1] = s[src + 1];
      return true;
    }
    const bool mask_op = (wave64 ? name == "s_not_b64" : name == "s_not_b32") && is_mask(src);
    if (mask_op) {
      if (dst == kExecLo) return write_exec([&](Value& e) {
        Value a;
        if (!mask(src, a)) return false;
        e = b_not(a);
        return true;
      });
      Value a;
      if (!mask(src, a)) return false;
      set_mask(dst, b_not(a));
      scc = kNone;
      return true;
    }
    Value a;
    if (!source(src, x, a)) return false;
    if (name == "s_mov_b32") return set_scalar(dst, a);
    if (name == "s_mov_b64") {
      // A 64-bit constant: inline negatives are sign-extended, the rest zero-extended.
      return set_scalar(dst, a) && set_scalar(dst + 1, m.u32(src >= 193 && src <= 208 ? 0xFFFFFFFFu : 0u));
    }
    Value r = kNone;
    if (name == "s_not_b32") r = m.xor_(a, m.u32(0xFFFFFFFFu));
    else if (name == "s_brev_b32") r = dx_i32(30, "unary", {a});           // Bfrev
    else if (name == "s_bcnt1_i32_b32") r = dx_i32(31, "unaryBits", {a});  // Countbits
    else if (name == "s_ff1_i32_b32") r = dx_i32(32, "unaryBits", {a});    // FirstbitLo
    if (r == kNone) return fail(std::string(name));
    scc = name == "s_ff1_i32_b32" ? kNone : m.cmp(dxil::Pred::INe, r, m.u32(0));
    return set_scalar(dst, r);
  }

  bool sop2(const rd::Instruction& x, std::string_view name) {
    const uint32_t dst = x.field(Field::SDST), s0 = x.field(Field::SSRC0), s1 = x.field(Field::SSRC1);
    // A root descriptor's V#: its address's high half or'ed with the descriptor's bits.
    if (name == "s_or_b32" && s0 < kVcc && s[s0].kind == SKind::RootHi) {
      s[dst] = s[s0];
      return true;
    }
    // Lane mask logic: the lanes' bits.
    const std::string_view width = wave64 ? "_b64" : "_b32";
    // A lane mask chosen by SCC (LLVM: a uniform condition as a mask, `s_cselect_b64 s, exec, 0`).
    if (name == "s_cselect" + std::string(width) && (is_mask(s0) || is_mask(s1) || s0 == 128 || s0 == 193)) {
      if (scc == kNone) return fail(std::string(name) + " on a condition the lifter does not know");
      Value a, b;
      if (!mask(s0, a) || !mask(s1, b)) return false;
      bool ka, kb;
      Value r;
      if (known(a, ka) && known(b, kb)) r = ka == kb ? a : ka ? scc : b_not(scc);
      else if (known(b, kb) && !kb) r = b_op('a', scc, a);
      else if (known(a, ka) && ka) r = b_op('o', scc, b);
      else r = mark(m.select(scc, a, b), uniform(a) && uniform(b) && uniform(scc));
      if (dst == kExecLo) return fail(std::string(name) + " to EXEC");
      set_mask(dst, r);
      return true;
    }
    if (name.ends_with(width) && (is_mask(s0) || is_mask(s1))) {
      const std::string_view op = name.substr(2, name.size() - 6);
      const auto compute = [&, op](Value& r) {
        Value a, b;
        if (!mask(s0, a) || !mask(s1, b)) return false;
        if (op == "and") r = b_op('a', a, b);
        else if (op == "or") r = b_op('o', a, b);
        else if (op == "xor") r = b_op('x', a, b);
        else if (op == "andn2") r = b_op('a', a, b_not(b));
        else if (op == "orn2") r = b_op('o', a, b_not(b));
        else if (op == "nand") r = b_not(b_op('a', a, b));
        else if (op == "nor") r = b_not(b_op('o', a, b));
        else if (op == "xnor") r = b_not(b_op('x', a, b));
        else return fail(std::string(name) + " on lane masks");
        return true;
      };
      if (dst == kExecLo) return write_exec(compute);
      Value r;
      if (!compute(r)) return false;
      set_mask(dst, r);
      scc = kNone;  // whether any lane is set: a wave operation (not modelled)
      return true;
    }
    if (name == "s_cselect_b32") {
      if (scc == kNone) return fail("s_cselect_b32 on a condition the lifter does not know");
      Value a, b;
      if (!source(s0, x, a) || !source(s1, x, b)) return false;
      return set_scalar(dst, m.select(scc, a, b));
    }
    Value a, b;
    if (!source(s0, x, a) || !source(s1, x, b)) return false;
    Value r = kNone;
    bool logic = false;  // SCC: the result is not 0
    if (name == "s_add_u32" || name == "s_add_i32") r = m.add(a, b);
    else if (name == "s_sub_u32" || name == "s_sub_i32") r = m.sub(a, b);
    else if (name == "s_mul_i32") r = m.mul(a, b);
    else if (name == "s_and_b32") r = m.and_(a, b), logic = true;
    else if (name == "s_or_b32") r = m.or_(a, b), logic = true;
    else if (name == "s_xor_b32") r = m.xor_(a, b), logic = true;
    else if (name == "s_andn2_b32") r = m.and_(a, m.xor_(b, m.u32(0xFFFFFFFFu))), logic = true;
    else if (name == "s_orn2_b32") r = m.or_(a, m.xor_(b, m.u32(0xFFFFFFFFu))), logic = true;
    else if (name == "s_lshl_b32") r = shift(dxil::Bin::Shl, a, b), logic = true;
    else if (name == "s_lshr_b32") r = shift(dxil::Bin::LShr, a, b), logic = true;
    else if (name == "s_ashr_i32") r = shift(dxil::Bin::AShr, a, b), logic = true;
    else if (name == "s_lshl1_add_u32") r = m.add(shift(dxil::Bin::Shl, a, m.u32(1)), b);
    else if (name == "s_lshl2_add_u32") r = m.add(shift(dxil::Bin::Shl, a, m.u32(2)), b);
    else if (name == "s_lshl3_add_u32") r = m.add(shift(dxil::Bin::Shl, a, m.u32(3)), b);
    else if (name == "s_lshl4_add_u32") r = m.add(shift(dxil::Bin::Shl, a, m.u32(4)), b);
    else if (name == "s_min_u32") r = dx_i32(40, "binary", {a, b});  // UMin
    else if (name == "s_max_u32") r = dx_i32(39, "binary", {a, b});  // UMax
    else if (name == "s_min_i32") r = dx_i32(38, "binary", {a, b});  // IMin
    else if (name == "s_max_i32") r = dx_i32(37, "binary", {a, b});  // IMax
    else if (name == "s_bfe_u32" || name == "s_bfe_i32") {
      uint32_t c = 0;
      if (!constant(b, c)) return fail(std::string(name) + " with a variable field");
      r = bitfield(a, c & 31, (c >> 16) & 127, name == "s_bfe_i32");
      if (r == kNone) return false;
      logic = true;
    }
    if (r == kNone) return fail(std::string(name));
    if (name != "s_mul_i32") scc = logic ? m.cmp(dxil::Pred::INe, r, m.u32(0)) : kNone;
    return set_scalar(dst, r);
  }

  bool sopk(const rd::Instruction& x, std::string_view name) {
    const uint32_t k = x.field(Field::SIMM16);
    if (name == "s_movk_i32") {
      return set_scalar(x.field(Field::SDST), m.u32(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(k)))));
    }
    // The flat scratch base the console compiler sets in its own prologue.
    if (name == "s_setreg_imm32_b32" && ((k & 63) == kHwRegFlatScratchLo || (k & 63) == kHwRegFlatScratchHi)) return true;
    return fail(std::string(name) + (name.starts_with("s_setreg") ? " hwreg " + std::to_string(k & 63) : ""));
  }

  bool sopc(const rd::Instruction& x, std::string_view name) {
    // s_cmp_<op>_<u32|i32>: SCC.
    if (!name.starts_with("s_cmp_")) return fail(std::string(name));
    const size_t u = name.rfind('_');
    const std::string_view op = name.substr(6, u - 6), type = name.substr(u + 1);
    if (type != "u32" && type != "i32") return fail(std::string(name));
    const bool sg = type == "i32";
    dxil::Pred pr;
    if (op == "eq") pr = dxil::Pred::IEq;
    else if (op == "lg") pr = dxil::Pred::INe;
    else if (op == "gt") pr = sg ? dxil::Pred::ISgt : dxil::Pred::IUgt;
    else if (op == "ge") pr = sg ? dxil::Pred::ISge : dxil::Pred::IUge;
    else if (op == "lt") pr = sg ? dxil::Pred::ISlt : dxil::Pred::IUlt;
    else if (op == "le") pr = sg ? dxil::Pred::ISle : dxil::Pred::IUle;
    else return fail(std::string(name));
    Value a, b;
    if (!source(x.field(Field::SSRC0), x, a) || !source(x.field(Field::SSRC1), x, b)) return false;
    // The console compiler writes a compare of two registers the other way round from the IR
    // (02421fab: `gid.z < cb.y`, IR `icmp ult gid, cb`, is `s_cmp_gt_u32 cb, gid`); a constant
    // stays on the right.
    if (!m.is_constant(a) && !m.is_constant(b)) {
      std::swap(a, b);
      switch (pr) {
        case dxil::Pred::ISgt: pr = dxil::Pred::ISlt; break;
        case dxil::Pred::ISlt: pr = dxil::Pred::ISgt; break;
        case dxil::Pred::ISge: pr = dxil::Pred::ISle; break;
        case dxil::Pred::ISle: pr = dxil::Pred::ISge; break;
        case dxil::Pred::IUgt: pr = dxil::Pred::IUlt; break;
        case dxil::Pred::IUlt: pr = dxil::Pred::IUgt; break;
        case dxil::Pred::IUge: pr = dxil::Pred::IUle; break;
        case dxil::Pred::IUle: pr = dxil::Pred::IUge; break;
        default: break;
      }
    }
    scc = mark(m.cmp(pr, a, b), true);
    return true;
  }

  // Bits [o, o + w) of a: unsigned, or sign-extended; as HLSL writes it (shifts and a mask).
  Value bitfield(Value a, uint32_t o, uint32_t w, bool sign) {
    if (w == 0 || o + w > 32) {
      fail("a bit field of width " + std::to_string(w) + " at " + std::to_string(o));
      return kNone;
    }
    if (sign) {
      const Value l = o + w == 32 ? a : shift(dxil::Bin::Shl, a, m.u32(32 - o - w));
      return w == 32 ? l : shift(dxil::Bin::AShr, l, m.u32(32 - w));
    }
    const Value l = o ? shift(dxil::Bin::LShr, a, m.u32(o)) : a;
    return o + w == 32 ? l : m.and_(l, m.u32(w == 32 ? 0xFFFFFFFFu : (1u << w) - 1u));
  }

  bool smem(const rd::Instruction& x, std::string_view name) {
    const uint32_t base = x.field(Field::SBASE) * 2, dst = x.field(Field::SDATA), count = count_of(name);
    const int32_t imm = static_cast<int32_t>(x.field(Field::OFFSET) << 11) >> 11;
    const uint32_t soff = x.field(Field::SOFFSET);
    if (name.starts_with("s_load_dword")) {
      if (soff != kNull) return fail(std::string(name) + " with a register offset");
      // Copies: the load may write over its own address (s_load_dwordx4 s[0:3], s[2:3]).
      const S lo = s[base];
      const S hi = s[base + 1];
      uint32_t c = 1;
      const bool hi_ok = (hi.kind == SKind::TableHi && hi.a == lo.a) || (hi.kind == SKind::Value && constant(hi.v, c) && c == 0);
      if (lo.kind != SKind::TableLo || !hi_ok) {
        return fail(std::string(name) + " from s[" + std::to_string(base) + ":" + std::to_string(base + 1) + "] (not a root table)");
      }
      if (imm < 0 || imm % 4) return fail(std::string(name) + " at offset " + std::to_string(imm));
      // Descriptors from a root table: which used resource each dword belongs to.
      for (uint32_t k = 0; k < count; ++k) {
        const uint32_t at = static_cast<uint32_t>(imm) / 4 + k;
        bool found = false;
        for (uint32_t u = 0; u < p.used.size() && !found; ++u) {
          const UsedResource& r = p.used[u];
          if (r.slot == lo.a && r.root == 3 && at >= r.table_offset && at < r.table_offset + r.regs) {
            s[dst + k] = {SKind::Desc, kNone, u, at - r.table_offset};
            found = true;
          }
        }
        if (!found) return fail("a table load (parameter " + std::to_string(lo.a) + ", dword " + std::to_string(at) + ") no used resource names");
      }
      return true;
    }
    if (!name.starts_with("s_buffer_load_dword")) return fail(std::string(name));
    uint32_t index = 0;
    if (!descriptor(base, 4, index)) return false;
    // The register offset: a value the code made (or none).
    Value off = kNone;
    if (soff != kNull) {
      if (!source(soff, x, off)) return false;
      uint32_t c = 0;
      if (constant(off, c) && c == 0) off = kNone;
    }
    std::vector<Value> words;
    const uint8_t kind = p.used[index].kind;
    const uint32_t res_kind = kind_of(index);
    if (res_kind == 0) return false;
    if (kind == 2) {
      // A CBV: rows of 16 bytes. A register offset must be a whole number of rows (x << 4 or
      // more), read back as the row index it was made from.
      Value row_base = kNone;
      if (off != kNone) {
        const auto it = shifted.find(off);
        if (it == shifted.end() || it->second.second < 4) return fail(std::string(name) + " at a register offset not a whole number of rows");
        row_base = it->second.second == 4 ? it->second.first : shift(dxil::Bin::Shl, it->second.first, m.u32(it->second.second - 4));
      }
      for (uint32_t k = 0; k < count; ++k) {
        const uint32_t at = static_cast<uint32_t>(imm) + 4 * k;
        const Value h = use(index, dxil::ResourceKind::CBuffer);
        if (h == kNone) return false;
        const Value row = row_base == kNone ? m.u32(at / 16) : (at / 16 ? m.add(row_base, m.u32(at / 16)) : row_base);
        words.push_back(m.extract(cb_row(h, row), (at % 16) / 4));
      }
    } else if (kind == 0 && res_kind == static_cast<uint32_t>(dxil::ResourceKind::RawBuffer)) {
      // A ByteAddressBuffer read at a uniform address: up to four dwords a load.
      for (uint32_t k = 0; k < count; k += 4) {
        const uint32_t n = std::min(4u, count - k);
        const Value h = use(index, dxil::ResourceKind::RawBuffer);
        if (h == kNone) return false;
        const uint32_t at = static_cast<uint32_t>(imm) + 4 * k;
        Value address = off == kNone ? m.u32(at) : (at ? m.add(off, m.u32(at)) : off);
        const Value rr = m.raw_load(m.i32(), h, address, (1u << n) - 1u, 4);
        for (uint32_t j = 0; j < n; ++j) words.push_back(m.extract(rr, j));
      }
    } else if (kind == 0 && res_kind == static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
      // A StructuredBuffer read at a uniform element: the console compiler's byte address is
      // element * stride + offset; read back as the element (a constant divided out, or the
      // register offset's shift or multiply by the stride) and the offset in it. Loads of up to
      // four dwords within an element (DXC's: a member or a vector each; the back end merges).
      const uint32_t stride = p.used[index].stride;
      if (stride == 0 || stride % 4) return fail(std::string(name) + " from a structured buffer of stride " + std::to_string(stride));
      Value element = kNone;
      if (off != kNone) {
        Value a, b;
        uint32_t c = 0;
        const auto it = shifted.find(off);
        if (it != shifted.end() && it->second.second < 32 && (1u << it->second.second) == stride) {
          element = it->second.first;
        } else if (bin_of(off, dxil::Bin::Mul, a, b) && ((constant(b, c) && c == stride) || (constant(a, c) && c == stride))) {
          element = constant(b, c) && c == stride ? a : b;
        } else if (stride == 4 || stride == 1) {
          return fail(std::string(name) + " at a register offset (structured, stride " + std::to_string(stride) + ")");
        } else {
          return fail(std::string(name) + " at a register offset not a whole number of elements");
        }
      }
      if (imm < 0) return fail(std::string(name) + " at offset " + std::to_string(imm));
      for (uint32_t k = 0; k < count;) {
        const uint32_t at = static_cast<uint32_t>(imm) + 4 * k;
        const uint32_t in_element = at % stride, first = at / stride;
        const uint32_t n = std::min({4u, count - k, (stride - in_element) / 4});
        Value e = element == kNone ? m.u32(first) : first ? m.add(element, m.u32(first)) : element;
        const Value h = use(index, dxil::ResourceKind::StructuredBuffer);
        if (h == kNone) return false;
        const Value rr = m.raw_load(m.i32(), h, e, (1u << n) - 1u, 4, m.u32(in_element));
        for (uint32_t j = 0; j < n; ++j) words.push_back(m.extract(rr, j));
        k += n;
      }
    } else {
      return fail(std::string(name) + " from a resource of class " + std::to_string(kind) + ", kind " + std::to_string(res_kind));
    }
    for (uint32_t k = 0; k < count; ++k) {
      if (!set_scalar(dst + k, words[k])) return false;
    }
    return true;
  }

  // ---- vector instructions ----

  // VOP operands: src0 (9 bits), src1 (VOP2 / VOPC: a VGPR; VOP3: 9 bits), src2 (VOP3).
  bool vop_sources(const rd::Instruction& x, Value* out, int n) {
    last_uniform = true;
    if (x.encoding == rd::Encoding::Vop3) {
      const Field f[] = {Field::SRC0, Field::SRC1, Field::SRC2};
      for (int k = 0; k < n; ++k) {
        if (!source(x.field(f[k]), x, out[k])) return false;
        last_uniform = last_uniform && uniform(out[k]);
      }
      return true;
    }
    if (n > 2) return fail("three sources outside VOP3");
    if (!source(x.field(Field::SRC0), x, out[0])) return false;
    last_uniform = uniform(out[0]);
    if (n > 1) {
      const uint32_t r = x.field(Field::VSRC1);
      out[1] = v[r];
      if (out[1] == kNone) return fail("v" + std::to_string(r) + " read before written");
      last_uniform = last_uniform && uniform(out[1]);
    }
    return true;
  }

  // VOP3's float input modifiers on source k (|x| then -x).
  Value fmod(const rd::Instruction& x, int k, Value f) {
    if (x.encoding != rd::Encoding::Vop3) return f;
    if ((x.field(Field::ABS) >> k) & 1) f = dx_f32(6, {f});  // FAbs
    if ((x.field(Field::NEG) >> k) & 1) f = m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), f);
    return f;
  }

  bool write_v(const rd::Instruction& x, Value r, bool is_float) {
    if (is_float && x.encoding == rd::Encoding::Vop3) {
      if (x.field(Field::OMOD)) return fail("an output modifier");
      if (x.field(Field::CLAMP)) r = dx_f32(7, {r});  // Saturate
    }
    v[x.field(Field::VDST)] = mark(is_float ? i32(r) : r, last_uniform);
    return true;
  }

  bool valu(const rd::Instruction& x, std::string_view name) {
    if (x.form != rd::Form::Plain) return fail(std::string(name) + " in SDWA or DPP form");
    if (name == "v_writelane_b32" || name == "v_readlane_b32") return lane_spill(x, name);
    if (x.encoding == rd::Encoding::Vopc || name.starts_with("v_cmp")) return compare(x, name);
    Value a[3];
    struct Int2 {
      const char* name;
      dxil::Bin op;
      bool swap;
    };
    static const Int2 int2[] = {
        {"v_add_nc_u32", dxil::Bin::Add, false}, {"v_sub_nc_u32", dxil::Bin::Sub, false}, {"v_subrev_nc_u32", dxil::Bin::Sub, true},
        {"v_and_b32", dxil::Bin::And, false},    {"v_or_b32", dxil::Bin::Or, false},      {"v_xor_b32", dxil::Bin::Xor, false},
        {"v_mul_lo_u32", dxil::Bin::Mul, false},
        // 24-bit multiplies: the compiler proved both operands fit; the multiply it came from.
        {"v_mul_u32_u24", dxil::Bin::Mul, false},
    };
    for (const Int2& o : int2) {
      if (name == o.name) {
        if (!vop_sources(x, a, 2)) return false;
        if (o.op == dxil::Bin::Add) return write_v(x, add(a[0], a[1]), false);
        return write_v(x, o.swap ? m.bin(o.op, a[1], a[0]) : m.bin(o.op, a[0], a[1]), false);
      }
    }
    if (name == "v_lshlrev_b32" || name == "v_lshrrev_b32" || name == "v_ashrrev_i32") {
      if (!vop_sources(x, a, 2)) return false;
      const dxil::Bin op = name == "v_lshlrev_b32" ? dxil::Bin::Shl : name == "v_lshrrev_b32" ? dxil::Bin::LShr : dxil::Bin::AShr;
      return write_v(x, shift(op, a[1], a[0]), false);
    }
    if (name == "v_mov_b32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, a[0], false);
    }
    if (name == "v_readfirstlane_b32") {
      // A value into a scalar register: as it is when every lane has it, else the first lane's.
      if (!vop_sources(x, a, 1)) return false;
      const Value r = last_uniform ? a[0] : m.dx_call(118, "waveReadLaneFirst", m.i32(), m.i32(), {m.i32()}, dxil::Attr::None, {a[0]});
      return set_scalar(x.field(Field::VDST), r);
    }
    struct Int1 {
      const char* name;
      uint32_t opcode;
      const char* klass;
    };
    static const Int1 int1[] = {{"v_bfrev_b32", 30, "unary"}, {"v_bcnt_u32_b32", 31, "unaryBits"}, {"v_ffbl_b32", 32, "unaryBits"}};
    for (const Int1& o : int1) {
      if (name == o.name) {
        if (!vop_sources(x, a, name == "v_bcnt_u32_b32" ? 2 : 1)) return false;
        Value r = dx_i32(o.opcode, o.klass, {a[0]});
        if (name == "v_bcnt_u32_b32") {
          uint32_t c = 1;
          if (!constant(a[1], c) || c != 0) r = m.add(r, a[1]);
        }
        return write_v(x, r, false);
      }
    }
    static const std::pair<const char*, uint32_t> minmax[] = {
        {"v_max_i32", 37}, {"v_min_i32", 38}, {"v_max_u32", 39}, {"v_min_u32", 40}};
    for (const auto& [n, op] : minmax) {
      if (name == n) {
        if (!vop_sources(x, a, 2)) return false;
        return write_v(x, dx_i32(op, "binary", {a[0], a[1]}), false);
      }
    }
    if (name == "v_not_b32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, m.xor_(a[0], m.u32(0xFFFFFFFFu)), false);
    }
    if (name == "v_bfe_u32" || name == "v_bfe_i32") {
      if (!vop_sources(x, a, 3)) return false;
      uint32_t o = 0, w = 0;
      if (!constant(a[1], o) || !constant(a[2], w)) return fail(std::string(name) + " with a variable field");
      const Value r = bitfield(a[0], o & 31, w & 31, name == "v_bfe_i32");
      return r != kNone && write_v(x, r, false);
    }
    if (name.starts_with("v_cvt_f32_ubyte")) {
      // Byte n of a, as a float: shifts and a mask (as HLSL writes them), then the conversion.
      if (!vop_sources(x, a, 1)) return false;
      const uint32_t n = static_cast<uint32_t>(name.back() - '0');
      const Value b = bitfield(a[0], 8 * n, 8, false);
      return b != kNone && write_v(x, m.cast(dxil::Cast::UiToFp, b, m.f32()), true);
    }
    if (name == "v_lshl_add_u32" || name == "v_add_lshl_u32" || name == "v_lshl_or_b32" || name == "v_and_or_b32" ||
        name == "v_or3_b32" || name == "v_add3_u32" || name == "v_xad_u32" || name == "v_mad_u32_u24") {
      if (!vop_sources(x, a, 3)) return false;
      Value r;
      if (name == "v_lshl_add_u32") r = add(shift(dxil::Bin::Shl, a[0], a[1]), a[2]);
      else if (name == "v_add_lshl_u32") r = shift(dxil::Bin::Shl, m.add(a[0], a[1]), a[2]);
      else if (name == "v_lshl_or_b32") r = m.or_(shift(dxil::Bin::Shl, a[0], a[1]), a[2]);
      else if (name == "v_and_or_b32") r = m.or_(m.and_(a[0], a[1]), a[2]);
      else if (name == "v_or3_b32") r = m.or_(m.or_(a[0], a[1]), a[2]);
      else if (name == "v_add3_u32") r = m.add(m.add(a[0], a[1]), a[2]);
      else if (name == "v_mad_u32_u24") r = add(m.mul(a[0], a[1]), a[2]);
      else r = m.add(m.xor_(a[0], a[1]), a[2]);
      return write_v(x, r, false);
    }
    if (name == "v_cndmask_b32") {
      if (!vop_sources(x, a, 2)) return false;
      Value bit;
      if (!mask(x.encoding == rd::Encoding::Vop3 ? x.field(Field::SRC2) : kVcc, bit)) return false;
      last_uniform = last_uniform && uniform(bit);
      if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::ABS) || x.field(Field::NEG))) {
        return write_v(x, m.select(bit, i32(fmod(x, 1, f32(a[1]))), i32(fmod(x, 0, f32(a[0])))), false);
      }
      return write_v(x, m.select(bit, a[1], a[0]), false);
    }
    // Float operations: see lift.h for which flags each carries.
    struct F2 {
      const char* name;
      dxil::Bin op;
      bool swap;
      uint32_t flags;
    };
    static const F2 f2[] = {
        // An add is fast as DXC writes one unless `precise` (the code is the same either way).
        {"v_add_f32", dxil::Bin::Add, false, dxil::kFastMath},
        {"v_sub_f32", dxil::Bin::Sub, false, dxil::kFastMath},
        {"v_subrev_f32", dxil::Bin::Sub, true, dxil::kFastMath},
        {"v_mul_f32", dxil::Bin::Mul, false, 0},
        {"v_mul_legacy_f32", dxil::Bin::Mul, false, dxil::kFastMath},
    };
    for (const F2& o : f2) {
      if (name == o.name) {
        if (!vop_sources(x, a, 2)) return false;
        const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1]));
        return write_v(x, o.swap ? m.bin(o.op, p1, p0, o.flags) : m.bin(o.op, p0, p1, o.flags), true);
      }
    }
    // dx.op: FMax 35, FMin 36, FMad 46, Exp 21, Frc 22, Log 23, Sqrt 24, Rsqrt 25, Round_ne 26,
    // Round_ni 27, Round_pi 28, Round_z 29.
    struct FCall {
      const char* name;
      uint32_t opcode;
      int args;
    };
    static const FCall calls[] = {
        {"v_max_f32", 35, 2},  {"v_min_f32", 36, 2},  {"v_fma_f32", 46, 3},   {"v_exp_f32", 21, 1},   {"v_log_f32", 23, 1},
        {"v_sqrt_f32", 24, 1}, {"v_rsq_f32", 25, 1},  {"v_fract_f32", 22, 1}, {"v_rndne_f32", 26, 1}, {"v_floor_f32", 27, 1},
        {"v_ceil_f32", 28, 1}, {"v_trunc_f32", 29, 1},
    };
    for (const FCall& o : calls) {
      if (name == o.name) {
        if (!vop_sources(x, a, o.args)) return false;
        std::vector<Value> args;
        for (int k = 0; k < o.args; ++k) args.push_back(fmod(x, k, f32(a[k])));
        return write_v(x, dx_f32(o.opcode, args), true);
      }
    }
    if (name == "v_fmac_f32" || name == "v_mac_f32") {
      if (!vop_sources(x, a, 2)) return false;
      const Value acc = v[x.field(Field::VDST)];
      if (acc == kNone) return fail(std::string(name) + " into an unwritten register");
      last_uniform = last_uniform && uniform(acc);
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1]));
      // Fused: FMad (the compiler fuses it); not fused: a flagless multiply and add.
      if (name == "v_fmac_f32") return write_v(x, dx_f32(46, {p0, p1, f32(acc)}), true);
      return write_v(x, m.bin(dxil::Bin::Add, m.bin(dxil::Bin::Mul, p0, p1), f32(acc)), true);
    }
    if (name == "v_mad_f32") {
      if (!vop_sources(x, a, 3)) return false;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1])), p2 = fmod(x, 2, f32(a[2]));
      return write_v(x, m.bin(dxil::Bin::Add, m.bin(dxil::Bin::Mul, p0, p1), p2), true);
    }
    if (name == "v_med3_f32") {
      if (!vop_sources(x, a, 3)) return false;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1])), p2 = fmod(x, 2, f32(a[2]));
      if (form == LiftForm::Console) return write_v(x, xbox_call(kMed3F32, m.f32(), {p0, p1, p2}), true);
      // The median of the three: max(min(a, b), min(max(a, b), c)).
      return write_v(x, dx_f32(35, {dx_f32(36, {p0, p1}), dx_f32(36, {dx_f32(35, {p0, p1}), p2})}), true);
    }
    if (name == "v_rcp_f32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, m.bin(dxil::Bin::SDiv, m.f32c(1.0f), fmod(x, 0, f32(a[0]))), true);  // fdiv
    }
    if (name == "v_cvt_f32_u32" || name == "v_cvt_f32_i32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, m.cast(name == "v_cvt_f32_u32" ? dxil::Cast::UiToFp : dxil::Cast::SiToFp, a[0], m.f32()), true);
    }
    if (name == "v_cvt_u32_f32" || name == "v_cvt_i32_f32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, m.cast(name == "v_cvt_u32_f32" ? dxil::Cast::FpToUi : dxil::Cast::FpToSi, fmod(x, 0, f32(a[0])), m.i32()),
                     false);
    }
    return fail(std::string(name));
  }

  bool compare(const rd::Instruction& x, std::string_view name) {
    // v_cmp_<op>_<type>: the lane's bit into VCC (VOPC) or SDST (VOP3); v_cmpx_<op>_<type>:
    // EXEC narrowed to it (an if: GFX10 writes only EXEC).
    const bool cmpx = name.starts_with("v_cmpx_");
    const size_t at = cmpx ? 7 : 6;
    const size_t u1 = name.find('_', at);
    if (u1 == std::string_view::npos) return fail(std::string(name));
    const std::string_view op = name.substr(at, u1 - at), type = name.substr(u1 + 1);
    Value a[2];
    if (!vop_sources(x, a, 2)) return false;
    dxil::Pred pr;
    const bool fl = type == "f32";
    if (fl) {
      static const std::pair<const char*, dxil::Pred> fp[] = {
          {"lt", dxil::Pred::FOlt},  {"eq", dxil::Pred::FOeq},  {"le", dxil::Pred::FOle},  {"gt", dxil::Pred::FOgt},
          {"lg", dxil::Pred::FOne},  {"ge", dxil::Pred::FOge},  {"o", dxil::Pred::FOrd},   {"u", dxil::Pred::FUno},
          {"nge", dxil::Pred::FUlt}, {"nlg", dxil::Pred::FUeq}, {"ngt", dxil::Pred::FUle}, {"nle", dxil::Pred::FUgt},
          {"neq", dxil::Pred::FUne}, {"nlt", dxil::Pred::FUge},
      };
      const auto it = std::find_if(std::begin(fp), std::end(fp), [&](const auto& e) { return op == e.first; });
      if (it == std::end(fp)) return fail(std::string(name));
      pr = it->second;
    } else if (type == "u32" || type == "i32") {
      const bool sg = type == "i32";
      if (op == "lt") pr = sg ? dxil::Pred::ISlt : dxil::Pred::IUlt;
      else if (op == "le") pr = sg ? dxil::Pred::ISle : dxil::Pred::IUle;
      else if (op == "gt") pr = sg ? dxil::Pred::ISgt : dxil::Pred::IUgt;
      else if (op == "ge") pr = sg ? dxil::Pred::ISge : dxil::Pred::IUge;
      else if (op == "eq") pr = dxil::Pred::IEq;
      else if (op == "ne") pr = dxil::Pred::INe;
      else return fail(std::string(name));
    } else {
      return fail(std::string(name));
    }
    const Value bit = mark(fl ? m.cmp(pr, fmod(x, 0, f32(a[0])), fmod(x, 1, f32(a[1]))) : m.cmp(pr, a[0], a[1]), last_uniform);
    if (cmpx) {
      return write_exec([&](Value& e) {
        Value ex;
        if (!mask(kExecLo, ex)) return false;
        e = b_op('a', ex, bit);
        return true;
      });
    }
    const uint32_t dst = x.encoding == rd::Encoding::Vop3 ? x.field(Field::SDST) : kVcc;
    if (dst == kExecLo) return fail(std::string(name) + " into EXEC (control flow)");
    set_mask(dst, mark(bit, last_uniform));
    return true;
  }

  bool mubuf(const rd::Instruction& x, std::string_view name) {
    const bool idxen = x.field(Field::IDXEN) != 0, offen = x.field(Field::OFFEN) != 0;
    const uint32_t vaddr = x.field(Field::VADDR), vdata = x.field(Field::VDATA), rsrc = x.field(Field::SRSRC) * 4;
    const uint32_t imm = x.field(Field::OFFSET), soff = x.field(Field::SOFFSET);
    if (x.field(Field::LDS) || x.field(Field::TFE)) return fail(std::string(name) + " with LDS or TFE");
    uint32_t index = 0;
    if (!descriptor(rsrc, 4, index)) return false;
    Value so;
    if (!source(soff, x, so)) return false;
    uint32_t so_c = 1;
    const bool so_zero = constant(so, so_c) && so_c == 0;
    const bool format = name.find("_format_") != std::string_view::npos;
    // 16-bit elements (two to a register): types the lift does not make yet.
    if (name.find("_d16") != std::string_view::npos) return fail(std::string(name) + " (16-bit elements)");
    const bool store = name.starts_with("buffer_store");
    const uint32_t comps = count_of(name);
    const auto vreg = [&](uint32_t r, Value& out) {
      out = v[r];
      return out != kNone || fail("v" + std::to_string(r) + " read before written");
    };
    if (format && idxen && !offen) {
      // A typed buffer (Buffer, RWBuffer): the element at the index.
      if (imm != 0 || !so_zero) return fail(std::string(name) + " with an offset into the element");
      Value at;
      if (!vreg(vaddr, at)) return false;
      const Value h = use(index, dxil::ResourceKind::TypedBuffer);
      if (h == kNone) return false;
      if (store) {
        if (comps != 4) return fail(std::string(name) + " (a store of fewer components)");
        std::vector<Value> vals(4);
        for (uint32_t k = 0; k < 4; ++k) {
          if (!vreg(vdata + k, vals[k])) return false;
          vals[k] = f32(vals[k]);
        }
        m.buffer_store(h, at, vals, 15);
        wrote();
        return true;
      }
      const Value rr = m.buffer_load(m.f32(), h, at);
      for (uint32_t k = 0; k < comps; ++k) v[vdata + k] = mark(i32(m.extract(rr, k)), uniform(at));
      return true;
    }
    if (format) return fail(std::string(name) + (idxen ? " idxen" : "") + (offen ? " offen" : ""));
    if (!name.starts_with("buffer_store_dword") && !name.starts_with("buffer_load_dword")) return fail(std::string(name));
    // Raw (ByteAddressBuffer: a byte address) or structured (StructuredBuffer: an element and
    // a byte in it): dwords.
    const bool structured = idxen;
    const uint32_t kind = kind_of(index);
    if (kind == 0) return false;
    const auto want = structured ? dxil::ResourceKind::StructuredBuffer : dxil::ResourceKind::RawBuffer;
    if (kind != static_cast<uint32_t>(want)) {
      return fail(std::string(name) + (structured ? " idxen" : "") + " on PSV0 kind " + std::to_string(kind));
    }
    Value element = kNone, at = kNone;
    if (structured) {
      if (!vreg(vaddr, element)) return false;
      if (offen && !vreg(vaddr + 1, at)) return false;
    } else if (offen) {
      if (!vreg(vaddr, at)) return false;
    }
    if (at == kNone) at = m.u32(imm);
    else if (imm) at = m.add(at, m.u32(imm));
    if (!so_zero) at = m.add(at, so);
    const Value h = use(index, want);
    if (h == kNone) return false;
    const bool addr_uniform = uniform(at) && (element == kNone || uniform(element));
    if (store) {
      std::vector<Value> vals(comps);
      // (A structured buffer's stores are not merged: 0507a09e's dwordx2 of immediates was one.)
      bool immediates = comps > 1 && !structured;
      for (uint32_t k = 0; k < comps; ++k) {
        if (!vreg(vdata + k, vals[k])) return false;
        immediates = immediates && v_imm[vdata + k];
      }
      if (immediates) {
        // Single dword stores, merged: one each, in address order (each its own call, so a
        // ByteAddressBuffer's annotation each).
        for (uint32_t k = 0; k < comps; ++k) {
          const Value hk = k == 0 ? h : use(index, want);
          uint32_t c = 0;
          const Value ak = k == 0 ? at : constant(at, c) ? m.u32(c + 4 * k) : m.add(at, m.u32(4 * k));
          m.raw_store(hk, ak, {vals[k]}, 4);
        }
      } else if (structured) {
        m.raw_store(h, element, vals, 4, at);
      } else {
        m.raw_store(h, at, vals, 4);
      }
      wrote();
      return true;
    }
    const Value rr = structured ? m.raw_load(m.i32(), h, element, (1u << comps) - 1u, 4, at) : m.raw_load(m.i32(), h, at, (1u << comps) - 1u, 4);
    for (uint32_t k = 0; k < comps; ++k) v[vdata + k] = mark(m.extract(rr, k), addr_uniform);
    return true;
  }

  // A branch forward (backwards: a loop, not lifted yet). `next`: the offset after it.
  void go_to(size_t target) {
    targets[target].in.push_back({m.current(), capture()});
    m.br(block_at(target));
    reachable = false;
  }
  bool branch(const rd::Instruction& x, std::string_view name, size_t next) {
    const int64_t to = static_cast<int64_t>(next) + static_cast<int16_t>(x.field(Field::SIMM16));
    if (to < static_cast<int64_t>(next)) return fail(std::string(name) + " backwards (a loop: not lifted yet)");
    const size_t target = static_cast<size_t>(to);
    pos = next;  // a block made here starts after the branch
    if (name == "s_branch") {
      go_to(target);
      return true;
    }
    if (name == "s_cbranch_execz" || name == "s_cbranch_execnz") {
      // A thread whose EXEC bit is set never takes execz and always takes execnz. Under a
      // narrowed EXEC, execz is where the threads left out go: the paths split here.
      if (name == "s_cbranch_execnz") {
        if (!exec_true()) return fail("s_cbranch_execnz under a partial EXEC");
        go_to(target);
        return true;
      }
      if (exec_true()) return true;
      Region r = split();
      targets[target].in.push_back({r.from, r.skip, r.cond, r.id});
      close_branch(r, block_at(target));
      return true;
    }
    Value c = kNone;
    if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1") {
      if (scc == kNone) return fail(std::string(name) + " on an SCC the lifter does not know");
      c = name == "s_cbranch_scc1" ? scc : b_not(scc);
    } else if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
      // Whether any lane's VCC bit is set: the lane's own bit where it is the same in every lane.
      Value bit;
      if (!mask(kVcc, bit)) return false;
      if (!uniform(bit)) return fail(std::string(name) + " on a VCC that differs between lanes");
      c = name == "s_cbranch_vccnz" ? bit : b_not(bit);
    } else {
      return fail(std::string(name));
    }
    bool k;
    if (known(c, k)) {
      if (k) go_to(target);
      return true;
    }
    // The way on is the branch's true side (DXC's `if`: the console compiler lays the true side
    // out first, the branch jumping past it).
    const dxil::Block here = m.current();
    targets[target].in.push_back({here, capture()});
    const dxil::Block on = new_block(here);
    m.cond_br(b_not(c), on, block_at(target));
    m.at(on);
    return true;
  }

  bool run() {
    idom.assign(1, 0);  // the entry
    if (!start()) return false;
    size_t i = 0;
    while (i < code.size()) {
      if (!arrive(i)) return fail("dword " + std::to_string(i) + ": " + error);
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return fail("undecodable at dword " + std::to_string(i));
      const std::string_view name = x.info->name;
      const size_t here = i;
      pos = here;
      i += x.dwords;
      if (!reachable) continue;  // after an unconditional branch: no path here
      if (name == "s_endpgm") {
        // Regions no s_cbranch_execz bound end here too; the program may go on past it (other
        // paths' code), until no branch goes further.
        while (!open.empty()) {
          if (!join_open_region()) return fail("dword " + std::to_string(here) + ": " + error);
        }
        m.ret();
        reachable = false;
        if (targets.empty()) return true;
        continue;
      }
      if (x.info->flags & rd::kBranch) {
        if (!branch(x, name, i)) return fail("dword " + std::to_string(here) + ": " + error);
        continue;
      }
      // Waiting for the stores to land: a memory fence, DeviceMemoryBarrier() (DXIL barrier
      // mode 2, UAV fence global: `s_waitcnt vmcnt(0) lgkmcnt(0)`, `s_waitcnt_vscnt null, 0`;
      // with no group shared memory AllMemoryBarrier(), 2 | 8, is the same code). The console
      // compiler waits on stores for nothing else.
      if (name == "s_waitcnt_vscnt") {
        if (x.field(Field::SDST) != kNull || x.field(Field::SIMM16) != 0) {
          error = "dword " + std::to_string(here) + ": s_waitcnt_vscnt with a count";
          return false;
        }
        m.dx_call(80, "barrier", kNone, m.void_type(), {m.i32()}, dxil::Attr::NoDuplicate, {m.u32(2)});
        wrote();
        continue;
      }
      // The program's first two instructions (v_nop in VOP3 form: the GDK's v_nop_xbox_data) hold
      // the DXIL's hash; the rest of these only time the hardware.
      if (name == "v_nop" || name == "s_inst_prefetch" || name == "s_nop" || name.starts_with("s_waitcnt") ||
          name == "s_clause" || name == "s_code_end") {
        continue;
      }
      // Vector work under a narrowed EXEC: the paths split (a region, until EXEC is widened).
      const bool vector = x.encoding == rd::Encoding::Vop1 || x.encoding == rd::Encoding::Vop2 || x.encoding == rd::Encoding::Vop3 ||
                          x.encoding == rd::Encoding::Vopc || x.encoding == rd::Encoding::Mubuf;
      // (Lane moves are scalar work: they ignore EXEC.)
      const bool lanes = name == "v_writelane_b32" || name == "v_readlane_b32";
      if (vector && !lanes && !name.starts_with("v_cmpx") && !exec_true()) open.push_back(split());
      bool ok = false;
      const std::array<Value, 256> before = v;
      const std::array<S, 128> s_before = s;
      switch (x.encoding) {
        case rd::Encoding::Sop1: ok = sop1(x, name); break;
        case rd::Encoding::Sop2: ok = sop2(x, name); break;
        case rd::Encoding::Sopk: ok = sopk(x, name); break;
        case rd::Encoding::Sopc: ok = sopc(x, name); break;
        case rd::Encoding::Smem: ok = smem(x, name); break;
        case rd::Encoding::Vop1:
        case rd::Encoding::Vop2:
        case rd::Encoding::Vop3:
        case rd::Encoding::Vopc: ok = valu(x, name); break;
        case rd::Encoding::Mubuf: ok = mubuf(x, name); break;
        default: ok = fail(std::string(name) + " (" + rd::encoding_name(x.encoding) + ")"); break;
      }
      if (!ok) {
        error = "dword " + std::to_string(here) + ": " + error;
        return false;
      }
      // The scalar registers written inside the open regions (also with the value they held).
      if (!open.empty()) {
        std::array<bool, 128> wrote{};
        for (size_t r = 0; r < s.size(); ++r) {
          wrote[r] = s[r].kind != s_before[r].kind || s[r].v != s_before[r].v || s[r].a != s_before[r].a || s[r].b != s_before[r].b;
        }
        if (x.encoding == rd::Encoding::Sop1 || x.encoding == rd::Encoding::Sop2 || x.encoding == rd::Encoding::Sopk) {
          const uint32_t d = x.field(Field::SDST);
          if (d < s.size()) wrote[d] = true;
          if (d + 1 < s.size() && name.find("64") != std::string_view::npos) wrote[d + 1] = true;
        }
        for (Region& r : open) {
          for (size_t k = 0; k < s.size(); ++k) r.dirty[k] = r.dirty[k] || wrote[k];
        }
      }
      // Which VGPRs a v_mov set from an immediate (not through a scalar register).
      for (size_t r = 0; r < v.size(); ++r) {
        if (v[r] != before[r]) v_imm[r] = false;
      }
      if (name == "v_mov_b32") {
        const uint32_t src = x.field(Field::SRC0);
        v_imm[x.field(Field::VDST)] = (src >= 128 && src <= 208) || (src >= 240 && src <= 248) || src == kLiteral;
      }
    }
    return fail(targets.empty() ? "no s_endpgm" : "a branch past the program's end");
  }
};

uint32_t rd32(std::span<const uint8_t> d, size_t at) {
  uint32_t v = 0;
  if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4);
  return v;
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int k = 0; k < 4; ++k) b.push_back(static_cast<uint8_t>(v >> (8 * k)));
}

void set32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
  for (int k = 0; k < 4; ++k) b[at + k] = static_cast<uint8_t>(v >> (8 * k));
}

}  // namespace

// PSV0 (DxilPipelineStateValidation.h): u32 runtime info size, the info (PSVRuntimeInfo0..3:
// stage data, wave lanes, then the stage, signature counts, thread group, the entry's name),
// u32 resource count, u32 entry size, the entries (type, space, lower, upper; then kind and
// flags from version 2), then the string table (u32 size, the strings).
bool read_psv0(std::span<const uint8_t> d, LiftInfo& out, std::string& error) {
  out = {};
  const uint32_t info_size = rd32(d, 0);
  size_t at = 4 + static_cast<size_t>(info_size);
  if (info_size < 24 || at + 4 > d.size()) {
    error = "PSV0 too short";
    return false;
  }
  if (info_size >= 48) {
    for (int k = 0; k < 3; ++k) out.threads[k] = rd32(d, 4 + 36 + 4 * k);
  }
  const uint32_t count = rd32(d, at);
  at += 4;
  if (count) {
    const uint32_t size = rd32(d, at);
    at += 4;
    if (size < 16 || at + static_cast<size_t>(size) * count > d.size()) {
      error = "PSV0 resources past the part";
      return false;
    }
    for (uint32_t k = 0; k < count; ++k, at += size) {
      LiftResource r;
      r.type = rd32(d, at);
      r.space = rd32(d, at + 4);
      r.lo = rd32(d, at + 8);
      r.hi = rd32(d, at + 12);
      r.kind = size >= 24 ? rd32(d, at + 16) : 0;
      out.resources.push_back(r);
    }
  }
  if (info_size >= 52 && at + 4 <= d.size()) {
    const uint32_t strings = rd32(d, at);
    const size_t base = at + 4;
    const uint32_t name = rd32(d, 4 + 48);
    if (base + strings <= d.size() && name < strings) {
      const char* p = reinterpret_cast<const char*>(d.data() + base + name);
      out.entry.assign(p, strnlen(p, strings - name));
    }
  }
  return true;
}

bool lift_root_signature(const NativeProgram& program, const LiftInfo& info, LiftRootSignature& out, std::string& error) {
  out = {};
  // D3D12's range types from the console's classes (0 SRV, 1 sampler, 2 CBV, 3 UAV).
  static const uint8_t range_type[] = {0, 3, 2, 1};
  uint32_t slots = 0, spare_space = 1000;
  for (const RootArrival& r : program.root_layout) {
    if (r.root == 5) out.resource_heap = true;
    if (r.root == 6) out.sampler_heap = true;
    if (r.root == 4) {
      LiftSampler sm{r.base_register, spare_space++};
      for (const UsedResource& u : program.used) {
        const LiftResource* p = u.root == 4 && u.reg == r.base_register ? psv_for(info, 1, u.reg) : nullptr;
        if (p) sm.space = p->space;
      }
      out.static_samplers.push_back(sm);
      continue;
    }
    if (r.root == 2 || r.root > 6) {
      error = "root type " + std::to_string(r.root);
      return false;
    }
    if (r.root <= 3) slots = std::max<uint32_t>(slots, r.slot + 1u);
  }
  out.parameters.resize(slots);
  std::vector<bool> seen(slots, false);
  for (const RootArrival& r : program.root_layout) {
    if (r.root > 3) continue;
    LiftParameter& prm = out.parameters[r.slot];
    // The used resource at this place, and what PSV0 says of it.
    const UsedResource* used = nullptr;
    for (const UsedResource& u : program.used) {
      if (u.slot == r.slot && u.root == r.root && (r.root != 3 || u.table_offset == r.table_offset) && u.kind < 4) used = &u;
    }
    const LiftResource* psv = used ? psv_for(info, used->kind, used->reg) : nullptr;
    if (used && !psv) {
      error = "root parameter " + std::to_string(r.slot) + ": its used resource is not one PSV0 resource";
      return false;
    }
    if (r.root == 3) {
      prm.type = 0;
      LiftRange range;
      range.reg = r.base_register;
      range.type = used ? range_type[used->kind] : 0;
      range.space = psv ? psv->space : spare_space++;
      // Console descriptors: 32 bytes a resource, 16 a sampler.
      range.offset = range.type == 3 ? r.table_offset / 4 : r.table_offset / 8;
      prm.ranges.push_back(range);
    } else if (r.root == 0) {
      prm.type = 1;
      prm.reg = r.base_register;
      prm.space = psv ? psv->space : spare_space++;
      prm.count = r.sgprs;
    } else {
      prm.type = used ? (used->kind == 2 ? 2 : used->kind == 3 ? 4 : 3) : 3;
      prm.reg = r.base_register;
      prm.space = psv ? psv->space : spare_space++;
    }
    seen[r.slot] = true;
  }
  for (uint32_t k = 0; k < slots; ++k) {
    if (!seen[k]) {
      error = "root parameter " + std::to_string(k) + " has no layout entry";
      return false;
    }
  }
  return true;
}

// RTS0, version 1.1: u32 version (2), parameter count and offset, static sampler count and
// offset, flags; the parameters (type, visibility, payload offset); their payloads (a table:
// range count and offset, ranges of type, count, register, space, flags, offset; constants:
// register, space, count; a descriptor: register, space, flags); the static samplers (13 u32).
std::vector<uint8_t> serialize_root_signature(const LiftRootSignature& rs) {
  std::vector<uint8_t> p;
  const uint32_t n = static_cast<uint32_t>(rs.parameters.size());
  put32(p, 2);
  put32(p, n);
  put32(p, 24);
  put32(p, static_cast<uint32_t>(rs.static_samplers.size()));
  put32(p, 0);  // set below
  uint32_t flags = 0;
  if (rs.resource_heap) flags |= 0x400;  // D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
  if (rs.sampler_heap) flags |= 0x800;   // D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
  put32(p, flags);
  const size_t headers = p.size();
  for (uint32_t k = 0; k < n; ++k) {
    put32(p, rs.parameters[k].type);
    put32(p, 0);  // D3D12_SHADER_VISIBILITY_ALL
    put32(p, 0);  // set below
  }
  for (uint32_t k = 0; k < n; ++k) {
    const LiftParameter& prm = rs.parameters[k];
    set32(p, headers + 12 * k + 8, static_cast<uint32_t>(p.size()));
    if (prm.type == 0) {
      put32(p, static_cast<uint32_t>(prm.ranges.size()));
      put32(p, static_cast<uint32_t>(p.size() + 4));
      for (const LiftRange& r : prm.ranges) {
        put32(p, r.type);
        put32(p, 1);
        put32(p, r.reg);
        put32(p, r.space);
        put32(p, r.type == 3 ? 0u : 1u);  // DESCRIPTORS_VOLATILE (samplers: none)
        put32(p, r.offset);
      }
    } else if (prm.type == 1) {
      put32(p, prm.reg);
      put32(p, prm.space);
      put32(p, prm.count);
    } else {
      put32(p, prm.reg);
      put32(p, prm.space);
      put32(p, 0);
    }
  }
  set32(p, 16, static_cast<uint32_t>(p.size()));
  for (const LiftSampler& sm : rs.static_samplers) {
    const float max_lod = 3.402823466e+38f;
    uint32_t max_lod_bits = 0;
    std::memcpy(&max_lod_bits, &max_lod, 4);
    const uint32_t desc[13] = {0x15 /* linear */, 1, 1, 1, 0, 16, 4 /* LESS_EQUAL */, 2 /* opaque white */, 0, max_lod_bits,
                               sm.reg, sm.space, 0};
    for (const uint32_t w : desc) put32(p, w);
  }
  // The DXBC container: magic, hash (zero), version 1, size, one part.
  std::vector<uint8_t> c;
  c.insert(c.end(), {'D', 'X', 'B', 'C'});
  c.resize(20, 0);
  put32(c, 1);
  put32(c, 0);  // set below
  put32(c, 1);
  put32(c, 36);
  c.insert(c.end(), {'R', 'T', 'S', '0'});
  put32(c, static_cast<uint32_t>(p.size()));
  c.insert(c.end(), p.begin(), p.end());
  set32(c, 24, static_cast<uint32_t>(c.size()));
  return c;
}

bool lift(const NativeProgram& program, std::span<const uint32_t> code, const LiftInfo& info, LiftForm form, dxil::Module& m,
          std::string& error) {
  error.clear();
  m.set_dxc_layout();
  Lifter l(program, code, info, form, m, error);
  return l.run();
}

}  // namespace am::shader

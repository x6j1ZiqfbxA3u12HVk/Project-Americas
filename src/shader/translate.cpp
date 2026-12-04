#include "shader/translate.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "shader/feedback.h"
#include "shader/rdna2.h"

namespace am::shader {

// The SGPRs an instruction writes, as (first, count) (below).
void sgpr_writes(const rdna2::Instruction& insn, bool wave64, std::vector<std::pair<uint32_t, uint32_t>>& out);

namespace {

namespace rd = rdna2;
using rd::Field;

std::string hex32(uint32_t v) {
  char b[16];
  std::snprintf(b, sizeof b, "0x%08Xu", v);
  return b;
}
std::string num(uint64_t v) { return std::to_string(v); }

// Runs of lane-masked VGPR writes ("if (AM_ACT != 0u) v[N] = ...;" at one indentation) under
// one test: they write no SGPR, so the lane mask is the same for all of them. One branch for
// the run instead of one per instruction is far less for DXC to work through (its value
// propagation and jump threading grow with the number of blocks).
std::string merge_lane_guards(const std::string& body) {
  static constexpr std::string_view kGuard = "if (AM_ACT != 0u) v[";
  // The indentation of a lane-masked VGPR write, or npos.
  const auto guarded = [](std::string_view l) {
    const size_t ind = l.find_first_not_of(' ');
    if (ind == std::string_view::npos || l.substr(ind, kGuard.size()) != kGuard || l.back() != ';') return std::string_view::npos;
    size_t at = ind + kGuard.size();
    const size_t digits = at;
    while (at < l.size() && l[at] >= '0' && l[at] <= '9') ++at;
    if (at == digits || l.substr(at, 4) != "] = ") return std::string_view::npos;
    return ind;
  };
  std::vector<std::string_view> lines;
  for (size_t at = 0; at < body.size();) {
    const size_t nl = std::min(body.find('\n', at), body.size());
    lines.push_back(std::string_view(body).substr(at, nl - at));
    at = nl + 1;
  }
  std::string out;
  out.reserve(body.size());
  for (size_t i = 0; i < lines.size();) {
    const size_t ind = guarded(lines[i]);
    size_t j = i + 1;
    if (ind != std::string_view::npos) {
      while (j < lines.size() && guarded(lines[j]) == ind) ++j;
    }
    if (j - i < 2) {
      out += lines[i];
      out += '\n';
      ++i;
      continue;
    }
    const std::string pad(ind, ' ');
    out += pad + "if (AM_ACT != 0u) {\n";
    for (; i < j; ++i) {
      out += pad + "  ";
      out += lines[i].substr(ind + kGuard.size() - 2);  // from "v["
      out += '\n';
    }
    out += pad + "}\n";
  }
  return out;
}

// Fills a template's placeholders (A, B, C; X for a single source) in one pass over the
// template: what is put in is never scanned again, so sources may contain those letters
// themselves (hex literals such as 0x3F0A0000u do).
std::string fill(const std::string& t, const std::string& a, const std::string& b = {}, const std::string& c = {}) {
  std::string out;
  out.reserve(t.size() + a.size() + b.size() + c.size());
  for (char ch : t) {
    if (ch == 'A' || ch == 'X') out += a;
    else if (ch == 'B') out += b;
    else if (ch == 'C') out += c;
    else out += ch;
  }
  return out;
}

// ---- lanes as threads ----
//
// Each console lane is a host thread running the same program. A lane mask (EXEC, VCC, a
// compare's or a carry's result, a mask saved in SGPRs) is not kept as the wave's 64 bits but as
// the lane's own bit spread over the register: all ones when set, zero when clear (both dwords
// of a pair). The console's bitwise mask instructions (and, or, xor, andn2, not, mov, cselect,
// the saveexec forms) keep their formulas, and a wave-wide test of a mask (execz, vccz, the SCC
// of a mask operation) becomes the thread's own test: the code it skips is code the lanes
// outside the mask would not change. Where the program uses a mask as a number (counts its
// bits, compares it, moves it to a VGPR) it is made whole with a ballot; a number used as a mask
// (one loaded from memory) gives each lane its bit. Programs whose registers hold a mask on one
// path and a number on another keep the wave's masks (the older form, `lane` false).
enum : uint8_t { kNum = 1, kMask = 2 };     // what an SGPR may hold; 0: zero or all ones, either
using MaskKinds = std::array<uint8_t, 128>;

// ---- whole-wave sections (TranslateInput::whole_wave_plain) ----
//
// Between `s_or_saveexec -1` and the restore of the mask it saved, every console lane runs,
// the inactive ones included: that is how the console compiler expands a wave reduction (a
// v_cndmask puts the operation's identity into the lanes the saved mask leaves out, DPP and
// v_permlanex16 steps combine lanes, v_readlane takes the result). With lanes as threads a lane
// that is not running cannot run that code, so whole_wave_reads follows each section on the
// console's lanes with symbolic values (the method of the reference jaxe, emit/wave.rs; our
// own code), and a v_readlane of what turns out to be one operation over a set of lanes becomes
// the HLSL wave operation over the running lanes: those the saved mask leaves out give the
// identity, as on the console. A step it does not follow leaves the values it writes unknown,
// and their lane reads are translated as they are.
enum WaveOp : uint8_t { kWaveNone, kWaveAddU, kWaveAddF, kWaveMinU, kWaveMaxU, kWaveMinI, kWaveMaxI, kWaveMinF, kWaveMaxF, kWaveOr, kWaveAnd, kWaveXor };
struct WholeWaveRead {
  uint32_t cap_pc = 0;     // the v_cndmask that put the identity in (its mask is read there)
  uint32_t src = 0;        // the VGPR whose lanes are combined
  uint32_t ident = 0;      // the operation's identity, in the lanes the mask leaves out
  uint8_t op = kWaveNone;
  uint64_t lanes = 0;      // the console lanes combined
};
struct WholeWave {
  std::map<uint32_t, WholeWaveRead> reads;  // by the v_readlane's pc
  std::set<uint32_t> caps;                  // the v_cndmasks those read from
};

// ---- the emitter's state for one instruction ----

struct Ctx {
  const rd::Instruction* in = nullptr;
  std::string out;
  const TranslateInput* input = nullptr;  // the program's stage and interface
  bool wave64 = true;
  uint32_t pc = 0;    // dword index of this instruction
  uint32_t next = 0;  // and of the next
  std::string failure;
  bool uses_lds = false;
  uint32_t max_vgpr = 0;
  bool dpp = false;  // this instruction's src0 is am_dpp, and am_dpp_on gates its writes
  bool uses_images = false;
  // Pixel shader attributes read by the 16-bit interpolation instructions: declared
  // nointerpolation and interpolated here, from each vertex's bits and SV_Barycentrics.
  std::set<uint32_t> per_vertex_attrs;
  // The pixel shader exports depth (MRTZ): AmOut gains SV_Depth.
  bool depth_export = false;
  // Mesh: the components of each declared output some export writes (bit k: channel k). The
  // others get 0 where the position is exported: the console's pixel shader reads its parameter
  // cache whatever the mesh program wrote, but D3D12 refuses to link a pipeline whose pixel
  // shader reads an output the mesh program never writes.
  std::vector<uint8_t> mesh_written;
  bool uses_lod = false;     // image_get_lod: the level-of-detail helpers
  bool uses_atomic64 = false;  // 64-bit image atomics (DMASK 3; 15 for cmpswap): their helpers
  bool uses_typed = false;   // typed buffer loads: kTypedHelpers (only then, so other programs' source stays the same)
  bool uses_bvh = false;     // image_bvh*_intersect_ray: kBvhHelpers (only then)
  // Today's form (TranslateInput::feedback_plain off): the program reports to the runtime's
  // feedback buffer (shader/feedback.h; the runtime binding only).
  bool feedback = false;
  // The V#s (first SGPR) buffer_load_format reads: their base, range and format parameters are
  // computed where the V# is written (am_tb<r>), not again at every load (a giant program has
  // 3,281 loads of one V# that is written 7 times).
  std::set<uint32_t> typed_vs;
  // The slot form (TranslateInput::slot_map): the T# and S# groups (first SGPR) looked up by
  // their place in the title's heap (am_tsl<g>, am_ssl<g>: the slot the last load into the group
  // read), and the scalar loads that fill them: pc -> (group, an S#), with the group's offset in
  // the load's destination.
  std::set<uint32_t> slot_images, slot_samplers;
  std::set<uint32_t> slot_image_sites, slot_sampler_sites;  // the lookups (pc) that take it
  struct SlotFill {
    uint32_t group;
    uint32_t offset;  // dwords from the load's first destination register
    bool sampler;
  };
  std::map<uint32_t, std::vector<SlotFill>> slot_fills;
  bool uses_movrel = false;  // v_movrel*: am_nv bounds the indexed VGPRs
  bool code_data = false;    // the program reads its own code as data (code_table)
  uint32_t code_first = 0;   // and the dword its instructions end at: the table's start
  // Descriptor lookups still valid in this block, by first SGPR (T#s, S#s), and every one made.
  std::set<uint32_t> live_images, live_samplers, image_vars, sampler_vars;
  // Forgets the lookups whose registers [lo, hi] may have changed.
  void drop_descriptors(uint32_t lo, uint32_t hi) {
    for (auto* set : {&live_images, &live_samplers}) {
      const uint32_t n = set == &live_images ? 8 : 4;
      for (auto it = set->begin(); it != set->end();) {
        if (*it <= hi && *it + n - 1 >= lo) it = set->erase(it);
        else ++it;
      }
    }
  }

  // Lanes as threads (above): `mt` is what each SGPR holds before this instruction; `mask_op`
  // says this scalar instruction works on lane masks, so a number it reads is the lane's bit.
  bool lane = false;
  MaskKinds mt{};
  bool mask_op = false;
  // Whole-wave sections' lane reads (above), and the lane condition of each capture's mask as
  // its v_cndmask read it.
  WholeWave wwm;
  std::map<uint32_t, std::string> wwm_masks;
  // A pixel shader with lanes as threads, in the straight-line code from its start: the SGPRs
  // that hold the entry mask (EXEC as the program starts, and copies of it). s_wqm of it is every
  // lane the host runs: the console's s_wqm turns on the helper lanes of the quads that have a
  // lane on at entry (GDKX, "Xbox DXC intrinsics", cross-lane: "active on entry"), and D3D runs
  // exactly those quads, helper lanes and all. Built with quad reads instead, the start of the
  // program made AMD's compiler crash (amdxc64) on 11 mesh pipelines and graphics 6aac/8aef, with
  // the coverage start and the scalar loads (research\amd-crashes\1201-shrink, wqm_variants.py:
  // QuadReadAcross, QuadReadLaneAt, WaveReadLaneAt and a ballot all crash; all on builds).
  std::bitset<128> entry_mask;
  bool in_prefix = false;
  // The live mask, anywhere in the program: SGPRs the start copies EXEC into that every later
  // write only clears bits of (the console compiler's discard: `live &= ~killed`, then
  // `s_wqm tmp, live` and `exec = saved & tmp` so the helper lanes of quads still alive keep
  // sampling). Its whole quads are every lane that runs, but for quads whose four pixels were all
  // killed: those lanes then run in the console's whole-quad mode only, where nothing is stored
  // or exported (stores and exports take EXEC with the live mask, "exact" mode), so turning them
  // on changes nothing that is written. The full 9299~c031 program needs this too: each
  // cross-lane form of these masks (quad reads, lane reads, ballots) crashes AMD's compiler
  // (research\amd-crashes\1202).
  std::bitset<128> live_masks;
  bool wqm_of_entry(uint32_t code) const {
    if (!lane || code >= 127) return false;
    const auto holds = [&](const std::bitset<128>& m) { return m[code] && (!wave64 || m[code + 1]); };
    return (in_prefix && holds(entry_mask)) || holds(live_masks);
  }

  // The lane condition of a vector write (EXEC, and DPP's masks when it has them).
  std::string act() const { return dpp ? "and(AM_ACT != 0u, am_dpp_on)" : "(AM_ACT != 0u)"; }

  uint32_t f(Field x) const { return in->field(x); }
  void line(const std::string& s) { out += "      " + s + "\n"; }
  bool fail(const std::string& why) {
    if (failure.empty()) failure = why;
    return false;
  }
  void touch_v(uint32_t v) { max_vgpr = std::max(max_vgpr, v + 1); }

  // An SGPR read as 32 bits. With lanes as threads, a mask read as a number is made whole (the
  // wave's dword), and a number a mask instruction reads gives the lane its bit (wave32: one
  // dword is the whole mask; wave64's mask instructions take pairs, src64).
  std::string sgpr(uint32_t r) {
    const std::string x = "s[" + num(r) + "]";
    if (!lane || r == 124) return x;
    const uint8_t k = mt[r];
    if (mask_op && !wave64 && k == kNum) return "(0u - ((" + x + " >> am_lane) & 1u))";
    if (!mask_op && (k & kMask)) return std::string(wave64 && (r & 1) ? "am_whole_hi(" : "am_whole_lo(") + x + ")";
    return x;
  }
  // A 32-bit source operand by its 9-bit code (8-bit codes for scalar instructions are the same
  // values). `f16` picks the 16-bit encodings of the inline float constants.
  std::string src(uint32_t code, bool f16 = false) {
    if (code < 106) return sgpr(code);
    if (code == 106 || code == 107 || code == 124 || code == 126 || code == 127) return sgpr(code);
    if (code == 125) return "0u";  // null
    if (code >= 128 && code <= 192) return mask_const(code - 128, num(code - 128) + "u");
    if (code >= 193 && code <= 208) {
      const uint32_t k = static_cast<uint32_t>(-static_cast<int32_t>(code - 192));
      return mask_const(k, hex32(k));
    }
    static const uint32_t f32[] = {0x3F000000, 0xBF000000, 0x3F800000, 0xBF800000, 0x40000000, 0xC0000000, 0x40800000, 0xC0800000};
    static const uint32_t f16v[] = {0x3800, 0xB800, 0x3C00, 0xBC00, 0x4000, 0xC000, 0x4400, 0xC400};
    if (code >= 240 && code <= 247) return hex32(f16 ? f16v[code - 240] : f32[code - 240]);
    if (code == 248) return hex32(f16 ? 0x3118 : 0x3E22F983);  // 1 / (2 pi)
    if (code == 251) return "uint(" + zero_test(106) + ")";
    if (code == 252) return "uint(" + zero_test(126) + ")";
    if (code == 253) return "uint(scc)";
    if (code == 255) return mask_const(in->literal(), hex32(in->literal()));
    if (code >= 256) {
      touch_v(code - 256);
      return "v[" + num(code - 256) + "]";
    }
    fail("source operand " + num(code));
    return "0u";
  }
  // A constant a wave32 mask instruction reads: the lane's bit of it (zero and all ones are the
  // same either way).
  std::string mask_const(uint32_t k, const std::string& text) const {
    if (!lane || !mask_op || wave64 || k == 0 || k == 0xFFFFFFFFu) return text;
    return "(0u - ((" + hex32(k) + " >> am_lane) & 1u))";
  }
  // VCCZ / EXECZ: the mask is zero. A lane mask: the lane's own bit is clear; a number: the
  // wave's.
  std::string zero_test(uint32_t r) const {
    const std::string lo = "s[" + num(r) + "]", hi = "s[" + num(r + 1) + "]";
    if (lane && !((mt[r] | (wave64 ? mt[r + 1] : 0)) & kNum)) return "(" + lo + " == 0u)";
    return wave64 ? "((" + lo + " | " + hi + ") == 0u)" : "(" + lo + " == 0u)";
  }
  // A lane mask's bit for this lane (v_cndmask's select, a carry in): an SGPR or pair.
  std::string lane_bit(uint32_t r) const {
    const std::string lo = "s[" + num(r) + "]", hi = wave64 ? "s[" + num(r + 1) + "]" : std::string("0u");
    if (lane && !((mt[r] | (wave64 ? mt[r + 1] : 0)) & kNum)) return "(" + lo + " != 0u)";
    return "am_lane_bit(" + lo + ", " + hi + ")";
  }
  // A lane mask result (compares, carries) into `d` (an SGPR or pair, VCC, EXEC; 125 drops
  // it): with lanes as threads the lane's bit spread over the register, else the wave's ballot.
  void set_mask(uint32_t d, const std::string& cond) {
    if (d == 125) return;
    const std::string lo = "s[" + num(d) + "]", hi = "s[" + num(d + 1) + "]";
    if (lane) line("{ uint m = 0u - uint(" + cond + "); " + lo + " = m;" + (wave64 ? " " + hi + " = m;" : std::string()) + " }");
    else line("{ uint4 m = WaveActiveBallot(" + cond + "); " + lo + " = m.x;" + (wave64 ? " " + hi + " = m.y;" : std::string()) + " }");
  }
  // A 64-bit source: a register pair, or a constant widened.
  std::string src64(uint32_t code) {
    if (code < 106 || code == 106 || code == 126) {
      const std::string lo = "s[" + num(code) + "]", hi = "s[" + num(code + 1) + "]";
      if (lane) {
        const uint8_t k = mt[code] | mt[code + 1];
        if (mask_op && k == kNum) return "am_spread64(" + lo + ", " + hi + ")";
        if (!mask_op && (k & kMask)) return "am_whole64(" + lo + ")";
      }
      return "am_u64(" + lo + ", " + hi + ")";
    }
    const auto widened = [&](uint64_t k, const std::string& text) {
      if (!lane || !mask_op || k == 0 || k == ~uint64_t{0}) return text;
      return "am_spread64(" + hex32(static_cast<uint32_t>(k)) + ", " + hex32(static_cast<uint32_t>(k >> 32)) + ")";
    };
    if (code >= 128 && code <= 192) return widened(code - 128, "uint64_t(" + num(code - 128) + ")");
    if (code >= 193 && code <= 208) return widened(~uint64_t{0} - (code - 193), "uint64_t(int64_t(-" + num(code - 192) + "))");
    if (code == 255) return widened(in->literal(), "uint64_t(" + hex32(in->literal()) + ")");
    if (code >= 256) {
      touch_v(code - 255);
      return "am_u64(v[" + num(code - 256) + "], v[" + num(code - 255) + "])";
    }
    if (code == 125) return "uint64_t(0)";
    fail("64-bit source operand " + num(code));
    return "uint64_t(0)";
  }
  std::string sdst(uint32_t code) {
    if (code < 106 || code == 106 || code == 107 || code == 124 || code == 126 || code == 127) return "s[" + num(code) + "]";
    if (code == 125) return "am_null";
    fail("scalar destination " + num(code));
    return "am_null";
  }
  std::string vdst(uint32_t reg) {
    touch_v(reg);
    return "v[" + num(reg) + "]";
  }
  void set_s64(uint32_t code, const std::string& expr) {
    if (code == 125) return;
    if (code > 127 || (code > 105 && code != 106 && code != 126)) {
      fail("64-bit scalar destination " + num(code));
      return;
    }
    line("{ uint64_t r = " + expr + "; s[" + num(code) + "] = uint(r); s[" + num(code + 1) + "] = uint(r >> 32); }");
  }
  // A VGPR write that follows EXEC; SDWA's destination select places the result in its byte or
  // word. The value is computed and EXEC picks it with select(): no branch per instruction (with
  // lanes as threads the compiler drops the select where the lane is known to be on). `guard`
  // keeps a branch, for an expression an off lane must not evaluate (an LDS read at its address).
  void vwrite(uint32_t reg, const std::string& expr, bool guard = false) {
    std::string e = expr;
    if (in->form == rd::Form::Sdwa && in->encoding != rd::Encoding::Vopc) {
      const uint32_t sel = in->field(Field::DST_SEL), unused = in->field(Field::DST_UNUSED);
      if (sel < 6) {
        const uint32_t sh = sel < 4 ? 8 * sel : 16 * (sel - 4), w = sel < 4 ? 8 : 16;
        e = "am_sdwa_dst(" + vdst(reg) + ", " + e + ", " + num(sh) + "u, " + num(w) + "u, " + num(unused) + "u)";
      }
    }
    if (guard) line("if " + act() + " " + vdst(reg) + " = " + e + ";");
    else line(vdst(reg) + " = select(" + act() + ", " + e + ", " + vdst(reg) + ");");
  }
  // Several registers written under one lane condition, each `reg = value` kept where the lane is
  // off: selects, no branch.
  void vwrites(const std::vector<std::pair<uint32_t, std::string>>& w) {
    std::string l;
    for (const auto& [reg, value] : w) l += (l.empty() ? "" : " ") + vdst(reg) + " = select(" + act() + ", " + value + ", " + vdst(reg) + ");";
    line(l);
  }
};
// Whether the program is the ray-tracing structure builder's, whose buffer atomics stand between fences.
bool builder_fences(const Ctx& c) { return c.input && c.input->counted_in_threads && c.input->stage == HwStage::Cs; }

// ---- vector operand access by instruction shape ----

bool is_vop3(const rd::Instruction& i) { return i.encoding == rd::Encoding::Vop3; }

// Source k of a vector ALU instruction (VOP1/2/C, or VOP3).
std::string vsrc(Ctx& c, int k, bool f16 = false) {
  const rd::Instruction& i = *c.in;
  if (i.form == rd::Form::Sdwa && k < 2) {
    // The register is a VGPR, or with S0 / S1 a scalar operand; then the byte or word select.
    const uint32_t reg = c.f(k == 0 ? Field::VSRC0 : Field::VSRC1);
    const bool scalar = c.f(k == 0 ? Field::S0 : Field::S1) != 0;
    std::string x;
    if (scalar) x = c.src(reg, f16);
    else {
      c.touch_v(reg);
      x = "v[" + num(reg) + "]";
    }
    const uint32_t sel = c.f(k == 0 ? Field::SRC0_SEL : Field::SRC1_SEL);
    const bool sext = c.f(k == 0 ? Field::SRC0_SEXT : Field::SRC1_SEXT) != 0;
    if (sel >= 6) return x;
    const uint32_t sh = sel < 4 ? 8 * sel : 16 * (sel - 4), w = sel < 4 ? 8 : 16;
    if (sext) return "asuint(asint(" + x + " << " + num(32 - sh - w) + "u) >> " + num(32 - w) + "u)";
    return "((" + x + " >> " + num(sh) + "u) & " + hex32((1u << w) - 1) + ")";
  }
  if ((i.form == rd::Form::Dpp16 || i.form == rd::Form::Dpp8) && k == 0) return "am_dpp";
  if (is_vop3(i) || i.encoding == rd::Encoding::Vop3p) {
    return c.src(c.f(k == 0 ? Field::SRC0 : k == 1 ? Field::SRC1 : Field::SRC2), f16);
  }
  if (k == 0) return c.src(c.f(Field::SRC0), f16);
  if (k == 1) {
    c.touch_v(c.f(Field::VSRC1));
    return "v[" + num(c.f(Field::VSRC1)) + "]";
  }
  c.fail("a third source outside VOP3");
  return "0u";
}
// The same as a float, with VOP3's abs and neg.
std::string fsrc(Ctx& c, int k) {
  std::string x = "asfloat(" + vsrc(c, k) + ")";
  bool abs = false, neg = false;
  if (is_vop3(*c.in)) {
    abs = (c.f(Field::ABS) >> k) & 1;
    neg = (c.f(Field::NEG) >> k) & 1;
  } else if ((c.in->form == rd::Form::Sdwa || c.in->form == rd::Form::Dpp16) && k < 2) {
    abs = c.f(k == 0 ? Field::SRC0_ABS : Field::SRC1_ABS) != 0;
    neg = c.f(k == 0 ? Field::SRC0_NEG : Field::SRC1_NEG) != 0;
  }
  if (abs) x = "abs(" + x + ")";
  if (neg) x = "(-" + x + ")";
  return x;
}
uint32_t vop_dst(Ctx& c) { return c.f(Field::VDST); }
// A float result with VOP3's output modifier and clamp.
std::string fresult(Ctx& c, const std::string& expr) {
  std::string r = expr;
  if (is_vop3(*c.in) || c.in->form == rd::Form::Sdwa) {
    switch (c.f(Field::OMOD)) {
      case 1: r = "(" + r + ") * 2.0f"; break;
      case 2: r = "(" + r + ") * 4.0f"; break;
      case 3: r = "(" + r + ") * 0.5f"; break;
      default: break;
    }
    if (c.f(Field::CLAMP)) r = "saturate(" + r + ")";
  }
  return "asuint(" + r + ")";
}
bool plain_form(Ctx& c) {
  if (c.in->form == rd::Form::Sdwa) return c.fail(std::string(c.in->info->name) + " (sdwa)");
  if (c.in->form != rd::Form::Plain) return c.fail(std::string(c.in->info->name) + " (dpp)");
  if (is_vop3(*c.in) && c.f(Field::OP_SEL)) return c.fail(std::string(c.in->info->name) + " (op_sel)");
  return true;
}

// DPP: src0 comes from another lane of the wave. Fetched before any EXEC test, so every host
// lane takes part in the read; a source lane out of its row (or, without FI, disabled) gives 0
// with BOUND_CTRL and otherwise leaves the lane unwritten.
bool dpp_prelude(Ctx& c) {
  const rd::Instruction& i = *c.in;
  const uint32_t r = c.f(Field::VSRC0);
  c.touch_v(r);
  std::string lane, valid = "true";
  bool fi, zero_when_out;
  std::string masks = "true";
  if (i.form == rd::Form::Dpp8) {
    const uint32_t sels = (i.words[1] >> 8) & 0xFFFFFF;
    lane = "((am_lane & ~7u) | ((" + hex32(sels) + " >> ((am_lane & 7u) * 3u)) & 7u))";
    fi = c.f(Field::SRC0) == 0xEA;
    zero_when_out = true;
  } else {
    const uint32_t ctrl = c.f(Field::DPP_CTRL), n = ctrl & 15;
    if (ctrl < 0x100) {
      lane = "((am_lane & ~3u) | ((" + num(ctrl) + "u >> ((am_lane & 3u) * 2u)) & 3u))";
    } else if (ctrl > 0x100 && ctrl <= 0x10F) {  // row_shl: lane l reads l + n
      lane = "(am_lane + " + num(n) + "u)";
      valid = "((am_lane & 15u) + " + num(n) + "u < 16u)";
    } else if (ctrl > 0x110 && ctrl <= 0x11F) {  // row_shr: l reads l - n
      lane = "(am_lane - " + num(n) + "u)";
      valid = "((am_lane & 15u) >= " + num(n) + "u)";
    } else if (ctrl > 0x120 && ctrl <= 0x12F) {  // row_ror
      lane = "((am_lane & ~15u) | ((am_lane - " + num(n) + "u) & 15u))";
    } else if (ctrl == 0x140) {
      lane = "((am_lane & ~15u) | (15u - (am_lane & 15u)))";
    } else if (ctrl == 0x141) {
      lane = "((am_lane & ~7u) | (7u - (am_lane & 7u)))";
    } else if (ctrl >= 0x150 && ctrl <= 0x15F) {  // row_share
      lane = "((am_lane & ~15u) | " + num(n) + "u)";
    } else if (ctrl >= 0x160 && ctrl <= 0x16F) {  // row_xmask
      lane = "((am_lane & ~15u) | ((am_lane & 15u) ^ " + num(n) + "u))";
    } else {
      return c.fail(std::string(i.info->name) + " (dpp control " + hex32(ctrl) + ")");
    }
    fi = c.f(Field::FI) != 0;
    zero_when_out = c.f(Field::BOUND_CTRL) != 0;
    const uint32_t rm = c.f(Field::ROW_MASK), bm = c.f(Field::BANK_MASK);
    if (rm != 0xF || bm != 0xF) {
      masks = "and(((" + num(rm) + "u >> (am_lane >> 4)) & 1u) != 0u, ((" + num(bm) + "u >> ((am_lane >> 2) & 3u)) & 1u) != 0u)";
    }
  }
  c.line("{ uint l = " + lane + "; bool ok = " + valid + ";");
  c.line("  am_dpp = WaveReadLaneAt(v[" + num(r) + "], select(ok, l, am_lane));");
  if (!fi) c.line("  ok = and(ok, am_lane_on(l));");
  if (zero_when_out) c.line("  am_dpp = select(ok, am_dpp, 0u); am_dpp_on = " + masks + "; }");
  else c.line("  am_dpp_on = and(ok, " + masks + "); }");
  c.dpp = true;
  return true;
}

bool vector_form(Ctx& c) {
  if (is_vop3(*c.in) && c.f(Field::OP_SEL)) return c.fail(std::string(c.in->info->name) + " (op_sel)");
  if (c.in->form == rd::Form::Dpp16 || c.in->form == rd::Form::Dpp8) return dpp_prelude(c);
  return true;
}

// MUBUF / MTBUF: opens a lane's block with the V# in `rs`, the address in `p` and the bytes
// in bounds from there in `lim`.
// The V# (or other 4-SGPR descriptor) at s[r]. (Read from the first lane, the host compiler kept
// it in scalar registers but still looped per lane over the page table's windows: 2-8% more code,
// RGA gfx1200, 2026-12-04; so as each lane has it.)
std::string vsharp(uint32_t r) {
  return "uint4(s[" + num(r) + "], s[" + num(r + 1) + "], s[" + num(r + 2) + "], s[" + num(r + 3) + "])";
}

bool buffer_address(Ctx& c, bool guard = true) {
  if (c.f(Field::LDS) || c.f(Field::TFE)) return c.fail("buffer access with lds/tfe");
  const uint32_t r = c.f(Field::SRSRC) * 4, va = c.f(Field::VADDR);
  const bool idx = c.f(Field::IDXEN), off = c.f(Field::OFFEN);
  c.touch_v(va + (idx && off ? 1 : 0));
  const std::string index = idx ? "v[" + num(va) + "]" : "0u";
  const std::string offset = off ? "v[" + num(va + (idx ? 1 : 0)) + "]" : "0u";
  // Loads run for every lane and only their register writes follow EXEC (selects, no branch:
  // a branch around each memory access made the largest programs too much for the driver).
  c.line(std::string(guard ? "if (AM_ACT) " : "") + "{ uint4 rs = " + vsharp(r) + ";");
  c.line("  uint64_t p; uint lim; am_buffer_address(rs, " + index + ", " + offset + " + " + num(c.f(Field::OFFSET)) + "u, " +
         c.src(c.f(Field::SOFFSET)) + ", p, lim);");
  return true;
}

// ---- images (MIMG) ----
//
// The T# and S# are looked up in the host's bindings table (image_bindings.h) where the
// instruction runs, outside any EXEC test: they are wave-uniform, and implicit derivatives
// need every lane. Only the register writes, stores and atomics follow EXEC.

enum class ImgKind : uint8_t { Sample, Gather, Load, Store, Atomic, Info, Lod };
struct ImgOp {
  ImgKind kind;
  bool offset = false, bias = false, compare = false, grads = false, lod = false, implicit = false;
  bool clamp = false;  // _cl: a level clamp after the coordinates
  uint32_t atomic = 0;
};

const rd::Field kNsaFields[] = {Field::VADDRA, Field::VADDRB, Field::VADDRC, Field::VADDRD, Field::VADDRE, Field::VADDRF,
                                Field::VADDRG, Field::VADDRH, Field::VADDRI, Field::VADDRJ, Field::VADDRK, Field::VADDRL};

bool image(Ctx& c, const ImgOp& op) {
  const std::string name = c.in->info->name;
  if (c.f(Field::TFE) || c.f(Field::LWE)) return c.fail(name + " (tfe/lwe)");
  if (c.f(Field::R128)) return c.fail(name + " (128-bit T#)");
  const uint32_t dim = c.f(Field::DIM), dmask = c.f(Field::DMASK), vd = c.f(Field::VDATA);
  const bool a16 = c.f(Field::A16) != 0, d16 = c.f(Field::D16) != 0, nsa = c.f(Field::NSA) != 0;
  const bool sampled = op.kind == ImgKind::Sample || op.kind == ImgKind::Gather || op.kind == ImgKind::Lod;
  if (dim >= 6 && op.kind != ImgKind::Load) return c.fail(name + " (msaa)");
  // Address components, in the hardware's order: offset, bias, z-compare (a dword each), then
  // gradients, coordinates, lod / mip. A16 packs these last two to a register (as halves:
  // f16 for sampling, integers for loads and stores); the bias is then an f16 in its dword's
  // low half, and an odd count of gradients a direction (1D, 3D) pads each direction.
  int next = 0, extra = 0;
  bool bad = false;
  const auto reg_at = [&](int dword) -> std::string {
    uint32_t reg;
    if (!nsa) reg = c.f(Field::VADDR) + dword;
    else if (dword == 0) reg = c.f(Field::VADDR);
    else if (dword - 1 < 12) reg = c.f(kNsaFields[dword - 1]);
    else {
      bad = true;
      return "0u";
    }
    c.touch_v(reg);
    return "v[" + num(reg) + "]";
  };
  const auto whole = [&]() -> std::string { return reg_at(extra++); };
  const auto addr = [&]() -> std::string {
    const int k = next++;
    if (!a16) return reg_at(extra + k);
    const std::string h = "((" + reg_at(extra + k / 2) + " >> " + (k % 2 ? "16u" : "0u") + ") & 0xFFFFu)";
    return sampled ? "asuint(f16tof32(" + h + "))" : h;
  };
  const auto align = [&]() {
    if (a16) next += next % 2;
  };
  static const int kCoords[] = {1, 2, 3, 3, 2, 3, 3, 4}, kGrads[] = {1, 2, 3, 2, 1, 2, 0, 0};
  std::string offset, bias, cmp, g[6], co[4], lod;
  if (op.kind == ImgKind::Info) {
    lod = addr();
  } else {
    if (op.offset) offset = whole();
    if (op.bias) bias = a16 ? "asuint(f16tof32(" + whole() + " & 0xFFFFu))" : whole();
    if (op.compare) cmp = whole();
    if (op.grads) {
      for (int j = 0; j < 2 * kGrads[dim]; ++j) {
        g[j] = addr();
        if (j == kGrads[dim] - 1) align();
      }
      align();
    }
    for (int j = 0; j < kCoords[dim]; ++j) co[j] = addr();
    if (op.lod || op.clamp) lod = addr();
  }
  if (bad) return c.fail(name + " (address)");
  c.uses_images = true;
  const uint32_t t = c.f(Field::SRSRC) * 4, sa = c.f(Field::SSAMP) * 4;
  const auto sq = [&](uint32_t b) { return "uint4(s[" + num(b) + "], s[" + num(b + 1) + "], s[" + num(b + 2) + "], s[" + num(b + 3) + "])"; };
  const std::string suffix = dim == 0 || dim == 4 ? "1d" : dim == 1 || dim == 5 ? "2d" : dim == 2 ? "3d" : dim == 3 ? "cube" : "ms";
  const bool arr = dim == 4 || dim == 5;
  const auto fl = [](const std::string& x) { return "asfloat(" + x + ")"; };
  const auto in = [](const std::string& x) { return "asint(" + x + ")"; };
  // The coordinates for the dimension's helpers: 1d (x, slice), 2d (x, y, slice), 3d (x, y, z),
  // cube (s, t, face), ms (x, y, slice, sample).
  std::string fco, ico;
  switch (dim) {
    case 0: fco = "float2(" + fl(co[0]) + ", 0.0f)"; ico = "int4(" + in(co[0]) + ", 0, 0, 0)"; break;
    case 4: fco = "float2(" + fl(co[0]) + ", " + fl(co[1]) + ")"; ico = "int4(" + in(co[0]) + ", " + in(co[1]) + ", 0, 0)"; break;
    case 1:
      fco = "float3(" + fl(co[0]) + ", " + fl(co[1]) + ", 0.0f)";
      ico = "int4(" + in(co[0]) + ", " + in(co[1]) + ", 0, 0)";
      break;
    case 6: ico = "int4(" + in(co[0]) + ", " + in(co[1]) + ", 0, " + in(co[2]) + ")"; break;
    case 7: ico = "int4(" + in(co[0]) + ", " + in(co[1]) + ", " + in(co[2]) + ", " + in(co[3]) + ")"; break;
    default:  // 3D, cube, 2D array
      fco = "float3(" + fl(co[0]) + ", " + fl(co[1]) + ", " + fl(co[2]) + ")";
      ico = "int4(" + in(co[0]) + ", " + in(co[1]) + ", " + in(co[2]) + ", 0)";
      break;
  }
  (void)arr;
  // A lookup made earlier in the block, of registers unchanged since, is used again.
  if (!c.live_images.count(t)) {
    if (c.slot_image_sites.count(c.pc)) c.line("am_im_" + num(t) + " = am_image_s(am_tsl" + num(t) + ");");
    else c.line("am_im_" + num(t) + " = am_image(" + sq(t) + ", " + sq(t + 4) + ");");
    c.live_images.insert(t);
    c.image_vars.insert(t);
  }
  if (sampled && !c.live_samplers.count(sa)) {
    if (c.slot_sampler_sites.count(c.pc)) c.line("am_sm_" + num(sa) + " = am_sampler_s(am_ssl" + num(sa) + ");");
    else c.line("am_sm_" + num(sa) + " = am_sampler(" + sq(sa) + ");");
    c.live_samplers.insert(sa);
    c.sampler_vars.insert(sa);
  }
  c.line("{ AmImage im = am_im_" + num(t) + ";");
  if (sampled) c.line("  AmSampler sm = am_sm_" + num(sa) + ";");
  // The channels the instruction moves, in order.
  std::vector<int> channels;
  for (int b = 0; b < 4; ++b) {
    if ((dmask >> b) & 1) channels.push_back(b);
  }
  // Writes `n` result channels (uint4 r) to VDATA, two to a register with D16.
  // `float_bits`: the values are float bits (else the image's class decides how D16 packs).
  const auto write_results = [&](const std::vector<int>& from, bool float_bits) {
    std::vector<std::pair<uint32_t, std::string>> w;
    if (!d16) {
      for (size_t n = 0; n < from.size(); ++n) w.emplace_back(vd + static_cast<uint32_t>(n), "r[" + num(from[n]) + "]");
    } else {
      const std::string h = float_bits ? "am_f16(asfloat(X))" : "select((im.flags & 3u) == 0u, am_f16(asfloat(X)), X & 0xFFFFu)";
      for (size_t n = 0; n < from.size(); n += 2) {
        std::string e = fill(h, "r[" + num(from[n]) + "]");
        if (n + 1 < from.size()) e = "(" + e + " | (" + fill(h, "r[" + num(from[n + 1]) + "]") + " << 16))";
        w.emplace_back(vd + static_cast<uint32_t>(n / 2), e);
      }
    }
    c.vwrites(w);
  };

  switch (op.kind) {
    case ImgKind::Sample: {
      if (channels.empty()) channels.push_back(0);
      if (dim == 3) c.line("  float4 cc = am_cube_dir(" + fco + ");");
      else c.line("  " + std::string(dim == 0 || dim == 4 ? "float2" : "float3") + " cc = " + fco + ";");
      const std::string pos = dim == 3 ? "cc" : "cc";
      // The coordinates gradients are taken of: the face direction for cubes.
      const std::string gsel = dim == 3 ? "cc.xyz" : dim == 0 || dim == 4 ? "cc.x" : dim == 2 ? "cc" : "cc.xy";
      const std::string gtype = dim == 3 || dim == 2 ? "float3" : dim == 0 || dim == 4 ? "float" : "float2";
      if (op.compare) {
        if (op.clamp || (!op.lod && op.implicit)) return c.fail(name);
        if (dim == 2) return c.fail(name + " (3D compare)");
        c.line("  float4 rf = am_cmp_lz_" + suffix + "(im, sm, " + pos + ", " + fl(cmp) + ").xxxx;");
      } else if (op.implicit || op.grads) {
        if (op.implicit) {
          const std::string scale = op.bias ? " * exp2(" + fl(bias) + ")" : "";
          c.line("  " + gtype + " dx = AM_DX(" + gsel + ")" + scale + ", dy = AM_DY(" + gsel + ")" + scale + ";");
        } else {
          const int n = kGrads[dim];
          std::string dx = gtype + "(", dy = gtype + "(";
          for (int j = 0; j < n; ++j) {
            dx += (j ? ", " : "") + fl(g[j]);
            dy += (j ? ", " : "") + fl(g[n + j]);
          }
          dx += ")";
          dy += ")";
          if (dim == 3) {
            // Face-coordinate gradients become direction gradients (the map is affine).
            c.line("  float3 dx = am_cube_dir(" + fco + " + float3(" + fl(g[0]) + ", " + fl(g[1]) + ", 0.0f)).xyz - cc.xyz;");
            c.line("  float3 dy = am_cube_dir(" + fco + " + float3(" + fl(g[2]) + ", " + fl(g[3]) + ", 0.0f)).xyz - cc.xyz;");
          } else {
            c.line("  " + gtype + " dx = " + dx + ", dy = " + dy + ";");
          }
        }
        c.line("  float4 rf = am_grad_" + suffix + "(im, sm, " + pos + ", dx, dy" + (op.clamp ? ", " + fl(lod) : std::string()) + ");");
      } else {
        c.line("  float4 rf = am_sample_" + suffix + "(im, sm, " + pos + ", " + (op.lod ? fl(lod) : std::string("0.0f")) + ");");
      }
      c.line("  uint4 r = asuint(rf);");
      write_results(channels, true);
      break;
    }
    case ImgKind::Lod: {
      // The level implicit derivatives select: x clamped to the image's levels, y unclamped.
      if (channels.empty()) channels.push_back(0);
      if (dim == 3) c.line("  float4 cc = am_cube_dir(" + fco + ");");
      else c.line("  " + std::string(dim == 0 || dim == 4 ? "float2" : "float3") + " cc = " + fco + ";");
      const std::string gsel = dim == 3 ? "cc.xyz" : dim == 0 || dim == 4 ? "cc.x" : dim == 2 ? "cc" : "cc.xy";
      const std::string gtype = dim == 3 || dim == 2 ? "float3" : dim == 0 || dim == 4 ? "float" : "float2";
      c.line("  " + gtype + " dx = AM_DX(" + gsel + "), dy = AM_DY(" + gsel + ");");
      c.uses_lod = true;
      c.line("  uint4 r = asuint(float4(am_lod_" + suffix + "(im, sm, dx, dy), 0.0f, 0.0f));");
      write_results(channels, true);
      break;
    }
    case ImgKind::Gather: {
      if (channels.size() != 1) return c.fail(name + " (dmask)");
      if (dim != 1 && dim != 5 && dim != 3) return c.fail(name + " (dimension)");
      std::string off = "int2(0, 0)";
      if (op.offset) {
        if (dim == 3) return c.fail(name + " (cube offset)");
        off = "int2(int(" + offset + " << 26) >> 26, int(" + offset + " << 18) >> 26)";
      }
      if (op.lod) {
        // At a given level (D3D's Gather has none): am_gather_l_2d.
        if (dim == 3) return c.fail(name + " (cube at a level)");
        c.line("  uint4 r = am_gather_l_2d(im, sm, " + fco + ", " + fl(lod) + ", " + num(channels[0]) + "u, " + off + ");");
      } else if (dim == 3) {
        c.line("  uint4 r = am_gather_cube(im, sm, am_cube_dir(" + fco + "), " + num(channels[0]) + "u);");
      } else {
        c.line("  uint4 r = am_gather_2d(im, sm, " + fco + ", " + num(channels[0]) + "u, " + off + ");");
      }
      write_results({0, 1, 2, 3}, false);
      break;
    }
    case ImgKind::Load: {
      if (channels.empty()) channels.push_back(0);
      c.line("  uint4 r = am_load_" + suffix + "(im, " + ico + ", " + (op.lod ? in(lod) : std::string("0")) + ");");
      write_results(channels, false);
      break;
    }
    case ImgKind::Info: {
      if (dim >= 6) return c.fail(name + " (msaa)");
      c.line("  uint4 r = am_info_" + suffix + "(im, " + lod + ");");
      write_results(channels, false);
      break;
    }
    case ImgKind::Store: {
      if (op.lod) return c.fail(name + " (mip)");
      std::string d = "uint4(";
      for (int b = 0, n = 0; b < 4; ++b) {
        std::string x = "0u";
        if ((dmask >> b) & 1) {
          if (!d16) {
            c.touch_v(vd + n);
            x = "v[" + num(vd + n) + "]";
          } else {
            c.touch_v(vd + n / 2);
            const std::string h = "((v[" + num(vd + n / 2) + "] >> " + (n % 2 ? "16u" : "0u") + ") & 0xFFFFu)";
            x = "((im.flags & 3u) == 0u ? asuint(f16tof32(" + h + ")) : " + h + ")";
          }
          ++n;
        }
        d += (b ? ", " : "") + x;
      }
      c.line("  if (AM_ACT) am_store_" + suffix + "(im, " + ico + ", " + d + "));");
      break;
    }
    case ImgKind::Atomic: {
      if (dim != 0 && dim != 1 && dim != 2 && dim != 5) return c.fail(name + " (dimension)");
      // DMASK 3 (15 for cmpswap): a 64-bit atomic on two-dword texels (32_32 formats: the world's
      // visibility buffer takes the max of depth and id together). Done as one 64-bit atomic on
      // the texture's R32G32_UINT view; as a 32-bit one it took the low dword alone, and AMD's
      // hardware faulted on 32-bit atomics through that 64-bit view.
      // A cmpswap's DMASK counts its compare value too: 3 is a 32-bit cmpswap, 15 a 64-bit one
      // (taking 3 as 64-bit compared against the wrong registers: a CAS loop that never left).
      if (op.atomic == 1 ? dmask == 15 : dmask == 3) {
        c.uses_atomic64 = true;
        const bool cmpx = op.atomic == 1;
        c.touch_v(vd + (cmpx ? 3 : 1));
        const std::string x = "am_u64(v[" + num(vd) + "], v[" + num(vd + 1) + "])";
        const std::string cmpv = cmpx ? "am_u64(v[" + num(vd + 2) + "], v[" + num(vd + 3) + "])" : "uint64_t(0)";
        c.line("  if (AM_ACT) { uint64_t o = am_atomic64_" + suffix + "(im, " + ico + ", " + num(op.atomic) + "u, " + x + ", " + cmpv + ");" +
               (c.f(Field::GLC) ? " v[" + num(vd) + "] = uint(o); v[" + num(vd + 1) + "] = uint(o >> 32);" : "") + " }");
        break;
      }
      c.touch_v(vd + (op.atomic == 1 ? 1 : 0));
      const std::string cmpv = op.atomic == 1 ? "v[" + num(vd + 1) + "]" : "0u";
      c.line("  if (AM_ACT) { uint o = am_atomic_" + suffix + "(im, " + ico + ", " + num(op.atomic) + "u, v[" + num(vd) + "], " +
             cmpv + ");" + (c.f(Field::GLC) ? " v[" + num(vd) + "] = o;" : "") + " }");
      break;
    }
  }
  c.line("}");
  return true;
}

// D16 typed buffer access (the format from the V# or the instruction): `hi` uses the upper half.
bool buffer_d16(Ctx& c, int n, bool store, bool tbuffer, bool hi) {
  if (!buffer_address(c)) return false;
  const uint32_t vd = c.f(Field::VDATA);
  c.touch_v(vd + (n - 1) / 2);
  const std::string fmt = tbuffer ? num(c.f(Field::FORMAT)) + "u" : "((rs.w >> 12) & 0x7Fu)";
  c.line("  uint info = am_fmt_info(" + fmt + "); bool ints = (info & 7u) == 4u || (info & 7u) == 5u;");
  const auto half_of = [&](int k) {
    const std::string v = "v[" + num(vd + k / 2) + "]";
    return "((" + v + " >> " + (k % 2 || hi ? "16u" : "0u") + ") & 0xFFFFu)";
  };
  if (store) {
    std::string val = "uint4(";
    for (int k = 0; k < 4; ++k) {
      const std::string h = k < n ? half_of(k) : std::string("0u");
      val += (k ? ", " : "") + (k < n ? "(ints ? (((info & 7u) == 5u) ? asuint(int(" + h + " << 16) >> 16) : " + h +
                                         ") : asuint(f16tof32(" + h + ")))"
                                       : std::string("0u"));
    }
    c.line("  am_fmt_store(p, lim, info, " + num(n) + "u, " + val + "));");
  } else {
    c.line("  uint4 r = am_fmt_load(p, lim, info, rs.w);");
    c.line("  uint4 h = ints ? (r & 0xFFFFu) : uint4(am_f16(asfloat(r.x)), am_f16(asfloat(r.y)), am_f16(asfloat(r.z)), am_f16(asfloat(r.w)));");
    if (n == 1) {
      const std::string v = "v[" + num(vd) + "]";
      c.line("  " + v + " = " + (hi ? "(" + v + " & 0xFFFFu) | (h.x << 16);" : "(" + v + " & 0xFFFF0000u) | h.x;"));
    } else {
      static const char* const kc = "xyzw";
      for (int k = 0; k < n; k += 2) {
        c.line("  v[" + num(vd + k / 2) + "] = h." + std::string(1, kc[k]) +
               (k + 1 < n ? " | (h." + std::string(1, kc[k + 1]) + " << 16)" : std::string(" | (v[" + num(vd + k / 2) + "] & 0xFFFF0000u)")) + ";");
      }
    }
  }
  c.line("}");
  return true;
}

// ---- 16-bit ALU ----
using Handler = std::function<bool(Ctx&)>;
//
// A 16-bit source is the low half of its register, or with VOP3's op_sel bit the high one. The
// result goes to the low half (op_sel bit 3: the high one) and the other half keeps its bits:
// this GPU (GFX9 and later) preserves them. Inline float constants are the f16 ones.
bool form16(Ctx& c) {
  if (c.in->form == rd::Form::Dpp16 || c.in->form == rd::Form::Dpp8) return dpp_prelude(c);
  return true;
}
std::string src16(Ctx& c, int k) {
  const std::string x = vsrc(c, k, true);
  const bool hi = is_vop3(*c.in) && ((c.f(Field::OP_SEL) >> k) & 1);
  return "((" + x + (hi ? " >> 16u" : "") + ") & 0xFFFFu)";
}
std::string fsrc16(Ctx& c, int k) {
  std::string x = "f16tof32(" + src16(c, k) + ")";
  bool abs = false, neg = false;
  if (is_vop3(*c.in)) {
    abs = (c.f(Field::ABS) >> k) & 1;
    neg = (c.f(Field::NEG) >> k) & 1;
  } else if ((c.in->form == rd::Form::Sdwa || c.in->form == rd::Form::Dpp16) && k < 2) {
    abs = c.f(k == 0 ? Field::SRC0_ABS : Field::SRC1_ABS) != 0;
    neg = c.f(k == 0 ? Field::SRC0_NEG : Field::SRC1_NEG) != 0;
  }
  if (abs) x = "abs(" + x + ")";
  if (neg) x = "(-" + x + ")";
  return x;
}
void write16(Ctx& c, const std::string& value16) {
  const uint32_t d = vop_dst(c);
  const std::string v = c.vdst(d), x = "((" + value16 + ") & 0xFFFFu)";
  if (c.in->form == rd::Form::Sdwa) return c.vwrite(d, x);  // the destination select places it
  const bool hi = is_vop3(*c.in) && ((c.f(Field::OP_SEL) >> 3) & 1);
  c.vwrite(d, hi ? "((" + v + " & 0xFFFFu) | (" + x + " << 16))" : "((" + v + " & 0xFFFF0000u) | " + x + ")");
}
std::string f16_result(Ctx& c, const std::string& f) {
  return "am_f16(" + (is_vop3(*c.in) && c.f(Field::CLAMP) ? "saturate(" + f + ")" : f) + ")";
}
// Integer forms: A, B, C are 16-bit sources.
void int16(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!form16(c)) return false;
    const std::string e = body;
    const std::string a = src16(c, 0), b = e.find('B') != std::string::npos ? src16(c, 1) : "";
    const std::string d = e.find('C') != std::string::npos ? src16(c, 2) : "";
    write16(c, fill(e, a, b, d));
    return true;
  };
}
// Float forms: A, B, C are f16 sources as float.
void float16(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!form16(c)) return false;
    const std::string e = body;
    const std::string a = fsrc16(c, 0), b = e.find('B') != std::string::npos ? fsrc16(c, 1) : "";
    const std::string d = e.find('C') != std::string::npos ? fsrc16(c, 2) : "";
    write16(c, f16_result(c, fill(e, a, b, d)));
    return true;
  };
}
// Packed (VOP3P): both halves at once; per source, op_sel picks the half the low result
// reads and op_sel_hi the one the high result reads; NEG and NEG_HI negate them.
void packed16(std::unordered_map<std::string, Handler>& t, const char* name, const char* body, bool fl, int sources) {
  t[name] = [body, fl, sources](Ctx& c) {
    const uint32_t sel = c.f(Field::OP_SEL), selhi = c.f(Field::OP_SEL_HI) | c.f(Field::OP_SEL_HI_2) << 2;
    const uint32_t neg = c.f(Field::NEG), neghi = c.f(Field::NEG_HI);
    const rd::Field fields[] = {Field::SRC0, Field::SRC1, Field::SRC2};
    std::string lo[3], hi[3];
    for (int k = 0; k < sources; ++k) {
      const uint32_t code = c.f(fields[k]);
      // An inline constant is a 16-bit value both halves read (its f16 encoding for float ops),
      // as LLVM encodes splat constants (op_sel_hi left set); a literal is its 32 bits.
      std::string x = c.src(code, fl);
      if (code >= 128 && code <= 248) x = "((" + x + " & 0xFFFFu) * 0x10001u)";
      for (int h = 0; h < 2; ++h) {
        const bool upper = ((h ? selhi : sel) >> k) & 1;
        std::string v = "((" + x + (upper ? " >> 16u" : "") + ") & 0xFFFFu)";
        if (fl) {
          v = "f16tof32(" + v + ")";
          if (((h ? neghi : neg) >> k) & 1) v = "(-" + v + ")";
        }
        (h ? hi[k] : lo[k]) = v;
      }
    }
    const auto one = [&](const std::string* v) {
      std::string e = fill(body, v[0], v[1], v[2]);
      if (fl) e = "am_f16(" + (c.f(Field::CLAMP) ? "saturate(" + e + ")" : e) + ")";
      return "((" + e + ") & 0xFFFFu)";
    };
    c.vwrite(vop_dst(c), "(" + one(lo) + " | (" + one(hi) + " << 16))");
    return true;
  };
}

// A 64-bit float source (as a double): a register pair or a constant (the f64 inline values; a
// literal is the high dword), with VOP3's abs and neg.
std::string f64src(Ctx& c, int k) {
  static const rd::Field fields[] = {Field::SRC0, Field::SRC1, Field::SRC2};
  const uint32_t code = c.f(fields[k]);
  std::string v;
  if (code >= 240 && code <= 248) {
    static const char* const kConst[] = {"0.5", "-0.5", "1.0", "-1.0", "2.0", "-2.0", "4.0", "-4.0", "0.15915494309189535"};
    v = "double(" + std::string(kConst[code - 240]) + "L)";
  } else if (code == 255) {
    v = "asdouble(0u, " + hex32(c.in->literal()) + ")";
  } else {
    const std::string u = c.src64(code);
    v = "asdouble(uint(" + u + "), uint(" + u + " >> 32))";
  }
  if (is_vop3(*c.in)) {
    if ((c.f(Field::ABS) >> k) & 1) v = "abs(" + v + ")";
    if ((c.f(Field::NEG) >> k) & 1) v = "(-" + v + ")";
  }
  return v;
}
// A double result into VDST's pair, with VOP3's output modifier and clamp.
void write_f64(Ctx& c, std::string r) {
  if (is_vop3(*c.in)) {
    switch (c.f(Field::OMOD)) {
      case 1: r = "(" + r + ") * 2.0L"; break;
      case 2: r = "(" + r + ") * 4.0L"; break;
      case 3: r = "(" + r + ") * 0.5L"; break;
      default: break;
    }
    if (c.f(Field::CLAMP)) r = "clamp(" + r + ", 0.0L, 1.0L)";
  }
  const uint32_t d = c.f(Field::VDST);
  c.touch_v(d + 1);
  c.line("{ double r = " + r + "; uint lo, hi; asuint(r, lo, hi);");
  c.vwrites({{d, "lo"}, {d + 1, "hi"}});
  c.line("}");
}

// ---- the instruction table ----

using Handler = std::function<bool(Ctx&)>;

void float_unary(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!vector_form(c)) return false;
    c.vwrite(vop_dst(c), fresult(c, fill(body, fsrc(c, 0))));
    return true;
  };
}
void float_binary(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!vector_form(c)) return false;
    const std::string a = fsrc(c, 0), b = fsrc(c, 1);
    c.vwrite(vop_dst(c), fresult(c, fill(body, a, b)));
    return true;
  };
}
void float_ternary(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!vector_form(c) || !is_vop3(*c.in)) return c.fail(std::string(c.in->info->name));
    const std::string a = fsrc(c, 0), b = fsrc(c, 1), d = fsrc(c, 2);
    c.vwrite(vop_dst(c), fresult(c, fill(body, a, b, d)));
    return true;
  };
}
// Integer forms: A, B, C are uint sources; `vop3_only` for three-source ones.
void int_op(std::unordered_map<std::string, Handler>& t, const char* name, const char* body) {
  t[name] = [body](Ctx& c) {
    if (!vector_form(c)) return false;
    const std::string e = body;
    const bool three = e.find('C') != std::string::npos;
    if (three && !is_vop3(*c.in)) return c.fail(std::string(c.in->info->name));
    const std::string a = vsrc(c, 0);
    const std::string b = e.find('B') != std::string::npos ? vsrc(c, 1) : "";
    const std::string d = three ? vsrc(c, 2) : "";
    c.vwrite(vop_dst(c), fill(e, a, b, d));
    return true;
  };
}

// Compares: VOPC writes VCC (v_cmpx: EXEC), VOP3 the SGPR(s) in its VDST field.
void compare(std::unordered_map<std::string, Handler>& t, const std::string& name, const std::string& cond, bool fl,
             bool is64 = false, bool f16 = false) {
  for (const bool x : {false, true}) {
    const std::string full = (x ? "v_cmpx_" : "v_cmp_") + name;
    t[full] = [cond, fl, x, is64, f16](Ctx& c) {
      if (!vector_form(c)) return false;
      std::string a, b;
      if (f16) {  // the low halves
        a = fsrc16(c, 0);
        b = fsrc16(c, 1);
      } else if (is64) {
        a = c.src64(c.f(Field::SRC0));
        b = is_vop3(*c.in) ? c.src64(c.f(Field::SRC1)) : "am_u64(v[" + num(c.f(Field::VSRC1)) + "], v[" + num(c.f(Field::VSRC1) + 1) + "])";
      } else if (fl) {
        a = fsrc(c, 0);
        b = fsrc(c, 1);
      } else {
        a = vsrc(c, 0);
        b = vsrc(c, 1);
      }
      // The result is the compare where the lane is on, 0 where it is off (v_cmpx: the new EXEC).
      uint32_t dst = is_vop3(*c.in) ? c.f(Field::VDST) : 106;
      if (c.in->form == rd::Form::Sdwa && c.f(Field::SD)) dst = c.f(Field::SDST);
      if (x) dst = 126;
      else if (dst != 125 && dst > 105 && dst != 106 && dst != 126) return c.fail("compare destination " + num(dst));
      c.set_mask(dst, "and(" + fill(cond, a, b) + ", " + c.act() + ")");
      return true;
    };
  }
}

const std::unordered_map<std::string, Handler>& table() {
  static const std::unordered_map<std::string, Handler> handlers = [] {
    std::unordered_map<std::string, Handler> t;

    // -- vector floats --
    float_binary(t, "v_add_f32", "A + B");
    float_binary(t, "v_sub_f32", "A - B");
    float_binary(t, "v_subrev_f32", "B - A");
    float_binary(t, "v_mul_f32", "A * B");
    // DX9 rules: 0 times anything (infinity and NaN too) is 0. A denormal counts as 0 (RDNA 2
    // flushes it), tested on the exponent bits so the host's own denormal mode cannot keep it:
    // with `A == 0.0f` a denormal times an infinity gave infinities and NaNs (the deferred lights:
    // ~11,600 NaN texels a frame, peaks 65,504; frame lab, run 1202-0836). The reference does
    // the same (victory emit/lower.rs legacy_mul, upstream 704d25eddb).
    t["v_mul_legacy_f32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      const std::string a = fsrc(c, 0), b = fsrc(c, 1);
      const char* body = c.input && c.input->legacy_mul_plain_zero
                             ? "select(or(A == 0.0f, B == 0.0f), 0.0f, A * B)"  // the older form (TranslateInput)
                             : "select(or((asuint(A) & 0x7F800000u) == 0u, (asuint(B) & 0x7F800000u) == 0u), 0.0f, A * B)";
      c.vwrite(vop_dst(c), fresult(c, fill(body, a, b)));
      return true;
    };
    float_binary(t, "v_max_f32", "max(A, B)");
    float_binary(t, "v_min_f32", "min(A, B)");
    float_binary(t, "v_ldexp_f32", "ldexp(A, float(asint(B)))");
    float_unary(t, "v_rcp_f32", "rcp(X)");
    float_unary(t, "v_rcp_iflag_f32", "rcp(X)");
    float_unary(t, "v_rsq_f32", "rsqrt(X)");
    float_unary(t, "v_sqrt_f32", "sqrt(X)");
    float_unary(t, "v_exp_f32", "exp2(X)");
    float_unary(t, "v_log_f32", "log2(X)");
    // The hardware's sine and cosine take turns, not radians.
    float_unary(t, "v_sin_f32", "sin(X * 6.2831853f)");
    float_unary(t, "v_cos_f32", "cos(X * 6.2831853f)");
    float_unary(t, "v_fract_f32", "frac(X)");
    float_unary(t, "v_trunc_f32", "trunc(X)");
    float_unary(t, "v_floor_f32", "floor(X)");
    float_unary(t, "v_ceil_f32", "ceil(X)");
    float_unary(t, "v_rndne_f32", "round(X)");
    float_ternary(t, "v_fma_f32", "mad(A, B, C)");
    float_ternary(t, "v_mad_f32", "mad(A, B, C)");
    t["v_fma_legacy_f32"] = [](Ctx& c) {
      if (!vector_form(c) || !is_vop3(*c.in)) return c.fail(std::string(c.in->info->name));
      const std::string a = fsrc(c, 0), b = fsrc(c, 1), d = fsrc(c, 2);
      const char* body = c.input && c.input->legacy_mul_plain_zero
                             ? "(select(or(A == 0.0f, B == 0.0f), 0.0f, A * B) + C)"  // the older form (TranslateInput)
                             : "(select(or((asuint(A) & 0x7F800000u) == 0u, (asuint(B) & 0x7F800000u) == 0u), 0.0f, A * B) + C)";
      c.vwrite(vop_dst(c), fresult(c, fill(body, a, b, d)));
      return true;
    };
    float_ternary(t, "v_max3_f32", "max(A, max(B, C))");
    float_ternary(t, "v_min3_f32", "min(A, min(B, C))");
    float_ternary(t, "v_med3_f32", "max(min(A, B), min(max(A, B), C))");
    // dst = A * B + dst.
    for (const char* name : {"v_fmac_f32", "v_mac_f32"}) {
      t[name] = [](Ctx& c) {
        if (!vector_form(c)) return false;
        const uint32_t d = vop_dst(c);
        c.vwrite(d, fresult(c, "mad(" + fsrc(c, 0) + ", " + fsrc(c, 1) + ", asfloat(" + c.vdst(d) + "))"));
        return true;
      };
    }
    // The literal is K: fmamk A * K + B, fmaak A * B + K.
    for (const auto& [name, mk] : {std::pair{"v_fmamk_f32", true}, {"v_madmk_f32", true}, {"v_fmaak_f32", false}, {"v_madak_f32", false}}) {
      t[name] = [mk = mk](Ctx& c) {
        const std::string a = fsrc(c, 0), b = fsrc(c, 1), k = "asfloat(" + hex32(c.in->literal()) + ")";
        c.vwrite(vop_dst(c), "asuint(" + (mk ? "mad(" + a + ", " + k + ", " + b + ")" : "mad(" + a + ", " + b + ", " + k + ")") + ")");
        return true;
      };
    }

    // -- 16-bit and packed --
    int16(t, "v_lshrrev_b16", "(B >> (A & 15u))");
    int16(t, "v_lshlrev_b16", "(B << (A & 15u))");
    int16(t, "v_ashrrev_i16", "asuint((asint(B << 16) >> 16) >> (A & 15u))");
    int16(t, "v_add_nc_u16", "(A + B)");
    int16(t, "v_sub_nc_u16", "(A - B)");
    int16(t, "v_mul_lo_u16", "(A * B)");
    int16(t, "v_max_u16", "max(A, B)");
    int16(t, "v_min_u16", "min(A, B)");
    int16(t, "v_max_i16", "asuint(max(asint(A << 16) >> 16, asint(B << 16) >> 16))");
    int16(t, "v_min_i16", "asuint(min(asint(A << 16) >> 16, asint(B << 16) >> 16))");
    float16(t, "v_add_f16", "(A + B)");
    float16(t, "v_sub_f16", "(A - B)");
    float16(t, "v_subrev_f16", "(B - A)");
    float16(t, "v_mul_f16", "(A * B)");
    float16(t, "v_max_f16", "max(A, B)");
    float16(t, "v_min_f16", "min(A, B)");
    float16(t, "v_min3_f16", "min(A, min(B, C))");
    float16(t, "v_max3_f16", "max(A, max(B, C))");
    float16(t, "v_med3_f16", "max(min(A, B), min(max(A, B), C))");
    float16(t, "v_fma_f16", "mad(A, B, C)");
    float16(t, "v_rcp_f16", "rcp(A)");
    float16(t, "v_sqrt_f16", "sqrt(A)");
    float16(t, "v_rsq_f16", "rsqrt(A)");
    float16(t, "v_floor_f16", "floor(A)");
    float16(t, "v_fract_f16", "frac(A)");
    float16(t, "v_trunc_f16", "trunc(A)");
    float16(t, "v_ceil_f16", "ceil(A)");
    float16(t, "v_rndne_f16", "round(A)");
    float16(t, "v_exp_f16", "exp2(A)");
    float16(t, "v_log_f16", "log2(A)");
    float16(t, "v_sin_f16", "sin(A * 6.2831853f)");
    float16(t, "v_cos_f16", "cos(A * 6.2831853f)");
    t["v_fmac_f16"] = [](Ctx& c) {
      if (!form16(c)) return false;
      write16(c, f16_result(c, "mad(" + fsrc16(c, 0) + ", " + fsrc16(c, 1) + ", f16tof32(" + c.vdst(vop_dst(c)) + " & 0xFFFFu))"));
      return true;
    };
    packed16(t, "v_pk_add_f16", "(A + B)", true, 2);
    packed16(t, "v_pk_mul_f16", "(A * B)", true, 2);
    packed16(t, "v_pk_fma_f16", "mad(A, B, C)", true, 3);
    packed16(t, "v_pk_max_f16", "max(A, B)", true, 2);
    packed16(t, "v_pk_min_f16", "min(A, B)", true, 2);
    packed16(t, "v_pk_add_u16", "(A + B)", false, 2);
    packed16(t, "v_pk_sub_u16", "(A - B)", false, 2);
    packed16(t, "v_pk_mul_lo_u16", "(A * B)", false, 2);
    packed16(t, "v_pk_lshlrev_b16", "(B << (A & 15u))", false, 2);
    packed16(t, "v_pk_lshrrev_b16", "(B >> (A & 15u))", false, 2);

    // -- conversions --
    float_unary(t, "v_cvt_f32_u32", "float(asuint(X))");
    float_unary(t, "v_cvt_f32_i32", "float(asint(X))");
    for (int n = 0; n < 4; ++n) {
      t["v_cvt_f32_ubyte" + std::to_string(n)] = [n](Ctx& c) {
        if (!vector_form(c)) return false;
        c.vwrite(vop_dst(c), fresult(c, "float((" + vsrc(c, 0) + " >> " + std::to_string(8 * n) + "u) & 0xFFu)"));
        return true;
      };
    }
    int_op(t, "v_cvt_u32_f32", "am_cvt_u32(asfloat(A))");
    int_op(t, "v_cvt_i32_f32", "asuint(am_cvt_i32(asfloat(A)))");
    t["v_cvt_f32_f16"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      c.vwrite(vop_dst(c), fresult(c, "f16tof32(" + vsrc(c, 0, true) + ")"));
      return true;
    };
    t["v_cvt_f16_f32"] = [](Ctx& c) {
      if (!form16(c)) return false;
      write16(c, f16_result(c, fsrc(c, 0)));
      return true;
    };
    // 16-bit integers to halves.
    t["v_cvt_f16_u16"] = [](Ctx& c) {
      if (!form16(c)) return false;
      write16(c, f16_result(c, "float(" + src16(c, 0) + ")"));
      return true;
    };
    t["v_cvt_f16_i16"] = [](Ctx& c) {
      if (!form16(c)) return false;
      write16(c, f16_result(c, "float(asint(" + src16(c, 0) + " << 16u) >> 16)"));
      return true;
    };
    // Round toward zero: f32tof16 does that (on the GPUs tested); am_f16 rounds to nearest even.
    int_op(t, "v_cvt_pkrtz_f16_f32", "(f32tof16(asfloat(A)) | (f32tof16(asfloat(B)) << 16))");
    // Two f16 into one register: op_sel picks each source's half, abs and neg act on its sign.
    t["v_pack_b32_f16"] = [](Ctx& c) {
      if (!form16(c)) return false;
      std::string h[2];
      for (int k = 0; k < 2; ++k) {
        h[k] = src16(c, k);
        if (is_vop3(*c.in) && ((c.f(Field::ABS) >> k) & 1)) h[k] = "(" + h[k] + " & 0x7FFFu)";
        if (is_vop3(*c.in) && ((c.f(Field::NEG) >> k) & 1)) h[k] = "(" + h[k] + " ^ 0x8000u)";
      }
      c.vwrite(vop_dst(c), "(" + h[0] + " | (" + h[1] + " << 16))");
      return true;
    };
    int_op(t, "v_cvt_pk_u8_f32", "am_cvt_pk_u8(asfloat(A), B, C)");

    // -- vector integers and bits --
    int_op(t, "v_mov_b32", "A");
    int_op(t, "v_and_b32", "(A & B)");
    int_op(t, "v_or_b32", "(A | B)");
    int_op(t, "v_xor_b32", "(A ^ B)");
    int_op(t, "v_not_b32", "(~A)");
    int_op(t, "v_add_nc_u32", "(A + B)");
    int_op(t, "v_sub_nc_u32", "(A - B)");
    int_op(t, "v_subrev_nc_u32", "(B - A)");
    int_op(t, "v_lshlrev_b32", "(B << (A & 31u))");
    int_op(t, "v_lshrrev_b32", "(B >> (A & 31u))");
    int_op(t, "v_ashrrev_i32", "asuint(asint(B) >> (A & 31u))");
    int_op(t, "v_max_u32", "max(A, B)");
    int_op(t, "v_min_u32", "min(A, B)");
    int_op(t, "v_max_i32", "asuint(max(asint(A), asint(B)))");
    int_op(t, "v_min_i32", "asuint(min(asint(A), asint(B)))");
    int_op(t, "v_mul_lo_u32", "(A * B)");
    int_op(t, "v_mul_hi_u32", "uint((uint64_t(A) * uint64_t(B)) >> 32)");
    int_op(t, "v_mul_hi_i32", "uint(uint64_t(int64_t(asint(A)) * int64_t(asint(B))) >> 32)");
    int_op(t, "v_mul_u32_u24", "((A & 0xFFFFFFu) * (B & 0xFFFFFFu))");
    int_op(t, "v_mad_u32_u24", "((A & 0xFFFFFFu) * (B & 0xFFFFFFu) + C)");
    int_op(t, "v_mul_i32_i24", "asuint((asint(A << 8) >> 8) * (asint(B << 8) >> 8))");
    int_op(t, "v_mul_hi_i32_i24", "uint(uint64_t(int64_t(asint(A << 8) >> 8) * int64_t(asint(B << 8) >> 8)) >> 32)");
    int_op(t, "v_mul_hi_u32_u24", "uint((uint64_t(A & 0xFFFFFFu) * uint64_t(B & 0xFFFFFFu)) >> 32)");
    int_op(t, "v_mad_i32_i24", "asuint((asint(A << 8) >> 8) * (asint(B << 8) >> 8) + asint(C))");
    int_op(t, "v_bfe_u32", "am_bfe_u32(A, B, C)");
    int_op(t, "v_bfm_b32", "(((1u << (A & 31u)) - 1u) << (B & 31u))");
    int_op(t, "v_bfe_i32", "am_bfe_i32(A, B, C)");
    int_op(t, "v_bfi_b32", "((A & B) | (~A & C))");
    int_op(t, "v_lshl_add_u32", "((A << (B & 31u)) + C)");
    int_op(t, "v_add_lshl_u32", "((A + B) << (C & 31u))");
    int_op(t, "v_lshl_or_b32", "((A << (B & 31u)) | C)");
    int_op(t, "v_and_or_b32", "((A & B) | C)");
    int_op(t, "v_or3_b32", "(A | B | C)");
    int_op(t, "v_add3_u32", "(A + B + C)");
    int_op(t, "v_xad_u32", "((A ^ B) + C)");
    int_op(t, "v_med3_i32", "asuint(max(min(asint(A), asint(B)), min(max(asint(A), asint(B)), asint(C))))");
    int_op(t, "v_med3_u32", "max(min(A, B), min(max(A, B), C))");
    int_op(t, "v_max3_u32", "max(A, max(B, C))");
    int_op(t, "v_min3_u32", "min(A, min(B, C))");
    int_op(t, "v_perm_b32", "am_perm(A, B, C)");
    int_op(t, "v_bfrev_b32", "reversebits(A)");
    int_op(t, "v_ffbl_b32", "firstbitlow(A)");
    int_op(t, "v_bcnt_u32_b32", "(countbits(A) + B)");
    int_op(t, "v_mbcnt_lo_u32_b32", "(countbits(A & am_lanes_below_lo()) + B)");
    int_op(t, "v_mbcnt_hi_u32_b32", "(countbits(A & am_lanes_below_hi()) + B)");
    int_op(t, "v_alignbit_b32", "uint(am_u64(B, A) >> (C & 31u))");
    int_op(t, "v_alignbyte_b32", "uint(am_u64(B, A) >> ((C & 3u) * 8u))");
    int_op(t, "v_ffbh_u32", "select(A == 0u, 0xFFFFFFFFu, 31u - firstbithigh(A))");
    // The first bit from the top that differs from the sign; none (0 or -1): all ones.
    int_op(t, "v_ffbh_i32", "select(or(asint(A) == 0, asint(A) == -1), 0xFFFFFFFFu, 31u - firstbithigh(asint(A)))");
    int_op(t, "v_xnor_b32", "(~(A ^ B))");
    int_op(t, "v_cvt_floor_i32_f32", "asuint(am_cvt_i32(floor(asfloat(A))))");
    int_op(t, "v_cvt_rpi_i32_f32", "asuint(am_cvt_i32(floor(asfloat(A) + 0.5f)))");
    // Cube maps: face id, the face's s and t, and twice the major axis.
    float_ternary(t, "v_cubeid_f32", "am_cube(A, B, C).x");
    float_ternary(t, "v_cubesc_f32", "am_cube(A, B, C).y");
    float_ternary(t, "v_cubetc_f32", "am_cube(A, B, C).z");
    float_ternary(t, "v_cubema_f32", "am_cube(A, B, C).w");
    // Mixed precision: each source is f32, or with op_sel_hi a half (op_sel: the high one);
    // NEG_HI is abs here. mixlo / mixhi round the result to a half in that half of the register.
    for (const auto& [name, to] : {std::pair{"v_fma_mix_f32", 0}, {"v_fma_mixlo_f16", 1}, {"v_fma_mixhi_f16", 2}}) {
      t[name] = [to = to](Ctx& c) {
        const uint32_t sel = c.f(Field::OP_SEL), hi = c.f(Field::OP_SEL_HI) | c.f(Field::OP_SEL_HI_2) << 2;
        const uint32_t neg = c.f(Field::NEG), abs = c.f(Field::NEG_HI);
        std::string x[3];
        for (int k = 0; k < 3; ++k) {
          const bool half = (hi >> k) & 1;
          const std::string r = vsrc(c, k, half);
          x[k] = half ? "f16tof32((" + r + " >> " + ((sel >> k) & 1 ? "16u" : "0u") + ") & 0xFFFFu)" : "asfloat(" + r + ")";
          if ((abs >> k) & 1) x[k] = "abs(" + x[k] + ")";
          if ((neg >> k) & 1) x[k] = "(-" + x[k] + ")";
        }
        std::string r = "mad(" + x[0] + ", " + x[1] + ", " + x[2] + ")";
        if (c.f(Field::CLAMP)) r = "saturate(" + r + ")";
        const uint32_t d = vop_dst(c);
        if (to == 0) c.vwrite(d, "asuint(" + r + ")");
        else if (to == 1) c.vwrite(d, "((" + c.vdst(d) + " & 0xFFFF0000u) | am_f16(" + r + "))");
        else c.vwrite(d, "((" + c.vdst(d) + " & 0xFFFFu) | (am_f16(" + r + ") << 16))");
        return true;
      };
    }
    // Lane permutes: lane l reads src0 from the lane src1/src2 name for it (four bits a lane), in
    // its own row (permlane16) or the other row of its half (permlanex16). op_sel: FI, BOUND_CTRL.
    for (const bool cross : {false, true}) {
      t[cross ? "v_permlanex16_b32" : "v_permlane16_b32"] = [cross](Ctx& c) {
        const uint32_t r = c.f(Field::SRC0) - 256, d = vop_dst(c), sel = c.f(Field::OP_SEL);
        if (c.f(Field::SRC0) < 256) return c.fail("permlane source");
        c.touch_v(r);
        const std::string s1 = c.src(c.f(Field::SRC1)), s2 = c.src(c.f(Field::SRC2));
        c.line("{ uint i = am_lane & 15u; uint k = i < 8u ? (" + s1 + " >> (i * 4u)) & 15u : (" + s2 + " >> ((i - 8u) * 4u)) & 15u;");
        c.line(std::string("  uint l = ") + (cross ? "((am_lane & ~15u) ^ 16u)" : "(am_lane & ~15u)") + " | k;");
        c.line("  uint x = WaveReadLaneAt(v[" + num(r) + "], l);");
        c.line(std::string("  bool ok = ") + ((sel & 1) ? "true" : "am_lane_on(l)") + ";");
        c.vwrite(d, "select(ok, x, " + std::string((sel & 2) ? "0u" : c.vdst(d)) + ")");
        c.line("}");
        return true;
      };
    }
    t["v_nop"] = [](Ctx&) { return true; };
    t["v_lshlrev_b64"] = [](Ctx& c) {
      if (!plain_form(c)) return false;
      const uint32_t d = vop_dst(c);
      c.touch_v(d + 1);
      c.line("{ uint64_t r = " + c.src64(c.f(Field::SRC1)) + " << (" + vsrc(c, 0) + " & 63u);");
      c.vwrites({{d, "uint(r)"}, {d + 1, "uint(r >> 32)"}});
      c.line("}");
      return true;
    };
    t["v_lshrrev_b64"] = [](Ctx& c) {
      if (!plain_form(c)) return false;
      const uint32_t d = vop_dst(c);
      c.touch_v(d + 1);
      c.line("{ uint64_t r = " + c.src64(c.f(Field::SRC1)) + " >> (" + vsrc(c, 0) + " & 63u);");
      c.vwrites({{d, "uint(r)"}, {d + 1, "uint(r >> 32)"}});
      c.line("}");
      return true;
    };
    // VOP2: VCC picks src1; VOP3: the mask in src2.
    t["v_cndmask_b32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      std::string mask;
      if (is_vop3(*c.in)) {
        const uint32_t m = c.f(Field::SRC2);
        if (m > 107 && m != 126) return c.fail("v_cndmask_b32 mask " + num(m));
        mask = c.lane_bit(m);
        c.vwrite(vop_dst(c), "select(" + mask + ", asuint(" + fsrc(c, 1) + "), asuint(" + fsrc(c, 0) + "))");
      } else {
        mask = c.lane_bit(106);
        c.vwrite(vop_dst(c), "select(" + mask + ", " + vsrc(c, 1) + ", " + vsrc(c, 0) + ")");
      }
      return true;
    };
    // Carry: VOP3b writes the carry mask to its SDST; VOP2 reads and writes VCC.
    t["v_add_co_u32"] = [](Ctx& c) {
      if (!plain_form(c) || !is_vop3(*c.in)) return c.fail("v_add_co_u32 form");
      const uint32_t sd = c.f(Field::SDST);
      c.line("{ uint a = " + vsrc(c, 0) + ", b = " + vsrc(c, 1) + "; uint r = a + b; bool cy = r < a;");
      c.vwrite(vop_dst(c), "r");
      c.set_mask(sd, "and(cy, AM_ACT != 0u)");
      c.line("}");
      return true;
    };
    // VOP3B: D (64 bits) = S0 * S1 + S2 (64 bits); SDST gets each lane's carry out of the add.
    t["v_mad_u64_u32"] = [](Ctx& c) {
      if (!plain_form(c) || !is_vop3(*c.in)) return c.fail("v_mad_u64_u32 form");
      const uint32_t sd = c.f(Field::SDST), d = vop_dst(c);
      c.touch_v(d + 1);
      c.line("{ uint64_t a = " + c.src64(c.f(Field::SRC2)) + "; uint64_t r = uint64_t(" + vsrc(c, 0) + ") * uint64_t(" + vsrc(c, 1) +
             ") + a; bool cy = r < a;");
      c.vwrites({{d, "uint(r)"}, {d + 1, "uint(r >> 32)"}});
      c.set_mask(sd, "and(cy, AM_ACT != 0u)");
      c.line("}");
      return true;
    };
    // With carry in (VCC, or VOP3's SRC2) and out (VCC, or SDST): a + b + ci; the subtractions
    // a - b - ci (subrev: b - a - ci) with the borrow as the carry out.
    for (const int mode : {0, 1, 2}) {
      static const char* const kNames[] = {"v_add_co_ci_u32", "v_sub_co_ci_u32", "v_subrev_co_ci_u32"};
      t[kNames[mode]] = [mode](Ctx& c) {
        if (!plain_form(c)) return false;
        const bool vop3 = is_vop3(*c.in);
        const uint32_t in = vop3 ? c.f(Field::SRC2) : 106, out = vop3 ? c.f(Field::SDST) : 106;
        if (in > 107 && in != 126) return c.fail(std::string(kNames[mode]) + " carry in " + num(in));
        c.line("{ uint a = " + vsrc(c, mode == 2 ? 1 : 0) + ", b = " + vsrc(c, mode == 2 ? 0 : 1) + "; uint ci = uint(" + c.lane_bit(in) + ");");
        if (mode == 0) c.line("  uint r = a + b + ci; bool cy = (uint64_t(a) + b + ci) > 0xFFFFFFFFull;");
        else c.line("  uint r = a - b - ci; bool cy = (uint64_t(b) + ci) > uint64_t(a);");
        c.vwrite(vop_dst(c), "r");
        c.set_mask(out, "and(cy, AM_ACT != 0u)");
        c.line("}");
        return true;
      };
    }
    // -- 64-bit floats (VOP3): sources are register pairs or constants (the f64 inline values; a
    // literal is the high dword) --
    {
      struct F64 {
        const char* name;
        const char* body;
        int sources;
      };
      static const F64 kF64[] = {{"v_add_f64", "(A + B)", 2}, {"v_mul_f64", "(A * B)", 2}, {"v_fma_f64", "fma(A, B, C)", 3},
                                 {"v_max_f64", "max(A, B)", 2}, {"v_min_f64", "min(A, B)", 2}};
      for (const F64& op : kF64) {
        t[op.name] = [op](Ctx& c) {
          if (!is_vop3(*c.in) || c.in->form != rd::Form::Plain) return c.fail(std::string(op.name) + " form");
          std::string x[3];
          for (int k = 0; k < op.sources; ++k) x[k] = f64src(c, k);
          write_f64(c, fill(op.body, x[0], x[1], x[2]));
          return true;
        };
      }
      t["v_rcp_f64"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_rcp_f64 form");
        write_f64(c, "(1.0L / " + f64src(c, 0) + ")");
        return true;
      };
      // Conversions to and from doubles; to integers they saturate, as the hardware does (NaN: 0).
      t["v_cvt_f64_f32"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_f64_f32 form");
        write_f64(c, "double(" + fsrc(c, 0) + ")");
        return true;
      };
      t["v_cvt_f64_i32"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_f64_i32 form");
        write_f64(c, "double(asint(" + vsrc(c, 0) + "))");
        return true;
      };
      t["v_cvt_f64_u32"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_f64_u32 form");
        write_f64(c, "double(" + vsrc(c, 0) + ")");
        return true;
      };
      t["v_cvt_f32_f64"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_f32_f64 form");
        c.vwrite(vop_dst(c), fresult(c, "float(" + f64src(c, 0) + ")"));
        return true;
      };
      t["v_cvt_i32_f64"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_i32_f64 form");
        const std::string x = f64src(c, 0);
        c.vwrite(vop_dst(c), "asuint(select(" + x + " != " + x + ", 0, int(clamp(" + x + ", -2147483648.0L, 2147483647.0L))))");
        return true;
      };
      t["v_cvt_u32_f64"] = [](Ctx& c) {
        if (c.in->form != rd::Form::Plain) return c.fail("v_cvt_u32_f64 form");
        const std::string x = f64src(c, 0);
        c.vwrite(vop_dst(c), "select(" + x + " != " + x + ", 0u, uint(clamp(" + x + ", 0.0L, 4294967295.0L)))");
        return true;
      };
    }

    // -- compares --
    struct Cmp {
      const char* name;
      const char* cond;
    };
    const Cmp fcmp[] = {{"f", "false"},        {"lt", "A < B"},  {"eq", "A == B"}, {"le", "A <= B"},
                        {"gt", "A > B"},       {"lg", "or(A < B, A > B)"}, {"ge", "A >= B"},
                        {"o", "and(A == A, B == B)"}, {"u", "or(A != A, B != B)"}, {"nge", "!(A >= B)"},
                        {"nlg", "!or(A < B, A > B)"}, {"ngt", "!(A > B)"}, {"nle", "!(A <= B)"}, {"neq", "!(A == B)"},
                        {"nlt", "!(A < B)"}, {"tru", "true"}};
    for (const Cmp& x : fcmp) {
      compare(t, std::string(x.name) + "_f32", x.cond, true);
      compare(t, std::string(x.name) + "_f16", x.cond, true, false, true);
    }
    const Cmp icmp[] = {{"f", "false"}, {"lt", "A < B"}, {"eq", "A == B"}, {"le", "A <= B"}, {"gt", "A > B"},
                        {"ne", "A != B"}, {"ge", "A >= B"}, {"t", "true"}};
    for (const Cmp& x : icmp) {
      compare(t, std::string(x.name) + "_u32", x.cond, false);
      compare(t, std::string(x.name) + "_i32", fill(x.cond, "asint(A)", "asint(B)"), false);
      compare(t, std::string(x.name) + "_u64", x.cond, false, true);
      // 16-bit integer compares: the low halves (op_sel's high halves are not read yet).
      compare(t, std::string(x.name) + "_u16", fill(x.cond, "(A & 0xFFFFu)", "(B & 0xFFFFu)"), false);
      compare(t, std::string(x.name) + "_i16", fill(x.cond, "(asint(A << 16) >> 16)", "(asint(B << 16) >> 16)"), false);
    }
    compare(t, "class_f32", "am_class(A, asuint(B))", false);

    // -- lanes --
    t["v_readfirstlane_b32"] = [](Ctx& c) {
      // Pixel shaders with lanes as threads: HLSL's own first-lane read. Their helper-lane test
      // (IsHelperLane), quad reads (s_wqm) and a ballot feeding WaveReadLaneAt together crash
      // AMD's compiler (amdxc64, a null read in its LDS-atomic code; reproduced with
      // d3d12x_graphics_pipeline_from_files).
      if (c.lane && c.input->stage == HwStage::Ps) c.line(c.sdst(c.f(Field::VDST)) + " = WaveReadLaneFirst(" + vsrc(c, 0) + ");");
      else c.line(c.sdst(c.f(Field::VDST)) + " = WaveReadLaneAt(" + vsrc(c, 0) + ", am_first_active());");
      return true;
    };
    t["v_readlane_b32"] = [](Ctx& c) {
      c.line(c.sdst(c.f(Field::VDST)) + " = WaveReadLaneAt(" + vsrc(c, 0) + ", " + vsrc(c, 1) + " & " +
             (c.wave64 ? "63u" : "31u") + ");");
      return true;
    };
    t["v_writelane_b32"] = [](Ctx& c) {
      c.line("if (am_lane == (" + vsrc(c, 1) + " & " + (c.wave64 ? "63u" : "31u") + ")) " + c.vdst(vop_dst(c)) + " = " +
             vsrc(c, 0) + ";");
      return true;
    };

    // -- scalar ALU --
    struct S2 {
      const char* name;
      const char* expr;  // A, B: the sources; the result r
      const char* scc;   // with r, a, b; "" keeps SCC
    };
    const S2 sop2[] = {
        {"s_add_u32", "A + B", "r < a"},
        {"s_sub_u32", "A - B", "b > a"},
        {"s_addc_u32", "A + B + uint(scc)", "(uint64_t(a) + b + uint(scc)) > 0xFFFFFFFFull"},
        {"s_subb_u32", "A - B - uint(scc)", "(uint64_t(b) + uint(scc)) > a"},
        {"s_add_i32", "A + B", "((~(a ^ b)) & (a ^ r)) >> 31 != 0"},
        {"s_sub_i32", "A - B", "((a ^ b) & (a ^ r)) >> 31 != 0"},
        {"s_and_b32", "A & B", "r != 0u"},
        {"s_or_b32", "A | B", "r != 0u"},
        {"s_xor_b32", "A ^ B", "r != 0u"},
        {"s_andn2_b32", "A & ~B", "r != 0u"},
        {"s_orn2_b32", "A | ~B", "r != 0u"},
        {"s_nand_b32", "~(A & B)", "r != 0u"},
        {"s_nor_b32", "~(A | B)", "r != 0u"},
        {"s_xnor_b32", "~(A ^ B)", "r != 0u"},
        {"s_lshl_b32", "A << (B & 31u)", "r != 0u"},
        {"s_lshr_b32", "A >> (B & 31u)", "r != 0u"},
        {"s_ashr_i32", "asuint(asint(A) >> (B & 31u))", "r != 0u"},
        {"s_min_u32", "min(A, B)", "r == a"},
        {"s_max_u32", "max(A, B)", "r == a"},
        {"s_min_i32", "asuint(min(asint(A), asint(B)))", "r == a"},
        {"s_max_i32", "asuint(max(asint(A), asint(B)))", "r == a"},
        {"s_mul_i32", "A * B", ""},
        {"s_mul_hi_u32", "uint((uint64_t(A) * uint64_t(B)) >> 32)", ""},
        {"s_bfe_u32", "am_bfe_u32(A, B & 31u, (B >> 16) & 0x7Fu)", "r != 0u"},
        {"s_bfe_i32", "am_bfe_i32(A, B & 31u, (B >> 16) & 0x7Fu)", "r != 0u"},
        {"s_bfm_b32", "((1u << (A & 31u)) - 1u) << (B & 31u)", ""},
        {"s_cselect_b32", "select(scc, A, B)", ""},
        {"s_lshl1_add_u32", "(A << 1) + B", "r < (a << 1)"},
        {"s_lshl2_add_u32", "(A << 2) + B", "r < (a << 2)"},
        {"s_pack_ll_b32_b16", "(A & 0xFFFFu) | (B << 16)", ""},
    };
    for (const S2& x : sop2) {
      t[x.name] = [x](Ctx& c) {
        const std::string e = fill(x.expr, "a", "b");
        c.line("{ uint a = " + c.src(c.f(Field::SSRC0)) + ", b = " + c.src(c.f(Field::SSRC1)) + "; uint r = " + e + ";" +
               (std::string(x.scc).empty() ? "" : " scc = " + std::string(x.scc) + ";") + " " + c.sdst(c.f(Field::SDST)) +
               " = r; }");
        return true;
      };
    }
    const S2 sop2_64[] = {
        {"s_and_b64", "a & b", "r != 0"},   {"s_or_b64", "a | b", "r != 0"},     {"s_xor_b64", "a ^ b", "r != 0"},
        {"s_andn2_b64", "a & ~b", "r != 0"}, {"s_orn2_b64", "a | ~b", "r != 0"}, {"s_nand_b64", "~(a & b)", "r != 0"},
        {"s_nor_b64", "~(a | b)", "r != 0"}, {"s_xnor_b64", "~(a ^ b)", "r != 0"}, {"s_cselect_b64", "select(scc, a, b)", ""},
    };
    for (const S2& x : sop2_64) {
      t[x.name] = [x](Ctx& c) {
        c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + ", b = " + c.src64(c.f(Field::SSRC1)) + "; uint64_t r = " +
               x.expr + ";" + (std::string(x.scc).empty() ? "" : " scc = " + std::string(x.scc) + ";"));
        const uint32_t d = c.f(Field::SDST);
        if (d != 125) c.line("  s[" + num(d) + "] = uint(r); s[" + num(d + 1) + "] = uint(r >> 32);");
        c.line("}");
        return true;
      };
    }
    for (const auto& [name, op] : {std::pair{"s_lshl_b64", "<<"}, {"s_lshr_b64", ">>"}}) {
      t[name] = [op = std::string(op)](Ctx& c) {
        c.line("{ uint64_t r = " + c.src64(c.f(Field::SSRC0)) + " " + op + " (" + c.src(c.f(Field::SSRC1)) + " & 63u); scc = r != 0;");
        c.line("  s[" + num(c.f(Field::SDST)) + "] = uint(r); s[" + num(c.f(Field::SDST) + 1) + "] = uint(r >> 32); }");
        return true;
      };
    }
    struct S1 {
      const char* name;
      const char* expr;
      const char* scc;
    };
    const S1 sop1[] = {
        {"s_mov_b32", "a", ""},          {"s_not_b32", "~a", "r != 0u"}, {"s_brev_b32", "reversebits(a)", ""},
        {"s_bcnt1_i32_b32", "countbits(a)", "r != 0u"}, {"s_ff1_i32_b32", "firstbitlow(a)", ""},
        {"s_wqm_b32", "am_wqm(a)", "r != 0u"},       {"s_sext_i32_i8", "asuint(int(a << 24) >> 24)", ""},
        {"s_sext_i32_i16", "asuint(int(a << 16) >> 16)", ""}, {"s_abs_i32", "asuint(abs(asint(a)))", "r != 0u"},
        {"s_bcnt0_i32_b32", "countbits(~a)", "r != 0u"}, {"s_ff0_i32_b32", "firstbitlow(~a)", ""},
        // Leading zeros from the top bit; -1 for zero.
        {"s_flbit_i32_b32", "select(a == 0u, 0xFFFFFFFFu, 31u - firstbithigh(a))", ""},
    };
    for (const S1& x : sop1) {
      t[x.name] = [x](Ctx& c) {
        c.line("{ uint a = " + c.src(c.f(Field::SSRC0)) + "; uint r = " + x.expr + ";" +
               (std::string(x.scc).empty() ? "" : " scc = " + std::string(x.scc) + ";") + " " + c.sdst(c.f(Field::SDST)) +
               " = r; }");
        return true;
      };
    }
    // 64-bit sources, 32-bit results.
    const S1 sop1_64to32[] = {
        {"s_bcnt1_i32_b64", "countbits(uint(a)) + countbits(uint(a >> 32))", "r != 0u"},
        {"s_bcnt0_i32_b64", "countbits(~uint(a)) + countbits(~uint(a >> 32))", "r != 0u"},
        {"s_ff1_i32_b64", "select(uint(a) != 0u, firstbitlow(uint(a)), select(uint(a >> 32) != 0u, 32u + firstbitlow(uint(a >> 32)), 0xFFFFFFFFu))", ""},
        {"s_ff0_i32_b64", "select(~uint(a) != 0u, firstbitlow(~uint(a)), select(~uint(a >> 32) != 0u, 32u + firstbitlow(~uint(a >> 32)), 0xFFFFFFFFu))", ""},
    };
    for (const S1& x : sop1_64to32) {
      t[x.name] = [x](Ctx& c) {
        c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + "; uint r = " + x.expr + ";" +
               (std::string(x.scc).empty() ? "" : " scc = " + std::string(x.scc) + ";") + " " + c.sdst(c.f(Field::SDST)) +
               " = r; }");
        return true;
      };
    }
    // Set or clear bit s0 of the destination itself.
    for (const bool one : {false, true}) {
      t[one ? "s_bitset1_b32" : "s_bitset0_b32"] = [one](Ctx& c) {
        const std::string d = c.sdst(c.f(Field::SDST));
        c.line(d + (one ? " |= " : " &= ~") + "(1u << (" + c.src(c.f(Field::SSRC0)) + " & 31u));");
        return true;
      };
      t[one ? "s_bitset1_b64" : "s_bitset0_b64"] = [one](Ctx& c) {
        const uint32_t d = c.f(Field::SDST);
        if (d > 105 && d != 106 && d != 126) return c.fail("64-bit scalar destination " + num(d));
        // Both dwords written with a select (an index into s[] would keep every SGPR in memory).
        c.line("{ uint b = " + c.src(c.f(Field::SSRC0)) + " & 63u; uint m = 1u << (b & 31u); bool h = b >= 32u;");
        c.line(std::string("  s[") + num(d) + "] " + (one ? "|= " : "&= ~") + "select(h, 0u, m); s[" + num(d + 1) + "] " +
               (one ? "|= " : "&= ~") + "select(h, m, 0u); }");
        return true;
      };
    }
    t["s_mov_b64"] = [](Ctx& c) {
      c.set_s64(c.f(Field::SDST), c.src64(c.f(Field::SSRC0)));
      return true;
    };
    t["s_not_b64"] = [](Ctx& c) {
      c.line("{ uint64_t r = ~" + c.src64(c.f(Field::SSRC0)) + "; scc = r != 0; s[" + num(c.f(Field::SDST)) +
             "] = uint(r); s[" + num(c.f(Field::SDST) + 1) + "] = uint(r >> 32); }");
      return true;
    };
    t["s_wqm_b64"] = [](Ctx& c) {
      if (c.wqm_of_entry(c.f(Field::SSRC0))) {  // every lane the host runs (Ctx::entry_mask)
        c.line("scc = true; s[" + num(c.f(Field::SDST)) + "] = 0xFFFFFFFFu; s[" + num(c.f(Field::SDST) + 1) + "] = 0xFFFFFFFFu;");
        return true;
      }
      if (c.lane) {
        // A lane is on when any lane of its quad is (helper lanes too: quad reads include them).
        c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + "; uint x = uint(a); x = x | QuadReadAcrossX(x) | QuadReadAcrossY(x) | "
               "QuadReadAcrossDiagonal(x); scc = x != 0u; s[" + num(c.f(Field::SDST)) + "] = x; s[" + num(c.f(Field::SDST) + 1) + "] = x; }");
        return true;
      }
      c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + "; uint lo = am_wqm(uint(a)), hi = am_wqm(uint(a >> 32)); scc = (lo | hi) != 0u; s[" +
             num(c.f(Field::SDST)) + "] = lo; s[" + num(c.f(Field::SDST) + 1) + "] = hi; }");
      return true;
    };
    t["s_wqm_b32"] = [](Ctx& c) {
      if (!c.wave64 && c.wqm_of_entry(c.f(Field::SSRC0))) {
        c.line("scc = true; " + c.sdst(c.f(Field::SDST)) + " = 0xFFFFFFFFu;");
        return true;
      }
      const std::string x = c.lane && !c.wave64 ? "x | QuadReadAcrossX(x) | QuadReadAcrossY(x) | QuadReadAcrossDiagonal(x)" : "am_wqm(x)";
      c.line("{ uint x = " + c.src(c.f(Field::SSRC0)) + "; uint r = " + x + "; scc = r != 0u; " + c.sdst(c.f(Field::SDST)) + " = r; }");
      return true;
    };
    // EXEC: d = exec; exec = op(s0, exec); scc = exec != 0. Wave64 on _b64, wave32 on _b32.
    struct Sx {
      const char* name;
      const char* expr;  // with a (s0) and e (exec)
      bool wrexec;       // the _wrexec forms write the new EXEC to d, not the old
    };
    const Sx saveexec[] = {{"and", "a & e", false}, {"or", "a | e", false}, {"xor", "a ^ e", false},
                           {"andn2", "a & ~e", false}, {"orn2", "a | ~e", false}, {"nand", "~(a & e)", false},
                           {"nor", "~(a | e)", false}, {"xnor", "~(a ^ e)", false}, {"andn1", "~a & e", false},
                           {"orn1", "~a | e", false}};
    for (const Sx& x : saveexec) {
      t[std::string("s_") + x.name + "_saveexec_b32"] = [x](Ctx& c) {
        c.line("{ uint a = " + c.src(c.f(Field::SSRC0)) + ", e = s[126]; uint r = " + x.expr + "; " + c.sdst(c.f(Field::SDST)) +
               " = e; s[126] = r; scc = r != 0u; }");
        return true;
      };
      t[std::string("s_") + x.name + "_saveexec_b64"] = [x](Ctx& c) {
        c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + ", e = am_u64(s[126], s[127]); uint64_t r = " + x.expr + ";");
        if (c.f(Field::SDST) != 125) c.line("  s[" + num(c.f(Field::SDST)) + "] = uint(e); s[" + num(c.f(Field::SDST) + 1) + "] = uint(e >> 32);");
        c.line("  s[126] = uint(r); s[127] = uint(r >> 32); scc = r != 0; }");
        return true;
      };
    }
    for (const auto& [name, expr] : {std::pair{"andn1", "~a & e"}, {"andn2", "a & ~e"}}) {
      t[std::string("s_") + name + "_wrexec_b32"] = [expr = std::string(expr)](Ctx& c) {
        c.line("{ uint a = " + c.src(c.f(Field::SSRC0)) + ", e = s[126]; uint r = " + expr + "; s[126] = r; " +
               c.sdst(c.f(Field::SDST)) + " = r; scc = r != 0u; }");
        return true;
      };
      t[std::string("s_") + name + "_wrexec_b64"] = [expr = std::string(expr)](Ctx& c) {
        c.line("{ uint64_t a = " + c.src64(c.f(Field::SSRC0)) + ", e = am_u64(s[126], s[127]); uint64_t r = " + expr +
               "; s[126] = uint(r); s[127] = uint(r >> 32); scc = r != 0;");
        if (c.f(Field::SDST) != 125) c.line("  s[" + num(c.f(Field::SDST)) + "] = uint(r); s[" + num(c.f(Field::SDST) + 1) + "] = uint(r >> 32);");
        c.line("}");
        return true;
      };
    }
    struct Sc {
      const char* name;
      const char* cond;
    };
    const Sc sopc[] = {{"eq_u32", "a == b"}, {"lg_u32", "a != b"}, {"gt_u32", "a > b"}, {"ge_u32", "a >= b"},
                       {"lt_u32", "a < b"},  {"le_u32", "a <= b"}, {"eq_i32", "a == b"}, {"lg_i32", "a != b"},
                       {"gt_i32", "asint(a) > asint(b)"}, {"ge_i32", "asint(a) >= asint(b)"},
                       {"lt_i32", "asint(a) < asint(b)"}, {"le_i32", "asint(a) <= asint(b)"}};
    for (const Sc& x : sopc) {
      t[std::string("s_cmp_") + x.name] = [x](Ctx& c) {
        c.line("{ uint a = " + c.src(c.f(Field::SSRC0)) + ", b = " + c.src(c.f(Field::SSRC1)) + "; scc = " + x.cond + "; }");
        return true;
      };
      // SOPK: the register against the 16-bit immediate (sign- or zero-extended).
      const bool is_signed = std::string_view(x.name).ends_with("i32");
      t[std::string("s_cmpk_") + x.name] = [x, is_signed](Ctx& c) {
        const uint32_t imm = c.f(Field::SIMM16);
        const uint32_t k = is_signed ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(imm))) : imm;
        c.line("{ uint a = " + c.src(c.f(Field::SDST)) + ", b = " + hex32(k) + "; scc = " + x.cond + "; }");
        return true;
      };
    }
    t["s_cmp_eq_u64"] = [](Ctx& c) {
      c.line("scc = " + c.src64(c.f(Field::SSRC0)) + " == " + c.src64(c.f(Field::SSRC1)) + ";");
      return true;
    };
    t["s_cmp_lg_u64"] = [](Ctx& c) {
      c.line("scc = " + c.src64(c.f(Field::SSRC0)) + " != " + c.src64(c.f(Field::SSRC1)) + ";");
      return true;
    };
    t["s_bitcmp0_b32"] = [](Ctx& c) {
      c.line("scc = ((" + c.src(c.f(Field::SSRC0)) + " >> (" + c.src(c.f(Field::SSRC1)) + " & 31u)) & 1u) == 0u;");
      return true;
    };
    t["s_bitcmp1_b32"] = [](Ctx& c) {
      c.line("scc = ((" + c.src(c.f(Field::SSRC0)) + " >> (" + c.src(c.f(Field::SSRC1)) + " & 31u)) & 1u) != 0u;");
      return true;
    };
    auto simm = [](Ctx& c) { return static_cast<int32_t>(static_cast<int16_t>(c.f(Field::SIMM16))); };
    t["s_movk_i32"] = [simm](Ctx& c) {
      c.line(c.sdst(c.f(Field::SDST)) + " = " + hex32(static_cast<uint32_t>(simm(c))) + ";");
      return true;
    };
    t["s_cmovk_i32"] = [simm](Ctx& c) {
      const std::string d = c.sdst(c.f(Field::SDST));
      c.line(d + " = select(scc, " + hex32(static_cast<uint32_t>(simm(c))) + ", " + d + ");");
      return true;
    };
    t["s_addk_i32"] = [simm](Ctx& c) {
      const std::string d = c.sdst(c.f(Field::SDST));
      c.line("{ uint a = " + d + ", b = " + hex32(static_cast<uint32_t>(simm(c))) + "; uint r = a + b; scc = ((~(a ^ b)) & (a ^ r)) >> 31 != 0; " + d + " = r; }");
      return true;
    };
    t["s_mulk_i32"] = [simm](Ctx& c) {
      const std::string d = c.sdst(c.f(Field::SDST));
      c.line(d + " = " + d + " * " + hex32(static_cast<uint32_t>(simm(c))) + ";");
      return true;
    };
    // Mode registers (rounding, denormals): the host keeps its own; nothing to do.
    t["s_setreg_imm32_b32"] = [](Ctx&) { return true; };
    t["s_setreg_b32"] = [](Ctx&) { return true; };
    t["s_getreg_b32"] = [](Ctx& c) {
      c.line(c.sdst(c.f(Field::SDST)) + " = 0u;");
      return true;
    };
    // Program counters: our code starts at address 0; in a program that reads its own code as
    // data, tagged so its loads read the code (code_table).
    t["s_getpc_b64"] = [](Ctx& c) {
      const std::string at = "uint64_t(" + num(uint64_t{c.next} * 4) + ")";
      c.set_s64(c.f(Field::SDST), c.code_data ? "(uint64_t(AM_CODE_HI) << 32 | " + at + ")" : at);
      return true;
    };
    for (const char* name : {"s_waitcnt", "s_nop", "s_inst_prefetch", "s_setprio", "s_waitcnt_vscnt", "s_waitcnt_lgkmcnt",
                             "s_waitcnt_vmcnt", "s_waitcnt_expcnt", "s_sleep", "s_icache_inv", "s_dcache_inv", "s_ttracedata",
                             "s_denorm_mode", "s_round_mode", "s_clause"}) {
      t[name] = [](Ctx&) { return true; };
    }
    // -- graphics: exports and attribute interpolation --
    // exp: position 0 (12) to SV_Position, parameter N (32 + N) to output N; render target N
    // (0-7) to SV_Target, two halves a register with COMPR. Other positions and null (9) are
    // dropped. Lanes whose EXEC bit is clear export nothing.
    t["exp"] = [](Ctx& c) {
      const uint32_t tgt = c.f(Field::TGT), en = c.f(Field::EN), compr = c.f(Field::COMPR);
      const uint32_t src[4] = {c.f(Field::VSRC0), c.f(Field::VSRC1), c.f(Field::VSRC2), c.f(Field::VSRC3)};
      static const char* const kChan[] = {"x", "y", "z", "w"};
      const HwStage stage = c.input->stage;
      std::string field;
      if (stage == HwStage::Ms) {
        // Lane n exports vertex n (pos, param N) and primitive n (prim: three 9-bit vertex
        // indices at bits 0, 10 and 20, each with its edge flag above it (bits 9, 19, 29: only
        // the console's edge-flag rasterisation reads them); bit 31 culls it: all three 0, no
        // area). Read as 10-bit indices, a set edge flag put the index 512 past the group's
        // vertices and the host dropped the triangle: the world's mesh geometry drew nothing.
        // A primitive naming a vertex no lane writes (past the declared count, or past the lanes:
        // lane n writes vertex n alone) is culled too: the host would read a vertex nothing set,
        // and the world's meshes (real meshlet data) faulted the GPU at random addresses so. Lanes
        // past the declared counts write no primitive or vertex (AM_MS_*, defined with main).
        if (tgt == 20) {
          c.touch_v(src[0]);
          c.line("if (AM_ACT != 0u && am_flat < AM_MS_PRIMS) { uint x = v[" + num(src[0]) +
                 "]; uint3 am_i = uint3(x & 0x1FFu, (x >> 10) & 0x1FFu, (x >> 20) & 0x1FFu); "
                 "am_tris[am_flat] = select(asint(x) < 0 || any(am_i >= AM_MS_WRITTEN), uint3(0u, 0u, 0u), am_i); }");
          return true;
        }
        if (tgt == 12) {
          field = "am_verts[am_flat].pos";
          std::string zeros;
          for (size_t o = 0; o < c.input->outputs.size() && o < c.mesh_written.size(); ++o) {
            const uint32_t width = mesh_output_width(c.input->outputs, o);
            for (uint32_t k = 0; k < width; ++k) {
              if (!((c.mesh_written[o] >> k) & 1u)) zeros += " am_verts[am_flat].o" + num(static_cast<uint32_t>(o)) + "." + kChan[k] + " = 0.0f;";
            }
          }
          if (!zeros.empty()) c.line("if (AM_ACT != 0u && am_flat < AM_MS_VERTS) {" + zeros + " }");
        }
        else if (tgt >= 32 && tgt < 64 && tgt - 32 < c.input->outputs.size()) field = "am_verts[am_flat].o" + num(tgt - 32);
        else if (tgt == 9 || (tgt >= 13 && tgt < 16) || tgt >= 32) return true;  // null, other positions, unused params
        else return c.fail("mesh exp to target " + num(tgt));
      } else if (stage == HwStage::Vs && tgt == 12) field = "am_o.pos";
      else if (stage == HwStage::Vs && tgt >= 32 && tgt < 64 && tgt - 32 < c.input->outputs.size()) field = "am_o.o" + num(tgt - 32);
      else if (stage == HwStage::Ps && tgt < 8 && tgt < c.input->outputs.size()) field = "am_o.o" + num(tgt);
      else if (stage == HwStage::Ps && tgt == 8) {
        // MRTZ: depth in channel x (the 32-bit Z formats). Stencil (y), the sample mask (z) and
        // alpha-to-coverage (w) are not passed on.
        if (compr) return c.fail("16-bit depth export");
        if (!(en & 1u)) return true;
        c.depth_export = true;
        c.touch_v(src[0]);
        c.line("if (AM_ACT != 0u) { am_o.am_depth = asfloat(v[" + num(src[0]) + "]); }");
        return true;
      }
      else if (tgt == 9 || (stage == HwStage::Vs && ((tgt >= 13 && tgt < 16) || tgt >= 32))) return true;
      // A render target the signature does not declare (depth-only passes export to MRT 0 as
      // the shader's last export): nothing reads it.
      else if (stage == HwStage::Ps && tgt < 8) return true;
      else return c.fail("exp to target " + num(tgt));
      std::string body;
      for (uint32_t k = 0; k < 4; ++k) {
        if (!((en >> k) & 1u) && !(compr && stage != HwStage::Ps && k < 2)) continue;
        if (stage == HwStage::Ms && tgt >= 32 && k >= mesh_output_width(c.input->outputs, tgt - 32)) {
          continue;  // past the output's width (declared narrow)
        }
        std::string value;
        if (compr && stage == HwStage::Ps) {
          const uint32_t r = src[k / 2];
          c.touch_v(r);
          value = "f16tof32(v[" + num(r) + "]" + (k % 2 ? " >> 16" : "") + ")";
        } else if (compr) {
          // A vertex shader's 16-bit parameters, two halves a register: VSRC0 holds channels
          // 0 and 1, VSRC1 channels 2 and 3. The attribute's dwords x and y carry them as bits;
          // the pixel shader's 16-bit interpolation unpacks them (v_interp_p1ll_f16).
          if (k >= 2) continue;
          if (!((en >> (2 * k)) & 3u)) continue;
          c.touch_v(src[k]);
          value = "asfloat(v[" + num(src[k]) + "])";
        } else {
          c.touch_v(src[k]);
          value = "asfloat(v[" + num(src[k]) + "])";
        }
        body += " " + field + "." + kChan[k] + " = " + value + ";";
      }
      if (!body.empty()) c.line(std::string(stage == HwStage::Ms ? "if (AM_ACT != 0u && am_flat < AM_MS_VERTS) {" : "if (AM_ACT != 0u) {") + body + " }");
      return true;
    };
    // v_interp_p1 / p2 / mov: the host interpolates; each gives attribute ATTR's channel.
    for (const char* name : {"v_interp_p1_f32", "v_interp_p2_f32", "v_interp_mov_f32"}) {
      t[name] = [](Ctx& c) {
        if (c.in->encoding != rd::Encoding::Vintrp || c.input->stage != HwStage::Ps) return c.fail("v_interp outside a pixel shader's VINTRP form");
        const uint32_t attr = c.f(Field::ATTR), chan = c.f(Field::ATTRCHAN);
        if (attr >= c.input->inputs.size()) return c.fail("v_interp of attribute " + num(attr) + " beyond the signature");
        static const char* const kChan[] = {"x", "y", "z", "w"};
        c.vwrite(c.f(Field::VDST), "asuint(AM_IN" + num(attr) + "." + kChan[chan & 3] + ")");
        return true;
      };
    }
    // 16-bit attributes, two halves a dword: SRC0 selects attribute (bits 0-5), channel (6-7)
    // and half (8). The hardware computes P0 + P10 * i (p1ll; p1lv takes P0 from SRC2) and then
    // + P20 * j (p2, into a 16-bit result). Here p1 already gives the whole interpolation, from
    // the three vertices' halves and SV_Barycentrics, and p2 passes its SRC2 on as f16.
    t["v_interp_p1ll_f16"] = t["v_interp_p1lv_f16"] = [](Ctx& c) {
      if (c.input->stage != HwStage::Ps) return c.fail("v_interp_p1 f16 outside a pixel shader");
      const uint32_t sel = c.f(Field::SRC0), attr = sel & 63u, chan = (sel >> 6) & 3u, high = (sel >> 8) & 1u;
      if (attr >= c.input->inputs.size()) return c.fail("v_interp of attribute " + num(attr) + " beyond the signature");
      c.per_vertex_attrs.insert(attr);
      static const char* const kChan[] = {"x", "y", "z", "w"};
      const auto half = [&](int vtx) {
        return "f16tof32((am_vtx" + num(attr) + "[" + std::to_string(vtx) + "]." + kChan[chan] + (high ? " >> 16u" : "") + ") & 0xFFFFu)";
      };
      std::string value;
      if (std::string(c.in->info->name) == "v_interp_p1ll_f16") {
        value = "am_bary.x * " + half(0) + " + am_bary.y * " + half(1) + " + am_bary.z * " + half(2);
      } else {
        value = fsrc16(c, 2) + " + am_bary.y * (" + half(1) + " - " + half(0) + ") + am_bary.z * (" + half(2) + " - " + half(0) + ")";
      }
      c.vwrite(vop_dst(c), "asuint(" + value + ")");
      return true;
    };
    t["v_interp_p2_f16"] = [](Ctx& c) {
      if (c.input->stage != HwStage::Ps) return c.fail("v_interp_p2 f16 outside a pixel shader");
      const uint32_t sel = c.f(Field::SRC0), attr = sel & 63u;
      if (attr >= c.input->inputs.size()) return c.fail("v_interp of attribute " + num(attr) + " beyond the signature");
      c.per_vertex_attrs.insert(attr);
      write16(c, f16_result(c, "asfloat(" + c.src(c.f(Field::SRC2)) + ")"));
      return true;
    };
    // Relative VGPR moves: M0 (s124) indexes the source (movrels), the destination (movreld)
    // or both (movrelsd), kept inside the program's VGPRs.
    t["v_movrels_b32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      c.uses_movrel = true;
      const uint32_t sr = c.f(Field::SRC0);
      if (sr < 256) return c.fail("v_movrels_b32 of a scalar source");
      c.touch_v(sr - 256);
      c.vwrite(vop_dst(c), "v[min(" + num(sr - 256) + "u + s[124], am_nv - 1u)]");
      return true;
    };
    t["v_movreld_b32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      c.uses_movrel = true;
      const uint32_t d = vop_dst(c);
      c.touch_v(d);
      c.line("if (AM_ACT) { uint x = " + c.src(c.f(Field::SRC0)) + "; v[min(" + num(d) + "u + s[124], am_nv - 1u)] = x; }");
      return true;
    };
    // Swaps two VGPRs (VOP1: the destination and src0, which must be a VGPR).
    t["v_swap_b32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      const uint32_t sr = c.f(Field::SRC0), d = vop_dst(c);
      if (sr < 256) return c.fail("v_swap_b32 of a scalar source");
      c.touch_v(sr - 256);
      c.touch_v(d);
      c.line("{");
      c.line("uint am_swap_a = " + c.src(sr) + ", am_swap_b = " + c.src(256 + d) + ";");
      c.vwrite(d, "am_swap_a");
      c.vwrite(sr - 256, "am_swap_b");
      c.line("}");
      return true;
    };
    t["v_movrelsd_b32"] = [](Ctx& c) {
      if (!vector_form(c)) return false;
      c.uses_movrel = true;
      const uint32_t sr = c.f(Field::SRC0), d = vop_dst(c);
      if (sr < 256) return c.fail("v_movrelsd_b32 of a scalar source");
      c.touch_v(sr - 256);
      c.touch_v(d);
      c.line("if (AM_ACT) { uint x = v[min(" + num(sr - 256) + "u + s[124], am_nv - 1u)]; v[min(" + num(d) +
             "u + s[124], am_nv - 1u)] = x; }");
      return true;
    };
    t["s_barrier"] = [](Ctx& c) {
      // A mesh program's barriers order its output request (one lane takes that path: a
      // barrier there would hang the host) and LDS; without LDS there is nothing to order.
      if (c.input->stage == HwStage::Ms && c.input->lds_bytes == 0) return true;
      c.line("GroupMemoryBarrierWithGroupSync();");
      return true;
    };
    t["s_sendmsg"] = [](Ctx& c) {
      // Mesh: GS_ALLOC_REQ (9), the output request: SetMeshOutputCounts with the record's maxima
      // runs at the start, unused primitives stay culled.
      if (c.input->stage == HwStage::Ms && (c.f(Field::SIMM16) & 0xF) == 9) return true;
      return c.fail("s_sendmsg " + num(c.f(Field::SIMM16)));
    };

    // -- scalar memory --
    for (int n : {1, 2, 4, 8, 16}) {
      const std::string sfx = n == 1 ? "" : "x" + std::to_string(n);
      for (const bool buffer : {false, true}) {
        t[(buffer ? "s_buffer_load_dword" : "s_load_dword") + sfx] = [n, buffer](Ctx& c) {
          const uint32_t base = c.f(Field::SBASE) * 2, d = c.f(Field::SDATA);
          // The 21-bit offset is signed; SOFFSET 125 (null) adds nothing.
          const int32_t imm = static_cast<int32_t>(c.f(Field::OFFSET) << 11) >> 11;
          const uint32_t so = c.f(Field::SOFFSET);
          const std::string addr = (buffer ? "am_u64(s[" + num(base) + "], s[" + num(base + 1) + "] & 0xFFFFu)"
                                           : "am_u64(s[" + num(base) + "], s[" + num(base + 1) + "])") +
                                   " + uint64_t(int64_t(" + std::to_string(imm) + "))" +
                                   (so == 125 ? std::string() : " + uint64_t(" + c.src(so) + ")");
          if (c.lane && c.input && c.input->uniform_scalars) {
            // The address is the wave's (SGPRs): the first lane's, so the compiler knows it.
            c.line("{ uint64_t p0 = " + addr + "; uint64_t p = am_u64(WaveReadLaneFirst(uint(p0)), WaveReadLaneFirst(uint(p0 >> 32)));");
          } else {
            c.line("{ uint64_t p = " + addr + ";");
          }
          // A program reading its own code (code_table): its address loads may read the code.
          const std::string k = c.code_data && !buffer ? "_c" : "";
          if (n == 1) {
            c.line("  " + c.sdst(d) + " = am_sload" + k + "(p);");
          } else if (n == 2) {
            c.line("  uint2 q = am_sload2" + k + "(p); " + c.sdst(d) + " = q.x; " + c.sdst(d + 1) + " = q.y;");
          } else {
            for (int g = 0; g < n; g += 4) {
              c.line("  { uint4 q = am_sload4" + k + "(p + " + num(4 * g) + "); " + c.sdst(d + g) + " = q.x; " + c.sdst(d + g + 1) + " = q.y; " +
                     c.sdst(d + g + 2) + " = q.z; " + c.sdst(d + g + 3) + " = q.w; }");
            }
          }
          // The slot form: the place each descriptor group it fills was read from.
          if (const auto fills = c.slot_fills.find(c.pc); fills != c.slot_fills.end()) {
            for (const Ctx::SlotFill& f : fills->second) {
              c.line(std::string("  ") + (f.sampler ? "am_ssl" : "am_tsl") + num(f.group) + " = " + (f.sampler ? "am_sslot" : "am_tslot") + "(p + " +
                     num(4 * f.offset) + ");");
            }
          }
          c.line("}");
          return true;
        };
      }
    }
    // -- buffer and global memory: raw dwords, and typed (the V#'s format, or the instruction's) --
    for (int n : {1, 2, 3, 4}) {
      const std::string sfx = n == 1 ? "" : "x" + std::to_string(n);
      static const char* const kChannels[] = {"x", "xy", "xyz", "xyzw"};
      for (const bool store : {false, true}) {
        for (const bool tbuffer : {false, true}) {
          const std::string name = std::string(tbuffer ? "tbuffer_" : "buffer_") + (store ? "store" : "load") + "_format_" + kChannels[n - 1];
          t[name] = [n, store, tbuffer](Ctx& c) {
            if (!store && !tbuffer && c.typed_vs.count(c.f(Field::SRSRC) * 4)) {
              // The V#'s parameters (am_typed) were computed where it was written.
              if (c.f(Field::LDS) || c.f(Field::TFE)) return c.fail("buffer access with lds/tfe");
              const uint32_t r = c.f(Field::SRSRC) * 4, va = c.f(Field::VADDR), vd = c.f(Field::VDATA);
              const bool idx = c.f(Field::IDXEN), off = c.f(Field::OFFEN);
              c.touch_v(va + (idx && off ? 1 : 0));
              c.touch_v(vd + n - 1);
              const std::string index = idx ? "v[" + num(va) + "]" : "0u";
              const std::string offset = off ? "v[" + num(va + (idx ? 1 : 0)) + "]" : "0u";
              const std::string tb = "am_tb" + num(r);
              c.uses_typed = true;
              c.line("{ uint at = " + index + " * " + tb + ".stride + (" + offset + " + " + num(c.f(Field::OFFSET)) + "u);");
              c.line("  uint64_t p = " + tb + ".base + at + " + c.src(c.f(Field::SOFFSET)) + ";");
              c.line("  uint lim = select(at >= " + tb + ".range, 0u, min(" + tb + ".range - at, 16u));");
              std::vector<std::pair<uint32_t, std::string>> w;
              for (int k = 0; k < n; ++k) w.emplace_back(vd + k, "am_tch(" + tb + ", " + tb + ".c" + num(k) + ", p, lim)");
              c.vwrites(w);
              c.line("}");
              return true;
            }
            if (!buffer_address(c, store)) return false;
            const uint32_t vd = c.f(Field::VDATA);
            c.touch_v(vd + n - 1);
            const std::string fmt = tbuffer ? num(c.f(Field::FORMAT)) + "u" : "((rs.w >> 12) & 0x7Fu)";
            if (store) {
              std::string val = "uint4(";
              for (int k = 0; k < 4; ++k) val += (k ? ", " : "") + (k < n ? "v[" + num(vd + k) + "]" : std::string("0u"));
              c.line("  am_fmt_store(p, lim, am_fmt_info(" + fmt + "), " + num(n) + "u, " + val + "));");
            } else {
              // Each output decodes only the channel the V#'s destination select names for it (a
              // load of one channel carried four decoders before).
              c.uses_typed = true;
              c.line("  uint info = am_fmt_info(" + fmt + "); uint4 raw = am_fmt_raw(p, info);");
              std::vector<std::pair<uint32_t, std::string>> w;
              for (int k = 0; k < n; ++k) w.emplace_back(vd + k, "am_fmt_out(raw, info, (rs.w >> " + num(3 * k) + "u) & 7u, lim)");
              c.vwrites(w);
            }
            c.line("}");
            return true;
          };
        }
        for (const bool tbuffer : {false, true}) {
          const std::string name = std::string(tbuffer ? "tbuffer_" : "buffer_") + (store ? "store" : "load") + "_format_d16_" + kChannels[n - 1];
          t[name] = [n, store, tbuffer](Ctx& c) { return buffer_d16(c, n, store, tbuffer, false); };
        }
        t[(store ? "buffer_store_dword" : "buffer_load_dword") + sfx] = [n, store](Ctx& c) {
          if (!buffer_address(c, store)) return false;
          const uint32_t vd = c.f(Field::VDATA);
          c.touch_v(vd + n - 1);
          if (store) {
            for (int k = 0; k < n; ++k) c.line("  if (" + num(4 * k) + "u < lim) am_store(p + " + num(4 * k) + ", v[" + num(vd + k) + "]);");
          } else {
            // One load of all the dwords (one window lookup); those past the range read 0.
            static const char* const kLoad[] = {"am_load", "am_load2", "am_load3", "am_load4"};
            static const char* const kType[] = {"uint", "uint2", "uint3", "uint4"};
            c.line("  " + std::string(kType[n - 1]) + " q = " + kLoad[n - 1] + "(p);");
            std::vector<std::pair<uint32_t, std::string>> w;
            for (int k = 0; k < n; ++k) {
              w.emplace_back(vd + k, "select(" + num(4 * k) + "u < lim, q" + (n > 1 ? std::string("[") + num(k) + "]" : std::string()) + ", 0u)");
            }
            c.vwrites(w);
          }
          c.line("}");
          return true;
        };
        t[(store ? "global_store_dword" : "global_load_dword") + sfx] = [n, store](Ctx& c) {
          const uint32_t sa = c.f(Field::SADDR), va = c.f(Field::ADDR);
          const uint32_t vd = store ? c.f(Field::DATA) : c.f(Field::VDST);
          const int32_t imm = static_cast<int32_t>(c.f(Field::OFFSET) << 20) >> 20;
          std::string addr;
          if (sa == 125 || sa == 0x7F) {
            c.touch_v(va + 1);
            addr = "am_u64(v[" + num(va) + "], v[" + num(va + 1) + "])";
          } else {
            c.touch_v(va);
            addr = "am_u64(s[" + num(sa) + "], s[" + num(sa + 1) + "]) + uint64_t(v[" + num(va) + "])";
          }
          c.touch_v(vd + n - 1);
          c.line(std::string(store ? "if (AM_ACT) " : "") + "{ uint64_t p = " + addr + " + uint64_t(int64_t(" + std::to_string(imm) + "));");
          if (store) {
            for (int k = 0; k < n; ++k) c.line("  am_store(p + " + num(4 * k) + ", v[" + num(vd + k) + "]);");
          } else {
            static const char* const kLoad[] = {"am_load", "am_load2", "am_load3", "am_load4"};
            static const char* const kType[] = {"uint", "uint2", "uint3", "uint4"};
            c.line("  " + std::string(kType[n - 1]) + " q = " + kLoad[n - 1] + (c.code_data ? "_c" : "") + "(p);");
            std::vector<std::pair<uint32_t, std::string>> w;
            for (int k = 0; k < n; ++k) w.emplace_back(vd + k, n > 1 ? "q[" + num(k) + "]" : std::string("q"));
            c.vwrites(w);
          }
          c.line("}");
          return true;
        };
      }
    }
    // Sub-dword buffer loads: the dword holding the bytes, shifted down, masked or sign-extended.
    {
      struct Narrow {
        const char* name;
        const char* expr;  // of x, the bytes in the low bits
      };
      static const Narrow kNarrow[] = {{"buffer_load_ubyte", "(x & 0xFFu)"},
                                       {"buffer_load_sbyte", "uint(int(x << 24) >> 24)"},
                                       {"buffer_load_ushort", "(x & 0xFFFFu)"},
                                       {"buffer_load_sshort", "uint(int(x << 16) >> 16)"}};
      for (const Narrow& n : kNarrow) {
        const std::string expr = n.expr;
        t[n.name] = [expr](Ctx& c) {
          if (!buffer_address(c, false)) return false;
          const uint32_t vd = c.f(Field::VDATA);
          c.touch_v(vd);
          c.line("  { uint x = select(0u < lim, am_load(p) >> (uint(p & 3u) * 8u), 0u);");
          c.vwrite(vd, expr);
          c.line("  }");
          c.line("}");
          return true;
        };
      }
    }
    // Narrow global loads and stores (FLAT global): the dword holding the bytes, as the buffer
    // forms; stores merge their bytes into it atomically.
    {
      struct NarrowGlobal {
        const char* name;
        const char* expr;  // loads: of x, the bytes in the low bits; stores: the mask
        bool store;
      };
      static const NarrowGlobal kGlobal[] = {{"global_load_ubyte", "(x & 0xFFu)", false},
                                             {"global_load_sbyte", "uint(int(x << 24) >> 24)", false},
                                             {"global_load_ushort", "(x & 0xFFFFu)", false},
                                             {"global_load_sshort", "uint(int(x << 16) >> 16)", false},
                                             {"global_store_byte", "0xFFu", true},
                                             {"global_store_short", "0xFFFFu", true}};
      for (const NarrowGlobal& g : kGlobal) {
        t[g.name] = [g](Ctx& c) {
          const uint32_t sa = c.f(Field::SADDR), va = c.f(Field::ADDR);
          const uint32_t vd = g.store ? c.f(Field::DATA) : c.f(Field::VDST);
          const int32_t imm = static_cast<int32_t>(c.f(Field::OFFSET) << 20) >> 20;
          std::string addr;
          if (sa == 125 || sa == 0x7F) {
            c.touch_v(va + 1);
            addr = "am_u64(v[" + num(va) + "], v[" + num(va + 1) + "])";
          } else {
            c.touch_v(va);
            addr = "am_u64(s[" + num(sa) + "], s[" + num(sa + 1) + "]) + uint64_t(v[" + num(va) + "])";
          }
          c.touch_v(vd);
          c.line("if (AM_ACT) { uint64_t p = " + addr + " + uint64_t(int64_t(" + std::to_string(imm) + ")); uint sh = uint(p & 3u) * 8u;");
          if (g.store) {
            c.line("  am_store_masked(p & ~uint64_t(3), (v[" + num(vd) + "] & " + g.expr + ") << sh, " + g.expr + " << sh);");
          } else {
            c.line("  uint x = am_load" + std::string(c.code_data ? "_c" : "") + "(p & ~uint64_t(3)) >> sh; v[" + num(vd) + "] = " + g.expr + ";");
          }
          c.line("}");
          return true;
        };
      }
    }
    // Sub-dword buffer stores: the bytes into their place in the dword (atomically: lanes may
    // write other bytes of the same dword).
    for (const auto& [name, mask] : {std::pair{"buffer_store_byte", "0xFFu"}, {"buffer_store_short", "0xFFFFu"}}) {
      const std::string m = mask;
      t[name] = [m](Ctx& c) {
        if (!buffer_address(c)) return false;
        const uint32_t vd = c.f(Field::VDATA);
        c.touch_v(vd);
        c.line("  if (0u < lim) { uint sh = uint(p & 3u) * 8u; am_store_masked(p & ~uint64_t(3), (v[" + num(vd) + "] & " + m +
               ") << sh, " + m + " << sh); }");
        c.line("}");
        return true;
      };
    }
    // The ray-tracing structure builder's threads take turns through buffer and global atomics
    // (its trees are built from the leaves up: the thread that comes second to a node reads what
    // the first wrote before its atomic). The console's program waits for its writes there (the
    // waits are not instructions we translate), so in its programs (TranslateInput::
    // counted_in_threads: the programs with a spilled user-data table) each such atomic stands
    // between two device memory fences, as in the reference fork (lobomfz--victory-xmem,
    // lower.rs, `builder_fences`). Other programs' source is unchanged.
    // -- atomics: 32-bit; GLC returns the value before. The ops' numbers are am_atomic's: 0-10 the
    // integer ones below, 11 and 12 the float min and max (global only so far). --
    {
      static const char* const kAtomics[] = {"swap", "cmpswap", "add", "sub", "smin", "umin", "smax", "umax", "and", "or", "xor"};
      const auto global_atomic = [](uint32_t op) {
        return [op](Ctx& c) {
          const uint32_t sa = c.f(Field::SADDR), va = c.f(Field::ADDR), vd = c.f(Field::DATA), dst = c.f(Field::VDST);
          const int32_t imm = static_cast<int32_t>(c.f(Field::OFFSET) << 20) >> 20;
          std::string addr;
          if (sa == 125 || sa == 0x7F) {
            c.touch_v(va + 1);
            addr = "am_u64(v[" + num(va) + "], v[" + num(va + 1) + "])";
          } else {
            c.touch_v(va);
            addr = "am_u64(s[" + num(sa) + "], s[" + num(sa + 1) + "]) + uint64_t(v[" + num(va) + "])";
          }
          c.touch_v(vd + (op == 1 ? 1 : 0));
          const std::string cmp = op == 1 ? "v[" + num(vd + 1) + "]" : "0u";
          const bool fenced = builder_fences(c);
          c.line(std::string("if (AM_ACT) {") + (fenced ? " DeviceMemoryBarrier();" : "") + " uint o = am_atomic(" + num(op) + "u, " + addr +
                 " + uint64_t(int64_t(" + std::to_string(imm) + ")), v[" + num(vd) + "], " + cmp + ");");
          if (fenced) c.line("  DeviceMemoryBarrier();");
          if (c.f(Field::GLC)) c.line("  " + c.vdst(dst) + " = o;");
          c.line("}");
          return true;
        };
      };
      for (uint32_t op = 0; op < 11; ++op) {
        t[std::string("buffer_atomic_") + kAtomics[op]] = [op](Ctx& c) {
          if (!buffer_address(c)) return false;
          const uint32_t vd = c.f(Field::VDATA);
          c.touch_v(vd + (op == 1 ? 1 : 0));
          const std::string cmp = op == 1 ? "v[" + num(vd + 1) + "]" : "0u";
          const bool fenced = builder_fences(c);
          if (fenced) c.line("  DeviceMemoryBarrier();");
          c.line("  uint o = 4u <= lim ? am_atomic(" + num(op) + "u, p, v[" + num(vd) + "], " + cmp + ") : 0u;");
          if (fenced) c.line("  DeviceMemoryBarrier();");
          if (c.f(Field::GLC)) c.line("  v[" + num(vd) + "] = o;");
          c.line("}");
          return true;
        };
        t[std::string("global_atomic_") + kAtomics[op]] = global_atomic(op);
      }
      t["global_atomic_fmin"] = global_atomic(11);
      t["global_atomic_fmax"] = global_atomic(12);
    }
    // -- images --
    {
      const auto add = [&t](const char* name, ImgOp op) { t[name] = [op](Ctx& c) { return image(c, op); }; };
      ImgOp o{ImgKind::Sample};
      o.implicit = true;
      add("image_sample", o);
      o.bias = true;
      add("image_sample_b", o);
      add("image_sample_lz", ImgOp{ImgKind::Sample});
      o = ImgOp{ImgKind::Sample};
      o.lod = true;
      add("image_sample_l", o);
      o = ImgOp{ImgKind::Sample};
      o.grads = true;
      add("image_sample_d", o);
      o.clamp = true;
      add("image_sample_d_cl", o);
      o = ImgOp{ImgKind::Sample};
      o.implicit = true;
      o.clamp = true;
      add("image_sample_cl", o);
      o.bias = true;
      add("image_sample_b_cl", o);
      o = ImgOp{ImgKind::Sample};
      o.compare = true;
      add("image_sample_c_lz", o);
      // Gather reads the top level, as D3D's does: gather4 (implicit lod) and gather4_lz.
      add("image_gather4", ImgOp{ImgKind::Gather});
      add("image_gather4_lz", ImgOp{ImgKind::Gather});
      o = ImgOp{ImgKind::Gather};
      o.offset = true;
      add("image_gather4_o", o);
      add("image_gather4_lz_o", o);
      o = ImgOp{ImgKind::Gather};
      o.lod = true;
      add("image_gather4_l", o);
      o.offset = true;
      add("image_gather4_l_o", o);
      add("image_load", ImgOp{ImgKind::Load});
      o = ImgOp{ImgKind::Load};
      o.lod = true;
      add("image_load_mip", o);
      add("image_store", ImgOp{ImgKind::Store});
      add("image_get_resinfo", ImgOp{ImgKind::Info});
      add("image_get_lod", ImgOp{ImgKind::Lod});
      // Ray tracing: the node test itself (kBvhHelpers; before 2026-12-03 a stand-in that answered
      // every ray "no hit", and rooms the sun does not reach were black). Address registers, from
      // the console SDK's "Raytracing hardware design" page: the node pointer (two with bvh64),
      // the extent, the origin, the direction and its inverse; with A16 the direction and its
      // inverse are halves, two to a register (dir.xy, dir.z inv.x, inv.yz). NSA names each
      // register.
      const auto bvh = [](Ctx& c) {
        const bool wide = std::string(c.in->info->name) == "image_bvh64_intersect_ray";
        const bool a16 = c.f(Field::A16) != 0, nsa = c.f(Field::NSA) != 0;
        const uint32_t vd = c.f(Field::VDATA), t = c.f(Field::SRSRC) * 4;
        bool bad = false;
        const auto reg = [&](uint32_t k) -> std::string {
          uint32_t r;
          if (!nsa) r = c.f(Field::VADDR) + k;
          else if (k == 0) r = c.f(Field::VADDR);
          else if (k - 1 < 12) r = c.f(kNsaFields[k - 1]);
          else {
            bad = true;
            return "0u";
          }
          c.touch_v(r);
          return "v[" + num(r) + "]";
        };
        const auto fl = [](const std::string& x) { return "asfloat(" + x + ")"; };
        uint32_t k = wide ? 2 : 1;
        const std::string ptr = wide ? "am_u64(" + reg(0) + ", " + reg(1) + ")" : "uint64_t(" + reg(0) + ")";
        const std::string extent = fl(reg(k++));
        const std::string origin = "float3(" + fl(reg(k)) + ", " + fl(reg(k + 1)) + ", " + fl(reg(k + 2)) + ")";
        k += 3;
        std::string dir, inv;
        if (!a16) {
          dir = "float3(" + fl(reg(k)) + ", " + fl(reg(k + 1)) + ", " + fl(reg(k + 2)) + ")";
          inv = "float3(" + fl(reg(k + 3)) + ", " + fl(reg(k + 4)) + ", " + fl(reg(k + 5)) + ")";
        } else {
          const std::string a = reg(k), b = reg(k + 1), d = reg(k + 2);
          dir = "float3(f16tof32(" + a + "), f16tof32(" + a + " >> 16), f16tof32(" + b + "))";
          inv = "float3(f16tof32(" + b + " >> 16), f16tof32(" + d + "), f16tof32(" + d + " >> 16))";
        }
        if (bad) return c.fail(std::string(c.in->info->name) + " (address registers)");
        c.uses_bvh = true;
        c.touch_v(vd + 3);
        c.line("{ uint4 r = am_bvh(uint4(s[" + num(t) + "], s[" + num(t + 1) + "], s[" + num(t + 2) + "], s[" + num(t + 3) +
               "]), " + ptr + ", " + extent + ", " + origin + ", " + dir + ", " + inv + ");");
        c.vwrites({{vd, "r.x"}, {vd + 1, "r.y"}, {vd + 2, "r.z"}, {vd + 3, "r.w"}});
        c.line("}");
        return true;
      };
      t["image_bvh_intersect_ray"] = bvh;
      t["image_bvh64_intersect_ray"] = bvh;
      static const char* const kAtomics[] = {"swap", "cmpswap", "add", "sub", "smin", "umin", "smax", "umax", "and", "or", "xor"};
      for (uint32_t k = 0; k < 11; ++k) {
        o = ImgOp{ImgKind::Atomic};
        o.atomic = k;
        t[std::string("image_atomic_") + kAtomics[k]] = [o](Ctx& c) { return image(c, o); };
      }
    }
    t["buffer_load_format_d16_hi_x"] = [](Ctx& c) { return buffer_d16(c, 1, false, false, true); };
    t["buffer_store_format_d16_hi_x"] = [](Ctx& c) { return buffer_d16(c, 1, true, false, true); };
    // -- LDS --
    t["ds_read_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      c.touch_v(c.f(Field::ADDR));
      c.vwrite(c.f(Field::VDST), "am_lds[(v[" + num(c.f(Field::ADDR)) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) + "u) >> 2]",
               true);
      return true;
    };
    t["ds_read_b64"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR), d = c.f(Field::VDST);
      c.touch_v(a);
      c.touch_v(d + 1);
      c.line("if (AM_ACT) { uint b = (v[" + num(a) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
             "u) >> 2; v[" + num(d) + "] = am_lds[b]; v[" + num(d + 1) + "] = am_lds[b + 1u]; }");
      return true;
    };
    t["ds_write_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      c.touch_v(c.f(Field::ADDR));
      c.touch_v(c.f(Field::DATA0));
      c.line("if (AM_ACT) am_lds[(v[" + num(c.f(Field::ADDR)) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
             "u) >> 2] = v[" + num(c.f(Field::DATA0)) + "];");
      return true;
    };
    // 16 bits into their half of an LDS dword (atomically: lanes may write both halves of one).
    t["ds_write_b16"] = [](Ctx& c) {
      c.uses_lds = true;
      c.touch_v(c.f(Field::ADDR));
      c.touch_v(c.f(Field::DATA0));
      c.line("if (AM_ACT) { uint a = v[" + num(c.f(Field::ADDR)) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
             "u; uint sh = (a & 2u) * 8u; uint o; InterlockedAnd(am_lds[a >> 2], ~(0xFFFFu << sh), o); "
             "InterlockedOr(am_lds[a >> 2], (v[" + num(c.f(Field::DATA0)) + "] & 0xFFFFu) << sh, o); }");
      return true;
    };
    // Narrow LDS reads: the bytes of their dword, zero- or sign-extended; the d16 forms put 16
    // bits into the low (or, _hi, the high) half and keep the other half.
    {
      struct NarrowRead {
        const char* name;
        const char* expr;  // of x, the bytes in the low bits
        int half;          // 0: the whole register, 1: its low half, 2: its high half
      };
      static const NarrowRead kReads[] = {{"ds_read_u8", "(x & 0xFFu)", 0},           {"ds_read_i8", "uint(int(x << 24) >> 24)", 0},
                                          {"ds_read_u16", "(x & 0xFFFFu)", 0},         {"ds_read_i16", "uint(int(x << 16) >> 16)", 0},
                                          {"ds_read_u16_d16", "(x & 0xFFFFu)", 1},     {"ds_read_u16_d16_hi", "(x & 0xFFFFu)", 2},
                                          {"ds_read_u8_d16", "(x & 0xFFu)", 1},        {"ds_read_u8_d16_hi", "(x & 0xFFu)", 2},
                                          {"ds_read_i8_d16", "(uint(int(x << 24) >> 24) & 0xFFFFu)", 1},
                                          {"ds_read_i8_d16_hi", "(uint(int(x << 24) >> 24) & 0xFFFFu)", 2}};
      for (const NarrowRead& r : kReads) {
        t[r.name] = [r](Ctx& c) {
          c.uses_lds = true;
          const uint32_t a = c.f(Field::ADDR), d = c.f(Field::VDST);
          c.touch_v(a);
          const std::string dst = c.vdst(d);
          c.line("if (AM_ACT) { uint b = v[" + num(a) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
                 "u; uint x = am_lds[b >> 2] >> ((b & 3u) * 8u); uint y = " + r.expr + ";");
          if (r.half == 0) c.line("  " + dst + " = y; }");
          else if (r.half == 1) c.line("  " + dst + " = (" + dst + " & 0xFFFF0000u) | y; }");
          else c.line("  " + dst + " = (" + dst + " & 0xFFFFu) | (y << 16); }");
          return true;
        };
      }
      struct NarrowWrite {
        const char* name;
        uint32_t mask, shift;  // the bits of DATA0 written: (DATA0 >> shift) & mask
      };
      static const NarrowWrite kWrites[] = {{"ds_write_b8", 0xFF, 0}, {"ds_write_b8_d16_hi", 0xFF, 16}, {"ds_write_b16_d16_hi", 0xFFFF, 16}};
      for (const NarrowWrite& w : kWrites) {
        t[w.name] = [w](Ctx& c) {
          c.uses_lds = true;
          c.touch_v(c.f(Field::ADDR));
          c.touch_v(c.f(Field::DATA0));
          const std::string m = hex32(w.mask);
          c.line("if (AM_ACT) { uint a = v[" + num(c.f(Field::ADDR)) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
                 "u; uint sh = (a & 3u) * 8u; uint o; InterlockedAnd(am_lds[a >> 2], ~(" + m + " << sh), o); "
                 "InterlockedOr(am_lds[a >> 2], ((v[" + num(c.f(Field::DATA0)) + "] >> " + num(w.shift) + "u) & " + m + ") << sh, o); }");
          return true;
        };
      }
      // Signed min / max on the unsigned LDS words: a compare-and-swap loop.
      for (const bool is_max : {false, true}) {
        for (const bool rtn : {false, true}) {
          const std::string name = std::string("ds_") + (is_max ? "max" : "min") + (rtn ? "_rtn" : "") + "_i32";
          t[name] = [is_max, rtn](Ctx& c) {
            c.uses_lds = true;
            const uint32_t a = c.f(Field::ADDR), d0 = c.f(Field::DATA0);
            c.touch_v(a);
            c.touch_v(d0);
            c.line("if (AM_ACT) { uint b = (v[" + num(a) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
                   "u) >> 2; uint o = am_lds[b];");
            c.line(std::string("  for (uint k = 0u; k < 1024u; ++k) { uint n = asuint(") + (is_max ? "max" : "min") + "(asint(o), asint(v[" +
                   num(d0) + "]))); uint q; InterlockedCompareExchange(am_lds[b], o, n, q); if (q == o) break; o = q; }");
            if (rtn) c.line("  " + c.vdst(c.f(Field::VDST)) + " = o;");
            c.line("}");
            return true;
          };
        }
      }
    }
    // Compare and store: the dword becomes DATA1 where it equals DATA0; the value before returns.
    t["ds_cmpst_rtn_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR), d0 = c.f(Field::DATA0), d1 = c.f(Field::DATA1);
      c.touch_v(a);
      c.touch_v(d0);
      c.touch_v(d1);
      c.line("if (AM_ACT) { uint o; InterlockedCompareExchange(am_lds[(v[" + num(a) + "] + " +
             num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) + "u) >> 2], v[" + num(d0) + "], v[" + num(d1) + "], o); " +
             c.vdst(c.f(Field::VDST)) + " = o; }");
      return true;
    };
    // Backward permute: each lane reads DATA0 from the lane its address (in bytes) names.
    t["ds_bpermute_b32"] = [](Ctx& c) {
      const uint32_t a = c.f(Field::ADDR), d0 = c.f(Field::DATA0), off = c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8;
      c.touch_v(a);
      c.touch_v(d0);
      c.line("{ uint l = ((v[" + num(a) + "] + " + num(off) + "u) >> 2) & (WaveGetLaneCount() - 1u); uint x = WaveReadLaneAt(v[" +
             num(d0) + "], l);");
      c.vwrite(c.f(Field::VDST), "x");
      c.line("}");
      return true;
    };
    t["ds_write_b64"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR), d = c.f(Field::DATA0);
      c.touch_v(a);
      c.touch_v(d + 1);
      c.line("if (AM_ACT) { uint b = (v[" + num(a) + "] + " + num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) +
             "u) >> 2; am_lds[b] = v[" + num(d) + "]; am_lds[b + 1u] = v[" + num(d + 1) + "]; }");
      return true;
    };
    t["ds_read2_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR), d = c.f(Field::VDST);
      c.touch_v(a);
      c.touch_v(d + 1);
      c.line("if (AM_ACT) { uint b = v[" + num(a) + "] >> 2; v[" + num(d) + "] = am_lds[b + " + num(c.f(Field::OFFSET0)) +
             "u]; v[" + num(d + 1) + "] = am_lds[b + " + num(c.f(Field::OFFSET1)) + "u]; }");
      return true;
    };
    // The st64 pairs: offsets in units of 64 dwords.
    t["ds_read2st64_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR), d = c.f(Field::VDST);
      c.touch_v(a);
      c.touch_v(d + 1);
      c.line("if (AM_ACT) { uint b = v[" + num(a) + "] >> 2; v[" + num(d) + "] = am_lds[b + " + num(64 * c.f(Field::OFFSET0)) +
             "u]; v[" + num(d + 1) + "] = am_lds[b + " + num(64 * c.f(Field::OFFSET1)) + "u]; }");
      return true;
    };
    t["ds_write2st64_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR);
      c.touch_v(a);
      c.touch_v(c.f(Field::DATA0));
      c.touch_v(c.f(Field::DATA1));
      c.line("if (AM_ACT) { uint b = v[" + num(a) + "] >> 2; am_lds[b + " + num(64 * c.f(Field::OFFSET0)) + "u] = v[" +
             num(c.f(Field::DATA0)) + "]; am_lds[b + " + num(64 * c.f(Field::OFFSET1)) + "u] = v[" + num(c.f(Field::DATA1)) + "]; }");
      return true;
    };
    // LDS atomics (32-bit, unsigned forms); the _rtn forms return the value before.
    for (const auto& [op, fn] : {std::pair{"add_u32", "InterlockedAdd"}, {"sub_u32", "InterlockedAdd"}, {"min_u32", "InterlockedMin"},
                                 {"max_u32", "InterlockedMax"}, {"and_b32", "InterlockedAnd"}, {"or_b32", "InterlockedOr"},
                                 {"xor_b32", "InterlockedXor"}, {"wrxchg_rtn_b32", "InterlockedExchange"}}) {
      const std::string o = op;
      const bool sub = o == "sub_u32";
      for (const bool rtn : {false, true}) {
        if (o == "wrxchg_rtn_b32" && !rtn) continue;
        const std::string name = o == "wrxchg_rtn_b32" ? "ds_wrxchg_rtn_b32" : "ds_" + (rtn ? o.substr(0, o.find('_')) + "_rtn" + o.substr(o.find('_')) : o);
        t[name] = [fn = std::string(fn), sub, rtn](Ctx& c) {
          c.uses_lds = true;
          const uint32_t a = c.f(Field::ADDR), d0 = c.f(Field::DATA0);
          c.touch_v(a);
          c.touch_v(d0);
          const std::string x = sub ? "0u - v[" + num(d0) + "]" : "v[" + num(d0) + "]";
          std::string l = "if (AM_ACT) { uint o; " + fn + "(am_lds[(v[" + num(a) + "] + " +
                          num(c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8) + "u) >> 2], " + x + ", o);";
          if (rtn) l += " " + c.vdst(c.f(Field::VDST)) + " = o;";
          c.line(l + " }");
          return true;
        };
      }
    }
    // ds_swizzle_b32: offset bit 15 picks quad mode (four 2-bit lane selects), else bit mode in
    // groups of 32 lanes: ((lane & and) | or) ^ xor. A disabled source lane reads 0.
    t["ds_swizzle_b32"] = [](Ctx& c) {
      const uint32_t a = c.f(Field::ADDR), d = c.f(Field::VDST), off = c.f(Field::OFFSET0) | c.f(Field::OFFSET1) << 8;
      c.touch_v(a);
      std::string lane;
      if (off & 0x8000) {
        lane = "((am_lane & ~3u) | ((" + num(off & 0xFF) + "u >> ((am_lane & 3u) * 2u)) & 3u))";
      } else {
        const uint32_t and_m = off & 31, or_m = (off >> 5) & 31, xor_m = (off >> 10) & 31;
        lane = "((am_lane & ~31u) | ((((am_lane & 31u) & " + num(and_m) + "u) | " + num(or_m) + "u) ^ " + num(xor_m) + "u))";
      }
      c.line("{ uint l = " + lane + "; uint x = WaveReadLaneAt(v[" + num(a) + "], l);");
      c.vwrite(d, "select(am_lane_on(l), x, 0u)");
      c.line("}");
      return true;
    };
    t["ds_write2_b32"] = [](Ctx& c) {
      c.uses_lds = true;
      const uint32_t a = c.f(Field::ADDR);
      c.touch_v(a);
      c.touch_v(c.f(Field::DATA0));
      c.touch_v(c.f(Field::DATA1));
      c.line("if (AM_ACT) { uint b = v[" + num(a) + "] >> 2; am_lds[b + " + num(c.f(Field::OFFSET0)) + "u] = v[" +
             num(c.f(Field::DATA0)) + "]; am_lds[b + " + num(c.f(Field::OFFSET1)) + "u] = v[" + num(c.f(Field::DATA1)) + "]; }");
      return true;
    };
    return t;
  }();
  return handlers;
}

// The helpers every program gets, and the binding model's memory functions.
const char* kHelpers = R"(// Runaway guards (see the structurer): passes of loops, and of the dispatcher, per thread.
#define AM_SPIN_LIMIT 4194304u
#define AM_DISPATCH_LIMIT 16777216u

uint64_t am_u64(uint lo, uint hi) { return (uint64_t(hi) << 32) | lo; }
// f32 to f16, rounded to nearest even as the console does: f32tof16 truncates on some GPUs
// (seen on RDNA 4), so the next half up is taken when it is nearer (ties to the even one).
// No branches in the helpers: HLSL 2021's &&, || and ?: branch; and() / or() / select() do not.
uint am_f16(float f) {
  uint h = f32tof16(f);
  uint m = h & 0x7FFFu;
  float a = abs(f), d0 = abs(f16tof32(m) - a), d1 = abs(f16tof32(m + 1u) - a);
  bool up = and(m < 0x7BFFu, or(d1 < d0, and(d1 == d0, ((m + 1u) & 1u) == 0u)));
  return select(or((h & 0x7C00u) == 0x7C00u, f != f), h, (h & 0x8000u) | (m + uint(up)));
}
uint am_bfe_u32(uint a, uint off, uint width) {
  off &= 31u; width &= 31u;
  return select(width == 0u, 0u, (a >> off) & ((1u << width) - 1u));
}
uint am_bfe_i32(uint a, uint off, uint width) {
  off &= 31u; width &= 31u;
  return select(width == 0u, 0u, asuint(asint(a << (32u - off - width)) >> (32u - width)));
}
uint am_cvt_u32(float f) { return select(or(f != f, f <= 0.0f), 0u, select(f >= 4294967295.0f, 0xFFFFFFFFu, uint(f))); }
int am_cvt_i32(float f) {
  return select(f != f, 0, select(f <= -2147483648.0f, int(0x80000000u), select(f >= 2147483647.0f, 0x7FFFFFFF, int(f))));
}
// SDWA's destination: the result's low bits in a byte or word; the other bits zero, the sign,
// or what the register held (DST_UNUSED 0, 1, 2).
uint am_sdwa_dst(uint old, uint r, uint sh, uint w, uint mode) {
  uint m = ((1u << w) - 1u) << sh;
  uint x = (r << sh) & m;
  if (mode == 2u) return (old & ~m) | x;
  if (mode == 1u && ((r >> (w - 1u)) & 1u) != 0u && sh + w < 32u) x |= 0xFFFFFFFFu << (sh + w);
  return x;
}
// v_cube*: (face id, s, t, 2 * major axis) for the direction (x, y, z).
float4 am_cube(float x, float y, float z) {
  bool zm = and(abs(z) >= abs(x), abs(z) >= abs(y)), ym = abs(y) >= abs(x);
  float4 fz = float4(select(z < 0.0f, 5.0f, 4.0f), select(z < 0.0f, -x, x), -y, 2.0f * z);
  float4 fy = float4(select(y < 0.0f, 3.0f, 2.0f), x, select(y < 0.0f, -z, z), 2.0f * y);
  float4 fx = float4(select(x < 0.0f, 1.0f, 0.0f), select(x < 0.0f, z, -z), -y, 2.0f * x);
  return select(zm, fz, select(ym, fy, fx));
}
uint am_wqm(uint a) {
  uint x = a | (a >> 1);
  x |= x >> 2;  // bit 4q: any bit of nibble q
  return (x & 0x11111111u) * 0xFu;
}
// v_perm_b32: each selector byte picks a byte of {s0, s1} or a constant.
uint am_perm_byte(uint64_t x, uint k) {
  uint b = uint(x >> (8u * min(k, 7u))) & 0xFFu;
  uint sg = select((uint(x >> (8u * (2u * (clamp(k, 8u, 11u) - 8u) + 1u))) & 0x80u) != 0u, 0xFFu, 0u);  // a sign, spread
  return select(k <= 7u, b, select(k <= 11u, sg, select(k == 12u, 0u, 0xFFu)));
}
uint am_perm(uint s0, uint s1, uint sel) {
  uint64_t x = (uint64_t(s0) << 32) | s1;
  return am_perm_byte(x, sel & 0xFFu) | (am_perm_byte(x, (sel >> 8) & 0xFFu) << 8) |
         (am_perm_byte(x, (sel >> 16) & 0xFFu) << 16) | (am_perm_byte(x, sel >> 24) << 24);
}
uint am_cvt_pk_u8(float f, uint byte_index, uint into) {
  uint v = am_cvt_u32(round(f));
  v = min(v, 255u);
  uint sh = 8u * (byte_index & 3u);
  return (into & ~(0xFFu << sh)) | (v << sh);
}
// v_cmp_class_f32: the mask's bits name classes.
bool am_class(float f, uint mask) {
  uint u = asuint(f);
  bool neg = (u >> 31) != 0u;
  uint e = (u >> 23) & 0xFFu, m = u & 0x7FFFFFu;
  uint c = select(e == 0xFFu, select(m == 0u, select(neg, 2u, 9u), select((m & 0x400000u) != 0u, 1u, 0u)),
                  select(e == 0u, select(m == 0u, select(neg, 5u, 6u), select(neg, 4u, 7u)), select(neg, 3u, 8u)));
  return ((mask >> c) & 1u) != 0u;
}
)";

const char* kTestBinding = R"(
// The tests' binding model: GPU addresses map onto one buffer from am_args.base.
RWByteAddressBuffer am_memory : register(u0);
RWByteAddressBuffer am_dump : register(u1);
RWByteAddressBuffer am_bindings : register(u2);  // image_bindings.h
cbuffer am_args : register(b0) { uint4 am_user[8]; uint2 am_base; uint2 am_pad; };
uint am_offset(uint64_t a) { return uint(a - am_u64(am_base.x, am_base.y)); }
uint am_load(uint64_t a) { return am_memory.Load(am_offset(a)); }
uint2 am_load2(uint64_t a) { return am_memory.Load2(am_offset(a)); }
uint3 am_load3(uint64_t a) { return am_memory.Load3(am_offset(a)); }
uint4 am_load4(uint64_t a) { return am_memory.Load4(am_offset(a)); }
uint am_sload(uint64_t a) { return am_memory.Load(am_offset(a)); }
uint2 am_sload2(uint64_t a) { return am_memory.Load2(am_offset(a)); }
uint4 am_sload4(uint64_t a) { return am_memory.Load4(am_offset(a)); }
void am_store(uint64_t a, uint x) { am_memory.Store(am_offset(a), x); }
// 32-bit atomics by number (swap, cmpswap, add, sub, smin, umin, smax, umax, and, or, xor);
// the value before. cmpswap writes x where the memory equals `cmp`.
uint am_atomic(uint op, uint64_t a, uint x, uint cmp) {
  uint at = am_offset(a), o = 0u;
  if (op == 0u) am_memory.InterlockedExchange(at, x, o);
  else if (op == 1u) am_memory.InterlockedCompareExchange(at, cmp, x, o);
  else if (op == 2u) am_memory.InterlockedAdd(at, x, o);
  else if (op == 3u) am_memory.InterlockedAdd(at, 0u - x, o);
  else if (op == 4u) { int so; am_memory.InterlockedMin(at, asint(x), so); o = asuint(so); }
  else if (op == 5u) am_memory.InterlockedMin(at, x, o);
  else if (op == 6u) { int so; am_memory.InterlockedMax(at, asint(x), so); o = asuint(so); }
  else if (op == 7u) am_memory.InterlockedMax(at, x, o);
  else if (op == 8u) am_memory.InterlockedAnd(at, x, o);
  else if (op == 9u) am_memory.InterlockedOr(at, x, o);
  else if (op == 10u) am_memory.InterlockedXor(at, x, o);
  else {  // 11 fmin, 12 fmax: a compare-and-swap loop (float atomics have no HLSL form)
    o = am_memory.Load(at);
    for (uint k = 0u; k < 64u; ++k) {
      float r = op == 11u ? min(asfloat(o), asfloat(x)) : max(asfloat(o), asfloat(x));
      uint prev;
      am_memory.InterlockedCompareExchange(at, o, asuint(r), prev);
      if (prev == o) break;
      o = prev;
    }
  }
  return o;
}
// Writes the bits of `m` only; other lanes may write the rest of the dword at the same time.
void am_store_masked(uint64_t a, uint x, uint m) {
  if (m == 0xFFFFFFFFu) { am_store(a, x); return; }
  am_memory.InterlockedAnd(am_offset(a), ~m);
  am_memory.InterlockedOr(am_offset(a), x & m);
}
)";

// The runtime's binding model (runtime/d3d12x/gpu_memory.h): the user data SGPRs are root
// constants; console GPU addresses go through the page table (shader heap view 0) to the
// window of the title allocation holding them. Addresses with no window read 0 and drop
// stores.
const char* kRuntimeBinding = R"(
cbuffer am_args : register(b0) { uint4 am_user[5]; };
RWByteAddressBuffer am_bindings : register(u0);  // image_bindings.h, kept by the runtime
// Title memory: the page table (slot 0) gives each 64 KiB page its window and page in it. No
// branches (they made the driver's compiler run out of memory on the largest programs): an
// address past 40 bits takes the table's last entry, which is never filled, and a page without
// a window reads and writes the null view (AM_NULL_VIEW: zeros, writes dropped).
uint am_entry(uint64_t a) {
  ByteAddressBuffer t = ResourceDescriptorHeap[0];
  return t.Load(((a >> 40) != 0 ? 0xFFFFFFu : uint(a >> 16)) * 4u);
}
uint am_win(uint e) { return e == 0u ? AM_NULL_VIEW : (e >> 16); }
uint am_at(uint e, uint64_t a) { return ((e & 0xFFFFu) << 16) | (uint(a) & 0xFFFCu); }
uint am_load(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load(am_at(e, a));
}
// Two to four dwords in one load, one window lookup (a window maps a whole allocation).
uint2 am_load2(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load2(am_at(e, a));
}
uint3 am_load3(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load3(am_at(e, a));
}
uint4 am_load4(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load4(am_at(e, a));
}
void am_store(uint64_t a, uint x) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  w.Store(am_at(e, a), x);
}
// Scalar loads: the address is the wave's, so the window index is uniform (no per-lane loop in
// the driver), and two or four dwords come in one load: a window maps a whole allocation, so a
// group that runs into the next 64 KiB page of the same allocation reads on in the same window
// (and past the window's end a raw load reads zero).
uint am_sload(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load(am_at(e, a));
}
uint2 am_sload2(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load2(am_at(e, a));
}
uint4 am_sload4(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load4(am_at(e, a));
}
uint am_atomic(uint op, uint64_t a, uint x, uint cmp) {
  uint e = am_entry(a), o = 0u;
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  uint at = am_at(e, a);
  if (op == 0u) w.InterlockedExchange(at, x, o);
  else if (op == 1u) w.InterlockedCompareExchange(at, cmp, x, o);
  else if (op == 2u) w.InterlockedAdd(at, x, o);
  else if (op == 3u) w.InterlockedAdd(at, 0u - x, o);
  else if (op == 4u) { int so; w.InterlockedMin(at, asint(x), so); o = asuint(so); }
  else if (op == 5u) w.InterlockedMin(at, x, o);
  else if (op == 6u) { int so; w.InterlockedMax(at, asint(x), so); o = asuint(so); }
  else if (op == 7u) w.InterlockedMax(at, x, o);
  else if (op == 8u) w.InterlockedAnd(at, x, o);
  else if (op == 9u) w.InterlockedOr(at, x, o);
  else if (op == 10u) w.InterlockedXor(at, x, o);
  else {  // 11 fmin, 12 fmax: a compare-and-swap loop (float atomics have no HLSL form)
    o = w.Load(at);
    for (uint k = 0u; k < 64u; ++k) {
      float r = op == 11u ? min(asfloat(o), asfloat(x)) : max(asfloat(o), asfloat(x));
      uint prev;
      w.InterlockedCompareExchange(at, o, asuint(r), prev);
      if (prev == o) break;
      o = prev;
    }
  }
  return o;
}
void am_store_masked(uint64_t a, uint x, uint m) {
  if (m == 0xFFFFFFFFu) { am_store(a, x); return; }
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  w.InterlockedAnd(am_at(e, a), ~m);
  w.InterlockedOr(am_at(e, a), x & m);
}
)";

// Today's form of the runtime binding (TranslateInput::feedback_plain off): kRuntimeBinding's
// memory path with the page table's entries taken as they are (a page without a window has the
// null view's entry, shader::kUnmappedEntry: no test at each access), and the feedback buffer
// (shader/feedback.h, its layout as AM_FB_* defines before this text): the frame and the loop
// limit read once at the start (am_fb_start), the texture marks (am_mark), the loop guards
// (am_guard). Nothing follows the pages a program touches: where they live is the page table's.
const char* kRuntimeBindingFeedback = R"(
cbuffer am_args : register(b0) { uint4 am_user[5]; };
RWByteAddressBuffer am_bindings : register(u0);  // image_bindings.h, kept by the runtime
static uint am_frame = 0u;
uint am_page(uint64_t a) { return (a >> 40) != 0 ? 0xFFFFFFu : uint(a >> 16); }
uint am_entry(uint64_t a) {
  ByteAddressBuffer t = ResourceDescriptorHeap[0];
  uint p = am_page(a);
  uint e = t.Load(p * 4u);
  return e;
}
uint am_win(uint e) { return e >> 16; }
uint am_at(uint e, uint64_t a) { return ((e & 0xFFFFu) << 16) | (uint(a) & 0xFFFCu); }
uint am_load(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load(am_at(e, a));
}
uint2 am_load2(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load2(am_at(e, a));
}
uint3 am_load3(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load3(am_at(e, a));
}
uint4 am_load4(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  return w.Load4(am_at(e, a));
}
void am_store(uint64_t a, uint x) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  w.Store(am_at(e, a), x);
}
uint am_sload(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load(am_at(e, a));
}
uint2 am_sload2(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load2(am_at(e, a));
}
uint4 am_sload4(uint64_t a) {
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[am_win(e)];
  return w.Load4(am_at(e, a));
}
uint am_atomic(uint op, uint64_t a, uint x, uint cmp) {
  uint e = am_entry(a), o = 0u;
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  uint at = am_at(e, a);
  if (op == 0u) w.InterlockedExchange(at, x, o);
  else if (op == 1u) w.InterlockedCompareExchange(at, cmp, x, o);
  else if (op == 2u) w.InterlockedAdd(at, x, o);
  else if (op == 3u) w.InterlockedAdd(at, 0u - x, o);
  else if (op == 4u) { int so; w.InterlockedMin(at, asint(x), so); o = asuint(so); }
  else if (op == 5u) w.InterlockedMin(at, x, o);
  else if (op == 6u) { int so; w.InterlockedMax(at, asint(x), so); o = asuint(so); }
  else if (op == 7u) w.InterlockedMax(at, x, o);
  else if (op == 8u) w.InterlockedAnd(at, x, o);
  else if (op == 9u) w.InterlockedOr(at, x, o);
  else if (op == 10u) w.InterlockedXor(at, x, o);
  else {  // 11 fmin, 12 fmax: a compare-and-swap loop (float atomics have no HLSL form)
    o = w.Load(at);
    for (uint k = 0u; k < 64u; ++k) {
      float r = op == 11u ? min(asfloat(o), asfloat(x)) : max(asfloat(o), asfloat(x));
      uint prev;
      w.InterlockedCompareExchange(at, o, asuint(r), prev);
      if (prev == o) break;
      o = prev;
    }
  }
  return o;
}
void am_store_masked(uint64_t a, uint x, uint m) {
  if (m == 0xFFFFFFFFu) { am_store(a, x); return; }
  uint e = am_entry(a);
  RWByteAddressBuffer w = ResourceDescriptorHeap[NonUniformResourceIndex(am_win(e))];
  w.InterlockedAnd(am_at(e, a), ~m);
  w.InterlockedOr(am_at(e, a), x & m);
}
// ---- the feedback buffer (shader/feedback.h) ----
// At the program's start: the frame (for the marks) and the loop guard's limit (0: the default).
uint am_fb_start() {
  RWByteAddressBuffer f = ResourceDescriptorHeap[AM_FEEDBACK_VIEW];
  uint2 h = f.Load2(AM_FB_FRAME);
  am_frame = h.x;
  return h.y == 0u ? AM_DEFAULT_LOOP_LIMIT : h.y;
}
// A loop guard reached (the program ends there): the frame at the program's slot.
void am_guard() {
  RWByteAddressBuffer f = ResourceDescriptorHeap[AM_FEEDBACK_VIEW];
  f.Store(AM_FB_GUARDED + AM_PROGRAM_SLOT * 4u, am_frame);
}
// A texture looked up: its view slot marked with the frame (every lane the same value and place).
void am_mark(uint slot) {
  RWByteAddressBuffer f = ResourceDescriptorHeap[AM_FEEDBACK_VIEW];
  f.Store(AM_FB_MARKS + (slot & 0xFFFFu) * 4u, am_frame);
}
)";

// The feedback buffer's layout and the program's slot, for kRuntimeBindingFeedback.
std::string code_marker(std::span<const uint32_t> code);
std::string feedback_defines(std::span<const uint32_t> code);
// Loop guards that report what they end (am_guard): today's form with the feedback buffer. The
// structurer's and the goto form's guards; split mode's parts keep theirs.
std::string guard_reports(std::string body) {
  const std::string from = "if (++am_spins > AM_SPIN_LIMIT) return;", to = "if (++am_spins > AM_SPIN_LIMIT) { am_guard(); return; }";
  for (size_t at = body.find(from); at != std::string::npos; at = body.find(from, at + to.size())) body.replace(at, from.size(), to);
  return body;
}

const char* kImageHelpers = R"(
// ---- images: descriptors from the bindings table, views from the descriptor heaps ----
struct AmImage { uint srv; uint alt; uint uav; uint flags; };
struct AmSampler { uint index; uint flags; };
#define AM_VALID 0x80000000u
#define AM_ARR(im) (((im).flags & 4u) != 0u)
// Implicit derivatives across the quad (lane bit 0: x, bit 1: y). Pixel shaders use the host's
// own (ddx_fine); compute and vertex shaders read the quad's lanes.
#ifndef AM_DX
#define AM_DX(x) (WaveReadLaneAt(x, am_lane | 1u) - WaveReadLaneAt(x, am_lane & ~1u))
#define AM_DY(x) (WaveReadLaneAt(x, am_lane | 2u) - WaveReadLaneAt(x, am_lane & ~2u))
#endif
uint am_bind_hash(uint4 a, uint4 b) {
  uint h = 0x811C9DC5u;
  h = (h ^ a.x) * 0x01000193u; h = (h ^ a.y) * 0x01000193u; h = (h ^ a.z) * 0x01000193u; h = (h ^ a.w) * 0x01000193u;
  h = (h ^ b.x) * 0x01000193u; h = (h ^ b.y) * 0x01000193u; h = (h ^ b.z) * 0x01000193u; h = (h ^ b.w) * 0x01000193u;
  return h ^ (h >> 16);
}
uint am_bind_hash2(uint h) {
  h ^= 0x5BD1E995u;
  h ^= h >> 16; h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u;
  return h ^ (h >> 16);
}
uint4 am_bind_slot(uint at, uint4 a, uint4 b) {
  uint4 v = am_bindings.Load4(at + 32u);
  // and()/select(): no short-circuit branches (HLSL 2021's && and ?: branch).
  return select(and(v.w != 0u, and(all(am_bindings.Load4(at) == a), all(am_bindings.Load4(at + 16u) == b))), v, uint4(0u, 0u, 0u, 0u));
}
uint4 am_bind_find(uint table, uint cap, uint size, uint4 a, uint4 b) {
  if (cap == 0u) return uint4(0u, 0u, 0u, 0u);
  uint h = am_bind_hash(a, b);
  uint4 v = am_bind_slot(table + (h & (cap - 1u)) * size, a, b);
  uint4 second = am_bind_slot(table + (am_bind_hash2(h) & (cap - 1u)) * size, a, b);
  v = select(v.w == 0u, second, v);
  return v;
}
// A descriptor the table lacks: queued once a wave for the host.
void am_bind_miss(uint kind, uint4 a, uint4 b) {
  if (!WaveIsFirstLane()) return;
  uint n;
  am_bindings.InterlockedAdd(24u, 1u, n);
  if (n >= am_bindings.Load(20u)) return;
  uint at = am_bindings.Load(16u) + n * 48u;
  am_bindings.Store4(at, uint4(kind, 0u, 0u, 0u));
  am_bindings.Store4(at + 16u, a);
  am_bindings.Store4(at + 32u, b);
}
AmImage am_image(uint4 a, uint4 b) {
  uint4 v = am_bind_find(am_bindings.Load(0u), am_bindings.Load(4u), 64u, a, b);
  if (v.w == 0u) am_bind_miss(1u, a, b);
  AmImage im;
  im.srv = WaveReadLaneFirst(v.x); im.alt = WaveReadLaneFirst(v.y); im.uav = WaveReadLaneFirst(v.z); im.flags = WaveReadLaneFirst(v.w);
  return im;
}
AmSampler am_sampler(uint4 a) {
  uint4 v = am_bind_find(am_bindings.Load(8u), am_bindings.Load(12u), 48u, a, uint4(0u, 0u, 0u, 0u));
  if (v.w == 0u) am_bind_miss(2u, a, uint4(0u, 0u, 0u, 0u));
  AmSampler sm;
  sm.index = WaveReadLaneFirst(v.x); sm.flags = WaveReadLaneFirst(v.w);
  return sm;
}

// A view of the image's numeric class (the format decides: float, uint or sint).
#define AM_CLASS_DO(T, idx, st) { uint cl_ = im.flags & 3u; \
  if (cl_ == 0u) { T<float4> t = ResourceDescriptorHeap[idx]; st; } \
  else if (cl_ == 1u) { T<uint4> t = ResourceDescriptorHeap[idx]; st; } \
  else { T<int4> t = ResourceDescriptorHeap[idx]; st; } }
#define AM_CLASS_RET(T, idx, e) AM_CLASS_DO(T, idx, return asuint(e))
#define AM_CLASS_STORE(T, idx, at) { uint cl_ = im.flags & 3u; \
  if (cl_ == 0u) { T<float4> t = ResourceDescriptorHeap[idx]; t[at] = asfloat(d); } \
  else if (cl_ == 1u) { T<uint4> t = ResourceDescriptorHeap[idx]; t[at] = d; } \
  else { T<int4> t = ResourceDescriptorHeap[idx]; t[at] = asint(d); } return; }
#define AM_NONE uint4(0u, 0u, 0u, 0u)

// Loads: c = (x, y, z or slice, sample); out of bounds reads zero.
uint4 am_load_1d(AmImage im, int4 c, int mip) {
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if ((im.flags & 16u) != 0u) {
    if (AM_ARR(im)) AM_CLASS_RET(RWTexture1DArray, im.uav, t[uint2(c.xy)])
    AM_CLASS_RET(RWTexture1D, im.uav, t[uint(c.x)])
  }
  if (AM_ARR(im)) AM_CLASS_RET(Texture1DArray, im.srv, t.Load(int3(c.xy, mip)))
  AM_CLASS_RET(Texture1D, im.srv, t.Load(int2(c.x, mip)))
}
uint4 am_load_2d(AmImage im, int4 c, int mip) {
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if ((im.flags & 16u) != 0u) {
    if (AM_ARR(im)) AM_CLASS_RET(RWTexture2DArray, im.uav, t[uint3(c.xyz)])
    AM_CLASS_RET(RWTexture2D, im.uav, t[uint2(c.xy)])
  }
  if (AM_ARR(im)) AM_CLASS_RET(Texture2DArray, im.srv, t.Load(int4(c.xyz, mip)))
  AM_CLASS_RET(Texture2D, im.srv, t.Load(int3(c.xy, mip)))
}
uint4 am_load_3d(AmImage im, int4 c, int mip) {
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if ((im.flags & 16u) != 0u) AM_CLASS_RET(RWTexture3D, im.uav, t[uint3(c.xyz)])
  AM_CLASS_RET(Texture3D, im.srv, t.Load(int4(c.xyz, mip)))
}
// A cube's faces are loaded through its 2D-array views (z = face, or layer of a cube array).
uint4 am_load_cube(AmImage im, int4 c, int mip) {
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if ((im.flags & 16u) != 0u) AM_CLASS_RET(RWTexture2DArray, im.uav, t[uint3(c.xyz)])
  AM_CLASS_RET(Texture2DArray, im.alt, t.Load(int4(c.xyz, mip)))
}
uint4 am_load_ms(AmImage im, int4 c, int mip) {
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if (AM_ARR(im)) AM_CLASS_RET(Texture2DMSArray, im.srv, t.Load(int3(c.xyz), c.w))
  AM_CLASS_RET(Texture2DMS, im.srv, t.Load(int2(c.xy), c.w))
}

// Stores, through the uav.
void am_store_1d(AmImage im, int4 c, uint4 d) {
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return;
  if (AM_ARR(im)) AM_CLASS_STORE(RWTexture1DArray, im.uav, uint2(c.xy))
  AM_CLASS_STORE(RWTexture1D, im.uav, uint(c.x))
}
void am_store_2d(AmImage im, int4 c, uint4 d) {
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return;
  if (AM_ARR(im)) AM_CLASS_STORE(RWTexture2DArray, im.uav, uint3(c.xyz))
  AM_CLASS_STORE(RWTexture2D, im.uav, uint2(c.xy))
}
void am_store_3d(AmImage im, int4 c, uint4 d) {
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return;
  AM_CLASS_STORE(RWTexture3D, im.uav, uint3(c.xyz))
}
void am_store_cube(AmImage im, int4 c, uint4 d) {
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return;
  AM_CLASS_STORE(RWTexture2DArray, im.uav, uint3(c.xyz))
}

// The console's cube coordinates (s, t in [1, 2] on the face, face + 8 * layer) as a direction
// and layer: the inverse of v_cubesc / v_cubetc / v_cubeid with s = sc / |ma| + 1.5.
float4 am_cube_dir(float3 c) {
  float u = (c.x - 1.5f) * 2.0f, v = (c.y - 1.5f) * 2.0f;
  float layer = floor((c.z + 0.5f) / 8.0f);
  uint f = uint(round(c.z - 8.0f * layer));
  float3 d;
  if (f == 0u) d = float3(1.0f, -v, -u);
  else if (f == 1u) d = float3(-1.0f, -v, u);
  else if (f == 2u) d = float3(u, 1.0f, v);
  else if (f == 3u) d = float3(u, -1.0f, -v);
  else if (f == 4u) d = float3(u, -v, 1.0f);
  else d = float3(-u, -v, -1.0f);
  return float4(d, layer);
}

#define AM_SAMPLED(im, sm) (((im).flags & (sm).flags & AM_VALID) != 0u)
// Sampling at a level: c = (x, slice) / (x, y, slice) / (x, y, z) / (direction, layer).
float4 am_sample_1d(AmImage im, AmSampler sm, float2 c, float lod) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture1DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleLevel(s, c, lod); }
  Texture1D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleLevel(s, c.x, lod);
}
float4 am_sample_2d(AmImage im, AmSampler sm, float3 c, float lod) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture2DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleLevel(s, c, lod); }
  Texture2D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleLevel(s, c.xy, lod);
}
float4 am_sample_3d(AmImage im, AmSampler sm, float3 c, float lod) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  Texture3D<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleLevel(s, c, lod);
}
float4 am_sample_cube(AmImage im, AmSampler sm, float4 c, float lod) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { TextureCubeArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleLevel(s, c, lod); }
  TextureCube<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleLevel(s, c.xyz, lod);
}
)";
// Level-of-detail helpers, only for programs with image_get_lod (the others keep their source).
const char* kLodHelpers = R"(
// The level of detail for these gradients: (clamped to the image's levels, unclamped). The
// sampler's own lod clamps are not applied.
float2 am_lod_of(float r, uint mips) {
  float l = 0.5f * log2(max(r, 1e-30f));
  return float2(clamp(l, 0.0f, float(max(mips, 1u) - 1u)), l);
}
float2 am_lod_1d(AmImage im, AmSampler sm, float dx, float dy) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  uint w, e, m;
  if (AM_ARR(im)) { Texture1DArray<float4> t = ResourceDescriptorHeap[im.srv]; t.GetDimensions(0, w, e, m); }
  else { Texture1D<float4> t1 = ResourceDescriptorHeap[im.srv]; t1.GetDimensions(0, w, m); }
  float a = dx * w, b = dy * w;
  return am_lod_of(max(a * a, b * b), m);
}
float2 am_lod_2d(AmImage im, AmSampler sm, float2 dx, float2 dy) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  uint w, h, e, m;
  if (AM_ARR(im)) { Texture2DArray<float4> t = ResourceDescriptorHeap[im.srv]; t.GetDimensions(0, w, h, e, m); }
  else { Texture2D<float4> t1 = ResourceDescriptorHeap[im.srv]; t1.GetDimensions(0, w, h, m); }
  float2 a = dx * float2(w, h), b = dy * float2(w, h);
  return am_lod_of(max(dot(a, a), dot(b, b)), m);
}
float2 am_lod_3d(AmImage im, AmSampler sm, float3 dx, float3 dy) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  uint w, h, d, m;
  Texture3D<float4> t = ResourceDescriptorHeap[im.srv]; t.GetDimensions(0, w, h, d, m);
  float3 a = dx * float3(w, h, d), b = dy * float3(w, h, d);
  return am_lod_of(max(dot(a, a), dot(b, b)), m);
}
// Cubes: direction gradients on the unit cube, whose face spans 2 units of `w` texels.
float2 am_lod_cube(AmImage im, AmSampler sm, float3 dx, float3 dy) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  uint w, h, e, m;
  if (AM_ARR(im)) { TextureCubeArray<float4> t = ResourceDescriptorHeap[im.srv]; t.GetDimensions(0, w, h, e, m); }
  else { TextureCube<float4> t1 = ResourceDescriptorHeap[im.srv]; t1.GetDimensions(0, w, h, m); }
  float3 a = dx * (0.5f * w), b = dy * (0.5f * w);
  return am_lod_of(max(dot(a, a), dot(b, b)), m);
}
)";
// The slot form's lookups (TranslateInput::slot_map; shader/feedback.h, docs/notes/slot-map.md):
// a descriptor by the slot of the title's heap it was read from. The slot map's entry is the
// binding table's (srv, alt, uav, flags), 0 until the runtime makes it; the frame stored at the
// slot's mark is both the use (the texture budget) and, on an entry still 0, the miss. A place
// outside the heap, or not at a slot's start, or a group no load filled yet (AM_NO_SLOT) reads the
// entry one past the last: always 0, the null view, as the binding table gives the all-zero T#.
const char* kSlotHelpers = R"(
// ---- the slot form: descriptors by their place in the title's heaps ----
#define AM_NO_SLOT 0xFFFFFFFFu
static uint am_vheap = 0u, am_vslots = 0u, am_sheap = 0u, am_sslots = 0u;
void am_slots_start() {
  RWByteAddressBuffer f = ResourceDescriptorHeap[AM_FEEDBACK_VIEW];
  uint4 h = f.Load4(AM_FB_VIEW_HEAP);
  am_vheap = h.x; am_vslots = h.y; am_sheap = h.z; am_sslots = h.w;
}
uint am_tslot(uint64_t p) {
  uint d = uint(p) - am_vheap;
  return select(or((p >> 32) != 0, (d & 31u) != 0u), am_vslots, min(d >> 5, am_vslots));
}
uint am_sslot(uint64_t p) {
  uint d = uint(p) - am_sheap;
  return select(or((p >> 32) != 0, (d & 15u) != 0u), am_sslots, min(d >> 4, am_sslots));
}
AmImage am_image_s(uint slot) {
  slot = WaveReadLaneFirst(min(slot, am_vslots));
  ByteAddressBuffer m = ResourceDescriptorHeap[AM_SLOT_MAP_VIEW];
  uint4 v = m.Load4(slot * 16u);
  RWByteAddressBuffer k = ResourceDescriptorHeap[AM_SLOT_MARKS_VIEW];
  k.Store(slot * 4u, am_frame);
  AmImage im;
  im.srv = v.x; im.alt = v.y; im.uav = v.z; im.flags = v.w;
  return im;
}
AmSampler am_sampler_s(uint slot) {
  slot = WaveReadLaneFirst(min(slot, am_sslots));
  ByteAddressBuffer m = ResourceDescriptorHeap[AM_SAMPLER_MAP_VIEW];
  uint2 v = m.Load2(slot * 8u);
  AmSampler sm;
  sm.index = v.x; sm.flags = v.y;
  return sm;
}
)";

// kImageHelpers in a program's form: with the feedback buffer (`marks`) each lookup marks the
// view slot it found (am_mark; slot 0, the page table's, when it found none); the slot form's
// lookups after them (`slots`).
std::string image_helpers(bool marks, bool slots = false) {
  std::string h = kImageHelpers;
  if (!marks) return h;
  const std::string from = "im.flags = WaveReadLaneFirst(v.w);\n";
  const size_t at = h.find(from);
  if (at != std::string::npos) h.replace(at, from.size(), from + "  am_mark(im.srv);\n");
  if (slots) {
    const auto def = [&h](const char* name, uint32_t v) { h += std::string("#define ") + name + " " + num(v) + "u\n"; };
    def("AM_FB_VIEW_HEAP", kFeedbackViewHeap);
    def("AM_SLOT_MAP_VIEW", kSlotMapView);
    def("AM_SLOT_MARKS_VIEW", kSlotMarksView);
    def("AM_SAMPLER_MAP_VIEW", kSamplerMapView);
    h += kSlotHelpers;
  }
  return h;
}

// The slot form (TranslateInput::slot_map): the lookups that take a descriptor by its place in the
// title's heap (Ctx::slot_image_sites, slot_sampler_sites), the groups whose place is kept
// (slot_images, slot_samplers: am_tsl<g>, am_ssl<g>) and the loads that keep it (slot_fills).
// Reaching definitions over the program's instructions: for each SGPR where each instruction
// starts, the one instruction that last wrote it on every path there (or none: the value the
// program started with; or several). An SGPR holds a table address when its definition makes one:
// a root's own SGPR at the start, the root a table or a heap (types 3, 5, 6; the low half of the
// address); a copy of one; one plus a number; a shifted number plus one. A lookup takes the slot
// form when each register of its descriptor was defined by an s_load_dword* from a table address,
// word k of the group at word k of one descriptor: one load, or loads from the same base and
// offset register (the same definitions) at offsets 16 bytes apart (a T# read in halves). The
// place is kept at every load from a table address that fills the group's first register; a
// lookup reached before any reads AM_NO_SLOT (the null entry, as the binding table gives the
// all-zero T# the registers hold).
void find_slot_groups(const TranslateInput& in, const rd::ProgramScan& scan, Ctx& c) {
  if (scan.indirect) return;
  const bool merged = in.stage == HwStage::Ms || in.stage == HwStage::Gs || in.stage == HwStage::Hs;
  const uint32_t user_base = merged ? 8u : 0u;  // console_program.h, RootArrival
  std::bitset<128> table_root;
  for (const RootArrival& r : in.root_layout) {
    if (r.root != 3 && r.root != 5 && r.root != 6) continue;
    if (r.sgprs && user_base + r.user < 106) table_root.set(user_base + r.user);
  }
  const std::vector<uint32_t>& starts = scan.starts;
  const size_t n = starts.size();
  std::vector<rd::Instruction> insns(n);
  std::unordered_map<uint32_t, uint32_t> at_pc;
  std::set<uint32_t> tgroups, sgroups;
  for (size_t i = 0; i < n; ++i) {
    rd::Instruction& x = insns[i];
    if (rd::decode(in.code, starts[i], x) != rd::DecodeStatus::Ok || !x.info) return;
    at_pc[starts[i]] = static_cast<uint32_t>(i);
    if (x.encoding != rd::Encoding::Mimg) continue;
    const std::string_view name = x.info->name;
    if (name.starts_with("image_bvh")) continue;
    tgroups.insert(x.field(Field::SRSRC) * 4);
    if (name.starts_with("image_sample") || name.starts_with("image_gather4") || name == "image_get_lod") sgroups.insert(x.field(Field::SSAMP) * 4);
  }
  if (tgroups.empty() && sgroups.empty()) return;
  // Successors of each instruction (as mask_kinds finds them); a call or a jump we cannot follow
  // leaves the program in the binding table's form.
  std::vector<std::array<uint32_t, 2>> succ(n, {UINT32_MAX, UINT32_MAX});
  for (size_t i = 0; i < n; ++i) {
    const rd::Instruction& x = insns[i];
    const std::string_view name = x.info->name;
    const uint32_t next = starts[i] + x.dwords;
    const auto index = [&](uint64_t pc) {
      const auto it = at_pc.find(static_cast<uint32_t>(pc));
      return it == at_pc.end() ? UINT32_MAX : it->second;
    };
    if (x.info->flags & rd::kTerminator) continue;
    if (name == "s_swappc_b64") return;
    if (name == "s_setpc_b64") {
      const int64_t t = rd::far_jump_target(scan, starts[i]);
      if (t < 0) return;
      succ[i][0] = index(static_cast<uint64_t>(t));
      continue;
    }
    if (x.info->flags & rd::kBranch) {
      succ[i][0] = index(static_cast<uint64_t>(static_cast<int64_t>(next) + static_cast<int16_t>(x.field(Field::SIMM16))));
      if (name != "s_branch") succ[i][1] = index(next);
      continue;
    }
    succ[i][0] = index(next);
  }
  // Definitions: kEntry (the program's start), kMany (several reach), else the instruction's index.
  constexpr uint32_t kUnreached = UINT32_MAX, kMany = UINT32_MAX - 1, kEntry = UINT32_MAX - 2;
  using Defs = std::array<uint32_t, 106>;
  std::vector<Defs> at(n);
  for (Defs& d : at) d.fill(kUnreached);
  at[0].fill(kEntry);
  std::vector<std::pair<uint32_t, uint32_t>> w;
  std::vector<std::vector<std::pair<uint32_t, uint32_t>>> writes(n);
  for (size_t i = 0; i < n; ++i) sgpr_writes(insns[i], c.wave64, writes[i]);
  std::vector<uint32_t> work{0};
  std::vector<bool> queued(n, false);
  queued[0] = true;
  while (!work.empty()) {
    const uint32_t i = work.back();
    work.pop_back();
    queued[i] = false;
    Defs out = at[i];
    for (const auto& [first, count] : writes[i]) {
      for (uint32_t r = first; r < first + count && r < 106; ++r) out[r] = i;
    }
    for (const uint32_t s : succ[i]) {
      if (s == UINT32_MAX) continue;
      bool changed = false;
      for (uint32_t r = 0; r < 106; ++r) {
        uint32_t& d = at[s][r];
        const uint32_t v = d == kUnreached ? out[r] : d == out[r] ? d : kMany;
        if (v != d) {
          d = v;
          changed = true;
        }
      }
      if (changed && !queued[s]) {
        queued[s] = true;
        work.push_back(s);
      }
    }
  }
  // Whether SGPR r holds a table address where instruction i starts.
  std::unordered_map<uint64_t, int8_t> memo;  // (definition, register) -> 1 yes, 0 no, -1 being found
  std::function<bool(uint32_t, uint32_t)> address_at;
  const auto made = [&](uint32_t j, uint32_t r) -> bool {  // definition j, register r
    const uint64_t key = (uint64_t{j} << 8) | r;
    if (const auto it = memo.find(key); it != memo.end()) return it->second == 1;
    memo[key] = -1;
    const rd::Instruction& x = insns[j];
    const std::string_view name = x.info->name;
    const auto src = [&](Field f, uint32_t& s) {
      if (!x.has_field(f)) return false;
      s = x.field(f);
      return s < 106;
    };
    uint32_t a = 0, b = 0;
    const bool ra = src(Field::SSRC0, a), rb = src(Field::SSRC1, b);
    bool yes = false;
    if (x.encoding == rd::Encoding::Sop1) {
      const uint32_t dst = x.field(Field::SDST);
      if (name == "s_mov_b32") yes = ra && address_at(j, a);
      else if (name == "s_mov_b64") yes = ra && r >= dst && a + (r - dst) < 106 && address_at(j, a + (r - dst));
      else if (name == "s_cmov_b32") yes = ra && address_at(j, a) && address_at(j, r);
    } else if (x.encoding == rd::Encoding::Sop2) {
      if (name == "s_cselect_b32") yes = ra && rb && address_at(j, a) && address_at(j, b);
      else if (name == "s_add_u32" || name == "s_add_i32") yes = (ra && address_at(j, a)) || (rb && address_at(j, b));
      else if (name == "s_sub_u32" || name == "s_sub_i32") yes = ra && address_at(j, a);
      else if (name.starts_with("s_lshl") && name.ends_with("_add_u32")) yes = rb && address_at(j, b);
    } else if (x.encoding == rd::Encoding::Sopk) {
      yes = name == "s_addk_i32" && address_at(j, r);
    }
    memo[key] = yes ? 1 : 0;
    return yes;
  };
  address_at = [&](uint32_t i, uint32_t r) -> bool {
    if (r >= 106) return false;
    const uint32_t d = at[i][r];
    if (d == kEntry) return table_root[r];
    if (d >= kMany) return false;
    return made(d, r);
  };
  // A scalar load from a table address: its first destination register and count.
  const auto table_load = [&](uint32_t j, uint32_t& dst, uint32_t& count) {
    const rd::Instruction& x = insns[j];
    const std::string_view name = x.info->name;
    if (x.encoding != rd::Encoding::Smem || !name.starts_with("s_load_dword")) return false;
    dst = x.field(Field::SDATA);
    count = name.ends_with("x16") ? 16 : name.ends_with("x8") ? 8 : name.ends_with("x4") ? 4 : name.ends_with("x2") ? 2 : 1;
    return address_at(j, x.field(Field::SBASE) * 2);
  };
  const auto imm = [&](uint32_t j) { return static_cast<int32_t>(insns[j].field(Field::OFFSET) << 11) >> 11; };
  // Whether the lookup at instruction i reads group g (`size` words) as one descriptor from a table.
  const auto whole = [&](uint32_t i, uint32_t g, uint32_t size) {
    if (g + size > 106) return false;
    const uint32_t first = at[i][g];
    uint32_t d0 = 0, n0 = 0;
    if (first >= kEntry || !table_load(first, d0, n0) || g < d0 || g >= d0 + n0) return false;
    const rd::Instruction& a = insns[first];
    for (uint32_t k = 1; k < size; ++k) {
      const uint32_t def = at[i][g + k];
      uint32_t d = 0, cnt = 0;
      if (def >= kEntry || !table_load(def, d, cnt) || g + k < d || g + k >= d + cnt) return false;
      if (def == first) {
        if (g + k >= d0 + n0) return false;
        continue;
      }
      // Another load: the same base and offset register, as defined where the first load ran,
      // at the next 16 bytes of the same descriptor.
      const rd::Instruction& b = insns[def];
      const uint32_t base = a.field(Field::SBASE) * 2, so = a.field(Field::SOFFSET);
      if (b.field(Field::SBASE) * 2 != base || b.field(Field::SOFFSET) != so) return false;
      if (at[def][base] != at[first][base] || at[def][base + 1] != at[first][base + 1]) return false;
      if (so != 125 && (so >= 106 || at[def][so] != at[first][so])) return false;
      if (int64_t{imm(def)} + 4 * (int64_t{g + k} - d) != int64_t{imm(first)} + 4 * (int64_t{g} - d0) + 4 * int64_t{k}) return false;
    }
    return true;
  };
  for (size_t i = 0; i < n; ++i) {
    const rd::Instruction& x = insns[i];
    if (x.encoding != rd::Encoding::Mimg || at[i][0] == kUnreached) continue;
    const std::string_view name = x.info->name;
    if (name.starts_with("image_bvh")) continue;
    const uint32_t t = x.field(Field::SRSRC) * 4, s = x.field(Field::SSAMP) * 4;
    if (whole(static_cast<uint32_t>(i), t, 8)) {
      c.slot_image_sites.insert(starts[i]);
      c.slot_images.insert(t);
    }
    if ((name.starts_with("image_sample") || name.starts_with("image_gather4") || name == "image_get_lod") && whole(static_cast<uint32_t>(i), s, 4)) {
      c.slot_sampler_sites.insert(starts[i]);
      c.slot_samplers.insert(s);
    }
  }
  // Every load from a table address that fills a kept group's first register keeps its place.
  for (size_t j = 0; j < n; ++j) {
    uint32_t d = 0, cnt = 0;
    if (at[j][0] == kUnreached || !table_load(static_cast<uint32_t>(j), d, cnt)) continue;
    for (const uint32_t g : c.slot_images) {
      if (g >= d && g < d + cnt) c.slot_fills[starts[j]].push_back({g, g - d, false});
    }
    for (const uint32_t g : c.slot_samplers) {
      if (g >= d && g < d + cnt) c.slot_fills[starts[j]].push_back({g, g - d, true});
    }
  }
}

std::string feedback_defines(std::span<const uint32_t> code) {
  std::string h;
  const auto def = [&h](const char* name, uint32_t v) { h += std::string("#define ") + name + " " + num(v) + "u\n"; };
  def("AM_FEEDBACK_VIEW", kFeedbackView);
  def("AM_FB_FRAME", kFeedbackFrame);
  def("AM_FB_LOOP_LIMIT", kFeedbackLoopLimit);
  def("AM_FB_MARKS", kFeedbackMarks);
  def("AM_FB_GUARDED", kFeedbackGuarded);
  def("AM_DEFAULT_LOOP_LIMIT", kDefaultLoopLimit);
  def("AM_PROGRAM_SLOT", feedback_program_slot(code_marker(code)));
  return h;
}

// The binding's text in the program's form: the tests', the runtime's, or the runtime's with the
// feedback buffer (and then the loop guard's limit from it, unless the program fixes its own).
std::string binding_text(const TranslateInput& in, bool feedback, Binding binding) {
  if (binding != Binding::Runtime) return kTestBinding;
  if (!feedback) return kRuntimeBinding;
  std::string h = feedback_defines(in.code) + kRuntimeBindingFeedback;
  if (!sliced_program(code_marker(in.code))) h += "#undef AM_SPIN_LIMIT\n#define AM_SPIN_LIMIT am_spin_max\n";
  return h;
}

const char* kImageHelpers2 = R"(// Sampling with gradients (given, or taken across the console's quads of lanes).
// `cl`: the _cl forms' clamp, the least (finest) level a sample reads; 0 clamps nothing.
float4 am_grad_1d(AmImage im, AmSampler sm, float2 c, float dx, float dy, float cl = 0.0f) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture1DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleGrad(s, c, dx, dy, 0, cl); }
  Texture1D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleGrad(s, c.x, dx, dy, 0, cl);
}
float4 am_grad_2d(AmImage im, AmSampler sm, float3 c, float2 dx, float2 dy, float cl = 0.0f) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture2DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleGrad(s, c, dx, dy, int2(0, 0), cl); }
  Texture2D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleGrad(s, c.xy, dx, dy, int2(0, 0), cl);
}
float4 am_grad_3d(AmImage im, AmSampler sm, float3 c, float3 dx, float3 dy, float cl = 0.0f) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  Texture3D<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleGrad(s, c, dx, dy, int3(0, 0, 0), cl);
}
float4 am_grad_cube(AmImage im, AmSampler sm, float4 c, float3 dx, float3 dy, float cl = 0.0f) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { TextureCubeArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleGrad(s, c, dx, dy, cl); }
  TextureCube<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleGrad(s, c.xyz, dx, dy, cl);
}
// Depth compares at level 0, with the S#'s comparison.
float am_cmp_lz_1d(AmImage im, AmSampler sm, float2 c, float ref) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerComparisonState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture1DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleCmpLevelZero(s, c, ref); }
  Texture1D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleCmpLevelZero(s, c.x, ref);
}
float am_cmp_lz_2d(AmImage im, AmSampler sm, float3 c, float ref) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerComparisonState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { Texture2DArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleCmpLevelZero(s, c, ref); }
  Texture2D<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleCmpLevelZero(s, c.xy, ref);
}
float am_cmp_lz_cube(AmImage im, AmSampler sm, float4 c, float ref) {
  if (!AM_SAMPLED(im, sm)) return 0.0f;
  SamplerComparisonState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) { TextureCubeArray<float4> t = ResourceDescriptorHeap[im.srv]; return t.SampleCmpLevelZero(s, c, ref); }
  TextureCube<float4> t1 = ResourceDescriptorHeap[im.srv]; return t1.SampleCmpLevelZero(s, c.xyz, ref);
}
// Gathers one channel of the four texels a bilinear sample would use (D3D's order).
#define AM_GATHER(t, s, p, o) (comp == 0u ? t.GatherRed(s, p, o) : comp == 1u ? t.GatherGreen(s, p, o) : \
                               comp == 2u ? t.GatherBlue(s, p, o) : t.GatherAlpha(s, p, o))
#define AM_GATHER_NO(t, s, p) (comp == 0u ? t.GatherRed(s, p) : comp == 1u ? t.GatherGreen(s, p) : \
                               comp == 2u ? t.GatherBlue(s, p) : t.GatherAlpha(s, p))
uint4 am_gather_2d(AmImage im, AmSampler sm, float3 c, uint comp, int2 o) {
  if (!AM_SAMPLED(im, sm)) return AM_NONE;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) AM_CLASS_RET(Texture2DArray, im.srv, AM_GATHER(t, s, c, o))
  AM_CLASS_RET(Texture2D, im.srv, AM_GATHER(t, s, c.xy, o))
}
// Gather at a level (image_gather4_l): the 2x2 texels around c at level round(lod), in Gather's
// order (-x+y, +x+y, +x-y, -x-y). Float images read each texel with SampleLevel at its centre
// (exact under point and linear filtering, and the sampler's addressing applies); integer
// images load it, clamped to the level.
float am_pick(float4 v, uint comp) { return select(comp == 0u, v.x, select(comp == 1u, v.y, select(comp == 2u, v.z, v.w))); }
uint am_pick_u(uint4 v, uint comp) { return select(comp == 0u, v.x, select(comp == 1u, v.y, select(comp == 2u, v.z, v.w))); }
uint4 am_gather_l_2d(AmImage im, AmSampler sm, float3 c, float lod, uint comp, int2 o) {
  if (!AM_SAMPLED(im, sm)) return AM_NONE;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  const bool arr = AM_ARR(im);
  uint w = 1u, h = 1u, e = 1u, n = 1u;
  if (arr) AM_CLASS_DO(Texture2DArray, im.srv, t.GetDimensions(0, w, h, e, n))
  else AM_CLASS_DO(Texture2D, im.srv, t.GetDimensions(0, w, h, n))
  const uint L = min(uint(max(lod, 0.0f) + 0.5f), max(n, 1u) - 1u);
  const float2 size = float2(max(w >> L, 1u), max(h >> L, 1u));
  const float2 b = floor(c.xy * size - 0.5f) + float2(o);
  const float2 q[4] = {b + float2(0.5f, 1.5f), b + float2(1.5f, 1.5f), b + float2(1.5f, 0.5f), b + float2(0.5f, 0.5f)};
  const uint cl = im.flags & 3u;
  uint4 r = AM_NONE;
  [unroll] for (int k = 0; k < 4; ++k) {
    if (cl == 0u) {
      float4 v;
      if (arr) { Texture2DArray<float4> t = ResourceDescriptorHeap[im.srv]; v = t.SampleLevel(s, float3(q[k] / size, c.z), float(L)); }
      else { Texture2D<float4> t = ResourceDescriptorHeap[im.srv]; v = t.SampleLevel(s, q[k] / size, float(L)); }
      r[k] = asuint(am_pick(v, comp));
    } else {
      const int2 at = clamp(int2(floor(q[k])), int2(0, 0), int2(size) - 1);
      const int slice = int(round(c.z));
      uint4 u;
      if (cl == 1u) {
        if (arr) { Texture2DArray<uint4> t = ResourceDescriptorHeap[im.srv]; u = t.Load(int4(at, slice, int(L))); }
        else { Texture2D<uint4> t = ResourceDescriptorHeap[im.srv]; u = t.Load(int3(at, int(L))); }
      } else {
        if (arr) { Texture2DArray<int4> t = ResourceDescriptorHeap[im.srv]; u = asuint(t.Load(int4(at, slice, int(L)))); }
        else { Texture2D<int4> t = ResourceDescriptorHeap[im.srv]; u = asuint(t.Load(int3(at, int(L)))); }
      }
      r[k] = am_pick_u(u, comp);
    }
  }
  return r;
}
uint4 am_gather_cube(AmImage im, AmSampler sm, float4 c, uint comp) {
  if (!AM_SAMPLED(im, sm)) return AM_NONE;
  SamplerState s = SamplerDescriptorHeap[sm.index];
  if (AM_ARR(im)) AM_CLASS_RET(TextureCubeArray, im.srv, AM_GATHER_NO(t, s, c))
  AM_CLASS_RET(TextureCube, im.srv, AM_GATHER_NO(t, s, c.xyz))
}
// Size of a level: (width, height, depth or layers, levels).
uint4 am_info_1d(AmImage im, uint mip) {
  uint w = 0u, e = 1u, n = 0u;
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if (AM_ARR(im)) AM_CLASS_DO(Texture1DArray, im.srv, t.GetDimensions(mip, w, e, n))
  else AM_CLASS_DO(Texture1D, im.srv, t.GetDimensions(mip, w, n))
  return uint4(w, e, 1u, n);
}
uint4 am_info_2d(AmImage im, uint mip) {
  uint w = 0u, h = 0u, e = 1u, n = 0u;
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if (AM_ARR(im)) AM_CLASS_DO(Texture2DArray, im.srv, t.GetDimensions(mip, w, h, e, n))
  else AM_CLASS_DO(Texture2D, im.srv, t.GetDimensions(mip, w, h, n))
  return uint4(w, h, e, n);
}
uint4 am_info_3d(AmImage im, uint mip) {
  uint w = 0u, h = 0u, d = 0u, n = 0u;
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  AM_CLASS_DO(Texture3D, im.srv, t.GetDimensions(mip, w, h, d, n))
  return uint4(w, h, d, n);
}
uint4 am_info_cube(AmImage im, uint mip) {
  uint w = 0u, h = 0u, e = 1u, n = 0u;
  if ((im.flags & AM_VALID) == 0u) return AM_NONE;
  if (AM_ARR(im)) AM_CLASS_DO(TextureCubeArray, im.srv, t.GetDimensions(mip, w, h, e, n))
  else AM_CLASS_DO(TextureCube, im.srv, t.GetDimensions(mip, w, h, n))
  return uint4(w, h, e, n);
}
// 32-bit image atomics (the numbering of am_atomic); the value before.
#define AM_IMG_ATOMIC(r) \
  if (op == 0u) InterlockedExchange(r, x, o); else if (op == 1u) InterlockedCompareExchange(r, cmp, x, o); \
  else if (op == 2u) InterlockedAdd(r, x, o); else if (op == 3u) InterlockedAdd(r, 0u - x, o); \
  else if (op == 5u) InterlockedMin(r, x, o); else if (op == 7u) InterlockedMax(r, x, o); \
  else if (op == 8u) InterlockedAnd(r, x, o); else if (op == 9u) InterlockedOr(r, x, o); else InterlockedXor(r, x, o);
#define AM_IMG_ATOMIC_S(r) { int so = 0; if (op == 4u) InterlockedMin(r, asint(x), so); else InterlockedMax(r, asint(x), so); o = asuint(so); }
#define AM_ATOMIC_BODY(T, at) \
  if (op == 4u || op == 6u) { T<int> t = ResourceDescriptorHeap[im.uav]; AM_IMG_ATOMIC_S(t[at]) } \
  else { T<uint> t = ResourceDescriptorHeap[im.uav]; AM_IMG_ATOMIC(t[at]) }
uint am_atomic_1d(AmImage im, int4 c, uint op, uint x, uint cmp) {
  uint o = 0u;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  if (AM_ARR(im)) { AM_ATOMIC_BODY(RWTexture1DArray, uint2(c.xy)) } else { AM_ATOMIC_BODY(RWTexture1D, uint(c.x)) }
  return o;
}
uint am_atomic_2d(AmImage im, int4 c, uint op, uint x, uint cmp) {
  uint o = 0u;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  if (AM_ARR(im)) { AM_ATOMIC_BODY(RWTexture2DArray, uint3(c.xyz)) } else { AM_ATOMIC_BODY(RWTexture2D, uint2(c.xy)) }
  return o;
}
uint am_atomic_3d(AmImage im, int4 c, uint op, uint x, uint cmp) {
  uint o = 0u;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  AM_ATOMIC_BODY(RWTexture3D, uint3(c.xyz))
  return o;
}
)";

// 64-bit image atomics (am_atomic's numbering; the texture's R32G32_UINT view): the value before.
const char* kAtomic64Helpers = R"(
#define AM_IMG_ATOMIC64(r) \
  if (op == 0u) InterlockedExchange(r, x, o); else if (op == 1u) InterlockedCompareExchange(r, cmp, x, o); \
  else if (op == 2u) InterlockedAdd(r, x, o); else if (op == 3u) InterlockedAdd(r, uint64_t(0) - x, o); \
  else if (op == 5u) InterlockedMin(r, x, o); else if (op == 7u) InterlockedMax(r, x, o); \
  else if (op == 8u) InterlockedAnd(r, x, o); else if (op == 9u) InterlockedOr(r, x, o); else InterlockedXor(r, x, o);
#define AM_IMG_ATOMIC64_S(r) { int64_t so = 0; if (op == 4u) InterlockedMin(r, int64_t(x), so); else InterlockedMax(r, int64_t(x), so); o = uint64_t(so); }
#define AM_ATOMIC64_BODY(T, at) \
  if (op == 4u || op == 6u) { T<int64_t> t = ResourceDescriptorHeap[im.uav]; AM_IMG_ATOMIC64_S(t[at]) } \
  else { T<uint64_t> t = ResourceDescriptorHeap[im.uav]; AM_IMG_ATOMIC64(t[at]) }
uint64_t am_atomic64_1d(AmImage im, int4 c, uint op, uint64_t x, uint64_t cmp) {
  uint64_t o = 0;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  if (AM_ARR(im)) { AM_ATOMIC64_BODY(RWTexture1DArray, uint2(c.xy)) } else { AM_ATOMIC64_BODY(RWTexture1D, uint(c.x)) }
  return o;
}
uint64_t am_atomic64_2d(AmImage im, int4 c, uint op, uint64_t x, uint64_t cmp) {
  uint64_t o = 0;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  if (AM_ARR(im)) { AM_ATOMIC64_BODY(RWTexture2DArray, uint3(c.xyz)) } else { AM_ATOMIC64_BODY(RWTexture2D, uint2(c.xy)) }
  return o;
}
uint64_t am_atomic64_3d(AmImage im, int4 c, uint op, uint64_t x, uint64_t cmp) {
  uint64_t o = 0;
  if ((im.flags & (AM_VALID | 8u)) != (AM_VALID | 8u)) return o;
  AM_ATOMIC64_BODY(RWTexture3D, uint3(c.xyz))
  return o;
}
)";

const char* kBufferHelpers = R"(
// A V#: base address (48 bits), stride (14 bits), records; returns the address and how many
// bytes from it are in bounds (raw buffers: stride 0 counts bytes).
void am_buffer_address(uint4 rs, uint index, uint offset, uint soffset, out uint64_t p, out uint lim) {
  uint64_t base = am_u64(rs.x, rs.y & 0xFFFFu);
  uint stride = (rs.y >> 16) & 0x3FFFu;
  uint records = rs.z;
  uint64_t at = uint64_t(index) * stride + offset;
  p = base + at + soffset;
  uint64_t range = stride == 0u ? uint64_t(records) : uint64_t(records) * stride;
  lim = select(at >= range, 0u, uint(min(range - at, uint64_t(16))));
}

uint am_fmt_info(uint f) { return f < 78u ? am_formats[f] : 0u; }
uint am_fmt_width(uint info, uint k) { return (info >> (6u + 6u * k)) & 63u; }
uint am_fmt_bytes(uint info) {
  // Absent channels have width 0.
  return (am_fmt_width(info, 0u) + am_fmt_width(info, 1u) + am_fmt_width(info, 2u) + am_fmt_width(info, 3u)) >> 3;
}
// The 1 a missing W reads as: 1 for the integer types, 1.0 otherwise.
uint am_fmt_one(uint info) { uint t = info & 7u; return t == 4u || t == 5u ? 1u : 0x3F800000u; }

// One typed element: its channels as the shader sees them, after the V#'s selects (word 3, three
// bits a channel: 0, 1, or X..W as 4..7). Out of bounds reads zero.
// One channel of a typed element: its bits at `o` in `raw`, converted by the format's type.
// No branches and no vector indexed by a value (that keeps the vector in memory, as scratch).
uint am_pick4(uint4 c, uint k) { return select(k == 0u, c.x, select(k == 1u, c.y, select(k == 2u, c.z, c.w))); }
uint am_fmt_chan(uint4 raw, uint info, uint k, uint o) {
  uint t = info & 7u, w = am_fmt_width(info, k);
  uint m = select(w >= 32u, 0xFFFFFFFFu, (1u << w) - 1u);
  uint x = (am_pick4(raw, o >> 5) >> (o & 31u)) & m;
  int sx = int(x << (32u - w)) >> (32u - w);
  uint fl = select(w == 32u, x, asuint(f16tof32(x << (15u - min(w, 15u)))));  // half, or the unsigned 11/10-bit floats
  uint r = select(t == 0u, asuint(float(x) / float(m)),
           select(t == 1u, asuint(max(float(sx) / float(m >> 1), -1.0f)),
           select(t == 2u, asuint(float(x)),
           select(t == 3u, asuint(float(sx)),
           select(t == 4u, x, select(t == 5u, asuint(sx), fl))))));
  return select(k >= ((info >> 3) & 7u), select(k == 3u, am_fmt_one(info), 0u), r);
}
uint am_fmt_select(uint4 c, uint info, uint sel) { return select(sel >= 4u, am_pick4(c, sel & 3u), select(sel == 1u, am_fmt_one(info), 0u)); }
uint4 am_fmt_load(uint64_t p, uint lim, uint info, uint w3) {
  // Every dword read in one load, the unused ones dropped by select (memory reads are harmless).
  uint eb = am_fmt_bytes(info);
  uint4 q = am_load4(p & ~uint64_t(3));
  uint4 raw = uint4(select(eb < 4u, q.x >> (uint(p & 3u) * 8u), q.x), select(eb >= 8u, q.y, 0u),
                    select(eb >= 12u, q.z, 0u), select(eb >= 16u, q.w, 0u));
  uint w0 = am_fmt_width(info, 0u), w1 = am_fmt_width(info, 1u), w2 = am_fmt_width(info, 2u);
  uint4 c = uint4(am_fmt_chan(raw, info, 0u, 0u), am_fmt_chan(raw, info, 1u, w0), am_fmt_chan(raw, info, 2u, w0 + w1),
                  am_fmt_chan(raw, info, 3u, w0 + w1 + w2));
  uint4 res = uint4(am_fmt_select(c, info, w3 & 7u), am_fmt_select(c, info, (w3 >> 3) & 7u), am_fmt_select(c, info, (w3 >> 6) & 7u),
                    am_fmt_select(c, info, (w3 >> 9) & 7u));
  // Outside the buffer (or no format): all zeros, as before.
  return select(eb == 0u || eb > lim, uint4(0u, 0u, 0u, 0u), res);
}

// Writes the first `n` channels of one typed element.
// One channel's bits for a store, placed at `o` into data / mask.
void am_fmt_put(inout uint4 data, inout uint4 mask, uint info, uint k, uint o, uint n, uint value) {
  bool on = and(k < ((info >> 3) & 7u), k < n);
  uint t = info & 7u, w = am_fmt_width(info, k);
  uint m = select(w >= 32u, 0xFFFFFFFFu, (1u << w) - 1u), h = m >> 1;
  float f = asfloat(value);
  uint x = select(t == 0u, uint(round(saturate(f) * float(m))),
           select(t == 1u, uint(int(round(clamp(f, -1.0f, 1.0f) * float(h)))),
           select(t == 2u, min(am_cvt_u32(f), m),
           select(t == 3u, uint(clamp(am_cvt_i32(f), -int(h) - 1, int(h))),
           select(t == 4u, min(value, m),
           select(t == 5u, uint(clamp(int(value), -int(h) - 1, int(h))),
           select(w == 32u, value, select(w == 16u, am_f16(f), am_f16(max(f, 0.0f)) >> (15u - min(w, 15u))))))))));
  // The dword the channel's bits go to, as a vector of 0 / 1: no index by a value.
  uint4 at = select(on, uint4((o >> 5) == uint4(0u, 1u, 2u, 3u)), uint4(0u, 0u, 0u, 0u));
  data |= at * ((x & m) << (o & 31u));
  mask |= at * (m << (o & 31u));
}
// Writes the first `n` channels of one typed element.
void am_fmt_store(uint64_t p, uint lim, uint info, uint n, uint4 val) {
  uint eb = am_fmt_bytes(info);
  if (or(eb == 0u, eb > lim)) return;
  uint4 data = uint4(0u, 0u, 0u, 0u), mask = uint4(0u, 0u, 0u, 0u);
  uint w0 = am_fmt_width(info, 0u), w1 = am_fmt_width(info, 1u), w2 = am_fmt_width(info, 2u);
  am_fmt_put(data, mask, info, 0u, 0u, n, val.x);
  am_fmt_put(data, mask, info, 1u, w0, n, val.y);
  am_fmt_put(data, mask, info, 2u, w0 + w1, n, val.z);
  am_fmt_put(data, mask, info, 3u, w0 + w1 + w2, n, val.w);
  if (eb < 4u) {
    uint sh = uint(p & 3u) * 8u;
    am_store_masked(p & ~uint64_t(3), data.x << sh, mask.x << sh);
    return;
  }
  if (mask.x != 0u) am_store_masked(p, data.x, mask.x);
  if (eb >= 8u && mask.y != 0u) am_store_masked(p + 4u, data.y, mask.y);
  if (eb >= 12u && mask.z != 0u) am_store_masked(p + 8u, data.z, mask.z);
  if (eb >= 16u && mask.w != 0u) am_store_masked(p + 12u, data.w, mask.w);
}
)";

// image_bvh_intersect_ray / image_bvh64_intersect_ray, the ray-tracing node test (only programs
// with it get this). From the console SDK's "Raytracing hardware design" page: the node pointer's
// bits 2:0 are the node's kind (0-3 triangle k of a triangle node, 4 a box node of f16 bounds, 5
// one of f32 bounds), the rest the node in 64-byte units past the descriptor's base (bits 39:0,
// 256-byte units); the descriptor's bits 62:55 grow boxes by ULPs, bit 63 sorts the hit children
// nearest first, bits 105:64 hold the node count - 1 (bounds), bit 120 the triangle return mode.
// Box node: four child pointers, then four boxes (min xyz, max xyz); the result is each child the
// ray enters within [0, extent], 0xFFFFFFFF for the rest. Triangle node: five vertices, triangles
// {0,1,2} {1,3,2} {2,3,4} {2,4,0}, a dword at byte 60 (mode 1: per triangle a byte whose bits
// 1:0 / 3:2 name the vertex that barycentric I / J weighs; mode 0: the triangle id). The test is
// the watertight one (Woop, Benthin and Wald, JCGT 2013), as the page says the hardware's is;
// it returns the distance as numerator and denominator (positive for a triangle clockwise from
// the ray's origin), then I and J over the same denominator (mode 1) or the id plus the triangle
// and a hit flag (mode 0). A miss: +infinity, 1, 0, 0. A ray with a NaN, or an infinite origin,
// is an inactive lane on the console: it gets misses. Kinds 6 and 7 (reserved) miss.
const char* kBvhHelpers = R"(
float am_bvh_c(float3 v, uint k) { return k == 0u ? v.x : (k == 1u ? v.y : v.z); }
uint4 am_bvh_box(uint4 t, uint64_t node, bool f32, float extent, float3 o, float3 id) {
  uint4 child = am_load4(node);
  float grow = float((t.y >> 23) & 0xFFu) * 1.1920929e-7f;
  float4 key = float4(0.0f, 0.0f, 0.0f, 0.0f);
  uint4 res = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
  [unroll] for (uint k = 0u; k < 4u; ++k) {
    float3 lo, hi;
    if (f32) {
      lo = asfloat(am_load3(node + 16u + 24u * k));
      hi = asfloat(am_load3(node + 28u + 24u * k));
    } else {
      uint3 q = am_load3(node + 16u + 12u * k);
      lo = float3(f16tof32(q.x), f16tof32(q.x >> 16), f16tof32(q.y));
      hi = float3(f16tof32(q.y >> 16), f16tof32(q.z), f16tof32(q.z >> 16));
    }
    // Slabs; min / max drop the NaN of 0 * infinity (a ray along a box's face).
    float3 a = (lo - o) * id, b = (hi - o) * id;
    float3 n = min(a, b), x = max(a, b);
    float t0 = max(max(n.x, n.y), max(n.z, 0.0f)) * (1.0f - grow);
    float t1 = min(min(x.x, x.y), min(x.z, extent)) * (1.0f + grow);
    bool hit = t0 <= t1 && child[k] != 0xFFFFFFFFu;
    key[k] = hit ? t0 : asfloat(0x7F800000u);
    res[k] = hit ? child[k] : 0xFFFFFFFFu;
  }
  if ((t.y >> 31) != 0u) {
    // Nearest first: a sorting network over (key, child); misses (+infinity) go last.
    [unroll] for (uint s = 0u; s < 5u; ++s) {
      uint i = s == 0u ? 0u : s == 1u ? 2u : s == 2u ? 0u : s == 3u ? 1u : 1u;
      uint j = s == 0u ? 1u : s == 1u ? 3u : s == 2u ? 2u : s == 3u ? 3u : 2u;
      bool swap = key[j] < key[i];
      float ki = key[i], kj = key[j];
      uint ri = res[i], rj = res[j];
      key[i] = swap ? kj : ki; key[j] = swap ? ki : kj;
      res[i] = swap ? rj : ri; res[j] = swap ? ri : rj;
    }
  }
  return res;
}
uint4 am_bvh_triangle(uint4 t, uint64_t node, uint k, float extent, float3 o, float3 d) {
  uint4 miss = uint4(0x7F800000u, 0x3F800000u, 0u, 0u);
  uint4 q0 = am_load4(node), q1 = am_load4(node + 16u), q2 = am_load4(node + 32u), q3 = am_load4(node + 48u);
  float3 p[5] = {asfloat(q0.xyz), asfloat(uint3(q0.w, q1.x, q1.y)), asfloat(uint3(q1.z, q1.w, q2.x)),
                 asfloat(q2.yzw), asfloat(q3.xyz)};
  uint ia = k == 1u ? 1u : (k == 0u ? 0u : 2u);
  uint ib = k == 0u ? 1u : (k == 3u ? 4u : 3u);
  uint ic = k == 0u ? 2u : (k == 1u ? 2u : (k == 2u ? 4u : 0u));
  float3 A = p[ia] - o, B = p[ib] - o, C = p[ic] - o;
  // The axis the ray runs most along is z; x and y swap when it runs backwards (winding kept).
  float3 ad = abs(d);
  uint kz = (ad.x >= ad.y && ad.x >= ad.z) ? 0u : (ad.y >= ad.z ? 1u : 2u);
  uint kx = kz == 2u ? 0u : kz + 1u, ky = kx == 2u ? 0u : kx + 1u;
  if (am_bvh_c(d, kz) < 0.0f) { uint w = kx; kx = ky; ky = w; }
  float dz = am_bvh_c(d, kz);
  float sx = am_bvh_c(d, kx) / dz, sy = am_bvh_c(d, ky) / dz, sz = 1.0f / dz;
  float az = am_bvh_c(A, kz), bz = am_bvh_c(B, kz), cz = am_bvh_c(C, kz);
  float ax = am_bvh_c(A, kx) - sx * az, ay = am_bvh_c(A, ky) - sy * az;
  float bx = am_bvh_c(B, kx) - sx * bz, by = am_bvh_c(B, ky) - sy * bz;
  float cx = am_bvh_c(C, kx) - sx * cz, cy = am_bvh_c(C, ky) - sy * cz;
  float u = cx * by - cy * bx, v = ax * cy - ay * cx, w = bx * ay - by * ax;
  float det = u + v + w;
  if (((u < 0.0f || v < 0.0f || w < 0.0f) && (u > 0.0f || v > 0.0f || w > 0.0f)) || det == 0.0f) return miss;
  float tn = (u * az + v * bz + w * cz) * sz;
  uint id = q3.w;
  if (((t.w >> 24) & 1u) != 0u) {
    // Mode 1: I and J weigh the vertices the triangle's byte names (0-2 of its own three).
    uint m = (id >> (8u * k)) & 0xFu;
    float3 wt = float3(u, v, w);
    return uint4(asuint(tn), asuint(det), asuint(am_bvh_c(wt, m & 3u)), asuint(am_bvh_c(wt, (m >> 2) & 3u)));
  }
  float dist = tn / det;
  return uint4(asuint(tn), asuint(det), id + k, (dist >= 0.0f && dist <= extent) ? 1u : 0u);
}
uint4 am_bvh(uint4 t, uint64_t ptr, float extent, float3 o, float3 d, float3 id) {
  uint kind = uint(ptr) & 7u;
  uint4 miss = kind >= 4u ? uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu) : uint4(0x7F800000u, 0x3F800000u, 0u, 0u);
  bool off = isnan(extent) || any(isnan(o)) || any(isinf(o)) || any(isnan(d)) || any(isnan(id));
  uint64_t index = ptr >> 3, size = am_u64(t.z, t.w & 0x3FFu);
  if (off || kind >= 6u || index > size) return miss;
  uint64_t node = (am_u64(t.x, t.y & 0xFFu) << 8) + (index << 6);
  if (kind >= 4u) return am_bvh_box(t, node, kind == 5u, extent, o, id);
  return am_bvh_triangle(t, node, kind, extent, o, d);
}
)";

// The buffer helpers in a program's form: today's adds the 32-bit fast path for typed loads
// (am_fmt_load; the generic decoder renamed am_fmt_load_any). TranslateInput::typed_loads_generic
// keeps the older text, so DXIL made from it stays valid (older_form_matches).
const char* kFast32Load = R"(
// Typed loads whose channels are all 32 bits wide (the 32, 32_32, 32_32_32 and 32_32_32_32
// formats; their types are uint, sint and float only) take the dwords as they are; the generic
// decoder, which computes every type for every channel and picks by select, runs for the others
// only. The format is the V#'s (wave-uniform in practice), so the branch does not diverge. Lab,
// CS 4e7580d5 (a parser loop of format-22 loads): 146 to 138 ms a call. Exact for every format.
uint4 am_fmt_load(uint64_t p, uint lim, uint info, uint w3) {
  uint n = (info >> 3) & 7u;
  bool plain = n != 0u && ((info >> 6) & 0xFFFFFFu) == (0x820820u & ((1u << (6u * n)) - 1u));
  [branch] if (plain) {
    uint4 q = am_load4(p & ~uint64_t(3));
    uint4 c = uint4(q.x, select(n >= 2u, q.y, 0u), select(n >= 3u, q.z, 0u), select(n >= 4u, q.w, am_fmt_one(info)));
    uint4 res = uint4(am_fmt_select(c, info, w3 & 7u), am_fmt_select(c, info, (w3 >> 3) & 7u),
                      am_fmt_select(c, info, (w3 >> 6) & 7u), am_fmt_select(c, info, (w3 >> 9) & 7u));
    return select(4u * n > lim, uint4(0u, 0u, 0u, 0u), res);
  }
  return am_fmt_load_any(p, lim, info, w3);
}
)";

std::string buffer_helpers(const TranslateInput& in) {
  std::string b = kBufferHelpers;
  if (in.typed_loads_generic) return b;
  const std::string head = "uint4 am_fmt_load(uint64_t p, uint lim, uint info, uint w3) {";
  const size_t at = b.find(head);
  const size_t end = at == std::string::npos ? at : b.find("\n}\n", at);
  if (end == std::string::npos) return b;
  b.insert(end + 3, kFast32Load);
  b.replace(at, head.size(), "uint4 am_fmt_load_any(uint64_t p, uint lim, uint info, uint w3) {");
  return b;
}

// Typed buffer loads, one output at a time (only programs with typed loads get these): the
// element's dwords in one load, then for each output the one channel its destination select
// names, converted by the format's type. No branches, no vector indexed by a value.
const char* kTypedHelpers = R"(
uint4 am_fmt_raw(uint64_t p, uint info) {
  uint eb = am_fmt_bytes(info);
  uint4 q = am_load4(p & ~uint64_t(3));
  return uint4(select(eb < 4u, q.x >> (uint(p & 3u) * 8u), q.x), select(eb >= 8u, q.y, 0u), select(eb >= 12u, q.z, 0u),
               select(eb >= 16u, q.w, 0u));
}
// Channel k of the element (its bits from bit o of raw), as the shader sees it.
uint am_fmt_ch(uint4 raw, uint info, uint k, uint o) {
  uint t = info & 7u, w = am_fmt_width(info, k);
  uint m = select(w >= 32u, 0xFFFFFFFFu, (1u << w) - 1u);
  uint dw = select(o < 32u, raw.x, select(o < 64u, raw.y, select(o < 96u, raw.z, raw.w)));
  uint x = (dw >> (o & 31u)) & m;
  int sx = int(x << (32u - w)) >> (32u - w);
  bool sgn = (t & 1u) != 0u;  // snorm, sscaled, sint
  float f = float(select(sgn, sx, int(x)));  // norm and scaled channels are under 32 bits
  float d = float(select(sgn, m >> 1, m));
  float n = select(f == d, 1.0f, f / d);  // the largest value is exactly 1 (fast division is not exact)
  uint fl = select(w == 32u, x, asuint(f16tof32(x << (15u - min(w, 15u)))));  // half, or the unsigned 11/10-bit floats
  uint r = select(t <= 1u, asuint(select(t == 1u, max(n, -1.0f), n)),
           select(t <= 3u, asuint(f), select(t == 4u, x, select(t == 5u, asuint(sx), fl))));
  return select(k >= ((info >> 3) & 7u), select(k == 3u, am_fmt_one(info), 0u), r);
}
// A V#'s parameters for typed loads, computed where the V# is written: base, stride, range,
// element bytes, and for each output (its destination select) where its channel's bits are and
// how they convert (cls: 0 a constant, 1 normalized, 2 scaled, 3 an unsigned small float or
// half, 4 the bits as they are, sign-extended for sint).
struct AmTOut { uint idx; uint sh; uint m; uint ssh; uint hs; uint cval; uint cls; float d; float lo; bool sgn; };
struct AmTyped { uint64_t base; uint stride; uint range; uint eb; uint win; AmTOut c0; AmTOut c1; AmTOut c2; AmTOut c3; };
AmTOut am_tout(uint info, uint sel) {
  AmTOut r;
  uint k = sel & 3u, t = info & 7u, w0 = am_fmt_width(info, 0u), w1 = am_fmt_width(info, 1u), w2 = am_fmt_width(info, 2u);
  uint o = select(k == 0u, 0u, select(k == 1u, w0, select(k == 2u, w0 + w1, w0 + w1 + w2)));
  uint w = am_fmt_width(info, k);
  bool absent = k >= ((info >> 3) & 7u);
  r.idx = o >> 5;
  r.sh = o & 31u;
  r.m = select(w >= 32u, 0xFFFFFFFFu, (1u << w) - 1u);
  r.ssh = 32u - w;
  r.hs = 15u - min(w, 15u);
  r.sgn = (t & 1u) != 0u;  // snorm, sscaled, sint
  r.d = float(select(t == 1u, r.m >> 1, r.m));
  r.lo = select(t == 1u, -1.0f, -3.4028235e38f);
  uint one = am_fmt_one(info);
  r.cval = select(sel < 4u, select(sel == 1u, one, 0u), select(k == 3u, one, 0u));
  r.cls = select(or(sel < 4u, absent), 0u, select(t <= 1u, 1u, select(t <= 3u, 2u, select(and(t == 6u, w < 32u), 3u, 4u))));
  return r;
}
AmTyped am_typed(uint4 rs) {
  AmTyped t;
  t.base = am_u64(rs.x, rs.y & 0xFFFFu);
  t.stride = (rs.y >> 16) & 0x3FFFu;
  // Raw buffers (stride 0) count bytes. Offsets in a buffer are 32 bits, as the console's are.
  t.range = uint(min(uint64_t(rs.z) * uint64_t(max(t.stride, 1u)), uint64_t(0xFFFFFFFFu)));
  t.win = am_twin(t.base);
  uint info = am_fmt_info((rs.w >> 12) & 0x7Fu);
  t.eb = am_fmt_bytes(info);
  t.c0 = am_tout(info, rs.w & 7u);
  t.c1 = am_tout(info, (rs.w >> 3) & 7u);
  t.c2 = am_tout(info, (rs.w >> 6) & 7u);
  t.c3 = am_tout(info, (rs.w >> 9) & 7u);
  return t;
}
// One output of the element at p: only the dword its channel is in is read.
uint am_tch(AmTyped t, AmTOut c, uint64_t p, uint lim) {
  uint dw = am_tload1(t.win, (p & ~uint64_t(3)) + c.idx * 4u) >> select(t.eb < 4u, uint(p & 3u) * 8u, 0u);
  uint x = (dw >> c.sh) & c.m;
  int v = select(c.sgn, int(x << c.ssh) >> c.ssh, int(x));
  float f = float(v);  // normalized and scaled channels are under 32 bits
  float n = max(select(f == c.d, 1.0f, f / c.d), c.lo);  // the largest value is exactly 1
  uint r = select(c.cls == 0u, c.cval, select(c.cls == 1u, asuint(n), select(c.cls == 2u, asuint(f),
           select(c.cls == 3u, asuint(f16tof32(x << c.hs)), asuint(v)))));
  return select(or(t.eb == 0u, t.eb > lim), 0u, r);
}
// One output: `sel` is the V#'s destination select for it (0, 1, or channel X..W as 4..7); out
// of the buffer (or no format) it reads 0.
uint am_fmt_out(uint4 raw, uint info, uint sel, uint lim) {
  uint k = sel & 3u, w0 = am_fmt_width(info, 0u), w1 = am_fmt_width(info, 1u), w2 = am_fmt_width(info, 2u);
  uint o = select(k == 0u, 0u, select(k == 1u, w0, select(k == 2u, w0 + w1, w0 + w1 + w2)));
  uint v = select(sel >= 4u, am_fmt_ch(raw, info, k, o), select(sel == 1u, am_fmt_one(info), 0u));
  uint eb = am_fmt_bytes(info);
  return select(or(eb == 0u, eb > lim), 0u, v);
}
)";

// The window a V#'s buffer lies in, found once where the V# is written: one buffer is one
// allocation, so every lane reads the same window and the view index is uniform (a per-lane
// index makes the driver loop over the lanes at every load). The page still comes from each
// lane's own address (pool pages need not be in a row).
const char* kTypedRuntime = R"(
uint am_twin(uint64_t base) { return am_win(am_entry(base)); }
uint am_tload1(uint win, uint64_t a) {
  RWByteAddressBuffer w = ResourceDescriptorHeap[win];
  return w.Load(am_at(am_entry(a), a));
}
)";
const char* kTypedTest = R"(
uint am_twin(uint64_t base) { return 0u; }
uint am_tload1(uint win, uint64_t a) { return am_memory.Load(am_offset(a)); }
)";

// The unified buffer formats (gfx10): bits 0-2 the type (unorm, snorm, uscaled, sscaled, uint,
// sint, float), 3-5 the channels, then six bits of width a channel, from bit 0 of the element up.
std::string format_table() {
  struct Group {
    uint32_t first;
    std::vector<uint32_t> widths;
    std::vector<uint32_t> types;
  };
  const std::vector<uint32_t> six = {0, 1, 2, 3, 4, 5}, seven = {0, 1, 2, 3, 4, 5, 6}, wide = {4, 5, 6};
  // The names give the channels from the top bit down: 10_11_11 is X 11 bits at bit 0.
  const Group groups[] = {{1, {8}, six},           {7, {16}, seven},           {14, {8, 8}, six},
                          {20, {32}, wide},        {23, {16, 16}, seven},      {30, {11, 11, 10}, seven},
                          {37, {10, 11, 11}, seven}, {44, {2, 10, 10, 10}, six}, {50, {10, 10, 10, 2}, six},
                          {56, {8, 8, 8, 8}, six}, {62, {32, 32}, wide},       {65, {16, 16, 16, 16}, seven},
                          {72, {32, 32, 32}, wide}, {75, {32, 32, 32, 32}, wide}};
  uint32_t v[78] = {};
  for (const Group& g : groups) {
    for (size_t k = 0; k < g.types.size(); ++k) {
      uint32_t x = g.types[k] | static_cast<uint32_t>(g.widths.size()) << 3;
      for (size_t j = 0; j < g.widths.size(); ++j) x |= g.widths[j] << (6 + 6 * j);
      v[g.first + k] = x;
    }
  }
  std::string out = "static const uint am_formats[78] = {";
  for (int i = 0; i < 78; ++i) out += (i ? ", " : "") + hex32(v[i]);
  return out + "};\n";
}

// A program that reads its own code as data (Ctx::code_data): `s_getpc_b64 sX; s_add_u32 sX,
// sX, k; ...` then a global or scalar load from sX (the console compiler appends constant
// tables, e.g. a tone curve's segment coefficients, after the instructions). On the console the
// program counter is the code's GPU address; ours is the offset in the code, tagged in its high
// dword with AM_CODE_HI (no title address has those bits), and every memory load of such a
// program reads the code's dwords (am_code, the whole program) where the address is tagged.
// Without this the colour-grading builder 90d680d5 read title memory near address 0 for its
// curve, and every texel of its 64x64x64 table came out the same grey. Not branches: selects
// (the window lookup of a tagged address reads the null view). The reference does the same in
// its own way (RAZDA4A-XEN stage38, victory-shader emit/lower.rs `code_dword`: the dwords from
// the table's first byte on as a constant array).
constexpr uint32_t kCodeHi = 0xC0DE0000u;

// The table is the code's dwords from `first` (where the instructions end) on: a few dozen dwords
// for the grading builder. The whole program as the table (3,248 dwords there), and every load
// of the program checking it, made AMD's compiler run out of memory on the changed programs.
// Only the program's global and scalar address loads read it (_c helpers); buffer loads never.
std::string code_table(std::span<const uint32_t> code, uint32_t first) {
  first = std::min<uint32_t>(first, static_cast<uint32_t>(code.size()));
  const size_t n = std::max<size_t>(code.size() - first, 1);
  std::string out = "#define AM_CODE_HI " + hex32(kCodeHi) + "\nstatic const uint am_code[" + num(static_cast<uint32_t>(n)) + "] = {";
  for (size_t i = 0; i < n; ++i) {
    if (i) out += i % 16 ? ", " : ",\n  ";
    out += hex32(first + i < code.size() ? code[first + i] : 0u);
  }
  out += "};\n";
  // An address below the table (into the instructions) reads its first dword.
  out += "uint am_codew(uint64_t a) { return am_code[uint(clamp(int(uint(a) >> 2) - " + num(first) + ", 0, " +
         num(static_cast<uint32_t>(n - 1)) + "))]; }\n";
  out += R"(bool am_incode(uint64_t a) { return uint(a >> 32) == AM_CODE_HI; }
uint am_load_c(uint64_t a) { uint x = am_load(a); return select(am_incode(a), am_codew(a), x); }
uint2 am_load2_c(uint64_t a) {
  uint2 x = am_load2(a); bool k = am_incode(a);
  return uint2(select(k, am_codew(a), x.x), select(k, am_codew(a + 4), x.y));
}
uint3 am_load3_c(uint64_t a) {
  uint3 x = am_load3(a); bool k = am_incode(a);
  return uint3(select(k, am_codew(a), x.x), select(k, am_codew(a + 4), x.y), select(k, am_codew(a + 8), x.z));
}
uint4 am_load4_c(uint64_t a) {
  uint4 x = am_load4(a); bool k = am_incode(a);
  return uint4(select(k, am_codew(a), x.x), select(k, am_codew(a + 4), x.y), select(k, am_codew(a + 8), x.z), select(k, am_codew(a + 12), x.w));
}
uint am_sload_c(uint64_t a) { uint x = am_sload(a); return select(am_incode(a), am_codew(a), x); }
uint2 am_sload2_c(uint64_t a) {
  uint2 x = am_sload2(a); bool k = am_incode(a);
  return uint2(select(k, am_codew(a), x.x), select(k, am_codew(a + 4), x.y));
}
uint4 am_sload4_c(uint64_t a) {
  uint4 x = am_sload4(a); bool k = am_incode(a);
  return uint4(select(k, am_codew(a), x.x), select(k, am_codew(a + 4), x.y), select(k, am_codew(a + 8), x.z), select(k, am_codew(a + 12), x.w));
}
)";
  return out;
}

// The program's marker: its first 24 bytes as hex (the cache's names, the runtime's markers).
std::string code_marker(std::span<const uint32_t> code) {
  std::string marker;
  for (size_t k = 0; k < 6 && k < code.size(); ++k) {
    for (int b = 0; b < 4; ++b) {
      char x[3];
      std::snprintf(x, sizeof x, "%02x", (code[k] >> (8 * b)) & 0xFFu);
      marker += x;
    }
  }
  return marker;
}

// Whether the program reads its own code as data: an s_getpc_b64 whose register no s_setpc_b64
// in the next four instructions jumps through (a far jump's, which the scan resolves), and whose
// address only vector instructions use after the `s_add_u32 / s_addc_u32` that make it (the
// grading builder: v_add_co_u32 into a global load's address).
// Not (yet) programs that use the address in scalar code too (scalar adds, scalar loads from it:
// they read 0 there, as before 2026-12-02 11:27). With their tables, compute 868f80d5 (a probe
// interpolation: an index read as int(constant at +0x4B0) into a 4-entry permutation table, then
// 2x2x2 corner offsets) hung the GPU at its ExecuteIndirect in 2 of ~8 runs (1131, 1602), in the
// rare frames its dispatch has groups (DRED: arguments 0 1 1 in others); reading 0 it ran in every
// run before. The filter 786280d5 (pixel offsets -2..2) also ran with 0. HANDOFF section 4.
bool reads_own_code(std::span<const uint32_t> code, const rd::ProgramScan& scan, bool wave64) {
  bool any = false;
  std::vector<std::pair<uint32_t, uint32_t>> written;
  for (size_t k = 0; k < scan.starts.size(); ++k) {
    rd::Instruction get;
    if (rd::decode(code, scan.starts[k], get) != rd::DecodeStatus::Ok || !get.info) continue;
    if (std::string_view(get.info->name) != "s_getpc_b64") continue;
    const uint32_t d = get.field(Field::SDST);
    bool jump = false;
    for (size_t j = k + 1; j < scan.starts.size() && j <= k + 4 && !jump; ++j) {
      rd::Instruction x;
      if (rd::decode(code, scan.starts[j], x) != rd::DecodeStatus::Ok || !x.info) break;
      jump = std::string_view(x.info->name) == "s_setpc_b64" && x.field(Field::SSRC0) == d;
    }
    if (jump) continue;
    any = true;
    // Scalar instructions after the add pair that read the pair (in code order, until the pair is
    // written again): a scalar use of the address.
    for (size_t j = k + 3; j < scan.starts.size(); ++j) {
      rd::Instruction x;
      if (rd::decode(code, scan.starts[j], x) != rd::DecodeStatus::Ok || !x.info) continue;
      const std::string_view n = x.info->name;
      bool reads = false;
      if (n.starts_with("s_load_") || n.starts_with("s_buffer_load_") || n.starts_with("s_store_")) {
        const uint32_t base = x.field(Field::SBASE) * 2;
        reads = base == d || base == d + 1;
      } else if (n.starts_with("s_")) {
        for (int i = 0; i < x.info->operand_count && !reads; ++i) {
          const rd::OperandInfo& op = x.info->operands[i];
          if (op.flags & rd::kOut) continue;
          if (op.field == rd::Field::SSRC0 || op.field == rd::Field::SSRC1) {
            const uint32_t r = x.field(op.field);
            reads = r == d || r == d + 1;
          }
        }
      }
      if (reads) return false;
      sgpr_writes(x, wave64, written);
      bool over = false;
      for (const auto& [first, count] : written) over = over || (first <= d + 1 && d < first + count);
      if (over) break;
    }
  }
  return any;
}

}  // namespace


// ---- control flow ----
//
// The program's blocks: their code (without the branch that ends them) and how they end.
struct CfgBlock {
  uint32_t start = 0;  // dword
  std::string code;
  enum End : uint8_t { Fall, Jump, Cond, Stop } end = Fall;
  std::string cond;    // Cond: the branch is taken when this holds
  // And the same decided for the wave, as the console does where the test is of a lane mask (a
  // zero test when it holds in every lane, a non-zero one in any): the dispatcher form takes it
  // in a program with a barrier (dispatch).
  std::string wave_cond;
  uint32_t target = 0; // Jump, Cond: the branch's target (dword)
  uint32_t next = 0;   // Fall, Cond: the dword after the block
};

// Re-indents a block's lines (emitted at six spaces) to `indent`.
std::string indented(const std::string& code, const std::string& indent) {
  std::string out;
  size_t at = 0;
  while (at < code.size()) {
    size_t end = code.find('\n', at);
    if (end == std::string::npos) end = code.size();
    std::string_view line(code.data() + at, end - at);
    if (line.substr(0, 6) == "      ") line.remove_prefix(6);
    out += indent;
    out += line;
    out += '\n';
    at = end + 1;
  }
  return out;
}

// Structured control flow from a reducible CFG, after Ramsey's "Beyond Relooper": a node's
// children in the dominator tree that are merge points (two or more forward edges in) follow
// it, each after a block that the branches to it leave; a loop header opens a loop that its
// back edges continue; any other forward branch inlines its target. In HLSL a block is
// `switch (0u) { default: }` (break leaves it; LLVM sees no loop) and a loop `for (;;)`; a
// branch past more than the innermost of them
// sets am_br to the target's depth and unwinds.
//
// Chains (only for programs the nested form would nest past DXC's 256 brackets): a node with
// many merge points does not open one block inside another per merge point. Its own region and
// each merge point's region are blocks one after another, at one level; a branch to merge point
// k sets am_go<n> = k and leaves its region, and the region of k runs `if (am_go<n> == k)`.
// Merge points come in reverse postorder, so a branch always goes to a later region.
class Structurer {
 public:
  explicit Structurer(const std::vector<CfgBlock>& blocks, bool chains = false) : b_(blocks), chains_(chains) {}

  // After run() failed on an irreducible edge: its blocks (indices), else -1.
  int bad_from() const { return bad_from_; }
  int bad_to() const { return bad_to_; }

  // False if the CFG is not reducible (or not what we expect); the caller then dispatches.
  bool run(std::string& out, bool& uses_br) {
    const int n = static_cast<int>(b_.size());
    std::unordered_map<uint32_t, int> index;
    for (int i = 0; i < n; ++i) index[b_[i].start] = i;
    succ_.assign(n, {});
    for (int i = 0; i < n; ++i) {
      const auto to = [&](uint32_t dword) {
        const auto it = index.find(dword);
        return it == index.end() ? -1 : it->second;
      };
      const CfgBlock& x = b_[i];
      if (x.end == CfgBlock::Fall) succ_[i] = {to(x.next)};
      else if (x.end == CfgBlock::Jump) succ_[i] = {to(x.target)};
      else if (x.end == CfgBlock::Cond) succ_[i] = {to(x.next), to(x.target)};
      for (int s : succ_[i]) {
        if (s < 0) return false;
      }
    }
    // Reverse postorder from the entry (iterative DFS).
    rpo_.assign(n, -1);
    std::vector<int> post, state(n, 0), it(n, 0), stack{0};
    state[0] = 1;
    while (!stack.empty()) {
      const int x = stack.back();
      if (it[x] < static_cast<int>(succ_[x].size())) {
        const int y = succ_[x][it[x]++];
        if (state[y] == 0) {
          state[y] = 1;
          stack.push_back(y);
        }
      } else {
        post.push_back(x);
        stack.pop_back();
      }
    }
    order_.assign(post.rbegin(), post.rend());
    for (size_t k = 0; k < order_.size(); ++k) rpo_[order_[k]] = static_cast<int>(k);
    // Dominators (Cooper, Harvey and Kennedy).
    std::vector<std::vector<int>> pred(n);
    for (int i = 0; i < n; ++i) {
      if (rpo_[i] < 0) continue;
      for (int s : succ_[i]) pred[s].push_back(i);
    }
    idom_.assign(n, -1);
    idom_[0] = 0;
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t k = 1; k < order_.size(); ++k) {
        const int x = order_[k];
        int d = -1;
        for (int p : pred[x]) {
          if (idom_[p] < 0) continue;
          if (d < 0) {
            d = p;
            continue;
          }
          int a = p, c = d;
          while (a != c) {
            while (rpo_[a] > rpo_[c]) a = idom_[a];
            while (rpo_[c] > rpo_[a]) c = idom_[c];
          }
          d = a;
        }
        if (d != idom_[x]) {
          idom_[x] = d;
          changed = true;
        }
      }
    }
    // Back edges must go to a dominator (reducible); forward edges count toward merges.
    header_.assign(n, false);
    merge_.assign(n, false);
    std::vector<int> forward_in(n, 0);
    for (int i = 0; i < n; ++i) {
      if (rpo_[i] < 0) continue;
      for (int s : succ_[i]) {
        if (rpo_[s] <= rpo_[i]) {
          if (!dominates(s, i)) {
            bad_from_ = i;  // an edge back into a loop it does not enter by its header
            bad_to_ = s;
            return false;
          }
          header_[s] = true;
        } else {
          ++forward_in[s];
        }
      }
    }
    children_.assign(n, {});
    for (size_t k = 1; k < order_.size(); ++k) {
      const int x = order_[k];
      merge_[x] = forward_in[x] >= 2;
      children_[idom_[x]].push_back(x);
    }
    ok_ = true;
    do_tree(0);
    if (!ok_) return false;
    out = std::move(out_);
    uses_br = uses_br_;
    return true;
  }

 private:
  enum class Kind : uint8_t { If, Loop, Block };
  struct Frame {
    Kind kind;
    int node;              // Loop: its header; Block: the node that follows it
    bool unwound = false;  // a branch passes out through it: check am_br after it
  };

  int bad_from_ = -1, bad_to_ = -1;
  bool dominates(int a, int b) const {
    for (int x = b;; x = idom_[x]) {
      if (x == a) return true;
      if (x == 0 || idom_[x] < 0) return false;
    }
  }
  std::string indent() const { return std::string(2 * (frames_.size() + 1), ' '); }
  void line(const std::string& text) { out_ += indent() + text + "\n"; }
  int depth_of(size_t f) const {  // 1-based depth among loops and blocks
    int d = 0;
    for (size_t k = 0; k <= f; ++k) d += frames_[k].kind != Kind::If;
    return d;
  }

  void do_tree(int x) {
    std::vector<int> ys;
    for (int c : children_[x]) {
      if (merge_[c]) ys.push_back(c);
    }
    std::sort(ys.begin(), ys.end(), [&](int a, int c) { return rpo_[a] > rpo_[c]; });
    if (header_[x]) {
      // A runaway guard: a loop that wrong data keeps going (a linked list with a cycle) ends
      // the program after AM_SPIN_LIMIT passes instead of hanging the GPU (a hang once took the
      // whole display down). (Leaving through one end instead, EXEC cleared and `break`, as the
      // reference does, was tried on c031/9299~c031: AMD's compiler crashed the same.)
      line("[loop] for (;;) { if (++am_spins > AM_SPIN_LIMIT) return;");
      frames_.push_back({Kind::Loop, x});
      node_within(x, ys, 0);
      line("break;");
      close_loop_like("}");
    } else {
      node_within(x, ys, 0);
    }
  }

  void node_within(int x, const std::vector<int>& ys, size_t i) {
    if (!ok_) return;
    if (chains_ && i == 0 && ys.size() >= kChainFrom) return chain(x, ys);
    if (i < ys.size()) {
      line("switch (0u) { default:");
      frames_.push_back({Kind::Block, ys[i]});
      node_within(x, ys, i + 1);
      line("break;");
      close_loop_like("}");
      do_tree(ys[i]);
      return;
    }
    const CfgBlock& blk = b_[x];
    out_ += indented(blk.code, indent());
    switch (blk.end) {
      case CfgBlock::Stop: break;
      case CfgBlock::Fall:
      case CfgBlock::Jump: do_branch(x, succ_[x][0]); break;
      case CfgBlock::Cond:
        if (succ_[x][0] == succ_[x][1]) {
          do_branch(x, succ_[x][0]);
          break;
        }
        line("if (" + blk.cond + ") {");
        frames_.push_back({Kind::If, -1});
        do_branch(x, succ_[x][1]);
        frames_.pop_back();
        line("} else {");
        frames_.push_back({Kind::If, -1});
        do_branch(x, succ_[x][0]);
        frames_.pop_back();
        line("}");
        break;
    }
  }

  void do_branch(int from, int to) {
    if (rpo_[to] <= rpo_[from]) return branch_to(Kind::Loop, to);
    if (merge_[to]) return branch_to(Kind::Block, to);
    if (idom_[to] != from) {
      ok_ = false;
      return;
    }
    do_tree(to);
  }

  // The chain form of node `x` with merge points `ys` (latest first, as node_within takes them).
  void chain(int x, const std::vector<int>& ys) {
    const int id = chains_made_++, marker = -2 - id;
    const std::string go = "am_go" + std::to_string(id);
    for (size_t k = 0; k < ys.size(); ++k) chain_of_[ys[ys.size() - 1 - k]] = {marker, static_cast<int>(k) + 1};
    line("uint " + go + " = 0u;");
    line("switch (0u) { default:");
    frames_.push_back({Kind::Block, marker});
    node_within(x, {}, 0);
    line("break;");
    close_loop_like("}");
    for (size_t k = 0; k < ys.size() && ok_; ++k) {
      const int y = ys[ys.size() - 1 - k];
      line("if (" + go + " == " + std::to_string(k + 1) + "u) {");
      frames_.push_back({Kind::If, -1});
      line("switch (0u) { default:");
      frames_.push_back({Kind::Block, marker});
      do_tree(y);
      line("break;");
      close_loop_like("}");
      frames_.pop_back();
      line("}");
    }
  }

  // A branch to the loop headed by `node` (continue) or out of the block that `node` follows.
  void branch_to(Kind kind, int node) {
    if (kind == Kind::Block) {
      if (const auto it = chain_of_.find(node); it != chain_of_.end()) {
        line("am_go" + std::to_string(-2 - it->second.first) + " = " + std::to_string(it->second.second) + "u;");
        node = it->second.first;
      }
    }
    int f = -1, inner = -1;
    for (int k = static_cast<int>(frames_.size()) - 1; k >= 0; --k) {
      if (frames_[k].kind != Kind::If && inner < 0) inner = k;
      if (frames_[k].kind == kind && frames_[k].node == node) {
        f = k;
        break;
      }
    }
    if (f < 0) {
      ok_ = false;
      return;
    }
    if (f == inner) {
      line(kind == Kind::Loop ? "continue;" : "break;");
      return;
    }
    for (size_t k = f + 1; k < frames_.size(); ++k) {
      if (frames_[k].kind != Kind::If) frames_[k].unwound = true;
    }
    uses_br_ = true;
    line("am_br = " + std::to_string(depth_of(f)) + "u; break;");
  }

  // Closes the innermost loop or block; after it, a branch unwinding through it either has
  // arrived (the construct now innermost is its target) or goes on outward.
  void close_loop_like(const char* closing) {
    const Frame f = frames_.back();
    frames_.pop_back();
    line(closing);
    if (!f.unwound) return;
    int inner = -1;
    for (int k = static_cast<int>(frames_.size()) - 1; k >= 0; --k) {
      if (frames_[k].kind != Kind::If) {
        inner = k;
        break;
      }
    }
    if (inner < 0) {
      ok_ = false;
      return;
    }
    line("if (am_br != 0u) {");
    line("  if (am_br == " + std::to_string(depth_of(inner)) + "u) { am_br = 0u; " +
         (frames_[inner].kind == Kind::Loop ? "continue; }" : "break; }"));
    line("  break;");
    line("}");
  }

  static constexpr size_t kChainFrom = 4;  // merge points of one node that make a chain
  const std::vector<CfgBlock>& b_;
  const bool chains_;
  int chains_made_ = 0;
  std::unordered_map<int, std::pair<int, int>> chain_of_;  // merge point -> (chain marker, its number)
  std::vector<std::vector<int>> succ_, children_;
  std::vector<int> rpo_, order_, idom_;
  std::vector<bool> header_, merge_;
  std::vector<Frame> frames_;
  std::string out_;
  bool ok_ = true, uses_br_ = false;
};

// Whether the blocks' control flow is reducible (DXIL requires it): every edge that goes back
// in a depth-first order from the first block goes to a block that dominates its source.
bool reducible(const std::vector<CfgBlock>& blocks) {
  const size_t n = blocks.size();
  if (n == 0) return true;
  std::unordered_map<uint32_t, uint32_t> at;
  for (size_t i = 0; i < n; ++i) at[blocks[i].start] = static_cast<uint32_t>(i);
  constexpr uint32_t kNo = ~0u;
  std::vector<std::vector<uint32_t>> succ(n), pred(n);
  for (size_t i = 0; i < n; ++i) {
    const CfgBlock& b = blocks[i];
    const auto add = [&](uint32_t dword) {
      const auto it = at.find(dword);
      if (it == at.end()) return;
      succ[i].push_back(it->second);
      pred[it->second].push_back(static_cast<uint32_t>(i));
    };
    if (b.end == CfgBlock::Fall) add(b.next);
    if (b.end == CfgBlock::Jump) add(b.target);
    if (b.end == CfgBlock::Cond) {
      add(b.target);
      add(b.next);
    }
  }
  // Reverse postorder (an explicit stack).
  std::vector<uint32_t> post, rpo_index(n, kNo);
  std::vector<uint8_t> state(n, 0);
  std::vector<std::pair<uint32_t, size_t>> stack{{0u, 0u}};
  state[0] = 1;
  while (!stack.empty()) {
    auto& [v, k] = stack.back();
    if (k < succ[v].size()) {
      const uint32_t w = succ[v][k++];
      if (!state[w]) {
        state[w] = 1;
        stack.emplace_back(w, 0);
      }
      continue;
    }
    post.push_back(v);
    stack.pop_back();
  }
  std::vector<uint32_t> order(post.rbegin(), post.rend());
  for (size_t i = 0; i < order.size(); ++i) rpo_index[order[i]] = static_cast<uint32_t>(i);
  // Dominators (Cooper, Harvey and Kennedy).
  std::vector<uint32_t> idom(n, kNo);
  idom[order[0]] = order[0];
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 1; i < order.size(); ++i) {
      const uint32_t b = order[i];
      uint32_t nd = kNo;
      for (const uint32_t p : pred[b]) {
        if (idom[p] == kNo) continue;
        if (nd == kNo) {
          nd = p;
          continue;
        }
        uint32_t x = p, y = nd;
        while (x != y) {
          while (rpo_index[x] > rpo_index[y]) x = idom[x];
          while (rpo_index[y] > rpo_index[x]) y = idom[y];
        }
        nd = x;
      }
      if (nd != idom[b]) {
        idom[b] = nd;
        changed = true;
      }
    }
  }
  const auto dominates = [&](uint32_t a, uint32_t b) {
    for (;;) {
      if (a == b) return true;
      if (b == idom[b] || idom[b] == kNo) return false;
      b = idom[b];
    }
  };
  for (const uint32_t u : order) {
    for (const uint32_t v : succ[u]) {
      if (rpo_index[v] <= rpo_index[u] && !dominates(v, u)) return false;
    }
  }
  return true;
}

// The fallback: one loop over a switch on the block's start.
// The goto form (TranslateInput::goto_form): the blocks in order, each a label, branches gotos.
std::string gotos(const std::vector<CfgBlock>& blocks) {
  std::string body;
  // Every cycle takes a branch backward in the code (forward ones only go up), so a backward
  // branch carries the structured form's runaway guard: a loop that wrong data keeps going ends
  // the program after AM_SPIN_LIMIT passes instead of hanging the GPU (a hang resets the display).
  const auto go = [](uint32_t from, uint32_t at) {
    if (at <= from) return "{ if (++am_spins > AM_SPIN_LIMIT) return; goto am_block_" + num(at) + "; }";
    return "goto am_block_" + num(at) + ";";
  };
  for (const CfgBlock& b : blocks) {
    body += "am_block_" + num(b.start) + ":\n" + b.code;
    switch (b.end) {
      case CfgBlock::Fall: body += "      " + go(b.start, b.next) + "\n"; break;
      case CfgBlock::Jump: body += "      " + go(b.start, b.target) + "\n"; break;
      case CfgBlock::Cond: body += "      if (" + b.cond + ") " + go(b.start, b.target) + "\n      " + go(b.start, b.next) + "\n"; break;
      case CfgBlock::Stop: break;
    }
  }
  return body;
}

// `barrier`: the program has s_barrier. Each thread runs its own pc here, and a branch on a lane
// mask taken per lane splits a wave: its threads then reach the barrier on different passes, the
// wave arrives there more than once and the group waits forever (compute 786280d5, a filter that
// fills an LDS tile in a loop of lane-mask tests, then a barrier: it hung the GPU at the world's
// first frame once the light passes fed it real data, runs 1202-1010 to 1111). The console
// branches on the wave (a loop goes on while any lane needs it; the others idle with EXEC off),
// so with a barrier the branches take the wave's test (CfgBlock::wave_cond) and the wave keeps
// together. Programs without one are unchanged.
std::string dispatch(const std::vector<CfgBlock>& blocks, bool barrier) {
  std::string body;
  for (const CfgBlock& b : blocks) {
    body += "    case " + num(b.start) + "u:\n" + b.code;
    switch (b.end) {
      case CfgBlock::Fall: body += "      pc = " + num(b.next) + "u; break;\n"; break;
      case CfgBlock::Jump: body += "      pc = " + num(b.target) + "u; break;\n"; break;
      case CfgBlock::Cond:
        body += "      if (" + (barrier && !b.wave_cond.empty() ? b.wave_cond : b.cond) + ") { pc = " + num(b.target) + "u; break; }\n";
        body += "      pc = " + num(b.next) + "u; break;\n";
        break;
      case CfgBlock::Stop: break;
    }
  }
  return body;
}

// After an instruction: the descriptor lookups whose SGPRs it may have written are dropped.
// Vector, memory and image instructions write none (VOPC and VOP2 carries: VCC, EXEC only);
// SOPC and SOPP write SCC at most; the rest are taken to write any.
void forget_written(Ctx& c, const rd::Instruction& insn) {
  const std::string_view name = insn.info->name;
  switch (insn.encoding) {
    case rd::Encoding::Vop1:
    case rd::Encoding::Vop2:
    case rd::Encoding::Vopc:
      if (name == "v_readfirstlane_b32") break;
      c.drop_descriptors(106, 107);
      c.drop_descriptors(126, 127);
      return;
    case rd::Encoding::Vop3:
      if ((insn.info->flags & rd::kSdst) || name.substr(0, 5) == "v_cmp" || name.substr(0, 10) == "v_readlane" ||
          name == "v_readfirstlane_b32") {
        break;
      }
      return;
    case rd::Encoding::Vop3p:
    case rd::Encoding::Mimg:
    case rd::Encoding::Mubuf:
    case rd::Encoding::Mtbuf:
    case rd::Encoding::Ds:
    case rd::Encoding::Sopc:
    case rd::Encoding::Sopp:
      return;
    default:
      if (insn.encoding == rd::Encoding::Flat || name.substr(0, 7) == "global_") return;
      break;
  }
  c.live_images.clear();
  c.live_samplers.clear();
}

// Lane helpers that read the register file (EXEC, VCC), for every stage.
// Lane helpers that read the register file (EXEC), for every stage. With lanes as threads
// (`lane`) EXEC is the lane's own bit; the functions make masks whole where a program uses them
// as numbers, and give a lane its bit of a number used as a mask.
std::string lane_macros(bool wave64, bool lane) {
  std::string h;
  if (lane) {
    h += "uint am_whole_lo(uint x) { return WaveActiveBallot(x != 0u).x; }\n";
    h += "uint am_whole_hi(uint x) { return WaveActiveBallot(x != 0u).y; }\n";
    h += "uint64_t am_whole64(uint x) { uint4 b = WaveActiveBallot(x != 0u); return am_u64(b.x, b.y); }\n";
    h += "uint am_first_on(bool on) { uint4 b = WaveActiveBallot(on); return select(b.x != 0u, firstbitlow(b.x), 32u + firstbitlow(b.y)); }\n";
    h += "uint64_t am_spread64(uint lo, uint hi) {\n  uint l = WaveGetLaneIndex(), x = 0u - ((select(l < 32u, lo, hi) >> (l & 31u)) & 1u);\n"
         "  return am_u64(x, x);\n}\n";
    h += "#define AM_ACT uint(s[126] != 0u)\n#define am_exec_zero() (s[126] == 0u)\n";
    h += "#define am_first_active() am_first_on(s[126] != 0u)\n";
    h += "#define am_lane_on(l) (WaveReadLaneAt(s[126], (l)) != 0u)\n";
  } else if (wave64) {
    h += "#define AM_ACT ((select(am_lane < 32u, s[126], s[127]) >> (am_lane & 31u)) & 1u)\n";
    h += "#define am_exec_zero() ((s[126] | s[127]) == 0u)\n";
    h += "#define am_first_active() select(s[126] != 0u, firstbitlow(s[126]), select(s[127] != 0u, 32u + firstbitlow(s[127]), 0u))\n";
    h += "#define am_lane_on(l) (((select((l) < 32u, s[126], s[127]) >> ((l) & 31u)) & 1u) != 0u)\n";
  } else {
    h += "#define AM_ACT ((s[126] >> am_lane) & 1u)\n";
    h += "#define am_exec_zero() (s[126] == 0u)\n";
    h += "#define am_first_active() select(s[126] != 0u, firstbitlow(s[126]), 0u)\n";
    h += "#define am_lane_on(l) (((s[126] >> ((l) & 31u)) & 1u) != 0u)\n";
  }
  if (wave64) {
    h += "#define am_lane_bit(lo, hi) (((select(am_lane < 32u, (lo), (hi)) >> (am_lane & 31u)) & 1u) != 0u)\n";
    h += "#define am_lanes_below_lo() select(am_lane >= 32u, 0xFFFFFFFFu, (1u << am_lane) - 1u)\n";
    h += "#define am_lanes_below_hi() select(am_lane < 32u, 0u, (1u << (am_lane - 32u)) - 1u)\n";
  } else {
    h += "#define am_lane_bit(lo, hi) ((((lo) >> am_lane) & 1u) != 0u)\n";
    h += "#define am_lanes_below_lo() ((1u << am_lane) - 1u)\n#define am_lanes_below_hi() 0u\n";
  }
  return h;
}

// EXEC when the program starts: every lane the host runs (its threads are the console's lanes);
// a pixel shader's helper lanes start off, as the console's do (s_wqm turns them on). A helper
// lane is told by its coverage (0 for helpers: SV_Coverage in AmIn), not by IsHelperLane:
// IsHelperLane next to WaveReadLaneAt crashed AMD's compiler (amdxc64) on whole pipelines
// (graphics 8789/7e86, mesh 6f86/9299 and c031/9299; bisected: the coverage form builds).
// With the wave's masks a pixel shader's wave operations include helper lanes
// ([WaveOpsIncludeHelperLanes]: the masks decide who takes part, as the console's EXEC does), so
// the start leaves them out by coverage too.
// `counted`: a dispatch counted in threads (TranslateInput::counted_in_threads): the lanes past
// the count (am_past) start off.
std::string initial_exec(bool wave64, bool lane, bool ps, bool counted = false) {
  if (lane) {
    const std::string x = ps ? "0u - uint(am_in.am_cov != 0u)" : counted ? "select(am_past, 0u, 0xFFFFFFFFu)" : "0xFFFFFFFFu";
    return "  s[126] = " + x + ";" + (wave64 ? " s[127] = s[126];" : "") + "\n";
  }
  return std::string("  { uint4 b = WaveActiveBallot(") + (ps ? "am_in.am_cov != 0u" : counted ? "!am_past" : "true") +
         "); s[126] = b.x; s[127] = " + (wave64 ? "b.y" : "0u") + "; }\n";
}

// ---- lanes as threads: what each SGPR holds, through the program ----

// The scalar bitwise instructions: on masks of the wave's width they work lane by lane.
bool bitwise_name(std::string_view n) {
  static constexpr std::string_view kPrefixes[] = {"s_and_", "s_or_",  "s_xor_",  "s_andn1_", "s_andn2_", "s_orn1_",     "s_orn2_", "s_nand_",
                                                   "s_nor_", "s_xnor_", "s_not_", "s_mov_b",  "s_cmov_b", "s_cselect_b", "s_wqm_"};
  for (const std::string_view p : kPrefixes) {
    if (n.starts_with(p)) return true;
  }
  return false;
}

// Operand types that can name an SGPR.
bool sgpr_operand(rd::OperandType t) {
  using T = rd::OperandType;
  switch (t) {
    case T::OPR_SREG: case T::OPR_SDST: case T::OPR_SDST_EXEC: case T::OPR_EXEC: case T::OPR_VCC: case T::OPR_SREG_NONULL:
    case T::OPR_SREG_M0_INL: case T::OPR_SRC: case T::OPR_SRC_NOLDS: case T::OPR_SSRC: case T::OPR_SSRC_NOLDS:
    case T::OPR_SSRC_LANESEL:
      return true;
    default:
      return false;
  }
}

// The SGPRs an instruction writes, as (first, count), from the decoder's operand tables.
void sgpr_writes(const rd::Instruction& insn, bool wave64, std::vector<std::pair<uint32_t, uint32_t>>& out) {
  out.clear();
  if (!insn.info) return;
  using E = rd::Encoding;
  using T = rd::OperandType;
  const E e = insn.encoding;
  const bool valu = e == E::Vop1 || e == E::Vop2 || e == E::Vopc || e == E::Vop3 || e == E::Vop3p || e == E::Vintrp;
  for (int i = 0; i < insn.info->operand_count; ++i) {
    const rd::OperandInfo& op = insn.info->operands[i];
    if (!(op.flags & rd::kOut) || !sgpr_operand(op.type)) continue;
    uint32_t reg;
    if (op.field == Field::Implicit) {
      if (op.type == T::OPR_VCC) reg = 106;
      else if (op.type == T::OPR_EXEC || op.type == T::OPR_SDST_EXEC) reg = 126;
      else continue;
    } else {
      reg = insn.field(op.field);
    }
    if (e == E::Vopc && insn.form == rd::Form::Sdwa && insn.field(Field::SD) && reg == 106) reg = insn.field(Field::SDST);
    if (reg >= 128 || reg == 125) continue;
    uint32_t count = std::max<uint32_t>(1, op.bits / 32);
    if (valu && op.bits == 64 && !wave64) count = 1;
    out.emplace_back(reg, std::min<uint32_t>(count, 128 - reg));
  }
}

struct MaskStep {
  bool mask_op = false;   // a scalar bitwise instruction on lane masks: the numbers it reads become lane bits
  bool conflict = false;  // a register read holding a mask on one path and a number on another
  // The conflict's registers when the reader takes them as a number (a scalar compare or sum,
  // half of a wave64 mask, an address or descriptor, a vector value operand); empty when it is
  // a mask reader (wave-width bitwise, a lane-mask operand) or a number written into EXEC.
  std::vector<uint32_t> number_regs;
};

// One instruction's effect on what the SGPRs hold (`k`: before, then after). Lane masks come
// from the vector instructions that write SGPRs (compares, carries; not readlane) and from
// bitwise instructions on masks; everything else an SGPR gets is a number. EXEC is a mask.
MaskStep mask_step(const rd::Instruction& insn, bool wave64, MaskKinds& k) {
  MaskStep st;
  const rd::InstructionInfo& info = *insn.info;
  const std::string_view name = info.name;
  using E = rd::Encoding;
  using T = rd::OperandType;
  const E e = insn.encoding;
  const bool valu = e == E::Vop1 || e == E::Vop2 || e == E::Vopc || e == E::Vop3 || e == E::Vop3p || e == E::Vintrp;
  const bool salu = e == E::Sop1 || e == E::Sop2 || e == E::Sopk || e == E::Sopc;
  const bool bitwise = salu && bitwise_name(name);
  const bool wave_width = (name.ends_with("_b64") ? 64u : 32u) == (wave64 ? 64u : 32u);
  struct Reg {
    uint32_t first, count;
    bool out;
    bool number;  // read as a number (see MaskStep::number_regs)
  };
  Reg regs[rd::kMaxOperands];
  int n = 0;
  uint8_t consts = 0;  // a constant other than zero and all ones read
  for (int i = 0; i < info.operand_count; ++i) {
    const rd::OperandInfo& op = info.operands[i];
    if (!sgpr_operand(op.type)) continue;
    const bool out = (op.flags & rd::kOut) != 0;
    uint32_t reg;
    if (op.field == Field::Implicit) {
      if (op.type == T::OPR_VCC) reg = 106;
      else if (op.type == T::OPR_EXEC || op.type == T::OPR_SDST_EXEC) reg = 126;
      else continue;
    } else {
      reg = insn.field(op.field);
      if (op.field == Field::SBASE) reg *= 2;
      else if (op.field == Field::SRSRC || op.field == Field::SSAMP) reg *= 4;
    }
    // SDWA compares with SD write SDST, not VCC.
    if (out && e == E::Vopc && insn.form == rd::Form::Sdwa && insn.field(Field::SD) && reg == 106) reg = insn.field(Field::SDST);
    if (!out && reg >= 128 && reg <= 255) {
      const uint32_t lit = insn.literal();
      const bool either = reg == 128 || reg == 193 || (reg == 255 && (lit == 0 || (op.bits != 64 && lit == 0xFFFFFFFFu)));
      if (!either) consts |= kNum;
      continue;
    }
    if (reg >= 128 || reg == 124 || reg == 125 || (reg > 107 && reg < 126)) continue;
    uint32_t count = std::max<uint32_t>(1, op.bits / 32);
    const bool lane_mask = valu && (op.type == T::OPR_VCC || op.type == T::OPR_EXEC || op.type == T::OPR_SDST_EXEC || op.type == T::OPR_SREG);
    if (lane_mask && op.bits == 64 && !wave64) count = 1;
    count = std::min<uint32_t>(count, 128 - reg);
    const bool number = (!valu && !salu) || (salu && (!bitwise || !wave_width)) || (valu && !lane_mask);
    if (n < rd::kMaxOperands) regs[n++] = {reg, count, out, number};
  }
  uint8_t in = 0;
  bool writes_exec = false;
  for (int i = 0; i < n; ++i) {
    const Reg& r = regs[i];
    uint8_t whole = 0;
    for (uint32_t d = r.first; d < r.first + r.count; ++d) {
      if (r.out) {
        writes_exec = writes_exec || d == 126 || d == 127;
      } else {
        whole |= k[d];
      }
    }
    if (whole == (kNum | kMask)) {  // a register, or a pair's two halves, disagree
      st.conflict = true;
      if (r.number) {
        for (uint32_t d = r.first; d < r.first + r.count; ++d) st.number_regs.push_back(d);
      } else {
        st.number_regs.clear();
        st.number_regs.push_back(UINT32_MAX);  // a mask reader too: not resolvable
      }
    }
    in |= whole;
  }
  if (salu) {
    if (bitwise && wave_width) st.mask_op = (in & kMask) != 0 || writes_exec || name.starts_with("s_wqm_");
    else if (writes_exec) {  // a number, or half of a wave64 mask, into EXEC
      st.conflict = true;
      st.number_regs.assign(1, UINT32_MAX);
    }
  }
  // A mask reader among the operands (marked above) makes the conflict unresolvable.
  if (std::find(st.number_regs.begin(), st.number_regs.end(), UINT32_MAX) != st.number_regs.end()) st.number_regs.assign(1, UINT32_MAX);
  uint8_t kind = kNum;
  if (valu) kind = name == "v_readlane_b32" || name == "v_readfirstlane_b32" ? kNum : kMask;
  else if (bitwise) kind = st.mask_op ? kMask : static_cast<uint8_t>((in & kNum) | ((in & kMask) ? kNum : 0) | consts);
  for (int i = 0; i < n; ++i) {
    if (!regs[i].out) continue;
    for (uint32_t d = regs[i].first; d < regs[i].first + regs[i].count; ++d) k[d] = d == 126 || d == 127 ? kMask : kind;
  }
  return st;
}

// What each SGPR holds where each block starts (by its first dword), with lanes as threads;
// false when the program reads a register holding a mask on one path and a number on another
// (it then keeps the wave's masks).
// The instruction that kept the last program from lanes as threads (mask_kinds), for tools.
thread_local std::string t_mask_conflict;

bool mask_kinds(std::span<const uint32_t> code, const rd::ProgramScan& scan, const std::set<uint32_t>& starts, bool wave64, bool vs,
                const MaskKinds& entry, std::unordered_map<uint32_t, MaskKinds>& at) {
  struct Block {
    size_t first, last;
    std::vector<uint32_t> succ;
  };
  std::vector<Block> blocks;
  std::unordered_map<uint32_t, size_t> index;
  for (size_t k = 0; k < scan.starts.size(); ++k) {
    if (blocks.empty() || starts.count(scan.starts[k])) {
      index[scan.starts[k]] = blocks.size();
      blocks.push_back({k, k, {}});
    }
    blocks.back().last = k;
  }
  rd::Instruction insn;
  for (Block& b : blocks) {
    // The block ends at its first branch or end (as the emitter's blocks do).
    for (size_t i = b.first; i <= b.last; ++i) {
      const uint32_t pc = scan.starts[i];
      if (rd::decode(code, pc, insn) != rd::DecodeStatus::Ok || !insn.info) return false;
      const uint32_t next = pc + insn.dwords;
      const std::string_view name = insn.info->name;
      const uint16_t flags = insn.info->flags;
      if (flags & rd::kTerminator) break;
      if (name == "s_swappc_b64" && vs) {
      } else if (name == "s_setpc_b64") {
        const int64_t t = rd::far_jump_target(scan, pc);
        if (t >= 0) b.succ.push_back(static_cast<uint32_t>(t));
        break;
      } else if (flags & rd::kBranch) {
        b.succ.push_back(static_cast<uint32_t>(static_cast<int64_t>(next) + static_cast<int16_t>(insn.field(Field::SIMM16))));
        if (name != "s_branch") b.succ.push_back(next);
        break;
      }
      if (i == b.last) b.succ.push_back(next);
    }
  }
  if (blocks.empty()) return true;
  // Registers taken as numbers where a block starts. The compiler's "flow" join (a flag VGPR set
  // on one edge, then `v_cmp_eq vF, -1` and a branch around the read) brings a register in as a
  // mask on the edge that skips its read and as a number on the edge that reads it: a join that
  // does not follow paths sees both. When the only reader there takes it as a number and the
  // block has not written it before, it is a number from the block's start (the masks form, the
  // fallback before, crashed AMD's compiler on 11 such pixel programs). In the lanes form a mask
  // there is each lane's 0 or all ones, which read as a mask number still gives each lane its
  // own bit, so mask readers on the other path keep working.
  std::vector<std::array<bool, 128>> number_at(blocks.size(), std::array<bool, 128>{});
  for (size_t round = 0;; ++round) {
    std::vector<MaskKinds> in(blocks.size(), MaskKinds{});
    std::vector<bool> seen(blocks.size(), false), queued(blocks.size(), false);
    in[0] = entry;
    seen[0] = queued[0] = true;
    std::vector<size_t> work{0};
    bool again = false;
    while (!work.empty() && !again) {
      const size_t b = work.back();
      work.pop_back();
      queued[b] = false;
      for (uint32_t r = 0; r < 128; ++r) {
        if (number_at[b][r]) in[b][r] = kNum;
      }
      MaskKinds k = in[b];
      std::array<bool, 128> written{};
      for (size_t i = blocks[b].first; i <= blocks[b].last && !again; ++i) {
        if (rd::decode(code, scan.starts[i], insn) != rd::DecodeStatus::Ok || !insn.info) return false;
        const MaskKinds before = k;
        const MaskStep st = mask_step(insn, wave64, k);
        if (st.conflict) {
          bool resolvable = !st.number_regs.empty() && st.number_regs[0] != UINT32_MAX;
          for (const uint32_t d : st.number_regs) resolvable = resolvable && d < 128 && !written[d] && !number_at[b][d];
          if (!resolvable) {
            char where[16];
            std::snprintf(where, sizeof where, "%x", scan.starts[i] * 4u);
            t_mask_conflict = std::string(insn.info->name) + " at byte 0x" + where;
            return false;
          }
          for (const uint32_t d : st.number_regs) number_at[b][d] = true;
          again = true;  // from the start with it
          break;
        }
        for (uint32_t r = 0; r < 128; ++r) written[r] = written[r] || k[r] != before[r];
      }
      if (again) break;
      for (const uint32_t pc : blocks[b].succ) {
        const auto it = index.find(pc);
        if (it == index.end()) continue;
        const size_t s = it->second;
        bool changed = !seen[s];
        seen[s] = true;
        for (size_t r = 0; r < k.size(); ++r) {
          const uint8_t x = number_at[s][r] ? kNum : static_cast<uint8_t>(in[s][r] | k[r]);
          changed = changed || x != in[s][r];
          in[s][r] = x;
        }
        if (changed && !queued[s]) {
          queued[s] = true;
          work.push_back(s);
        }
      }
    }
    if (again) continue;
    for (size_t b = 0; b < blocks.size(); ++b) at[scan.starts[blocks[b].first]] = in[b];
    return true;
  }
}

// Which SGPRs (and SCC, bit 128) may differ between lanes where each block starts, with lanes
// as threads: lane masks (and EXEC), what a mask operation computes (SCC included), what a
// vector instruction writes but readlane's, and what is computed from any of these. A mask
// a scalar instruction reads as a number is read whole (Ctx::src): the same in every lane.
// Without lanes as threads every SGPR is the wave's. Split mode restores the others with
// WaveReadLaneFirst: loaded from a thread's record, AMD's compiler would take every one, and
// every branch on one, as divergent.
using LaneBits = std::bitset<129>;
std::unordered_map<uint32_t, LaneBits> lane_varying(std::span<const uint32_t> code, const rd::ProgramScan& scan,
                                                    const std::vector<CfgBlock>& blocks, bool wave64, bool lane,
                                                    const std::unordered_map<uint32_t, MaskKinds>& kinds_at) {
  std::unordered_map<uint32_t, LaneBits> out;
  if (!lane) {
    for (const CfgBlock& b : blocks) out[b.start] = LaneBits{};
    return out;
  }
  using E = rd::Encoding;
  using T = rd::OperandType;
  std::unordered_map<uint32_t, size_t> index, first;  // a block's start: its index, its first instruction
  for (size_t b = 0; b < blocks.size(); ++b) index[blocks[b].start] = b;
  for (size_t k = 0; k < scan.starts.size(); ++k) {
    if (index.count(scan.starts[k])) first[scan.starts[k]] = k;
  }
  const auto step = [&](const rd::Instruction& insn, MaskKinds& k, LaneBits& var) {
    const MaskKinds before = k;
    const MaskStep st = mask_step(insn, wave64, k);
    const rd::InstructionInfo& info = *insn.info;
    const E e = insn.encoding;
    const bool valu = e == E::Vop1 || e == E::Vop2 || e == E::Vopc || e == E::Vop3 || e == E::Vop3p || e == E::Vintrp;
    const std::string_view name = info.name;
    bool v = st.mask_op || (valu && name != "v_readlane_b32" && name != "v_readfirstlane_b32");
    for (int i = 0; i < info.operand_count && !v; ++i) {
      const rd::OperandInfo& op = info.operands[i];
      if (op.flags & rd::kOut) continue;
      if (op.type == T::OPR_SSRC_SPECIAL_SCC) {
        v = var[128];
        continue;
      }
      if (!sgpr_operand(op.type)) continue;
      uint32_t reg;
      if (op.field == Field::Implicit) {
        if (op.type == T::OPR_VCC) reg = 106;
        else if (op.type == T::OPR_EXEC || op.type == T::OPR_SDST_EXEC) reg = 126;
        else continue;
      } else {
        reg = insn.field(op.field);
        if (op.field == Field::SBASE) reg *= 2;
        else if (op.field == Field::SRSRC || op.field == Field::SSAMP) reg *= 4;
      }
      if (reg >= 128) continue;
      const uint32_t count = std::min<uint32_t>(std::max<uint32_t>(1, op.bits / 32), 128 - reg);
      for (uint32_t d = reg; d < reg + count; ++d) {
        if (before[d] & kMask) continue;  // read whole
        v = v || var[d];
      }
    }
    std::vector<std::pair<uint32_t, uint32_t>> written;
    sgpr_writes(insn, wave64, written);
    for (const auto& [r, n] : written) {
      for (uint32_t d = r; d < r + n && d < 128; ++d) var[d] = v || d == 126 || d == 127 || (k[d] & kMask);
    }
    for (int i = 0; i < info.operand_count; ++i) {
      const rd::OperandInfo& op = info.operands[i];
      if (op.type == T::OPR_SSRC_SPECIAL_SCC && (op.flags & rd::kOut)) var[128] = v;
    }
  };
  std::vector<LaneBits> in(blocks.size());
  std::vector<bool> seen(blocks.size(), false), queued(blocks.size(), false);
  if (blocks.empty()) return out;
  {
    const auto it = kinds_at.find(blocks[0].start);
    if (it != kinds_at.end()) {
      for (uint32_t r = 0; r < 128; ++r) in[0][r] = (it->second[r] & kMask) != 0;
    }
    in[0][126] = true;
    if (wave64) in[0][127] = true;
  }
  seen[0] = queued[0] = true;
  std::vector<size_t> work{0};
  rd::Instruction insn;
  while (!work.empty()) {
    const size_t b = work.back();
    work.pop_back();
    queued[b] = false;
    LaneBits var = in[b];
    MaskKinds k{};
    if (const auto it = kinds_at.find(blocks[b].start); it != kinds_at.end()) k = it->second;
    const uint32_t end = b + 1 < blocks.size() ? blocks[b + 1].start : UINT32_MAX;
    for (size_t i = first[blocks[b].start]; i < scan.starts.size() && scan.starts[i] < end; ++i) {
      if (rd::decode(code, scan.starts[i], insn) != rd::DecodeStatus::Ok || !insn.info) break;
      step(insn, k, var);
    }
    const auto edge = [&](uint32_t to) {
      const auto it = index.find(to);
      if (it == index.end()) return;
      const size_t s = it->second;
      const LaneBits x = in[s] | var;
      if (seen[s] && x == in[s]) return;
      seen[s] = true;
      in[s] = x;
      if (!queued[s]) {
        queued[s] = true;
        work.push_back(s);
      }
    };
    const CfgBlock& blk = blocks[b];
    if (blk.end == CfgBlock::Fall || blk.end == CfgBlock::Cond) edge(blk.next);
    if (blk.end == CfgBlock::Jump || blk.end == CfgBlock::Cond) edge(blk.target);
  }
  for (size_t b = 0; b < blocks.size(); ++b) out[blocks[b].start] = in[b];
  return out;
}

// A vertex or pixel shader: its interface as HLSL structs, a body function holding the
// register file, and an entry that calls it. The host runs the lanes at its own wave size: the
// emulated EXEC covers the lanes the host wave has.
// A pixel shader's system-value VGPRs (SPI_PS_INPUT_ADDR, TranslateInput::ps_input_addr) that it
// reads before it writes them, in address order: (VGPR, input bit). The hardware gives one group
// of VGPRs per bit set, in order: bits 0-6 barycentrics (2, 2, 2, 3, 2, 2, 2 VGPRs), then one
// each: 7 line stipple, 8-11 position x y z w, 12 front face, 13 ancillary, 14 sample coverage,
// 15 fixed-point position (ref\VIctory-7900XTX-main crates\victory-shader\src\io.rs, PS_VGPRS).
// Without them a program that finds its pixel from v[pos x] and v[pos y] read texel (0, 0) for
// every pixel: the deferred light passes lit nothing but the sky (run 1201-2351, ring probe).
std::vector<std::pair<uint32_t, uint32_t>> ps_system_vgprs(const TranslateInput& in) {
  std::vector<std::pair<uint32_t, uint32_t>> wanted;  // (VGPR, bit) for bits 7-15
  if (in.stage != HwStage::Ps || in.ps_input_addr == 0) return wanted;
  static constexpr uint32_t kSize[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
  uint32_t vgpr = 0;
  for (uint32_t bit = 0; bit < 16; ++bit) {
    if (!((in.ps_input_addr >> bit) & 1)) continue;
    if (bit >= 7 && bit != 13) wanted.push_back({vgpr, bit});  // ancillary (sample id...) stays 0
    vgpr += kSize[bit];
  }
  if (wanted.empty()) return wanted;
  std::set<uint32_t> candidates, written, used;
  for (const auto& [r, bit] : wanted) candidates.insert(r);
  using T = rd::OperandType;
  const rd::ProgramScan scan = rd::scan_program(in.code);
  for (const uint32_t at : scan.starts) {
    rd::Instruction insn;
    if (rd::decode(in.code, at, insn) != rd::DecodeStatus::Ok || !insn.info) continue;
    std::vector<std::pair<uint32_t, uint32_t>> reads, writes;  // (first VGPR, count)
    for (int i = 0; i < insn.info->operand_count; ++i) {
      const rd::OperandInfo& op = insn.info->operands[i];
      if (op.field == Field::Implicit) continue;
      uint32_t r = insn.field(op.field);
      if (op.type == T::OPR_VGPR || op.type == T::OPR_VGPR_OR_LDS) {
        if (r >= 256) r -= 256;
      } else if (op.type == T::OPR_SRC || op.type == T::OPR_SRC_NOLDS || op.type == T::OPR_SRC_VGPR) {
        if (r < 256) continue;
        r -= 256;
      } else {
        continue;
      }
      const uint32_t n = std::max<uint32_t>(1, op.bits / 32);
      ((op.flags & rd::kOut) ? writes : reads).push_back({r, n});
    }
    for (const auto& [first, n] : reads) {
      for (uint32_t r = first; r < first + n; ++r) {
        if (candidates.count(r) && !written.count(r)) used.insert(r);
      }
    }
    for (const auto& [first, n] : writes) {
      for (uint32_t r = first; r < first + n; ++r) written.insert(r);
    }
  }
  std::erase_if(wanted, [&](const auto& w) { return !used.count(w.first); });
  return wanted;
}

Translation finish_graphics(const TranslateInput& in, const Ctx& c, Translation tr, const std::string& body, bool uses_br,
                            uint32_t nv, Binding binding) {
  const bool vs = in.stage == HwStage::Vs;
  if (c.uses_lds) {
    tr.failure = "LDS in a vertex or pixel shader";
    tr.unsupported[tr.failure] = 1;
    return tr;
  }
  // A pixel shader with the wave's masks: its wave operations include helper lanes (6.7's
  // [WaveOpsIncludeHelperLanes]). After s_wqm its masks hold them, as the console's EXEC does;
  // with host ballots that left them out, a waterfall loop never took a helper lane's bit off and
  // spun to its limit (the world's G-buffer programs: the GPU's timeout).
  const bool helpers_in_waves = !vs && !c.lane;
  tr.profile = vs ? "vs_6_6" : helpers_in_waves ? "ps_6_7" : "ps_6_6";
  std::string h;
  h += "// Translated by Project Americas' shader translator, version " + num(kTranslatorVersion) + ".\n";
  h += kHelpers;
  h += "#define AM_NULL_VIEW " + num(kNullMemoryView) + "u\n";
  h += binding_text(in, c.feedback, binding);
  if (c.code_data) h += code_table(in.code, c.code_first);
  h += format_table();
  h += buffer_helpers(in);
  if (c.uses_typed) h += std::string(binding == Binding::Runtime ? kTypedRuntime : kTypedTest) + kTypedHelpers;
  if (c.uses_bvh) h += kBvhHelpers;
  if (c.uses_images) {
    if (!vs) h += "#define AM_DX(x) ddx_fine(x)\n#define AM_DY(x) ddy_fine(x)\n";
    h += image_helpers(c.feedback, !c.slot_images.empty() || !c.slot_samplers.empty());
    if (c.uses_lod) h += kLodHelpers;
    h += kImageHelpers2;
    if (c.uses_atomic64) h += kAtomic64Helpers;
  }
  h += "\nstruct AmIn {\n";
  if (!vs) h += "  float4 am_pos : SV_Position;\n";
  // A pixel shader's inputs are float4s, but after packed mesh outputs at their widths
  // (link_to_mesh); read as float4s all the same (AM_IN, am_f4).
  const auto input_width = [&](size_t k) { return vs ? 4u : std::clamp<uint32_t>(in.inputs[k].components, 1, 4); };
  bool narrow_inputs = false;  // only then the text differs from a plain pixel shader's
  for (size_t k = 0; k < in.inputs.size(); ++k) narrow_inputs = narrow_inputs || input_width(k) < 4;
  for (size_t k = 0; k < in.inputs.size(); ++k) {
    const bool per_vertex = !vs && c.per_vertex_attrs.count(static_cast<uint32_t>(k));
    const uint32_t w = input_width(k);
    h += std::string("  ") + (per_vertex ? "nointerpolation " : "") + "float" + (w > 1 ? num(w) : std::string()) + " i" +
         num(static_cast<uint32_t>(k)) + " : " + in.inputs[k].semantic + num(in.inputs[k].semantic_index) + ";\n";
  }
  // Last, so the attributes keep their registers.
  if (!vs && !c.per_vertex_attrs.empty()) h += "  float3 am_bary_in : SV_Barycentrics;\n";
  if (!vs) h += "  uint am_cov : SV_Coverage;\n";  // initial_exec: helper lanes have none
  const std::vector<std::pair<uint32_t, uint32_t>> system_vgprs = ps_system_vgprs(in);
  const bool uses_front = std::any_of(system_vgprs.begin(), system_vgprs.end(), [](const auto& w) { return w.second == 12; });
  if (uses_front) h += "  bool am_front : SV_IsFrontFace;\n";
  h += "};\n";
  if (!vs && narrow_inputs) {
    // Narrow inputs as float4s (the rest 0).
    h += "float4 am_f4(float x) { return float4(x, 0.0f, 0.0f, 0.0f); }\nfloat4 am_f4(float2 x) { return float4(x, 0.0f, 0.0f); }\n"
         "float4 am_f4(float3 x) { return float4(x, 0.0f); }\nfloat4 am_f4(float4 x) { return x; }\n";
  }
  if (!vs) {
    // An attribute's value: interpolated by the host, or here from its three vertices.
    if (!c.per_vertex_attrs.empty()) h += "static float3 am_bary;\n";
    for (size_t k = 0; k < in.inputs.size(); ++k) {
      const std::string n = num(static_cast<uint32_t>(k));
      if (c.per_vertex_attrs.count(static_cast<uint32_t>(k))) {
        h += "static uint4 am_vtx" + n + "[3];\n";
        h += "#define AM_IN" + n + " (am_bary.x * asfloat(am_vtx" + n + "[0]) + am_bary.y * asfloat(am_vtx" + n +
             "[1]) + am_bary.z * asfloat(am_vtx" + n + "[2]))\n";
      } else {
        h += "#define AM_IN" + n + (input_width(k) < 4 ? " am_f4(am_in.i" + n + ")\n" : " am_in.i" + n + "\n");
      }
    }
  }
  h += "struct AmOut {\n";
  if (vs) h += "  float4 pos : SV_Position;\n";
  for (size_t k = 0; k < in.outputs.size(); ++k) {
    h += "  float4 o" + num(static_cast<uint32_t>(k)) + " : " + in.outputs[k].semantic + num(in.outputs[k].semantic_index) + ";\n";
  }
  if (!vs && c.depth_export) h += "  float am_depth : SV_Depth;\n";
  h += "};\n";
  h += lane_macros(c.wave64, c.lane);
  h += vs ? "#define AM_END() {}\n" : "#define AM_END() { if (AM_ACT == 0u) discard; }\n";
  h += vs ? "void am_body(AmIn am_in, uint am_vid, uint am_iid, inout AmOut am_o) {\n" : "void am_body(AmIn am_in, inout AmOut am_o) {\n";
  h += "  uint s[128];\n  uint v[" + num(nv) + "];\n" + (c.uses_movrel ? "  const uint am_nv = " + num(nv) + "u;\n" : std::string()) + " ";
  for (uint32_t i = 0; i < 128; ++i) h += " s[" + num(i) + "] = 0u;";
  h += "\n ";
  for (uint32_t j = 0; j < nv; ++j) h += " v[" + num(j) + "] = 0u;";
  h += "\n";
  h += "  uint am_null = 0u;\n  bool scc = false;\n  uint am_lane = WaveGetLaneIndex();\n";
  h += "  uint am_dpp = 0u;\n  bool am_dpp_on = true;\n";
  for (const uint32_t r : c.image_vars) h += "  AmImage am_im_" + num(r) + " = (AmImage)0;\n";
  for (const uint32_t r : c.sampler_vars) h += "  AmSampler am_sm_" + num(r) + " = (AmSampler)0;\n";
  for (const uint32_t g : c.slot_images) h += "  uint am_tsl" + num(g) + " = AM_NO_SLOT;\n";
  for (const uint32_t g : c.slot_samplers) h += "  uint am_ssl" + num(g) + " = AM_NO_SLOT;\n";
  for (uint32_t i = 0; i < std::min<uint32_t>(in.user_sgprs, binding == Binding::Runtime ? 20u : 32u); ++i) {
    h += "  s[" + num(i) + "] = am_user[" + num(i / 4) + "][" + num(i % 4) + "];\n";
  }
  if (vs) {
    h += "  v[0] = am_vid;\n  v[3] = am_iid;\n";
    for (size_t k = 0; k < in.inputs.size(); ++k) {
      for (uint32_t ch = 0; ch < std::min<uint32_t>(in.inputs[k].components, 4); ++ch) {
        const uint32_t r = in.inputs[k].vgpr + ch;
        if (r < nv) h += "  v[" + num(r) + "] = asuint(am_in.i" + num(static_cast<uint32_t>(k)) + "[" + num(ch) + "]);\n";
      }
    }
  }
  // The system values the program reads from its input VGPRs (ps_system_vgprs): position x y z w
  // as D3D gives SV_Position, front face 1.0 / 0, the coverage mask, the fixed-point position
  // (x in bits 0-15, y in 16-31).
  for (const auto& [r, bit] : system_vgprs) {
    if (r >= nv) continue;
    std::string x;
    if (bit >= 8 && bit <= 11) x = std::string("asuint(am_in.am_pos.") + "xyzw"[bit - 8] + ")";
    else if (bit == 12) x = "(am_in.am_front ? 0x3F800000u : 0u)";
    else if (bit == 14) x = "am_in.am_cov";
    else if (bit == 15) x = "((uint(am_in.am_pos.y) << 16) | (uint(am_in.am_pos.x) & 0xFFFFu))";
    else continue;  // line stipple: 0
    h += "  v[" + num(r) + "] = " + x + ";\n";
  }
  h += initial_exec(c.wave64, c.lane, !vs);
  for (const uint32_t r : c.typed_vs) {
    h += "  AmTyped am_tb" + num(r) + " = am_typed(" + vsharp(r) + ");\n";
  }
  const std::string merged = c.feedback ? guard_reports(merge_lane_guards(body)) : merge_lane_guards(body);
  h += "  uint am_spins = 0u;\n";
  if (c.feedback) h += "  uint am_spin_max = am_fb_start();\n";
  if (!c.slot_images.empty() || !c.slot_samplers.empty()) h += "  am_slots_start();\n";
  if (tr.structured) {
    if (uses_br) h += "  uint am_br = 0u;\n";
    h += merged;
    h += "}\n";
  } else {
    h += "  uint pc = 0u;\n  [loop] for (;;) {\n    if (++am_spins > AM_DISPATCH_LIMIT) return;\n    [forcecase] switch (pc) {\n";
    h += merged;
    h += "    default:\n      return;\n    }\n  }\n}\n";
  }
  if (vs) {
    h += "AmOut main(AmIn am_in, uint am_vid : SV_VertexID, uint am_iid : SV_InstanceID) {\n";
    h += "  AmOut o = (AmOut)0;\n  am_body(am_in, am_vid, am_iid, o);\n  return o;\n}\n";
  } else {
    std::string fetch;
    if (!c.per_vertex_attrs.empty()) fetch += "  am_bary = am_in.am_bary_in;\n";
    for (uint32_t k : c.per_vertex_attrs) {
      for (int vtx = 0; vtx < 3; ++vtx) {
        const std::string at_vertex = "GetAttributeAtVertex(am_in.i" + num(k) + ", " + std::to_string(vtx) + ")";
        fetch += "  am_vtx" + num(k) + "[" + std::to_string(vtx) + "] = asuint(" + (narrow_inputs ? "am_f4(" + at_vertex + ")" : at_vertex) +
                 ");\n";
      }
    }
    // A lane that exports no depth keeps the rasterized one.
    if (c.depth_export) fetch += "  o.am_depth = am_in.am_pos.z;\n";
    if (helpers_in_waves) h += "[WaveOpsIncludeHelperLanes]\n";
    h += "AmOut main(AmIn am_in) {\n  AmOut o = (AmOut)0;\n" + fetch + "  am_body(am_in, o);\n  return o;\n}\n";
  }
  tr.hlsl = std::move(h);
  tr.ok = true;
  return tr;
}

std::string mask_conflict() { return t_mask_conflict; }

std::string runtime_prelude() {
  std::string h = kHelpers;
  h += "#define AM_NULL_VIEW " + num(kNullMemoryView) + "u\n";  // as the translated programs define it
  h += kRuntimeBinding;
  h += format_table();
  h += kBufferHelpers;
  return h;
}

// Split mode (TranslateInput::split_parts): the goto form's blocks in parts of about equal size,
// runs of their reverse postorder cut where the fewest branches cross (so only loops' back
// branches go to an earlier part: 24ea's console layout scatters its blocks, and runs of the
// layout were entered at up to 580 blocks each), each part a compute program of its own,
// put together from the whole program's text
// (`h`, cut at the given points: the helpers, the entry's signature, the declarations, the
// prologue up to the V# parameters, the end macro). A thread's record in the scratch buffer:
// the block it runs next (kSplitDone: ended), SCC, the runaway count, s[128], v[nv]; after a
// group's records, a copy of its LDS. A part loads the record of a thread whose next block is
// one of its entries (others return at once), runs, and at a branch into another part (or the
// program's end) stores it again.
// Split mode: a block at least this many branches reach starts a part (split_program).
constexpr uint32_t kSplitJoinCut = 48;

// Split mode: the registers live where each block starts (bits 0-127 s, 128 on v), from the
// blocks' HLSL: a register's token not followed by " = " reads it (macros reading registers, as
// AM_ACT reads EXEC, from their #defines in `h`; one indexed by a value reads them all); a write
// at the block's top level, in a statement with no condition, kills it; a typed V#'s parameters
// (am_tb<R>) read s[R..R+3]. Out parameters only ever get the helpers' locals. An exit then
// stores only what its target can read.
using LiveBits = std::bitset<384>;
std::vector<LiveBits> live_at_starts(const std::vector<CfgBlock>& blocks, const std::string& h, uint32_t nv) {
  const auto ident = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
  LiveBits all_s, all_v;
  for (uint32_t r = 0; r < 128; ++r) all_s.set(r);
  for (uint32_t r = 0; r < nv && 128 + r < 384; ++r) all_v.set(128 + r);
  // A token at `at` ("s[N]" or "v[N]"): its bit (or all of its file, indexed by a value), and
  // where it ends; false if not a register.
  const auto token = [&](const std::string& t, size_t at, LiveBits& bits, bool& indexed, size_t& end) {
    const char r = t[at];
    if ((r != 's' && r != 'v') || at + 2 >= t.size() || t[at + 1] != '[' || (at > 0 && ident(t[at - 1]))) return false;
    size_t q = at + 2;
    uint32_t n = 0;
    bool digits = false;
    while (q < t.size() && std::isdigit(static_cast<unsigned char>(t[q]))) {
      n = n * 10 + static_cast<uint32_t>(t[q++] - '0');
      digits = true;
    }
    bits.reset();
    indexed = !digits || q >= t.size() || t[q] != ']';
    if (indexed) {
      bits = r == 's' ? all_s : all_v;
      end = at + 2;
    } else {
      if (r == 's' && n < 128) bits.set(n);
      if (r == 'v' && n < nv && 128 + n < 384) bits.set(128 + n);
      end = q + 1;
    }
    return true;
  };
  // Macros that read registers.
  std::unordered_map<std::string, LiveBits> macros;
  for (size_t at = h.find("#define "); at != std::string::npos; at = h.find("#define ", at + 1)) {
    const size_t name_at = at + 8;
    size_t name_end = name_at;
    while (name_end < h.size() && ident(h[name_end])) ++name_end;
    size_t line_end = h.find('\n', name_end);
    while (line_end != std::string::npos && line_end > 0 && h[line_end - 1] == '\\') line_end = h.find('\n', line_end + 1);
    if (line_end == std::string::npos) line_end = h.size();
    LiveBits reads, b;
    bool indexed;
    size_t end;
    for (size_t q = name_end; q < line_end; ++q) {
      if (token(h, q, b, indexed, end)) reads |= b;
    }
    if (reads.any()) macros[h.substr(name_at, name_end - name_at)] = reads;
  }
  const size_t nb = blocks.size();
  std::vector<LiveBits> uses(nb), kills(nb);
  for (size_t i = 0; i < nb; ++i) {
    const std::string& t = blocks[i].code;
    std::vector<bool> scope_cond{false};
    size_t stmt = 0;   // where the statement started
    LiveBits pending;  // its writes: they kill at its end (its right side reads first)
    const auto conditional_stmt = [&](size_t upto) {
      const std::string_view st(t.data() + stmt, upto - stmt);
      for (const char* k : {"if", "for", "while", "switch", "else", "case", "do"}) {
        for (size_t f = st.find(k); f != std::string_view::npos; f = st.find(k, f + 1)) {
          const size_t e = f + std::strlen(k);
          if ((f == 0 || !ident(st[f - 1])) && (e >= st.size() || !ident(st[e]))) return true;
        }
      }
      return st.find('?') != std::string_view::npos;
    };
    for (size_t at = 0; at < t.size(); ++at) {
      const char ch = t[at];
      if (ch == '{' || ch == '}' || ch == ';') {
        kills[i] |= pending;
        pending.reset();
        if (ch == '{') scope_cond.push_back(scope_cond.back() || conditional_stmt(at));
        if (ch == '}' && scope_cond.size() > 1) scope_cond.pop_back();
        stmt = at + 1;
        continue;
      }
      LiveBits b;
      bool indexed = false;
      size_t end = 0;
      if (token(t, at, b, indexed, end)) {
        size_t q = end;
        while (q < t.size() && t[q] == ' ') ++q;
        const bool write = !indexed && q + 1 < t.size() && t[q] == '=' && t[q + 1] != '=';
        if (!write) {
          uses[i] |= b & ~kills[i];
        } else if (!scope_cond.back() && !conditional_stmt(at)) {
          pending |= b;
        }
        at = end - 1;
        continue;
      }
      if (ident(ch) && (at == 0 || !ident(t[at - 1]))) {
        size_t e = at;
        while (e < t.size() && ident(t[e])) ++e;
        const std::string name = t.substr(at, e - at);
        if (const auto m = macros.find(name); m != macros.end()) uses[i] |= m->second & ~kills[i];
        // A typed V#'s parameters (am_tb<R>) are made again from s[R..R+3] where a part starts.
        if (name.size() > 5 && name.compare(0, 5, "am_tb") == 0 && std::isdigit(static_cast<unsigned char>(name[5]))) {
          const uint32_t r = static_cast<uint32_t>(std::strtoul(name.c_str() + 5, nullptr, 10));
          for (uint32_t q = r; q < r + 4 && q < 128; ++q) {
            if (!kills[i][q]) uses[i].set(q);
          }
        }
        at = e - 1;
      }
    }
    kills[i] |= pending;
  }
  std::unordered_map<uint32_t, size_t> index;
  for (size_t i = 0; i < nb; ++i) index[blocks[i].start] = i;
  std::vector<std::vector<size_t>> preds(nb);
  std::vector<std::vector<size_t>> succs(nb);
  for (size_t i = 0; i < nb; ++i) {
    const CfgBlock& b = blocks[i];
    const auto add = [&](uint32_t to) {
      if (const auto it = index.find(to); it != index.end()) {
        succs[i].push_back(it->second);
        preds[it->second].push_back(i);
      }
    };
    if (b.end == CfgBlock::Fall || b.end == CfgBlock::Cond) add(b.next);
    if (b.end == CfgBlock::Jump || b.end == CfgBlock::Cond) add(b.target);
  }
  std::vector<LiveBits> in(nb);
  std::vector<bool> queued(nb, true);
  std::vector<size_t> work;
  for (size_t i = nb; i-- > 0;) work.push_back(i);
  while (!work.empty()) {
    const size_t b = work.back();
    work.pop_back();
    queued[b] = false;
    LiveBits out;
    for (const size_t q : succs[b]) out |= in[q];
    const LiveBits x = uses[b] | (out & ~kills[b]);
    if (x == in[b]) continue;
    in[b] = x;
    for (const size_t q : preds[b]) {
      if (!queued[q]) {
        queued[q] = true;
        work.push_back(q);
      }
    }
  }
  return in;
}

void split_program(const TranslateInput& in, const Ctx& c, const std::vector<CfgBlock>& blocks, Translation& tr, const std::string& h,
                   uint32_t nv, uint32_t tpg, size_t at_head, size_t at_sig, size_t at_decls, size_t at_typed, size_t at_prologue,
                   size_t at_end_macro, const std::unordered_map<uint32_t, LaneBits>& varying) {
  const uint32_t k = std::min<uint32_t>(in.split_parts, static_cast<uint32_t>(blocks.size()));
  if (k < 2) return;
  // Reverse postorder from the first block (the fall-through first); blocks no branch reaches
  // after it, in their order.
  const size_t nb = blocks.size();
  std::unordered_map<uint32_t, size_t> index;
  for (size_t i = 0; i < nb; ++i) index[blocks[i].start] = i;
  const auto succ = [&](size_t i, std::vector<size_t>& out) {
    out.clear();
    const CfgBlock& b = blocks[i];
    const auto add = [&](uint32_t t) {
      if (const auto it = index.find(t); it != index.end()) out.push_back(it->second);
    };
    if (b.end == CfgBlock::Fall || b.end == CfgBlock::Cond) add(b.next);
    if (b.end == CfgBlock::Jump || b.end == CfgBlock::Cond) add(b.target);
  };
  std::vector<size_t> order;  // blocks in reverse postorder
  {
    std::vector<bool> seen(nb, false);
    std::vector<size_t> post;
    std::vector<std::pair<size_t, std::vector<size_t>>> stack;
    std::vector<size_t> ss;
    succ(0, ss);
    std::reverse(ss.begin(), ss.end());  // popped from the back: the fall-through first
    stack.emplace_back(0, ss);
    seen[0] = true;
    while (!stack.empty()) {
      auto& [b, rest] = stack.back();
      size_t next = nb;
      while (!rest.empty() && next == nb) {
        const size_t t = rest.back();
        rest.pop_back();
        if (!seen[t]) next = t;
      }
      if (next == nb) {
        post.push_back(b);
        stack.pop_back();
        continue;
      }
      seen[next] = true;
      succ(next, ss);
      std::reverse(ss.begin(), ss.end());
      stack.emplace_back(next, ss);
    }
    order.assign(post.rbegin(), post.rend());
    for (size_t i = 0; i < nb; ++i) {
      if (!seen[i]) order.push_back(i);
    }
  }
  std::vector<size_t> rank(nb);
  for (size_t r = 0; r < nb; ++r) rank[order[r]] = r;
  // At each cut (before order[c]): the blocks branches over it reach, from before (forward) and
  // from after (back), counted once each.
  std::vector<int64_t> width(nb + 1, 0);
  {
    std::vector<size_t> earliest(nb, nb), latest(nb, nb);
    std::vector<size_t> ss;
    for (size_t r = 0; r < nb; ++r) {
      succ(order[r], ss);
      for (const size_t t : ss) {
        const size_t q = rank[t];
        if (r < q) earliest[q] = std::min(earliest[q], r);
        else if (latest[q] == nb || latest[q] < r) latest[q] = r;
      }
    }
    std::vector<int64_t> d(nb + 2, 0);
    for (size_t q = 0; q < nb; ++q) {
      if (earliest[q] != nb) ++d[earliest[q] + 1], --d[q + 1];  // forward: cuts in (u, q]
      if (latest[q] != nb) ++d[q + 1], --d[latest[q] + 1];      // back: cuts in (q, u]
    }
    int64_t w = 0;
    for (size_t cpos = 0; cpos <= nb; ++cpos) width[cpos] = (w += d[cpos]);
  }
  size_t total = 0;
  std::vector<size_t> bytes_before(nb + 1, 0);  // bytes of code before each cut
  for (size_t r = 0; r < nb; ++r) bytes_before[r + 1] = (total += blocks[order[r]].code.size() + 1);
  // Cut j near j/k of the code: the narrowest cut within an eighth of a part's size of there (no
  // cut there, as in small programs: the nearest).
  std::vector<size_t> cuts{0};
  for (uint32_t j = 1; j < k && cuts.back() + 1 < nb; ++j) {
    const size_t goal = total * j / k, slack = total / (8 * k);
    size_t best = nb, nearest = nb;
    for (size_t cpos = cuts.back() + 1; cpos < nb; ++cpos) {
      const size_t off = bytes_before[cpos] > goal ? bytes_before[cpos] - goal : goal - bytes_before[cpos];
      if (nearest == nb || off < (bytes_before[nearest] > goal ? bytes_before[nearest] - goal : goal - bytes_before[nearest])) nearest = cpos;
      if (bytes_before[cpos] + slack < goal) continue;
      if (bytes_before[cpos] > goal + slack) break;
      if (best == nb || width[cpos] < width[best]) best = cpos;
    }
    cuts.push_back(best != nb ? best : nearest);
  }
  // A block hundreds of branches reach (24ea: an unrolled loop over the lanes' values whose
  // ~1,900 steps each branch to its end once no lane is left) starts a part: branches to it
  // leave their parts each by an exit of its own, and AMD's compiler gets no such join (a part
  // holding one took past 16 GB).
  {
    std::vector<uint32_t> preds(nb, 0);
    std::vector<size_t> ss;
    for (size_t i = 0; i < nb; ++i) {
      succ(i, ss);
      for (const size_t t : ss) ++preds[t];
    }
    for (size_t r = 1; r < nb; ++r) {
      if (preds[order[r]] >= kSplitJoinCut) cuts.push_back(r);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  }
  cuts.push_back(nb);
  if (cuts.size() < 3) return;  // one part
  std::vector<uint32_t> part(nb);
  std::unordered_map<uint32_t, uint32_t> part_at;  // a block's start: its part
  for (size_t j = 0; j + 1 < cuts.size(); ++j) {
    for (size_t r = cuts[j]; r < cuts[j + 1]; ++r) part[order[r]] = static_cast<uint32_t>(j);
  }
  for (size_t i = 0; i < nb; ++i) part_at[blocks[i].start] = part[i];
  const uint32_t parts = static_cast<uint32_t>(cuts.size() - 1);
  const std::vector<LiveBits> live = live_at_starts(blocks, h, nv);
  // Entries: blocks a branch from another part reaches, and the program's first block.
  std::vector<std::set<uint32_t>> entries(parts);
  entries[0].insert(blocks[0].start);
  for (size_t i = 0; i < blocks.size(); ++i) {
    const CfgBlock& b = blocks[i];
    const auto edge = [&](uint32_t t) {
      const auto it = part_at.find(t);
      if (it != part_at.end() && it->second != part[i]) entries[it->second].insert(t);
    };
    if (b.end == CfgBlock::Fall || b.end == CfgBlock::Cond) edge(b.next);
    if (b.end == CfgBlock::Jump || b.end == CfgBlock::Cond) edge(b.target);
  }
  const uint32_t rec = (12 + 512 + 4 * nv + 15) & ~15u;
  const bool lds = c.uses_lds || in.lds_bytes;
  const uint32_t lds_n = lds ? std::max<uint32_t>(in.lds_bytes / 4, 1) : 0;
  const uint32_t group = (tpg * rec + 4 * lds_n + 15) & ~15u;
  tr.split_record_bytes = rec;
  tr.split_group_bytes = group;

  const std::string head = h.substr(0, at_head), sig = h.substr(at_head, at_sig - at_head);
  const std::string decls = h.substr(at_sig, at_decls - at_sig), start = h.substr(at_decls, at_typed - at_decls);
  const std::string end_macro = h.substr(at_prologue, at_end_macro - at_prologue);
  std::string typed_decl, typed_init;
  for (const uint32_t r : c.typed_vs) {
    typed_decl += "  AmTyped am_tb" + num(r) + ";\n";
    typed_init += "  am_tb" + num(r) + " = am_typed(" + vsharp(r) + ");\n";
  }
  const std::string bind =
      "// Split mode: a thread's record between parts (u3); groups in x, groups in y, the round (b1).\n"
      "RWByteAddressBuffer am_split : register(u3);\n"
      "cbuffer am_split_cb : register(b1) { uint4 am_split_args; };\n";
  // Moving the registers: s in fours, v in fours and the rest.
  // (A store moves only the fours holding a register the part writes, when `sw`/`vw` say which.)
  const auto move = [&](bool store, const std::vector<bool>* sw = nullptr, const std::vector<bool>* vw = nullptr,
                        const LaneBits* uni = nullptr) {
    std::string out;
    const auto load = [&](uint32_t r, const char* lane) {
      const std::string t = std::string("t.") + lane;
      return uni && (*uni)[r] ? "WaveReadLaneFirst(" + t + ")" : t;
    };
    const auto any = [](const std::vector<bool>* w, uint32_t first, uint32_t n) {
      if (!w) return true;
      for (uint32_t q = first; q < first + n && q < w->size(); ++q) {
        if ((*w)[q]) return true;
      }
      return false;
    };
    for (uint32_t i = 0; i < 128; i += 4) {
      if (store && !any(sw, i, 4)) continue;
      const std::string at = "am_rec + " + num(12 + 4 * i) + "u";
      if (store) out += "  am_split.Store4(" + at + ", uint4(s[" + num(i) + "], s[" + num(i + 1) + "], s[" + num(i + 2) + "], s[" + num(i + 3) + "]));\n";
      else out += "  { uint4 t = am_split.Load4(" + at + "); s[" + num(i) + "] = " + load(i, "x") + "; s[" + num(i + 1) + "] = " + load(i + 1, "y") +
                  "; s[" + num(i + 2) + "] = " + load(i + 2, "z") + "; s[" + num(i + 3) + "] = " + load(i + 3, "w") + "; }\n";
    }
    static const char* const kSfx[] = {"", "", "2", "3", "4"};
    static const char* const kLane[] = {"x", "y", "z", "w"};
    for (uint32_t j = 0; j < nv; j += 4) {
      const uint32_t n = std::min<uint32_t>(4, nv - j);
      if (store && !any(vw, j, n)) continue;
      const std::string at = "am_rec + " + num(524 + 4 * j) + "u";
      if (store) {
        std::string val = n == 1 ? "v[" + num(j) + "]" : "uint" + num(n) + "(";
        for (uint32_t q = 0; n > 1 && q < n; ++q) val += (q ? ", " : "") + std::string("v[") + num(j + q) + "]";
        if (n > 1) val += ")";
        out += "  am_split.Store" + std::string(kSfx[n]) + "(" + at + ", " + val + ");\n";
      } else if (n == 1) {
        out += "  v[" + num(j) + "] = am_split.Load(" + at + ");\n";
      } else {
        out += "  { uint" + num(n) + " t = am_split.Load" + kSfx[n] + "(" + at + ");";
        for (uint32_t q = 0; q < n; ++q) out += " v[" + num(j + q) + "] = t." + kLane[q] + ";";
        out += " }\n";
      }
    }
    return out;
  };
  const auto lds_copy = [&](bool store) {
    std::string out;
    for (uint32_t q = 0; q * tpg < lds_n; ++q) {
      out += "  { uint i = am_flat + " + num(q * tpg) + "u; if (i < " + num(lds_n) + "u) " +
             (store ? "am_split.Store(am_ldsb + i * 4u, am_lds[i]);" : "am_lds[i] = am_split.Load(am_ldsb + i * 4u);") + " }\n";
    }
    return out;
  };
  // A thread that ends only marks its record; one that goes on in another part stores its state
  // at an exit of that branch's own (am_exit_<block>_<n>): an exit shared by the branches to a
  // block joins them all (up to 591 in a part of 24ea) with a phi a register, which took AMD's
  // compiler past 16 GB where private exits take 8.
  const std::string done = "{ am_split.Store(am_rec, " + hex32(Translation::kSplitDone) + "); return; }";
  const auto exit_code = [&](const std::string& label, uint32_t to, const std::vector<bool>* sw, const std::vector<bool>* vw, bool with_lds,
                             bool next_round) {
    std::string out = label + ":\n  am_split.Store3(am_rec, uint3(" + num(to) + "u, uint(scc), am_spins));\n" + move(true, sw, vw);
    // An earlier part runs this thread again in the next round: its flag.
    if (next_round) {
      out += "  if (am_split_args.z + 1u < " + num(Translation::kSplitMaxRounds) + "u) am_split.Store2((am_split_args.z + 1u) * 8u, uint2(1u, 0u));\n";
    }
    if (with_lds) out += "  GroupMemoryBarrierWithGroupSync();\n" + lds_copy(true);
    return out + "  return;\n";
  };
  // Parts whose code uses the LDS copy it in at entry and out at exits; the others leave the
  // group's copy in the scratch buffer as it is.
  std::vector<bool> part_lds(parts, false);
  for (size_t i = 0; i < blocks.size() && lds; ++i) {
    if (blocks[i].code.find("am_lds[") != std::string::npos) part_lds[part[i]] = true;
  }

  for (uint32_t p = 0; p < parts; ++p) {
    std::string e = std::string("  uint am_spins = 0u;\n") + (c.feedback ? "  uint am_spin_max = am_fb_start();\n" : "");
    e += "  uint am_g = am_gid.x + am_split_args.x * (am_gid.y + am_split_args.y * am_gid.z);\n";
    e += "  uint am_rec = " + num(Translation::kSplitFlagsBytes) + "u + am_g * " + num(group) + "u + am_flat * " + num(rec) + "u;\n";
    e += "  uint am_ldsb = " + num(Translation::kSplitFlagsBytes) + "u + am_g * " + num(group) + "u + " + num(tpg * rec) + "u;\n";
    e += "  uint am_next = 0u;\n";
    // Round 0 starts every thread in part 0, whose exits all go to later parts: no round flag is
    // set before the later parts run, so one thread clears them here.
    if (p == 0) {
      e += "  if (am_split_args.z == 0u) {\n    if (am_g == 0u && am_flat == 0u) {\n      for (uint am_r = 1u; am_r < " +
           num(Translation::kSplitMaxRounds) + "u; ++am_r) am_split.Store2(am_r * 8u, uint2(0u, 0u));\n    }\n" + start + typed_init +
           "    goto am_block_" + num(blocks[0].start) + ";\n  }\n";
    }
    if (part_lds[p]) e += lds_copy(false) + "  GroupMemoryBarrierWithGroupSync();\n";
    // Every lane of the wave runs the same blocks (the goto form's branches are the wave's), so
    // the next block and the runaway count are the wave's, and so is every register the program
    // holds alike in every lane where the part is entered (lane_varying): those alike at every
    // entry are restored as the wave's here, those alike at some entries in those entries' cases.
    LaneBits all;
    all.set();
    for (const uint32_t t : entries[p]) {
      const auto it = varying.find(t);
      all &= it != varying.end() ? ~it->second : LaneBits{};
    }
    e += "  am_next = WaveReadLaneFirst(am_split.Load(am_rec));\n  switch (am_next) {\n";
    for (const uint32_t t : entries[p]) e += "    case " + num(t) + "u:\n";
    e += "      break;\n    default:\n      return;\n  }\n";
    e += std::string("  { uint3 t = am_split.Load3(am_rec); scc = ") + (all[128] ? "WaveReadLaneFirst(t.y)" : "t.y") +
         " != 0u; am_spins = WaveReadLaneFirst(t.z); }\n" + move(false, nullptr, nullptr, &all) + typed_init;
    e += "  switch (am_next) {\n";
    for (const uint32_t t : entries[p]) {
      const auto it = varying.find(t);
      const LaneBits here = (it != varying.end() ? ~it->second : LaneBits{}) & ~all;
      std::string fix;
      for (uint32_t r = 0; r < 128; ++r) {
        if (here[r]) fix += " s[" + num(r) + "] = WaveReadLaneFirst(s[" + num(r) + "]);";
      }
      if (here[128]) fix += " scc = WaveReadLaneFirst(uint(scc)) != 0u;";
      e += "    case " + num(t) + "u:" + fix + " goto am_block_" + num(t) + ";\n";
    }
    e += "    default: return;\n  }\n";

    std::string body;
    // Each branch out of the part its own exit (am_exit_<block>_<n>): a shared one would join
    // every branch to that block with a phi a register, the join AMD's compiler cannot take.
    std::vector<std::pair<std::string, uint32_t>> exits;
    const auto go = [&](uint32_t from, uint32_t to) -> std::string {
      const auto it = part_at.find(to);
      const bool here = it != part_at.end() && it->second == p;
      // A branch back in reverse postorder (every loop has one) counts against the runaway limit.
      const auto ti = index.find(to);
      const bool back = ti != index.end() && rank[ti->second] <= rank[index.at(from)];
      const std::string guard = back ? "if (++am_spins > AM_SPIN_LIMIT) " + done + " " : std::string();
      if (here) return back ? "{ " + guard + "goto am_block_" + num(to) + "; }" : "goto am_block_" + num(to) + ";";
      exits.emplace_back("am_exit_" + num(to) + "_" + num(static_cast<uint32_t>(exits.size())), to);
      return "{ " + guard + "goto " + exits.back().first + "; }";
    };
    for (size_t r = cuts[p]; r < cuts[p + 1]; ++r) {
      const CfgBlock& b = blocks[order[r]];
      std::string code = b.code;
      for (size_t at = code.find("return;"); at != std::string::npos; at = code.find("return;", at + done.size())) code.replace(at, 7, done);
      body += "am_block_" + num(b.start) + ":\n" + code;
      switch (b.end) {
        case CfgBlock::Fall: body += "      " + go(b.start, b.next) + "\n"; break;
        case CfgBlock::Jump: body += "      " + go(b.start, b.target) + "\n"; break;
        case CfgBlock::Cond: body += "      if (" + b.cond + ") " + go(b.start, b.target) + "\n      " + go(b.start, b.next) + "\n"; break;
        case CfgBlock::Stop: break;
      }
    }
    // The registers this part writes (its code's `s[N] =` and `v[N] =`; a VGPR indexed by a value:
    // all). Part 0 starts the program, which sets them all.
    std::vector<bool> sw(128, p == 0), vw(nv, p == 0);
    if (p != 0) {
      if (body.find("v[min(") != std::string::npos) vw.assign(nv, true);
      for (size_t at = 0; at + 3 < body.size(); ++at) {
        const char r = body[at];
        if ((r != 's' && r != 'v') || body[at + 1] != '[') continue;
        if (at > 0 && (std::isalnum(static_cast<unsigned char>(body[at - 1])) || body[at - 1] == '_')) continue;
        size_t q = at + 2;
        uint32_t n = 0;
        bool digits = false;
        while (q < body.size() && std::isdigit(static_cast<unsigned char>(body[q]))) {
          n = n * 10 + static_cast<uint32_t>(body[q++] - '0');
          digits = true;
        }
        if (!digits || q + 3 >= body.size() || body[q] != ']' || body[q + 1] != ' ' || body[q + 2] != '=' || body[q + 3] == '=') continue;
        if (r == 's' && n < 128) sw[n] = true;
        if (r == 'v' && n < nv) vw[n] = true;
      }
    }
    // An exit stores what the part writes and its target can read (live_at_starts).
    std::string exit_blocks;
    for (const auto& [label, to] : exits) {
      std::vector<bool> ls = sw, lv = vw;
      if (const auto it = index.find(to); it != index.end()) {
        const LiveBits& l = live[it->second];
        for (uint32_t r = 0; r < 128; ++r) ls[r] = ls[r] && l[r];
        for (uint32_t r = 0; r < nv && 128 + r < 384; ++r) lv[r] = lv[r] && l[128 + r];
      }
      exit_blocks += exit_code(label, to, &ls, &lv, part_lds[p], part_at[to] < p);
    }
    tr.parts.push_back(head + bind + sig + decls + typed_decl + end_macro + e + merge_lane_guards(body) + exit_blocks + "}\n");
  }
}

uint32_t mesh_output_width(const std::vector<StageOutput>& outputs, size_t k) {
  if (k >= outputs.size() || 1 + outputs.size() <= kMeshFloat4Rows) return 4;
  return std::clamp<uint32_t>(outputs[k].components, 1, 4);
}

bool link_to_mesh(TranslateInput& ps, const std::vector<StageOutput>& mesh_outputs) {
  if (ps.stage != HwStage::Ps || ps.inputs.size() > mesh_outputs.size()) return false;
  ps.inputs.clear();
  for (size_t k = 0; k < mesh_outputs.size(); ++k) {
    ps.inputs.push_back({mesh_outputs[k].semantic, mesh_outputs[k].semantic_index, mesh_output_width(mesh_outputs, k), 0});
  }
  return true;
}

// ---- whole-wave sections: the lane-by-lane pass (WholeWave above) ----
namespace {

WaveOp wave_op_of(std::string_view n) {
  if (n == "v_add_nc_u32" || n == "v_add_u32") return kWaveAddU;
  if (n == "v_add_f32") return kWaveAddF;
  if (n == "v_min_u32") return kWaveMinU;
  if (n == "v_max_u32") return kWaveMaxU;
  if (n == "v_min_i32") return kWaveMinI;
  if (n == "v_max_i32") return kWaveMaxI;
  if (n == "v_min_f32") return kWaveMinF;
  if (n == "v_max_f32") return kWaveMaxF;
  if (n == "v_or_b32") return kWaveOr;
  if (n == "v_and_b32") return kWaveAnd;
  if (n == "v_xor_b32") return kWaveXor;
  return kWaveNone;
}
// Whether `k` leaves the other operand of `op` unchanged.
bool wave_identity(uint8_t op, uint32_t k) {
  switch (op) {
    case kWaveAddU: case kWaveOr: case kWaveXor: case kWaveMaxU: return k == 0;
    case kWaveAddF: return k == 0 || k == 0x80000000u;
    case kWaveMinU: case kWaveAnd: return k == 0xFFFFFFFFu;
    case kWaveMinI: return k == 0x7FFFFFFFu;
    case kWaveMaxI: return k == 0x80000000u;
    case kWaveMinF: return k == 0x7F800000u;
    case kWaveMaxF: return k == 0xFF800000u;
    default: return false;
  }
}
// Counting a lane twice changes the result.
bool wave_counts(uint8_t op) { return op == kWaveAddU || op == kWaveAddF || op == kWaveXor; }

// A console lane's value inside a section: unknown, a constant, or `op` over `lanes` of the
// capture's masked value (kWaveNone: one lane's).
struct WaveSym {
  uint8_t kind = 0;  // 0 unknown, 1 constant, 2 combined lanes
  uint8_t op = kWaveNone;
  int cap = -1;
  uint32_t k = 0;
  uint64_t lanes = 0;
};
WaveSym wave_combine(uint8_t op, const WaveSym& a, const WaveSym& b) {
  if (a.kind == 1 && wave_identity(op, a.k)) return b;
  if (b.kind == 1 && wave_identity(op, b.k)) return a;
  if (a.kind == 2 && b.kind == 2 && a.cap == b.cap && (a.op == kWaveNone || a.op == op) && (b.op == kWaveNone || b.op == op) &&
      !(wave_counts(op) && (a.lanes & b.lanes))) {
    WaveSym r = a;
    r.op = op;
    r.lanes = a.lanes | b.lanes;
    return r;
  }
  return {};
}
// An operand field's constant (inline or literal).
bool wave_constant(const rd::Instruction& i, uint32_t f, uint32_t& k) {
  static const uint32_t floats[] = {0x3F000000u, 0xBF000000u, 0x3F800000u, 0xBF800000u, 0x40000000u, 0xC0000000u, 0x40800000u, 0xC0800000u};
  if (f >= 128 && f <= 192) k = f - 128;
  else if (f >= 193 && f <= 208) k = 0u - (f - 192);
  else if (f >= 240 && f <= 247) k = floats[f - 240];
  else if (f == 255) k = i.literal();
  else return false;
  return true;
}
// A DPP read's source lane for lane `l`: false for a control not followed; `valid` false where
// the lane reads from outside its row, `written` false where the row and bank masks keep it.
bool wave_dpp_lane(const rd::Instruction& i, uint32_t l, uint32_t& j, bool& valid, bool& written) {
  valid = written = true;
  if (i.form == rd::Form::Dpp8) {
    const uint32_t sels = (i.words[1] >> 8) & 0xFFFFFF;
    j = (l & ~7u) | ((sels >> ((l & 7u) * 3u)) & 7u);
    return true;
  }
  const uint32_t ctrl = i.field(Field::DPP_CTRL), n = ctrl & 15, r = l & 15;
  if (ctrl < 0x100) j = (l & ~3u) | ((ctrl >> ((l & 3u) * 2u)) & 3u);
  else if (ctrl > 0x100 && ctrl <= 0x10F) j = l + n, valid = r + n < 16;
  else if (ctrl > 0x110 && ctrl <= 0x11F) j = l - n, valid = r >= n;
  else if (ctrl > 0x120 && ctrl <= 0x12F) j = (l & ~15u) | ((l - n) & 15u);
  else if (ctrl == 0x140) j = (l & ~15u) | (15u - r);
  else if (ctrl == 0x141) j = (l & ~7u) | (7u - (l & 7u));
  else if (ctrl >= 0x150 && ctrl <= 0x15F) j = (l & ~15u) | n;
  else if (ctrl >= 0x160 && ctrl <= 0x16F) j = (l & ~15u) | (r ^ n);
  else return false;
  written = ((i.field(Field::ROW_MASK) >> (l >> 4)) & 1u) && ((i.field(Field::BANK_MASK) >> ((l >> 2) & 3u)) & 1u);
  return true;
}

WholeWave whole_wave_reads(std::span<const uint32_t> code, const rd::ProgramScan& scan, const std::set<uint32_t>& starts, bool wave64) {
  WholeWave out;
  const uint32_t n = wave64 ? 64 : 32;
  struct Cap {
    uint32_t pc, src, mask, ident;
    bool alive;
  };
  std::vector<Cap> caps;
  std::map<uint32_t, std::vector<WaveSym>> v;  // VGPRs written in the section, by console lane
  bool inside = false;
  uint32_t saved = 0;
  const auto reset = [&] {
    v.clear();
    caps.clear();
    inside = false;
  };
  const auto sym = [&](uint32_t reg, uint32_t lane) -> WaveSym {
    const auto it = v.find(reg);
    return it == v.end() ? WaveSym{} : it->second[lane];
  };
  // An operand field (9 bits) at a lane: a VGPR's symbol or a constant.
  const auto operand = [&](const rd::Instruction& i, uint32_t f, uint32_t lane) -> WaveSym {
    if (f >= 256) return sym(f - 256, lane);
    WaveSym s;
    if (wave_constant(i, f, s.k)) s.kind = 1;
    return s;
  };
  const auto vgpr_written = [&](uint32_t d, uint32_t count) {
    for (uint32_t r = d; r < d + count; ++r) v.erase(r);
    for (Cap& c : caps) {
      if (c.src >= d && c.src < d + count) c.alive = false;
    }
  };
  std::vector<std::pair<uint32_t, uint32_t>> written;
  for (const uint32_t at : scan.starts) {
    if (starts.count(at)) reset();
    rd::Instruction i;
    if (rd::decode(code, at, i) != rd::DecodeStatus::Ok || !i.info) {
      reset();
      continue;
    }
    const std::string_view name = i.info->name;
    if (i.info->flags & (rd::kBranch | rd::kTerminator)) {
      reset();
      continue;
    }
    sgpr_writes(i, wave64, written);
    const auto writes_sgpr = [&](uint32_t r) {
      for (const auto& [first, count] : written) {
        if (r >= first && r < first + count) return true;
      }
      return false;
    };
    for (Cap& c : caps) {
      if (writes_sgpr(c.mask) || (wave64 && writes_sgpr(c.mask + 1))) c.alive = false;
    }
    if ((name == "s_or_saveexec_b32" || name == "s_or_saveexec_b64") && i.field(Field::SSRC0) == 193) {
      inside = true;
      saved = i.field(Field::SDST);
      continue;
    }
    if (inside && (name == "s_mov_b32" || name == "s_mov_b64") && i.field(Field::SDST) == 126 && i.field(Field::SSRC0) == saved) {
      inside = false;  // the lanes' values stay readable after it
      continue;
    }
    if (name == "v_readlane_b32") {
      uint32_t lane = 0;
      const uint32_t s0 = i.field(Field::SRC0);
      if (s0 >= 256 && wave_constant(i, i.field(Field::SRC1), lane)) {
        const WaveSym s = sym(s0 - 256, lane & (n - 1));
        if (s.kind == 2 && s.op != kWaveNone && caps[s.cap].alive && wave_identity(s.op, caps[s.cap].ident)) {
          out.reads[at] = {caps[s.cap].pc, caps[s.cap].src, caps[s.cap].ident, s.op, s.lanes};
          out.caps.insert(caps[s.cap].pc);
        }
      }
      continue;
    }
    if (name.substr(0, 2) != "v_") {
      if (name.substr(0, 2) != "s_") {  // memory, exports: whatever they write is unknown
        v.clear();
        for (Cap& c : caps) c.alive = false;
      }
      continue;
    }
    if (name.substr(0, 5) == "v_cmp" || name == "v_readfirstlane_b32") continue;  // they write SGPRs
    const uint32_t d = i.field(Field::VDST);
    const bool vop3 = i.encoding == rd::Encoding::Vop3;
    const bool modifiers = vop3 && (i.field(Field::ABS) || i.field(Field::NEG) || i.field(Field::OMOD) || i.field(Field::CLAMP) || i.field(Field::OP_SEL));
    std::vector<WaveSym> result;
    if (inside && !modifiers && i.form != rd::Form::Sdwa) {
      const WaveOp op = wave_op_of(name);
      if (name == "v_cndmask_b32" && vop3 && i.form == rd::Form::Plain && i.field(Field::SRC2) == saved && i.field(Field::SRC1) >= 256) {
        uint32_t ident = 0;
        if (wave_constant(i, i.field(Field::SRC0), ident)) {
          caps.push_back({at, i.field(Field::SRC1) - 256, saved, ident, true});
          result.resize(n);
          for (uint32_t l = 0; l < n; ++l) result[l] = {2, kWaveNone, static_cast<int>(caps.size() - 1), 0, uint64_t{1} << l};
        }
      } else if ((op != kWaveNone || name == "v_mov_b32") && (!vop3 || i.form == rd::Form::Plain)) {
        const bool mov = name == "v_mov_b32";
        const bool dpp = i.form == rd::Form::Dpp8 || i.form == rd::Form::Dpp16;
        const bool bound = i.form == rd::Form::Dpp16 && i.field(Field::BOUND_CTRL);
        result.resize(n);
        bool followed = true;
        for (uint32_t l = 0; l < n && followed; ++l) {
          WaveSym a;
          uint32_t j = l;
          bool valid = true, keep = false;
          if (dpp) {
            bool w = true;
            followed = wave_dpp_lane(i, l, j, valid, w);
            keep = !w || (!valid && !bound);
            a = valid ? sym(i.field(Field::VSRC0), j & (n - 1)) : WaveSym{1, kWaveNone, -1, 0, 0};
          } else {
            a = operand(i, i.field(Field::SRC0), l);
          }
          if (keep) {
            result[l] = sym(d, l);
            continue;
          }
          if (mov) {
            result[l] = a;
            continue;
          }
          const WaveSym b = vop3 ? operand(i, i.field(Field::SRC1), l) : sym(i.field(Field::VSRC1), l);
          result[l] = wave_combine(op, a, b);
        }
        if (!followed) result.clear();
      } else if ((name == "v_permlanex16_b32" || name == "v_permlane16_b32") && i.field(Field::SRC0) >= 256) {
        uint32_t s1 = 0, s2 = 0;
        if (wave_constant(i, i.field(Field::SRC1), s1) && wave_constant(i, i.field(Field::SRC2), s2)) {
          const bool cross = name == "v_permlanex16_b32";
          result.resize(n);
          for (uint32_t l = 0; l < n; ++l) {
            const uint32_t r = l & 15u, k = r < 8 ? (s1 >> (r * 4u)) & 15u : (s2 >> ((r - 8u) * 4u)) & 15u;
            const uint32_t j = (cross ? ((l & ~15u) ^ 16u) : (l & ~15u)) | k;
            result[l] = sym(i.field(Field::SRC0) - 256, j & (n - 1));
          }
        }
      }
    }
    // Any other VGPR write: unknown (64-bit and packed results may write the next ones too).
    vgpr_written(d, result.empty() ? 4 : 1);
    if (!result.empty()) v[d] = std::move(result);
  }
  return out;
}

// A whole-wave section's lane read as the HLSL wave operation (WholeWave above): over the
// running lanes, those the capture's mask leaves out (and those outside the lanes combined)
// giving the identity.
std::string whole_wave_line(Ctx& c, const WholeWaveRead& r, const std::string& mask) {
  c.touch_v(r.src);
  const uint64_t all = c.wave64 ? ~uint64_t{0} : 0xFFFFFFFFull;
  std::string cond = mask;
  if (r.lanes != all) {
    cond = "and(" + cond + ", am_lane_bit(" + hex32(static_cast<uint32_t>(r.lanes)) + ", " + hex32(static_cast<uint32_t>(r.lanes >> 32)) + "))";
  }
  const std::string x = "select(" + cond + ", v[" + num(r.src) + "], " + hex32(r.ident) + ")";
  std::string e;
  switch (r.op) {
    case kWaveAddU: e = "WaveActiveSum(" + x + ")"; break;
    case kWaveAddF: e = "asuint(WaveActiveSum(asfloat(" + x + ")))"; break;
    case kWaveMinU: e = "WaveActiveMin(" + x + ")"; break;
    case kWaveMaxU: e = "WaveActiveMax(" + x + ")"; break;
    case kWaveMinI: e = "asuint(WaveActiveMin(asint(" + x + ")))"; break;
    case kWaveMaxI: e = "asuint(WaveActiveMax(asint(" + x + ")))"; break;
    case kWaveMinF: e = "asuint(WaveActiveMin(asfloat(" + x + ")))"; break;
    case kWaveMaxF: e = "asuint(WaveActiveMax(asfloat(" + x + ")))"; break;
    case kWaveOr: e = "WaveActiveBitOr(" + x + ")"; break;
    case kWaveAnd: e = "WaveActiveBitAnd(" + x + ")"; break;
    default: e = "WaveActiveBitXor(" + x + ")"; break;
  }
  return c.sdst(c.f(Field::VDST)) + " = " + e + ";";
}

}  // namespace

Translation translate(const TranslateInput& in, Binding binding) {
  Translation tr;
  tr.wave_size = in.wave32 ? 32 : 64;
  const bool graphics = in.stage == HwStage::Vs || in.stage == HwStage::Ps;
  const bool mesh = in.stage == HwStage::Ms;
  if (in.stage != HwStage::Cs && !graphics && !mesh) {
    tr.failure = std::string("stage ") + hw_stage_name(in.stage) + " (compute, mesh, vertex and pixel only so far)";
    tr.unsupported[tr.failure] = 1;
    return tr;
  }

  const rd::ProgramScan scan = rd::scan_program(in.code);
  if (scan.errors) {
    tr.failure = "decoding: " + scan.first_error_reason;
    tr.unsupported[tr.failure] = 1;
    return tr;
  }
  // A vertex shader's s_swappc_b64 calls the console's vertex fetch, which returns: its
  // attributes are inputs here.
  if (scan.indirect && (scan.setpc || in.stage != HwStage::Vs)) {
    tr.failure = "indirect jumps (s_setpc_b64)";
    tr.unsupported[tr.failure] = 1;
    return tr;
  }

  // Block starts: the entry, branch targets, and whatever follows a branch or s_endpgm.
  std::set<uint32_t> starts{0};
  for (uint32_t t : scan.targets) starts.insert(t);
  for (size_t k = 0; k + 1 < scan.starts.size(); ++k) {
    rd::Instruction insn;
    rd::decode(in.code, scan.starts[k], insn);
    if (insn.info->flags & (rd::kBranch | rd::kTerminator)) starts.insert(scan.starts[k + 1]);
  }
  Ctx c;
  c.input = &in;
  c.code_data = reads_own_code(in.code, scan, !in.wave32);
  for (const uint32_t at : scan.starts) {
    rd::Instruction insn;
    if (rd::decode(in.code, at, insn) == rd::DecodeStatus::Ok) c.code_first = std::max<uint32_t>(c.code_first, at + insn.dwords);
  }
  if (mesh) {
    // The output components the program's exports write (Ctx::mesh_written).
    c.mesh_written.assign(in.outputs.size(), 0);
    for (const uint32_t at : scan.starts) {
      rd::Instruction insn;
      if (rd::decode(in.code, at, insn) != rd::DecodeStatus::Ok || !insn.info || std::string_view(insn.info->name) != "exp") continue;
      const uint32_t tgt = insn.field(Field::TGT), en = insn.field(Field::EN), compr = insn.field(Field::COMPR);
      if (tgt < 32 || tgt - 32 >= in.outputs.size()) continue;
      c.mesh_written[tgt - 32] |= static_cast<uint8_t>((en & 0xF) | (compr ? 0x3 : 0));
    }
  }
  c.wave64 = !in.wave32;
  // A compute program's host wave is the console's ([WaveSize]); a graphics or mesh program's is
  // the host's choice, which for a wave64 program is part of one console wave (but for a wave32
  // one may hold two, whose scalars differ).
  c.feedback = !in.feedback_plain && binding == Binding::Runtime;
  // Lanes as threads, unless a register holds a mask on one path and a number on another. The
  // SGPRs the program starts with: user data (and a compute shader's group ids) are numbers,
  // EXEC a mask, the rest zero (either).
  MaskKinds kinds{};
  std::unordered_map<uint32_t, MaskKinds> kinds_at;
  {
    uint32_t init;
    if (mesh) {
      init = 8 + std::min<uint32_t>(in.ms_user_sgprs, binding == Binding::Runtime ? 20u : 32u);
    } else if (graphics) {
      init = std::min<uint32_t>(in.user_sgprs, binding == Binding::Runtime ? 20u : 32u);
    } else {
      init = (in.cs_rsrc2 >> 1) & 31;
      for (int k = 0; k < 3; ++k) init += (in.cs_rsrc2 >> (7 + k)) & 1;
      init += (in.cs_rsrc2 >> 10) & 1;
    }
    for (uint32_t i = 0; i < std::min<uint32_t>(init, 106); ++i) kinds[i] = kNum;
    kinds[124] = kNum;
    kinds[126] = kMask;
    if (c.wave64) kinds[127] = kMask;
    t_mask_conflict.clear();
    c.lane = mask_kinds(in.code, scan, starts, c.wave64, in.stage == HwStage::Vs, kinds, kinds_at);
  }
  tr.lanes = c.lane;
  // Whole-wave sections' lane reads (WholeWave): with lanes as threads only (otherwise every
  // host lane runs and the steps work as written).
  if (c.lane && !in.whole_wave_plain) c.wwm = whole_wave_reads(in.code, scan, starts, c.wave64);
  // A V# typed loads read gets its parameters where it is written only when that is less work
  // than at its loads: written no more often than it is loaded (3db4: s12 written 7 times,
  // loaded 3,280). A program that reuses the V#'s registers for other values writes them far
  // more often (24ea: s12 written 13,982 times, loaded 1,888; s16 4,199 times, loaded once),
  // and its loads decode the V# themselves (buffer_address and am_fmt_out).
  {
    std::map<uint32_t, uint32_t> loads, writes;
    std::vector<std::pair<uint32_t, uint32_t>> written;
    for (const uint32_t at : scan.starts) {
      rd::Instruction insn;
      rd::decode(in.code, at, insn);
      const std::string_view n = insn.info ? insn.info->name : "";
      if (n.starts_with("buffer_load_format_") && !n.starts_with("buffer_load_format_d16")) ++loads[insn.field(Field::SRSRC) * 4];
    }
    for (const uint32_t at : scan.starts) {
      rd::Instruction insn;
      rd::decode(in.code, at, insn);
      if (!insn.info) continue;
      written.clear();
      sgpr_writes(insn, c.wave64, written);
      for (const auto& [first, count] : written) {
        for (const auto& [r, n] : loads) {
          if (r < first + count && first < r + 4) ++writes[r];
        }
      }
    }
    for (const auto& [r, n] : loads) {
      if (writes[r] <= n) c.typed_vs.insert(r);
    }
  }
  // The slot form: descriptors looked up by their place in the title's heap (find_slot_groups).
  if (in.slot_map && c.feedback && in.split_parts < 2) find_slot_groups(in, scan, c);
  const auto typed_params = [&](uint32_t first, uint32_t count) {
    std::string out;
    for (const uint32_t r : c.typed_vs) {
      if (r < first + count && first < r + 4) {
        out += "      am_tb" + num(r) + " = am_typed(" + vsharp(r) + ");\n";
      }
    }
    return out;
  };
  std::vector<CfgBlock> blocks;
  const auto& ops = table();
  // What SCC holds for a branch (goto form): a number (an ordinary scalar compare: the same in
  // every lane) or a lane's bit (a mask operation's); unknown when set in another block.
  enum class SccKind : uint8_t { Unknown, Mask, Num } scc_kind = SccKind::Unknown;
  c.in_prefix = c.lane && in.stage == HwStage::Ps && !in.entry_wqm_quad_reads;
  c.entry_mask.reset();
  c.entry_mask[126] = true;
  c.entry_mask[127] = c.wave64;
  // The live mask (Ctx::live_masks): registers the straight-line start copies EXEC into and every
  // later write only clears bits of (`r = r & x`, `r = r & ~x`: the console compiler's discard).
  c.live_masks.reset();
  if (c.in_prefix) {
    const std::string mov = c.wave64 ? "s_mov_b64" : "s_mov_b32", and_ = c.wave64 ? "s_and_b64" : "s_and_b32",
                      andn2 = c.wave64 ? "s_andn2_b64" : "s_andn2_b32";
    const uint32_t width = c.wave64 ? 2 : 1;
    std::bitset<128> exec_copy;
    exec_copy[126] = true;
    exec_copy[127] = c.wave64;
    std::vector<std::pair<uint32_t, uint32_t>> written;
    for (size_t k = 0; k < scan.starts.size(); ++k) {  // the copies, in the straight-line start
      const uint32_t at = scan.starts[k];
      if (k != 0 && starts.count(at)) break;
      rd::Instruction insn;
      if (rd::decode(in.code, at, insn) != rd::DecodeStatus::Ok || !insn.info) break;
      const std::string_view n = insn.info->name;
      if ((insn.info->flags & (rd::kBranch | rd::kTerminator)) || n == "s_setpc_b64") break;
      sgpr_writes(insn, c.wave64, written);
      const uint32_t s0 = n == mov ? insn.field(Field::SSRC0) : 128;
      const bool copy = s0 < 127 && exec_copy[s0] && (width == 1 || exec_copy[s0 + 1]);
      for (const auto& [first, count] : written) {
        for (uint32_t r = first; r < first + count && r < 128; ++r) exec_copy[r] = copy;
      }
      if (copy) {
        const uint32_t d = insn.field(Field::SDST);
        for (uint32_t r = d; r < d + width && r < 106; ++r) c.live_masks[r] = true;
      }
    }
    for (const uint32_t at : scan.starts) {  // every write to them anywhere: only clearing bits
      if (c.live_masks.none()) break;
      rd::Instruction insn;
      if (rd::decode(in.code, at, insn) != rd::DecodeStatus::Ok || !insn.info) continue;
      sgpr_writes(insn, c.wave64, written);
      const std::string_view n = insn.info->name;
      for (const auto& [first, count] : written) {
        for (uint32_t r = first; r < first + count && r < 128; ++r) {
          if (!c.live_masks[r]) continue;
          const uint32_t base = r - (c.wave64 ? (r & 1) : 0);
          const bool copy_of_exec = n == mov && insn.field(Field::SDST) == base && insn.field(Field::SSRC0) == 126;
          const bool clears = (n == and_ || n == andn2) && insn.field(Field::SDST) == base && insn.field(Field::SSRC0) == base;
          if (copy_of_exec || clears) continue;
          c.live_masks[base] = false;
          if (c.wave64) c.live_masks[base + 1] = false;
        }
      }
    }
  }
  for (size_t k = 0; k < scan.starts.size(); ++k) {
    const uint32_t at = scan.starts[k];
    rd::Instruction insn;
    rd::decode(in.code, at, insn);
    const uint32_t next = at + insn.dwords;
    if (k != 0 && starts.count(at)) c.in_prefix = false;  // a block other paths reach
    if (starts.count(at) || blocks.empty()) {
      if (!blocks.empty() && blocks.back().end == CfgBlock::Fall) blocks.back().next = at;
      blocks.emplace_back();
      blocks.back().start = at;
      scc_kind = SccKind::Unknown;
      c.live_images.clear();
      c.live_samplers.clear();
      if (c.lane) {
        const auto it = kinds_at.find(at);
        if (it != kinds_at.end()) kinds = it->second;
      }
    }
    CfgBlock& blk = blocks.back();
    c.in = &insn;
    c.pc = at;
    c.next = next;
    c.out.clear();
    c.dpp = false;
    c.mt = kinds;
    c.mask_op = c.lane && insn.info && mask_step(insn, c.wave64, kinds).mask_op;
    // A whole-wave section's capture: its mask's lane condition as the v_cndmask reads it.
    if (c.wwm.caps.count(at)) c.wwm_masks[at] = c.lane_bit(insn.field(Field::SRC2));
    const std::string name = insn.info->name;
    const uint16_t flags = insn.info->flags;
    bool ok = true;
    // The SCC a later branch reads (branches only read it).
    if (!(flags & rd::kBranch)) {
      for (int i = 0; i < insn.info->operand_count; ++i) {
        const rd::OperandInfo& op = insn.info->operands[i];
        if (op.type == rd::OperandType::OPR_SSRC_SPECIAL_SCC && (op.flags & rd::kOut)) scc_kind = c.mask_op ? SccKind::Mask : SccKind::Num;
      }
    }
    if (flags & rd::kTerminator) {
      // The tests read the SGPRs at the end: masks as the console has them.
      if (c.lane && binding == Binding::Test) {
        for (uint32_t r = 0; r < 128; ++r) {
          if (c.mt[r] & kMask) c.line("s[" + num(r) + "] = " + (c.wave64 && (r & 1) ? "am_whole_hi" : "am_whole_lo") + "(s[" + num(r) + "]);");
        }
      }
      c.line("AM_END(); return;");
      blk.end = CfgBlock::Stop;
    } else if (name == "s_swappc_b64" && in.stage == HwStage::Vs) {
      // The vertex fetch: the attributes are in place already; the return address is the
      // program's base for its own data (our code starts at address 0).
      c.set_s64(c.f(Field::SDST), "uint64_t(" + num(uint64_t{next} * 4) + ")");
    } else if (name == "s_setpc_b64") {
      // A far jump (the scan resolved its constant target): a branch like s_branch's. The
      // instructions that computed the address ran as written.
      const int64_t target = rd::far_jump_target(scan, at);
      if (target < 0) {
        ok = c.fail("indirect jumps (s_setpc_b64)");
      } else {
        blk.target = static_cast<uint32_t>(target);
        blk.end = CfgBlock::Jump;
      }
    } else if (flags & rd::kBranch) {
      const int64_t target = static_cast<int64_t>(next) + static_cast<int16_t>(insn.field(Field::SIMM16));
      std::string cond;
      if (name == "s_branch") cond = "true";
      else if (name == "s_cbranch_scc0") cond = "!scc";
      else if (name == "s_cbranch_scc1") cond = "scc";
      // A mask's test is the lane's own with lanes as threads (Ctx::zero_test).
      else if (name == "s_cbranch_vccz") cond = c.zero_test(106);
      else if (name == "s_cbranch_vccnz") cond = "!" + c.zero_test(106);
      else if (name == "s_cbranch_execz") cond = c.zero_test(126);
      else if (name == "s_cbranch_execnz") cond = "!" + c.zero_test(126);
      else ok = c.fail(name);
      // The goto form branches on the wave where the test is of a lane mask, as the console does:
      // a zero test (execz, vccz, scc0) is taken when it holds for every lane, a non-zero one when
      // it holds for any. So the wave never splits at a branch and the scalar registers stay
      // uniform: with per-lane branches AMD's compiler must take every scalar after one as
      // divergent, and restructure joins of hundreds of such branches (giant 24ea: a block of
      // 568 predecessors) in tens of GB. A test of a number (SCC from a scalar compare, VCC
      // holding a number) is the same in every lane: it stays as it is, so what the branch says
      // stays known after it.
      // The dispatcher form takes the wave's test too in a program with a barrier (wave_cond).
      std::string wave_cond = cond;
      if (ok && c.lane && name != "s_branch") {
        const bool scc = name == "s_cbranch_scc0" || name == "s_cbranch_scc1";
        const bool vcc = name == "s_cbranch_vccz" || name == "s_cbranch_vccnz";
        const bool vcc_number = ((c.mt[106] | (c.wave64 ? c.mt[107] : 0)) & kNum) != 0;
        const bool wave = scc ? scc_kind != SccKind::Num : vcc ? !vcc_number : true;
        if (wave) {
          const bool zero = name == "s_cbranch_scc0" || name == "s_cbranch_vccz" || name == "s_cbranch_execz";
          wave_cond = std::string(zero ? "WaveActiveAllTrue(" : "WaveActiveAnyTrue(") + cond + ")";
        }
        if (in.goto_form || in.uniform_scalars) cond = wave_cond;
      }
      if (ok) {
        blk.target = static_cast<uint32_t>(target);
        blk.next = next;
        if (name == "s_branch") blk.end = CfgBlock::Jump;
        else {
          blk.end = CfgBlock::Cond;
          blk.cond = cond;
          blk.wave_cond = wave_cond;
        }
      }
    } else if (const auto w = c.wwm.reads.find(at); w != c.wwm.reads.end() && c.wwm_masks.count(w->second.cap_pc)) {
      c.line(whole_wave_line(c, w->second, c.wwm_masks[w->second.cap_pc]));  // a wave reduction's result
    } else {
      const auto it = ops.find(name);
      if (it == ops.end()) ok = c.fail(name);
      else ok = it->second(c);
    }
    if (!ok || !c.failure.empty()) {
      const std::string why = c.failure.empty() ? name : c.failure;
      ++tr.unsupported[why];
      if (tr.failure.empty()) tr.failure = why;
      c.failure.clear();
      continue;
    }
    blk.code += c.out;
    if (c.in_prefix) {  // the entry mask's copies (Ctx::entry_mask); a branch ends the prefix
      if ((flags & (rd::kBranch | rd::kTerminator)) || name == "s_setpc_b64") {
        c.in_prefix = false;
      } else {
        std::vector<std::pair<uint32_t, uint32_t>> written;
        sgpr_writes(insn, c.wave64, written);
        const bool copy = name == (c.wave64 ? "s_mov_b64" : "s_mov_b32") && c.wqm_of_entry(c.f(Field::SSRC0));
        for (const auto& [first, count] : written) {
          for (uint32_t r = first; r < first + count && r < 128; ++r) c.entry_mask[r] = copy;
        }
      }
    }
    forget_written(c, insn);
    // Prototype (TranslateInput::uniform_scalars): each SGPR this instruction wrote that holds a
    // number (not a lane mask) is the wave's: the first lane's, so the compiler knows it is uniform
    // and keeps it, and what follows from it, in scalar registers.
    if (in.uniform_scalars && c.lane && !(flags & (rd::kBranch | rd::kTerminator))) {
      std::vector<std::pair<uint32_t, uint32_t>> written;
      sgpr_writes(insn, c.wave64, written);
      for (const auto& [first, count] : written) {
        for (uint32_t r = first; r < first + count && r < 106; ++r) {
          if (kinds[r] == kNum) blk.code += "      s[" + num(r) + "] = WaveReadLaneFirst(s[" + num(r) + "]);\n";
        }
      }
    }
    if (!c.typed_vs.empty()) {
      std::vector<std::pair<uint32_t, uint32_t>> written;
      sgpr_writes(insn, c.wave64, written);
      for (const auto& [first, count] : written) blk.code += typed_params(first, count);
    }
  }
  // Running off the end of the code ends the program.
  if (!blocks.empty() && blocks.back().end == CfgBlock::Fall) {
    blocks.back().end = CfgBlock::Stop;
    blocks.back().code += "      return;\n";
  }
  if (!tr.unsupported.empty()) return tr;
  std::string body;
  bool uses_br = false;
  bool has_barrier = false;  // s_barrier anywhere (dispatch, node splitting below)
  for (const uint32_t at : scan.starts) {
    rd::Instruction insn;
    if (rd::decode(in.code, at, insn) == rd::DecodeStatus::Ok && insn.info && std::string_view(insn.info->name) == "s_barrier") {
      has_barrier = true;
      break;
    }
  }
  // The goto form keeps the console's control flow; an irreducible one takes the other forms.
  const bool goto_form = in.goto_form && reducible(blocks);
  if (goto_form) {
    body = gotos(blocks);
    tr.structured = true;
  } else {
    tr.structured = Structurer(blocks).run(body, uses_br);
    // An irreducible CFG (a loop entered other than by its header: the filter 786280d5's main loop
    // is entered at 0x490 and 0x4ac while its back edges go to 0x480) is made reducible by node
    // splitting: the edge's target gets a copy of its own for that predecessor, until the
    // structurer takes it, at most doubling the code. Otherwise the dispatcher form ran it, one
    // block a pass with every thread on its own pc (the filter: 30 ms of the world frame's ~400 ms
    // of GPU time, run 1202-1118). Programs that cannot be split so keep the original blocks.
    // With a barrier, its branches on lane masks take the wave's test, as in the dispatcher form
    // (dispatch): structured per thread, a loop holding the barrier split the wave there (868f80d5,
    // run 1202-1131: the GPU hung).
    if (!tr.structured) {
      std::vector<CfgBlock> split = blocks;
      if (has_barrier) {
        for (CfgBlock& b : split) {
          if (!b.wave_cond.empty()) b.cond = b.wave_cond;
        }
      }
      size_t bytes = 0, added = 0;
      for (const CfgBlock& b : blocks) bytes += b.code.size();
      uint32_t copies = 0;
      for (int round = 0; round < 256; ++round) {
        Structurer s(split);
        std::string out;
        bool br = false;
        if (s.run(out, br)) {
          blocks = std::move(split);
          body = std::move(out);
          uses_br = br;
          tr.structured = true;
          tr.split_blocks = copies;
          break;
        }
        const int from = s.bad_from(), to = s.bad_to();
        if (from < 0 || to < 0) break;
        CfgBlock copy = split[static_cast<size_t>(to)];
        added += copy.code.size();
        if (added > bytes) break;
        const uint32_t old = copy.start;
        copy.start = 0x40000000u + copies++;  // not a dword of the code
        CfgBlock& f = split[static_cast<size_t>(from)];
        if ((f.end == CfgBlock::Fall || f.end == CfgBlock::Cond) && f.next == old) f.next = copy.start;
        if ((f.end == CfgBlock::Jump || f.end == CfgBlock::Cond) && f.target == old) f.target = copy.start;
        split.push_back(std::move(copy));
      }
    }
  }
  // DXC refuses more than 256 nested brackets: structured code nested deeper (programs with
  // many far jumps) is made again with chains (see the Structurer), and only if that is still
  // too deep takes the dispatcher. Programs that fit keep their output unchanged.
  const auto depth_of = [](const std::string& text) {
    int depth = 0, deepest = 0;
    for (const char ch : text) {
      if (ch == '{' || ch == '(') deepest = std::max(deepest, ++depth);
      else if (ch == '}' || ch == ')') --depth;
    }
    return deepest;
  };
  const auto too_deep = [&](const std::string& text) { return depth_of(text) > 200; };
  if (tr.structured && !goto_form) tr.nested_depth = depth_of(body);
  if (tr.structured && !goto_form && !in.any_depth && too_deep(body)) {
    std::string chained;
    bool chained_br = false;
    tr.structured = Structurer(blocks, true).run(chained, chained_br) && !too_deep(chained);
    if (tr.structured) {
      body = std::move(chained);
      uses_br = chained_br;
    } else {
      uses_br = false;
    }
  }
  if (!tr.structured) body = dispatch(blocks, has_barrier);

  const uint32_t nv = std::max<uint32_t>({c.max_vgpr, in.vgprs ? in.vgprs : 1u, 4u});
  tr.vgpr_count = nv;
  if (graphics) return finish_graphics(in, c, std::move(tr), body, uses_br, nv, binding);
  const uint32_t user = (in.cs_rsrc2 >> 1) & 31;
  const uint32_t tid_comps = (in.cs_rsrc2 >> 11) & 3;
  std::string h;
  h += "// Translated by Project Americas' shader translator, version " + num(kTranslatorVersion) + ".\n";
  h += kHelpers;
  // STOPGAP (not a fix), the probe family (sliced_program): a single group of these looped past
  // the GPU timeout (8 s here) in our translation, and the device was lost every few minutes
  // (runs 1202-1131 to 1951; the cause is not found yet: HANDOFF section 4). Their loops run at
  // most 12 x 32 passes on the console, so a guard of 20,000 passes ends only a runaway one, in
  // milliseconds. Only these programs change.
  if (sliced_program(code_marker(in.code))) h += "#undef AM_SPIN_LIMIT\n#define AM_SPIN_LIMIT 20000u\n";
  h += "#define AM_NULL_VIEW " + num(kNullMemoryView) + "u\n";
  h += binding_text(in, c.feedback, binding);
  if (c.code_data) h += code_table(in.code, c.code_first);
  h += format_table();
  h += buffer_helpers(in);
  if (c.uses_typed) h += std::string(binding == Binding::Runtime ? kTypedRuntime : kTypedTest) + kTypedHelpers;
  if (c.uses_bvh) h += kBvhHelpers;
  if (c.uses_images) {
    h += "#define AM_DX(x) ((QuadReadAcrossX(x) - (x)) * select((am_lane & 1u) != 0u, -1.0f, 1.0f))\n"
         "#define AM_DY(x) ((QuadReadAcrossY(x) - (x)) * select((am_lane & 2u) != 0u, -1.0f, 1.0f))\n";
    h += image_helpers(c.feedback, !c.slot_images.empty() || !c.slot_samplers.empty());
    if (c.uses_lod) h += kLodHelpers;
    h += kImageHelpers2;
    if (c.uses_atomic64) h += kAtomic64Helpers;
  }
  h += lane_macros(c.wave64, c.lane);
  if (c.uses_lds || in.lds_bytes) h += "groupshared uint am_lds[" + num(std::max<uint32_t>(in.lds_bytes / 4, 1)) + "];\n";
  const uint32_t tx = mesh ? std::max<uint32_t>(in.ms_threads, 1) : std::max<uint32_t>(in.cs_threads[0], 1),
                 ty = mesh ? 1 : std::max<uint32_t>(in.cs_threads[1], 1), tz = mesh ? 1 : std::max<uint32_t>(in.cs_threads[2], 1);
  // A dispatch counted in threads (TranslateInput::counted_in_threads): programs of one dimension
  // with the runtime binding, run whole; its count in user constant 16 (the slices' are 18 and 19).
  const bool counted = in.counted_in_threads && !mesh && binding == Binding::Runtime && in.split_parts < 2 && tx > 1 && ty == 1 && tz == 1;
  if (mesh) {
    // A mesh program: lane n of the group writes vertex n and primitive n; the record's maxima
    // are the outputs (a primitive the program does not export stays culled).
    if (in.ms_threads == 0 || in.ms_threads > 128 || in.ms_max_vertices > 256 || in.ms_max_primitives > 256) {
      tr.failure = "a mesh program beyond the host's limits";
      tr.unsupported[tr.failure] = 1;
      return tr;
    }
    tr.profile = "ms_6_6";
    if (binding == Binding::Runtime && 8 + in.ms_user_sgprs > 20) h += "cbuffer am_args_hi : register(b1) { uint4 am_user_hi[3]; };\n";
    h += "struct AmMeshVert {\n  float4 pos : SV_Position;\n";
    uint32_t columns = 4;  // the vertex outputs' components, the position's first
    for (size_t k = 0; k < in.outputs.size(); ++k) {
      const uint32_t w = mesh_output_width(in.outputs, k);
      columns += w;
      h += std::string("  float") + (w > 1 ? num(w) : std::string()) + " o" + num(static_cast<uint32_t>(k)) + " : " +
           in.outputs[k].semantic + num(in.outputs[k].semantic_index) + ";\n";
    }
    h += "};\n";
    // D3D12 caps a mesh shader's outputs at 32 KiB (4 bytes a vertex output component, times the
    // maximum vertex count rounded up to 32); the console's are larger. Lane n writes only vertex
    // n and primitive n, so maxima past the lane count are never reached: when the record's do
    // not fit, they come down to it.
    uint32_t max_vertices = std::max<uint32_t>(in.ms_max_vertices, 1), max_primitives = std::max<uint32_t>(in.ms_max_primitives, 1);
    const auto output_bytes = [&](uint32_t vertices) { return 4u * columns * ((vertices + 31) / 32 * 32); };
    if (output_bytes(max_vertices) > 32768u) {
      max_vertices = std::min(max_vertices, tx);
      max_primitives = std::min(max_primitives, tx);
    }
    // The declared counts, and the vertices lanes write (lane n writes vertex n): the exports keep
    // within them (tgt 20, 12, 32+ above).
    h += "#define AM_MS_VERTS " + num(max_vertices) + "u\n#define AM_MS_PRIMS " + num(max_primitives) + "u\n#define AM_MS_WRITTEN " +
         num(std::min(max_vertices, tx)) + "u\n";
    h += "\n[outputtopology(\"triangle\")]\n[numthreads(" + num(tx) + ", 1, 1)]\n";
    h += "void main(uint3 am_gid : SV_GroupID, uint am_flat : SV_GroupIndex, out vertices AmMeshVert am_verts[" + num(max_vertices) +
         "], out indices uint3 am_tris[" + num(max_primitives) + "]) {\n";
    h += "  SetMeshOutputCounts(" + num(max_vertices) + ", " + num(max_primitives) + ");\n";
    h += "  if (am_flat < " + num(max_primitives) + "u) am_tris[am_flat] = uint3(0u, 0u, 0u);\n";
  }
  // Where the pieces of the text end, for split mode (which puts them together per part).
  const size_t at_head = h.size();
  if (!mesh) {
    h += "\n[numthreads(" + num(tx) + ", " + num(ty) + ", " + num(tz) + ")]\n[WaveSize(" + num(tr.wave_size) + ")]\n";
    h += "void main(uint3 am_tid : SV_GroupThreadID, uint3 am_gid : SV_GroupID, uint am_flat : SV_GroupIndex) {\n";
    // A program the runtime runs in slices (sliced_program): a group runs in its slice only.
    if (sliced_program(code_marker(in.code)) && binding == Binding::Runtime && in.split_parts < 2 && user <= 18) {
      h += "  if (am_user[4].z > 1u && (am_gid.x + am_gid.y + am_gid.z) % am_user[4].z != am_user[4].w) return;\n";
    }
    if (counted) {
      h += "  const bool am_past = am_user[4].x != 0u && am_gid.x * " + num(tx) + "u + am_tid.x >= am_user[4].x;\n";
      if (!has_barrier) h += "  if (WaveActiveAllTrue(am_past)) return;\n";
    }
  }
  const size_t at_sig = h.size();
  h += "  uint s[128];\n  uint v[" + num(nv) + "];\n" + (c.uses_movrel ? "  const uint am_nv = " + num(nv) + "u;\n" : std::string()) + " ";
  for (uint32_t i = 0; i < 128; ++i) h += " s[" + num(i) + "] = 0u;";
  h += "\n ";
  for (uint32_t j = 0; j < nv; ++j) h += " v[" + num(j) + "] = 0u;";
  h += "\n";
  // A mesh program's lane is the console's (the group's lane over its wave size): the host's
  // waves need not match, the program reads no other lanes.
  h += std::string("  uint am_null = 0u;\n  bool scc = false;\n  uint am_lane = ") +
       (mesh ? "am_flat & " + num(c.wave64 ? 63 : 31) + "u" : std::string("WaveGetLaneIndex()")) + ";\n";
  h += "  uint am_dpp = 0u;\n  bool am_dpp_on = true;\n";
  for (const uint32_t r : c.image_vars) h += "  AmImage am_im_" + num(r) + " = (AmImage)0;\n";
  for (const uint32_t r : c.sampler_vars) h += "  AmSampler am_sm_" + num(r) + " = (AmSampler)0;\n";
  for (const uint32_t g : c.slot_images) h += "  uint am_tsl" + num(g) + " = AM_NO_SLOT;\n";
  for (const uint32_t g : c.slot_samplers) h += "  uint am_ssl" + num(g) + " = AM_NO_SLOT;\n";
  const size_t at_decls = h.size();
  if (mesh) {
    // Eight system SGPRs, then the user data from s8 (the runtime's root constants are the SGPRs
    // from s0, user data at s8 on: s0-s19 at b0, s20-s31 at b1): s3 bits 24-27 the wave's index
    // in the group; v5 the group's id times the group's size (max of lanes, vertices, primitives).
    const uint32_t last = std::min(8 + in.ms_user_sgprs, 32u);
    for (uint32_t i = 0; i < last; ++i) {
      if (binding == Binding::Runtime && i >= 20) h += "  s[" + num(i) + "] = am_user_hi[" + num((i - 20) / 4) + "][" + num((i - 20) % 4) + "];\n";
      else h += "  s[" + num(i) + "] = am_user[" + num(i / 4) + "][" + num(i % 4) + "];\n";
    }
    h += "  s[3] = (am_flat >> " + num(c.wave64 ? 6 : 5) + "u) << 24;\n";
    const uint32_t stride = std::max({in.ms_threads, in.ms_max_vertices, in.ms_max_primitives});
    if (nv > 5) h += "  v[5] = am_gid.x * " + num(stride) + "u;\n";
  }
  for (uint32_t i = 0; i < (mesh ? 0u : binding == Binding::Runtime ? std::min(user, 20u) : user); ++i) {
    h += "  s[" + num(i) + "] = am_user[" + num(i / 4) + "][" + num(i % 4) + "];\n";
  }
  uint32_t next_s = user;
  for (int k = 0; k < 3 && !mesh; ++k) {
    if ((in.cs_rsrc2 >> (7 + k)) & 1) h += "  s[" + num(next_s++) + "] = am_gid[" + num(k) + "];\n";
  }
  if (!mesh && (in.cs_rsrc2 >> 10) & 1) h += "  s[" + num(next_s++) + "] = 0u;  // thread-group info: not filled yet\n";
  if (!mesh) {
    h += "  v[0] = am_tid.x;\n";
    if (tid_comps >= 1) h += "  v[1] = am_tid.y;\n";
    if (tid_comps >= 2) h += "  v[2] = am_tid.z;\n";
  }
  h += initial_exec(c.wave64, c.lane, false, counted);
  const size_t at_typed = h.size();
  for (const uint32_t r : c.typed_vs) {
    h += "  AmTyped am_tb" + num(r) + " = am_typed(" + vsharp(r) + ");\n";
  }
  const size_t at_prologue = h.size();
  // At s_endpgm the tests' binding dumps the registers; the runtime's has nothing to do.
  if (binding == Binding::Runtime) {
    h += "#define AM_END() {}\n";
  } else {
    // At s_endpgm the tests' binding dumps the registers (written out: no loop for LLVM).
    std::string d = "#define AM_END() { uint am_at = " + num(kDumpLanes) + "u + (am_gid.x * " + num(tx * ty * tz) +
                    "u + am_flat) * " + num(nv * 4) + "u;";
    for (uint32_t k = 0; k < nv; ++k) d += " am_dump.Store(am_at + " + num(4 * k) + "u, v[" + num(k) + "]);";
    d += " if (am_flat == 0u && all(am_gid == 0u)) {";
    for (uint32_t q = 0; q < 128; ++q) d += " am_dump.Store(" + num(kDumpSgprs + 4 * q) + "u, s[" + num(q) + "]);";
    d += " am_dump.Store(" + num(kDumpSgprs + 512) + "u, scc ? 1u : 0u); } }\n";
    h += d;
  }
  const size_t at_end_macro = h.size();
  if (in.split_parts >= 2 && goto_form && !mesh && tx * ty * tz == tr.wave_size) {
    split_program(in, c, blocks, tr, h, nv, tx * ty * tz, at_head, at_sig, at_decls, at_typed, at_prologue, at_end_macro,
                  lane_varying(in.code, scan, blocks, c.wave64, c.lane, kinds_at));
  }
  body = merge_lane_guards(body);
  if (c.feedback) body = guard_reports(std::move(body));
  h += "  uint am_spins = 0u;\n";
  if (c.feedback) h += "  uint am_spin_max = am_fb_start();\n";
  if (!c.slot_images.empty() || !c.slot_samplers.empty()) h += "  am_slots_start();\n";
  if (tr.structured) {
    if (uses_br) h += "  uint am_br = 0u;\n";
    h += body;
    h += "}\n";
  } else {
    h += "  uint pc = 0u;\n  [loop] for (;;) {\n    if (++am_spins > AM_DISPATCH_LIMIT) return;\n    [forcecase] switch (pc) {\n";
    h += body;
    h += "    default:\n      return;\n    }\n  }\n}\n";
  }
  tr.hlsl = std::move(h);
  tr.ok = true;
  return tr;
}

}  // namespace am::shader

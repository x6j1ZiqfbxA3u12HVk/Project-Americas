// The decompile: console programs back to DXIL (lift.h, docs/notes/decompile.md).

#include "shader/lift.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "shader/lift_ps.h"
#include "shader/lift_relayout.h"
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
  CodeLo,     // an address in the program's own code (a: the byte offset; s_getpc_b64 + s_add);
  CodeHi,     // its high half
  FirstLane,  // the first lane running (s_ff1 of a mask every running lane has: EXEC and the
              // lanes live at the start; under whole quad mode the back end's readfirstlane)
  Choice,     // dword b of a descriptor chosen by the path into a uniform join (a: the choice; v:
              // the path's number, a phi): the back end's tail merge of two accesses
};

struct S {
  SKind kind = SKind::Unknown;
  Value v = kNone;
  uint32_t a = 0, b = 0;
  uint32_t blk = kNone;  // Mask, MaskHi: the block it was made in (kNone: not known; over_mask_lanes)
};

constexpr uint32_t kVcc = 106, kM0 = 124, kNull = 125, kExecLo = 126, kExecHi = 127, kLiteral = 255;

// HWREG ids (s_setreg / s_getreg).
constexpr uint32_t kHwRegFlatScratchLo = 20, kHwRegFlatScratchHi = 21, kHwRegPopsPacker = 25;
constexpr uint32_t kPopsExitingWaveId = 239;  // the source operand src_pops_exiting_wave_id

// The Xbox front end's intrinsics the lifter writes in the console form: name and opcode (its
// first argument), as the GDK's dxc emits them.
struct XboxOp {
  const char* name;
  uint32_t opcode;
};
constexpr XboxOp kMed3F32{"xbox.Med3_F32", 10};
constexpr XboxOp kMed3I32{"xbox.Med3_I32", 13};
// __XB_Cube_ID / MA / SC / TC (v_cubeid / ma / sc / tc; dxc-xbox-intrinsics.md).
constexpr XboxOp kCube[] = {{"xbox.Cube_ID", 17}, {"xbox.Cube_SC", 19}, {"xbox.Cube_TC", 20}, {"xbox.Cube_MA", 18}};
constexpr XboxOp kMed3U32{"xbox.Med3_U32", 16};
constexpr XboxOp kMed3F16{"xbox.Med3_F16", 300};  // (the GDK's dxc, -enable-16bit-types)
// __XB_MadU24 / __XB_MulU24 (v_mad_u32_u24 / v_mul_u32_u24 of the low 24 bits of their operands;
// dxc-xbox-intrinsics.md): (a, b, c) and (a, b), in the source's order.
constexpr XboxOp kMadU24{"xbox.MadU24", 22};
constexpr XboxOp kMulU24{"xbox.MulU24", 28};
// __XB_MadI24 / __XB_MulI24 (v_mad_i32_i24 / v_mul_i32_i24: the low 24 bits sign-extended).
constexpr XboxOp kMadI24{"xbox.MadI24", 21};
constexpr XboxOp kMulI24{"xbox.MulI24", 26};
// Packed halves: DXC's front end packs float16_t vector arithmetic into these calls on { half,
// half } pairs (lab8 h5.hlsl; docs/notes/decompile.md, "Findings 2026-12-07").
constexpr XboxOp kPkAddF16{"xbox.V_PK_ADD_F16", 219};
constexpr XboxOp kPkMulF16{"xbox.V_PK_MUL_F16", 220};
constexpr XboxOp kPkMinF16{"xbox.V_PK_MIN_F16", 223};
constexpr XboxOp kPkMaxF16{"xbox.V_PK_MAX_F16", 224};
constexpr XboxOp kPackedFSub16{"xbox.PackedFSub16", 333};
// RWTexture1D/2D/3D<uint2>.XB_AtomicOp64b(coord, value, op | kind << 24) (dxc-xbox-extensions.md,
// "RWTexture Atomics"): (handle, x, y, z, i64 value, opcode word) -> ResRet.i64.
constexpr XboxOp kImageAtomicOp64b{"xbox.ImageAtomicOp64b", 186};
constexpr XboxOp kPackF32ToU8{"xbox.PackF32ToU8", 61};  // __XB_PackF32ToU8(value, byte, into)
// ByteAddressBuffer.XB_TypedLoad(2,3,4)(byteOffset, typemask): one call for every width
// (the components used say which), ResRet.i32 (dxc-xbox-intrinsics.md, "Typed memory access").
constexpr XboxOp kTypedLoad{"xbox.TypedLoad.i32", 138};
// Texture2D(Array)/TextureCube(Array).XB_GatherLevelRed/Green/Blue/Alpha(sampler, x, level[, offset])
// (image_gather4_l; dxc-xbox-extensions.md, "gather-level"): the gather's arguments, the level last.
constexpr XboxOp kGatherLevel[] = {{"xbox.GatherLevelRed.float", 256},
                                   {"xbox.GatherLevelGreen.float", 257},
                                   {"xbox.GatherLevelBlue.float", 258},
                                   {"xbox.GatherLevelAlpha.float", 259}};

uint32_t bit_reverse(uint32_t x) {
  uint32_t r = 0;
  for (int k = 0; k < 32; ++k) r |= ((x >> k) & 1u) << (31 - k);
  return r;
}

uint32_t count_of(std::string_view name) {
  return name.ends_with("x16") ? 16 : name.ends_with("x8") ? 8 : name.ends_with("x4") || name.ends_with("xyzw") ? 4
       : name.ends_with("x3") || name.ends_with("xyz")    ? 3
       : name.ends_with("x2") || name.ends_with("xy")     ? 2
                                                          : 1;
}

// What earlier attempts learned about a loop header's registers (by header offset and slot: v r,
// s 256 + r, SCC 400, a spill 1000 + its key): 'p' the loop changes it (a phi), 'd' a phi that
// differs between lanes, 'u' not held there.
using LoopHints = std::map<std::pair<size_t, uint32_t>, char>;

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
  bool linear_lanes = false;  // kLinearLanesHint: the group declared as one row (compute's entry)
  bool derivatives = false;   // a derivative made (derivative(): DXIL's `unary` 83-86)
  Value scc = kNone;  // the scalar condition (i1), where an instruction set it as the lifter models
  // SCC from `s_andn2 sN, sN, exec` (a divergent loop's mask, the lanes leaving dropped): whether any
  // lane is left; sN, until the next instruction (kNone: no such SCC).
  uint32_t scc_any = kNone;
  // Per PSV0 resource: its declaration in the module and its handle (made at the entry).
  std::vector<uint32_t> decl;
  std::vector<Value> handle;
  std::vector<Value> shared;  // its one annotateHandle, where DXC writes one for all uses (use())
  std::vector<dxil::Block> shared_at;  // the block it is in
  // Descriptors loaded from the heap (ResourceDescriptorHeap[i], SamplerDescriptorHeap[i]):
  // descriptor index p.used.size() + k. Their class (UsedResource's: 0 SRV, 1 sampler, 2 CBV, 3
  // UAV) and DXIL kind from the program's descriptor loads, the heap index the code made.
  struct HeapDesc {
    Value index = kNone;
    uint8_t cls = 0;
    uint32_t kind = 0;
    Value shared = kNone;
    dxil::Block shared_at = 0;
    size_t at = 0;          // its load's place
    dxil::Block block = 0;  // its load's block
    uint32_t dwords = 0;    // 4 or 8
    bool guessed = false;   // the kind guessed (GetDimensions read it before its first use)
    bool waterfall = false;  // its offset a waterfall's index: NonUniformResourceIndex
  };
  std::vector<HeapDesc> heap;
  bool is_heap(uint32_t index) const { return index >= p.used.size(); }
  // A heap descriptor's kind learned by an earlier attempt (LoopHints, by its load's place):
  // kind | 0x40 for a UAV.
  static constexpr uint32_t kHeapKindHint = 0x20000;
  // A sampler a compare sample uses (by its PSV0 resource): SamplerComparisonState.
  static constexpr uint32_t kSamplerCmpHint = 0x30000;
  // A typed buffer the code reads or writes with d16 accesses (by its PSV0 resource): its elements
  // min16float (DXIL component type F16; the lab: RWBuffer<min16float4>).
  static constexpr uint32_t kHalfHint = 0x40000;
  // A typed UAV a 64-bit atomic met (InterlockedMax on an RWTexture2D<uint64_t>): its elements
  // are u64 (learned, by its PSV0 resource; the program lifted again).
  static constexpr uint32_t kU64Hint = 0x70000;
  // A typed UAV a 32-bit atomic met (InterlockedAdd on an RWBuffer<uint>): D3D allows typed atomics on
  // R32_UINT/SINT only, so its elements are u32 x 1 (learned, by its PSV0 resource; lifted again).
  static constexpr uint32_t kU32Hint = 0xA0000;
  // (At place 0) the PC form of a compute program of more than one row of threads whose code
  // reads lanes by their place (lane_placed): one row of all its threads, x, y and z from the
  // flat index as the console's waves hold them (learned after a lift; the program lifted again).
  static constexpr uint32_t kLinearLanesHint = 0xB0000;
  // A target a uniform jump reaches inside a region opened after the jump (by its offset): the
  // back end's tail merge of a straight stretch up to an EXEC restore. The jumping path lifts its
  // own copy of the stretch (tail_copy).
  static constexpr uint32_t kDupHint = 0x50000;
  static constexpr uint32_t kVcopyHint = 0x80000;  // + VGPR: a descriptor copy the loop does not keep ('u')
  // + block: a "loop header" that is a join the back end laid out before one of its ways in (a
  // branch back to it from code it does not dominate); the block is its dominator with that way
  // in counted ('j', learned at the branch back; the program lifted again).
  static constexpr uint32_t kJoinDomHint = 0x90000;
  // A heap descriptor the program's descriptor loads leave out (they list only some): its kind
  // and class from its first use, as the listed ones show them (docs/notes/decompile.md). Where
  // GetDimensions read it first (its kind guessed) and the use says otherwise, the use's kind is
  // learned and the program lifted again.
  void infer(uint32_t index, dxil::ResourceKind kind, bool write) {
    if (!is_heap(index)) return;
    HeapDesc& d = heap[index - p.used.size()];
    if (d.kind && d.guessed && (d.kind != static_cast<uint32_t>(kind) || (write && d.cls != 3)) && hints) {
      (*hints)[{d.at, kHeapKindHint}] = static_cast<char>(static_cast<uint32_t>(kind) | (write ? 0x40u : 0u));
      d.guessed = false;
      retry = true;
      fail("a heap descriptor's kind guessed for GetDimensions (learned; lifted again)");
      return;
    }
    if (d.kind) return;
    d.kind = static_cast<uint32_t>(kind);
    d.cls = write ? 3 : 0;
  }
  uint8_t cls_of(uint32_t index) const { return is_heap(index) ? heap[index - p.used.size()].cls : p.used[index].kind; }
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
  std::unordered_set<Value> kept_bools;
  // The lane indices waterfall loops read (the back end judged them per lane, whatever ours says).
  std::unordered_set<Value> waterfall_values;  // a merge's bool kept as `select(phi i1, -1, 0)`
  bool last_uniform = false;  // the operands vop_sources read last were all uniform
  // x << c by its result (to read a register offset back as the index it was made from).
  std::map<Value, std::pair<Value, uint32_t>> shifted;
  // The static samplers the code uses: each S# (its immediate words) given a register.
  std::vector<LiftSampler> samplers;
  // A texture descriptor's dwords read as data: the back end's expansion of GetDimensions at mip
  // 0 (it decodes the T#'s fields). Each dword read becomes a stand-in (`xor undef, k`), each
  // scalar result made of one descriptor's stand-ins is compared with the fields' formulas
  // (dims_field), and a match becomes getDimensions' member. No stand-in may be left in the
  // program (lift() checks after the module's dead code is gone).
  std::map<Value, std::pair<uint32_t, uint32_t>> desc_words;  // stand-in -> (descriptor, dword)
  std::vector<Value> stand_ins;
  PsLift ps;  // a pixel program's interface (lift_ps.cpp)
  // v_cubeid / sc / tc / ma (kind 0-3) of a direction: __XB_Cube_*, which a cube texture's sample
  // reads the direction back from (DXC's TextureCube coordinates; the calls left unused go).
  struct Cube { int kind; Value x, y, z; };
  std::unordered_map<Value, Cube> cube_of;
  // Per descriptor: its getDimensions call and the block it is in (one until a write, as DXC's
  // read-only calls are merged where one dominates).
  std::map<uint32_t, std::pair<Value, dxil::Block>> dims_calls;

  VsLift vs;  // a vertex program's signatures (lift_vs.cpp)

  LoopHints* hints = nullptr;
  const std::vector<int64_t>* origin = nullptr;  // each dword's place in the code before the relayouts
  bool retry = false;  // run() failed on a loop header's guess: hints learned more, lift again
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
  // ---- Ray tracing (docs/notes/decompile-rt.md) ----
  // A walk of the console's structures is lifted as the console code has it, with three internal
  // operations that only the walk recognition reads (dxil.cpp ray_queries), never emitted:
  // `am.rt.desc` (dword k of a structure's descriptor), `am.rt.load` (a dword of memory by
  // address: the address's halves, a 32-bit offset, the immediate) and `am.rt.test32` /
  // `am.rt.test64` (the node test: the node pointer, the ray's extent, origin, direction and
  // inverse direction, the T#'s four dwords; its four result dwords).
  Value rt_call(const char* name, dxil::Type ret, const std::vector<Value>& args) {
    std::vector<dxil::Type> params;
    for (const Value a : args) params.push_back(m.type_of(a));
    return m.call(m.declare(name, m.function(ret, params), dxil::Attr::ReadOnly), args);
  }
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
  Value xbox_call(const XboxOp& op, dxil::Type result, const std::vector<Value>& args, dxil::Attr attr = dxil::Attr::ReadNone) {
    std::vector<dxil::Type> params{m.i32()};
    for (const Value a : args) params.push_back(m.type_of(a));
    const Value fn = m.declare(op.name, m.function(result, params), attr);
    std::vector<Value> all{m.u32(op.opcode)};
    all.insert(all.end(), args.begin(), args.end());
    return m.call(fn, all);
  }

  // Registers that hold a descriptor's dword or an address, not a value (v_mov_b32 of one: the
  // VGPR's copy, by the block it was made in).
  static bool desc_like(SKind k) {
    return k == SKind::Desc || k == SKind::Choice || k == SKind::RootLo || k == SKind::RootHi || k == SKind::TableLo;
  }
  std::map<uint32_t, S> vcopy;  // (State::vcopy)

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
    if (x.kind == SKind::Mask && x.a == 1) {
      // A uniform bool in every bit (`s_cselect s, -1, 0`) read as data: sext i1 to i32.
      out = mark(m.cast(dxil::Cast::SExt, x.v, m.i32()), true);
      return true;
    }
    if (x.kind == SKind::MaskHi && x.v != kNone) {
      out = x.v;  // a value some paths into a join had (merge)
      return true;
    }
    // A lane mask read as data (a ballot's words scanned, a bit of it tested by lane): the
    // running lanes' bits, WaveActiveBallot (.x the low half, .y the high).
    // (A high half whose low half was written since: the bit it keeps, set_mask; 0324b93f.)
    if ((x.kind == SKind::Mask && x.v != kNone) || (x.kind == SKind::MaskHi && r > 0 && s[r - 1].kind == SKind::Mask && s[r - 1].v != kNone) ||
        (x.kind == SKind::MaskHi && x.a != 0)) {
      const Value bit = x.kind == SKind::Mask ? x.v : x.a != 0 ? x.a - 1 : s[r - 1].v;
      const dxil::Type i = m.i32();
      const uint32_t made = x.kind == SKind::Mask || x.blk != kNone ? x.blk : s[r - 1].blk;
      const Value b = over_mask_lanes(made, bit, 116, [&] {
        return m.dx_call(116, "waveActiveBallot", kNone, m.named_struct("dx.types.fouri32", {i, i, i, i}), {m.i1()}, dxil::Attr::None, {bit});
      });
      out = mark(m.extract(b, x.kind == SKind::Mask ? 0 : 1), true);
      return true;
    }
    if (x.kind == SKind::TableHi) {
      // A table's address is 32 bits; its high half reads as 0.
      out = m.u32(0);
      return true;
    }
    if (x.kind == SKind::Desc && desc_word(x.a, x.b, out)) return true;
    if (!error.empty()) return false;
    if (x.kind == SKind::Desc) {
      const uint32_t kind = is_heap(x.a) ? heap[x.a - p.used.size()].kind
                          : psv_for(info, p.used[x.a].kind, p.used[x.a].reg) ? psv_for(info, p.used[x.a].kind, p.used[x.a].reg)->kind
                                                                              : 99;
      return fail("dword " + std::to_string(x.b) + " of a descriptor of kind " + std::to_string(kind) + (is_heap(x.a) ? " (heap)" : "") +
                  " read as data");
    }
    return fail("s" + std::to_string(r) + " read as data (kind " + std::to_string(static_cast<int>(x.kind)) + ")");
  }

  // ---- GetDimensions: a descriptor's fields read back (docs/notes/decompile.md) ----

  static bool is_texture(uint32_t kind) { return kind >= 1 && kind <= 9; }
  static bool is_buffer(uint32_t kind) { return kind >= 10 && kind <= 12; }

  // Dword k of descriptor `index` read as data: a buffer's dword 2 (its V#'s record count) is
  // GetDimensions' count (typed: elements; structured: elements, the stride a constant; raw:
  // bytes); a texture's dwords are stand-ins. False (no error) for what is neither.
  bool desc_word(uint32_t index, uint32_t k, Value& out) {
    uint32_t kind = 0;
    if (is_heap(index)) {
      // Not listed and not used yet: guessed from its size (a Texture2D, a ByteAddressBuffer);
      // a later use that says otherwise corrects it (infer()).
      HeapDesc& d = heap[index - p.used.size()];
      if (d.kind == 0 && d.cls != 1) {
        d.kind = static_cast<uint32_t>(d.dwords == 8 ? dxil::ResourceKind::Texture2D : dxil::ResourceKind::RawBuffer);
        d.guessed = true;
      }
      kind = d.kind;
    } else if (const LiftResource* r = psv_for(info, p.used[index].kind, p.used[index].reg)) {
      kind = r->kind;
    }
    if (kind == static_cast<uint32_t>(dxil::ResourceKind::RTAccelerationStructure) && k < 8) {
      // The PC form also carries the structure's handle: the RayQuery that replaces the walk
      // traces it (dxil/ray_query.cpp).
      std::vector<Value> args{m.u32(index), m.u32(k)};
      if (form == LiftForm::Pc) {
        const Value h = use(index, dxil::ResourceKind::RTAccelerationStructure);
        if (h == kNone) return false;
        args.push_back(h);
      }
      out = mark(rt_call("am.rt.desc", m.i32(), args), true);
      return true;
    }
    if (is_buffer(kind) && k == 2) {
      const Value d = dims_call(index, static_cast<dxil::ResourceKind>(kind));
      if (d == kNone) return false;
      out = mark(m.extract(d, 0), true);
      return true;
    }
    if (!is_texture(kind) || k >= 8) return false;
    out = mark(m.xor_(m.undef(m.i32()), m.u32(0xde5c0000u | static_cast<uint32_t>(stand_ins.size()))), true);
    desc_words[out] = {index, k};
    stand_ins.push_back(out);
    return true;
  }

  // getDimensions of a descriptor (mip 0 for a texture, undef for a buffer, as DXC writes them).
  Value dims_call(uint32_t index, dxil::ResourceKind kind) {
    if (const auto it = dims_calls.find(index); it != dims_calls.end() && dominates(it->second.second, m.current())) return it->second.first;
    const Value h = use(index, kind);
    if (h == kNone) return kNone;
    const dxil::Type i = m.i32();
    const Value mip = is_buffer(static_cast<uint32_t>(kind)) ? m.undef(i) : m.u32(0);
    const Value d = m.dx_call(72, "getDimensions", kNone, m.named_struct("dx.types.Dimensions", {i, i, i, i}), {m.handle_type(), i},
                              dxil::Attr::ReadOnly, {h, mip});
    dims_calls[index] = {d, m.current()};
    return d;
  }

  // x evaluated for kTrials sets of descriptor dwords (the stand-ins of one descriptor, constants
  // and integer arithmetic only; `budget` bounds the walk).
  static constexpr int kTrials = 6;
  using Trials = std::array<uint32_t, kTrials>;
  static uint32_t trial_word(int t, uint32_t k) {
    uint32_t z = 0x9e3779b9u * static_cast<uint32_t>(t + 1) ^ (0x85ebca6bu * (k + 1));
    z ^= z >> 16;
    z *= 0x7feb352du;
    z ^= z >> 15;
    z *= 0x846ca68bu;
    return z ^ (z >> 16);
  }
  bool eval(Value x, Trials& out, uint32_t& desc, int& budget) const {
    if (--budget < 0) return false;
    if (const auto it = desc_words.find(x); it != desc_words.end()) {
      if (desc != UINT32_MAX && desc != it->second.first) return false;
      desc = it->second.first;
      for (int t = 0; t < kTrials; ++t) out[t] = trial_word(t, it->second.second);
      return true;
    }
    uint32_t c = 0;
    if (constant(x, c)) {
      out.fill(c);
      return true;
    }
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Bin || m.type_of(x) != m.i32()) return false;
    Trials a{}, b{};
    if (!eval(in.ops[0], a, desc, budget) || !eval(in.ops[1], b, desc, budget)) return false;
    for (int t = 0; t < kTrials; ++t) {
      switch (static_cast<dxil::Bin>(in.code)) {
        case dxil::Bin::Add: out[t] = a[t] + b[t]; break;
        case dxil::Bin::Sub: out[t] = a[t] - b[t]; break;
        case dxil::Bin::Mul: out[t] = a[t] * b[t]; break;
        case dxil::Bin::And: out[t] = a[t] & b[t]; break;
        case dxil::Bin::Or: out[t] = a[t] | b[t]; break;
        case dxil::Bin::Xor: out[t] = a[t] ^ b[t]; break;
        case dxil::Bin::Shl:
          if (b[t] > 31) return false;
          out[t] = a[t] << b[t];
          break;
        case dxil::Bin::LShr:
          if (b[t] > 31) return false;
          out[t] = a[t] >> b[t];
          break;
        default: return false;
      }
    }
    return true;
  }

  // The getDimensions member x is (the back end's formulas, from the GDK's compiler at mip 0:
  // the T#'s width, height, BASE_LEVEL, LAST_LEVEL, DEPTH and BASE_ARRAY fields), if it is one.
  bool dims_field(Value x, uint32_t& index, uint32_t& member) const {
    Trials got{};
    uint32_t desc = UINT32_MAX;
    int budget = 256;
    if (!eval(x, got, desc, budget) || desc == UINT32_MAX) return false;
    uint32_t kind = 0;
    if (is_heap(desc)) kind = heap[desc - p.used.size()].kind;
    else if (const LiftResource* r = psv_for(info, p.used[desc].kind, p.used[desc].reg)) kind = r->kind;
    using K = dxil::ResourceKind;
    const auto formula = [&](int f, int t) -> uint32_t {
      uint32_t w[8];
      for (uint32_t k = 0; k < 8; ++k) w[k] = trial_word(t, k);
      const uint32_t base = (w[3] >> 12) & 15;
      switch (f) {
        case 0: return ((((w[1] >> 30) | (w[2] << 2)) & 0xffff) + 1) >> base;  // width
        case 1: return (((w[2] >> 14) & 0xffff) + 1) >> base;                  // height
        case 2: return (w[4] & 0xffff) + 1;                                     // a Texture3D's depth
        case 3: return (w[4] & 0xffff) + 1 - ((w[4] >> 16) & 0x1fff);           // a 2D array's size
        default: return ((w[3] >> 16) & 15) + 1;                                // levels
      }
    };
    for (int f = 0; f < 5; ++f) {
      if (f == 1 && (kind == static_cast<uint32_t>(K::Texture1D) || kind == static_cast<uint32_t>(K::Texture1DArray))) continue;
      if (f == 2 && kind != static_cast<uint32_t>(K::Texture3D)) continue;
      if (f == 3 && kind != static_cast<uint32_t>(K::Texture2DArray)) continue;
      bool all = true;
      for (int t = 0; t < kTrials && all; ++t) all = got[t] == formula(f, t);
      if (!all) continue;
      index = desc;
      member = f == 0 ? 0 : f == 1 ? 1 : f <= 3 ? 2 : 3;
      return true;
    }
    return false;
  }

  // Whether x is made of the direction's cube stand-in of `kind` (as far as `budget` goes).
  bool cube_in(Value x, int kind, const Cube& c, int& budget) const {
    if (--budget < 0) return false;
    x = peel(x);
    if (const auto it = cube_of.find(x); it != cube_of.end()) {
      return it->second.kind == kind && same(it->second.x, c.x) && same(it->second.y, c.y) && same(it->second.z, c.z);
    }
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    // (Through arithmetic, and v_mad_f32's FMad of sc, 1 / |ma| and 1.5: the cube form's own
    // offset; an fma with + 0.5 is a program mapping faces onto a 2D array itself.)
    if (in.op == dxil::Op::Call) {
      uint32_t op = 0, k = 0;
      if (in.ops.size() != 5 || !constant(in.ops[1], op) || op != 46 || !fconst(in.ops[4], k) || k != 0x3fc00000u) return false;
    } else if (in.op != dxil::Op::Bin && in.op != dxil::Op::Cast) {
      return false;
    }
    for (const Value o : in.ops) {
      int b = budget;
      if (cube_in(o, kind, c, b)) return true;
    }
    return false;
  }
  // The direction G of a `v_cubesc` / `v_cubetc` (kind 1 / 2) in x other than of the sampled
  // direction P: a cube SampleGrad's face-space gradient is made of G's (cube_grads).
  bool cube_dir(Value x, int kind, const Cube& sampled, Cube& out, int& budget) const {
    if (--budget < 0) return false;
    x = peel(x);
    if (const auto it = cube_of.find(x); it != cube_of.end()) {
      const Cube& c = it->second;
      if (c.kind != kind || (same(c.x, sampled.x) && same(c.y, sampled.y) && same(c.z, sampled.z))) return false;
      out = c;
      return true;
    }
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Bin && in.op != dxil::Op::Cast) return false;
    for (const Value o : in.ops) {
      int b = budget;
      if (cube_dir(o, kind, sampled, out, b)) return true;
    }
    return false;
  }
  // Whether integer arithmetic made x of stand-ins (as far as `budget` goes).
  bool has_stand_in(Value x, int& budget) const {
    if (--budget < 0) return false;
    if (desc_words.count(x) != 0) return true;
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    return in.op == dxil::Op::Bin && (has_stand_in(in.ops[0], budget) || has_stand_in(in.ops[1], budget));
  }

  // getDimensions' member of a descriptor (kNone and an error if its handle cannot be made).
  Value dims_member(uint32_t index, uint32_t member) {
    uint32_t kind = 0;
    if (is_heap(index)) kind = heap[index - p.used.size()].kind;
    else if (const LiftResource* res = psv_of(index)) kind = res->kind;
    else return kNone;
    const Value d = dims_call(index, static_cast<dxil::ResourceKind>(kind));
    return d == kNone ? kNone : mark(m.extract(d, member), true);
  }

  // x with the getDimensions members made of stand-ins in it read back: x itself, or what uses
  // one (`width & 7`, which the back end makes one s_bfe_u32 of its expansion), made again.
  Value read_back(Value x, int& budget, std::map<Value, Value>& done) {
    if (const auto it = done.find(x); it != done.end()) return it->second;
    if (--budget < 0 || desc_words.count(x) != 0) return x;
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return x;
    const dxil::Inst in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Bin) return x;
    uint32_t index = 0, member = 0;
    Value r = x;
    if (dims_field(x, index, member)) {
      r = dims_member(index, member);
    } else {
      const Value a = read_back(in.ops[0], budget, done), b = read_back(in.ops[1], budget, done);
      if (a == kNone || b == kNone) return kNone;
      if (a != in.ops[0] || b != in.ops[1]) r = mark(m.bin(static_cast<dxil::Bin>(in.code), a, b, in.aux), uniform(a) && uniform(b));
    }
    done[x] = r;
    return r;
  }

  // After each instruction: registers now holding values made of stand-ins hold what they read
  // back to.
  bool read_back_dims(const std::array<S, 128>& s_before, const std::array<Value, 256>& v_before) {
    std::map<Value, Value> done;
    const auto one = [&](Value& x) {
      int budget = 256;
      if (!has_stand_in(x, budget)) return true;
      budget = 256;
      const Value r = read_back(x, budget, done);
      if (r == kNone) return false;
      x = r;
      return true;
    };
    for (size_t r = 0; r < s.size(); ++r) {
      if (s[r].kind != SKind::Value || (s_before[r].kind == SKind::Value && s_before[r].v == s[r].v)) continue;
      if (!one(s[r].v)) return false;
    }
    for (size_t r = 0; r < v.size(); ++r) {
      if (v[r] == kNone || v[r] == v_before[r]) continue;
      if (!one(v[r])) return false;
    }
    return true;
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
      // A select keeping a register no path wrote: an element of a local array never set, written
      // at a dynamic index (dac3d187's `v_cndmask_b32 v38, v38, v69, s[2:3]`); its value is not
      // the program's (0: the validator takes no undef read).
      // Likewise the bits a bitfield insert keeps of a register never written (v_bfi_b32's src2:
      // a half or byte set into an uninitialized vector, 40d43392).
      if (out == kNone && x.info && std::string_view(x.info->name) == "v_cndmask_b32") out = m.u32(0);
      if (out == kNone && x.info && std::string_view(x.info->name) == "v_bfi_b32" && x.field(Field::SRC2) == f) out = m.u32(0);
      if (out == kNone) return fail("v" + std::to_string(f - 256) + " read before written");
      return true;
    }
    if (f == kNull || (f == kPopsExitingWaveId && pops)) {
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
    // VCC as a plain scalar register (the back end's when SGPRs run short).
    if ((f == kVcc || f == kVcc + 1) && s[f].kind == SKind::Value) {
      out = s[f].v;
      return true;
    }
    // VCC or EXEC holding a lane mask, read as data (the coherent walk's lane counts,
    // decompile-rt.md): the running lanes' bits, as for any SGPR (scalar: WaveActiveBallot).
    if ((f == kVcc || f == kVcc + 1 || f == kExecLo || f == kExecHi) && (s[f].kind == SKind::Mask || s[f].kind == SKind::MaskHi)) return scalar(f, out);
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
    // A register set to 0 or to every lane (s_mov_b32 vcc_lo, 0).
    uint32_t c = 1;
    if (f < s.size() && s[f].kind == SKind::Value && constant(s[f].v, c) && (c == 0 || c == 0xFFFFFFFFu)) {
      uint32_t hi = c;
      const bool pair_ok = !wave64 || (f + 1 < s.size() && s[f + 1].kind == SKind::Value && constant(s[f + 1].v, hi) && hi == c);
      if (pair_ok) {
        out = m.boolean(c != 0);
        return true;
      }
    }
    // A word of data used as a lane mask (the coherent walk's masks made with scalar logic,
    // decompile-rt.md): each lane's bit of it (wave64: of the pair, the lane's half).
    if (f < kVcc && s[f].kind == SKind::Value && s[f].v != kNone && (!wave64 || (f + 1 < kVcc && s[f + 1].kind == SKind::Value && s[f + 1].v != kNone))) {
      const Value lane = m.dx_call(111, "waveGetLaneIndex", kNone, m.i32(), {}, dxil::Attr::ReadOnly, {});
      Value word = i32(s[f].v);
      if (wave64) word = m.select(m.cmp(dxil::Pred::IUlt, lane, m.u32(32)), word, i32(s[f + 1].v));
      out = m.cmp(dxil::Pred::INe, m.and_(m.lshr(word, m.and_(lane, m.u32(31))), m.u32(1)), m.u32(0));
      return true;
    }
    return fail("s" + std::to_string(f) + " used as a lane mask");
  }

  void set_mask(uint32_t r, Value bit) {
    s[r] = {SKind::Mask, bit};
    s[r].blk = m.current();
    // (The high half keeps which bit, plus one: mbcnt_hi reads it after the low half was
    // written again, f1197d90.)
    if (wave64 && r + 1 < s.size()) {
      s[r + 1] = {SKind::MaskHi, kNone, bit + 1};
      s[r + 1].blk = m.current();
    }
  }

  // A wave operation over a mask's bit (ballot, count, prefix count, any-true) made over the lanes
  // that ran where the console made the mask (block `blk`): its mask is a scalar made once, which
  // its code may read in a narrower region (CS_GenBlurArgs counts its ballot inside `if
  // (WaveIsFirstLane())`: picture-audit section 12). Only while such a region is open or its skip
  // edge waits at a join ahead; else, or where `blk` does not dominate this block, made here. One
  // per block, operation and bit, but not prefix counts (wave64's halves carry their own tags).
  std::map<std::tuple<uint32_t, Value, uint32_t>, Value> mask_ops;
  bool region_since(uint32_t blk) const {
    for (const Region& r : open) {
      if (r.from != kNone && dominates(blk, r.from)) return true;
    }
    for (const auto& [at, t] : targets) {
      if (at <= last_here) continue;
      for (const Edge& e : t.in) {
        if (e.cond != kNone && dominates(blk, e.from)) return true;
      }
    }
    return false;
  }
  template <class Make>
  Value over_mask_lanes(uint32_t blk, Value bit, uint32_t op, Make&& make) {
    const dxil::Block here = m.current();
    if (blk == kNone || blk == here || !m.terminated(blk) || !dominates(blk, here) || !region_since(blk)) return make();
    const auto key = std::make_tuple(blk, bit, op);
    const bool once = op != 136;
    if (const auto it = mask_ops.find(key); once && it != mask_ops.end()) return it->second;
    const uint32_t end = m.open_end(blk);
    m.at(blk);
    const Value r = make();
    m.close_end(blk, end);
    m.at(here);
    if (once) mask_ops.emplace(key, r);
    return r;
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
  // A bool as the back end keeps it in a VGPR across blocks (`v_cndmask_b32 v, 0, -1, c`): the
  // bit, where x is that select or a constant 0 / -1.
  bool bool_int(Value x, Value& c) {
    uint32_t k = 0;
    if (constant(x, k)) {
      if (k != 0 && k != 0xFFFFFFFFu) return false;
      c = m.boolean(k != 0);
      return true;
    }
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    uint32_t t = 0, f = 1;
    if (in.op != dxil::Op::Select || in.ops.size() != 3 || !constant(in.ops[1], t) || !constant(in.ops[2], f) || t != 0xFFFFFFFFu || f != 0) return false;
    c = in.ops[0];
    return true;
  }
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
  int assume(Value x, Value c, bool value, int depth = 0) const {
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
  // Whether x is true wherever c is: x is c, or a side of an and c is made of.
  bool implies(Value c, Value x, int depth = 0) const {
    if (c == x || assume(x, c, true) == 1) return true;
    if (depth > 6) return false;
    const auto it = parts_of.find(c);
    if (it == parts_of.end() || std::get<0>(it->second) != 'a') return false;
    return implies(std::get<1>(it->second), x, depth + 1) || implies(std::get<2>(it->second), x, depth + 1);
  }
  Value b_op(char op, Value a, Value b) {
    const Value r = op == 'a' ? b_and(a, b) : op == 'o' ? b_or(a, b) : b_xor(a, b);
    if (r != a && r != b && !m.is_constant(r) && !parts_of.count(r) && !not_of.count(r)) parts_of[r] = {op, a, b};
    return r;
  }
  Value any_true(Value bit) { return mark(m.dx_call(113, "waveAnyTrue", kNone, m.i1(), {m.i1()}, dxil::Attr::None, {bit}), true); }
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
    // VGPRs that hold a descriptor's dword or an address (v_mov_b32 of one: the back end's copy
    // across a join or a loop, read back with v_readfirstlane_b32), not a value.
    std::map<uint32_t, S> vcopy;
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
    bool jump = false;  // an else: `from` (the then side's end) jumps to the join, unconditional
    // The instruction that made it (an else's flip): what it changed is the else's start, not a
    // write inside it (after_step).
    size_t made_at = SIZE_MAX;
  };
  std::map<size_t, Target> targets;  // by code offset (dwords)
  std::set<size_t> branch_targets;   // every branch's target (the walk's `targets` drop theirs once met)
  // A descriptor the paths into a uniform join hold different ones of (Choice): each path's
  // resource, by the path's number.
  struct DescChoice {
    Value sel = kNone;
    std::vector<uint32_t> index;
  };
  std::vector<DescChoice> choices;
  std::vector<Region> open;          // regions whose skip edge has no block yet, innermost last
  uint32_t region_ids = 0;
  bool reachable = true;             // false after an unconditional branch, until a target
  std::vector<dxil::Block> idom;     // each block's immediate dominator (as the lift makes them)

  State capture() const { return {s, v, v_imm, scc, spills, vcopy}; }
  void restore(const State& st) {
    s = st.s;
    v = st.v;
    v_imm = st.v_imm;
    scc = st.scc;
    spills = st.spills;
    vcopy = st.vcopy;
  }
  size_t last_here = 0;  // the last instruction the walk met (for refusals that do not say)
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

  // The last `s_and vcc, exec, m` / `s_andn2 vcc, exec, m`: its result, m, its block, andn2.
  struct VccOf {
    Value result = kNone, kept = kNone;
    dxil::Block block = kNone;
    bool negated = false;
  } vcc_of;

  // If / else sides the back end's block placement swapped (scc0 / vccz on an if / else): in
  // DXC's IR the jump's side [mid, hi) came before the way on [lo, mid); unswap_ifs() puts it back.
  struct Swapped {
    size_t lo, mid, hi;
  };
  std::vector<Swapped> swapped_ifs;
  // The way on [from, x) of a branch to x is an if's side that ends in `s_branch j` past x (the
  // other side [x, j), then the join j): j, else 0.
  size_t else_join(size_t from, size_t x) const {
    size_t q = from, last = SIZE_MAX;
    while (q < x) {
      rd::Instruction y;
      if (rd::decode(code, q, y) != rd::DecodeStatus::Ok || !y.info) return 0;
      last = q;
      q += y.dwords;
    }
    if (q != x || last == SIZE_MAX) return 0;
    rd::Instruction y;
    if (rd::decode(code, last, y) != rd::DecodeStatus::Ok || !y.info || std::string_view(y.info->name) != "s_branch") return 0;
    const int64_t j = static_cast<int64_t>(x) + static_cast<int16_t>(y.field(Field::SIMM16));
    return j > static_cast<int64_t>(x) ? static_cast<size_t>(j) : 0;
  }
  void unswap_ifs() {
    if (swapped_ifs.empty()) return;
    std::vector<size_t> order(code.size() + 1);
    for (size_t k = 0; k < order.size(); ++k) order[k] = k;
    for (const Swapped& w : swapped_ifs) {
      const auto in = [&](size_t o) { return o >= w.lo && o < w.hi; };
      const auto first = std::find_if(order.begin(), order.end(), in);
      auto last = first;
      while (last != order.end() && in(*last)) ++last;
      if (std::find_if(last, order.end(), in) != order.end()) continue;  // not one stretch: left as it is
      std::stable_partition(first, last, [&](size_t o) { return o >= w.mid; });
    }
    std::vector<uint64_t> rank(order.size());
    for (size_t k = 0; k < order.size(); ++k) rank[order[k]] = k;
    for (dxil::Block b = 0; b < m.layout_count(); ++b) {
      const uint64_t key = m.layout_key(b);
      if (key < rank.size()) m.set_layout(b, rank[key]);
    }
  }

  // The innermost open region's skip edge goes to `join` (made now, or a code offset's block).
  void close_branch(Region& r, dxil::Block join) {
    const dxil::Block here = m.current();
    m.at(r.from);
    if (r.jump) m.br(join);
    else m.cond_br(r.cond, r.then, join);
    m.at(here);
  }

  // ---- if / else ----
  // LLVM's SI_ELSE where the then side saved nothing: `s_andn2 exec, saved, exec` right where the
  // then side ends, EXEC becoming the threads the if left out (lab3 ie1: DXC's `if (c) A else B`;
  // two ifs on c and !c keep a `v_cmpx` and an EXEC restore each, ie2). The IR's branch is
  // `br c, then, else`, the then side jumping to the join past the else.
  size_t else_flip_done = SIZE_MAX;  // the flip arrive() already took (the walk passes it over)
  size_t or_else_done = SIZE_MAX;  // an s_or_saveexec arrive() made the else at
  bool else_flip_at(size_t at, uint32_t& saved) const {
    rd::Instruction y;
    if (at >= code.size() || rd::decode(code, at, y) != rd::DecodeStatus::Ok || !y.info) return false;
    if (std::string_view(y.info->name) != (wave64 ? "s_andn2_b64" : "s_andn2_b32")) return false;
    if (y.field(Field::SDST) != kExecLo || y.field(Field::SSRC1) != kExecLo) return false;
    saved = y.field(Field::SSRC0);
    return saved < kVcc;
  }
  // SI_ELSE's other form at `at`: `s_or_saveexec D2, D` (D2: the then lanes, EXEC: both), vector
  // copies (a phi's, for both sides' lanes), `s_xor exec, exec, D2` (at `xor_at`; EXEC: the else
  // lanes). SI_IF wrote `s_and_saveexec D, c`, `s_xor D, exec, D` (D: the else lanes).
  bool or_else_at(size_t at, uint32_t& d2, uint32_t& d, size_t& xor_at, std::vector<std::pair<size_t, rd::Instruction>>& between) const {
    rd::Instruction y;
    const std::string width = wave64 ? "_b64" : "_b32";
    if (at >= code.size() || rd::decode(code, at, y) != rd::DecodeStatus::Ok || !y.info || y.info->name != "s_or_saveexec" + width) return false;
    d2 = y.field(Field::SDST);
    d = y.field(Field::SSRC0);
    if (d2 >= kVcc || d >= kVcc) return false;
    between.clear();
    for (size_t q = at + y.dwords; rd::decode(code, q, y) == rd::DecodeStatus::Ok && y.info && !targets.count(q); q += y.dwords) {
      const std::string_view n = y.info->name;
      if (n == "s_xor" + width) {
        xor_at = q;
        return y.field(Field::SDST) == kExecLo &&
               ((y.field(Field::SSRC0) == kExecLo && y.field(Field::SSRC1) == d2) || (y.field(Field::SSRC1) == kExecLo && y.field(Field::SSRC0) == d2));
      }
      const bool copy = (y.encoding == rd::Encoding::Vop1 || y.encoding == rd::Encoding::Vop2 || y.encoding == rd::Encoding::Vop3) &&
                        !(y.info->flags & rd::kSdst) && !n.starts_with("v_cmpx") && !n.starts_with("v_readlane") &&
                        !n.starts_with("v_readfirstlane") && !n.starts_with("v_writelane");
      if (!copy && n != "s_nop" && !n.starts_with("s_waitcnt")) return false;
      between.push_back({q, y});
    }
    return false;
  }
  // The else of that form: the then side (now) runs the copies with D2 its EXEC; the else (the
  // skipped threads, c false: D true) has D2 false.
  bool begin_or_else(Value c, const State& skipped, dxil::Block e, size_t or_at, uint32_t d2, size_t xor_at,
                     const std::vector<std::pair<size_t, rd::Instruction>>& between) {
    set_mask(d2, m.boolean(true));
    for (const auto& [q, z] : between) {
      const std::string_view n = z.info->name;
      if (n == "s_nop" || n.starts_with("s_waitcnt")) continue;
      if (!step(z, n, q)) return false;
    }
    if (!begin_else(c, skipped, e, xor_at)) return false;
    set_mask(d2, m.boolean(false));
    if (!open.empty()) {  // (not a write in the else: the then lanes' D2 stays true)
      open.back().dirty[d2] = false;
      if (wave64) open.back().dirty[d2 + 1] = false;
      open.back().made_at = or_at;
    }
    else_flip_done = xor_at;
    return true;
  }
  bool or_else_ok(Value c, const State& skipped, uint32_t d) const {
    bool k = true;
    return exec_true() && s[d].kind == SKind::Mask && known(s[d].v, k) && !k && skipped.s[d].kind == SKind::Mask &&
           assume(skipped.s[d].v, c, false) == 1;
  }
  // The flip makes exactly the else: on the then side (now) EXEC and the saved mask are true; on
  // the skipped threads' path the saved mask is true where c is false.
  bool else_ok(Value c, const State& skipped, uint32_t saved) const {
    bool k;
    if (!exec_true() || s[saved].kind != SKind::Mask || !known(s[saved].v, k) || !k) return false;
    return skipped.s[saved].kind == SKind::Mask && assume(skipped.s[saved].v, c, false) == 1;
  }
  // The else block `e` (the branch at `from` already goes there on !c): the skipped threads' path
  // goes on in it, a region whose skip edge is the then side's end (now). SI_ELSE's
  // `s_cbranch_execz` after the flip (at `flip`) names the join: the then side's end goes there,
  // as a skip edge does (the region is closed, as an s_cbranch_execz's is: a uniform jump may
  // still arrive past the else, and the back end's tail merging may share the else's end
  // with another else, 01680dd4). Without it (the back end removed a short else's skip), the
  // region stays open, joined where EXEC widens.
  bool begin_else(Value c, const State& skipped, dxil::Block e, size_t flip) {
    m.keep_block(e);
    Region r;
    r.from = m.current();
    r.skip = capture();
    r.jump = true;
    r.made_at = flip;
    r.then = e;
    r.id = ++region_ids;
    r.cond = b_not(c);
    // Scalar work may stand between the flip and the branch (654 compute programs: uniform
    // loads, shifts); every thread's wave runs it, so the then side's end runs it too, before
    // its edge to the join (the walk lifts it again in the else).
    size_t join = SIZE_MAX;
    bool closed = false;
    std::vector<std::pair<size_t, rd::Instruction>> between;
    if (rd::Instruction y; rd::decode(code, flip, y) == rd::DecodeStatus::Ok && y.info) {
      for (size_t q = flip + y.dwords;;) {
        rd::Instruction z;
        if (rd::decode(code, q, z) != rd::DecodeStatus::Ok || !z.info || (q != flip + y.dwords && targets.count(q))) break;
        const std::string_view n = z.info->name;
        if (n == "s_cbranch_execz") {
          const int64_t to = static_cast<int64_t>(q + z.dwords) + static_cast<int16_t>(z.field(Field::SIMM16));
          if (to > static_cast<int64_t>(q)) join = static_cast<size_t>(to);
          else if (is_end(static_cast<size_t>(to))) closed = true;  // back to an s_endpgm paths share
          break;
        }
        const bool scalar = z.encoding == rd::Encoding::Sop1 || z.encoding == rd::Encoding::Sop2 || z.encoding == rd::Encoding::Sopk ||
                            z.encoding == rd::Encoding::Sopc || z.encoding == rd::Encoding::Smem ||
                            (z.encoding == rd::Encoding::Sopp && (n == "s_nop" || n.starts_with("s_waitcnt") || n == "s_clause"));
        const auto is_exec = [&](Field f) {
          const uint32_t r = z.field(f);
          return z.has_field(f) && (r == kExecLo || r == kExecLo + 1);
        };
        if (!scalar || (z.info->flags & rd::kBranch) || is_exec(Field::SDST) || is_exec(Field::SSRC0) || is_exec(Field::SSRC1)) break;
        between.push_back({q, z});
        q += z.dwords;
      }
    }
    if (join != SIZE_MAX || closed) {
      for (const auto& [q, z] : between) {
        const std::string_view n = z.info->name;
        if (n == "s_nop" || n.starts_with("s_waitcnt") || n == "s_clause") continue;
        if (!step(z, n, q)) return false;
      }
      r.from = m.current();
      r.skip = capture();
    }
    if (join != SIZE_MAX) {
      targets[join].in.push_back({r.from, r.skip, r.cond, r.id});
      m.br(block_at(join));
      closed = true;
    } else if (closed) {
      m.br(end_block());
    }
    m.at(e);
    restore(skipped);
    for (size_t k = 0; k < s.size(); ++k) {
      if (s[k].kind != SKind::Mask) continue;
      const int a = assume(s[k].v, c, false);
      if (a >= 0) s[k].v = m.boolean(a == 1);
    }
    set_mask(kExecLo, m.boolean(true));
    scc = kNone;
    if (!closed) open.push_back(std::move(r));
    reachable = true;
    return true;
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
    Value path_number = kNone;  // (made for the first choice)
    const uint32_t merge_id = ++merges;
    // Heap descriptors this join made (the paths' descriptors -> what each register takes).
    std::map<std::vector<uint32_t>, std::vector<uint32_t>> heap_joined;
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
    // The same arithmetic of the same operands on every path (the back end copied DXC's one
    // instruction into each, e.g. a row's `shl x, 4` before a constant buffer load): made again
    // here (its operands, used on every path, are from before the paths split).
    const auto remade = [&](auto get) -> Value {
      const Value f = get(in[0].st);
      if (f == kNone) return kNone;
      const dxil::ValueInfo& vi = m.value(f);
      if (vi.kind != dxil::ValueKind::Inst) return kNone;
      const dxil::Inst first = m.inst(static_cast<uint32_t>(vi.bits));
      if (first.op != dxil::Op::Bin) return kNone;
      bool all_uniform = !divergent;
      for (const Edge& e : in) {
        const Value x = get(e.st);
        if (x == kNone || m.value(x).kind != dxil::ValueKind::Inst) return kNone;
        const dxil::Inst& o = m.inst(static_cast<uint32_t>(m.value(x).bits));
        if (o.op != first.op || o.code != first.code || o.aux != first.aux || o.ops != first.ops) return kNone;
        all_uniform = all_uniform && uniform(x);
      }
      const Value r = m.bin(static_cast<dxil::Bin>(first.code), first.ops[0], first.ops[1], first.aux);
      if (const auto it = shifted.find(f); it != shifted.end()) shifted[r] = it->second;
      return mark(r, all_uniform);
    };
    for (size_t r = 0; r < v.size(); ++r) {
      bool same = true, imm = true;
      for (const Edge& e : in) {
        same = same && e.st.v[r] == in[0].st.v[r];
        imm = imm && e.st.v_imm[r];
      }
      out.v_imm[r] = imm;
      if (same) continue;
      const auto get = [&](const State& st) { return st.v[r]; };
      const Value again = remade(get);
      // Two halves in the register on every path (a packed result, a pair of loaded halves):
      // DXC's phis are of the halves (lab9 br1.hlsl: a half4 through an if / else is four
      // `phi half`), the register's bits made again after them.
      bool two_halves = again == kNone;
      bool all_uniform = !divergent;
      for (const Edge& e : in) {
        const Value x = e.st.v[r];
        two_halves = two_halves && x != kNone && halves.count(x) && halves_hi.count(x);
        all_uniform = all_uniform && x != kNone && uniform(x);
      }
      if (two_halves) {
        const Value lo = phi(m.f16(), [&](const State& st) { return halves.at(st.v[r]); });
        const Value hi = phi(m.f16(), [&](const State& st) { return halves_hi.at(st.v[r]); });
        out.v[r] = half_pair(lo, hi, all_uniform);
        continue;
      }
      // Bools on every path (0 / -1, or a compare's bit made so): DXC's phi of i1, the back end's
      // v_cndmask 0, -1 at each path's end (a0f4005f).
      bool bools = again == kNone;
      bool some_select = false, some_kept = false;
      for (const Edge& e : in) {
        Value bit;
        uint32_t k;
        bools = bools && e.st.v[r] != kNone && bool_int(e.st.v[r], bit);
        some_select = some_select || (e.st.v[r] != kNone && !constant(e.st.v[r], k));
        some_kept = some_kept || (e.st.v[r] != kNone && kept_bools.count(e.st.v[r]));
      }
      // (Only at an if's join: where the paths are uniform branches, or more than two, the bool was
      // an int in the source; dc64c0aa went further. A bool kept so at an inner join stays one at
      // the outer joins it reaches: 152d7261.)
      if (bools && some_select && divergent && (in.size() == 2 || some_kept)) {
        const Value b = phi(m.i1(), [&](const State& st) { Value bit = kNone; bool_int(st.v[r], bit); return bit; });
        out.v[r] = mark(m.select(b, m.u32(0xFFFFFFFFu), m.u32(0)), uniform(b));
        kept_bools.insert(out.v[r]);
        continue;
      }
      out.v[r] = again != kNone ? again : phi(m.i32(), get);
      // (A pixel program's barycentrics joined with what a then arm wrote: lift_ps.cpp, joined.)
      if (p.stage == HwStage::Ps && again == kNone) {
        std::vector<Value> incoming;
        for (const Edge& e : in) incoming.push_back(e.st.v[r]);
        ps.joined(out.v[r], incoming);
      }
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
      if (same) {
        // (One mask made in other blocks on the paths: which lanes it is over is not known.)
        if (std::any_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].blk != first.blk; })) out.s[r].blk = kNone;
        continue;
      }
      if (values) {
        const auto get = [&](const State& st) { return st.s[r].v; };
        const Value again = remade(get);
        out.s[r] = {SKind::Value, again != kNone ? again : phi(m.i32(), get)};
        // Constants on every path (an S#'s words the path chose): kept for split_sampler.
        if (again == kNone) {
          ConstPhi cp{merge_id, {}};
          for (const Edge& e : in) {
            uint32_t k = 0;
            if (!constant(e.st.s[r].v, k)) break;
            cp.values.push_back(k);
          }
          if (cp.values.size() == in.size()) const_phis[out.s[r].v] = cp;
        }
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
          // (True inside, and the skip path's own value is true wherever c is: that value.)
          else if (t == 1 && f < 0 && implies(c, in[skip].st.s[r].v)) merged = in[skip].st.s[r].v;
        }
        out.s[r] = {SKind::Mask, merged != kNone ? merged : phi(m.i1(), [&](const State& st) { return st.s[r].v; })};
        out.s[r].blk = m.current();  // made at the join: over its lanes
      } else if (std::all_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].kind == SKind::CodeLo; })) {
        // Addresses in the code's tables the paths chose differently (`c ? tblA[i] : tblB[j]`, the
        // load merged after the join): the byte offset from the lowest table's start, read from
        // one array spanning the tables (b: the highest table's start).
        uint32_t lo_a = 0xFFFFFFFFu, hi_a = 0;
        for (const Edge& e : in) {
          lo_a = std::min(lo_a, e.st.s[r].a);
          hi_a = std::max(hi_a, std::max(e.st.s[r].a, e.st.s[r].b));
        }
        const Value off = phi(m.i32(), [&](const State& st) { return st.s[r].v == kNone ? m.u32(0) : st.s[r].v; });
        const Value at = phi(m.i32(), [&](const State& st) { return m.u32(st.s[r].a - lo_a); });
        out.s[r] = {SKind::CodeLo, mark(m.add(off, at), !divergent), lo_a, hi_a};
      } else if (!divergent && std::all_of(in.begin(), in.end(), [&](const Edge& e) {
                   return e.st.s[r].kind == SKind::Desc && e.st.s[r].b == first.b;
                 })) {
        // The back end merged the same access to different resources at the end of the paths
        // (tail merging after register allocation): the descriptor by the path (split back at the
        // access, split_access).
        std::vector<uint32_t> idx;
        for (const Edge& e : in) idx.push_back(e.st.s[r].a);
        // Heap descriptors loaded on the paths (each its own index, made there): of one kind, one
        // descriptor of the index's phi (DXC's `ResourceDescriptorHeap[c ? i : j]`); else each
        // index carried to the join (a phi, undefined on the other paths) for the split access.
        if (const auto done = heap_joined.find(idx); done != heap_joined.end()) {
          if (done->second.size() == 1) {
            out.s[r] = {SKind::Desc, kNone, done->second[0], first.b};
            continue;
          }
          idx = done->second;
        }
        const auto heap_of = [&](uint32_t i) -> const HeapDesc* { return is_heap(i) ? &heap[i - p.used.size()] : nullptr; };
        const dxil::Block join = m.current();
        bool one = true, carry = false;
        for (const uint32_t i : idx) {
          const HeapDesc* h = heap_of(i);
          const HeapDesc* h0 = heap_of(idx[0]);
          if (!h || !h0 || h->cls != h0->cls || h->kind != h0->kind || h->dwords != h0->dwords || h->waterfall != h0->waterfall || h->guessed) one = false;
          if (h && !dominates(h->block, join)) carry = true;
        }
        if (!heap_joined.count(idx) && (one || carry)) {
          const auto joined = [&](std::vector<size_t> on) {
            HeapDesc h = *heap_of(idx[on[0]]);
            h.index = phi(m.i32(), [&](const State& st) {
              for (const size_t k : on) {
                if (&st == &in[k].st) return heap_of(idx[k])->index;
              }
              return kNone;
            });
            h.shared = kNone;
            h.block = join;
            heap.push_back(h);
            return static_cast<uint32_t>(p.used.size() + heap.size() - 1);
          };
          if (one) {
            std::vector<size_t> all(idx.size());
            for (size_t k = 0; k < all.size(); ++k) all[k] = k;
            const uint32_t d = joined(all);
            heap_joined[idx] = {d};
            out.s[r] = {SKind::Desc, kNone, d, first.b};
            continue;
          }
          const std::vector<uint32_t> was = idx;
          for (size_t k = 0; k < idx.size(); ++k) {
            const HeapDesc* h = heap_of(was[k]);
            if (!h || dominates(h->block, join)) continue;
            std::vector<size_t> on;
            for (size_t j = 0; j < was.size(); ++j) {
              if (was[j] == was[k]) on.push_back(j);
            }
            if (on[0] != k) {
              idx[k] = idx[on[0]];
              continue;
            }
            idx[k] = joined(on);
          }
          heap_joined[was] = idx;
          heap_joined[idx] = idx;
        }
        if (path_number == kNone) {
          const uint32_t var = m.variable(m.i32());
          for (size_t k = 0; k < in.size(); ++k) m.write_before_end(in[k].from, var, m.u32(static_cast<uint32_t>(k)));
          path_number = mark(m.read(var), true);
        }
        size_t id = 0;
        for (; id < choices.size(); ++id) {
          if (choices[id].sel == path_number && choices[id].index == idx) break;
        }
        if (id == choices.size()) choices.push_back({path_number, idx});
        out.s[r] = {SKind::Choice, path_number, static_cast<uint32_t>(id), first.b};
      } else if (std::any_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].kind == SKind::MaskHi; }) &&
                 std::none_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].kind == SKind::Value; })) {
        out.s[r] = {SKind::MaskHi};
        out.s[r].blk = m.current();
      } else if (std::any_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].kind == SKind::MaskHi; }) &&
                 std::all_of(in.begin(), in.end(), [&](const Edge& e) {
                   const SKind k = e.st.s[r].kind;
                   return k == SKind::Value || k == SKind::MaskHi || k == SKind::Unknown || k == SKind::Mask;
                 })) {
        // A mask's high half on some paths, a value on others (the register reused): still the
        // mask's half, and the value (undefined on the mask's paths) for a read as data.
        const auto get = [&](const State& st) { return st.s[r].kind == SKind::Value ? st.s[r].v : kNone; };
        out.s[r] = {SKind::MaskHi, phi(m.i32(), get)};
        out.s[r].blk = m.current();
      } else if (std::any_of(in.begin(), in.end(), [&](const Edge& e) { return e.st.s[r].kind == SKind::Value; }) &&
                 std::all_of(in.begin(), in.end(), [&](const Edge& e) {
                   const SKind k = e.st.s[r].kind;
                   return k == SKind::Value || k == SKind::Desc || k == SKind::Choice || k == SKind::Unknown || k == SKind::Mask ||
                          k == SKind::FirstLane || k == SKind::RootLo || k == SKind::RootHi || k == SKind::TableLo ||
                          k == SKind::TableHi || k == SKind::Heap || k == SKind::CodeLo || k == SKind::CodeHi;
                 })) {
        // A value on some paths, no data on the others (a descriptor's word, one chosen by the
        // path, a lane mask or the first lane's number, an address, nothing known; a flag tested
        // after the join keeps those paths from reading it): the
        // source's variable undefined there (the back end reused the register). Undef on those.
        const auto get = [&](const State& st) { return st.s[r].kind == SKind::Value ? st.s[r].v : kNone; };
        out.s[r] = {SKind::Value, phi(m.i32(), get)};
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
    // Descriptor copies in VGPRs: kept where every path holds the same; heap descriptors of one
    // kind the paths hold different ones of: one descriptor of the index's phi (per lane where
    // the join is divergent: NonUniformResourceIndex, the back end's waterfall over it).
    out.vcopy.clear();
    for (const auto& [r, first] : in[0].st.vcopy) {
      bool all = true, same = true;
      for (const Edge& e : in) {
        const auto it = e.st.vcopy.find(r);
        if (it == e.st.vcopy.end() || e.st.v[r] != kNone) {
          all = false;
          break;
        }
        const S& x = it->second;
        same = same && x.kind == first.kind && x.v == first.v && x.a == first.a && x.b == first.b;
      }
      if (!all) continue;
      if (same) {
        out.vcopy[r] = first;
        continue;
      }
      std::vector<uint32_t> idx;
      bool heaps = true;
      for (const Edge& e : in) {
        const S& x = e.st.vcopy.at(r);
        if (x.kind != SKind::Desc || x.b != first.b || !is_heap(x.a)) heaps = false;
        idx.push_back(x.a);
      }
      if (!heaps) continue;
      const HeapDesc& h0 = heap[idx[0] - p.used.size()];
      bool one = true;
      for (const uint32_t i : idx) {
        const HeapDesc& h = heap[i - p.used.size()];
        if (h.cls != h0.cls || h.kind != h0.kind || h.dwords != h0.dwords || h.guessed) one = false;
      }
      if (!one) continue;
      const auto done = heap_joined.find(idx);
      uint32_t d = 0;
      if (done != heap_joined.end() && done->second.size() == 1) {
        d = done->second[0];
      } else {
        HeapDesc h = h0;
        h.index = phi(m.i32(), [&](const State& st) {
          const S* x = nullptr;
          for (size_t k = 0; k < in.size(); ++k) {
            if (&st == &in[k].st) x = &in[k].st.vcopy.at(r);
          }
          return x ? heap[x->a - p.used.size()].index : kNone;
        });
        h.waterfall = h.waterfall || divergent;
        h.shared = kNone;
        h.block = m.current();
        heap.push_back(h);
        d = static_cast<uint32_t>(p.used.size() + heap.size() - 1);
        heap_joined[idx] = {d};
      }
      out.vcopy[r] = {SKind::Desc, kNone, d, first.b};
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
    if (loop_headers.count(at) && !targets.count(at)) block_at(at);
    const auto it = targets.find(at);
    if (it == targets.end()) return true;
    Target t = std::move(it->second);
    targets.erase(it);
    // No path here: dead code (an else no thread runs, set_exec; a loop inside it).
    if (t.in.empty() && !reachable) {
      if (t.block != kNone) {
        m.at(t.block);
        m.unreachable();
      }
      return true;
    }
    // An outer region ends here (its skip edge arrives) while regions opened inside it are still
    // open: the back end widens EXEC once, for all of them (the outer's saved EXEC holds the
    // inner's threads), so they end here too, on the path that falls through.
    uint32_t outer = UINT32_MAX;
    for (const Edge& e : t.in) {
      if (e.cond != kNone) outer = std::min(outer, e.region);
    }
    if (reachable && outer != UINT32_MAX) {
      while (!open.empty() && open.back().id > outer) {
        if (!join_open_region()) return false;
      }
    }
    // A jump from before a region's split (a uniform branch under the narrowed EXEC, ahead of
    // the vector work) goes around the whole region: it ends here.
    while (reachable && !open.empty()) {
      bool around = false;
      for (const Edge& e : t.in) {
        around = around || (e.cond == kNone && !dominates(open.back().then, e.from) && dominates(e.from, open.back().from));
      }
      if (!around) break;
      if (!join_open_region()) return false;
    }
    // A path that ended with `s_branch J` forward inside regions it opened (a switch case's if /
    // else, its threads' EXEC widened once at J for all of them: 7b8b4e23), and code here entered
    // from before their split: that code is outside them. Their skipped threads go to J, as an
    // s_cbranch_execz to J would send them.
    // (Only in the last resort's layout: the dup hint's copy takes the others.)
    while (last_resort && !reachable && gone_to != SIZE_MAX && gone_to > at && !open.empty()) {
      bool around = false;
      for (const Edge& e : t.in) around = around || (e.cond == kNone && !dominates(open.back().then, e.from));
      if (!around) break;
      Region r = std::move(open.back());
      open.pop_back();
      const dxil::Block j = block_at(gone_to);
      targets[gone_to].in.push_back({r.from, r.skip, r.cond, r.id});
      close_branch(r, j);
    }
    for (const Edge& e : t.in) {
      for (const Region& r : open) {
        if (e.cond != kNone && r.id > e.region) return fail("a region still open where an outer one ends (dword " + std::to_string(at) + ")");
      }
      // Into an open region: only from inside it (else, lifted again: the jump takes its own copy).
      if (!open.empty() && e.cond == kNone && !dominates(open.back().then, e.from)) {
#pragma warning(suppress : 4996)
        if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) {
          for (const Region& r : open) {
            std::fprintf(stderr, "into region at %zu: reachable %d gone_to %zu; region %u from b%u then b%u jump %d made_at %zd; edge from b%u (dom from %d, in then %d)\n", at, reachable,
                         gone_to, r.id, r.from, r.then, r.jump, static_cast<ptrdiff_t>(r.made_at), e.from, dominates(e.from, r.from), dominates(r.then, e.from));
          }
        }
        if (hints && !hints->count({at, kDupHint})) {
          (*hints)[{at, kDupHint}] = 'd';
          retry = true;
        }
        return fail("a branch into a region (dword " + std::to_string(at) + ")");
      }
      if (!open.empty() && e.cond != kNone && e.region < open.back().id) return fail("a branch into a region (dword " + std::to_string(at) + ")");
    }
    // Uniform jumps from inside the then side to its else flip as well (an `if` in the then side
    // that skips the rest of it, 2bc9bdfc): they meet the then side's end first, in a block of
    // their own; the flip then makes the else as when the skip edge arrives alone (the else's
    // threads keep what they held at the split, not a phi with the then side's values).
    if (uint32_t saved; reachable && t.in.size() > 1 && !loop_headers.count(at) && else_flip_at(at, saved)) {
      size_t sk = SIZE_MAX;
      bool ok = true;
      for (size_t k = 0; k < t.in.size(); ++k) {
        if (t.in[k].cond == kNone) continue;
        ok = ok && sk == SIZE_MAX;
        sk = k;
      }
      ok = ok && sk != SIZE_MAX && m.current() != t.in[sk].from && dominates(t.in[sk].from, m.current());
      for (size_t k = 0; ok && k < t.in.size(); ++k) {
        ok = k == sk || (t.in[k].from != t.in[sk].from && dominates(t.in[sk].from, t.in[k].from));
      }
      if (ok) {
        const dxil::Block j = new_block(t.in[sk].from);
        m.set_layout(j, at);
        std::vector<Edge> in;
        for (size_t k = 0; k < t.in.size(); ++k) {
          if (k == sk) continue;
          m.retarget(t.in[k].from, t.block, j);
          in.push_back(std::move(t.in[k]));
        }
        in.push_back({m.current(), capture()});
        m.br(j);
        m.at(j);
        if (!merge(in)) return false;
        Edge keep = std::move(t.in[sk]);
        t.in.clear();
        t.in.push_back(std::move(keep));
      }
    }
    // A skipped if's threads arriving at the else flip (the then side's s_cbranch_execz goes
    // there): the block is the else, the then side goes on to the join past it.
    if (uint32_t saved; reachable && t.in.size() == 1 && t.in[0].cond != kNone && !loop_headers.count(at) &&
                        m.current() != t.in[0].from && dominates(t.in[0].from, m.current()) && else_flip_at(at, saved) &&
                        else_ok(t.in[0].cond, t.in[0].st, saved)) {
      idom[t.block] = t.in[0].from;
      if (!begin_else(t.in[0].cond, t.in[0].st, t.block, at)) return false;
      else_flip_done = at;
      return true;
    }
    // The same at SI_ELSE's other form (or_else_at; 03234ada).
    if (uint32_t d2, d; reachable && t.in.size() == 1 && t.in[0].cond != kNone && !loop_headers.count(at) && m.current() != t.in[0].from &&
                        dominates(t.in[0].from, m.current())) {
      size_t xor_at = 0;
      std::vector<std::pair<size_t, rd::Instruction>> between;
      if (or_else_at(at, d2, d, xor_at, between) && or_else_ok(t.in[0].cond, t.in[0].st, d)) {
        idom[t.block] = t.in[0].from;
        const Edge in = t.in[0];
        if (!begin_or_else(in.cond, in.st, t.block, at, d2, xor_at, between)) return false;
        or_else_done = at;
        return true;
      }
    }
    if (reachable) {
      t.in.push_back({m.current(), capture()});
      m.br(t.block);
    }
    m.at(t.block);
    reachable = true;
    gone_to = SIZE_MAX;
    if (loop_headers.count(at)) {
      bool region_ends = false;
      for (const Edge& e : t.in) region_ends = region_ends || e.cond != kNone;
      // A loop entered under a narrowed EXEC with no skip before it (the back end's `v_cmpx` then
      // the loop, its threads' `if` around it): the region opens at the loop, as an
      // s_cbranch_execz's would.
      bool narrowed = !region_ends;
      for (const Edge& e : t.in) {
        const S& x = e.st.s[kExecLo];
        bool k = false;
        narrowed = narrowed && x.kind == SKind::Mask && x.v == t.in[0].st.s[kExecLo].v && x.v != kNone && !(known(x.v, k) && k);
      }
      if (narrowed) {
        if (!merge(t.in)) return false;
        open.push_back(split());
        pos = at;
        const dxil::Block header = new_block(m.current());
        std::vector<Edge> one{{m.current(), capture()}};
        m.br(header);
        m.at(header);
        return enter_loop(at, one);
      }
      if (!region_ends) return enter_loop(at, t.in);
      // A region ends where a loop starts: the paths meet first (the loop's preheader), then
      // the header.
      if (!merge(t.in)) return false;
      const dxil::Block pre = m.current();
      pos = at;
      const dxil::Block header = new_block(pre);
      m.br(header);
      m.at(header);
      std::vector<Edge> one{{pre, capture()}};
      return enter_loop(at, one);
    }
    return merge(t.in);
  }

  // ---- loops (backward branches; uniform so far: the latch's condition is the same in every lane) ----
  // At a loop's header a register the same on every entering path is guessed to stay so; one
  // that differs, or one the loop changes (learned), becomes a variable each entering path and
  // the back edge write (a phi), the same in every lane where it is on every entering path. The
  // guesses are checked at the latch; wrong ones are learned (hints) and the program lifted again.
  struct LoopVar {
    uint32_t slot, var;
    dxil::Type type;
    bool uniform;
    uint8_t half = 0;  // a register's low (1) or high (2) half as a `phi half` (hint 'h')
  };
  struct Loop {
    dxil::Block header = kNone;
    std::vector<LoopVar> vars;
    State at_header;
  };
  std::unordered_set<size_t> loop_headers;  // code offsets a backward branch goes to
  std::map<size_t, size_t> tails;           // a back-edge tail above its loop's header: its start -> the header
  // NonUniformResourceIndex (the back end's waterfall loop): `readfirstlane sX, vI` and
  // `v_cmpx_eq exec, sX, vI` at the head, the descriptor's load and access, `s_andn2_wrexec sR, sR`
  // and `s_cbranch_execnz` back to the head. Per thread the body runs once, with its own index.
  std::set<size_t> waterfall_heads, waterfall_latches;
  // v_movrels / v_movreld (a local array in VGPRs, indexed by M0): every array's first register.
  std::set<uint32_t> movrel_bases;
  // The other waterfall: over a descriptor each lane holds in VGPRs (State::vcopy; per lane after a
  // divergent join): `readfirstlane sK+j, vI+j` for its dwords, `v_cmp_eq_u64` of the pairs, the
  // ands, `s_and_saveexec sR, sR`, the access, `s_xor exec, exec, sR`, `s_cbranch_execnz` back.
  // Per thread the body runs once, with its own descriptor (by the head: dwords, sK, vI, the
  // body's start).
  // The same loop over one index (dwords 1: `readfirstlane sK, vI`, `v_cmp_eq_u32`; the lane's
  // own index) or over a scalar (dwords 0: `s_cmp_eq_u32 sX, sX`, `s_cselect sR, exec, 0`; once),
  // as the back end makes it around an M0-indexed v_movrels / v_movreld.
  struct DescWaterfall {
    uint32_t dwords = 0, sk = 0, vi = 0;
    size_t body = 0;
  };
  std::map<size_t, DescWaterfall> desc_waterfalls;
  std::set<size_t> desc_waterfall_latches;
  // LLVM's atomic optimizer (AMDGPUAtomicOptimizer) of an atomic add / sub of a value every lane
  // has, at an address every lane has: `if (WaveIsFirstLane()) old = atomic(countbits(EXEC) * v)`,
  // then per lane `readfirstlane(old) + WavePrefixCountBits(true) * v` (the lab). Undone: no
  // region (every thread does its own atomic: the count is its one), the result read back.
  size_t atomic_end = 0;  // while in a head: where EXEC comes back
  // A pixel program's discard (LLVM's SI_KILL as the back end lowers it; docs/notes/decompile-ps.md):
  // `s_andn2 live, live, cond` (the lanes still live, the entry EXEC's copy, lose those that
  // discard: EXEC under v_cmpx or a region, or a compare's mask), then `s_cbranch_scc0` to the
  // early exit (no lane left: EXEC moves, `exp null done vm`, s_endpgm). DXIL discard(cond); a
  // thread that runs on is live, so the live mask stays true (the back end's `s_wqm t, live` and
  // `s_and exec, saved, t` after it give EXEC back as it was). `i`: past the branch.
  bool kill(const rd::Instruction& x, size_t& i, bool& matched) {
    matched = false;
    const uint32_t d = x.field(Field::SDST);
    if (x.field(Field::SSRC0) != d || !is_mask(d)) return true;
    bool live = false;
    if (!known(s[d].v, live) || !live) return true;
    rd::Instruction br;
    size_t j = i;
    if (rd::decode(code, j, br) != rd::DecodeStatus::Ok || !br.info || std::string_view(br.info->name) != "s_cbranch_scc0") return true;
    j += br.dwords;
    // The exit: only EXEC moves before `exp null` and s_endpgm.
    size_t q = static_cast<size_t>(static_cast<int64_t>(j) + static_cast<int16_t>(br.field(Field::SIMM16)));
    for (bool exported = false;;) {
      rd::Instruction y;
      if (q <= i || rd::decode(code, q, y) != rd::DecodeStatus::Ok || !y.info) return true;
      const std::string_view yn = y.info->name;
      q += y.dwords;
      if (yn == "s_endpgm") {
        if (!exported) return true;
        break;
      }
      if (yn == "exp" && y.field(Field::TGT) == 9 && !exported) exported = true;
      else if ((yn.starts_with("s_and_b") || yn.starts_with("s_mov_b")) && y.field(Field::SDST) == kExecLo && !exported) continue;
      else if (yn != "s_nop" && !yn.starts_with("s_waitcnt")) return true;
    }
    Value cond;
    if (!mask(x.field(Field::SSRC1), cond)) return false;
    m.dx_call(82, "discard", kNone, m.void_type(), {m.i1()}, dxil::Attr::None, {cond});
    set_mask(d, m.boolean(true));
    scc = kNone;
    i = j;
    matched = true;
    return true;
  }
  bool atomic_head(const rd::Instruction& x, size_t& i, bool& matched) {
    matched = false;
    if (x.encoding != rd::Encoding::Vopc) return true;
    const uint32_t f0 = x.field(Field::SRC0), f1 = 256 + x.field(Field::VSRC1);
    if (f0 >= s.size() || s[f0].kind != SKind::FirstLane || !lane_ids.contains(v[f1 - 256]) || !exec_true()) return true;
    rd::Instruction br;
    size_t j = i;
    if (rd::decode(code, j, br) != rd::DecodeStatus::Ok || !br.info || std::string_view(br.info->name) != "s_cbranch_execz") return true;
    j += br.dwords;
    const size_t end = static_cast<size_t>(static_cast<int64_t>(j) + static_cast<int16_t>(br.field(Field::SIMM16)));
    if (end <= j) return true;
    int atomics = 0;
    for (size_t q = j; q < end;) {
      rd::Instruction y;
      if (rd::decode(code, q, y) != rd::DecodeStatus::Ok || !y.info) return true;
      q += y.dwords;
      const std::string_view n = y.info->name;
      if (n.starts_with("buffer_atomic_add") || n.starts_with("buffer_atomic_sub")) {
        ++atomics;
        continue;
      }
      const bool ok = n.starts_with("s_bcnt1_i32") || n == "s_mul_i32" || n == "v_mul_u32_u24" || n == "v_mul_lo_u32" || n == "s_sub_i32" || n == "v_mov_b32" || n.starts_with("s_load_dword") ||
                      n == "s_mov_b32" || n == "s_nop" || n.starts_with("s_waitcnt") || n == "s_clause" ||
                      n.starts_with("s_buffer_load_dword") || n == "s_lshl_b32" || n == "s_add_i32" || n == "s_add_u32" || n == "s_addc_u32";
      if (!ok) return true;
    }
    rd::Instruction back;
    size_t q = end;
    if (atomics != 1 || rd::decode(code, q, back) != rd::DecodeStatus::Ok || !back.info) return true;
    const std::string_view bn = back.info->name;
    if (bn != (wave64 ? "s_mov_b64" : "s_mov_b32") || back.field(Field::SDST) != kExecLo) return true;
    matched = true;
    atomic_end = end;
    i = j;  // past the v_cmpx and the branch: every thread goes on
    return true;
  }
  std::map<size_t, Loop> loops;
  char hint(size_t at, uint32_t slot) const {
    if (!hints) return 0;
    const auto it = hints->find({at, slot});
    return it == hints->end() ? 0 : it->second;
  }
  bool learned = false;  // this latch found a wrong guess
  void learn(size_t at, uint32_t slot, char h) {
    // A guess only grows: kept -> phis of its halves -> a phi -> one that differs -> not held.
    const auto rank = [](char c) { return c == 'h' ? 1 : c == 'p' ? 2 : c == 'w' ? 3 : c == 'd' ? 4 : c == 'u' ? 5 : 0; };
#pragma warning(suppress : 4996)
    if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "learn at %zu slot %u: %c (had %c)\n", at, slot, h, hint(at, slot) ? hint(at, slot) : '-');
    if (hints && rank(h) > rank(hint(at, slot))) {
      (*hints)[{at, slot}] = h;
      retry = true;
    }
    learned = true;
    fail("a loop header's register " + std::to_string(slot) + (h == 'd' ? " differs between lanes" : h == 'p' ? " changed by the loop" : " not held there"));
  }
  bool enter_loop(size_t at, std::vector<Edge>& in) {
    if (in.empty()) return fail("a loop no path enters (dword " + std::to_string(at) + ")");
    for (const Edge& e : in) {
      if (e.cond != kNone) return fail("a loop's header where a region ends");
    }
    dxil::Block dom = in[0].from;
    for (const Edge& e : in) dom = common_dominator(dom, e.from);
    if (hints) {
      for (auto h = hints->lower_bound({at, kJoinDomHint}); h != hints->end() && h->first.first == at && h->first.second < kJoinDomHint + 0x10000; ++h) {
        dom = common_dominator(dom, h->first.second - kJoinDomHint);
      }
    }
    idom[m.current()] = dom;
    Loop& lp = loops[at];
    lp.header = m.current();
    lp.vars.clear();
    State out = in[0].st;
    const auto make = [&](uint32_t slot, dxil::Type t, auto get) -> Value {
      const uint32_t var = m.variable(t);
      bool uni = hint(at, slot) != 'd';
      for (const Edge& e : in) {
        const Value x = get(e.st);
        uni = uni && x != kNone && uniform(x);
        m.write_before_end(e.from, var, x == kNone ? m.undef(t) : x);
      }
      lp.vars.push_back({slot, var, t, uni});
      return mark(m.read(var), uni);
    };
    for (uint32_t r = 0; r < 256; ++r) {
      bool any = false, same = true, imm = true;
      for (const Edge& e : in) {
        any = any || e.st.v[r] != kNone;
        same = same && e.st.v[r] == in[0].st.v[r];
        imm = imm && e.st.v_imm[r];
      }
      const char h = hint(at, r);
      if (same && !h) {
        out.v_imm[r] = imm;
        continue;
      }
      out.v_imm[r] = false;
      // Halves the loop carries (hint 'h', learned at the latch): DXC's loop phis are of the
      // halves (f1216add: four `phi half` of a half4 sum), the low half's and, where every
      // entering path knows it too, the high half's; the register made again from them.
      if (any && h == 'h') {
        bool lo_all = true, hi_all = true, uni = true;
        for (const Edge& e : in) {
          Value lo = kNone, hi = kNone;
          lo_all = lo_all && known_halves(e.st.v[r], lo, hi);
          hi_all = hi_all && hi != kNone;
          uni = uni && e.st.v[r] != kNone && uniform(e.st.v[r]);
        }
        if (lo_all) {
          Value part[2] = {kNone, kNone};
          for (int k = 0; k < (hi_all ? 2 : 1); ++k) {
            const uint32_t var = m.variable(m.f16());
            for (const Edge& e : in) {
              Value lo = kNone, hi = kNone;
              known_halves(e.st.v[r], lo, hi);
              m.write_before_end(e.from, var, k ? hi : lo);
            }
            lp.vars.push_back({r, var, m.f16(), uni, static_cast<uint8_t>(k + 1)});
            part[k] = m.read(var);
          }
          out.v[r] = part[1] != kNone ? half_pair(part[0], part[1], uni) : half_reg(part[0], uni);
          continue;
        }
      }
      // (A phi no path into the loop holds: an array element the loop fills, from undef;
      // movrel_from_undef.)
      out.v[r] = (!any && h != 'p') || h == 'u' ? kNone : make(r, m.i32(), [&](const State& st) { return st.v[r]; });
      // (The hardware's barycentrics into a loop that writes the register: lift_ps.cpp, joined.)
      if (p.stage == HwStage::Ps && out.v[r] != kNone) {
        std::vector<Value> incoming;
        for (const Edge& e : in) incoming.push_back(e.st.v[r]);
        ps.joined(out.v[r], incoming);
      }
    }
    for (uint32_t r = 0; r < 128; ++r) {
      const uint32_t slot = 256 + r;
      const S& first = in[0].st.s[r];
      bool same = true, values = true, masks = true;
      for (const Edge& e : in) {
        const S& x = e.st.s[r];
        same = same && x.kind == first.kind && x.v == first.v && x.a == first.a && x.b == first.b;
        values = values && x.kind == SKind::Value;
        masks = masks && x.kind == SKind::Mask;
      }
      if (r == kExecLo || r == kExecHi) {
        bool k = false;
        if (!same || (r == kExecLo && (!masks || !known(first.v, k) || !k))) {
          std::string why;
          for (const auto& [h, h2] : tails) {
            if (h2 == at) why += " tail " + std::to_string(h);
          }
          for (const Edge& e : in) why += " from b" + std::to_string(e.from);
          return fail("a loop entered under a partial EXEC (not lifted yet; dword " + std::to_string(at) + why + ")");
        }
        continue;
      }
      const char h = hint(at, slot);
      if (same && !h) continue;
      if (h == 'u') out.s[r] = {SKind::Unknown};
      else if (h == 'w') {
        // Each way in's register as data (a mask: its ballot word, made at that way's end).
        const uint32_t var = m.variable(m.i32());
        const dxil::Block here = m.current();
        for (const Edge& e : in) {
          Value x = kNone;
          const S& y = e.st.s[r];
          if (y.kind == SKind::Value) x = y.v;
          else if (y.kind == SKind::Mask || y.kind == SKind::MaskHi) {
            const Value bit = y.kind == SKind::Mask ? y.v : y.a != 0 ? y.a - 1 : (r > 0 && e.st.s[r - 1].kind == SKind::Mask ? e.st.s[r - 1].v : kNone);
            if (bit != kNone) {
              const uint32_t t = m.open_end(e.from);
              m.at(e.from);
              const dxil::Type i = m.i32();
              const Value b = m.dx_call(116, "waveActiveBallot", kNone, m.named_struct("dx.types.fouri32", {i, i, i, i}), {m.i1()}, dxil::Attr::None, {bit});
              x = mark(m.extract(b, y.kind == SKind::Mask ? 0 : 1), true);
              m.close_end(e.from, t);
              m.at(here);
            }
          }
          m.write_before_end(e.from, var, x == kNone ? m.undef(m.i32()) : x);
        }
        lp.vars.push_back({slot, var, m.i32(), true});
        out.s[r] = {SKind::Value, mark(m.read(var), true)};
      } else if (values) out.s[r] = {SKind::Value, make(slot, m.i32(), [&](const State& st) { return st.s[r].v; })};
      else if (masks) {
        out.s[r] = {SKind::Mask, make(slot, m.i1(), [&](const State& st) { return st.s[r].v; })};
        out.s[r].blk = m.current();  // made at the loop's header: over its lanes
      }
      else if (!same) out.s[r] = {SKind::Unknown};
    }
    bool scc_known = true, scc_same = true;
    for (const Edge& e : in) {
      scc_known = scc_known && e.st.scc != kNone;
      scc_same = scc_same && e.st.scc == in[0].st.scc;
    }
    if (!scc_same || hint(at, 400)) out.scc = scc_known && hint(at, 400) != 'u' ? make(400, m.i1(), [&](const State& st) { return st.scc; }) : kNone;
    out.spills.clear();
    for (const auto& [key, first] : in[0].st.spills) {
      bool same = true, values = true;
      for (const Edge& e : in) {
        const auto it = e.st.spills.find(key);
        if (it == e.st.spills.end()) {
          same = values = false;
          break;
        }
        same = same && it->second.kind == first.kind && it->second.v == first.v && it->second.a == first.a && it->second.b == first.b;
        values = values && it->second.kind == SKind::Value;
      }
      const char h = hint(at, 1000 + key);
      if (h == 'u') continue;
      if (same && !h) out.spills[key] = first;
      else if (values) out.spills[key] = {SKind::Value, make(1000 + key, m.i32(), [&, k = key](const State& st) { return st.spills.at(k).v; })};
    }
    // Descriptor copies: kept where the ways in hold the same and the loop keeps it (else learned
    // 'u' at the latch: none at the header).
    out.vcopy.clear();
    for (const auto& [r, first] : in[0].st.vcopy) {
      if (hint(at, kVcopyHint + r) == 'u') continue;
      bool same = true;
      for (const Edge& e : in) {
        const auto it = e.st.vcopy.find(r);
        same = same && it != e.st.vcopy.end() && e.st.v[r] == kNone && it->second.kind == first.kind && it->second.v == first.v &&
               it->second.a == first.a && it->second.b == first.b;
      }
      if (same) out.vcopy[r] = first;
    }
    lp.at_header = out;
    restore(out);
    return true;
  }
  // The latch: a backward branch to `target` (taken where `c` is true; kNone: always).
  // `out`: the state on the way out (default: as at the latch).
  bool loop_back(size_t target, Value c, size_t next, const State* out = nullptr) {
    const auto it = loops.find(target);
    if (it == loops.end() || it->second.header == kNone) return fail("a backward branch to no loop header");
    Loop& lp = it->second;
    // A branch back from code the header does not dominate: the header is a join laid out before
    // one of its ways in (the back end's tail merge). Values made on the other ways in do not
    // reach this one: the join's dominator is learned with this way counted, and the program
    // lifted again (registers that differ here become the join's phis, as a loop's).
    if (!dominates(lp.header, m.current())) {
      const dxil::Block d = common_dominator(idom[lp.header], m.current());
      if (hints && !hints->count({target, kJoinDomHint + d})) {
        (*hints)[{target, kJoinDomHint + d}] = 'j';
        retry = true;
        return fail("a join laid out before one of its ways in (its dominator learned)");
      }
    }
    if (!open.empty() && dominates(lp.header, open.back().from)) return fail("a loop's latch inside a region");
    bool k = false;
    if (!known(s[kExecLo].v, k) || !k) return fail("a loop's latch under a partial EXEC");
    std::vector<std::pair<uint32_t, Value>> writes;
    learned = false;
    std::unordered_set<uint32_t> is_var;
    for (const LoopVar& lv : lp.vars) is_var.insert(lv.slot);
    for (const LoopVar& lv : lp.vars) {
      Value x = kNone;
      bool ok = true;
      if (lv.slot < 256) {
        x = v[lv.slot];
        if (lv.half) {
          // Its half on the back edge: a register without it there is a plain phi after all.
          Value lo = kNone, hi = kNone;
          if (!known_halves(x, lo, hi) || (lv.half == 2 && hi == kNone)) {
            learn(target, lv.slot, 'p');
            continue;
          }
          if (lv.uniform && !uniform(x)) learn(target, lv.slot, 'd');
          writes.push_back({lv.var, lv.half == 1 ? lo : hi});
          continue;
        }
      } else if (lv.slot < 400) {
        const S& r = s[lv.slot - 256];
        ok = r.kind == (lv.type == m.i1() ? SKind::Mask : SKind::Value);
        x = r.v;
      } else if (lv.slot == 400) {
        x = scc;
      } else {
        const auto sp = spills.find(lv.slot - 1000);
        ok = sp != spills.end() && sp->second.kind == SKind::Value;
        if (ok) x = sp->second.v;
      }
      if (!ok || x == kNone) learn(target, lv.slot, 'u');
      else if (lv.uniform && !uniform(x)) learn(target, lv.slot, 'd');
      writes.push_back({lv.var, x});
    }
    // Registers guessed to stay: the same on the back edge (a value or mask that changed: a phi;
    // anything else: not held at the header).
    const State& hd = lp.at_header;
    // (A register with a known low half both at the header and here, in a program with packed
    // halves: its halves, hint 'h'. Only there: elsewhere such a register may be DXC's uint of an
    // f32tof16, whose phi is the uint's.)
    for (uint32_t r = 0; r < 256; ++r) {
      if (!is_var.count(r) && hd.v[r] == kNone && movrel_from_undef(v[r])) {
        learn(target, r, 'p');  // (an array element the loop fills: movrel_from_undef)
        continue;
      }
      if (is_var.count(r) || hd.v[r] == kNone || v[r] == hd.v[r]) continue;
      Value lo = kNone, hi = kNone, lo2 = kNone, hi2 = kNone;
      const bool carried = seen_packed && known_halves(v[r], lo, hi) && known_halves(hd.v[r], lo2, hi2);
      learn(target, r, v[r] == kNone ? 'u' : carried ? 'h' : 'p');
    }
    for (uint32_t r = 0; r < 128; ++r) {
      const S& h = hd.s[r];
      if (is_var.count(256 + r) || h.kind == SKind::Unknown || r == kExecLo || r == kExecHi) continue;
      const S& x = s[r];
      if (x.kind == h.kind && x.v == h.v && x.a == h.a && x.b == h.b) continue;
      // A break mask: 0 on the way in (s_mov sB, 0), no lane on the way back.
      uint32_t c0 = 1;
      bool kx = true;
      if (h.kind == SKind::Value && x.kind == SKind::Mask && constant(h.v, c0) && known(x.v, kx) && (c0 == 0 ? !kx : c0 == 0xFFFFFFFFu && kx)) continue;
      // A lane mask on the way in, data on the way back (a ballot's words scanned one by one,
      // 0324b93f: the header's register is a word, the way in's mask read as data there): 'w'.
      // (Where the register was already found to differ between lanes: not held, as before.)
      const char had = hint(target, 256 + r);
      const bool word = (h.kind == SKind::Mask || h.kind == SKind::MaskHi) && x.kind == SKind::Value && had != 'd' && had != 'w';
      learn(target, 256 + r, word ? 'w' : (h.kind == SKind::Value || h.kind == SKind::Mask) && x.kind == h.kind ? 'p' : 'u');
    }
    if (!is_var.count(400) && hd.scc != kNone && scc != hd.scc) learn(target, 400, scc == kNone ? 'u' : 'p');
    for (const auto& [key, h] : hd.spills) {
      if (is_var.count(1000 + key)) continue;
      const auto sp = spills.find(key);
      if (sp != spills.end() && sp->second.kind == h.kind && sp->second.v == h.v && sp->second.a == h.a && sp->second.b == h.b) continue;
      learn(target, 1000 + key, sp != spills.end() && h.kind == SKind::Value && sp->second.kind == SKind::Value ? 'p' : 'u');
    }
    for (const auto& [r, h] : hd.vcopy) {
      const auto cp = vcopy.find(r);
      if (cp != vcopy.end() && v[r] == kNone && cp->second.kind == h.kind && cp->second.v == h.v && cp->second.a == h.a && cp->second.b == h.b) continue;
      learn(target, kVcopyHint + r, 'u');
    }
    if (learned) return false;
    for (const auto& [var, x] : writes) m.write(var, x);
    if (c == kNone) {
      m.br(lp.header);
      reachable = false;
      return true;
    }
    targets[next].in.push_back({m.current(), out ? *out : capture()});
    m.cond_br(c, lp.header, block_at(next));
    reachable = false;
    return true;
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
    // EXEC known empty: the back end's else of an if on a mask every running thread has (a saved
    // EXEC: 4efd015d, `s_and_saveexec s[2:3], s[0:1]`, then `s_andn2 exec, s[2:3], exec`), which
    // the s_cbranch_execz right after jumps over (branch()); or an `if` on a constant false mask
    // the back end kept (8a61f555, `s_and_saveexec s6, s7` of s7 = 0, no s_cbranch_execz): its
    // scalar code runs, its vector code changes nothing (the region's join keeps the old values).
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
      // On the skip path the region's condition is false (`s_xor sD, exec, sS` at the if: sD
      // is its complement, the skipped threads).
      if (ok && e != kNone) {
        const int a = assume(e, r.cond, false);
        if (a >= 0) e = m.boolean(a == 1);
      }
      restore(keep);
      bool k;
      if (!ok || (known(e, k) && !k)) break;  // they stay out (an inner region's end)
      if (!known(e, k)) {
        // Part of them: two narrowings with no vector work between (`v_cmpx a; s_mov sI, exec;
        // v_cmpx b`, one region on a && b) and the inner one's end (`s_mov exec, sI`: a). Where
        // the region's condition implies it, the paths join and EXEC stays narrowed to it.
        if (!implies(open.back().cond, e)) return fail("EXEC widened to part of a region's skipped threads");
        if (!join_open_region()) return false;
        break;
      }
      if (!join_open_region()) return false;
    }
    Value e;
    if (!compute(e)) return false;
    // SCC: whether any lane is left (a wave property); s_mov leaves it as it was.
    rd::Instruction y;
    size_t q = last_here;
    const bool move = rd::decode(code, q, y) == rd::DecodeStatus::Ok && y.info && std::string_view(y.info->name).starts_with("s_mov_b");
    if (!move) scc = kNone;
    return set_exec(e);
  }

  bool set_scalar(uint32_t r, Value val) {
    if (r == kNull) return true;
    if (r == kExecLo || r == kExecHi) return fail("a scalar value written to EXEC");
    if (r > kVcc + 1 && r != kM0) return fail("scalar destination " + std::to_string(r));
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
    if (is_heap(index)) return use_heap(index - p.used.size(), kind);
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
      if (raw_cbv.count(k)) raw_cbv_handles.insert(shared[k]);
      shared_at[k] = m.current();
    }
    return shared[k];
  }

  // A constant buffer's row: one load until something is written (DXC's loads are read-only
  // calls; a store between two keeps them apart), where the load dominates.
  Value cb_row(Value h, Value row) {
    const auto key = std::make_pair(h, row);
    if (const auto it = rows.find(key); it != rows.end() && dominates(it->second.first, m.current())) return it->second.second;
    // A table's constant buffer in the PC form (raw_cbv): the row's 16 bytes by a raw load.
    const Value r = raw_cbv_handles.count(h) ? m.raw_load(m.i32(), h, shift(dxil::Bin::Shl, row, m.u32(4)), 0xF, 4) : m.cbuffer_row(h, row);
    rows[key] = {m.current(), r};
    return r;
  }
  // A store, atomic or barrier: constant buffer rows are read again, and DXC annotates a
  // texture, sampler or UAV again at its next use (it reuses one only up to such a write).
  void wrote() {
    rows.clear();
    dims_calls.clear();
    for (HeapDesc& d : heap) d.shared = kNone;
    for (size_t k = 0; k < shared.size(); ++k) {
      if (info.resources[k].kind != static_cast<uint32_t>(dxil::ResourceKind::CBuffer)) shared[k] = kNone;
    }
  }

  // A heap descriptor's handle for this use: createHandleFromHeap and its annotateHandle, as DXC
  // writes them where the code uses it (a ByteAddressBuffer at each call; others shared until a
  // write, where the first dominates). Properties as for bound resources: the kind, the UAV bit;
  // a typed resource's elements f32 x 4 (not in the code).
  Value use_heap(size_t k, dxil::ResourceKind kind) {
    HeapDesc& d = heap[k];
    // One heap index used as two kinds (`Buffer<float> a = ResourceDescriptorHeap[i]` on one
    // path, `ByteAddressBuffer b = ResourceDescriptorHeap[i]` on another; the back end loads the
    // descriptor once): a handle of this use's kind, not shared. Samplers and resources never
    // mix (the heaps differ).
    const bool other = d.kind != static_cast<uint32_t>(kind);
    if (other && (d.kind == static_cast<uint32_t>(dxil::ResourceKind::Sampler) || kind == dxil::ResourceKind::Sampler)) {
      fail("a heap descriptor of kind " + std::to_string(d.kind) + " where the code accesses kind " + std::to_string(static_cast<int>(kind)));
      return kNone;
    }
    const bool raw = kind == dxil::ResourceKind::RawBuffer;
    if (!raw && !other && d.shared != kNone && dominates(d.shared_at, m.current())) return d.shared;
    uint32_t p0 = static_cast<uint32_t>(kind), p1 = 0;
    if (d.cls == 3) p0 |= 0x1000;  // UAV
    if (d.cls == 3 && pops) p0 |= 0x2000;  // rasterizer ordered (see pops)
    // A structured buffer's stride, a constant buffer's size: not in the code (the writer sets the
    // least its accesses need).
    if (kind == dxil::ResourceKind::StructuredBuffer || kind == dxil::ResourceKind::CBuffer) {
      p1 = dxil::Module::kSizeFromUses;
    } else if (!raw && kind != dxil::ResourceKind::Sampler) {
      p1 = 9 | (4u << 8);
    }
    // A per-lane index (NonUniformResourceIndex: the back end's waterfall loop).
    const Value h = m.heap_handle(d.index, d.cls == 1, d.waterfall || !uniform(d.index), p0, p1);
    if (!raw && !other) {
      d.shared = h;
      d.shared_at = m.current();
    }
    return h;
  }

  uint32_t kind_of(uint32_t index) {
    if (is_heap(index)) {
      if (heap[index - p.used.size()].kind == 0) fail("a heap descriptor the program's descriptor loads do not list, used by vector memory");
      return heap[index - p.used.size()].kind;
    }
    const LiftResource* r = psv_of(index);
    return r ? r->kind : 0;
  }

  // Every resource PSV0 lists, declared in its order (DXIL's ids), and their handles made at the
  // entry, the last first (as DXC lays them out).
  // A pixel program with rasterizer ordered views: the hardware's POPS (SPI_SHADER_PGM_RSRC2_PS
  // LOAD_COLLISION_WAVEID, bit 25: the SGPR after the primitive mask holds the collision wave id).
  // The back end waits for the overlapping waves before (`s_setreg HW_REG_POPS_PACKER`, a
  // `s_sleep` loop on src_pops_exiting_wave_id); DXIL has no wait, the UAVs are declared
  // rasterizer ordered. The id is lifted as "no overlap" (0), which folds the wait away.
  bool pops = false;
  // PSV0 resources (their index) the PC form reads as raw buffers (lift_raw_cbv), and their handles.
  std::set<size_t> raw_cbv;
  std::set<Value> raw_cbv_handles;
  LiftVsIo ms_io;  // a mesh program's interface (info.vs; the PC form's outputs left out: drop)
  bool declare_resources() {
    for (const LiftResource& r : info.resources) {
      dxil::Module::Resource d;
      d.space = r.space;
      d.reg = r.lo;
      d.kind = static_cast<dxil::ResourceKind>(r.kind);
      if (r.type == 1) {
        d.c = dxil::ResourceClass::Sampler;
        // A comparison sampler, as an earlier attempt learned from a compare sample.
        d.cmp = hints && hints->count({0, kSamplerCmpHint + static_cast<uint32_t>(&r - info.resources.data())}) != 0;
      } else if (r.type == 2 && form == LiftForm::Pc && lift_raw_cbv(p, r)) {
        // A table's constant buffer in the PC form: a ByteAddressBuffer (lift.h kLiftRawCbvSpace).
        d.c = dxil::ResourceClass::Srv;
        d.kind = dxil::ResourceKind::RawBuffer;
        d.space = r.space + kLiftRawCbvSpace;
        raw_cbv.insert(static_cast<size_t>(&r - info.resources.data()));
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
        } else if (r.kind == static_cast<uint32_t>(dxil::ResourceKind::RTAccelerationStructure) && r.type <= 5) {
          // A ray-tracing structure (decompile-rt.md): the PC form's RayQuery traces it.
        } else if (r.kind == 0 || r.kind > static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
          return fail("PSV0 resource kind " + std::to_string(r.kind));
        }
        // A typed resource's elements are not in the program (the descriptor's format converts): f32 x 4;
        // min16float x 4 where an earlier attempt met d16 accesses.
        if (hints && hints->count({0, kHalfHint + static_cast<uint32_t>(&r - info.resources.data())})) d.comp_type = 8;
        // A texture of 64-bit atomics: the PC form's uint64_t elements (SM 6.6); the console form's
        // uint2, which the Xbox extension XB_AtomicOp64b takes (dxc-xbox-extensions.md).
        if (hints && hints->count({0, kU32Hint + static_cast<uint32_t>(&r - info.resources.data())})) {
          d.comp_type = 5;
          d.comps = 1;
        }
        if (hints && hints->count({0, kU64Hint + static_cast<uint32_t>(&r - info.resources.data())})) {
          d.comp_type = form == LiftForm::Console ? 5 : 7;
          d.comps = form == LiftForm::Console ? 2 : 1;
        }
      } else {
        return fail("PSV0 resource type " + std::to_string(r.type));
      }
      if (d.c == dxil::ResourceClass::Uav) d.rov = pops;
      decl.push_back(m.declare_resource(d));
    }
    handle.assign(decl.size(), kNone);
    shared.assign(decl.size(), kNone);
    shared_at.assign(decl.size(), m.current());
    for (size_t k = decl.size(); k-- > 0;) handle[k] = m.resource_handle(decl[k]);
    // Constant buffers annotated once, right after the handles (before the system values).
    for (size_t k = decl.size(); k-- > 0;) {
      if (info.resources[k].kind != static_cast<uint32_t>(dxil::ResourceKind::CBuffer)) continue;
      shared[k] = m.annotate(handle[k], decl[k]);
      if (raw_cbv.count(k)) raw_cbv_handles.insert(shared[k]);
    }
    return true;
  }

  // ---- the program's start ----

  bool start() {
    if (p.stage != HwStage::Cs && p.stage != HwStage::Ps && p.stage != HwStage::Vs && p.stage != HwStage::Ms && p.stage != HwStage::Es &&
        p.stage != HwStage::Gs) {
      return fail(std::string("stage ") + hw_stage_name(p.stage) + " (compute, pixel, vertex, mesh, ES and GS only so far)");
    }
    wave64 = !p.wave32;
    if (p.stage == HwStage::Ps) {
      m.set_graphics(dxil::Stage::Pixel);
    } else if (p.stage == HwStage::Vs || p.stage == HwStage::Es) {
      // (An ES program is the vertex program of a pipeline with a geometry stage: its outputs go
      // to the ES-GS ring in LDS, ring_ds.)
      m.set_graphics(dxil::Stage::Vertex);
      if (!vs_declare(m, info.vs, vs, error)) return false;
    } else if (p.stage == HwStage::Gs) {
      // A geometry program (the GS half of the merged ES-GS stage): triangles in, triangle strips
      // out on stream 0 (every one of the game's), its most vertices the record's.
      if (p.gs_max_vertices == 0 || p.gs_max_vertices > 1024 || p.gs_vertex_dwords == 0 || p.gs_vertex_dwords > 128) {
        return fail("a geometry program without its stage data");
      }
      m.set_geometry(3, p.gs_max_vertices, 5);
      if (!vs_declare(m, info.vs, vs, error)) return false;
      gs_out.assign(p.gs_max_vertices, std::vector<Value>(p.gs_vertex_dwords, kNone));
    } else if (p.stage == HwStage::Ms) {
      // A mesh program (the NGG pipeline's PRS stage, mesh-shader mode; ms-scarlett.md): its
      // group of lanes, the record's most vertices and primitives; the vertex outputs are OSG1's,
      // as a vertex program's (read_vs_io).
      if (p.ms_threads == 0 || p.ms_threads > 128 || p.ms_max_vertices > 256 || p.ms_max_primitives > 256) return fail("a mesh program beyond D3D12's limits");
      if (p.ms_topology != 2 && p.ms_topology != 0) return fail("mesh topology " + std::to_string(p.ms_topology));
      // D3D12 caps a mesh shader's outputs at 32 KiB (the validator: 4 bytes an element's
      // component, times the most vertices rounded up to 32); the console's are larger. Lane n
      // writes vertex n and primitive n alone, so maxima past the lanes are never reached: where
      // the record's do not fit they come down to the lanes (and the counts with them,
      // mesh_counts).
      ms_io = info.vs;
      ms_io.drop.assign(ms_io.outputs.size(), false);
      uint32_t comps = 0;
      const auto count = [&] {
        comps = 0;
        for (size_t k = 0; k < ms_io.outputs.size(); ++k) {
          const LiftSig& o = ms_io.outputs[k];
          uint32_t lo = 0, hi = 3;
          if (!o.mask || ms_io.drop[k]) continue;
          while (!((o.mask >> lo) & 1u)) ++lo;
          while (!((o.mask >> hi) & 1u)) --hi;
          comps += hi - lo + 1;
        }
      };
      count();
      const auto bytes = [&](uint32_t verts) { return 4u * comps * ((verts + 31) / 32 * 32); };
      mesh_max_v = std::max<uint32_t>(p.ms_max_vertices, 1);
      mesh_max_p = std::max<uint32_t>(p.ms_max_primitives, 1);
      if (bytes(mesh_max_v) > 32768u && form == LiftForm::Pc) {  // (the console form keeps the record's)
        mesh_capped = mesh_max_v > p.ms_threads || mesh_max_p > p.ms_threads;
        mesh_max_v = std::min(mesh_max_v, p.ms_threads);
        mesh_max_p = std::min(mesh_max_p, p.ms_threads);
      }
      // Still over: the PC form leaves out the outputs no pixel program it can pair with reads
      // (the console's limit is larger; its form keeps them).
      // Only as many as it takes, the highest registers first.
      if (bytes(mesh_max_v) > 32768u && form == LiftForm::Pc) {
        std::vector<uint32_t> regs(ms_io.unread);
        std::sort(regs.rbegin(), regs.rend());
        for (const uint32_t r : regs) {
          if (bytes(mesh_max_v) <= 32768u) break;
          for (size_t k = 0; k < ms_io.outputs.size(); ++k) {
            if (ms_io.outputs[k].system_value == 0 && ms_io.outputs[k].reg == r) ms_io.drop[k] = true;
          }
          count();
        }
      }
      if (bytes(mesh_max_v) > 32768u && form == LiftForm::Pc) {
        return fail("a mesh program's outputs past D3D12's 32 KiB (" + std::to_string(comps) + " components, " + std::to_string(mesh_max_v) +
                    " vertices, " + std::to_string(p.ms_threads) + " lanes)");
      }
      m.set_mesh(p.ms_threads, 1, 1, mesh_max_v, mesh_max_p, 2);
      if (!vs_declare(m, ms_io, vs, error)) return false;
    } else {
      // The console's waves hold a group's threads in rows (lane = x + X y + X Y z, a quad four
      // lanes of a row); D3D12 groups more than one row deep into 2x2 quads, and AMD's driver
      // places their lanes so (the lab, 2026-12-13: numthreads(4, 8) puts threads 0, 1, 4, 5 in
      // lanes 0-3). Where the code reads lanes by their place (kLinearLanesHint), one row.
      linear_lanes = form == LiftForm::Pc && p.stage == HwStage::Cs && hints && hints->count({0, kLinearLanesHint});
      const uint32_t threads = p.cs_threads[0] * p.cs_threads[1] * p.cs_threads[2];
      if (linear_lanes) m.set_compute(threads, 1, 1, p.wave32 ? 32 : 64);
      else m.set_compute(p.cs_threads[0], p.cs_threads[1], p.cs_threads[2], p.wave32 ? 32 : 64);
    }
    // The console compiler takes wave32 from the front end's options, not WaveSize: the
    // GDK's `-D__XBOX_ENABLE_WAVE32=1` (gpu-overview.md, "Xbox shader compiler directive") is
    // `!xbox.compiler.options = !{!{!"__XBOX_ENABLE_WAVE32", !"1"}}` in the DXIL, read under the
    // console front end's triple, "dxil-ms-xb2" (bf7a876d).
    if (form == LiftForm::Console) {
      m.set_triple("dxil-ms-xb2");
      if (p.wave32) m.named_metadata("xbox.compiler.options", {m.md_node({m.md_string("__XBOX_ENABLE_WAVE32"), m.md_string("1")})});
    }
    pops = p.stage == HwStage::Ps && ((p.ps_rsrc2 >> 25) & 1) != 0;
    if (!declare_resources()) return false;
    if (pops) s[((p.ps_rsrc2 >> 1) & 31) + 1] = {SKind::Value, mark(m.u32(0), true)};
    // Every lane runs at the start: EXEC's bit is true.
    set_mask(kExecLo, m.boolean(true));
    // Root parameters: where each arrives (console_program.h, RootArrival).
    // (A mesh program's user data starts at s8, past its eight system SGPRs.)
    const uint32_t user_base = p.stage == HwStage::Ms || p.stage == HwStage::Es || p.stage == HwStage::Gs ? 8 : 0;
    // A merged ES or GS program's system SGPRs and the driver's user data (its ring table): s3's
    // lane counts and wave index, the ring offsets, all 0 (one vertex or primitive an invocation,
    // ring addresses from 0: ring_ds); the prologue's EXEC from them goes (merged_patches).
    if (p.stage == HwStage::Es || p.stage == HwStage::Gs) {
      for (uint32_t r = 0; r < user_base + 16 && r < kVcc; ++r) s[r] = {SKind::Value, mark(m.u32(0), true)};
    }
    for (RootArrival r : p.root_layout) {
      if (r.root == 4 || r.sgprs == 0) continue;
      r.user = static_cast<uint8_t>(r.user + user_base);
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
    if (p.stage == HwStage::Ps) return ps.begin(p, info, m, v, error);
    // A vertex program's inputs: system values and the fetch shader's attributes in VGPRs.
    if (p.stage == HwStage::Vs) return vs_inputs(m, info.vs, vs, v.data(), error);
    // A merged ES: the vertex id in v5, the instance in v8 (after the GS half's five VGPRs).
    if (p.stage == HwStage::Es) return vs_inputs(m, info.vs, vs, v.data(), error, 5, 8);
    if (p.stage == HwStage::Gs) {
      // v0, v1: the input vertices' ES-GS ring offsets in dwords, 16 bits each (vertices 0 and
      // 1, 2 and 3), v2 the primitive id, v3 the instance: vertex k at dword k * 0x1000 (ring_ds
      // reads its place back).
      v[0] = m.u32(kGsVertexDwords << 16);
      v[1] = m.u32(2 * kGsVertexDwords);
      v[2] = m.dx_call(108, "primitiveID", m.i32(), m.i32(), {}, dxil::Attr::ReadNone, {});
      v[3] = m.u32(0);
      v[4] = m.u32(0);
      return true;
    }
    if (p.stage == HwStage::Ms) {
      // s3 bits 24-27: the wave's index in the group; v5: the group's id times its size (the
      // most of lanes, vertices and primitives; translate.cpp's mesh entry). A lane is the
      // group's flat index within the console's wave (mesh_lane): the host's waves may differ.
      mesh_flat = m.flat_thread_id_in_group();
      s[3] = {SKind::Value, mark(m.shl(m.lshr(mesh_flat, m.u32(wave64 ? 6 : 5)), m.u32(24)), true)};
      const uint32_t stride = std::max({p.ms_threads, p.ms_max_vertices, p.ms_max_primitives});
      v[5] = mark(m.mul(m.group_id(0), m.u32(stride)), true);
      return true;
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
    if (linear_lanes) {
      // One row (kLinearLanesHint): x, y and z from the flat index, as the console's lanes hold them.
      const Value flat = m.thread_id_in_group(0);
      const uint32_t row = p.cs_threads[0], plane = p.cs_threads[0] * p.cs_threads[1];
      for (uint32_t axis = 0; axis <= tid && axis < 3; ++axis) {
        Value t = axis == 0 ? flat : m.bin(dxil::Bin::UDiv, flat, m.u32(axis == 1 ? row : plane));
        if (axis < 2) t = m.bin(dxil::Bin::URem, t, m.u32(p.cs_threads[axis]));
        v[axis] = tid_v[axis] = t;
      }
    } else {
      for (uint32_t axis = 0; axis <= tid && axis < 3; ++axis) v[axis] = tid_v[axis] = m.thread_id_in_group(axis);
    }
    // A group of one thread whose code still reads v0: SV_GroupIndex (the console compiler folds
    // SV_GroupThreadID to 0 there, not the flattened index; 300f1cf7's `if (index == 0)`).
    if (tid_v[0] != kNone && p.cs_threads[0] == 1 && p.cs_threads[1] == 1 && p.cs_threads[2] == 1) v[0] = tid_v[0] = m.flat_thread_id_in_group();
    // SV_DispatchThreadID: the console compiler writes it as group id * group size + thread id
    // (add() reads that back; 02421fab). Made here, as DXC has it, in axis order; unused ones go.
    // (One row: SV_DispatchThreadID is the row's, so the sum is made here.)
    for (uint32_t axis = 0; axis < 3; ++axis) {
      if (gid_v[axis] == kNone || tid_v[axis] == kNone) continue;
      dispatch_v[axis] = linear_lanes ? m.add(m.mul(gid_v[axis], m.u32(p.cs_threads[axis])), tid_v[axis]) : m.thread_id(axis);
    }
    dispatch_block = m.current();
    return true;
  }

  // A scalar register kept in a lane of a vector register (the console compiler's spills:
  // `v_writelane_b32 v128, s16, 0` ... `v_readlane_b32 s16, v128, 0`): the lane is a register of
  // its own. A lane chosen by a register is a wave operation (not lifted yet).
  bool spills_of(uint32_t vr) const {  // a register some v_writelane_b32 wrote
    for (const auto& [k, val] : spills) {
      if (k / 64 == vr) return true;
    }
    return false;
  }
  bool lane_spill(const rd::Instruction& x, std::string_view name) {
    const uint32_t lane_f = x.field(Field::SRC1);
    if (name == "v_readlane_b32" && lane_f < s.size() && s[lane_f].kind == SKind::FirstLane) {
      // The first running lane's value: as it is when every lane has it, else WaveReadLaneFirst.
      const uint32_t src = x.field(Field::SRC0), sd = x.field(Field::VDST);
      if (src < 256) return fail("v_readlane_b32 of a scalar operand");
      const Value a = v[src - 256];
      if (a == kNone) return fail("v" + std::to_string(src - 256) + " read before written");
      if (sd >= kVcc) return fail("v_readlane_b32 to s" + std::to_string(sd));
      const Value r = uniform(a) ? a : m.dx_call(118, "waveReadLaneFirst", m.i32(), m.i32(), {m.i32()}, dxil::Attr::None, {a});
      return set_scalar(sd, r);
    }
    // A lane a uniform register chooses: WaveReadLaneAt(x, i) (the console compiler reads the
    // lane straight from i: 7f2fc98b's loop over the wave's lanes).
    if (name == "v_readlane_b32" && lane_f < kVcc && s[lane_f].kind == SKind::Value && s[lane_f].v != kNone) {
      const uint32_t src = x.field(Field::SRC0), sd = x.field(Field::VDST);
      if (src < 256) return fail("v_readlane_b32 of a scalar operand");
      Value a = v[src - 256];
      if (spills_of(src - 256)) {
        // A register that is both a value and the store of scalars in some lanes (the coherent
        // walk's per-wave values, decompile-rt.md): each lane's word, the spilled lanes theirs.
        const Value lane_index = m.dx_call(111, "waveGetLaneIndex", kNone, m.i32(), {}, dxil::Attr::ReadOnly, {});
        Value per = a == kNone ? m.undef(m.i32()) : i32(a);
        for (const auto& [k, val] : spills) {
          if (k / 64 != src - 256) continue;
          if (val.kind != SKind::Value || val.v == kNone) return fail("v_readlane_b32 at a lane a register chooses of a spilled non-value");
          per = m.select(m.cmp(dxil::Pred::IEq, lane_index, m.u32(k % 64)), i32(val.v), per);
        }
        a = per;
      }
      if (a == kNone) return fail("v" + std::to_string(src - 256) + " read before written");
      if (sd >= kVcc) return fail("v_readlane_b32 to s" + std::to_string(sd));
      const Value r = m.dx_call(117, "waveReadLaneAt", m.i32(), m.i32(), {m.i32(), m.i32()}, dxil::Attr::None, {i32(a), i32(s[lane_f].v)});
      return set_scalar(sd, mark(r, true));
    }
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
      // The wave writes the lane whatever EXEC is: an open region's skipped threads have it too
      // when the register held the same at the split (a value from before the region).
      if (src < s.size()) {
        for (Region& r : open) {
          const S& h = r.skip.s[src];
          if (h.kind == val.kind && h.v == val.v && h.a == val.a && h.b == val.b) r.skip.spills[vd * 64 + lane] = val;
        }
      }
      return true;
    }
    const uint32_t src = x.field(Field::SRC0), sd = x.field(Field::VDST);
    if (src < 256) return fail("v_readlane_b32 of a scalar operand");
    const auto it = spills.find((src - 256) * 64 + lane);
    if (it == spills.end()) {
      // Not a spill: WaveReadLaneAt(x, lane) (the GDK's __XB_ReadLane gives the same code).
      const Value a = v[src - 256];
      if (a != kNone && !spills_of(src - 256)) {
        if (sd >= kVcc) return fail("v_readlane_b32 to s" + std::to_string(sd));
        const Value r = uniform(a) ? a : m.dx_call(117, "waveReadLaneAt", m.i32(), m.i32(), {m.i32(), m.i32()}, dxil::Attr::None, {a, m.u32(lane)});
        return set_scalar(sd, r);
      }
      return fail("v_readlane_b32 of a lane no v_writelane_b32 wrote");
    }
    if (sd >= kVcc) return fail("v_readlane_b32 to s" + std::to_string(sd));
    s[sd] = it->second;
    return true;
  }

  // x + y, or SV_DispatchThreadID's axis where that is what it adds up to.
  std::array<Value, 3> gid_v{kNone, kNone, kNone}, tid_v{kNone, kNone, kNone}, dispatch_v{kNone, kNone, kNone};
  dxil::Block dispatch_block = 0;  // where the program starts (SV_DispatchThreadID is made there)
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
    // The back end makes SV_DispatchThreadID at the program's start whatever reads it; a sum made
    // past the first block is the source's own `gid * n + gtid` where it is used (bc522914: after
    // a barrier; lab10 sv3.hlsl).
    for (int turn = 0; turn < 2 && m.current() == dispatch_block; ++turn, std::swap(x, y)) {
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

  // A structured buffer's byte offset (element * stride + c, as the console compiler makes it
  // from DXC's rawBufferLoad(element, c)) read back as the element and the byte in it: a constant
  // peeled off (an add; an or below the stride's lowest set bit, where the bits do not meet),
  // then the element from a shift or a multiply by the stride. Otherwise the code chose a place
  // inside an element (an array in the struct, sb[k].a[i]): the offset is what it added to the
  // constant's place in its element. `off` kNone: `imm` alone. `in_element`: the offset's
  // constant part; `dynamic`: it has a register part too.
  bool element_of(Value off, uint32_t imm, uint32_t stride, Value& element, Value& offset, uint32_t& in_element, bool& dynamic) {
    dynamic = false;
    uint32_t total = imm, c = 0;
    Value base = off, a, b;
    if (base != kNone && constant(base, c)) total += c, base = kNone;
    if (base != kNone) {
      if (bin_of(base, dxil::Bin::Add, a, b) && constant(b, c)) base = a, total += c;
      else if (bin_of(base, dxil::Bin::Add, a, b) && constant(a, c)) base = b, total += c;
      else if (bin_of(base, dxil::Bin::Or, a, b) && constant(b, c) && c < (stride & (0u - stride))) base = a, total += c;
      // x * stride (a multiply, or a shift where the stride is a power of two): x.
      const auto scaled = [&](Value v, Value& x) {
        Value p, q;
        uint32_t k = 0;
        const auto it = shifted.find(v);
        if (it != shifted.end() && it->second.second < 32 && (1u << it->second.second) == stride) x = it->second.first;
        else if (bin_of(v, dxil::Bin::Mul, p, q) && constant(q, k) && k == stride) x = p;
        else if (bin_of(v, dxil::Bin::Mul, p, q) && constant(p, k) && k == stride) x = q;
        else return false;
        return true;
      };
      Value rest = kNone;
      if (scaled(base, element)) {
      } else if (bin_of(base, dxil::Bin::Add, a, b) && (scaled(a, element) ? (rest = b, true) : scaled(b, element) ? (rest = a, true) : false)) {
        // element * stride + a place the code computed in the element (sb[k].a[i]: k * 96 +
        // (i * 12 + 48), 0037331f): DXC's rawBufferLoad(k, i * 12 + 48), whose sum the back end
        // makes (s_add_i32 where the lift's own add was s_add_u32).
        const uint32_t first = total / stride;
        in_element = total % stride;
        offset = in_element ? m.add(rest, m.u32(in_element)) : rest;
        if (first) element = m.add(element, m.u32(first));
        dynamic = true;
        return true;
      } else {
        element = m.u32(total / stride);
        in_element = total % stride;
        offset = in_element ? m.add(base, m.u32(in_element)) : base;
        dynamic = true;
        return true;
      }
    }
    const uint32_t first = total / stride;
    in_element = total % stride;
    offset = m.u32(in_element);
    element = base == kNone ? m.u32(first) : first ? m.add(element, m.u32(first)) : element;
    return true;
  }

  // ---- sine and cosine: the console compiler's range reduction read back ----
  // sin(x) and cos(x) become v_sin_f32 / v_cos_f32 of x in turns, reduced: t = x * (1 / 2pi),
  // r = t - trunc(t) (an fma of x, a mad, or a subtraction of t). DXC's constant factor is folded
  // into t's multiply (sin(x * pi / 180): x * 1/360; sin(x * 2pi): x, no multiply at all).
  Value peel(Value x) const {
    Value f;
    while (cast_of(x, dxil::Cast::Bitcast, f)) x = f;
    return x;
  }
  bool fconst(Value x, uint32_t& bits) const {
    x = peel(x);
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind == dxil::ValueKind::Float && m.type_of(x) == m.f32()) {
      bits = static_cast<uint32_t>(vi.bits);
      return true;
    }
    return constant(x, bits);
  }
  // A value below 256: a constant, a mask to a byte, a shift right by 24 or more, or the
  // unsigned min or max (or a select) of such values.
  bool fits_byte(Value x, int depth = 0) const {
    uint32_t c = 0;
    if (constant(x, c)) return c <= 0xFF;
    if (depth > 6) return false;
    Value a, b;
    if (bin_of(x, dxil::Bin::And, a, b)) return (constant(a, c) && c <= 0xFF) || (constant(b, c) && c <= 0xFF) || fits_byte(a, depth + 1) || fits_byte(b, depth + 1);
    if (bin_of(x, dxil::Bin::LShr, a, b)) return constant(b, c) && c >= 24 && c < 32;
    std::vector<Value> args;
    if (dx_args(x, 39, args) || dx_args(x, 40, args)) return args.size() == 2 && fits_byte(args[0], depth + 1) && fits_byte(args[1], depth + 1);
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    return in.op == dxil::Op::Select && in.ops.size() == 3 && fits_byte(in.ops[1], depth + 1) && fits_byte(in.ops[2], depth + 1);
  }
  // A value below 65536: below 256, f32tof16's bits, or a mask to 16 bits.
  bool below_65536(Value x) const {
    if (fits_byte(x)) return true;
    std::vector<Value> args;
    if (dx_args(x, 130, args)) return true;
    Value a, b;
    uint32_t c = 0;
    if (bin_of(x, dxil::Bin::And, a, b)) return (constant(a, c) && c <= 0xFFFFu) || (constant(b, c) && c <= 0xFFFFu);
    if (bin_of(x, dxil::Bin::LShr, a, b)) return (constant(b, c) && c >= 16 && c < 32) || (below_65536(a));
    return false;
  }
  // A value of 24 bits or fewer, as far as the back end can tell (AMDGPU's isU24, by known bits):
  // below 65536, a constant or a mask of 24 bits, a shift right by 8 or more, a thread's index in
  // its group, or a select of such values.
  bool fits_24(Value x, int depth = 0) const {
    uint32_t c = 0;
    if (constant(x, c)) return c <= 0xFFFFFFu;
    if (depth > 6) return false;
    if (below_65536(x)) return true;
    for (uint32_t axis = 0; axis < 3; ++axis) {
      if (tid_v[axis] != kNone && x == tid_v[axis]) return true;
    }
    Value a, b;
    if (bin_of(x, dxil::Bin::And, a, b)) {
      return (constant(a, c) && c <= 0xFFFFFFu) || (constant(b, c) && c <= 0xFFFFFFu) || fits_24(a, depth + 1) || fits_24(b, depth + 1);
    }
    if (bin_of(x, dxil::Bin::LShr, a, b)) return (constant(b, c) && c >= 8 && c < 32) || fits_24(a, depth + 1);
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    return in.op == dxil::Op::Select && in.ops.size() == 3 && fits_24(in.ops[1], depth + 1) && fits_24(in.ops[2], depth + 1);
  }
  // v_mul_u32_u24 / v_mad_u32_u24 (c kNone: the multiply alone): the low 24 bits of a and b.
  // Operands the back end can tell fit: the plain multiply it came from (it picks the 24-bit form
  // itself). Otherwise the source asked for it: __XB_MulU24 / __XB_MadU24 (e68e4cd9's hash: 1,055
  // compute programs have 24-bit multiplies, ours were v_mul_lo_u32), a constant operand second as
  // the source writes it (v * 12616645u); the PC form masks the operands to 24 bits.
  Value mul24(Value a, Value b, Value c) {
    if (fits_24(a) && fits_24(b)) return c == kNone ? m.mul(a, b) : add(m.mul(a, b), c);
    uint32_t k = 0;
    if (constant(a, k) && !constant(b, k)) std::swap(a, b);
    if (form == LiftForm::Console) return c == kNone ? xbox_call(kMulU24, m.i32(), {a, b}) : xbox_call(kMadU24, m.i32(), {a, b, c});
    const Value low = m.u32(0xFFFFFFu);
    const Value r = m.mul(fits_24(a) ? a : m.and_(a, low), fits_24(b) ? b : m.and_(b, low));
    return c == kNone ? r : m.add(r, c);
  }
  // v_mul_i32_i24 / v_mad_i32_i24: the same with the low 24 bits sign-extended (the source's
  // __XB_MulI24 / __XB_MadI24; the PC form sign-extends them).
  Value mul_i24(Value a, Value b, Value c) {
    uint32_t k = 0;
    if (constant(a, k) && !constant(b, k)) std::swap(a, b);
    if (form == LiftForm::Console) return c == kNone ? xbox_call(kMulI24, m.i32(), {a, b}) : xbox_call(kMadI24, m.i32(), {a, b, c});
    const auto sext24 = [&](Value v) { return m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::Shl, v, m.u32(8)), m.u32(8)); };
    const Value r = m.mul(sext24(a), sext24(b));
    return c == kNone ? r : m.add(r, c);
  }
  bool dx_args(Value x, uint32_t opcode, std::vector<Value>& args) const {
    const dxil::ValueInfo& vi = m.value(peel(x));
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    uint32_t c = 0;
    if (in.op != dxil::Op::Call || in.ops.size() < 2 || !constant(in.ops[1], c) || c != opcode) return false;
    args.assign(in.ops.begin() + 2, in.ops.end());
    return true;
  }
  // The angle `r` (in turns, reduced) is of.
  bool turns(Value r, Value& angle) {
    constexpr uint32_t kInv2Pi = 0x3e22f983u, kOne = 0x3f800000u;
    const auto mul_of = [&](Value v, Value& x, uint32_t& k) {
      Value a, b;
      if (!bin_of(peel(v), dxil::Bin::Mul, a, b)) return false;
      if (fconst(b, k)) x = peel(a);
      else if (fconst(a, k)) x = peel(b);
      else return false;
      return true;
    };
    const auto neg_of = [&](Value v, Value& out) {
      Value a, b;
      uint32_t z = 0;
      if (!bin_of(peel(v), dxil::Bin::Sub, a, b) || !fconst(a, z) || z != 0x80000000u) return false;
      out = b;
      return true;
    };
    const auto trunc_of = [&](Value v, Value& out) {  // Round_z
      std::vector<Value> g;
      if (!dx_args(v, 29, g) || g.size() != 1) return false;
      out = peel(g[0]);
      return true;
    };
    r = peel(r);
    Value x = kNone, t, n, tx, l, rr;
    uint32_t k = 0, k2 = 0;
    std::vector<Value> args;
    if (dx_args(r, 46, args) && args.size() == 3) {  // fma(x, k, -trunc(x * k))
      if (!neg_of(args[2], n) || !trunc_of(n, t)) return false;
      if (fconst(args[1], k)) x = peel(args[0]);
      else if (fconst(args[0], k)) x = peel(args[1]);
      else return false;
      if (!mul_of(t, tx, k2)) return false;
      Value nx;
      if (k2 == (k ^ 0x80000000u) && neg_of(tx, nx) && same(peel(nx), x)) {
        // fma(x, -k, -trunc(-x * k)): the turns of -x (the back end folded the sign into k).
        x = fneg(f32(x));
        k = k2;
      } else if (k2 != k || !same(tx, x)) {
        return false;
      }
    } else if (bin_of(r, dxil::Bin::Add, l, rr) && neg_of(rr, n) && trunc_of(n, t)) {  // mad: x * k + -trunc(x * k)
      if (!mul_of(l, x, k)) return false;
      if (!mul_of(t, tx, k2) || k2 != k || !same(tx, x)) return false;
    } else if (bin_of(r, dxil::Bin::Add, l, rr)) {  // t + trunc(-t) (the sign folded into the trunc's source)
      Value nt;
      if (!trunc_of(rr, nt) || !neg_of(nt, t) || !same(peel(t), peel(l))) return false;
      t = peel(t);
      if (!mul_of(t, x, k)) x = t, k = kOne;
    } else if (bin_of(r, dxil::Bin::Sub, l, rr)) {  // t - trunc(t)
      if (!trunc_of(rr, t) || !same(t, peel(l))) return false;
      if (!mul_of(t, x, k)) x = t, k = kOne;
    } else {
      return false;
    }
    if (m.type_of(x) != m.f32()) x = f32(x);
    if (k == kInv2Pi) {
      angle = x;
      return true;
    }
    // DXC's factor: a float whose product with 1 / 2pi rounds to k (any such one compiles the same).
    float inv, kf;
    std::memcpy(&inv, &kInv2Pi, 4);
    std::memcpy(&kf, &k, 4);
    const float guess = static_cast<float>(static_cast<double>(kf) / static_cast<double>(inv));
    uint32_t gb;
    std::memcpy(&gb, &guess, 4);
    for (uint32_t d = 0; d < 64; ++d) {
      const uint32_t cb = gb + ((d & 1) ? (d + 1) / 2 : 0u - d / 2);
      float c;
      std::memcpy(&c, &cb, 4);
      const volatile float product = c * inv;
      if (product == kf) {
        angle = m.bin(dxil::Bin::Mul, x, m.const_float(m.f32(), cb), dxil::kFastMath);
        return true;
      }
    }
    return false;
  }

  // ---- integer division: LLVM's expansion read back as the udiv / urem DXC wrote ----
  // The console compiler expands a 32-bit udiv or urem (LLVM's AMDGPUTargetLowering::LowerUDIVREM,
  // after Rodeheffer's "Software Integer Division"): z = cvt_u32(rcp_iflag(cvt_f32(y)) *
  // 0x4f7ffffe); z += mulhi(z, -y * z); q = mulhi(x, z); r = x - q * y; then twice: where
  // r >= y, q + 1 and r - y. Each step's value is a stand-in tagged with what it is (dead once
  // the last select gives the udiv or urem); a step used by anything else stops the lift.
  enum class Div : uint8_t { Rcp, Scaled, Z0, NegYZ, Hi, Z, Q0, QY, R0, Q0p1, R0mY, C1, Q1, R1, Q1p1, R1mY, C2, Magic, LaneLo, PrefixLo, AtomicOld, AtomicBase, SMagic, SMagicAdd, SShift, SSign, UMagicSub, UMagicHalf, UMagicAdd, UMagicShl };
  struct DivTag {
    Div step;
    Value x, y;  // x is kNone in the steps of 1 / y
    bool pol;    // a compare: true if its bit is r >= y, false if r < y
    uint32_t k = 0;  // Magic, SMagic...: the multiplier
    uint32_t sh = 0;   // SShift, SSign: the shift right
    bool add = false;  // SMagic...: x added to mulhs
  };
  std::unordered_map<Value, DivTag> div_tags;
  static const char* div_name(Div d) {
    static const char* const names[] = {"1/y",        "1/y scaled", "1/y as an integer", "-y*z", "mulhi(z, -y*z)", "z",
                                        "q",          "q*y",        "r",                 "q+1",  "r-y",            "r>=y",
                                        "refined q",  "refined r",  "refined q+1",       "refined r-y", "refined r>=y",
                                        "mulhi(x, magic)", "mbcnt_lo(-1, 0)", "mbcnt_lo(mask, 0)",
                                        "the first lane's atomic result", "the wave's atomic base",
                                        "mulhs(x, magic)", "mulhs(x, magic) + x", "a signed quotient's shift", "a signed quotient's sign",
                                        "x - mulhi(x, magic)", "(x - mulhi(x, magic)) >> 1", "a udiv's (x - t) / 2 + t", "mulhi(x, magic) << k"};
    return names[static_cast<int>(d)];
  }
  const DivTag* tag_of(Value x) const {
    const auto it = div_tags.find(x);
    return it == div_tags.end() ? nullptr : &it->second;
  }
  Value div_value(Div step, Value x, Value y, bool pol = true) {
    // A stand-in of the register's type, unique (the module does not merge instructions).
    const uint32_t k = 0xD1D00000u + static_cast<uint32_t>(step);
    const bool boolean = step == Div::C1 || step == Div::C2;
    const Value r = boolean ? m.cmp(dxil::Pred::IEq, y, m.u32(k)) : m.xor_(y, m.u32(k));
    div_tags[r] = {step, x, y, pol};
    return mark(r, uniform(y) && (x == kNone || uniform(x)));
  }
  bool cast_of(Value x, dxil::Cast c, Value& from) const {
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Cast || in.code != static_cast<uint8_t>(c)) return false;
    from = in.ops[0];
    return true;
  }
  // The same value, made twice (a root constant read again, the same arithmetic).
  bool same(Value a, Value b, int depth = 0) const {
    if (a == b) return true;
    uint32_t ca = 0, cb = 0;
    if (constant(a, ca) && constant(b, cb)) return ca == cb && m.type_of(a) == m.type_of(b);
    if (depth > 4) return false;
    const dxil::ValueInfo &va = m.value(a), &vb = m.value(b);
    if (va.kind != dxil::ValueKind::Inst || vb.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst &ia = m.inst(static_cast<uint32_t>(va.bits)), &ib = m.inst(static_cast<uint32_t>(vb.bits));
    if (ia.op != ib.op || ia.code != ib.code || ia.aux != ib.aux || ia.type != ib.type || ia.ops.size() != ib.ops.size()) return false;
    if (ia.op == dxil::Op::Extract) return ia.ops[1] == ib.ops[1] && same(ia.ops[0], ib.ops[0], depth + 1);
    // The half conversions (legacyF32ToF16, legacyF16ToF32: no memory, no lanes) of the same
    // operand: a v_fma_mix reads its f16 source again each time.
    if (ia.op == dxil::Op::Call) {
      uint32_t oa = 0, ob = 0;
      if (ia.ops.size() != 3 || ia.ops[0] != ib.ops[0] || !constant(ia.ops[1], oa) || !constant(ib.ops[1], ob) || oa != ob || (oa != 130 && oa != 131 && oa != 6)) return false;  // (and FAbs: a source's abs)
      return same(ia.ops[2], ib.ops[2], depth + 1);
    }
    if (ia.op != dxil::Op::Bin && ia.op != dxil::Op::Cast && ia.op != dxil::Op::Cmp) return false;
    for (size_t k = 0; k < ia.ops.size(); ++k) {
      if (!same(ia.ops[k], ib.ops[k], depth + 1)) return false;
    }
    return true;
  }
  bool negated(Value n, Value y) const {  // n is 0 - y, or ~(y - 1) where y is w + 1
    Value a, b, w, one;
    uint32_t c = 1;
    if (bin_of(n, dxil::Bin::Sub, a, b) && constant(a, c) && c == 0 && same(b, y)) return true;
    // (-c - w where y is w + c: the back end folded the constant; 162fa184's -2 - s66.)
    if (bin_of(n, dxil::Bin::Sub, a, b) && constant(a, c)) {
      Value w2, k2;
      uint32_t c2 = 0;
      if (bin_of(y, dxil::Bin::Add, w2, k2)) {
        if (!constant(k2, c2)) std::swap(w2, k2);
        if (constant(k2, c2) && c + c2 == 0 && same(w2, b)) return true;
      }
    }
    if (!bin_of(n, dxil::Bin::Xor, a, b)) return false;
    if (!constant(b, c)) std::swap(a, b);
    if (!constant(b, c) || c != 0xFFFFFFFFu || !bin_of(y, dxil::Bin::Add, w, one)) return false;
    if (!constant(one, c)) std::swap(w, one);
    return constant(one, c) && c == 1 && same(w, a);
  }
  // A step of the division a register holds; nullptr if none.
  // An image address a division's step holds (reads_tag leaves image addresses to the access).
  bool image_address(Value a, const std::string& nm) {
    const DivTag* t = tag_of(a);
    if (!t || t->step == Div::Rcp) return true;
    return fail(std::string("a division's ") + div_name(t->step) + " used by " + nm);
  }
  const DivTag* reg_tag(uint32_t f, bool vgpr) const {
    if (vgpr || f >= 256) {
      const uint32_t r = vgpr ? f : f - 256;
      return r < v.size() && v[r] != kNone ? tag_of(v[r]) : nullptr;
    }
    if (f < s.size() && (s[f].kind == SKind::Value || s[f].kind == SKind::Mask)) return tag_of(s[f].v);
    return nullptr;
  }
  // The first step of a division an instruction reads (its inputs: registers, VCC, SCC); 1 / y
  // only with `rcp_too` (it is a value of its own too: HLSL's 1.0 / float(u)).
  const DivTag* reads_tag(const rd::Instruction& x, bool rcp_too = false) const {
    const auto keep = [&](const DivTag* t) { return t && (rcp_too || t->step != Div::Rcp) ? t : nullptr; };
    // SDWA: each source a VGPR, or an SGPR where its S bit says (40d43392's v_cmp_ge_u32_sdwa).
    const bool sdwa = x.form == rd::Form::Sdwa;
    if (sdwa) {
      for (int k = 0; k < 2; ++k) {
        const Field fv = k == 0 ? Field::VSRC0 : Field::VSRC1, fs = k == 0 ? Field::S0 : Field::S1;
        if (!x.has_field(fv)) continue;
        const uint32_t r = x.field(fv);
        if (const DivTag* t = keep(reg_tag(x.has_field(fs) && x.field(fs) ? r : 256 + r, false))) return t;
      }
    }
    for (int k = 0; k < x.info->operand_count; ++k) {
      const rd::OperandInfo& o = x.info->operands[k];
      if (!(o.flags & rd::kIn)) continue;
      if (sdwa && (o.field == Field::VSRC0 || o.field == Field::VSRC1 || o.field == Field::SRC0 || o.field == Field::SRC1)) continue;
      if (o.type == rd::OperandType::OPR_SSRC_SPECIAL_SCC) {
        if (scc != kNone && keep(tag_of(scc))) return tag_of(scc);
        continue;
      }
      if (o.type == rd::OperandType::OPR_VCC) {
        if (const DivTag* t = keep(reg_tag(kVcc, false))) return t;
        continue;
      }
      if (o.flags & rd::kImplicit) continue;
      // A scalar load's data registers are written, not read.
      if (x.encoding == rd::Encoding::Smem && o.field == Field::SDATA && std::string_view(x.info->name).find("load") != std::string_view::npos) continue;
      // Registers only (not labels, immediates, counters).
      using T = rd::OperandType;
      const bool reg = o.type == T::OPR_SRC || o.type == T::OPR_SRC_NOLDS || o.type == T::OPR_SRC_VGPR || o.type == T::OPR_SREG ||
                       o.type == T::OPR_SREG_M0_INL || o.type == T::OPR_SREG_NONULL || o.type == T::OPR_SSRC ||
                       o.type == T::OPR_SSRC_LANESEL || o.type == T::OPR_SSRC_NOLDS || o.type == T::OPR_VGPR || o.type == T::OPR_VGPR_OR_LDS ||
                       o.type == T::OPR_SDST;
      if (!reg) continue;
      // (SBASE counts register pairs, SRSRC and SSAMP quads.)
      const uint32_t f = x.field(o.field) * (x.encoding == rd::Encoding::Smem && o.field == Field::SBASE ? 2
                                            : o.field == Field::SRSRC || o.field == Field::SSAMP ? 4 : 1);
      const bool vgpr = o.type == rd::OperandType::OPR_VGPR || (o.type == rd::OperandType::OPR_SRC_VGPR && f < 256);
      uint32_t n = std::max<uint32_t>(1, o.bits / 32);
      // A buffer access's address registers: the index, the offset, both, or none.
      if (x.encoding == rd::Encoding::Mubuf && o.field == Field::VADDR) n = (x.field(Field::IDXEN) != 0) + (x.field(Field::OFFEN) != 0);
      // A lane mask (v_cndmask_b32's, a carry in) is one register in wave32 (the table's operand
      // is wave64's pair: 1a76a95f's `v_cndmask_b32 v2, v3, v2, s1` with a division's z in s2).
      if (!wave64 && o.field == Field::SRC2 && o.bits == 64 && (std::string_view(x.info->name).ends_with("_b32") || std::string_view(x.info->name).ends_with("_u32"))) n = 1;
      // An image access's addresses: as many as its dimension and kind take (the table's operand
      // is the widest), checked where they are read (mimg, image_atomic: image_address).
      if (x.encoding == rd::Encoding::Mimg && o.field == Field::VADDR) continue;
      // An image access's addresses not in sequence (NSA): the first, then one field each.
      const bool nsa = x.encoding == rd::Encoding::Mimg && o.field == Field::VADDR && x.has_field(Field::NSA) && x.field(Field::NSA) != 0;
      static const Field kNsa[] = {Field::VADDRA, Field::VADDRB, Field::VADDRC, Field::VADDRD, Field::VADDRE, Field::VADDRF,
                                   Field::VADDRG, Field::VADDRH, Field::VADDRI, Field::VADDRJ, Field::VADDRK, Field::VADDRL};
      for (uint32_t j = 0; j < n; ++j) {
        const uint32_t r = nsa && j > 0 ? (j - 1 < 12 && x.has_field(kNsa[j - 1]) ? x.field(kNsa[j - 1]) : f) : f + j;
        if (const DivTag* t = keep(reg_tag(r, vgpr))) return t;
      }
    }
    return nullptr;
  }

  // The divisor d whose magic for a shift of p is K: K = ceil(2^p / d) (LLVM's
  // UnsignedDivisionByConstantInfo, no pre-shift, no add); 0 if none or not one only.
  static uint32_t magic_divisor(uint32_t k, uint32_t p) {
    if (k == 0) return 0;
    if (p > 63) return 0;
    const uint64_t two = 1ull << p;
    uint32_t found = 0;
    const uint64_t d0 = two / k;
    for (uint64_t d = d0 == 0 ? 1 : d0; d <= d0 + 1 && d < (1ull << 32); ++d) {
      if (d < 2) continue;
      const uint64_t ceil = (two + d - 1) / d;
      if (ceil != k) continue;
      if (found) return 0;
      found = static_cast<uint32_t>(d);
    }
    return found;
  }
  // LLVM's SignedDivisionByConstantInfo (Hacker's Delight): the multiplier and shift of d > 1.
  static void signed_magic(uint32_t d, uint32_t& mag, uint32_t& shift_out) {
    const uint32_t two31 = 0x80000000u, t = two31, anc = t - 1 - t % d;
    uint32_t p = 31, q1 = two31 / anc, r1 = two31 - q1 * anc, q2 = two31 / d, r2 = two31 - q2 * d, delta;
    do {
      ++p;
      q1 *= 2, r1 *= 2;
      if (r1 >= anc) ++q1, r1 -= anc;
      q2 *= 2, r2 *= 2;
      if (r2 >= d) ++q2, r2 -= d;
      delta = d - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    mag = q2 + 1;
    shift_out = p - 32;
  }
  // The divisor d > 1 whose signed magic is (k, sh) with x added where k is negative; 0 if none.
  static uint32_t signed_divisor(uint32_t k, uint32_t sh, bool add) {
    if (add != ((k >> 31) != 0) || sh > 31) return 0;
    const uint64_t eff = add ? (1ull << 32) + static_cast<int64_t>(static_cast<int32_t>(k)) : k;
    if (eff == 0) return 0;
    const uint64_t d0 = (1ull << (32 + sh)) / eff;
    for (uint64_t d = d0 > 2 ? d0 - 1 : 2; d <= d0 + 2 && d < two31_limit; ++d) {
      uint32_t mg = 0, s2 = 0;
      signed_magic(static_cast<uint32_t>(d), mg, s2);
      if (mg == k && s2 == sh) return static_cast<uint32_t>(d);
    }
    return 0;
  }
  static constexpr uint64_t two31_limit = 0x80000000ull;
  std::unordered_set<Value> lane_ids;  // WaveGetLaneIndex()'s values
  Value lane_index() {
    const Value r = mark(m.dx_call(111, "waveGetLaneIndex", kNone, m.i32(), {}, dxil::Attr::ReadOnly, {}), false);
    lane_ids.insert(r);
    return r;
  }
  std::unordered_set<Value> prefix_running;  // WavePrefixCountBits of a bit every running lane has
  // WaveActiveSum(x) and WavePrefixSum(x) the whole-wave sections made (wave_reduce, wave_scan), by
  // the result: x. The atomic optimizer of a value that differs between lanes adds the sum once
  // and gives each lane the first lane's result plus its prefix.
  std::unordered_map<Value, Value> wave_sums, wave_prefix_sums;
  // (blk: the block the mask was made in, over_mask_lanes.)
  Value prefix_bits(Value bit, uint32_t blk = kNone) {
    const Value r = over_mask_lanes(blk, bit, 136, [&] { return mark(m.dx_call(136, "wavePrefixOp", kNone, m.i32(), {m.i1()}, dxil::Attr::None, {bit}), false); });
    bool k = false;
    if (known(bit, k) && k) prefix_running.insert(r);
    return r;
  }
  // mbcnt_lo(-1, 0) [mbcnt_hi(-1, .)]: WaveGetLaneIndex(); of a lane mask (a ballot):
  // WavePrefixCountBits(b) (the GDK's __XB_MBCNT64(__XB_Ballot64(b)) gives the same code; the
  // lab). In wave64 the low half is a stand-in only the high half may read (the dead call goes).
  bool mbcnt(const rd::Instruction& x, std::string_view name) {
    if (x.encoding != rd::Encoding::Vop3 || x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP)) return false;
    const uint32_t f0 = x.field(Field::SRC0), vd = x.field(Field::VDST);
    // A merged ES or GS program's lane only places its vertex in the rings: one an invocation, 0.
    if ((p.stage == HwStage::Es || p.stage == HwStage::Gs) && f0 == 193) {
      v[vd] = m.u32(0);
      return true;
    }
    Value b;
    if (!source(x.field(Field::SRC1), x, b)) return false;
    if (name == "v_mbcnt_lo_u32_b32") {
      uint32_t c = 1;
      if (!constant(b, c) || c != 0) return false;
      Value r;
      if (f0 == 193) {
        r = p.stage == HwStage::Ms ? mesh_lane() : lane_index();
        if (wave64) div_tags[r] = {Div::LaneLo, kNone, r, true};
      } else if (is_mask(f0)) {
        r = prefix_bits(s[f0].v, s[f0].blk);
        if (wave64) div_tags[r] = {Div::PrefixLo, s[f0].v, r, true};
      } else {
        return false;
      }
      v[vd] = r;
      return true;
    }
    const DivTag* t = tag_of(b);
    if (!t) return false;
    if (t->step == Div::LaneLo && f0 == 193) {
      v[vd] = p.stage == HwStage::Ms ? mesh_lane() : lane_index();
      return true;
    }
    if (t->step == Div::PrefixLo && f0 >= 1 && f0 < s.size() && s[f0].kind == SKind::MaskHi && ((is_mask(f0 - 1) && s[f0 - 1].v == t->x) || s[f0].a == t->x + 1)) {
      v[vd] = prefix_bits(t->x, s[f0].blk != kNone ? s[f0].blk : is_mask(f0 - 1) ? s[f0 - 1].blk : kNone);
      return true;
    }
    return false;
  }

  // `handled`: the instruction was a step of a division (or its start, v_rcp_iflag_f32).
  bool division(const rd::Instruction& x, std::string_view name, bool& handled) {
    handled = false;
    // (A merged ES or GS program's lane is 0: mbcnt.)
    if ((p.stage == HwStage::Es || p.stage == HwStage::Gs) && name.starts_with("v_mbcnt")) {
      handled = true;
      return mbcnt(x, name) || fail(std::string(name));
    }
    const DivTag* used = reads_tag(x);
    const bool scale = !used && (name == "v_mul_f32" || name == "v_mul_legacy_f32") && reads_tag(x, true);
    // (v_rcp_f32 of an unsigned conversion: the same 1 / y, where the back end shared DXC's own
    // 1.0 / float(y) with the division's.)
    const bool rcp = name == "v_rcp_iflag_f32" || name == "v_rcp_f32";
    // A udiv by a constant (LLVM's BuildUDIV): mulhi(x, magic) >> s; the lane index (wave64):
    // mbcnt_hi(-1, mbcnt_lo(-1, 0)).
    const bool start = !used && (name == "v_mul_hi_u32" || name == "s_mul_hi_u32" || name == "v_mul_hi_i32" || name == "s_mul_hi_i32" ||
                                 name == "v_mbcnt_lo_u32_b32");
    // (A stand-in's own reads: mbcnt_hi of the low half.)
    if (!used && !scale && !rcp && !start) return true;
    // Copies keep the stand-in as it is (the usual paths copy what a register holds).
    if (name == "s_mov_b32" || name == "v_writelane_b32" || name == "v_readlane_b32") return true;
    // A refinement's compare made a lane mask (`s_cselect s, exec, 0` of its SCC): the bit itself,
    // its tag kept for the v_cndmask that selects with it (fa9d73b8).
    if (name == (wave64 ? "s_cselect_b64" : "s_cselect_b32") && x.field(Field::SSRC0) == kExecLo && x.field(Field::SSRC1) == 128) {
      const DivTag* ct = scc == kNone ? nullptr : tag_of(scc);
      if (ct && (ct->step == Div::C1 || ct->step == Div::C2) && x.field(Field::SDST) < kVcc) {
        handled = true;
        set_mask(x.field(Field::SDST), scc);
        return true;
      }
    }
    handled = true;
    const auto refuse = [&] {
      return fail(used ? std::string("a division's ") + div_name(used->step) + " used by " + std::string(name)
                       : std::string(name) + " not of an unsigned integer's conversion");
    };
    const bool salu = x.encoding == rd::Encoding::Sop2 || x.encoding == rd::Encoding::Sopc;
    const bool valu_op = x.encoding == rd::Encoding::Vop1 || x.encoding == rd::Encoding::Vop2 || x.encoding == rd::Encoding::Vop3 ||
                         x.encoding == rd::Encoding::Vopc;
    if (!salu && !valu_op) return refuse();
    // SDWA: a whole dword written; the stand-ins read whole (checked below, t).
    const bool sdwa = x.form == rd::Form::Sdwa;
    // (A compare in SDWA form writes a mask: no DST_SEL; 40d43392's r >= y of a 16-bit y.)
    const bool sdwa_cmp = sdwa && x.encoding == rd::Encoding::Vopc;
    if (valu_op && x.form != rd::Form::Plain && !(sdwa && (sdwa_cmp || (x.field(Field::DST_SEL) == 6 && x.field(Field::CLAMP) == 0)))) return refuse();
    if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::OMOD) || x.field(Field::CLAMP))) {
      if (!scale && !rcp) return refuse();
      handled = false;  // float arithmetic with 1 / y: the usual path
      return true;
    }
    const bool unary = x.encoding == rd::Encoding::Vop1 || rcp || name == "v_cvt_u32_f32" ||
                       name == "v_mov_b32" || name == "v_readfirstlane_b32";
    if (name == "v_mbcnt_lo_u32_b32" || name == "v_mbcnt_hi_u32_b32") return mbcnt(x, name) || refuse();
    if (name == "v_mad_u32_u24" && x.encoding == rd::Encoding::Vop3) {
      // The atomic optimizer's tail in one: prefix * v + base (the lane's own result).
      Value a3[3];
      if (!vop_sources(x, a3, 3)) return false;
      const DivTag* tb = tag_of(a3[2]);
      if (!tb || tb->step != Div::AtomicBase || tag_of(a3[0]) || tag_of(a3[1])) return refuse();
      // (The value the atomic added: the count, 1 per thread, times v.)
      Value y = tb->y, pa, pb;
      uint32_t one = 0;
      if (bin_of(y, dxil::Bin::Mul, pa, pb)) {
        if (constant(pa, one) && one == 1) y = pb;
        else if (constant(pb, one) && one == 1) y = pa;
      }
      // (v_mul_u32_u24's operand masked to 24 bits where the lifter could not tell it fits: the
      // same v, as the v_mad_u32_u24 reads it.)
      if (bin_of(y, dxil::Bin::And, pa, pb)) {
        if (constant(pb, one) && one == 0xFFFFFFu) y = pa;
        else if (constant(pa, one) && one == 0xFFFFFFu) y = pb;
      }
      // (The console form's: __XB_MulU24(v, 1).)
      std::vector<Value> mu;
      if (form == LiftForm::Console && dx_args(y, kMulU24.opcode, mu) && mu.size() == 2) {
        if (constant(mu[1], one) && one == 1) y = mu[0];
        else if (constant(mu[0], one) && one == 1) y = mu[1];
      }
      const bool ok = (prefix_running.contains(a3[0]) && same(a3[1], y)) || (prefix_running.contains(a3[1]) && same(a3[0], y));
      if (!ok) return fail(std::string("v_mad_u32_u24 of the atomic base, not its prefix times v") + (prefix_running.contains(a3[0]) || prefix_running.contains(a3[1]) ? "" : " (no prefix)"));
      v[x.field(Field::VDST)] = mark(tb->x, false);
      return true;
    }
    if (name == "v_lshl_add_u32") {
      // The same with v a power of two: (prefix << c) + base (InterlockedAdd(x, 4, old): 66681919).
      Value a3[3];
      if (!vop_sources(x, a3, 3)) return false;
      const DivTag* tb = tag_of(a3[2]);
      uint32_t c = 0, y = 0;
      if (!tb || tb->step != Div::AtomicBase || tag_of(a3[0]) || tag_of(a3[1]) || !constant(a3[1], c) || c > 31) return refuse();
      Value yv = tb->y, pa, pb;
      uint32_t one = 0;
      if (bin_of(yv, dxil::Bin::Mul, pa, pb)) {
        if (constant(pa, one) && one == 1) yv = pb;
        else if (constant(pb, one) && one == 1) yv = pa;
      }
      // (v: the running lanes' count shifted, `s_lshl_b32 (s_bcnt1 exec), c`: each lane's 1 << c.)
      uint32_t p1 = 0, p2 = 0;
      if (bin_of(yv, dxil::Bin::Shl, pa, pb) && constant(pa, p1) && constant(pb, p2) && p2 < 32) y = p1 << p2;
      else if (!constant(yv, y)) y = 0;
      if (!prefix_running.contains(a3[0]) || y != (1u << c)) {
        return fail("v_lshl_add_u32 of the atomic base, not its prefix times v" + std::string(prefix_running.contains(a3[0]) ? "" : " (no prefix)"));
      }
      v[x.field(Field::VDST)] = mark(tb->x, false);
      return true;
    }
    if (name == "v_bfe_u32" || name == "s_bfe_u32") {
      // Bits of a quotient by a constant (q & 1, q >> 1 of x / 3: the back end's bfe of the
      // mulhi): (x / d) >> (offset - s) & mask, s the mulhi's shift that gives a divisor.
      Value b3[3];
      uint32_t off = 0, w = 0;
      if (salu) {
        if (!source(x.field(Field::SSRC0), x, b3[0]) || !source(x.field(Field::SSRC1), x, b3[1])) return false;
        uint32_t pk = 0;
        if (!constant(b3[1], pk)) return refuse();
        off = pk & 31, w = (pk >> 16) & 127;
      } else {
        if (!vop_sources(x, b3, 3)) return false;
        if (!constant(b3[1], off) || !constant(b3[2], w)) return refuse();
        off &= 31, w &= 31;
      }
      const DivTag* tb = tag_of(b3[0]);
      if (!tb || tb->step != Div::Magic || w == 0 || tag_of(b3[1]) || (!salu && tag_of(b3[2]))) return refuse();
      for (int sh = static_cast<int>(off); sh >= 0; --sh) {
        const uint32_t d = magic_divisor(tb->k, 32 + static_cast<uint32_t>(sh));
        if (!d) continue;
        Value q = m.bin(dxil::Bin::UDiv, tb->x, m.u32(d));
        if (off > static_cast<uint32_t>(sh)) q = m.bin(dxil::Bin::LShr, q, m.u32(off - static_cast<uint32_t>(sh)));
        if (off + w < 32) q = m.and_(q, m.u32(w >= 32 ? 0xFFFFFFFFu : (1u << w) - 1));
        if (salu) scc = kNone;
        const Value r = mark(q, uniform(tb->x));
        if (salu) return set_scalar(x.field(Field::SDST), r);
        v[x.field(Field::VDST)] = r;
        return true;
      }
      return refuse();
    }
    Value a[2] = {kNone, kNone};
    if (salu) {
      if (!source(x.field(Field::SSRC0), x, a[0]) || !source(x.field(Field::SSRC1), x, a[1])) return false;
    } else if (!vop_sources(x, a, unary ? 1 : 2)) {
      return false;
    }
    const DivTag* t[2] = {tag_of(a[0]), unary ? nullptr : tag_of(a[1])};
    if (sdwa) {
      for (int k = 0; k < (unary ? 1 : 2); ++k) {
        Value raw;
        const uint32_t r = x.field(k == 0 ? Field::VSRC0 : Field::VSRC1), sgpr = x.field(k == 0 ? Field::S0 : Field::S1);
        if (!source(sgpr ? r : 256 + r, x, raw)) return false;
        if (tag_of(raw) && !t[k]) return refuse();  // a stand-in's part
      }
    }
    const auto write = [&](Value r) {
      if (salu) {
        if (name.starts_with("s_add") || name.starts_with("s_sub")) scc = kNone;
        return set_scalar(x.field(Field::SDST), r);
      }
      if (name == "v_readfirstlane_b32") return set_scalar(x.field(Field::VDST), r);
      v[x.field(Field::VDST)] = r;
      return true;
    };
    const auto is = [&](int k, Div d) { return t[k] && t[k]->step == d; };
    uint32_t c = 0;
    if (rcp) {
      // 1 / float(y) (the console compiler's reciprocal of an integer's conversion), as
      // v_rcp_f32 lifts; of an unsigned y also the first step of a division.
      const Value r = mark(i32(m.bin(dxil::Bin::SDiv, m.f32c(1.0f), f32(a[0]))), last_uniform);
      Value f = a[0], y;
      if (cast_of(f, dxil::Cast::Bitcast, y)) f = y;
      if (cast_of(f, dxil::Cast::UiToFp, y)) div_tags[r] = {Div::Rcp, kNone, y, true};
      return write(r);
    }
    if (name == "v_mul_f32" || name == "v_mul_legacy_f32") {
      for (int k = 0; k < 2; ++k) {
        if (is(k, Div::Rcp) && constant(a[1 - k], c) && c == 0x4f7ffffeu) return write(div_value(Div::Scaled, kNone, t[k]->y));
      }
      if (scale) {  // 1 / y in other arithmetic: the usual path
        handled = false;
        return true;
      }
      return refuse();
    }
    if (start) {  // mulhi(x, K)
      const bool sg = name.ends_with("_i32");
      for (int k = 0; k < 2; ++k) {
        uint32_t kk = 0;
        // (x constant too, a loop's counter on the first pass: K is the larger.)
        if (constant(a[k], kk) && (!constant(a[1 - k], c) || c < kk)) {
          const Value r = div_value(sg ? Div::SMagic : Div::Magic, a[1 - k], a[1 - k]);
          div_tags[r].k = kk;
          return write(r);
        }
      }
      handled = false;  // mulhi of two values: the usual path
      return true;
    }
    // A signed division by a constant (LLVM's BuildSDIV): q = mulhs(x, K) (+ x); q >>= s
    // (arithmetic); q + (q >> 31) (the sign bit, of q before or after the shift).
    if (t[0] && (t[0]->step == Div::SMagic || t[0]->step == Div::SMagicAdd || t[0]->step == Div::SShift || t[0]->step == Div::SSign) ||
        (!unary && t[1] && (t[1]->step == Div::SMagic || t[1]->step == Div::SMagicAdd || t[1]->step == Div::SShift || t[1]->step == Div::SSign))) {
      const auto put = [&](Div d, const DivTag& from, uint32_t shv) {
        const Value r = div_value(d, from.x, from.y);
        DivTag& nt = div_tags[r];
        nt.k = from.k;
        nt.add = from.add || d == Div::SMagicAdd;
        nt.sh = shv;
        if (salu) scc = kNone;
        return write(r);
      };
      const bool add_op = name == "v_add_nc_u32" || name == "s_add_i32" || name == "s_add_u32";
      if (add_op) {
        for (int k = 0; k < 2; ++k) {
          if (is(k, Div::SMagic) && !t[1 - k] && same(a[1 - k], t[k]->x)) return put(Div::SMagicAdd, *t[k], 0);
          const bool quot = is(k, Div::SShift) || is(k, Div::SMagic) || is(k, Div::SMagicAdd);
          if (quot && is(1 - k, Div::SSign) && same(t[0]->x, t[1]->x) && t[0]->k == t[1]->k) {
            const DivTag& q = *t[k];
            const uint32_t shv = q.step == Div::SShift ? q.sh : 0;
            const uint32_t d = signed_divisor(q.k, shv, q.add);
            if (!d) return fail("a signed division's mulhs by " + std::to_string(q.k) + " >> " + std::to_string(shv) + " (no divisor)");
            if (salu) scc = kNone;
            return write(mark(m.bin(dxil::Bin::SDiv, q.x, m.u32(d)), uniform(q.x)));
          }
        }
        return refuse();
      }
      const bool ashr = name == "v_ashrrev_i32" || name == "s_ashr_i32", lshr = name == "v_lshrrev_b32" || name == "s_lshr_b32";
      if (ashr || lshr) {
        const int val = name.starts_with("s_") ? 0 : 1;
        uint32_t shv = 0;
        if (!t[val] || t[1 - val] || !constant(a[1 - val], shv) || shv > 31) return refuse();
        if (ashr && (is(val, Div::SMagic) || is(val, Div::SMagicAdd))) return put(Div::SShift, *t[val], shv);
        if (lshr && shv == 31 && (is(val, Div::SMagic) || is(val, Div::SMagicAdd) || is(val, Div::SShift))) return put(Div::SSign, *t[val], 0);
      }
      return refuse();
    }
    // An unsigned division by a constant whose magic takes 33 bits (LLVM's BuildUDIV, IsAdd):
    // t = mulhi(x, K); q = (((x - t) >> 1) + t) >> (s - 1); 2046564d's x / 25. And a quotient
    // shifted left (q << k: the back end's mulhi << (k - s) & -(1 << k); 24a0672e's (x / 3) * 4).
    {
      const auto put_u = [&](Div d, const DivTag& from, uint32_t shv) {
        const Value r = div_value(d, from.x, from.y);
        DivTag& nt = div_tags[r];
        nt.k = from.k;
        nt.sh = shv;
        if (salu) scc = kNone;
        return write(r);
      };
      if ((name == "v_sub_nc_u32" || name == "v_subrev_nc_u32") && !salu) {
        const int k = name == "v_sub_nc_u32" ? 1 : 0;  // the operand that is t
        if (is(k, Div::Magic) && !t[1 - k] && same(a[1 - k], t[k]->x)) return put_u(Div::UMagicSub, *t[k], 0);
      }
      if (name == "v_lshrrev_b32" && is(1, Div::UMagicSub) && !t[0] && constant(a[0], c) && c == 1) return put_u(Div::UMagicHalf, *t[1], 0);
      if (name == "v_add_nc_u32") {
        for (int k = 0; k < 2; ++k) {
          if (is(k, Div::UMagicHalf) && is(1 - k, Div::Magic) && same(t[0]->x, t[1]->x) && t[0]->k == t[1]->k) return put_u(Div::UMagicAdd, *t[k], 0);
        }
      }
      uint32_t shv = 0;
      if ((name == "v_lshrrev_b32" || name == "s_lshr_b32") && is(name == "s_lshr_b32" ? 0 : 1, Div::UMagicAdd)) {
        const int val = name == "s_lshr_b32" ? 0 : 1;
        if (t[1 - val] || !constant(a[1 - val], shv) || shv > 30) return refuse();
        // q = floor(x * (2^32 + K) / 2^(33 + shv)): the divisor whose quotient that is for every x.
        const uint32_t K = t[val]->k, pw = 33 + shv;
        const auto quot = [&](uint64_t xv) {
          const uint64_t th = (xv * K) >> 32;
          return (((xv - th) >> 1) + th) >> shv;
        };
        uint32_t d = 0;
        const double est = std::ldexp(1.0, static_cast<int>(pw)) / (4294967296.0 + K);
        for (int64_t cand = static_cast<int64_t>(est) - 1; cand <= static_cast<int64_t>(est) + 2 && !d; ++cand) {
          if (cand < 2 || cand > 0xFFFFFFFFll) continue;
          const uint64_t dc = static_cast<uint64_t>(cand);
          bool ok = true;
          for (const uint64_t xv : {0ull, 1ull, dc - 1, dc, dc + 1, 2 * dc - 1, 2 * dc, 0x7FFFFFFFull, 0x80000000ull, 0xFFFFFFFEull, 0xFFFFFFFFull,
                                    0xFFFFFFFFull / dc * dc, 0xFFFFFFFFull / dc * dc - 1, 123456789ull, 3000000000ull}) {
            if (xv <= 0xFFFFFFFFull && quot(xv) != xv / dc) ok = false;
          }
          if (ok) d = static_cast<uint32_t>(dc);
        }
        if (!d) return fail("a udiv's mulhi by " + std::to_string(K) + " (add form) >> " + std::to_string(shv) + " (no divisor)");
        if (salu) scc = kNone;
        return write(mark(m.bin(dxil::Bin::UDiv, t[val]->x, m.u32(d)), uniform(t[val]->x)));
      }
      if (name == "v_lshlrev_b32" && is(1, Div::Magic) && !t[0] && constant(a[0], shv) && shv < 31) return put_u(Div::UMagicShl, *t[1], shv);
      if (name == "v_and_b32" || name == "s_and_b32") {
        for (int k = 0; k < 2; ++k) {
          uint32_t mk = 0;
          if (!is(k, Div::UMagicShl) || t[1 - k] || !constant(a[1 - k], mk)) continue;
          // mask -(1 << K): q << K, the quotient's shift K - (the left shift).
          const uint32_t K2 = static_cast<uint32_t>(std::countr_zero(mk));
          if (K2 >= 32 || mk != (0xFFFFFFFFu << K2) || K2 <= t[k]->sh) return refuse();
          const uint32_t sv = K2 - t[k]->sh;
          const uint32_t d = magic_divisor(t[k]->k, 32 + sv);
          if (!d) return fail("a udiv's mulhi by " + std::to_string(t[k]->k) + " >> " + std::to_string(sv) + " << " + std::to_string(K2) + " (no divisor)");
          if (salu) scc = kNone;
          const Value q = m.bin(dxil::Bin::UDiv, t[k]->x, m.u32(d));
          return write(mark(m.bin(dxil::Bin::Shl, q, m.u32(K2)), uniform(t[k]->x)));
        }
      }
    }
    if (name == "v_lshrrev_b32" || name == "s_lshr_b32") {
      const int val = name == "s_lshr_b32" ? 0 : 1;
      uint32_t sh = 0;
      if (!is(val, Div::Magic) || t[1 - val] || !constant(a[1 - val], sh) || sh > 31) return refuse();
      const uint32_t d = magic_divisor(t[val]->k, 32 + sh);
      if (!d) return fail(std::string("a udiv's mulhi by ") + std::to_string(t[val]->k) + " >> " + std::to_string(sh) + " (no divisor)");
      if (salu) scc = kNone;
      return write(mark(m.bin(dxil::Bin::UDiv, t[val]->x, m.u32(d)), uniform(t[val]->x)));
    }
    if (name == "v_cvt_u32_f32") return is(0, Div::Scaled) ? write(div_value(Div::Z0, kNone, t[0]->y)) : refuse();
    // The atomic optimizer's tail (atomic_head): the first lane's result read by all, plus the
    // lane's place among the running lanes times the value: the lane's own atomic result.
    if (name == "v_readfirstlane_b32" && is(0, Div::AtomicOld)) return write(div_value(Div::AtomicBase, t[0]->x, t[0]->y));
    if ((name == "v_add_nc_u32" || name == "v_sub_nc_u32" || name == "v_subrev_nc_u32") && (is(0, Div::AtomicBase) || is(1, Div::AtomicBase))) {
      const int k = is(0, Div::AtomicBase) ? 0 : 1;
      // base - prefix: the value -1 (`0 - count`).
      const bool minus = name == "v_sub_nc_u32" || name == "v_subrev_nc_u32";
      if (minus && k != (name == "v_sub_nc_u32" ? 0 : 1)) return refuse();
      const Value pre = a[1 - k];
      Value pa, pb;
      uint32_t one = 0;
      const bool neg_one = (constant(t[k]->y, one) && one == 0xFFFFFFFFu) ||
                           (bin_of(t[k]->y, dxil::Bin::Sub, pa, pb) && constant(pa, one) && one == 0 && constant(pb, one) && one == 1);
      if (minus && !(neg_one && prefix_running.contains(pre))) return refuse();
      if (minus) return write(t[k]->x);
      const bool unit = constant(t[k]->y, one) && one == 1;
      const auto is_pre = [&](Value q) { return prefix_running.contains(q); };
      bool ok = unit && is_pre(pre);
      if (const auto ws = wave_sums.find(t[k]->y), wp = wave_prefix_sums.find(pre); !ok && ws != wave_sums.end() && wp != wave_prefix_sums.end()) {
        ok = same(ws->second, wp->second);
      }
      // (v: the running lanes' count times v, the count each lane's 1: `1 * v`; c62c3d34.)
      Value yv = t[k]->y, ya, yb;
      if (bin_of(yv, dxil::Bin::Mul, ya, yb)) {
        if (constant(ya, one) && one == 1) yv = yb;
        else if (constant(yb, one) && one == 1) yv = ya;
      }
      if (!ok && bin_of(pre, dxil::Bin::Mul, pa, pb)) ok = (is_pre(pa) && same(pb, yv)) || (is_pre(pb) && same(pa, yv));
      return ok ? write(t[k]->x) : refuse();
    }
    if (name == "v_mov_b32" || name == "v_readfirstlane_b32") return write(a[0]);
    if (name == "s_mul_i32" || name == "v_mul_lo_u32" || name == "v_mul_u32_u24") {
      for (int k = 0; k < 2; ++k) {
        // q * y in 24 bits: the back end knows both fit (y below 256 here).
        if (name == "v_mul_u32_u24" && !(is(k, Div::Q0) && fits_byte(t[k]->y))) continue;
        if (is(k, Div::Z0) && !t[1 - k] && negated(a[1 - k], t[k]->y)) return write(div_value(Div::NegYZ, kNone, t[k]->y));
        // (1 / y of `y & 0xff`: v_cvt_f32_ubyte0 of a y the back end knew fits a byte. -y of y
        // itself says which: the division's y is that.)
        Value w, mask;
        uint32_t ff = 0;
        if (is(k, Div::Z0) && !t[1 - k] && bin_of(t[k]->y, dxil::Bin::And, w, mask) && constant(mask, ff) && ff == 0xffu && negated(a[1 - k], w)) {
          div_tags[a[k]].y = w;
          return write(div_value(Div::NegYZ, kNone, w));
        }
        if (is(k, Div::Q0) && !t[1 - k] && same(a[1 - k], t[k]->y)) return write(div_value(Div::QY, t[k]->x, t[k]->y));
      }
      return refuse();
    }
    if (name == "s_mul_hi_u32" || name == "v_mul_hi_u32") {
      for (int k = 0; k < 2; ++k) {
        if (is(k, Div::Z0) && is(1 - k, Div::NegYZ) && same(t[0]->y, t[1]->y)) return write(div_value(Div::Hi, kNone, t[k]->y));
        if (is(k, Div::Z) && !t[1 - k]) return write(div_value(Div::Q0, a[1 - k], t[k]->y));
      }
      return refuse();
    }
    if (name == "s_add_i32" || name == "s_add_u32" || name == "v_add_nc_u32") {
      for (int k = 0; k < 2; ++k) {
        if (is(k, Div::Z0) && is(1 - k, Div::Hi) && same(t[0]->y, t[1]->y)) return write(div_value(Div::Z, kNone, t[k]->y));
        if ((is(k, Div::Q0) || is(k, Div::Q1)) && !t[1 - k] && constant(a[1 - k], c) && c == 1) {
          return write(div_value(t[k]->step == Div::Q0 ? Div::Q0p1 : Div::Q1p1, t[k]->x, t[k]->y));
        }
        if ((is(k, Div::R0) || is(k, Div::R1)) && !t[1 - k] && negated(a[1 - k], t[k]->y)) {
          return write(div_value(t[k]->step == Div::R0 ? Div::R0mY : Div::R1mY, t[k]->x, t[k]->y));
        }
      }
      return refuse();
    }
    if (name == "s_sub_i32" || name == "s_sub_u32" || name == "v_sub_nc_u32" || name == "v_subrev_nc_u32") {
      const int l = name == "v_subrev_nc_u32" ? 1 : 0;  // the minuend
      if (is(1 - l, Div::QY) && !t[l] && same(a[l], t[1 - l]->x)) return write(div_value(Div::R0, t[1 - l]->x, t[1 - l]->y));
      if ((is(l, Div::R0) || is(l, Div::R1)) && !t[1 - l] && same(a[1 - l], t[l]->y)) {
        return write(div_value(t[l]->step == Div::R0 ? Div::R0mY : Div::R1mY, t[l]->x, t[l]->y));
      }
      return refuse();
    }
    // r >= y (or r < y): s_cmp into SCC, v_cmp into VCC or a register pair.
    if ((name.starts_with("s_cmp_") || name.starts_with("v_cmp_")) && name.ends_with("_u32")) {
      const std::string_view op = name.substr(6, 2);
      int r = -1;
      bool pol = true;
      if ((op == "le" || op == "gt") && t[1] && !t[0]) r = 1, pol = op == "le";  // y <= r, y > r
      if ((op == "ge" || op == "lt") && t[0] && !t[1]) r = 0, pol = op == "ge";  // r >= y, r < y
      if (r < 0 || !(is(r, Div::R0) || is(r, Div::R1)) || !same(a[1 - r], t[r]->y)) return refuse();
      const Value bit = div_value(t[r]->step == Div::R0 ? Div::C1 : Div::C2, t[r]->x, t[r]->y, pol);
      if (salu) {
        scc = bit;
        return true;
      }
      const uint32_t dst = x.encoding == rd::Encoding::Vop3 || sdwa ? compare_dst(x) : kVcc;
      if (dst >= kExecLo - 1) return refuse();
      set_mask(dst, bit);
      return true;
    }
    // The selects: q + 1 or q, r - y or r; the second pair's are the division's results.
    if (name == "s_cselect_b32" || name == "v_cndmask_b32") {
      Value cv = scc;
      if (name == "v_cndmask_b32" && !mask(x.encoding == rd::Encoding::Vop3 ? x.field(Field::SRC2) : kVcc, cv)) return false;
      const DivTag* ct = tag_of(cv);
      if (!ct || (ct->step != Div::C1 && ct->step != Div::C2)) return refuse();
      // s_cselect: SCC ? a0 : a1; v_cndmask: the bit ? a1 : a0.
      const int on = (name == "s_cselect_b32") == ct->pol ? 0 : 1;
      const DivTag *yes = t[on], *no = t[1 - on];
      if (!yes || !no || !same(yes->x, ct->x) || !same(no->x, ct->x) || !same(yes->y, ct->y) || !same(no->y, ct->y)) return refuse();
      const bool first = ct->step == Div::C1;
      const auto pair = [&](Div y_step, Div n_step) { return yes->step == y_step && no->step == n_step; };
      if (first && pair(Div::Q0p1, Div::Q0)) return write(div_value(Div::Q1, ct->x, ct->y));
      if (first && pair(Div::R0mY, Div::R0)) return write(div_value(Div::R1, ct->x, ct->y));
      const bool uni = uniform(ct->x) && uniform(ct->y);
      if (!first && pair(Div::Q1p1, Div::Q1)) return write(mark(m.bin(dxil::Bin::UDiv, ct->x, ct->y), uni));
      if (!first && pair(Div::R1mY, Div::R1)) return write(mark(m.bin(dxil::Bin::URem, ct->x, ct->y), uni));
      return refuse();
    }
    return refuse();
  }

  // ---- scalar instructions ----

  // Copies keep what a register holds (a table's address, a descriptor's words, a mask).
  bool copyable(uint32_t src) const { return src < kVcc || is_mask(src) || (src < s.size() && s[src].kind == SKind::MaskHi); }

  // A vertex program's exports (lift_vs.cpp); every running lane exports.
  bool export_(const rd::Instruction& x) {
    if (p.stage != HwStage::Vs && p.stage != HwStage::Ms) return fail(std::string("exp in stage ") + hw_stage_name(p.stage));
    if (!exec_true()) return fail("exp under a partial EXEC");
    const Field f[4] = {Field::VSRC0, Field::VSRC1, Field::VSRC2, Field::VSRC3};
    Value src[4];
    for (int k = 0; k < 4; ++k) src[k] = v[x.field(f[k])];
    const uint32_t tgt = x.field(Field::TGT), en = x.field(Field::EN);
    if (p.stage == HwStage::Ms) {
      if (!mesh_counted) return fail("a mesh export before SetMeshOutputCounts");
      if (tgt == 20) {
        // Primitive n (lane n): three 9-bit vertex indices at bits 0, 10 and 20, each with its
        // edge flag above it; bit 31 culls it (the back end sets it where an index is past the
        // vertices; DXIL has no cull bit here: all three 0, no area).
        if (!(en & 1) || src[0] == kNone) return fail("exp prim of no register");
        if (in_alloc) {
          // The request's culled primitive where the counts were bad: primitive 0 (1 and 1).
          uint32_t k = 0;
          if (!constant(src[0], k) || !(k >> 31)) return fail("the output request's primitive not culled");
          if (mesh_checked) return true;  // the back end's, made again by it
          const Value z = m.u32(0);
          m.dx_call(169, "emitIndices", kNone, m.void_type(), {m.i32(), m.i32(), m.i32(), m.i32()}, dxil::Attr::None, {z, z, z, z});
          wrote();
          return true;
        }
        Value x0 = src[0];
        Value idx[3];
        // The back end packs EmitIndices' three indices in 10-bit fields and culls a primitive
        // with one past the vertices (`select(i >= n, 0x80000000, packed)`), its own check: the
        // packed word's fields are the indices it was given (it checks them again). The console
        // form only: AMD's PC compiler checks no index (D3D12 leaves one past the vertices
        // undefined), so the PC form keeps the cull.
        const dxil::ValueInfo& xi = m.value(x0);
        uint32_t top = 0;
        if (mesh_checked && form == LiftForm::Console && xi.kind == dxil::ValueKind::Inst) {
          const dxil::Inst& in = m.inst(static_cast<uint32_t>(xi.bits));
          if (in.op == dxil::Op::Select && in.ops.size() == 3 && constant(in.ops[1], top) && (top >> 31)) {
            x0 = in.ops[2];
            for (int k = 0; k < 3; ++k) idx[k] = m.and_(k ? m.lshr(x0, m.u32(10u * k)) : x0, m.u32(0x3FF));
            m.dx_call(169, "emitIndices", kNone, m.void_type(), {m.i32(), m.i32(), m.i32(), m.i32()}, dxil::Attr::None,
                      {mesh_flat, idx[0], idx[1], idx[2]});
            wrote();
            return true;
          }
        }
        const Value cull = m.cmp(dxil::Pred::ISlt, x0, m.u32(0));
        for (int k = 0; k < 3; ++k) {
          const Value f9 = m.and_(k ? m.lshr(x0, m.u32(10u * k)) : x0, m.u32(0x1FF));
          idx[k] = m.select(cull, m.u32(0), f9);
        }
        m.dx_call(169, "emitIndices", kNone, m.void_type(), {m.i32(), m.i32(), m.i32(), m.i32()}, dxil::Attr::None,
                  {mesh_flat, idx[0], idx[1], idx[2]});
        wrote();
        return true;
      }
      if (in_alloc) {
        if (en != 0) return fail("an output request's vertex export of components");
        return true;  // the empty position of the request's culled primitive
      }
      if (!vs_export(m, ms_io, vs, tgt, en, x.field(Field::COMPR) != 0, src, halves, halves_hi, error, mesh_flat)) return false;
      wrote();
      return true;
    }
    return vs_export(m, info.vs, vs, tgt, en, x.field(Field::COMPR) != 0, src, halves, halves_hi, error);
  }

  // A vertex program's call of the fetch shader (its address and return in s[4:5]): the
  // attributes are in their VGPRs from the start (vs_inputs).
  bool fetch_call(const rd::Instruction& x) {
    const uint32_t at = p.stage == HwStage::Es ? 12 : 4;  // (a merged ES: past the eight system SGPRs)
    if ((p.stage != HwStage::Vs && p.stage != HwStage::Es) || x.field(Field::SDST) != at || x.field(Field::SSRC0) != at || info.vs.attrs.empty()) {
      return false;
    }
    s[at] = s[at + 1] = S{};
    return true;
  }

  bool sop1(const rd::Instruction& x, std::string_view name) {
    const uint32_t dst = x.field(Field::SDST), src = x.field(Field::SSRC0);
    // A root descriptor's V#: its address's high half with the descriptor's stride bit set
    // (`s_bitset1_b32 s1, 16`, as the s_or_b32 form in sop2).
    if (name == "s_bitset1_b32" && dst < kVcc && s[dst].kind == SKind::RootHi) return true;
    if (name == "s_getpc_b64") {
      if (dst + 1 >= kVcc) return fail("s_getpc_b64 to s" + std::to_string(dst));
      s[dst] = {SKind::CodeLo, kNone, static_cast<uint32_t>((pos + x.dwords) * 4)};
      s[dst + 1] = {SKind::CodeHi};
      return true;
    }
    const std::string_view width = wave64 ? "_b64" : "_b32";
    // SI_ELSE's other form (or_else_at) where the walk arrived at it (arrive()): done.
    if (name == "s_or_saveexec" + std::string(width) && or_else_done == pos) {
      or_else_done = SIZE_MAX;
      return true;
    }
    // ... and where the then side has no s_cbranch_execz (a short one): its region still open
    // (07380fc0, 0e25c0c0).
    if (uint32_t d2, d; name == "s_or_saveexec" + std::string(width) && !open.empty() && !open.back().jump) {
      size_t xor_at = 0;
      std::vector<std::pair<size_t, rd::Instruction>> between;
      if (or_else_at(pos, d2, d, xor_at, between) && or_else_ok(open.back().cond, open.back().skip, d)) {
        Region r = std::move(open.back());
        open.pop_back();
        const dxil::Block e = new_block(r.from);
        close_branch(r, e);
        scc = kNone;
        return begin_or_else(r.cond, r.skip, e, pos, d2, xor_at, between);
      }
    }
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
    if (name == "s_ff1_i32" + std::string(width) && is_mask(src)) {
      Value bit;
      bool k = false;
      if (!mask(src, bit)) return false;
      if (!known(bit, k) || !k) return fail(std::string(name) + " of a lane mask not every running lane has (WaveReadLaneAt: not lifted yet)");
      if (dst >= kVcc) return fail(std::string(name) + " to s" + std::to_string(dst));
      s[dst] = {SKind::FirstLane};  // (SCC stays: s_ff1 does not write it)
      return true;
    }
    // The atomic optimizer's count of the running lanes (atomic_head): per thread, its one.
    if (atomic_end && name == "s_bcnt1_i32" + std::string(width) && is_mask(src)) {
      bool k = false;
      if (!known(s[src].v, k) || !k) {
        // Of a compare's mask (`InterlockedAdd(x, c ? 1 : 0)`, the optimizer's count of the lanes
        // with c): per thread, its bit (5ac03e4a).
        Value bit;
        if (!mask(src, bit)) return false;
        scc = kNone;
        if (dst >= kVcc) return fail(std::string(name) + " to s" + std::to_string(dst));
        s[dst] = {SKind::Value, mark(m.cast(dxil::Cast::ZExt, bit, m.i32()), false)};
        return true;
      }
      scc = m.boolean(true);
      return set_scalar(dst, m.u32(1));
    }
    // WaveActiveCountBits(c): the count of a compare's lanes (v_cmp writes 0 for lanes not
    // running, so the mask is the ballot); of EXEC, the running lanes (c true).
    if (name == "s_bcnt1_i32" + std::string(width) && is_mask(src)) {
      Value bit;
      if (!mask(src, bit)) return false;
      const Value r = over_mask_lanes(s[src].blk, bit, 135, [&] { return m.dx_call(135, "waveAllOp", kNone, m.i32(), {m.i1()}, dxil::Attr::None, {bit}); });
      scc = m.cmp(dxil::Pred::INe, r, m.u32(0));
      return set_scalar(dst, mark(r, true));
    }
    Value a;
    if (!source(src, x, a)) return false;
    if (name == "s_mov_b32") return set_scalar(dst, a);
    if (name == "s_mov_b64") {
      // A 64-bit constant: inline negatives are sign-extended, the rest zero-extended.
      return set_scalar(dst, a) && set_scalar(dst + 1, m.u32(src >= 193 && src <= 208 ? 0xFFFFFFFFu : 0u));
    }
    // The back end's shrink of `s_and_b32 d, d, ~(1 << n)` / `s_or_b32 d, d, 1 << n` (saves the
    // literal): the destination's bit n cleared / set, SCC kept. The DXIL had the and / or.
    if (name == "s_bitset0_b32" || name == "s_bitset1_b32") {
      uint32_t n = 0;
      if (!constant(a, n)) return fail(std::string(name) + " of a bit the lifter does not know");
      Value d;
      if (!source(dst, x, d)) return false;
      const uint32_t bit = 1u << (n & 31);
      return set_scalar(dst, name == "s_bitset0_b32" ? m.and_(d, m.u32(~bit)) : m.or_(d, m.u32(bit)));
    }
    Value r = kNone;
    // A constant the back end made from an inline one (`s_brev_b32 s, 1`: 0x80000000, an S#'s
    // last word or a sign mask) is that constant.
    uint32_t k = 0;
    if ((name == "s_brev_b32" || name == "s_not_b32") && constant(a, k)) {
      const uint32_t r2 = name == "s_not_b32" ? ~k : bit_reverse(k);
      if (name == "s_not_b32") scc = m.boolean(r2 != 0);
      return set_scalar(dst, m.u32(r2));
    }
    if (name == "s_not_b32") r = m.xor_(a, m.u32(0xFFFFFFFFu));
    else if (name == "s_abs_i32") r = dx_i32(37, "binary", {a, m.sub(m.u32(0), a)});  // abs(x): IMax(x, -x)
    else if (name == "s_brev_b32") r = dx_i32(30, "unary", {a});           // Bfrev
    else if (name == "s_bcnt1_i32_b32") r = dx_i32(31, "unaryBits", {a});  // Countbits
    else if (name == "s_ff1_i32_b32") r = dx_i32(32, "unaryBits", {a});    // FirstbitLo
    else if (name == "s_flbit_i32_b32") r = dx_i32(33, "unaryBits", {a});  // FirstbitHi (from the top; -1 for 0)
    if (r == kNone) return fail(std::string(name));
    // (s_ff1, s_flbit and s_brev leave SCC as it was; s_not and s_bcnt1 set it to D != 0.)
    if (name != "s_ff1_i32_b32" && name != "s_flbit_i32_b32" && name != "s_brev_b32") scc = m.cmp(dxil::Pred::INe, r, m.u32(0));
    return set_scalar(dst, r);
  }

  bool sop2(const rd::Instruction& x, std::string_view name) {
    const uint32_t dst = x.field(Field::SDST), s0 = x.field(Field::SSRC0), s1 = x.field(Field::SSRC1);
    // A static const table's address: the code's own, plus the table's offset.
    if (name == "s_add_u32" && s0 < kVcc && s[s0].kind == SKind::CodeLo && (s1 == kLiteral || (s1 >= 128 && s1 <= 208))) {
      // (An inline constant too: `s_add_u32 s2, s2, -4`, the element before; the byte offset kept.)
      const uint32_t c = s1 == kLiteral ? x.literal() : s1 <= 192 ? s1 - 128 : static_cast<uint32_t>(-static_cast<int32_t>(s1 - 192));
      s[dst] = {SKind::CodeLo, s[s0].v, s[s0].a + c, s[s0].b ? s[s0].b + c : 0u};
      scc = m.boolean(false);
      return true;
    }
    // Plus a byte offset (a uniform index's, 64 bits: s_lshl_b64 of its sign extension).
    if (name == "s_add_u32" && s0 < kVcc && s1 < kVcc && (s[s0].kind == SKind::CodeLo) != (s[s1].kind == SKind::CodeLo)) {
      const uint32_t c = s[s0].kind == SKind::CodeLo ? s0 : s1, o = c == s0 ? s1 : s0;
      if (s[c].v != kNone || s[o].kind != SKind::Value) return fail(std::string(name) + " of a code address and no byte offset");
      s[dst] = {SKind::CodeLo, s[o].v, s[c].a};
      scc = kNone;
      return true;
    }
    if (name == "s_addc_u32" && ((s0 < kVcc && s[s0].kind == SKind::CodeHi) || (s1 < kVcc && s[s1].kind == SKind::CodeHi))) {
      s[dst] = {SKind::CodeHi};
      scc = kNone;
      return true;
    }
    if (name == "s_lshr_b64" && s0 + 1 < kVcc) {
      // A 64-bit uniform shifted right by a constant (a structure's base address >> 3, the 64-bit
      // node test's node pointers; decompile-rt.md): the halves' shifts, the bits that cross.
      Value k, lo, hi;
      uint32_t sh = 0;
      if (!source(s1, x, k) || !constant(k, sh) || sh > 63) return fail(std::string(name) + " by a variable");
      if (!scalar(s0, lo) || !scalar(s0 + 1, hi)) return false;
      const bool u = uniform(lo) && uniform(hi);
      Value rl, rh;
      if (sh == 0) rl = lo, rh = hi;
      else if (sh >= 32) rl = shift(dxil::Bin::LShr, hi, m.u32(sh - 32)), rh = m.u32(0);
      else {
        rl = m.or_(shift(dxil::Bin::LShr, lo, m.u32(sh)), shift(dxil::Bin::Shl, hi, m.u32(32 - sh)));
        rh = shift(dxil::Bin::LShr, hi, m.u32(sh));
      }
      s[dst] = {SKind::Value, mark(rl, u)};
      s[dst + 1] = {SKind::Value, mark(rh, u)};
      scc = mark(m.cmp(dxil::Pred::INe, m.or_(rl, rh), m.u32(0)), u);
      return true;
    }
    if (name == "s_lshl_b64" && s0 + 1 < kVcc && (s[s0].kind == SKind::Value || s[s0].kind == SKind::RootConst) &&
        (s[s0 + 1].kind == SKind::Value || s[s0 + 1].kind == SKind::RootConst)) {
      // A 64-bit uniform shifted by a constant: the low half the low half's shift; the high half
      // its own shift or'ed with the bits that cross (a widened index's, `s_ashr_i32 hi, lo, 31`
      // or zero, is then an address's: s_addc_u32 above).
      Value k, lo, hi;
      uint32_t sh = 0;
      if (!source(s1, x, k) || !constant(k, sh) || sh > 63) return fail(std::string(name) + " by a variable");
      if (!scalar(s0, lo) || !scalar(s0 + 1, hi)) return false;
      const bool u = uniform(lo) && uniform(hi);
      Value rl, rh;
      if (sh == 0) rl = lo, rh = hi;
      else if (sh >= 32) rl = m.u32(0), rh = shift(dxil::Bin::Shl, lo, m.u32(sh - 32));
      else {
        rl = shift(dxil::Bin::Shl, lo, m.u32(sh));
        rh = m.or_(shift(dxil::Bin::Shl, hi, m.u32(sh)), shift(dxil::Bin::LShr, lo, m.u32(32 - sh)));
      }
      s[dst] = {SKind::Value, mark(rl, u)};
      s[dst + 1] = {SKind::Value, mark(rh, u)};
      scc = kNone;
      return true;
    }
    // A root descriptor's V#: its address's high half or'ed with the descriptor's bits.
    if (name == "s_or_b32" && s0 < kVcc && s[s0].kind == SKind::RootHi) {
      s[dst] = s[s0];
      return true;
    }
    // Lane mask logic: the lanes' bits.
    const std::string_view width = wave64 ? "_b64" : "_b32";
    // A lane mask chosen by SCC (LLVM: a uniform condition as a mask, `s_cselect_b64 s, exec, 0`).
    // (Both sides lane masks, or 0 / every lane: `s_cselect s, 0, 6` is data.)
    const auto mask_like = [&](uint32_t f) {
      uint32_t c = 1;
      return is_mask(f) || f == 128 || f == 193 ||
             (f < s.size() && s[f].kind == SKind::Value && constant(s[f].v, c) && (c == 0 || c == 0xFFFFFFFFu));
    };
    if (name == "s_cselect" + std::string(width) && (is_mask(s0) || is_mask(s1) || s0 == 128 || s0 == 193) && mask_like(s0) && mask_like(s1)) {
      if (scc == kNone) return fail(std::string(name) + " on a condition the lifter does not know");
      const Value sc = vcmp_form(scc);
      Value a, b;
      if (!mask(s0, a) || !mask(s1, b)) return false;
      bool ka, kb;
      Value r;
      if (known(a, ka) && known(b, kb)) r = ka == kb ? a : ka ? sc : b_not(sc);
      else if (known(b, kb) && !kb) r = b_op('a', sc, a);
      else if (known(a, ka) && ka) r = b_op('o', sc, b);
      else r = mark(m.select(sc, a, b), uniform(a) && uniform(b) && uniform(sc));
      if (dst == kExecLo) return fail(std::string(name) + " to EXEC");
      set_mask(dst, r);
      // `s_cselect s, -1, 0`: every bit of the register is the condition (a uniform bool the
      // back end keeps as a mask); read as data it is the condition sign-extended.
      if ((s0 == 193 || s0 == 128) && (s1 == 193 || s1 == 128)) s[dst].a = 1;
      return true;
    }
    // A uniform bool in every bit (`s_cselect s, -1, 0`) with a value: data (`c ? x : 0` as
    // `x & mask`), not lane mask logic; the bool reads as its sign extension (source).
    const auto all_bits = [&](uint32_t f) { return f < s.size() && s[f].kind == SKind::Mask && s[f].a == 1; };
    const auto value_reg = [&](uint32_t f) { return f < s.size() && s[f].kind == SKind::Value; };
    const bool flag_data = !wave64 && ((all_bits(s0) && value_reg(s1)) || (all_bits(s1) && value_reg(s0)));
    if (name.ends_with(width) && (is_mask(s0) || is_mask(s1)) && !flag_data) {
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
      if (dst == kExecLo && else_flip_done == last_here) {  // arrive() made the else
        else_flip_done = SIZE_MAX;
        return true;
      }
      // The flip where the then side ends, its region still open (no s_cbranch_execz over it).
      if (uint32_t saved; dst == kExecLo && !open.empty() && !open.back().jump && else_flip_at(last_here, saved) &&
                          else_ok(open.back().cond, open.back().skip, saved)) {
        Region r = std::move(open.back());
        open.pop_back();
        const dxil::Block e = new_block(r.from);
        close_branch(r, e);
        if (!begin_else(r.cond, r.skip, e, last_here)) return false;
        return true;
      }
      if (dst == kExecLo) return write_exec(compute);
      Value r;
      if (!compute(r)) return false;
      // ISel's branch on a bool kept as a lane mask: `s_and vcc, exec, m` (on m) or
      // `s_andn2 vcc, exec, m` (on !m); the branch's form says which (branch()). m is read before
      // the result is written: in `s_andn2 vcc, exec, vcc` m is VCC itself (106d9aaf: read after,
      // m was !m and the branch went the other way, sampling heap[stale register]).
      Value kept = kNone;
      const bool keeps = dst == kVcc && ((op == "and" && (s0 == kExecLo || s1 == kExecLo)) || (op == "andn2" && s0 == kExecLo)) &&
                         mask(s0 == kExecLo ? s1 : s0, kept);
      set_mask(dst, r);
      if (keeps) vcc_of = {r, kept, m.current(), op == "andn2"};
      scc = kNone;  // whether any lane is set: a wave operation (not modelled)
      if (op == "andn2" && s1 == kExecLo && s0 == dst && dst < kVcc) scc_any = dst;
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
    // A 64-bit add's halves (an address by value, decompile-rt.md): s_add_u32's carry out in SCC,
    // s_addc_u32 adds it.
    if (name == "s_addc_u32") {
      if (scc == kNone) return fail("s_addc_u32 on a carry the lifter does not know");
      const Value c = m.cast(dxil::Cast::ZExt, scc, m.i32());
      const Value r = m.add(m.add(a, b), c);
      scc = kNone;
      return set_scalar(dst, r);
    }
    Value r = kNone;
    bool logic = false;  // SCC: the result is not 0
    if (name == "s_add_u32" || name == "s_add_i32") r = m.add(a, b);
    else if (name == "s_sub_u32" || name == "s_sub_i32") r = m.sub(a, b);
    else if (name == "s_mul_i32") r = m.mul(a, b);
    else if (name == "s_and_b32") r = m.and_(a, b), logic = true;
    else if (name == "s_or_b32") r = m.or_(a, b), logic = true;
    else if (name == "s_xor_b32") r = m.xor_(a, b), logic = true;
    // An inline constant's complement (the back end's shrink of a literal `and` / `or` / `xor`):
    // the DXIL had the one operator on the literal.
    else if (uint32_t kb = 0; (name == "s_andn2_b32" || name == "s_orn2_b32" || name == "s_xnor_b32") && constant(b, kb))
      r = name == "s_andn2_b32" ? m.and_(a, m.u32(~kb)) : name == "s_orn2_b32" ? m.or_(a, m.u32(~kb)) : m.xor_(a, m.u32(~kb)), logic = true;
    else if (name == "s_andn2_b32") r = m.and_(a, m.xor_(b, m.u32(0xFFFFFFFFu))), logic = true;
    else if (name == "s_orn2_b32") r = m.or_(a, m.xor_(b, m.u32(0xFFFFFFFFu))), logic = true;
    else if (name == "s_xnor_b32") r = m.xor_(m.xor_(a, b), m.u32(0xFFFFFFFFu)), logic = true;
    else if (name == "s_lshl_b32") r = shift(dxil::Bin::Shl, a, b), logic = true;
    else if (name == "s_bfm_b32") r = shift(dxil::Bin::Shl, m.bin(dxil::Bin::Sub, shift(dxil::Bin::Shl, m.u32(1), a), m.u32(1)), b), logic = true;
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
      // (A field the code ORs together from two constants, `s_or_b32 sN, offset, width << 16`: that
      // constant.)
      Value f0, f1;
      uint32_t c0 = 0, c1 = 0;
      if (bin_of(b, dxil::Bin::Or, f0, f1) && constant(f0, c0) && constant(f1, c1)) b = m.u32(c0 | c1);
      if (constant(b, c)) {
        r = bitfield(a, c & 31, (c >> 16) & 127, name == "s_bfe_i32");
        if (r == kNone) return false;
      } else {
        // A variable offset: `(x >> o) & mask` with o below 32, the field `o | width << 16`.
        Value o = kNone, wv = kNone;
        uint32_t w = 0;
        if (name == "s_bfe_u32" && offset_and_width(b, o, w)) {
          const Value l = shift(dxil::Bin::LShr, a, o);
          r = w == 32 ? l : m.and_(l, m.u32((1u << w) - 1u));
        } else if (variable_width(b, o, wv)) {
          // A variable width: __XB_UBFE / __XB_IBFE(width, offset, value), DXIL's Ubfe / Ibfe.
          r = dx_i32(name == "s_bfe_i32" ? 51 : 52, "tertiary", {wv, o, a});
        } else {
          return fail(std::string(name) + " with a variable field");
        }
      }
      logic = true;
    }
    if (r == kNone) return fail(std::string(name));
    if (name != "s_mul_i32") scc = logic ? m.cmp(dxil::Pred::INe, r, m.u32(0)) : kNone;
    if (name == "s_add_u32") scc = m.cmp(dxil::Pred::IUlt, r, a);  // the carry out
    return set_scalar(dst, r);
  }

  bool sopk(const rd::Instruction& x, std::string_view name) {
    const uint32_t k = x.field(Field::SIMM16);
    if (name == "s_movk_i32") {
      return set_scalar(x.field(Field::SDST), m.u32(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(k)))));
    }
    // D = D + k (SCC: the overflow), D = D * k.
    if (name == "s_addk_i32" || name == "s_mulk_i32") {
      const uint32_t d = x.field(Field::SDST);
      Value a;
      if (!source(d, x, a)) return false;
      const Value kv = m.u32(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(k))));
      if (name == "s_addk_i32") scc = kNone;
      return set_scalar(d, name == "s_addk_i32" ? m.add(a, kv) : m.mul(a, kv));
    }
    // s_cmpk_<op>_<i32|u32> D, k: SCC as s_cmp_ of k (sign-extended for i32, zero for u32).
    if (name.starts_with("s_cmpk_")) {
      const size_t u = name.rfind('_');
      const std::string_view op = name.substr(7, u - 7), type = name.substr(u + 1);
      const bool sg = type == "i32";
      dxil::Pred pr;
      if (op == "eq") pr = dxil::Pred::IEq;
      else if (op == "lg") pr = dxil::Pred::INe;
      else if (op == "gt") pr = sg ? dxil::Pred::ISgt : dxil::Pred::IUgt;
      else if (op == "ge") pr = sg ? dxil::Pred::ISge : dxil::Pred::IUge;
      else if (op == "lt") pr = sg ? dxil::Pred::ISlt : dxil::Pred::IUlt;
      else if (op == "le") pr = sg ? dxil::Pred::ISle : dxil::Pred::IUle;
      else return fail(std::string(name));
      Value a;
      if (!source(x.field(Field::SDST), x, a)) return false;
      const uint32_t kv = sg ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(k))) : k;
      scc = mark(m.cmp(pr, a, m.u32(kv)), true);
      return true;
    }
    // MODE's f16 / f64 rounding (bits 2-3) set to nearest even before a conversion to f16: the
    // back end's way to round as DXIL's f32tof16 / fptrunc do (the DXIL op says it already).
    // Toward zero (3) around a pixel program's 16-bit interpolation (v_interp_p2_f16), as the back
    // end sets it for that instruction alone.
    if (name == "s_setreg_imm32_b32" && k == (1u | 2u << 6 | 1u << 11) && (x.literal() == 0 || (x.literal() == 3 && p.stage == HwStage::Ps))) return true;
    // POPS: the packer the wave's ordering uses (see pops).
    if (pops && name == "s_setreg_b32" && (k & 63) == kHwRegPopsPacker) return true;
    // The flat scratch base the console compiler sets in its own prologue.
    if (name == "s_setreg_imm32_b32" && ((k & 63) == kHwRegFlatScratchLo || (k & 63) == kHwRegFlatScratchHi)) return true;
    return fail(std::string(name) + (name.starts_with("s_setreg") ? " hwreg " + std::to_string(k & 63) : ""));
  }

  bool sopc(const rd::Instruction& x, std::string_view name) {
    // s_cmp_<op>_<u32|i32>: SCC.
    if (!name.starts_with("s_cmp_")) return fail(std::string(name));
    const size_t u = name.rfind('_');
    const std::string_view op = name.substr(6, u - 6), type = name.substr(u + 1);
    if (type == "u64" && (op == "eq" || op == "lg")) {
      // A 64-bit (in)equality of data (a uint64_t, or a uint2 the back end compared whole):
      // both halves equal.
      Value h[2][2];
      for (int k = 0; k < 2; ++k) {
        const uint32_t f = x.field(k ? Field::SSRC1 : Field::SSRC0);
        if (f < kVcc) {
          if (is_mask(f) || s[f].kind == SKind::MaskHi) return fail(std::string(name) + " of a lane mask");
          if (!scalar(f, h[k][0]) || !scalar(f + 1, h[k][1])) return false;
        } else if (f >= 128 && f <= 208) {
          const int32_t c = f <= 192 ? static_cast<int32_t>(f - 128) : -static_cast<int32_t>(f - 192);
          h[k][0] = m.u32(static_cast<uint32_t>(c));
          h[k][1] = m.u32(c < 0 ? 0xFFFFFFFFu : 0u);
        } else {
          return fail(std::string(name) + " of operand " + std::to_string(f));
        }
      }
      Value eq;
      uint32_t c0 = 1, c1 = 1;
      if (constant(h[1][0], c0) && constant(h[1][1], c1) && c0 == 0 && c1 == 0) {
        eq = m.cmp(dxil::Pred::IEq, m.or_(h[0][0], h[0][1]), m.u32(0));
      } else {
        eq = m.and_(m.cmp(dxil::Pred::IEq, h[0][0], h[1][0]), m.cmp(dxil::Pred::IEq, h[0][1], h[1][1]));
      }
      scc = mark(op == "eq" ? eq : m.xor_(eq, m.boolean(true)), true);
      return true;
    }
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
    // As the IR has it (29ea1239's loop exit `icmp eq inc, n` is `s_cmp_eq_u32 inc, n`); a
    // compare that becomes a lane mask is the other way round (vcmp_form).
    scc = mark(m.cmp(pr, a, b), true);
    return true;
  }
  // A uniform compare that becomes a lane mask (`s_cselect_b64 s, exec, 0`): the back end selects
  // it as a vector compare first (VOPC: the register operand second, so swapped) and moves it to
  // the scalar unit as it is, so the IR's operands are the other way round from the s_cmp's
  // (02421fab: `gid.z < cb.y`, IR `icmp ult gid, cb`, is `s_cmp_gt_u32 cb, gid`).
  Value vcmp_form(Value c) {
    const dxil::ValueInfo& vi = m.value(c);
    if (vi.kind != dxil::ValueKind::Inst) return c;
    const dxil::Inst in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Cmp || in.code < 32 || m.is_constant(in.ops[0]) || m.is_constant(in.ops[1])) return c;
    return mark(m.cmp(swapped(static_cast<dxil::Pred>(in.code)), in.ops[1], in.ops[0]), uniform(c));
  }

  // A bit field operand made as `o | width << 16` (an OR, or s_bitset1 of the width's bits): o
  // and the width. The field reads o's low 5 bits, as HLSL's shift does (`(x >> o) & mask`); the
  // back end fused the OR only where o's bits 16 to 22 are known clear (a mask of at most 5 bits,
  // or `(i % 4) * 8` of a counter it knows is not negative: a byte of a packed word).
  bool offset_and_width(Value f, Value& o, uint32_t& w) const {
    const dxil::ValueInfo& vi = m.value(f);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    uint32_t k = 0;
    if (in.op != dxil::Op::Bin || static_cast<dxil::Bin>(in.code) != dxil::Bin::Or || !constant(in.ops[1], k) || (k & 0xffffu) != 0) return false;
    w = (k >> 16) & 127;
    if (w == 0 || w > 32 || (k >> 23) != 0) return false;
    o = in.ops[0];
    return !m.is_constant(o);
  }

  // A bit field operand made as `width << 16`, or that ORed with an offset (a value, or a constant
  // below 32): the offset (0 without one) and the width.
  bool variable_width(Value f, Value& o, Value& w) const {
    const auto shl16 = [&](Value x, Value& out) {
      const dxil::ValueInfo& xi = m.value(x);
      if (xi.kind != dxil::ValueKind::Inst) return false;
      const dxil::Inst& in = m.inst(static_cast<uint32_t>(xi.bits));
      uint32_t k = 0;
      if (in.op != dxil::Op::Bin || static_cast<dxil::Bin>(in.code) != dxil::Bin::Shl || !constant(in.ops[1], k) || k != 16) return false;
      out = in.ops[0];
      return true;
    };
    if (shl16(f, w)) {
      o = m.u32(0);
      return true;
    }
    const dxil::ValueInfo& vi = m.value(f);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Bin || static_cast<dxil::Bin>(in.code) != dxil::Bin::Or) return false;
    for (int j = 0; j < 2; ++j) {
      if (!shl16(in.ops[j], w)) continue;
      o = in.ops[1 - j];
      uint32_t c = 0;
      return !constant(o, c) || c < 32;
    }
    return false;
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

  // A descriptor from the heap: s_load_dwordx4 / x8 from the heap's address (its high half 0) at
  // the index times the slot (32 bytes a resource, 16 a sampler): a register offset the code
  // shifted, or a constant (SamplerDescriptorHeap[K]). Its class and kind are in the program's
  // descriptor loads, at this load's place.
  // Whether a scalar offset holds a waterfall's lane index (or that shifted / added to).
  bool waterfall_from(uint32_t soff, const rd::Instruction& x) {
    Value off;
    if (waterfall_values.empty() || !source(soff, x, off)) return false;
    return waterfall_values.count(off) != 0;
  }

  bool heap_load(const rd::Instruction& x, std::string_view name, const S& lo, const S& hi, uint32_t dst, uint32_t count,
                 int32_t imm, uint32_t soff) {
    uint32_t c = 1;
    if (hi.kind != SKind::Value || !constant(hi.v, c) || c != 0) return fail(std::string(name) + " from the heap without its high half 0");
    if (count != 4 && count != 8) return fail(std::string(name) + " from the heap");
    const DescriptorLoad* d = nullptr;
    for (const DescriptorLoad& e : p.descriptor_loads) {
      if (origin && pos < origin->size() && e.code_offset == (*origin)[pos] * 4) d = &e;
    }
    // (The list leaves some out: their kind comes from their first use, infer().)
    if (d && d->type != 2) return fail(std::string(name) + " from the heap, listed as from a table");
    static const uint8_t kCls[] = {0, 3, 2, 1};  // SRV, UAV, CBV, sampler -> UsedResource's classes
    if (d && d->cls > 3) return fail(std::string(name) + " of descriptor class " + std::to_string(d->cls));
    const bool sampler = lo.a == 6;
    if (d && sampler != (d->cls == 3)) return fail(std::string(name) + " from the other heap than its class");
    const uint32_t slot = sampler ? 4 : 5;  // log2 of the slot's bytes
    if (imm < 0 || imm % (1 << slot)) return fail(std::string(name) + " from the heap at offset " + std::to_string(imm));
    Value index = kNone;
    if (soff != kNull) {
      Value off;
      if (!source(soff, x, off)) return false;
      uint32_t k = 0;
      if (constant(off, k)) {
        if (k % (1u << slot)) return fail(std::string(name) + " from the heap at offset " + std::to_string(k));
        index = m.u32(k >> slot);
      } else {
        const auto it = shifted.find(off);
        // An offset not made as `index << n` here (a phi of the paths' shifts, a masked field): the
        // index is the offset over the slot (a descriptor's offset is a whole number of slots).
        if (it == shifted.end() || it->second.second < slot) index = mark(m.bin(dxil::Bin::LShr, off, m.u32(slot)), uniform(off));
        else index = it->second.second == slot ? it->second.first : shift(dxil::Bin::Shl, it->second.first, m.u32(it->second.second - slot));
      }
      if (imm) index = m.add(index, m.u32(static_cast<uint32_t>(imm) >> slot));
    } else {
      index = m.u32(static_cast<uint32_t>(imm) >> slot);
    }
    HeapDesc h;
    h.index = index;
    h.waterfall = soff != kNull && waterfall_from(soff, x);
    h.cls = d ? kCls[d->cls] : sampler ? 1 : 0;
    h.kind = d ? d->kind : sampler ? static_cast<uint32_t>(dxil::ResourceKind::Sampler) : 0;  // 0: from its first use (infer)
    h.at = pos;
    h.block = m.current();
    h.dwords = count;
    // What an earlier attempt learned of a descriptor GetDimensions read before its first use.
    if (const auto it = hints ? hints->find({pos, kHeapKindHint}) : LoopHints::iterator{}; hints && it != hints->end() && h.kind == 0) {
      h.kind = static_cast<uint8_t>(it->second) & 0x3f;
      h.cls = (it->second & 0x40) ? 3 : 0;
    }
    // The same slot loaded again (each waterfall loads its own copy): the same descriptor, where
    // the first load's block comes before this one on every path.
    for (size_t k = 0; k < heap.size(); ++k) {
      const HeapDesc& o = heap[k];
      if (dominates(o.block, m.current()) && o.dwords == count && o.cls == h.cls && (o.kind == h.kind || h.kind == 0) && same(o.index, index)) {
        for (uint32_t j = 0; j < count; ++j) s[dst + j] = {SKind::Desc, kNone, static_cast<uint32_t>(p.used.size() + k), j};
        return true;
      }
    }
    const uint32_t id = static_cast<uint32_t>(p.used.size() + heap.size());
    heap.push_back(h);
    for (uint32_t k = 0; k < count; ++k) s[dst + k] = {SKind::Desc, kNone, id, k};
    return true;
  }

  bool smem(const rd::Instruction& x, std::string_view name) {
    const uint32_t base = x.field(Field::SBASE) * 2, dst = x.field(Field::SDATA), count = count_of(name);
    const int32_t imm = static_cast<int32_t>(x.field(Field::OFFSET) << 11) >> 11;
    const uint32_t soff = x.field(Field::SOFFSET);
    if (name.starts_with("s_load_dword")) {
      // Copies: the load may write over its own address (s_load_dwordx4 s[0:3], s[2:3]).
      const S lo = s[base];
      const S hi = s[base + 1];
      uint32_t c = 1;
      if (lo.kind == SKind::Heap) return heap_load(x, name, lo, hi, dst, count, imm, soff);
      // A table's address made in VGPRs, read by the first lane (v_readfirstlane_b32).
      std::vector<Value> first;  // (or its waveReadLaneFirst where the lanes' addresses differ)
      const Value tv = lo.kind == SKind::Value && dx_args(lo.v, 118, first) && first.size() == 1 ? first[0] : lo.v;
      if (lo.kind == SKind::Value && table_ptr.contains(tv) && soff == kNull && count <= 16 && imm >= 0) {
        const auto& tp = table_ptr.at(tv);
        const Value off = tv == lo.v ? tp.second : m.dx_call(118, "waveReadLaneFirst", m.i32(), m.i32(), {m.i32()}, dxil::Attr::None, {tp.second});
        Value out[16];
        if (!table_read(name, tp.first + static_cast<uint32_t>(imm), off, count, out)) return false;
        for (uint32_t k = 0; k < count; ++k) s[dst + k] = {SKind::Value, mark(out[k], true)};
        return true;
      }
      // A static const table read at a uniform index (the code's address plus the byte offset).
      // (The high half: the code's, or a value where paths joined: the address's carry, zero.)
      if (lo.kind == SKind::CodeLo && (hi.kind == SKind::CodeHi || hi.kind == SKind::Value) && soff == kNull && count <= 16) {
        if (imm < 0) return fail(std::string(name) + " of a table at a negative offset");
        const Value off = lo.v == kNone ? m.u32(0) : lo.v;
        Value out[16];
        if (!table_read(name, lo.a + static_cast<uint32_t>(imm), off, count, out, lo.b ? lo.b + static_cast<uint32_t>(imm) : 0u)) return false;
        for (uint32_t k = 0; k < count; ++k) s[dst + k] = {SKind::Value, mark(out[k], uniform(off))};
        return true;
      }
      if (soff != kNull) return fail(std::string(name) + " with a register offset");
      const bool hi_ok = (hi.kind == SKind::TableHi && hi.a == lo.a) || (hi.kind == SKind::Value && constant(hi.v, c) && c == 0);
      if (lo.kind == SKind::Value && hi.kind == SKind::Value && !hi_ok) {
        // A 64-bit address held as a value (a structure's header; decompile-rt.md): rt_call loads.
        for (uint32_t k = 0; k < count; ++k) {
          s[dst + k] = {SKind::Value, mark(rt_call("am.rt.load", m.i32(), {i32(lo.v), i32(hi.v), m.u32(0), m.u32(static_cast<uint32_t>(imm) + 4 * k)}),
                                            uniform(lo.v) && uniform(hi.v))};
        }
        return true;
      }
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
    infer(index, dxil::ResourceKind::RawBuffer, false);
    const uint8_t kind = cls_of(index);
    // From the heap, s_buffer_load is a ByteAddressBuffer's read, whatever else the same index
    // is used as (use_heap).
    const uint32_t res_kind = is_heap(index) && kind == 0 ? static_cast<uint32_t>(dxil::ResourceKind::RawBuffer) : kind_of(index);
    if (res_kind == 0) return false;
    if (kind == 2) {
      // A CBV: rows of 16 bytes. A register offset is a row (x << 4 or more, read back as the
      // row index it was made from) or'ed or added with the component's place (DXC's
      // cbufferLoadLegacy(row) and extractvalue; the back end shifts and or's).
      Value row_base = kNone;
      uint32_t in_row = 0;
      bool general = false;
      if (off != kNone) {
        Value a, b;
        uint32_t c = 0;
        if ((bin_of(off, dxil::Bin::Or, a, b) || bin_of(off, dxil::Bin::Add, a, b)) && (constant(b, c) || constant(a, c))) {
          off = constant(b, c) ? a : b;
          in_row = c;
        }
        const auto it = shifted.find(off);
        if (it == shifted.end() || it->second.second < 4) {
          // A byte offset the lifter cannot read a row from (a value chosen by lanes, read back
          // by readfirstlane): each dword's row (byte >> 4) and its component ((byte >> 2) & 3).
          if (in_row) off = m.add(off, m.u32(in_row));
          for (uint32_t k = 0; k < count; ++k) {
            const uint32_t at = static_cast<uint32_t>(imm) + 4 * k;
            const Value byte = at ? m.add(off, m.u32(at)) : off;
            const Value h = use(index, dxil::ResourceKind::CBuffer);
            if (h == kNone) return false;
            const Value rv = cb_row(h, shift(dxil::Bin::LShr, byte, m.u32(4)));
            const Value comp = m.and_(shift(dxil::Bin::LShr, byte, m.u32(2)), m.u32(3));
            Value w = m.extract(rv, 3);
            for (int c2 = 2; c2 >= 0; --c2) w = m.select(m.cmp(dxil::Pred::IEq, comp, m.u32(static_cast<uint32_t>(c2))), m.extract(rv, static_cast<uint32_t>(c2)), w);
            words.push_back(w);
          }
          general = true;
        }
        if (!general) row_base = it->second.second == 4 ? it->second.first : shift(dxil::Bin::Shl, it->second.first, m.u32(it->second.second - 4));
      }
      // The next rows as DXC writes them: from the index itself (row + 1 of x + c is x + (c + 1)).
      const auto row_plus = [&](uint32_t j) {
        Value a, b;
        uint32_t c = 0;
        if (bin_of(row_base, dxil::Bin::Add, a, b) && constant(b, c)) return m.add(a, m.u32(c + j));
        return m.add(row_base, m.u32(j));
      };
      for (uint32_t k = 0; k < count && !general; ++k) {
        const uint32_t at = static_cast<uint32_t>(imm) + in_row + 4 * k;
        const Value h = use(index, dxil::ResourceKind::CBuffer);
        if (h == kNone) return false;
        const Value row = row_base == kNone ? m.u32(at / 16) : (at / 16 ? row_plus(at / 16) : row_base);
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
      // A StructuredBuffer read at a uniform element (element_of). At a constant address the
      // back end merges DXC's loads (a member or a vector each) up to four dwords within an
      // element; at a register offset it does not: one load each.
      const uint32_t stride = is_heap(index) ? 0 : p.used[index].stride;
      if (stride == 0 || stride % 4) return fail(std::string(name) + " from a structured buffer of stride " + std::to_string(stride));
      if (imm < 0) return fail(std::string(name) + " at offset " + std::to_string(imm));
      for (uint32_t k = 0; k < count;) {
        Value e, o;
        uint32_t in_element = 0;
        bool dynamic = false;
        if (!element_of(off, static_cast<uint32_t>(imm) + 4 * k, stride, e, o, in_element, dynamic)) {
          return fail(std::string(name) + " at a register offset not a whole number of elements");
        }
        const uint32_t n = dynamic ? std::min(4u, count - k) : std::min({4u, count - k, (stride - in_element) / 4});
        // (An element's last dwords and the next one's first, adjacent: the back end merged
        // them; read as the two elements' loads.)
        if (dynamic && off != kNone && n < std::min(4u, count - k)) return fail(std::string(name) + " at a register offset, across elements");
        const Value h = use(index, dxil::ResourceKind::StructuredBuffer);
        if (h == kNone) return false;
        const Value rr = m.raw_load(m.i32(), h, e, (1u << n) - 1u, 4, o);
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
  // SDWA: a source's byte or word (sel 0-3 BYTE_n, 4 WORD_0, 5 WORD_1, 6 DWORD), zero- or
  // sign-extended, as the shifts and masks DXC wrote.
  // f32tof16's result (DXIL legacyF32ToF16, zero-extended); `v_cvt_f16_f32` leaves the high half
  // undefined, so the back end masks it (`v_and_b32 v, 0xffff, v`, SDWA WORD_0): no mask in DXIL.
  bool f16_bits(Value x) const {
    std::vector<Value> g;
    return dx_args(x, 130, g);
  }

  // ---- 16-bit floats (docs/notes/decompile.md, "Halves") ----
  // min16float is DXIL's half (fptrunc, fpext, half arithmetic; the back end computes it in f16
  // or folds the conversions into v_fma_mix); f16tof32 / f32tof16 are legacyF16ToF32 /
  // legacyF32ToF16 on the bits. A register a half went into holds the i32 its bits read as
  // (f32tof16: legacyF32ToF16 of the half's fpext, DXC's form) with the half beside it: whichever
  // the code reads stays, the module's dead code takes the other.
  std::unordered_map<Value, Value> halves, halves_hi;  // a register's low / high half's f16
  // Two halves in one register: its bits (f32tof16 of each, the high shifted up), each half known.
  Value half_pair(Value lo, Value hi, bool is_uniform) {
    const Value l = m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {m.cast(dxil::Cast::FpExt, lo, m.f32())});
    if (hi == kNone) {
      halves[l] = lo;
      return mark(l, is_uniform);
    }
    const Value h = m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {m.cast(dxil::Cast::FpExt, hi, m.f32())});
    const Value r = m.or_(l, shift(dxil::Bin::Shl, h, m.u32(16)));
    halves[r] = lo;
    halves_hi[r] = hi;
    return mark(r, is_uniform);
  }
  // A register's halves where they are known values: its low half's, and its high half's when
  // known too (else kNone); a constant's both.
  bool known_halves(Value x, Value& lo, Value& hi) {
    lo = hi = kNone;
    if (x == kNone) return false;
    uint32_t c = 0;
    if (m.is_constant(x) && constant(x, c)) {
      lo = m.const_float(m.f16(), c & 0xFFFFu);
      hi = m.const_float(m.f16(), c >> 16);
      return true;
    }
    const auto l = halves.find(x);
    if (l == halves.end()) return false;
    lo = l->second;
    if (const auto h = halves_hi.find(x); h != halves_hi.end()) hi = h->second;
    return true;
  }
  bool seen_packed = false;  // the program has packed half arithmetic (v_pk_*_f16)
  // A register's low or high half as a min16float: the half it holds, else the fptrunc of its
  // bits' f16tof32.
  Value half_of(Value a, bool hi) {
    const auto& map = hi ? halves_hi : halves;
    if (const auto it = map.find(a); it != map.end()) return it->second;
    uint32_t c = 0;
    if (m.is_constant(a) && constant(a, c)) return m.const_float(m.f16(), hi ? c >> 16 : c & 0xFFFFu);
    const Value bits = hi ? shift(dxil::Bin::LShr, a, m.u32(16)) : a;
    return m.cast(dxil::Cast::FpTrunc, m.dx_call(131, "legacyF16ToF32", kNone, m.f32(), {m.i32()}, dxil::Attr::ReadNone, {bits}), m.f16());
  }
  // The console form of packed half arithmetic: DXC's calls on { half, half } pairs (kPkAddF16,
  // ...). A register a packed call wrote passes its pair on; another source is built with
  // insertvalue (low, high) from the halves op_sel picks, a constant as a constant pair. A source
  // negated in both halves: a - b is PackedFSub16(a, b) (3823becb: `half4 a - b`); another negated
  // source is PackedFSub16({-0, -0}, x) first (DXC's `-r + x`). fma is DXC's mad: a packed
  // multiply, then the add.
  std::unordered_map<Value, Value> pairs;  // a register's value -> the pair a packed call made
  // DXC splits a half4 operation into its xy and zw pairs and makes each step for both pairs
  // before the next: the operand pairs, then each call, then the results' halves, the xy pair
  // first (lab9 pm2.hlsl). The console's scheduler may put zw first (18a2c386, b3edfcf7). So an
  // instruction right after one of the same operation and modifiers, not reading its result,
  // pairs with it: the two are made again step by step, the one whose operands stand first in
  // the function first (the xy pair's halves, or the pair made from them, come before zw's).
  struct Packed {
    dxil::Block block = UINT32_MAX;
    size_t after = SIZE_MAX;  // the dword after the instruction
    std::string_view name;
    uint32_t negs = 0;
    Value out = kNone;
    std::vector<size_t> bounds;  // each step's first instruction in the block, then the end
    std::vector<int64_t> key;    // where its operands stand
  };
  Packed last_packed;
  // Where a value stands as written: one of the current block after any of an earlier block,
  // a constant first.
  int64_t written_at(Value x) const {
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return -1;
    const auto& list = m.block_info(m.current()).insts;
    for (size_t k = list.size(); k-- > 0;) {
      if (list[k] == vi.bits) return (int64_t{1} << 40) + static_cast<int64_t>(k);
    }
    return static_cast<int64_t>(x);
  }
  bool packed_halves(const rd::Instruction& x, std::string_view name, int n, const Value* src, uint32_t sel, uint32_t sel_hi, uint32_t negs) {
    const dxil::Type pair_t = m.literal_struct({m.f16(), m.f16()});
    const Field f[] = {Field::SRC0, Field::SRC1, Field::SRC2};
    Packed cur{m.current(), pos + x.dwords, name, negs, kNone, {m.mark()}, {}};
    Value pr[3];
    for (int k = 0; k < n; ++k) {
      const uint32_t field = x.field(f[k]);
      const bool lo_hi = ((sel >> k) & 1) != 0, hi_hi = ((sel_hi >> k) & 1) != 0;
      const auto half_at = [&](bool hi) {
        return field == kLiteral ? m.const_float(m.f16(), hi ? x.literal() >> 16 : x.literal() & 0xFFFFu)
               : field == 128 || (field >= 240 && field <= 247) ? f16_operand(field, x, false)
                                                                  : half_of(src[k], hi);
      };
      const auto it = src[k] == kNone ? pairs.end() : pairs.find(src[k]);
      if (it != pairs.end() && !lo_hi && hi_hi) {
        pr[k] = it->second;
        cur.key.insert(cur.key.end(), 2, written_at(pr[k]));
      } else {
        const Value lo = half_at(lo_hi), hi = half_at(hi_hi);
        // (A half this instruction made, f16tof32 of a register's bits: where the register's
        // value stands; each instruction converts a scalar again, the module keeps one.)
        const auto place = [&](Value h) {
          const int64_t w = written_at(h);
          return w >= (int64_t{1} << 40) + static_cast<int64_t>(cur.bounds[0]) && src[k] != kNone ? written_at(src[k]) : w;
        };
        cur.key.push_back(place(lo));
        cur.key.push_back(place(hi));
        if (m.is_constant(lo) && m.is_constant(hi)) {
          pr[k] = m.aggregate(pair_t, {lo, hi});
        } else {
          pr[k] = m.insert(m.insert(m.undef(pair_t), lo, 0), hi, 1);
        }
      }
    }
    cur.bounds.push_back(m.mark());
    const Value minus_zero = m.aggregate(pair_t, {m.const_float(m.f16(), 0x8000u), m.const_float(m.f16(), 0x8000u)});
    const auto call = [&](const XboxOp& op, Value a, Value b) {
      const Value r = xbox_call(op, pair_t, {a, b});
      cur.bounds.push_back(m.mark());
      return r;
    };
    const auto negate = [&](int k) { pr[k] = call(kPackedFSub16, minus_zero, pr[k]); };
    Value r = kNone;
    if (name == "v_pk_add_f16" && negs == 2) {
      r = call(kPackedFSub16, pr[0], pr[1]);
    } else if (name == "v_pk_fma_f16") {
      if (negs & 1) negate(0);
      if (negs & 2) negate(1);
      const Value prod = call(kPkMulF16, pr[0], pr[1]);
      r = (negs & 4) ? call(kPackedFSub16, prod, pr[2]) : call(kPkAddF16, prod, pr[2]);
    } else {
      for (int k = 0; k < n; ++k) {
        if ((negs >> k) & 1) negate(k);
      }
      const XboxOp& op = name == "v_pk_add_f16" ? kPkAddF16 : name == "v_pk_mul_f16" ? kPkMulF16 : name == "v_pk_min_f16" ? kPkMinF16 : kPkMaxF16;
      r = call(op, pr[0], pr[1]);
    }
    const Value out = half_pair(m.extract(r, 0), m.extract(r, 1), last_uniform);
    cur.bounds.push_back(m.mark());
    cur.out = out;
    pairs[out] = r;
    v[x.field(Field::VDST)] = out;
    const Packed& a = last_packed;
    bool with = a.block == cur.block && a.after == pos && a.name == name && a.negs == negs && a.bounds.back() == cur.bounds[0] &&
                a.bounds.size() == cur.bounds.size();
    for (int k = 0; k < n; ++k) with = with && src[k] != a.out;
    if (!with) {
      last_packed = std::move(cur);
      return true;
    }
    const Packed& first = cur.key < a.key ? cur : a;
    const Packed& second = cur.key < a.key ? a : cur;
    std::vector<size_t> order;
    for (size_t step = 0; step + 1 < cur.bounds.size(); ++step) {
      for (const Packed* q : {&first, &second}) {
        for (size_t k = q->bounds[step]; k < q->bounds[step + 1]; ++k) order.push_back(k - a.bounds[0]);
      }
    }
    m.permute(a.bounds[0], order);
    last_packed = {};
    return true;
  }

  // A half into register `dst`'s high half, its low half kept (SDWA WORD_1, op_sel, mixhi).
  bool half_into_hi(uint32_t dst, Value r, std::string_view name) {
    const Value old = v[dst];
    if (old == kNone) return fail(std::string(name) + " into the high half of an unwritten register");
    if (const auto it = halves.find(old); it != halves.end()) {
      v[dst] = half_pair(it->second, r, last_uniform && uniform(old));
      return true;
    }
    const Value hb = m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {m.cast(dxil::Cast::FpExt, r, m.f32())});
    const Value bits = m.or_(m.and_(old, m.u32(0xFFFFu)), shift(dxil::Bin::Shl, hb, m.u32(16)));
    halves_hi[bits] = r;
    v[dst] = mark(bits, last_uniform && uniform(old));
    return true;
  }
  // A half into register `dst`'s low half, its high half kept where `keep` (else zero).
  void half_into_lo(uint32_t dst, Value r, bool keep) {
    const Value old = v[dst];
    uint32_t c = 0;
    if (!keep || old == kNone || below_65536(old) || (constant(old, c) && c <= 0xFFFFu)) {
      v[dst] = half_reg(r, last_uniform);
    } else if (const auto it = halves_hi.find(old); it != halves_hi.end()) {
      v[dst] = half_pair(r, it->second, last_uniform);
    } else {
      const Value lo = m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {m.cast(dxil::Cast::FpExt, r, m.f32())});
      const Value bits = m.or_(m.and_(old, m.u32(0xFFFF0000u)), lo);
      halves[bits] = r;
      v[dst] = mark(bits, last_uniform);
    }
  }
  Value half_reg(Value h, bool is_uniform) {
    const Value r = m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {m.cast(dxil::Cast::FpExt, h, m.f32())});
    halves[r] = h;
    return mark(r, is_uniform);
  }
  // An f16 source as a float: a half's fpext; else f16tof32 of the register's low or high half; a
  // constant's value.
  Value f16_source(uint32_t field, const rd::Instruction& x, Value a, bool hi) {
    if (field >= 240 && field <= 248) return f32(a);  // 0.5 ... 1/2pi: the same values as f16
    if (field == 128) return m.f32c(0.0f);
    if (field == kLiteral) {
      const uint32_t h = hi ? x.literal() >> 16 : x.literal() & 0xffff;
      const uint32_t sign = (h >> 15) << 31, e = (h >> 10) & 31, man = h & 0x3ff;
      if (e == 31 || (e == 0 && man != 0)) {
        fail("an f16 literal that is not a normal number");
        return kNone;
      }
      const uint32_t bits = e == 0 ? sign : sign | ((e + 112) << 23) | (man << 13);
      return m.const_float(m.f32(), bits);
    }
    // A register holding a constant (`v_mov v, k` before): its half's value.
    if (uint32_t c = 0; constant(a, c)) {
      const uint32_t h = hi ? c >> 16 : c & 0xffff;
      const uint32_t sign = (h >> 15) << 31, e = (h >> 10) & 31, man = h & 0x3ff;
      uint32_t bits = 0;
      if (e == 31) bits = sign | 0x7F800000u | (man << 13);
      else if (e == 0 && man == 0) bits = sign;
      else if (e == 0) bits = sign | std::bit_cast<uint32_t>(std::ldexp(static_cast<float>(man), -24));
      else bits = sign | ((e + 112) << 23) | (man << 13);
      return m.const_float(m.f32(), bits);
    }
    if (m.is_constant(a)) {
      fail("an f16 source of an integer constant");
      return kNone;
    }
    if (!hi) {
      if (const auto it = halves.find(a); it != halves.end()) return m.cast(dxil::Cast::FpExt, it->second, m.f32());
    } else if (const auto it = halves_hi.find(a); it != halves_hi.end()) {
      return m.cast(dxil::Cast::FpExt, it->second, m.f32());
    }
    const Value bits = hi ? shift(dxil::Bin::LShr, a, m.u32(16)) : a;
    return m.dx_call(131, "legacyF16ToF32", kNone, m.f32(), {m.i32()}, dxil::Attr::ReadNone, {bits});
  }
  Value fneg(Value f) { return m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), f); }

  // v_fma_mix_f32: each source an f32 or an f16 (op_sel_hi), its low or high half (op_sel), neg
  // (neg_lo) and abs (neg_hi); fma(s0, s1, s2) in f32: an fmul where s2 is +0, else FMad (as
  // v_fma_f32). v_fma_mixlo_f16: the same truncated to a half (fptrunc), into the low half; mixhi into the high
  // half, the low half kept.
  bool vop3p(const rd::Instruction& x, std::string_view name) {
    if (name == "v_pk_add_f16" || name == "v_pk_mul_f16" || name == "v_pk_fma_f16" || name == "v_pk_max_f16" || name == "v_pk_min_f16") {
      // min16float2 arithmetic: each half of the result from the sources' halves op_sel
      // (low) and op_sel_hi (high) pick, negated by neg_lo / neg_hi.
      const int n = name == "v_pk_fma_f16" ? 3 : 2;
      seen_packed = true;
      // clamp: each half saturated (the per-half form).
      const bool clamp = x.field(Field::CLAMP) != 0;
      const uint32_t sel = x.field(Field::OP_SEL), sel_hi = x.field(Field::OP_SEL_HI) | (x.field(Field::OP_SEL_HI_2) << 2);
      const uint32_t neg = x.field(Field::NEG), neg_hi = x.field(Field::NEG_HI);
      const Field f[] = {Field::SRC0, Field::SRC1, Field::SRC2};
      Value src[3];
      last_uniform = true;
      for (int k = 0; k < n; ++k) {
        const uint32_t field = x.field(f[k]);
        if (field == 128 || (field >= 240 && field <= 247) || field == kLiteral) continue;  // f16 constants (f16_operand)
        if (!source(field, x, src[k])) return false;
        if (m.is_constant(src[k])) return fail(std::string(name) + " of an integer constant");
        last_uniform = last_uniform && uniform(src[k]);
      }
      if (form == LiftForm::Console && neg == neg_hi && !clamp) return packed_halves(x, name, n, src, sel, sel_hi, neg);
      Value out[2];
      for (int half = 0; half < 2; ++half) {
        Value h[3];
        for (int k = 0; k < n; ++k) {
          const bool hi = (((half ? sel_hi : sel) >> k) & 1) != 0;
          const uint32_t field = x.field(f[k]);
          // An inline constant: its f16 value in either half; a literal: the half op_sel picks.
          h[k] = field == kLiteral ? m.const_float(m.f16(), hi ? x.literal() >> 16 : x.literal() & 0xFFFFu)
                 : field == 128 || (field >= 240 && field <= 247) ? f16_operand(field, x, false)
                                                                    : half_of(src[k], hi);
          if ((((half ? neg_hi : neg) >> k) & 1)) h[k] = m.bin(dxil::Bin::Sub, m.const_float(m.f16(), 0x8000u), h[k]);
        }
        out[half] = name == "v_pk_max_f16"   ? m.dx_call(35, "binary", m.f16(), m.f16(), {m.f16(), m.f16()}, dxil::Attr::ReadNone, {h[0], h[1]})
                    : name == "v_pk_min_f16" ? m.dx_call(36, "binary", m.f16(), m.f16(), {m.f16(), m.f16()}, dxil::Attr::ReadNone, {h[0], h[1]})
                    : name == "v_pk_add_f16" ? m.bin(dxil::Bin::Add, h[0], h[1], dxil::kFastMath)
                    : name == "v_pk_mul_f16" ? m.bin(dxil::Bin::Mul, h[0], h[1], dxil::kFastMath)
                                             : m.dx_call(46, "tertiary", m.f16(), m.f16(), {m.f16(), m.f16(), m.f16()}, dxil::Attr::ReadNone, {h[0], h[1], h[2]});
        if (clamp) out[half] = m.dx_call(7, "unary", m.f16(), m.f16(), {m.f16()}, dxil::Attr::ReadNone, {out[half]});  // Saturate
      }
      v[x.field(Field::VDST)] = half_pair(out[0], out[1], last_uniform);
      return true;
    }
    if (name == "v_pk_lshrrev_b16" || name == "v_pk_lshlrev_b16" || name == "v_pk_ashrrev_i16" || name == "v_pk_add_u16" || name == "v_pk_sub_u16") {
      // 16-bit integer pairs (uint16_t2): each half of the result from the sources' halves
      // op_sel (low) and op_sel_hi (high) pick; an inline constant in both halves.
      if (x.field(Field::CLAMP) || x.field(Field::NEG) || x.field(Field::NEG_HI)) return fail(std::string(name) + " with modifiers");
      const uint32_t sel = x.field(Field::OP_SEL), sel_hi = x.field(Field::OP_SEL_HI) | (x.field(Field::OP_SEL_HI_2) << 2);
      const Field f[] = {Field::SRC0, Field::SRC1};
      Value src[2];
      bool inl[2] = {false, false};
      last_uniform = true;
      for (int k = 0; k < 2; ++k) {
        const uint32_t field = x.field(f[k]);
        inl[k] = field >= 128 && field <= 208;
        if (!source(field, x, src[k])) return false;
        last_uniform = last_uniform && uniform(src[k]);
      }
      Value out[2];
      for (int half = 0; half < 2; ++half) {
        Value h[2];
        for (int k = 0; k < 2; ++k) {
          const bool hi = (((half ? sel_hi : sel) >> k) & 1) != 0;
          h[k] = inl[k] || !hi ? m.and_(i32(src[k]), m.u32(0xFFFF)) : shift(dxil::Bin::LShr, i32(src[k]), m.u32(16));
        }
        Value r;
        if (name == "v_pk_add_u16") r = m.bin(dxil::Bin::Add, h[0], h[1]);
        else if (name == "v_pk_sub_u16") r = m.bin(dxil::Bin::Sub, h[0], h[1]);
        else {
          const Value n = m.and_(h[0], m.u32(15));
          if (name == "v_pk_lshlrev_b16") r = m.bin(dxil::Bin::Shl, h[1], n);
          else if (name == "v_pk_lshrrev_b16") r = m.bin(dxil::Bin::LShr, h[1], n);
          else r = m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::Shl, h[1], m.u32(16)), m.u32(16)), n);
        }
        out[half] = m.and_(r, m.u32(0xFFFF));
      }
      return write_v(x, mark(m.or_(out[0], m.bin(dxil::Bin::Shl, out[1], m.u32(16))), last_uniform), false);
    }
    const bool mixlo = name == "v_fma_mixlo_f16", mixhi = name == "v_fma_mixhi_f16";
    if (name != "v_fma_mix_f32" && !mixlo && !mixhi) return fail(std::string(name) + " (VOP3P)");
    const uint32_t sel = x.field(Field::OP_SEL), sel_hi = x.field(Field::OP_SEL_HI) | (x.field(Field::OP_SEL_HI_2) << 2);
    const uint32_t neg = x.field(Field::NEG), abs = x.field(Field::NEG_HI);
    // (OP_SEL bit 2 is src2's half, as for the others: mixlo / mixhi name the result's half.)
    const Field f[] = {Field::SRC0, Field::SRC1, Field::SRC2};
    Value s3[3];
    last_uniform = true;
    for (int k = 0; k < 3; ++k) {
      const uint32_t field = x.field(f[k]);
      Value a;
      if (!source(field, x, a)) return false;
      last_uniform = last_uniform && uniform(a);
      Value fv = (sel_hi >> k) & 1 ? f16_source(field, x, a, (sel >> k) & 1) : f32(a);
      if (fv == kNone) return false;
      if ((abs >> k) & 1) fv = dx_f32(6, {fv});  // FAbs
      if ((neg >> k) & 1) fv = fneg(fv);
      s3[k] = fv;
    }
    const bool plus_zero = x.field(Field::SRC2) == 128 && !(neg & 4) && !(abs & 4);
    Value r = plus_zero ? m.bin(dxil::Bin::Mul, s3[0], s3[1], dxil::kFastMath) : dx_f32(46, {s3[0], s3[1], s3[2]});
    if (x.field(Field::CLAMP)) r = dx_f32(7, {r});  // Saturate
    if (mixlo) {
      v[x.field(Field::VDST)] = half_reg(m.cast(dxil::Cast::FpTrunc, r, m.f16()), last_uniform);
      return true;
    }
    if (mixhi) return half_into_hi(x.field(Field::VDST), m.cast(dxil::Cast::FpTrunc, r, m.f16()), name);
    v[x.field(Field::VDST)] = mark(i32(r), last_uniform);
    return true;
  }
  Value sdwa_sel(Value a, uint32_t sel, bool sext) {
    if (sel >= 6) return a;
    if (sel == 4 && !sext && f16_bits(a)) return a;
    const uint32_t lo = sel <= 3 ? 8 * sel : (sel == 4 ? 0 : 16), bits = sel <= 3 ? 8 : 16;
    if (sext) {
      const Value up = lo + bits == 32 ? a : m.bin(dxil::Bin::Shl, a, m.u32(32 - lo - bits));
      return m.bin(dxil::Bin::AShr, up, m.u32(32 - bits));
    }
    if (lo + bits == 32) return m.bin(dxil::Bin::LShr, a, m.u32(lo));
    const Value sh = lo ? m.bin(dxil::Bin::LShr, a, m.u32(lo)) : a;
    return m.and_(sh, m.u32((1u << bits) - 1));
  }
  bool sdwa_raw = false;  // vop_sources: SDWA sources without their selection
  bool vop_sources(const rd::Instruction& x, Value* out, int n) {
    last_uniform = true;
    if (x.form == rd::Form::Sdwa) {
      if (n > 2) return fail("three sources in SDWA form");
      for (int k = 0; k < n; ++k) {
        const uint32_t r = x.field(k == 0 ? Field::VSRC0 : Field::VSRC1), sgpr = x.field(k == 0 ? Field::S0 : Field::S1);
        if (!source(sgpr ? r : 256 + r, x, out[k])) return false;
        if (!sdwa_raw) out[k] = sdwa_sel(out[k], x.field(k == 0 ? Field::SRC0_SEL : Field::SRC1_SEL), x.field(k == 0 ? Field::SRC0_SEXT : Field::SRC1_SEXT) != 0);
        last_uniform = last_uniform && uniform(out[k]);
      }
      return true;
    }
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
    if (x.form == rd::Form::Sdwa) {
      if (x.field(k == 0 ? Field::SRC0_ABS : Field::SRC1_ABS)) f = dx_f32(6, {f});
      if (x.field(k == 0 ? Field::SRC0_NEG : Field::SRC1_NEG)) f = m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), f);
      return f;
    }
    if (x.encoding != rd::Encoding::Vop3) return f;
    if ((x.field(Field::ABS) >> k) & 1) f = dx_f32(6, {f});  // FAbs
    if ((x.field(Field::NEG) >> k) & 1) f = m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), f);
    return f;
  }

  bool write_v(const rd::Instruction& x, Value r, bool is_float) {
    if (x.form == rd::Form::Sdwa) {
      if (const uint32_t o = x.field(Field::OMOD)) {
        if (!is_float) return fail("an output modifier on an integer (SDWA)");
        r = m.bin(dxil::Bin::Mul, r, m.f32c(o == 1 ? 2.0f : o == 2 ? 4.0f : 0.5f), dxil::kFastMath);
      }
      if (x.field(Field::CLAMP)) {
        if (!is_float) return fail("an integer clamp (SDWA)");
        r = dx_f32(7, {r});
      }
      const uint32_t sel = x.field(Field::DST_SEL), unused = x.field(Field::DST_UNUSED);
      if (sel < 6) {
        if (unused != 0) return fail(unused == 2 ? "SDWA dst_unused:UNUSED_PRESERVE (16-bit halves)" : "SDWA dst_unused:UNUSED_SEXT");
        Value ri = is_float ? i32(r) : r;
        if (sel == 5) ri = m.bin(dxil::Bin::Shl, ri, m.u32(16));
        else if (sel == 4) ri = m.and_(ri, m.u32(0xffff));
        else if (sel == 3) ri = m.bin(dxil::Bin::Shl, ri, m.u32(24));
        else if (sel == 0) ri = m.and_(ri, m.u32(0xff));
        else ri = m.bin(dxil::Bin::Shl, m.and_(ri, m.u32(0xff)), m.u32(8 * sel));
        v[x.field(Field::VDST)] = mark(ri, last_uniform);
        return true;
      }
    }
    if (is_float && x.encoding == rd::Encoding::Vop3) {
      // The output modifier: DXC's multiply by 2, 4 or 0.5 (x / 2) the back end folded in.
      if (const uint32_t o = x.field(Field::OMOD)) r = m.bin(dxil::Bin::Mul, r, m.f32c(o == 1 ? 2.0f : o == 2 ? 4.0f : 0.5f), dxil::kFastMath);
      if (x.field(Field::CLAMP)) r = dx_f32(7, {r});  // Saturate
    }
    v[x.field(Field::VDST)] = mark(is_float ? i32(r) : r, last_uniform);
    return true;
  }

  // The console's legacy multiply (v_mul_legacy_f32, the product in v_fma_legacy_f32: DX9's rule,
  // RDNA2 ISA): an operand of zero (exponent bits 0: denormals too) gives 0 whatever the other is,
  // infinities and NaNs included, where IEEE gives NaN. The GDK's compiler makes every fast
  // multiply one, so the title's programs rely on it: normalize(0) is 0 * rsq(0), pow(0, 0) is
  // exp(0 * log(0)). As in the translator (translate.cpp) and the reference (victory emit/lower.rs
  // legacy_mul). An operand that is a finite non-zero constant gives the plain product; a zero
  // constant gives 0.
  Value legacy_product(Value p0, Value p1, Value raw0, Value raw1) {
    uint32_t c = 0;
    for (const Value raw : {raw0, raw1}) {
      if (!constant(raw, c)) continue;
      if ((c & 0x7F800000u) == 0) return m.f32c(0.0f);
      if ((c & 0x7F800000u) != 0x7F800000u) return m.bin(dxil::Bin::Mul, p0, p1, dxil::kFastMath);
    }
    // The PC form tests |x| < FLT_MIN instead of the exponent bits: the same set (zeros and
    // denormals, whether the compare flushes them or not; NaN compares false), which AMD's PC
    // compiler makes one compare with an |abs| modifier, where the bits' test is an and, a compare
    // and a nor (RGA, gfx1201: 2.7 instructions a multiply over the plain product, against 4.1).
    // The console form keeps the bits' test its round trip matches.
    const auto zero = [&](Value f) {
      if (form == LiftForm::Pc) return m.cmp(dxil::Pred::FOlt, dx_f32(6, {f}), m.f32c(1.17549435e-38f));  // FAbs
      return m.cmp(dxil::Pred::IEq, m.and_(i32(f), m.u32(0x7F800000u)), m.u32(0));
    };
    // No NaN / infinity assumptions on the product: the select keeps what IEEE makes of them out.
    const Value product = m.bin(dxil::Bin::Mul, p0, p1, 0x18);  // NoSignedZeros | AllowReciprocal
    if (form == LiftForm::Pc) {
      // The rule changes the result only where one operand is zero and the other infinite or NaN.
      // An operand known finite needs no test of the other's zero (as with a finite constant
      // above: zero times it is zero); both finite, none at all (the console form keeps both
      // tests, which its round trip matches).
      const bool f0 = finite(p0), f1 = finite(p1);
      if (f0 && f1) return m.bin(dxil::Bin::Mul, p0, p1, dxil::kFastMath);
      if (f0 || f1) return m.select(zero(f0 ? p0 : p1), m.f32c(0.0f), product);
    }
    return m.select(m.or_(zero(p0), zero(p1)), m.f32c(0.0f), product);
  }

  // A float that is neither infinite nor NaN whatever the program's inputs: a finite constant,
  // saturate (NaN gives 0), an integer converted, the absolute value or negation, a select, sine
  // or cosine, or rounding of such values, and min / max that are bounded on both sides (D3D's
  // min and max give the other operand for a NaN: min(max(x, lo), hi), the median of three with
  // finite bounds). Arithmetic is left out: a product or sum of finite values can overflow.
  bool finite(Value x, int depth = 0) const {
    x = peel(x);
    uint32_t c = 0;
    if (fconst(x, c)) return (c & 0x7F800000u) != 0x7F800000u;
    if (depth > 16) return false;
    if (const auto it = finite_values.find(x); it != finite_values.end()) return it->second;
    const bool r = finite_of(x, depth);
    finite_values[x] = r;
    return r;
  }
  bool finite_of(Value x, int depth) const {
    std::vector<Value> g;
    Value a, b;
    uint32_t c = 0;
    if (dx_args(x, 7, g)) return true;  // Saturate
    if (cast_of(x, dxil::Cast::UiToFp, a) || cast_of(x, dxil::Cast::SiToFp, a)) return true;
    if (bin_of(x, dxil::Bin::Sub, a, b)) return fconst(a, c) && c == 0x80000000u && finite(b, depth + 1);  // -b
    for (const uint32_t op : {6u, 12u, 13u, 26u, 27u, 28u, 29u}) {  // FAbs, Cos, Sin, Round_ne / ni / pi / z
      if (dx_args(x, op, g)) return g.size() == 1 && finite(g[0], depth + 1);
    }
    for (const uint32_t op : {35u, 36u}) {  // FMax, FMin
      if (!dx_args(x, op, g)) continue;
      if (g.size() != 2) return false;
      // max(a, b) is finite when one is finite and the other never +inf (a NaN gives the other
      // operand): a min with a finite operand; min alike with a max.
      const bool f0 = finite(g[0], depth + 1), f1 = finite(g[1], depth + 1);
      if (f0 && f1) return true;
      if (!f0 && !f1) return false;
      std::vector<Value> h;
      if (!dx_args(f0 ? g[1] : g[0], op == 35 ? 36 : 35, h) || h.size() != 2) return false;
      return finite(h[0], depth + 1) || finite(h[1], depth + 1);
    }
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op == dxil::Op::Select && in.ops.size() == 3) return finite(in.ops[1], depth + 1) && finite(in.ops[2], depth + 1);
    return false;
  }
  mutable std::unordered_map<Value, bool> finite_values;  // (finite: values never change once made)

  // v_fma_legacy_f32 (the GDK's v_mad_legacy_f32): what the back end makes of 1 - saturate(a * b)
  // (a / b is a * rcp(b)): -a, b, 1.0 clamp, the product's first operand in src0 unless it is a
  // constant (the constant goes first and the negation to the other); 1 - saturate(-(a * b)) is
  // the same without a negation. Otherwise a fast multiply and add (or subtract).
  bool fma_legacy(const rd::Instruction& x, Value (&a)[3]) {
    if (!vop_sources(x, a, 3)) return false;
    const uint32_t neg = x.field(Field::NEG), abs = x.field(Field::ABS);
    const auto operand = [&](int k) {
      const Value f = f32(a[k]);
      return (abs >> k) & 1 ? dx_f32(6, {f}) : f;  // FAbs
    };
    Value p0 = operand(0), p1 = operand(1);
    Value r0 = a[0], r1 = a[1];
    if (m.is_constant(peel(p0)) && !m.is_constant(peel(p1))) std::swap(p0, p1), std::swap(r0, r1);
    const Value product = legacy_product(p0, p1, r0, r1);
    const bool negated = ((neg ^ (neg >> 1)) & 1) != 0;
    uint32_t c = 0;
    if (x.field(Field::CLAMP) && !x.field(Field::OMOD) && !((neg | abs) & 4) && constant(a[2], c) && c == 0x3f800000u) {
      const Value t = negated ? product : m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), product, dxil::kFastMath);
      const Value r = m.bin(dxil::Bin::Sub, m.f32c(1.0f), dx_f32(7, {t}), dxil::kFastMath);  // 1 - Saturate
      v[x.field(Field::VDST)] = mark(i32(r), last_uniform);
      return true;
    }
    if ((neg & 4) && negated) return fail("v_fma_legacy_f32 of -(a * b) - c");
    const Value c2 = operand(2);
    Value r;
    if (negated) r = m.bin(dxil::Bin::Sub, c2, product, dxil::kFastMath);
    else if (neg & 4) r = m.bin(dxil::Bin::Sub, product, c2, dxil::kFastMath);
    else r = m.bin(dxil::Bin::Add, product, c2, dxil::kFastMath);
    return write_v(x, r, true);
  }

  // A pixel or compute program's derivatives (ddx / ddy: DXIL DerivCoarseX / Y, DerivFineX / Y,
  // ops 83-86; compute's are SM 6.6's, its quads of threads: the back end enters whole quad mode
  // for them, which a LaneSwizzle does not ask for: 100f2711 and 11 more):
  // the back end reads lanes of the quad (ds_swizzle or DPP quad_perm) and subtracts them. A quad
  // read in a pixel program is first a stand-in (the value and the pattern, quad_reads); a
  // v_sub_f32 of two of one value in a derivative's patterns is the derivative (derivative()); a
  // stand-in still used otherwise is learned (kQuadHint, by its place) and the program lifted
  // again with the quad read made there (docs/notes/decompile-ps.md).
  static constexpr uint32_t kQuadHint = 0x60000;
  struct QuadRead {
    Value val = kNone;
    uint32_t pattern = 0;  // q0 | q1 << 2 | q2 << 4 | q3 << 6 (DPP's quad_perm control)
    size_t at = 0;
  };
  std::map<Value, QuadRead> quad_reads;
  bool quad_stand_in(Value val, const uint32_t q[4], Value& r) {
    if ((p.stage != HwStage::Ps && p.stage != HwStage::Cs) || !hints || hints->count({pos, kQuadHint})) return false;
    r = m.xor_(m.undef(m.i32()), m.u32(0x9ad00000u | static_cast<uint32_t>(quad_reads.size())));
    quad_reads[r] = {val, q[0] | q[1] << 2 | q[2] << 4 | q[3] << 6, pos};
    return true;
  }
  bool derivative(const rd::Instruction& x, std::string_view name, bool& done) {
    done = false;
    if (quad_reads.empty() || x.form != rd::Form::Plain) return true;
    const bool v3 = x.encoding == rd::Encoding::Vop3;
    if (v3 && (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::OMOD) || x.field(Field::CLAMP))) return true;
    uint32_t f0 = x.field(Field::SRC0), f1 = v3 ? x.field(Field::SRC1) : 256 + x.field(Field::VSRC1);
    if (f0 < 256 || f1 < 256) return true;
    if (name == "v_subrev_f32") std::swap(f0, f1);
    const auto a = quad_reads.find(v[f0 - 256]), b = quad_reads.find(v[f1 - 256]);
    if (a == quad_reads.end() || b == quad_reads.end() || a->second.val != b->second.val) return true;
    // (minuend, subtrahend) patterns: coarse x [1,1,1,1] - [0,0,0,0], coarse y [2,2,2,2] - [0,0,0,0],
    // fine x [1,1,3,3] - [0,0,2,2], fine y [2,3,2,3] - [0,1,0,1].
    static const uint32_t kDerivs[4][3] = {{0x55, 0x00, 83}, {0xAA, 0x00, 84}, {0xF5, 0xA0, 85}, {0xEE, 0x44, 86}};
    for (const auto& d : kDerivs) {
      if (a->second.pattern != d[0] || b->second.pattern != d[1]) continue;
      done = true;
      derivatives = true;
      return write_v(x, dx_f32(d[2], {f32(a->second.val)}), true);
    }
    return true;
  }
  // A quad permute (each lane of a quad reads lane q[i] of it) as HLSL's quad ops:
  // QuadReadLaneAt when every lane reads the same one, QuadReadAcrossX / Y / Diagonal for the
  // three swaps. Anything else is not a quad op HLSL has.
  bool quad_perm(Value val, const uint32_t q[4], Value& r) {
    const dxil::Type t = m.type_of(val) == m.f32() ? m.f32() : m.i32();
    if (t == m.i32()) val = i32(val);
    if (q[0] == q[1] && q[1] == q[2] && q[2] == q[3]) {
      r = m.dx_call(122, "quadReadLaneAt", t, t, {t, m.i32()}, dxil::Attr::None, {val, m.u32(q[0])});
      return true;
    }
    static const uint32_t kOps[3][4] = {{1, 0, 3, 2}, {2, 3, 0, 1}, {3, 2, 1, 0}};
    for (uint32_t k = 0; k < 3; ++k) {
      if (q[0] == kOps[k][0] && q[1] == kOps[k][1] && q[2] == kOps[k][2] && q[3] == kOps[k][3]) {
        r = m.dx_call(123, "quadOp", t, t, {t, m.i8()}, dxil::Attr::None, {val, m.u8(static_cast<uint8_t>(k))});
        return true;
      }
    }
    // Any other permute: lane i of a quad reads lane q[i], its own (i ^ q[i] = 0) or across X
    // (1), Y (2) or the diagonal (3): each lane's from those swaps by its index in the quad
    // (WaveGetLaneIndex() & 3: [0, 0, 2, 2] is `i & 1 ? QuadReadAcrossX(x) : x`).
    Value by_op[4] = {val, kNone, kNone, kNone};
    for (uint32_t i = 0; i < 4; ++i) {
      if (q[i] > 3) return false;
      const uint32_t k = i ^ q[i];
      if (k && by_op[k] == kNone) by_op[k] = m.dx_call(123, "quadOp", t, t, {t, m.i8()}, dxil::Attr::None, {val, m.u8(static_cast<uint8_t>(k - 1))});
    }
    const Value quad_lane = m.and_(lane_index(), m.u32(3));
    r = by_op[3 ^ q[3]];
    for (uint32_t i = 3; i-- > 0;) {
      const Value here = by_op[i ^ q[i]];
      if (here != r) r = m.select(m.cmp(dxil::Pred::IEq, quad_lane, m.u32(i)), here, r);
    }
    return true;
  }
  // v_mov_b32 in DPP16 form with a quad_perm control and all rows and banks written: the quad
  // ops (the GDK has no DPP intrinsic, so these come from HLSL's own quad reads).
  bool dpp_mov(const rd::Instruction& x, std::string_view name) {
    const uint32_t ctrl = x.field(Field::DPP_CTRL);
    if (x.form != rd::Form::Dpp16 || ctrl > 0xFF || x.field(Field::ROW_MASK) != 0xF || x.field(Field::BANK_MASK) != 0xF ||
        x.field(Field::SRC0_NEG) || x.field(Field::SRC0_ABS)) {
      return fail(std::string(name) + " in DPP form (control " + std::to_string(ctrl) + ")");
    }
    const uint32_t src = x.field(Field::VSRC0), vd = x.field(Field::VDST);
    const Value val = v[src];
    if (val == kNone) return fail("v" + std::to_string(src) + " read before written");
    const uint32_t q[4] = {ctrl & 3, (ctrl >> 2) & 3, (ctrl >> 4) & 3, (ctrl >> 6) & 3};
    Value r;
    if (quad_stand_in(val, q, r)) {
      v[vd] = r;
      return true;
    }
    if (!quad_perm(val, q, r)) return fail(std::string(name) + " of quad permute " + std::to_string(ctrl));
    v[vd] = mark(r, false);
    return true;
  }

  // An f16 operand as a min16float: an f16 inline constant (0, +-0.5, 1, 2, 4) or literal's low
  // half; else a register's low or high half (half_of).
  Value f16_operand(uint32_t field, const rd::Instruction& x, bool hi) {
    static const uint16_t kInline[] = {0x3800, 0xB800, 0x3C00, 0xBC00, 0x4000, 0xC000, 0x4400, 0xC400};
    if (field == 128) return m.const_float(m.f16(), 0);
    if (field >= 240 && field <= 247) return m.const_float(m.f16(), kInline[field - 240]);
    if (field == kLiteral) return m.const_float(m.f16(), x.literal() & 0xFFFFu);
    Value a;
    if (!source(field, x, a)) return kNone;
    last_uniform = last_uniform && uniform(a);
    return half_of(a, hi);
  }
  // v_add / sub / subrev / mul / max / min / rcp / fma / fmac_f16 (VOP1, VOP2, VOP3, SDWA):
  // min16float arithmetic on the sources' halves (SDWA WORD_1 or VOP3 op_sel: the high half),
  // the result in the low half; the high half of the destination kept (GFX10) unless SDWA pads it
  // with zeros. rcp: 1 / x (fdiv); fma, fmac (into the destination's low half): FMad.
  bool f16_binary(const rd::Instruction& x, std::string_view name) {
    const bool sdwa = x.form == rd::Form::Sdwa, vop3 = x.encoding == rd::Encoding::Vop3;
    // (abs on the sources, clamp and omod on the result: fabs, saturate, a multiply.)
    if (vop3 && (x.field(Field::OP_SEL) & 8)) return fail(std::string(name) + " with modifiers");
    // SDWA's destination: the whole register (the high half zero), WORD_0 or WORD_1 with the
    // other half kept (UNUSED_PRESERVE) or zero (UNUSED_PAD).
    const uint32_t dsel = sdwa ? x.field(Field::DST_SEL) : 4, dunused = sdwa ? x.field(Field::DST_UNUSED) : 2;
    if (dsel < 4 || dunused == 1 || (dsel == 5 && dunused != 2)) return fail(std::string(name) + " in SDWA form into a byte or sign-extended");
    const bool into_hi = dsel == 5, keep = dsel != 6 && dunused == 2;
    last_uniform = true;
    const bool fmac = name == "v_fmac_f16";
    static const std::pair<const char*, uint32_t> kUnary[] = {{"v_exp_f16", 21}, {"v_fract_f16", 22}, {"v_log_f16", 23}, {"v_sqrt_f16", 24}, {"v_rsq_f16", 25},
                                                                   {"v_rndne_f16", 26}, {"v_floor_f16", 27}, {"v_ceil_f16", 28}, {"v_trunc_f16", 29},
                                                                   {"v_sin_f16", 13}, {"v_cos_f16", 12}};
    uint32_t unary = 0;
    for (const auto& [un, op] : kUnary) {
      if (name == un) unary = op;
    }
    const int n = name == "v_rcp_f16" || unary ? 1 : name == "v_fma_f16" || name == "v_med3_f16" ? 3 : 2;
    if (n == 3 && !vop3) return fail(std::string(name) + " outside VOP3");
    Value h[3];
    for (int k = 0; k < n; ++k) {
      uint32_t field;
      bool hi = false, neg = false, abs = false;
      if (sdwa) {
        const uint32_t r = x.field(k == 0 ? Field::VSRC0 : Field::VSRC1);
        field = x.field(k == 0 ? Field::S0 : Field::S1) ? r : 256 + r;
        const uint32_t sel = x.field(k == 0 ? Field::SRC0_SEL : Field::SRC1_SEL);
        if (sel < 4) return fail(std::string(name) + " of a byte (SDWA)");
        hi = sel == 5;
        neg = x.field(k == 0 ? Field::SRC0_NEG : Field::SRC1_NEG) != 0;
        abs = x.field(k == 0 ? Field::SRC0_ABS : Field::SRC1_ABS) != 0;
      } else if (vop3) {
        field = x.field(k == 0 ? Field::SRC0 : k == 1 ? Field::SRC1 : Field::SRC2);
        hi = (x.field(Field::OP_SEL) >> k) & 1;
        neg = (x.field(Field::NEG) >> k) & 1;
        abs = (x.field(Field::ABS) >> k) & 1;
      } else {
        field = k == 0 ? x.field(Field::SRC0) : 256 + x.field(Field::VSRC1);
      }
      h[k] = f16_operand(field, x, hi);
      if (h[k] == kNone) return false;
      if (abs) h[k] = m.dx_call(6, "unary", m.f16(), m.f16(), {m.f16()}, dxil::Attr::ReadNone, {h[k]});  // FAbs
      if (neg) h[k] = m.bin(dxil::Bin::Sub, m.const_float(m.f16(), 0x8000u), h[k]);
    }
    const auto binary = [&](uint32_t op, Value p, Value q) {
      return m.dx_call(op, "binary", m.f16(), m.f16(), {m.f16(), m.f16()}, dxil::Attr::ReadNone, {p, q});
    };
    const auto fmad = [&](Value p, Value q, Value c) {
      return m.dx_call(46, "tertiary", m.f16(), m.f16(), {m.f16(), m.f16(), m.f16()}, dxil::Attr::ReadNone, {p, q, c});
    };
    Value acc = kNone;
    if (fmac) {
      if (v[x.field(Field::VDST)] == kNone) return fail(std::string(name) + " into an unwritten register");
      acc = half_of(v[x.field(Field::VDST)], vop3 && (x.field(Field::OP_SEL) & 4));
      last_uniform = last_uniform && uniform(v[x.field(Field::VDST)]);
    }
    if (name == "v_sin_f16" || name == "v_cos_f16") {
      // sin / cos of a min16float: the turns fma(x, 1/2pi, -trunc(x * 1/2pi)) read back to x; else
      // of turns * 2pi (the same function the hardware computes).
      Value angle = kNone;
      std::vector<Value> g, tr;
      Value nb, nt, ma, mb;
      const auto c16 = [&](Value v, uint32_t bits) {
        const dxil::ValueInfo& vi = m.value(v);
        return vi.kind == dxil::ValueKind::Float && m.type_of(v) == m.f16() && static_cast<uint32_t>(vi.bits) == bits;
      };
      if (dx_args(h[0], 46, g) && g.size() == 3 && c16(g[1], 0x3118u) && bin_of(g[2], dxil::Bin::Sub, nb, nt) && c16(nb, 0x8000u) &&
          dx_args(nt, 29, tr) && tr.size() == 1 && bin_of(tr[0], dxil::Bin::Mul, ma, mb) &&
          ((c16(ma, 0x3118u) && same(mb, g[0])) || (c16(mb, 0x3118u) && same(ma, g[0])))) {
        angle = g[0];
      }
      if (angle == kNone) angle = m.bin(dxil::Bin::Mul, h[0], m.const_float(m.f16(), 0x4648u), dxil::kFastMath);
      const Value sc = m.dx_call(name == "v_cos_f16" ? 12 : 13, "unary", m.f16(), m.f16(), {m.f16()}, dxil::Attr::ReadNone, {angle});
      if (into_hi) return half_into_hi(x.field(Field::VDST), sc, name);
      half_into_lo(x.field(Field::VDST), sc, keep);
      return true;
    }
    const Value r = unary                    ? m.dx_call(unary, "unary", m.f16(), m.f16(), {m.f16()}, dxil::Attr::ReadNone, {h[0]})
                    : name == "v_rcp_f16"    ? m.bin(dxil::Bin::SDiv, m.const_float(m.f16(), 0x3C00u), h[0])
                    : name == "v_fma_f16"    ? fmad(h[0], h[1], h[2])
                    : name == "v_med3_f16"   ? (form == LiftForm::Console ? xbox_call(kMed3F16, m.f16(), {h[0], h[1], h[2]})
                                                                          : binary(35, binary(36, h[0], h[1]), binary(36, binary(35, h[0], h[1]), h[2])))
                    : fmac                   ? fmad(h[0], h[1], acc)
                    : name == "v_add_f16"    ? m.bin(dxil::Bin::Add, h[0], h[1], dxil::kFastMath)
                    : name == "v_sub_f16"    ? m.bin(dxil::Bin::Sub, h[0], h[1], dxil::kFastMath)
                    : name == "v_subrev_f16" ? m.bin(dxil::Bin::Sub, h[1], h[0], dxil::kFastMath)
                    : name == "v_mul_f16"    ? m.bin(dxil::Bin::Mul, h[0], h[1], dxil::kFastMath)
                    : name == "v_max_f16"    ? binary(35, h[0], h[1])
                                             : binary(36, h[0], h[1]);
    const uint32_t dst = x.field(Field::VDST);
    Value res = r;
    if (const uint32_t o = (vop3 || sdwa) ? x.field(Field::OMOD) : 0) {
      res = m.bin(dxil::Bin::Mul, res, m.const_float(m.f16(), o == 1 ? 0x4000u : o == 2 ? 0x4400u : 0x3800u), dxil::kFastMath);  // 2, 4, 0.5
    }
    if ((vop3 || sdwa) && x.field(Field::CLAMP)) res = m.dx_call(7, "unary", m.f16(), m.f16(), {m.f16()}, dxil::Attr::ReadNone, {res});  // Saturate
    if (into_hi) return half_into_hi(dst, res, name);
    half_into_lo(dst, res, keep);
    return true;
  }

  // A local array the back end keeps in VGPRs (DXC's `float a[N]` indexed by a value): v_movrels
  // vD, vS reads v[S + M0], v_movreld vD, x writes v[D + M0]. Per thread: a select over the
  // elements (the read), each element a select of the value or what it held (the write).
  // The PC form: every register M0 can name, from the base to the program's last VGPR (the
  // hardware's range; ref\larp's lowering of v_movrel* too). The array's own length is not in the
  // code, and an index the program never makes selects nothing, so the wider range changes no
  // result. The guesses below cut arrays short: CS_WriteRasterClassificationResults (9c0b80d5)
  // keeps each lane's rank in 25 lists at v5 + M0, M0 the list; "the registers written from its
  // base" made it v5-v8, lists 4-24 took list 0's rank, lanes wrote one slot and the sun shadow's
  // tiles they lost were never drawn (docs/notes/picture-audit.md, section 18). Bases one apart
  // (MS_VS_OctaSLOD's v18, v19, v20: one array read at three offsets) made arrays of one.
  // The console form (the round trip to the game's code) keeps the guesses: the array DXC made
  // is the length the code was compiled from. It runs from its base to the next array's base
  // (the arrays the program indexes, in register order); the last one as far as the others'
  // stride, else over the registers written from its base.
  uint32_t movrel_extent(uint32_t base, bool write) const {
    if (form == LiftForm::Pc) {
      const uint32_t top = p.vgprs ? std::min<uint32_t>(p.vgprs, 256) : 256;
      return top > base ? top - base : (write ? 1u : 0u);
    }
    const auto it = movrel_bases.upper_bound(base);
    if (it != movrel_bases.end()) return *it - base;
    uint32_t stride = 0, prev = kNone;
    for (const uint32_t b : movrel_bases) {
      if (prev != kNone) stride = std::max(stride, b - prev);
      prev = b;
    }
    if (stride) return std::min(stride, 256 - base);
    uint32_t n = 0;
    while (base + n < 256 && v[base + n] != kNone) ++n;
    if (write && !n) n = 1;
    return n;
  }
  bool movrel(const rd::Instruction& x, std::string_view name) {
    if (x.form != rd::Form::Plain || x.encoding != rd::Encoding::Vop1) return fail(std::string(name) + " not in VOP1 form");
    const S& r = s[kM0];
    if (r.kind != SKind::Value || r.v == kNone) return fail(std::string(name) + " with an unknown M0");
    const Value idx = r.v;
    if (name == "v_movrels_b32") {
      const uint32_t src = x.field(Field::SRC0);
      if (src < 256) return fail("v_movrels_b32 of a non-VGPR");
      const uint32_t base = src - 256, n = movrel_extent(base, false);
      Value out = kNone;
      for (uint32_t k = 0; k < n; ++k) {
        const Value e = v[base + k];
        if (e == kNone) continue;
        out = out == kNone ? e : m.select(m.cmp(dxil::Pred::IEq, idx, m.u32(k)), e, out);
      }
      if (out == kNone) return fail("v_movrels_b32 of an array no path wrote");
      v[x.field(Field::VDST)] = mark(out, false);
      return true;
    }
    Value a[3];
    if (!vop_sources(x, a, 1)) return false;
    const uint32_t base = x.field(Field::VDST);
    uint32_t n = movrel_extent(base, true);
    if (hints) {  // (the array's end learned by an earlier attempt: movrel_hides)
      const auto it = hints->lower_bound({last_here, kMovrelEndHint});
      if (it != hints->end() && it->first.first == last_here && it->first.second < kMovrelEndHint + 0x10000) n = std::min(n, it->first.second - kMovrelEndHint);
    }
    for (uint32_t k = 0; k < n; ++k) {
      Value& e = v[base + k];
      Value old = e;
      // (The PC form: an element no path wrote yet holds undef, not this value: in a loop that
      // fills the array an element at a time, the others keep theirs (movrel_from_undef).)
      if (old == kNone && form == LiftForm::Pc) movrel_undefs.insert(old = m.undef(m.i32()));
      e = mark(old == kNone ? a[0] : m.select(m.cmp(dxil::Pred::IEq, idx, m.u32(k)), a[0], old), false);
      if (old != kNone && e != old && e != a[0]) movrel_wraps[e] = {last_here, k, old};
      vcopy.erase(base + k);
    }
    return true;
  }
  // A register a v_movreld wrote over undef (the element no path held), through its writes: a
  // loop that fills the array carries it, though no path into the loop holds it (the latch
  // learns 'p', enter_loop makes its phi from undef).
  std::unordered_set<Value> movrel_undefs;
  bool movrel_from_undef(Value x) const {
    size_t steps = 0;
    for (auto it = movrel_wraps.find(x); it != movrel_wraps.end() && ++steps <= 256; it = movrel_wraps.find(it->second.old)) {
      if (movrel_undefs.contains(it->second.old)) return true;
    }
    return false;
  }
  // The PC form's v_movreld selects over every register past its base (movrel_extent): each such
  // select by the write that made it, the element and what the register held. A register the code
  // reads after the write as the value it held before (a value the walk must know again, as the
  // lane index a WaveIsFirstLane compare reads) is not the array's: the compiler keeps a live value
  // out of an indexed write's reach, so the array ends below it. That end is learned for the write
  // (kMovrelEndHint + elements, by the write's place) and the program lifted again; reads of such
  // a register in other uses are exact as they are (the select's other elements are never chosen).
  static constexpr uint32_t kMovrelEndHint = 0xC0000;
  struct MovrelWrap {
    size_t at;
    uint32_t k;
    Value old;
  };
  std::unordered_map<Value, MovrelWrap> movrel_wraps;
  bool movrel_hides(Value x, const std::unordered_set<Value>& wanted) {
    if (!hints) return false;
    std::vector<MovrelWrap> chain;
    for (auto it = movrel_wraps.find(x); it != movrel_wraps.end() && chain.size() < 256; it = movrel_wraps.find(it->second.old)) {
      chain.push_back(it->second);
      if (!wanted.contains(it->second.old)) continue;
      for (const MovrelWrap& w : chain) (*hints)[{w.at, kMovrelEndHint + w.k}] = 'm';
      retry = true;
      return true;
    }
    return false;
  }

  bool valu(const rd::Instruction& x, std::string_view name) {
    if (name == "v_sub_f32" || name == "v_subrev_f32") {
      bool done = false;
      if (!derivative(x, name, done)) return false;
      if (done) return true;
    }
    // A pixel program's interpolation in VOP3 form (16-bit attributes; lift_ps.cpp): an f16 result
    // is a min16float's register (half_reg).
    if (name.starts_with("v_interp_")) {
      if (p.stage != HwStage::Ps) return fail(std::string(name) + " outside a pixel program");
      Value r = kNone;
      bool half = false;
      if (!ps.interp_vop3(x, name, v, r, half, error)) return false;
      v[x.field(Field::VDST)] = half ? half_reg(r, false) : r;
      return true;
    }
    if (name == "v_add_f16" || name == "v_sub_f16" || name == "v_subrev_f16" || name == "v_mul_f16" || name == "v_max_f16" || name == "v_min_f16" ||
        name == "v_rcp_f16" || name == "v_fma_f16" || name == "v_fmac_f16" || name == "v_exp_f16" || name == "v_fract_f16" || name == "v_log_f16" || name == "v_rndne_f16" || name == "v_floor_f16" || name == "v_ceil_f16" || name == "v_trunc_f16" || name == "v_sin_f16" || name == "v_cos_f16" ||
        name == "v_sqrt_f16" || name == "v_rsq_f16" || name == "v_med3_f16") {
      if (x.form != rd::Form::Plain && x.form != rd::Form::Sdwa) return fail(std::string(name) + " in DPP form");
      return f16_binary(x, name);
    }
    if (name == "v_movrels_b32" || name == "v_movreld_b32") return movrel(x, name);
    if (name == "v_cvt_f32_f64" || name == "v_cvt_i32_f64" || name == "v_cvt_u32_f64") {
      // A double (two registers, low first; a 64-bit wave sum's) to float or an integer.
      if (x.form != rd::Form::Plain || (x.encoding == rd::Encoding::Vop3 && (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::OMOD) || x.field(Field::CLAMP)))) {
        return fail(std::string(name) + " with modifiers");
      }
      const uint32_t f = x.field(Field::SRC0);
      Value lo, hi;
      if (!source(f, x, lo) || !source(f + 1, x, hi)) return false;
      const dxil::Type tl = m.i64();
      const Value w = m.or_(m.cast(dxil::Cast::ZExt, i32(lo), tl), m.bin(dxil::Bin::Shl, m.cast(dxil::Cast::ZExt, i32(hi), tl), m.u64(32)));
      const Value d = m.bitcast(w, m.f64());
      if (name == "v_cvt_f32_f64") return write_v(x, m.cast(dxil::Cast::FpTrunc, d, m.f32()), true);
      return write_v(x, m.cast(name == "v_cvt_i32_f64" ? dxil::Cast::FpToSi : dxil::Cast::FpToUi, d, m.i32()), false);
    }
    if (name == "v_swap_b32") {
      // Two VGPRs exchanged (the back end's register shuffle).
      if (x.form != rd::Form::Plain) return fail(std::string(name) + " in SDWA or DPP form");
      const uint32_t s0 = x.field(Field::SRC0), vd = x.field(Field::VDST);
      if (s0 < 256) return fail(std::string(name) + " of a non-VGPR");
      std::swap(v[s0 - 256], v[vd]);
      return true;
    }
    if (name == "v_mov_b32" && x.form != rd::Form::Plain && x.form != rd::Form::Sdwa) return dpp_mov(x, name);
    if (x.form != rd::Form::Plain && x.form != rd::Form::Sdwa) return fail(std::string(name) + " in DPP form");
    if (name == "v_writelane_b32" || name == "v_readlane_b32") return lane_spill(x, name);
    if (x.encoding == rd::Encoding::Vopc || name.starts_with("v_cmp")) return compare(x, name);
    Value a[3];
    if (name == "v_mul_u32_u24") {
      if (!vop_sources(x, a, 2)) return false;
      return write_v(x, mul24(a[0], a[1], kNone), false);
    }
    if (name == "v_xnor_b32") {  // ~(a ^ b)
      if (!vop_sources(x, a, 2)) return false;
      return write_v(x, m.xor_(m.xor_(a[0], a[1]), m.u32(0xFFFFFFFFu)), false);
    }
    if (name == "v_mul_i32_i24" || name == "v_mad_i32_i24") {
      const bool mad = name == "v_mad_i32_i24";
      if (!vop_sources(x, a, mad ? 3 : 2)) return false;
      if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::CLAMP) || x.field(Field::OMOD))) return fail(std::string(name) + " with clamp");
      return write_v(x, mul_i24(a[0], a[1], mad ? a[2] : kNone), false);
    }
    struct Int2 {
      const char* name;
      dxil::Bin op;
      bool swap;
    };
    static const Int2 int2[] = {
        {"v_add_nc_u32", dxil::Bin::Add, false}, {"v_sub_nc_u32", dxil::Bin::Sub, false}, {"v_subrev_nc_u32", dxil::Bin::Sub, true},
        {"v_and_b32", dxil::Bin::And, false},    {"v_or_b32", dxil::Bin::Or, false},      {"v_xor_b32", dxil::Bin::Xor, false},
        {"v_mul_lo_u32", dxil::Bin::Mul, false},
    };
    for (const Int2& o : int2) {
      if (name == o.name) {
        if (!vop_sources(x, a, 2)) return false;
        if (o.op == dxil::Bin::Add) return write_v(x, add(a[0], a[1]), false);
        // x - (x / d) * d: DXC's `x % d` (the back end expands the urem: 87de3b1a's x % 9).
        if (o.op == dxil::Bin::Sub) {
          const Value l = o.swap ? a[1] : a[0], r = o.swap ? a[0] : a[1];
          Value q, k, xx, dd;
          uint32_t kc = 0, dc = 0;
          if (bin_of(r, dxil::Bin::Mul, q, k) && (constant(k, kc) || (std::swap(q, k), constant(k, kc))) && bin_of(q, dxil::Bin::UDiv, xx, dd) &&
              constant(dd, dc) && dc == kc && same(xx, l)) {
            return write_v(x, mark(m.bin(dxil::Bin::URem, xx, dd), uniform(xx)), false);
          }
        }
        uint32_t c = 0;
        if (o.op == dxil::Bin::And && constant(a[0], c) && c == 0xFFFFu && f16_bits(a[1])) return write_v(x, a[1], false);
        if (!write_v(x, o.swap ? m.bin(o.op, a[1], a[0]) : m.bin(o.op, a[0], a[1]), false)) return false;
        // A register's low half alone (a half two to a register, e.g. a 16-bit sample's): the half.
        if (o.op == dxil::Bin::And && c == 0xFFFFu && x.form == rd::Form::Plain) {
          if (const auto it = halves.find(a[1]); it != halves.end()) halves[v[x.field(Field::VDST)]] = it->second;
        }
        return true;
      }
    }
    // A static const table's element address made in scalars (the code's address plus a uniform
    // byte offset, s_add_u32 / s_addc_u32) and moved to the VGPRs a load reads: the stand-in the
    // v_add_co_u32 form below makes (36301d50).
    if (name == "v_mov_b32" && x.form == rd::Form::Plain && x.field(Field::SRC0) < kVcc) {
      const S& c = s[x.field(Field::SRC0)];
      if (c.kind == SKind::CodeHi) {
        v[x.field(Field::VDST)] = mark(m.u32(0), true);
        return true;
      }
      if (c.kind == SKind::CodeLo) {
        const Value off = c.v != kNone ? c.v : m.u32(0);
        const Value ptr = m.xor_(off, m.u32(0xC0DE0000u));
        table_ptr[ptr] = {c.a, off};
        v[x.field(Field::VDST)] = mark(ptr, uniform(off));
        return true;
      }
    }
    // An element of a static const table: the table's address (the code's) plus the byte offset,
    // as 64 bits (the carry into the high half).
    if ((name == "v_add_co_u32" || name == "v_add_co_ci_u32") && (x.encoding == rd::Encoding::Vop3 || (x.encoding == rd::Encoding::Vop2 && x.form == rd::Form::Plain))) {
      const bool v3 = x.encoding == rd::Encoding::Vop3;  // (VOP2: the carry in VCC)
      const uint32_t f0 = x.field(Field::SRC0), f1 = v3 ? x.field(Field::SRC1) : 256 + x.field(Field::VSRC1);
      const SKind want = name == "v_add_co_u32" ? SKind::CodeLo : SKind::CodeHi;
      const int k = f0 < kVcc && s[f0].kind == want ? 0 : f1 < kVcc && s[f1].kind == want ? 1 : -1;
      if (k >= 0) {
        const uint32_t fc = k ? f1 : f0, fo = k ? f0 : f1;
        if (s[fc].v != kNone) return fail(std::string(name) + " of a code address plus a scalar offset");
        const uint32_t co = v3 ? x.field(Field::SDST) : kVcc, addr = s[fc].a;
        const auto drop_carry = [&] {  // (after the reads: the carry may go where the address was)
          if (co < s.size()) {
            s[co] = S{};
            if (wave64 && co + 1 < s.size()) s[co + 1] = S{};
          }
        };
        if (name == "v_add_co_ci_u32") {
          uint32_t z = 1;
          Value o;
          if (!source(fo, x, o) || (!(constant(o, z) && z == 0) && !wide_hi.contains(o))) return fail(std::string(name) + " of a code address's high half and a value");
          drop_carry();
          v[x.field(Field::VDST)] = mark(m.u32(0), true);
          return true;
        }
        Value off;
        if (!source(fo, x, off)) return false;
        drop_carry();
        const Value ptr = m.xor_(off, m.u32(0xC0DE0000u));  // a stand-in only the table's loads read
        table_ptr[ptr] = {addr, off};
        v[x.field(Field::VDST)] = mark(ptr, uniform(off));
        return true;
      }
    }
    // A 32-bit add or subtract with its carry (borrow) out: the sum, and the carry as a lane's bit
    // (`sum < a`; a borrow `a < b`), for a v_add_co_ci or a compare that may read it.
    if (name == "v_add_co_u32" || name == "v_sub_co_u32" || name == "v_subrev_co_u32") {
      const bool v3 = x.encoding == rd::Encoding::Vop3;
      if (v3 && x.field(Field::CLAMP)) return fail(std::string(name) + " with clamp");
      if (!vop_sources(x, a, 2)) return false;
      const bool sub = name != "v_add_co_u32", rev = name == "v_subrev_co_u32";
      const Value l = rev ? a[1] : a[0], r2 = rev ? a[0] : a[1];
      const Value r = sub ? m.sub(l, r2) : m.add(l, r2);
      const Value carry = sub ? m.cmp(dxil::Pred::IUlt, l, r2) : m.cmp(dxil::Pred::IUlt, r, l);
      const uint32_t co = v3 ? compare_dst(x) : kVcc;
      if (co >= kExecLo - 1 && co != kNull) return fail(std::string(name) + " carry into EXEC");
      const bool uni = uniform(a[0]) && uniform(a[1]);
      if (!write_v(x, r, false)) return false;
      if (co < s.size()) set_mask(co, mark(carry, uni));
      return true;
    }
    // A bool added or taken away (DXC's `add (zext c), u` / `sub u, (zext c)`; the lab): the
    // carry in is the compare's bit; the carry out is not read.
    if (name == "v_add_co_ci_u32" || name == "v_sub_co_ci_u32" || name == "v_subrev_co_ci_u32") {
      const bool v3 = x.encoding == rd::Encoding::Vop3;
      if (v3 && (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP))) return fail(std::string(name) + " with modifiers");
      Value bit;
      if (!mask(v3 ? x.field(Field::SRC2) : kVcc, bit)) return false;
      if (!vop_sources(x, a, 2)) return false;
      const Value c = m.cast(dxil::Cast::ZExt, bit, m.i32());
      uint32_t k = 1;
      const bool zero0 = constant(a[0], k) && k == 0;
      Value r;
      if (name == "v_add_co_ci_u32") r = zero0 ? m.add(c, a[1]) : m.add(m.add(c, a[1]), a[0]);
      else if (name == "v_subrev_co_ci_u32") r = zero0 ? m.sub(a[1], c) : m.sub(m.sub(a[1], a[0]), c);
      else r = m.sub(m.sub(a[0], a[1]), c);
      const uint32_t co = v3 ? compare_dst(x) : kVcc;
      if (co >= kExecLo - 1 && co != kNull) return fail(std::string(name) + " carry into EXEC");
      if (co < s.size()) {
        s[co] = S{};
        if (wave64 && co + 1 < s.size()) s[co + 1] = S{};
      }
      return write_v(x, r, false);
    }
    if (name == "v_lshlrev_b32" || name == "v_lshrrev_b32" || name == "v_ashrrev_i32") {
      if (!vop_sources(x, a, 2)) return false;
      const dxil::Bin op = name == "v_lshlrev_b32" ? dxil::Bin::Shl : name == "v_lshrrev_b32" ? dxil::Bin::LShr : dxil::Bin::AShr;
      if (!write_v(x, shift(op, a[1], a[0]), false)) return false;
      // A register's high half moved down: the half it held.
      uint32_t c = 0;
      if (op == dxil::Bin::LShr && constant(a[0], c) && c == 16 && x.form == rd::Form::Plain) {
        if (const auto it = halves_hi.find(a[1]); it != halves_hi.end()) halves[v[x.field(Field::VDST)]] = it->second;
      }
      return true;
    }
    if (name == "v_mov_b32") {
      // A descriptor's dword (or a root or table address) kept in a VGPR (the back end's copy
      // across a loop or a join, read back with v_readfirstlane_b32): the register holds that
      // dword (vcopy), no value, where it does not read as data; read as data later, it is
      // refused there (not written).
      const uint32_t f = x.field(Field::SRC0);
      Value as_data = kNone;
      const std::string was = error;
      // A texture descriptor's raw dword moved to a VGPR is no HLSL value either (the register
      // allocator's fill of an array's unwritten elements with whatever s-registers held:
      // 15594959): no value too, rather than a stand-in no GetDimensions member reads back.
      if (x.form == rd::Form::Plain && x.encoding == rd::Encoding::Vop1 && f < kVcc && desc_like(s[f].kind) &&
          (!scalar(f, as_data) || desc_words.count(as_data) != 0)) {
        error = was;
        v[x.field(Field::VDST)] = kNone;
        vcopy[x.field(Field::VDST)] = s[f];
        return true;
      }
      // A copy of a register no path wrote (the register allocator's copy of a phi's undef
      // incoming, e.g. `float x; if (c) x = ...;` on the other side): the copy is unwritten too
      // (undef where paths meet; refused where something reads it). A descriptor copy stays one.
      if (x.form == rd::Form::Plain && x.encoding == rd::Encoding::Vop1 && f >= 256 && v[f - 256] == kNone) {
        v[x.field(Field::VDST)] = kNone;
        if (const auto c = vcopy.find(f - 256); c != vcopy.end()) vcopy[x.field(Field::VDST)] = c->second;
        else vcopy.erase(x.field(Field::VDST));
        return true;
      }
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, a[0], false);
    }
    if (name == "v_readfirstlane_b32") {
      // A value into a scalar register: as it is when every lane has it, else the first lane's.
      const uint32_t f = x.field(Field::SRC0);
      if (f >= 256 && v[f - 256] == kNone) {
        if (const auto c = vcopy.find(f - 256); c != vcopy.end()) {
          const uint32_t d = x.field(Field::VDST);
          if (d >= kVcc) return fail(std::string(name) + " of a descriptor into s" + std::to_string(d));
          s[d] = c->second;
          return true;
        }
      }
      if (!vop_sources(x, a, 1)) return false;
      // A static table's element address (v_add_co_u32 of the code's): the scalar address, the
      // offset the first lane's.
      if (const auto tp = table_ptr.find(a[0]); tp != table_ptr.end() && x.field(Field::VDST) < kVcc) {
        const Value o = tp->second.second, u = uniform(o) ? o : m.dx_call(118, "waveReadLaneFirst", m.i32(), m.i32(), {m.i32()}, dxil::Attr::None, {o});
        s[x.field(Field::VDST)] = {SKind::CodeLo, mark(u, true), tp->second.first};
        return true;
      }
      const Value r = last_uniform ? a[0] : m.dx_call(118, "waveReadLaneFirst", m.i32(), m.i32(), {m.i32()}, dxil::Attr::None, {a[0]});
      return set_scalar(x.field(Field::VDST), r);
    }
    struct Int1 {
      const char* name;
      uint32_t opcode;
      const char* klass;
    };
    static const Int1 int1[] = {{"v_bfrev_b32", 30, "unary"}, {"v_bcnt_u32_b32", 31, "unaryBits"}, {"v_ffbl_b32", 32, "unaryBits"}, {"v_ffbh_u32", 33, "unaryBits"}, {"v_ffbh_i32", 34, "unaryBits"}};
    for (const Int1& o : int1) {
      if (name == o.name) {
        if (!vop_sources(x, a, name == "v_bcnt_u32_b32" ? 2 : 1)) return false;
        uint32_t k = 0;
        if (name == "v_bfrev_b32" && constant(a[0], k)) return write_v(x, m.u32(bit_reverse(k)), false);  // a constant made from an inline one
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
    // Three-operand forms the back end makes of two (performMinMaxCombine): max(max(a, b), c);
    // med3 of a value and two constants lo <= hi is clamp(x, lo, hi): min(max(x, lo), hi).
    static const std::pair<const char*, uint32_t> minmax3[] = {
        {"v_max3_i32", 37}, {"v_min3_i32", 38}, {"v_max3_u32", 39}, {"v_min3_u32", 40}};
    for (const auto& [n, op] : minmax3) {
      if (name == n) {
        if (!vop_sources(x, a, 3)) return false;
        return write_v(x, dx_i32(op, "binary", {dx_i32(op, "binary", {a[0], a[1]}), a[2]}), false);
      }
    }
    if (name == "v_med3_i32" || name == "v_med3_u32") {
      if (!vop_sources(x, a, 3)) return false;
      const bool sg = name == "v_med3_i32";
      uint32_t lo = 0, hi = 0;
      if (!constant(a[1], lo) || !constant(a[2], hi) || (sg ? static_cast<int32_t>(lo) > static_cast<int32_t>(hi) : lo > hi)) {
        // HLSL's clamp with a bound not constant: the GDK's dxc writes __XB_Med3 (dxc-xbox-intrinsics.md).
        if (form == LiftForm::Console) return write_v(x, xbox_call(sg ? kMed3I32 : kMed3U32, m.i32(), {a[0], a[1], a[2]}), false);
        // The median of the three: max(min(a, b), min(max(a, b), c)).
        const uint32_t mx = sg ? 37 : 39, mn = sg ? 38 : 40;
        return write_v(x, dx_i32(mx, "binary", {dx_i32(mn, "binary", {a[0], a[1]}), dx_i32(mn, "binary", {dx_i32(mx, "binary", {a[0], a[1]}), a[2]})}), false);
      }
      return write_v(x, dx_i32(sg ? 38 : 40, "binary", {dx_i32(sg ? 37 : 39, "binary", {a[0], a[1]}), a[2]}), false);
    }
    // The 64 bits a:b shifted right by a constant, the low half: (b >> c) | (a << (32 - c)) (HLSL's
    // funnel of two words; the back end's of a T#'s width field across dwords 1 and 2).
    // (v_alignbyte_b32: the same by whole bytes.)
    if (name == "v_alignbit_b32" || name == "v_alignbyte_b32") {
      if (!vop_sources(x, a, 3)) return false;
      uint32_t c = 0;
      if (!constant(a[2], c)) return fail(std::string(name) + " by a variable amount");
      c = name == "v_alignbyte_b32" ? (c & 3) * 8 : c & 31;
      if (c == 0) return write_v(x, a[1], false);
      return write_v(x, m.or_(shift(dxil::Bin::LShr, a[1], m.u32(c)), shift(dxil::Bin::Shl, a[0], m.u32(32 - c))), false);
    }
    // Bits of b where a has them, else c's. With a 0x7fffffff: the AMDGPU lowering of
    // copysign(b, c), which the GDK's DXC writes for sign(x) (`select(x == 0, 0, copysign(1, x))`;
    // the lab); the PC form as its bits.
    if (name == "v_bfi_b32") {
      if (!vop_sources(x, a, 3)) return false;
      uint32_t k = 0;
      if (constant(a[0], k) && k == 0x7FFFFFFFu) {
        if (form == LiftForm::Console) {
          const Value fn = m.declare("llvm.copysign.f32", m.function(m.f32(), {m.f32(), m.f32()}), dxil::Attr::ReadNone);
          return write_v(x, m.call(fn, {f32(a[1]), f32(a[2])}), true);
        }
        return write_v(x, m.or_(m.and_(a[1], m.u32(0x7FFFFFFFu)), m.and_(a[2], m.u32(0x80000000u))), false);
      }
      return write_v(x, m.or_(m.and_(a[0], a[1]), m.and_(m.xor_(a[0], m.u32(0xFFFFFFFFu)), a[2])), false);
    }
    // Bytes of a:b by selector (0-3 b's, 4-7 a's, 12 zero): LLVM's of an or of masked values
    // whose bytes stay where they are: (b & mb) | (a & ma).
    if (name == "v_perm_b32") {
      if (!vop_sources(x, a, 3)) return false;
      uint32_t sel = 0;
      if (!constant(a[2], sel)) return fail("v_perm_b32 by a variable selector");
      uint32_t ma = 0, mb = 0;
      bool moves = false;
      for (uint32_t j = 0; j < 4; ++j) {
        const uint32_t b = (sel >> (8 * j)) & 0xFF;
        if (b == j) mb |= 0xFFu << (8 * j);
        else if (b == j + 4) ma |= 0xFFu << (8 * j);
        else if (b < 8) moves = true;
        else if (b != 12) return fail("v_perm_b32 with a selector byte " + std::to_string(b));
      }
      if (!moves) {
        if (!ma || !mb) return fail("v_perm_b32 of one source");
        return write_v(x, m.or_(m.and_(a[1], m.u32(mb)), m.and_(a[0], m.u32(ma))), false);
      }
      // Bytes moved (selector bytes 0-3: src1's, 4-7: src0's; 12: zero): per source and shift,
      // the shifted source masked to the bytes it gives (no mask where the shift leaves only
      // them), or'ed together (`(a << 8) | (b & 0xff)`).
      Value r = kNone;
      for (int src = 1; src >= 0; --src) {
        for (int d = -3; d <= 3; ++d) {
          uint32_t mk = 0;
          for (int j = 0; j < 4; ++j) {
            const uint32_t b = (sel >> (8 * j)) & 0xFF;
            const int from = src == 1 ? static_cast<int>(b) : static_cast<int>(b) - 4;
            if (b < 8 && (b < 4) == (src == 1) && j - from == d) mk |= 0xFFu << (8 * j);
          }
          if (!mk) continue;
          const Value v0 = a[src == 1 ? 1 : 0];
          const Value sh = d > 0 ? shift(dxil::Bin::Shl, v0, m.u32(8 * d)) : d < 0 ? shift(dxil::Bin::LShr, v0, m.u32(-8 * d)) : v0;
          const uint32_t left = d > 0 ? (0xFFFFFFFFu << (8 * d)) : d < 0 ? (0xFFFFFFFFu >> (-8 * d)) : 0xFFFFFFFFu;  // bits the shift keeps
          const Value term = (left & ~mk) ? m.and_(sh, m.u32(mk)) : sh;
          r = r == kNone ? term : m.or_(term, r);
        }
      }
      return write_v(x, r, false);
    }
    if (name == "v_not_b32") {
      if (!vop_sources(x, a, 1)) return false;
      return write_v(x, m.xor_(a[0], m.u32(0xFFFFFFFFu)), false);
    }
    if (name == "v_bfm_b32") {
      // ((1 << width) - 1) << offset.
      if (!vop_sources(x, a, 2)) return false;
      return write_v(x, shift(dxil::Bin::Shl, m.bin(dxil::Bin::Sub, shift(dxil::Bin::Shl, m.u32(1), a[0]), m.u32(1)), a[1]), false);
    }
    if (name == "v_bfe_u32" || name == "v_bfe_i32") {
      if (!vop_sources(x, a, 3)) return false;
      uint32_t o = 0, w = 0;
      const bool ko = constant(a[1], o), kw = constant(a[2], w);
      // A variable field (unsigned): HLSL's `(x >> o) & mask` (the shift masked to 0-31, which
      // the field's offset is too) or `x & ((1 << w) - 1)`; LLVM's bfe of either.
      if (name == "v_bfe_u32" && !ko && kw && (w & 31) != 0) {
        return write_v(x, m.and_(shift(dxil::Bin::LShr, a[0], a[1]), m.u32((1u << (w & 31)) - 1u)), false);
      }
      if (name == "v_bfe_u32" && ko && (o & 31) == 0 && !kw) {
        return write_v(x, m.and_(a[0], m.add(shift(dxil::Bin::Shl, m.u32(1), a[2]), m.u32(0xFFFFFFFFu))), false);
      }
      if (!ko || !kw) return fail(std::string(name) + " with a variable field");
      // A field of a pixel system value's register (the ancillary's sample index).
      if (p.stage == HwStage::Ps && name == "v_bfe_u32") {
        if (const Value f = ps.system_field(a[0], o & 31, w & 31); f != kNone) return write_v(x, f, false);
      }
      const Value r = bitfield(a[0], o & 31, w & 31, name == "v_bfe_i32");
      return r != kNone && write_v(x, r, false);
    }
    if (name.starts_with("v_cvt_f32_ubyte")) {
      // Byte n of a, as a float: shifts and a mask (as HLSL writes them), then the conversion.
      sdwa_raw = true;
      const bool got = vop_sources(x, a, 1);
      sdwa_raw = false;
      if (!got) return false;
      uint32_t n = static_cast<uint32_t>(name.back() - '0');
      if (x.form == rd::Form::Sdwa) {
        const uint32_t sel = x.field(Field::SRC0_SEL);
        n += sel <= 3 ? sel : sel == 5 ? 2 : 0;
        if (n > 3 || x.field(Field::SRC0_SEXT)) return fail(std::string(name) + " of a byte past the dword (SDWA)");
      }
      // Byte 0 of a value the back end knows is below 256: the value itself (HLSL's float(u)).
      Value b = n == 0 && fits_byte(a[0]) ? a[0] : kNone;
      if (b == kNone) b = bitfield(a[0], 8 * n, 8, false);
      return b != kNone && write_v(x, m.cast(dxil::Cast::UiToFp, b, m.f32()), true);
    }
    if (name == "v_lshl_add_u32" || name == "v_add_lshl_u32" || name == "v_lshl_or_b32" || name == "v_and_or_b32" ||
        name == "v_or3_b32" || name == "v_add3_u32" || name == "v_xad_u32" || name == "v_mad_u32_u24") {
      if (!vop_sources(x, a, 3)) return false;
      Value r;
      uint32_t sh = 0;
      // x << c + x: DXC's multiply by 2^c + 1 (the back end's form of x * 3, x * 5, ...; f9892838).
      if (name == "v_lshl_add_u32" && a[0] == a[2] && constant(a[1], sh) && sh >= 1 && sh < 31) r = m.mul(a[0], m.u32((1u << sh) + 1));
      else if (name == "v_lshl_add_u32") r = add(shift(dxil::Bin::Shl, a[0], a[1]), a[2]);
      else if (name == "v_add_lshl_u32") r = shift(dxil::Bin::Shl, m.add(a[0], a[1]), a[2]);
      else if (name == "v_lshl_or_b32") r = m.or_(shift(dxil::Bin::Shl, a[0], a[1]), a[2]);
      else if (name == "v_and_or_b32") r = m.or_(m.and_(a[0], a[1]), a[2]);
      else if (name == "v_or3_b32") r = m.or_(m.or_(a[0], a[1]), a[2]);
      else if (name == "v_add3_u32") r = m.add(m.add(a[0], a[1]), a[2]);
      else if (name == "v_mad_u32_u24") r = mul24(a[0], a[1], a[2]);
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
      // A select of floats (a float value, the other a float or a constant) is DXC's float
      // select; anything else stays on i32.
      const auto is_float = [&](Value v) { return m.type_of(peel(v)) == m.f32() && !m.is_constant(peel(v)); };
      const auto float_or_const = [&](Value v) { return is_float(v) || m.is_constant(peel(v)); };
      if ((is_float(a[0]) || is_float(a[1])) && float_or_const(a[0]) && float_or_const(a[1])) {
        return write_v(x, i32(m.select(bit, f32(a[1]), f32(a[0]))), false);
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
    };
    if (name == "v_mul_legacy_f32") {
      if (!vop_sources(x, a, 2)) return false;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1]));
      return write_v(x, legacy_product(p0, p1, a[0], a[1]), true);
    }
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
    // c - a * k (DXC: `fmul fast` + `fsub fast`): the back end fuses it into v_fma_f32 with the
    // constant negated. As FMad it allocates registers differently (lab: 1 - y * 2 is identical,
    // mad(y, -2, 1) is not).
    if (name == "v_fma_f32" && x.encoding == rd::Encoding::Vop3 && !x.field(Field::ABS) && !x.field(Field::NEG) && !x.field(Field::OMOD) &&
        !x.field(Field::CLAMP)) {
      const uint32_t f0 = x.field(Field::SRC0), f1 = x.field(Field::SRC1);
      const auto negative = [](uint32_t f) { return f == 241 || f == 243 || f == 245 || f == 247; };  // -0.5, -1, -2, -4
      if (negative(f0) != negative(f1)) {
        if (!vop_sources(x, a, 3)) return false;
        const int kc = negative(f0) ? 0 : 1;
        const uint32_t f = kc == 0 ? f0 : f1;
        const float k = f == 241 ? 0.5f : f == 243 ? 1.0f : f == 245 ? 2.0f : 4.0f;
        const Value prod = m.bin(dxil::Bin::Mul, f32(a[1 - kc]), m.f32c(k), dxil::kFastMath);
        return write_v(x, m.bin(dxil::Bin::Sub, f32(a[2]), prod, dxil::kFastMath), true);
      }
    }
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
    // A multiply-add with a literal: a * b + K (fmaak), a * K + b (fmamk); FMad as v_fma_f32 (DXC's
    // `fmul fast` + `fadd fast` give the same code).
    if (name == "v_fmaak_f32" || name == "v_fmamk_f32") {
      if (!vop_sources(x, a, 2)) return false;
      const Value k = m.u32(x.literal());
      const Value p0 = f32(a[0]), p1 = f32(a[1]);
      return write_v(x, name == "v_fmaak_f32" ? dx_f32(46, {p0, p1, f32(k)}) : dx_f32(46, {p0, f32(k), p1}), true);
    }
    // Not fused, with a literal: a * b + K (madak), a * K + b (madmk), as v_mad_f32.
    if (name == "v_madak_f32" || name == "v_madmk_f32") {
      if (!vop_sources(x, a, 2)) return false;
      const Value k = f32(m.u32(x.literal())), p0 = f32(a[0]), p1 = f32(a[1]);
      if (name == "v_madak_f32") return write_v(x, m.bin(dxil::Bin::Add, m.bin(dxil::Bin::Mul, p0, p1), k), true);
      return write_v(x, m.bin(dxil::Bin::Add, m.bin(dxil::Bin::Mul, p0, k), p1), true);
    }
    if (name == "v_mad_f32") {
      if (!vop_sources(x, a, 3)) return false;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1])), p2 = fmod(x, 2, f32(a[2]));
      return write_v(x, m.bin(dxil::Bin::Add, m.bin(dxil::Bin::Mul, p0, p1), p2), true);
    }
    if (name == "v_fma_legacy_f32") return fma_legacy(x, a);
    if (name == "v_max3_f32" || name == "v_min3_f32") {
      if (!vop_sources(x, a, 3)) return false;
      const uint32_t op = name == "v_max3_f32" ? 35 : 36;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1])), p2 = fmod(x, 2, f32(a[2]));
      return write_v(x, dx_f32(op, {dx_f32(op, {p0, p1}), p2}), true);
    }
    if (name == "v_cvt_pk_u8_f32") {
      // __XB_PackF32ToU8(f, byte, u) (the GDK's intrinsics page; lab: the same code): f rounded
      // to nearest even and saturated to a byte, into byte `byte & 3` of u.
      if (!vop_sources(x, a, 3)) return false;
      if (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP) || x.field(Field::OMOD) || x.field(Field::OP_SEL)) {
        return fail(std::string(name) + " with modifiers");
      }
      if (form == LiftForm::Console) return write_v(x, xbox_call(kPackF32ToU8, m.i32(), {f32(a[0]), a[1], a[2]}), false);
      const Value f = dx_f32(36, {dx_f32(35, {dx_f32(26, {f32(a[0])}), m.f32c(0.0f)}), m.f32c(255.0f)});  // Round_ne, FMax, FMin
      const Value b = m.cast(dxil::Cast::FpToUi, f, m.i32());
      const Value sh = m.bin(dxil::Bin::Shl, m.and_(a[1], m.u32(3)), m.u32(3));
      const Value hole = m.xor_(m.bin(dxil::Bin::Shl, m.u32(0xFFu), sh), m.u32(0xFFFFFFFFu));
      return write_v(x, m.or_(m.and_(a[2], hole), m.bin(dxil::Bin::Shl, b, sh)), false);
    }
    if (name == "v_med3_f32") {
      if (!vop_sources(x, a, 3)) return false;
      const Value p0 = fmod(x, 0, f32(a[0])), p1 = fmod(x, 1, f32(a[1])), p2 = fmod(x, 2, f32(a[2]));
      if (form == LiftForm::Console) return write_v(x, xbox_call(kMed3F32, m.f32(), {p0, p1, p2}), true);
      // The median of the three: max(min(a, b), min(max(a, b), c)).
      return write_v(x, dx_f32(35, {dx_f32(36, {p0, p1}), dx_f32(36, {dx_f32(35, {p0, p1}), p2})}), true);
    }
    if (name == "v_cvt_f16_f32") {
      // f32tof16(x) (DXIL legacyF32ToF16): the half in the low 16 bits.
      if (!vop_sources(x, a, 1)) return false;
      // (abs and neg on the source: fmod.)
      if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::OP_SEL) || x.field(Field::OMOD))) {
        return fail(std::string(name) + " with modifiers");
      }
      // Or a min16float made of it (fptrunc): the half beside the register (halves).
      const Value f = fmod(x, 0, f32(a[0]));
      if (x.form == rd::Form::Sdwa && x.field(Field::DST_UNUSED) == 2 && (x.field(Field::DST_SEL) == 4 || x.field(Field::DST_SEL) == 5)) {
        // SDWA into one half, the other kept (UNUSED_PRESERVE): a min16float into that half.
        if (x.field(Field::OMOD) || x.field(Field::CLAMP)) return fail(std::string(name) + " in SDWA form with modifiers");
        const Value h = m.cast(dxil::Cast::FpTrunc, f, m.f16());
        if (x.field(Field::DST_SEL) == 5) return half_into_hi(x.field(Field::VDST), h, name);
        half_into_lo(x.field(Field::VDST), h, true);
        return true;
      }
      if (!write_v(x, m.dx_call(130, "legacyF32ToF16", kNone, m.i32(), {m.f32()}, dxil::Attr::ReadNone, {f}), false)) return false;
      halves[v[x.field(Field::VDST)]] = m.cast(dxil::Cast::FpTrunc, f, m.f16());
      return true;
    }
    if (name == "v_lshlrev_b64") {
      // A 32-bit index widened (its sign, `v_ashrrev_i32 hi, 31, lo`, or zero) and shifted into a
      // byte offset: the low half the shift; the high half a stand-in only a table address's
      // v_add_co_ci_u32 reads. Else a 64-bit shift (a uint64_t's, the mask `(1ull << n) - 1`) of
      // its halves.
      if (x.encoding != rd::Encoding::Vop3 || x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP)) return fail(std::string(name) + " with modifiers");
      const auto general = [&]() {
        Value n;
        if (!source(x.field(Field::SRC0), x, n)) return false;
        const bool n_uniform = last_uniform;
        Value lo = kNone, hi = kNone;
        const uint32_t f = x.field(Field::SRC1);
        if (f >= 256 && f < 511) {
          lo = v[f - 256], hi = v[f - 255];
          if (lo == kNone || hi == kNone) return fail(std::string(name) + " of a register not written");
        } else if (f < kVcc) {
          if (is_mask(f) || s[f].kind == SKind::MaskHi) return fail(std::string(name) + " of a lane mask");
          if (!scalar(f, lo) || !scalar(f + 1, hi)) return false;
        } else if (f >= 128 && f <= 208) {
          const int32_t c = f <= 192 ? static_cast<int32_t>(f - 128) : -static_cast<int32_t>(f - 192);
          lo = m.u32(static_cast<uint32_t>(c));
          hi = m.u32(c < 0 ? 0xFFFFFFFFu : 0u);
        } else {
          return fail(std::string(name) + " of operand " + std::to_string(f));
        }
        // n's low 6 bits: below 32 the halves shift (the high half takes the low half's top
        // bits), from 32 the low half moves up into the high.
        const Value n6 = m.and_(n, m.u32(63)), n5 = m.and_(n, m.u32(31));
        const Value small = m.cmp(dxil::Pred::IUlt, n6, m.u32(32));
        const Value lo_s = m.shl(lo, n5);
        uint32_t c = 1;
        const bool hi_zero = constant(hi, c) && c == 0;
        // lo >> (32 - n), 0 where n is 0 (a shift by 32 is not one).
        const Value carry = m.select(m.cmp(dxil::Pred::IEq, n5, m.u32(0)), m.u32(0), m.lshr(lo, m.and_(m.sub(m.u32(32), n5), m.u32(31))));
        const Value hi_s = hi_zero ? carry : m.or_(m.shl(hi, n5), carry);
        const bool uni = n_uniform && uniform(lo) && uniform(hi);
        const uint32_t dst = x.field(Field::VDST);
        v[dst] = mark(m.select(small, lo_s, m.u32(0)), uni);
        v[dst + 1] = mark(m.select(small, hi_s, lo_s), uni);
        return true;
      };
      if (x.field(Field::SRC1) < 256) return general();
      Value k;
      uint32_t sh = 0, c = 0;
      if (!source(x.field(Field::SRC0), x, k) || !constant(k, sh) || sh > 31) return general();
      const uint32_t r = x.field(Field::SRC1) - 256;
      const Value lo = v[r], hi = r + 1 < v.size() ? v[r + 1] : kNone;
      Value p0, p1;
      if (lo == kNone || hi == kNone) return fail(std::string(name) + " of a register not written");
      const bool sext = bin_of(hi, dxil::Bin::AShr, p0, p1) && constant(p1, c) && c == 31 && same(p0, lo);
      if (!sext && !(constant(hi, c) && c == 0)) return general();
      const uint32_t dst = x.field(Field::VDST);
      const Value lr = mark(shift(dxil::Bin::Shl, lo, m.u32(sh)), uniform(lo));
      const Value hr = mark(m.xor_(lr, m.u32(0x5E5E0000u)), uniform(lo));
      wide_hi.insert(hr);
      v[dst] = lr;
      v[dst + 1] = hr;
      return true;
    }
    if (name == "v_lshrrev_b16" || name == "v_lshlrev_b16") {
      // A 16-bit shift of the low half (src0's low 4 bits the count); the high half of the
      // destination kept (GFX10). HLSL's shift of a value below 65536 (f32tof16's bits): the
      // 32-bit shift where the destination is that value or its high half is zero.
      if (x.form != rd::Form::Plain) return fail(std::string(name) + " in SDWA or DPP form");
      if (!vop_sources(x, a, 2)) return false;
      if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::OP_SEL) || x.field(Field::CLAMP))) return fail(std::string(name) + " with op_sel");
      const uint32_t dst = x.field(Field::VDST);
      const Value old = v[dst];
      const Value sh = m.and_(a[0], m.u32(15));
      const Value lo = m.and_(a[1], m.u32(0xFFFFu));
      Value r = name == "v_lshrrev_b16" ? m.bin(dxil::Bin::LShr, below_65536(a[1]) ? a[1] : lo, sh)
                                        : m.and_(m.bin(dxil::Bin::Shl, a[1], sh), m.u32(0xFFFFu));
      uint32_t c = 0;
      if (old == kNone || below_65536(old) || (constant(old, c) && c <= 0xFFFFu)) return write_v(x, r, false);
      r = m.or_(m.and_(old, m.u32(0xFFFF0000u)), r);
      return write_v(x, r, false);
    }
    if (name == "v_add_nc_u16" || name == "v_sub_nc_u16" || name == "v_subrev_nc_u16" || name == "v_mul_lo_u16") {
      // 16-bit integer arithmetic on the low halves (uint16_t), wrapping; the high half of the
      // destination kept (GFX10) unless it is known zero.
      if (x.form != rd::Form::Plain) return fail(std::string(name) + " in SDWA or DPP form");
      if (!vop_sources(x, a, 2)) return false;
      if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::OP_SEL) || x.field(Field::CLAMP))) return fail(std::string(name) + " with op_sel");
      const uint32_t dst = x.field(Field::VDST);
      const Value old = v[dst];
      const Value p0 = i32(a[0]), p1 = i32(a[1]);
      const Value w = name == "v_add_nc_u16"   ? m.bin(dxil::Bin::Add, p0, p1)
                      : name == "v_sub_nc_u16" ? m.bin(dxil::Bin::Sub, p0, p1)
                      : name == "v_subrev_nc_u16" ? m.bin(dxil::Bin::Sub, p1, p0)
                                                  : m.bin(dxil::Bin::Mul, p0, p1);
      Value r = m.and_(w, m.u32(0xFFFFu));
      uint32_t c = 0;
      if (!(old == kNone || below_65536(old) || (constant(old, c) && c <= 0xFFFFu))) r = m.or_(m.and_(i32(old), m.u32(0xFFFF0000u)), r);
      return write_v(x, r, false);
    }
    if (name == "v_pack_b32_f16") {
      // Two halves into one register, src0 low: each a min16float (its half where the register
      // holds one, else the fptrunc of its bits' f16tof32; op_sel picks a source's high half).
      if (!vop_sources(x, a, 2)) return false;
      if (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP) || (x.field(Field::OP_SEL) & 8)) return fail(std::string(name) + " with modifiers");
      const Field f[] = {Field::SRC0, Field::SRC1};
      Value h[2];
      for (int k = 0; k < 2; ++k) {
        const bool hi = (x.field(Field::OP_SEL) >> k) & 1;
        const auto& map = hi ? halves_hi : halves;
        if (const auto it = map.find(a[k]); it != map.end()) {
          h[k] = it->second;
          continue;
        }
        uint32_t c = 0;
        const bool zero = m.is_constant(a[k]) && constant(a[k], c) && ((hi ? c >> 16 : c) & 0xFFFFu) == 0;  // +0.0
        const Value fv = zero ? m.f32c(0.0f) : f16_source(x.field(f[k]), x, a[k], hi);
        if (fv == kNone) return false;
        h[k] = m.cast(dxil::Cast::FpTrunc, fv, m.f16());
      }
      v[x.field(Field::VDST)] = half_pair(h[0], h[1], last_uniform);
      return true;
    }
    if (name == "v_cvt_f32_f16") {
      // f16tof32(x): the low half as a float (DXIL legacyF16ToF32).
      if (!vop_sources(x, a, 1)) return false;
      if (x.encoding == rd::Encoding::Vop3 && x.field(Field::OP_SEL)) return fail(std::string(name) + " of a high half");
      // A min16float's fpext where the register holds a half. (|x| and -x on the half: the same
      // after the exact conversion, the back end's fold of fabs / fneg into the source.)
      if (const auto it = halves.find(a[0]); it != halves.end()) return write_v(x, fmod(x, 0, m.cast(dxil::Cast::FpExt, it->second, m.f32())), true);
      return write_v(x, fmod(x, 0, m.dx_call(131, "legacyF16ToF32", kNone, m.f32(), {m.i32()}, dxil::Attr::ReadNone, {a[0]})), true);
    }
    if (name == "v_cos_f32" || name == "v_sin_f32") {
      if (!vop_sources(x, a, 1)) return false;
      Value angle;
      if (!turns(a[0], angle)) return fail(std::string(name) + " not of the console compiler's range reduction");
      // (|t| and -t on the turns: of the angle, the scale's sign folded into the source.)
      return write_v(x, dx_f32(name == "v_cos_f32" ? 12 : 13, {fmod(x, 0, angle)}), true);  // Cos, Sin
    }
    if (name == "v_cubeid_f32" || name == "v_cubesc_f32" || name == "v_cubetc_f32" || name == "v_cubema_f32") {
      if (!vop_sources(x, a, 3)) return false;
      if (x.field(Field::CLAMP) || x.field(Field::OMOD)) return fail(std::string(name) + " with clamp or omod");
      const int kind = name == "v_cubeid_f32" ? 0 : name == "v_cubesc_f32" ? 1 : name == "v_cubetc_f32" ? 2 : 3;
      const Value d[3] = {fmod(x, 0, f32(a[0])), fmod(x, 1, f32(a[1])), fmod(x, 2, f32(a[2]))};
      // (The sample compares the calls' directions by `same`; each keeps its own operands, which
      // dominate it.)
      const Value (&dir)[3] = d;
      Value r;
      if (form == LiftForm::Console) {
        r = xbox_call(kCube[kind], m.f32(), {dir[0], dir[1], dir[2]});
      } else {
        // The SDK's definition: the major axis z, else y, else x (ties to the later axis).
        const Value fx = dir[0], fy = dir[1], fz = dir[2];
        const Value ax = dx_f32(6, {fx}), ay = dx_f32(6, {fy}), az = dx_f32(6, {fz});
        const Value zmaj = m.and_(m.cmp(dxil::Pred::FOge, az, ax), m.cmp(dxil::Pred::FOge, az, ay));
        const Value ymaj = m.cmp(dxil::Pred::FOge, ay, ax);
        const auto neg = [&](Value v) { return m.bin(dxil::Bin::Sub, m.const_float(m.f32(), 0x80000000u), v); };
        const auto lt0 = [&](Value v) { return m.cmp(dxil::Pred::FOlt, v, m.f32c(0.0f)); };
        if (kind == 0) {
          r = m.select(zmaj, m.select(lt0(fz), m.f32c(5.0f), m.f32c(4.0f)),
                       m.select(ymaj, m.select(lt0(fy), m.f32c(3.0f), m.f32c(2.0f)), m.select(lt0(fx), m.f32c(1.0f), m.f32c(0.0f))));
        } else if (kind == 3) {
          r = m.bin(dxil::Bin::Mul, m.f32c(2.0f), m.select(zmaj, fz, m.select(ymaj, fy, fx)));
        } else if (kind == 1) {
          r = m.select(zmaj, m.select(lt0(fz), neg(fx), fx), m.select(ymaj, fx, m.select(lt0(fx), fz, neg(fz))));
        } else {
          r = m.select(zmaj, neg(fy), m.select(ymaj, m.select(lt0(fy), neg(fz), fz), neg(fy)));
        }
      }
      cube_of[r] = {kind, dir[0], dir[1], dir[2]};
      return write_v(x, i32(r), true);
    }
    // (v_rcp_iflag_f32: LLVM's performRcpCombine turns the rcp of a uint-to-float into it; the same 1 / x.)
    if (name == "v_rcp_f32" || name == "v_rcp_iflag_f32") {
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

  // The predicate with its operands swapped (a < b is b > a).
  static dxil::Pred swapped(dxil::Pred pr) {
    using P = dxil::Pred;
    switch (pr) {
      case P::IUgt: return P::IUlt;
      case P::IUlt: return P::IUgt;
      case P::IUge: return P::IUle;
      case P::IUle: return P::IUge;
      case P::ISgt: return P::ISlt;
      case P::ISlt: return P::ISgt;
      case P::ISge: return P::ISle;
      case P::ISle: return P::ISge;
      case P::FOgt: return P::FOlt;
      case P::FOlt: return P::FOgt;
      case P::FOge: return P::FOle;
      case P::FOle: return P::FOge;
      case P::FUgt: return P::FUlt;
      case P::FUlt: return P::FUgt;
      case P::FUge: return P::FUle;
      case P::FUle: return P::FUge;
      default: return pr;  // eq, ne, ord, uno
    }
  }
  // A VOP3 compare's scalar destination: in the VDST bits (VOP3a: the layout has no SDST).
  static uint32_t compare_dst(const rd::Instruction& x) {
    if (x.form == rd::Form::Sdwa) return x.field(Field::SD) ? x.field(Field::SDST) : kVcc;
    return x.has_field(Field::SDST) ? x.field(Field::SDST) : x.field(Field::VDST);
  }

  bool compare(const rd::Instruction& x, std::string_view name) {
    // v_cmp_<op>_<type>: the lane's bit into VCC (VOPC) or SDST (VOP3); v_cmpx_<op>_<type>:
    // EXEC narrowed to it (an if: GFX10 writes only EXEC).
    const bool cmpx = name.starts_with("v_cmpx_");
    const size_t at = cmpx ? 7 : 6;
    const size_t u1 = name.find('_', at);
    if (u1 == std::string_view::npos) return fail(std::string(name));
    const std::string_view op = name.substr(at, u1 - at), type = name.substr(u1 + 1);
    // WaveIsFirstLane(): the first running lane (s_ff1 of EXEC) == the lane's index (the lab).
    {
      const uint32_t f0 = x.field(Field::SRC0);
      const uint32_t f1 = x.encoding == rd::Encoding::Vopc ? 256 + x.field(Field::VSRC1) : x.field(Field::SRC1);
      for (int k = 0; k < 2; ++k) {
        const uint32_t fs = k ? f1 : f0, fv = k ? f0 : f1;
        if (fs >= s.size() || s[fs].kind != SKind::FirstLane || x.form != rd::Form::Plain) continue;
        if (fv < 256 || !lane_ids.contains(v[fv - 256]) || (op != "eq" && op != "ne") || (type != "i32" && type != "u32")) {
          if (fv >= 256 && movrel_hides(v[fv - 256], lane_ids)) return fail("a v_movreld's array past a live register (learned; lifted again)");
          return fail(std::string(name) + " of the first running lane");
        }
        Value bit = m.dx_call(110, "waveIsFirstLane", kNone, m.i1(), {}, dxil::Attr::None, {});
        if (op == "ne") bit = b_not(bit);
        last_uniform = false;
        return compare_out(x, name, cmpx, mark(bit, false));
      }
    }
    // A register pair against 0 (eq / ne of 64 bits: the back end's merge of `lo != 0 || hi != 0`,
    // or of a uint64 compare): whether either half is set.
    if ((type == "u64" || type == "i64") && (op == "eq" || op == "ne" || op == "lt" || op == "le" || op == "gt" || op == "ge") && x.form == rd::Form::Plain) {
      const uint32_t f0 = x.field(Field::SRC0);
      const uint32_t f1 = x.encoding == rd::Encoding::Vopc ? 256 + x.field(Field::VSRC1) : x.field(Field::SRC1);
      // A pair: two VGPRs, two SGPRs of data, or an inline integer (sign-extended).
      const auto pair = [&](uint32_t f, Value& lo, Value& hi) {
        if (f >= 256 && f + 1 < 512) {
          lo = v[f - 256];
          hi = v[f - 255];
          if (lo == kNone || hi == kNone) return fail(std::string(name) + " of a pair read before written");
          return true;
        }
        if (f < kVcc) {
          if (is_mask(f) || s[f].kind == SKind::MaskHi) return fail(std::string(name) + " of a lane mask");
          return scalar(f, lo) && scalar(f + 1, hi);
        }
        if (f >= 128 && f <= 208) {
          const int32_t c = f <= 192 ? static_cast<int32_t>(f - 128) : -static_cast<int32_t>(f - 192);
          lo = m.u32(static_cast<uint32_t>(c));
          hi = m.u32(c < 0 ? 0xFFFFFFFFu : 0u);
          return true;
        }
        return fail(std::string(name) + " of operand " + std::to_string(f));
      };
      if (op != "eq" && op != "ne") {
        // An ordered compare of two 64-bit integers (a uint64_t's): i64 of each pair.
        Value a0, a1, b0, b1;
        if (!pair(f0, a0, a1) || !pair(f1, b0, b1)) return false;
        const dxil::Type t64 = m.i64();
        const auto wide = [&](Value lo, Value hi) {
          return m.or_(m.cast(dxil::Cast::ZExt, i32(lo), t64), m.bin(dxil::Bin::Shl, m.cast(dxil::Cast::ZExt, i32(hi), t64), m.u64(32)));
        };
        const bool sg = type == "i64";
        const dxil::Pred p64 = op == "lt" ? (sg ? dxil::Pred::ISlt : dxil::Pred::IUlt)
                             : op == "le" ? (sg ? dxil::Pred::ISle : dxil::Pred::IUle)
                             : op == "gt" ? (sg ? dxil::Pred::ISgt : dxil::Pred::IUgt)
                                          : (sg ? dxil::Pred::ISge : dxil::Pred::IUge);
        const Value bit = m.cmp(p64, wide(a0, a1), wide(b0, b1));
        return compare_out(x, name, cmpx, mark(bit, uniform(a0) && uniform(a1) && uniform(b0) && uniform(b1)));
      }
      for (int k = 0; k < 2; ++k) {
        const uint32_t fz = k ? f1 : f0, fp = k ? f0 : f1;
        if (fz != 128) continue;
        Value lo, hi;
        if (!pair(fp, lo, hi)) return false;
        const Value bit = m.cmp(op == "eq" ? dxil::Pred::IEq : dxil::Pred::INe, m.or_(lo, hi), m.u32(0));
        return compare_out(x, name, cmpx, mark(bit, uniform(lo) && uniform(hi)));
      }
      Value a0, a1, b0, b1;
      if (!pair(f0, a0, a1) || !pair(f1, b0, b1)) return false;
      const Value same = m.and_(m.cmp(dxil::Pred::IEq, a0, b0), m.cmp(dxil::Pred::IEq, a1, b1));
      return compare_out(x, name, cmpx, mark(op == "eq" ? same : b_not(same), uniform(a0) && uniform(a1) && uniform(b0) && uniform(b1)));
    }
    Value a[2];
    if (!vop_sources(x, a, 2)) return false;
    // isnan / isinf / isfinite: DXIL isSpecialFloat (IsNaN 8, IsInf 9, IsFinite 10), the class
    // masks the back end makes of them (quiet and signalling NaN; both infinities; the rest).
    if (op == "class" && type == "f32") {
      uint32_t mk = 0;
      if (!constant(a[1], mk)) return fail(std::string(name) + " of a variable class");
      // 0x207 (NaN or either infinity) is !isfinite: IsFinite, negated.
      const uint32_t opc = mk == 0x3 ? 8 : mk == 0x204 ? 9 : mk == 0x1f8 || mk == 0x207 ? 10 : 0;
      if (!opc) return fail(std::string(name) + " of class mask " + std::to_string(mk));
      Value bit = m.dx_call(opc, "isSpecialFloat", m.f32(), m.i1(), {m.f32()}, dxil::Attr::ReadNone, {fmod(x, 0, f32(a[0]))});
      if (mk == 0x207) bit = b_not(bit);
      return compare_out(x, name, cmpx, mark(bit, last_uniform));
    }
    dxil::Pred pr;
    const bool f16 = type == "f16", fl = type == "f32" || f16;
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
    } else if (type == "u32" || type == "i32" || type == "u16" || type == "i16") {
      const bool sg = type == "i32" || type == "i16";
      if (type == "u16" || type == "i16") {
        // 16-bit integers: each source's low half (SDWA: the half its sel picks; VOP3: op_sel's),
        // zero- or sign-extended, compared as 32-bit.
        if (x.encoding == rd::Encoding::Vop3 && (x.field(Field::ABS) || x.field(Field::NEG))) return fail(std::string(name) + " with modifiers");
        for (int k = 0; k < 2; ++k) {
          Value w = i32(a[k]);
          if (x.encoding == rd::Encoding::Vop3 && ((x.field(Field::OP_SEL) >> k) & 1)) w = shift(dxil::Bin::LShr, w, m.u32(16));
          a[k] = sg ? m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::Shl, w, m.u32(16)), m.u32(16)) : m.and_(w, m.u32(0xFFFF));
        }
      }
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
    Value l = fl ? fmod(x, 0, f32(a[0])) : a[0], r = fl ? fmod(x, 1, f32(a[1])) : a[1];
    if (f16) {
      // min16float compares: the sources' halves (VOP3 op_sel, SDWA WORD_1: the high one).
      const bool sdwa = x.form == rd::Form::Sdwa, vop3 = x.encoding == rd::Encoding::Vop3;
      if ((vop3 && x.field(Field::ABS)) || (sdwa && (x.field(Field::SRC0_ABS) || x.field(Field::SRC1_ABS)))) return fail(std::string(name) + " with abs");
      const bool uni = last_uniform;
      Value h[2];
      for (int k = 0; k < 2; ++k) {
        uint32_t field;
        bool hi = false, neg = false;
        if (sdwa) {
          const uint32_t rg = x.field(k == 0 ? Field::VSRC0 : Field::VSRC1);
          field = x.field(k == 0 ? Field::S0 : Field::S1) ? rg : 256 + rg;
          const uint32_t sel = x.field(k == 0 ? Field::SRC0_SEL : Field::SRC1_SEL);
          if (sel < 4) return fail(std::string(name) + " of a byte (SDWA)");
          hi = sel == 5;
          neg = x.field(k == 0 ? Field::SRC0_NEG : Field::SRC1_NEG) != 0;
        } else if (vop3) {
          field = x.field(k == 0 ? Field::SRC0 : Field::SRC1);
          hi = (x.field(Field::OP_SEL) >> k) & 1;
          neg = (x.field(Field::NEG) >> k) & 1;
        } else {
          field = k == 0 ? x.field(Field::SRC0) : 256 + x.field(Field::VSRC1);
        }
        h[k] = f16_operand(field, x, hi);
        if (h[k] == kNone) return false;
        if (neg) h[k] = m.bin(dxil::Bin::Sub, m.const_float(m.f16(), 0x8000u), h[k]);
      }
      last_uniform = uni;
      l = h[0];
      r = h[1];
    }
    // A constant first is the back end's swap (VOPC's second operand is a VGPR); LLVM keeps
    // constants on the right, as DXC wrote them.
    if (m.is_constant(peel(l)) && !m.is_constant(peel(r))) {
      std::swap(l, r);
      pr = swapped(pr);
    }
    // A kept bool against -1 or 0 (bool_int): the bit itself.
    {
      Value c;
      uint32_t k = 0;
      if (!fl && (pr == dxil::Pred::IEq || pr == dxil::Pred::INe) && constant(r, k) && (k == 0 || k == 0xFFFFFFFFu) && !m.is_constant(l) && bool_int(l, c)) {
        const bool same = (pr == dxil::Pred::IEq) == (k != 0);
        return compare_out(x, name, cmpx, mark(same ? c : b_not(c), last_uniform));
      }
    }
    return compare_out(x, name, cmpx, mark(m.cmp(pr, l, r), last_uniform));
  }
  // A compare's bit: EXEC narrowed to it (v_cmpx), else into VCC or the scalar destination.
  bool compare_out(const rd::Instruction& x, std::string_view name, bool cmpx, Value bit) {
    if (cmpx) {
      return write_exec([&](Value& e) {
        Value ex;
        if (!mask(kExecLo, ex)) return false;
        e = b_op('a', ex, bit);
        return true;
      });
    }
    const uint32_t dst = x.encoding == rd::Encoding::Vop3 || x.form == rd::Form::Sdwa ? compare_dst(x) : kVcc;
    if (dst == kExecLo) return fail(std::string(name) + " into EXEC (control flow)");
    set_mask(dst, mark(bit, last_uniform));
    return true;
  }

  // ---- static const tables (DXC: `internal constant [N x i32]`; the back end puts them after
  // the code and reads them with global loads at the code's address, s_getpc_b64; the lab) ----
  std::set<uint32_t> table_starts;  // byte offsets in the code, from each s_getpc_b64 + s_add_u32
  std::unordered_map<Value, std::pair<uint32_t, Value>> table_ptr;  // stand-in -> (code byte, offset)
  std::unordered_set<Value> wide_hi;  // stand-ins: the high half of a widened byte offset (v_lshlrev_b64)
  std::map<uint32_t, std::pair<Value, dxil::Type>> tables;          // start -> (global, its type)
  bool global(const rd::Instruction& x, std::string_view name) {
    static const std::pair<const char*, uint32_t> kLoads[] = {
        {"global_load_dword", 1}, {"global_load_dwordx2", 2}, {"global_load_dwordx3", 3}, {"global_load_dwordx4", 4}};
    const auto it = std::find_if(std::begin(kLoads), std::end(kLoads), [&](const auto& e) { return name == e.first; });
    // A table of 16- or 8-bit elements (36301d50's): the dword holding the element, shifted.
    static const struct {
      const char* n;
      uint32_t bits;
      bool sign;
    } kNarrow[] = {{"global_load_ushort", 16, false}, {"global_load_sshort", 16, true}, {"global_load_ubyte", 8, false}, {"global_load_sbyte", 8, true}};
    for (const auto& f : kNarrow) {
      if (name != f.n) continue;
      if (x.field(Field::SADDR) != kNull) return fail(std::string(name) + " at a scalar address");
      uint32_t addr = 0;
      Value off = kNone;
      if (!table_of(v[x.field(Field::ADDR)], addr, off)) return fail(std::string(name) + " not of a static const table");
      const uint32_t at = addr + static_cast<uint32_t>(static_cast<int32_t>(x.field(Field::OFFSET) << 20) >> 20);
      const Value byte = (at & 3) ? m.add(off, m.u32(at & 3)) : off;
      Value word;
      if (!table_read(name, at & ~3u, m.and_(byte, m.u32(~3u)), 1, &word)) return false;
      Value r = m.and_(m.bin(dxil::Bin::LShr, word, m.bin(dxil::Bin::Shl, m.and_(byte, m.u32(3)), m.u32(3))), m.u32((1u << f.bits) - 1));
      if (f.sign) r = m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::Shl, r, m.u32(32 - f.bits)), m.u32(32 - f.bits));
      v[x.field(Field::VDST)] = mark(r, uniform(v[x.field(Field::ADDR)]));
      return true;
    }
    if (it == std::end(kLoads)) return fail(std::string(name));
    uint32_t addr = 0;
    Value off = kNone;
    if (x.field(Field::SADDR) != kNull || !table_of(v[x.field(Field::ADDR)], addr, off)) return rt_load(x, it->second);
    const int32_t imm = static_cast<int32_t>(x.field(Field::OFFSET) << 20) >> 20;
    Value out[4];
    if (!table_read(name, addr + static_cast<uint32_t>(imm), off, it->second, out)) return false;
    for (uint32_t j = 0; j < it->second; ++j) v[x.field(Field::VDST) + j] = mark(out[j], uniform(v[x.field(Field::ADDR)]));
    return true;
  }
  // A load by address that is not of a static table: a walk's node or structure read (rt_call).
  bool rt_load(const rd::Instruction& x, uint32_t n) {
    const uint32_t a = x.field(Field::ADDR), sa = x.field(Field::SADDR);
    Value lo = kNone, hi = kNone, voff = m.u32(0);
    if (sa == kNull) {
      lo = v[a], hi = v[a + 1];
    } else {
      if (!scalar(sa, lo) || !scalar(sa + 1, hi)) return false;
      voff = v[a];
    }
    if (lo == kNone || hi == kNone || voff == kNone) return fail("a load by address read before written");
    const int32_t imm = static_cast<int32_t>(x.field(Field::OFFSET) << 20) >> 20;
    for (uint32_t j = 0; j < n; ++j) {
      v[x.field(Field::VDST) + j] = mark(rt_call("am.rt.load", m.i32(), {i32(lo), i32(hi), i32(voff), m.u32(static_cast<uint32_t>(imm) + 4 * j)}), false);
    }
    return true;
  }
  // `n` dwords of the table holding code byte `at` + the byte offset `off`.
  // A table's address: a stand-in, or a loop's register holding them (a loop whose tail sets
  // the address again): the register's offsets (each stand-in is offset ^ 0xC0DE0000), checked
  // once the walk is done (table_vars_ok: every value the register gets is the same table's).
  std::vector<std::pair<uint32_t, uint32_t>> table_vars;  // variable -> the table's code byte
  bool table_of(Value tp, uint32_t& addr, Value& off) {
    if (const auto it = table_ptr.find(tp); it != table_ptr.end()) {
      addr = it->second.first;
      off = it->second.second;
      return true;
    }
    const dxil::ValueInfo& vi = m.value(tp);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Read) return false;
    const uint32_t var = in.aux;
    bool found = false;
    for (const auto& [tv, a] : table_vars) {
      if (tv == var) addr = a, found = true;
    }
    for (size_t k = 0; k < m.inst_count() && !found; ++k) {
      const dxil::Inst& w = m.inst(static_cast<uint32_t>(k));
      if (w.op != dxil::Op::Write || w.aux != var) continue;
      if (const auto it = table_ptr.find(w.ops[0]); it != table_ptr.end()) {
        addr = it->second.first;
        table_vars.emplace_back(var, addr);
        found = true;
      }
    }
    if (found) off = m.xor_(tp, m.u32(0xC0DE0000u));
    return found;
  }
  bool table_vars_ok() {
    for (const auto& [var, a] : table_vars) {
      for (size_t k = 0; k < m.inst_count(); ++k) {
        const dxil::Inst& w = m.inst(static_cast<uint32_t>(k));
        if (w.op != dxil::Op::Write || w.aux != var) continue;
        const Value q = w.ops[0];
        const auto it = table_ptr.find(q);
        bool ok = it != table_ptr.end() && it->second.first == a;
        if (!ok && m.value(q).kind == dxil::ValueKind::Inst) {
          const dxil::Inst& r = m.inst(static_cast<uint32_t>(m.value(q).bits));
          ok = r.op == dxil::Op::Read && std::any_of(table_vars.begin(), table_vars.end(), [&](const auto& e) { return e.first == r.aux && e.second == a; });
        }
        if (!ok) return fail("a loop's table address not always the same table's");
      }
    }
    return true;
  }
  // The back end writes the program's constant data after the code: two s_endpgm, the data's
  // dword count, the data, an s_endpgm (game programs: 985 of 2,682 compute; the lab). An array
  // nothing reads stays (DXC keeps a `static const` array the code folded), so every table is
  // made up front, in address order: one array per table start the code reads, the data before
  // the first start one more.
  uint32_t data_begin = 0, data_end = 0;  // the data's bytes in the code (none: equal)
  std::map<uint32_t, std::pair<Value, dxil::Type>>::iterator make_table(uint32_t start, uint32_t end, uint32_t key = 0xFFFFFFFFu) {
    const uint32_t words = (end - start) / 4;
    const dxil::Type t = m.array(m.i32(), words);
    std::vector<Value> elems;
    for (uint32_t q = 0; q < words; ++q) elems.push_back(m.u32(code[start / 4 + q]));
    const Value g = m.global("am.table." + std::to_string(tables.size()), t, 0, 4, m.aggregate(t, elems));
    return tables.emplace(key == 0xFFFFFFFFu ? start : key, std::make_pair(g, t)).first;
  }
  void find_data() {
    size_t e = code.size();
    while (e && code[e - 1] == 0xBF9F0000u) --e;
    if (e < 4 || code[e - 1] != 0xBF810000u) return;
    for (size_t i = e - 3;; --i) {
      if (code[i] == 0xBF810000u && code[i - 1] == 0xBF810000u && code[i + 1] == e - 1 - (i + 2)) {
        data_begin = static_cast<uint32_t>((i + 2) * 4);
        data_end = static_cast<uint32_t>((e - 1) * 4);
        break;
      }
      if (i < 2 || e - i > 0x10000) return;
    }
  }
  void data_tables() {
    if (data_end <= data_begin) return;
    std::set<uint32_t> cuts{data_begin, data_end};
    for (const uint32_t t : table_starts) {
      if (t > data_begin && t < data_end && t % 4 == 0) cuts.insert(t);
    }
    // (The PC form drops what nothing reads: the validator refuses an unused internal global.)
    for (auto c = cuts.begin(); std::next(c) != cuts.end(); ++c) {
      const Value g = make_table(*c, *std::next(c))->second.first;
      if (form == LiftForm::Console) m.keep_global(g);
    }
  }
  bool table_read(std::string_view name, uint32_t at, Value off, uint32_t n, Value* out, uint32_t span_to = 0) {
    // The table holding the address: the last start at or before it; it ends at the next start or
    // at the code's end padding (s_code_end).
    auto ts = table_starts.upper_bound(at);
    // (Just before a table at a variable index: `tbl[i - 1]`, the address of the element before
    // the table plus 4 * i; the table's, at a negative base.)
    uint32_t cv = 0;
    const bool before = ts == table_starts.begin() && ts != table_starts.end() && off != kNone && !constant(off, cv) && *ts - at <= 64 && (*ts - at) % 4 == 0;
    if (ts == table_starts.begin() && !before) return fail(std::string(name) + " before any table (byte " + std::to_string(at) + ", " + std::to_string(table_starts.size()) + " tables)");
    if (!before) --ts;
    const uint32_t start = *ts;
    const auto next = std::next(ts);
    uint32_t end = next != table_starts.end() ? *next : static_cast<uint32_t>(code.size() * 4);
    if (next == table_starts.end() && start >= data_begin && start < data_end) {
      end = data_end;
    } else if (next == table_starts.end()) {
      for (uint32_t q = start / 4; q < code.size(); ++q) {
        if (code[q] == 0xBF9F0000u) {
          end = q * 4;
          break;
        }
      }
    }
    // (Spanning to the table holding span_to: one array over the tables between, keyed apart.)
    if (span_to > start) {
      auto ss = table_starts.upper_bound(span_to);
      const auto sn = ss;
      if (sn != table_starts.end()) end = std::max(end, *sn);
      else if (span_to >= data_begin && span_to < data_end) end = std::max(end, data_end);
      else return fail(std::string(name) + " of tables the paths chose, the last one not ended");
    }
    if (start % 4 || end <= start || end > code.size() * 4) return fail(std::string(name) + " of a table outside the code");
    const uint32_t key = span_to > start ? start + 1 : start;
    auto tb = tables.find(key);
    if (tb == tables.end()) tb = make_table(start, end, key);
    Value idx;
    uint32_t c = 0;
    const auto sh = shifted.find(off);
    if (constant(off, c)) {
      if (c % 4) return fail(std::string(name) + " at a byte offset not a whole dword");
      idx = m.u32(c / 4);
    } else if (sh != shifted.end() && sh->second.second >= 2) {
      idx = sh->second.second == 2 ? sh->second.first : shift(dxil::Bin::Shl, sh->second.first, m.u32(sh->second.second - 2));
    } else {
      idx = m.bin(dxil::Bin::LShr, off, m.u32(2));
    }
    const uint32_t base = (at - start) / 4;  // (negative, wrapped: before)
    if ((at - start) % 4) return fail(std::string(name) + " at a byte offset not a whole dword");
    for (uint32_t j = 0; j < n; ++j) {
      const uint32_t bj = before ? static_cast<uint32_t>(-static_cast<int32_t>((start - at) / 4)) + j : base + j;
      const Value i2 = bj ? m.add(idx, m.u32(bj)) : idx;
      const Value ptr = m.gep(tb->second.second, tb->second.first, {m.u32(0), i2});
      out[j] = m.load(m.i32(), ptr, 4);
    }
    return true;
  }

  // ---- group shared memory (LDS) ----
  // One array of the program's LDS dwords (DXC declares one per groupshared variable; their
  // layout is the back end's), addressed by dword: the byte address over 4.
  Value lds = kNone;
  dxil::Type lds_type = 0;
  bool lds_ptr(Value addr, uint32_t bytes, Value& ptr) {
    if (bytes % 4) return fail("an LDS access at a byte offset not a whole dword");
    if (lds == kNone) {
      if (p.lds_bytes == 0) return fail("an LDS access in a program with no LDS");
      lds_type = m.array(m.i32(), (p.lds_bytes + 3) / 4);  // (a 16-bit array's last half in the last dword)
      lds = m.global("am.lds", lds_type, 3, 4);
    }
    Value idx;
    const auto it = shifted.find(addr);
    if (it != shifted.end() && it->second.second >= 2) {
      idx = it->second.second == 2 ? it->second.first : shift(dxil::Bin::Shl, it->second.first, m.u32(it->second.second - 2));
    } else {
      idx = m.bin(dxil::Bin::LShr, addr, m.u32(2));
    }
    if (bytes) idx = m.add(idx, m.u32(bytes / 4));
    ptr = m.gep(lds_type, lds, {m.u32(0), idx});
    return true;
  }
  // __XB_LaneSwizzle(value, offset) (dxc-xbox-intrinsics.md): quad permutes (offset bit 15) or
  // lane ^ / & / | masks within 32 lanes. The PC form: QuadReadLaneAt, QuadReadAcrossX / Y /
  // Diagonal, else WaveReadLaneAt of the lane the masks give.
  bool swizzle(Value val, uint32_t off, uint32_t vd) {
    Value r;
    if (off & 0x8000) {
      const uint32_t q[4] = {off & 3, (off >> 2) & 3, (off >> 4) & 3, (off >> 6) & 3};
      if (quad_stand_in(val, q, r)) {
        v[vd] = r;
        return true;
      }
    }
    if (form == LiftForm::Console) {
      const bool fl = m.type_of(val) == m.f32();
      const dxil::Type t = fl ? m.f32() : m.i32();
      const Value fn = m.declare(fl ? "xbox.LaneSwizzle.float" : "xbox.LaneSwizzle.i32", m.function(t, {m.i32(), t, m.i32()}), dxil::Attr::None);
      r = m.call(fn, {m.u32(53), val, m.u32(off)});
    } else {
      const Value vi = i32(val);
      const auto quad_op = [&](uint32_t k) {
        return m.dx_call(123, "quadOp", m.i32(), m.i32(), {m.i32(), m.i8()}, dxil::Attr::None, {vi, m.u8(static_cast<uint8_t>(k))});
      };
      if (off & 0x8000) {
        const uint32_t q[4] = {off & 3, (off >> 2) & 3, (off >> 4) & 3, (off >> 6) & 3};
        if (!quad_perm(vi, q, r)) return fail("ds_swizzle_b32 of quad permute " + std::to_string(off & 0xFF));
      } else {
        const uint32_t am = off & 31, om = (off >> 5) & 31, xm = (off >> 10) & 31;
        if (am == 31 && om == 0 && xm >= 1 && xm <= 3) {
          r = quad_op(xm - 1);
        } else {
          const Value lane = m.xor_(m.or_(m.and_(lane_index(), m.u32(0xFFFFFFE0u | am)), m.u32(om)), m.u32(xm));
          r = m.dx_call(117, "waveReadLaneAt", m.i32(), m.i32(), {m.i32(), m.i32()}, dxil::Attr::None, {vi, lane});
        }
      }
    }
    v[vd] = mark(r, false);
    return true;
  }
  // ---- a merged ES or GS program's rings (LDS on the console) ----
  // A geometry program's input vertex k at ring dword k * kGsVertexDwords (start()).
  static constexpr uint32_t kGsVertexDwords = 0x1000;
  // A geometry program's output vertices: the GS-VS ring dwords each emit sends (gs_message).
  std::vector<std::vector<Value>> gs_out;
  uint32_t gs_emitted = 0;
  // The bits arithmetic on constants makes (the ring addresses, from a lane and wave of 0).
  bool fold(Value x, uint32_t& c, int depth = 0) const {
    if (depth > 48) return false;
    x = peel(x);
    if (constant(x, c)) return true;
    const dxil::ValueInfo& vi = m.value(x);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    uint32_t a = 0, b = 0, d = 0;
    if (in.op == dxil::Op::Bin) {
      if (!fold(in.ops[0], a, depth + 1) || !fold(in.ops[1], b, depth + 1)) return false;
      switch (static_cast<dxil::Bin>(in.code)) {
        case dxil::Bin::Add: c = a + b; return true;
        case dxil::Bin::Sub: c = a - b; return true;
        case dxil::Bin::Mul: c = a * b; return true;
        case dxil::Bin::Shl: c = a << (b & 31); return true;
        case dxil::Bin::LShr: c = a >> (b & 31); return true;
        case dxil::Bin::AShr: c = static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31)); return true;
        case dxil::Bin::And: c = a & b; return true;
        case dxil::Bin::Or: c = a | b; return true;
        case dxil::Bin::Xor: c = a ^ b; return true;
        default: return false;
      }
    }
    if (in.op == dxil::Op::Cast) {
      if (!fold(in.ops[0], a, depth + 1)) return false;
      const dxil::Type to = m.type_of(x), from = m.type_of(in.ops[0]);
      const auto width = [&](dxil::Type t) { return t == m.i1() ? 1u : t == m.i8() ? 8u : t == m.i16() ? 16u : t == m.i32() ? 32u : 0u; };
      const uint32_t wt = width(to), wf = width(from);
      if (!wt || !wf) return false;
      if (static_cast<dxil::Cast>(in.code) == dxil::Cast::Trunc || static_cast<dxil::Cast>(in.code) == dxil::Cast::ZExt) {
        const uint32_t w = std::min(wt, wf);
        c = w == 32 ? a : a & ((1u << w) - 1);
        return true;
      }
      if (static_cast<dxil::Cast>(in.code) == dxil::Cast::SExt) {
        c = wf == 32 ? a : static_cast<uint32_t>(static_cast<int32_t>(a << (32 - wf)) >> (32 - wf));
        return true;
      }
      return false;
    }
    std::vector<Value> g;
    if ((dx_args(x, 48, g) || dx_args(x, 49, g)) && g.size() == 3) {  // IMad, UMad
      if (!fold(g[0], a, depth + 1) || !fold(g[1], b, depth + 1) || !fold(g[2], d, depth + 1)) return false;
      c = a * b + d;
      return true;
    }
    if ((dx_args(x, 51, g) || dx_args(x, 52, g)) && g.size() == 3) {  // Ibfe, Ubfe (width, offset, value)
      if (!fold(g[0], a, depth + 1) || !fold(g[1], b, depth + 1) || !fold(g[2], d, depth + 1)) return false;
      a &= 31;
      b &= 31;
      if (a == 0) {
        c = 0;
        return true;
      }
      const uint32_t f = (d >> b) & (a + b >= 32 ? 0xFFFFFFFFu >> b : (1u << a) - 1);
      const uint32_t w = std::min(a, 32 - b);
      c = dx_args(x, 51, g) && w < 32 ? static_cast<uint32_t>(static_cast<int32_t>(f << (32 - w)) >> (32 - w)) : f;
      return true;
    }
    return false;
  }
  // The signature element (index) that holds register `reg`'s component `col`, or SIZE_MAX.
  static size_t sig_at(const std::vector<LiftSig>& sig, uint32_t reg, uint32_t col) {
    for (size_t k = 0; k < sig.size(); ++k) {
      if (sig[k].reg == reg && ((sig[k].mask >> col) & 1u)) return k;
    }
    return SIZE_MAX;
  }
  // Ring dword d of an ES program's vertex or a GS program's output vertex: its output element's
  // component (row d / 4, component d % 4); a dword no element holds is not read.
  bool ring_output(uint32_t d, Value val) {
    const size_t k = sig_at(info.vs.outputs, d / 4, d % 4);
    if (k == SIZE_MAX || vs.out_id[k] == kDropped) return true;
    const LiftSig& e = info.vs.outputs[k];
    if (e.precision != 0 || (e.type != 1 && e.type != 2 && e.type != 3)) return fail("a ring output " + e.name + " of type " + std::to_string(e.type));
    uint32_t lo = 0;
    while (!((e.mask >> lo) & 1u)) ++lo;
    m.store_output(vs.out_id[k], static_cast<uint8_t>(d % 4 - lo), e.type == 3 ? f32(i32(val)) : i32(val));
    return true;
  }
  // A GS program's input vertex `vertex`, its ring dword d (as ring_output's).
  bool ring_input(uint32_t vertex, uint32_t d, Value& out) {
    if (vertex >= 3) return fail("a geometry program's input vertex " + std::to_string(vertex));
    const size_t k = sig_at(info.vs.inputs, d / 4, d % 4);
    if (k == SIZE_MAX) return fail("ring dword " + std::to_string(d) + " of no input element");
    const LiftSig& e = info.vs.inputs[k];
    if (e.precision != 0 || (e.type != 1 && e.type != 2 && e.type != 3)) return fail("a ring input " + e.name + " of type " + std::to_string(e.type));
    uint32_t lo = 0;
    while (!((e.mask >> lo) & 1u)) ++lo;
    const Value x = m.load_input_vertex(vs.in_id[k], static_cast<uint8_t>(d % 4 - lo), vertex, e.type == 3);
    out = e.type == 3 ? i32(x) : x;
    return true;
  }
  // The ES-GS ring: an ES program writes its vertex's outputs at their signature's places (ring
  // dword d: row d / 4, component d % 4, as the reference's io.rs models it), a GS program reads
  // its input vertices' there; a GS program's writes are its output vertices' (vertex d / the
  // record's vertex dwords), stored at each emit (gs_message).
  bool ring_ds(const rd::Instruction& x, std::string_view name) {
    const uint32_t o0 = x.field(Field::OFFSET0), o1 = x.field(Field::OFFSET1);
    const uint32_t addr_r = x.field(Field::ADDR), d0 = x.field(Field::DATA0), d1 = x.field(Field::DATA1), vd = x.field(Field::VDST);
    if (!exec_true() || !open.empty()) return fail(std::string(name) + " of a ring under a narrowed EXEC");
    uint32_t base = 0;
    if (v[addr_r] == kNone || !fold(v[addr_r], base)) return fail(std::string(name) + ": a ring address not a constant");
    const bool write = name.starts_with("ds_write");
    std::vector<std::pair<uint32_t, uint32_t>> dw;  // (byte address, register)
    static const std::pair<const char*, uint32_t> kOne[] = {{"ds_write_b32", 1}, {"ds_write_b64", 2}, {"ds_write_b96", 3}, {"ds_write_b128", 4},
                                                            {"ds_read_b32", 1},  {"ds_read_b64", 2},  {"ds_read_b96", 3},  {"ds_read_b128", 4}};
    static const struct {
      const char* n;
      uint32_t dwords, scale;
    } kTwo[] = {{"ds_write2_b32", 1, 4},       {"ds_write2_b64", 2, 8},       {"ds_write2st64_b32", 1, 256}, {"ds_write2st64_b64", 2, 512},
                {"ds_read2_b32", 1, 4},        {"ds_read2_b64", 2, 8},        {"ds_read2st64_b32", 1, 256},  {"ds_read2st64_b64", 2, 512}};
    for (const auto& [n, k] : kOne) {
      if (name != n) continue;
      for (uint32_t j = 0; j < k; ++j) dw.push_back({base + (o0 | o1 << 8) + 4 * j, (write ? d0 : vd) + j});
    }
    for (const auto& t : kTwo) {
      if (name != t.n) continue;
      for (uint32_t j = 0; j < t.dwords; ++j) dw.push_back({base + o0 * t.scale + 4 * j, (write ? d0 : vd) + j});
      for (uint32_t j = 0; j < t.dwords; ++j) dw.push_back({base + o1 * t.scale + 4 * j, (write ? d1 : vd + t.dwords) + j});
    }
    if (dw.empty()) return fail(std::string(name) + " on a ring");
    std::vector<std::pair<uint32_t, Value>> reads;
    for (const auto& [a, r] : dw) {
      if (a % 4 || r >= 256) return fail(std::string(name) + " of a ring at byte " + std::to_string(a));
      const uint32_t d = a / 4;
      if (!write) {
        if (p.stage != HwStage::Gs) return fail("an ES program's ring read");
        Value val;
        if (!ring_input(d / kGsVertexDwords, d % kGsVertexDwords, val)) return false;
        reads.push_back({r, val});
        continue;
      }
      if (v[r] == kNone) return fail("v" + std::to_string(r) + " read before written");
      if (p.stage == HwStage::Es) {
        if (!ring_output(d, v[r])) return false;
        continue;
      }
      const uint32_t vert = d / p.gs_vertex_dwords;
      if (vert >= gs_out.size()) return fail("a GS output vertex past the most (" + std::to_string(vert) + ")");
      gs_out[vert][d % p.gs_vertex_dwords] = v[r];
    }
    for (const auto& [r, val] : reads) v[r] = mark(val, false);
    return true;
  }
  // s_sendmsg MSG_GS (EmitStream, CutStream: stream in bits 8-9) and MSG_GS_DONE (the end).
  bool gs_message(uint32_t simm) {
    const uint32_t msg = simm & 0xF, op = (simm >> 4) & 3, stream = (simm >> 8) & 3;
    if (msg == 3) return true;
    if (!exec_true() || !open.empty()) return fail("a GS message under a narrowed EXEC");
    if (stream != 0) return fail("a GS stream past 0");
    if (op == 1) {
      m.cut_stream(0);
      return true;
    }
    if (op != 2) return fail("GS message op " + std::to_string(op));
    if (gs_emitted >= gs_out.size()) return fail("more GS emits than the most vertices");
    for (uint32_t d = 0; d < p.gs_vertex_dwords; ++d) {
      const Value val = gs_out[gs_emitted][d];
      if (val != kNone && !ring_output(d, val)) return false;
    }
    m.emit_stream(0);
    ++gs_emitted;
    return true;
  }

  bool ds(const rd::Instruction& x, std::string_view name) {
    if (x.field(Field::GDS)) return fail(std::string(name) + " (GDS)");
    if (p.stage == HwStage::Es || p.stage == HwStage::Gs) return ring_ds(x, name);
    const uint32_t o0 = x.field(Field::OFFSET0), o1 = x.field(Field::OFFSET1);
    const uint32_t addr_r = x.field(Field::ADDR), d0 = x.field(Field::DATA0), d1 = x.field(Field::DATA1), vd = x.field(Field::VDST);
    const auto vreg = [&](uint32_t r, Value& out) {
      out = v[r];
      return out != kNone || fail("v" + std::to_string(r) + " read before written");
    };
    Value addr;
    if (!vreg(addr_r, addr)) return false;
    const dxil::Type ti = m.i32();
    if (name == "ds_swizzle_b32") return swizzle(addr, o0 | o1 << 8, vd);
    // A backward permute: each lane reads DATA0 of the lane its address names (bytes, 4 a lane):
    // WaveReadLaneAt.
    if (name == "ds_bpermute_b32") {
      Value d;
      if (!vreg(d0, d)) return false;
      const uint32_t off = o0 | o1 << 8;
      const Value lane = m.and_(m.bin(dxil::Bin::LShr, off ? m.add(addr, m.u32(off)) : addr, m.u32(2)), m.u32(wave64 ? 63 : 31));
      v[vd] = mark(m.dx_call(117, "waveReadLaneAt", m.i32(), m.i32(), {m.i32(), m.i32()}, dxil::Attr::None, {i32(d), lane}), false);
      return true;
    }
    // Plain reads and writes of 1-4 dwords at the 16-bit offset.
    static const std::pair<const char*, uint32_t> kWide[] = {{"ds_write_b32", 1}, {"ds_write_b64", 2}, {"ds_write_b96", 3}, {"ds_write_b128", 4},
                                                             {"ds_read_b32", 1},  {"ds_read_b64", 2},  {"ds_read_b96", 3},  {"ds_read_b128", 4}};
    for (const auto& [n, k] : kWide) {
      if (name != n) continue;
      const uint32_t off = o0 | o1 << 8;
      const bool write = name.starts_with("ds_write");
      for (uint32_t j = 0; j < k; ++j) {
        Value ptr;
        if (!lds_ptr(addr, off + 4 * j, ptr)) return false;
        if (write) {
          Value d;
          if (!vreg(d0 + j, d)) return false;
          m.store(ptr, d, 4);
        } else {
          v[vd + j] = mark(m.load(ti, ptr, 4), false);
        }
      }
      if (write) wrote();
      return true;
    }
    // 8- and 16-bit accesses (a groupshared min16 / uint16_t / byte array) into the dword array:
    // a read takes its bits out of the dword; a write clears its bits and sets them, each one
    // atomic, so lanes writing the dword's other bits at once keep theirs. The d16 forms read or
    // write a register's low half (d16_hi: its high half), the other half kept.
    {
      static const struct {
        const char* n;
        uint32_t bits;
        bool write, sign, hi, keep;
      } kNarrow[] = {{"ds_write_b8", 8, true, false, false, false},         {"ds_write_b16", 16, true, false, false, false},
                     {"ds_write_b8_d16_hi", 8, true, false, true, false},   {"ds_write_b16_d16_hi", 16, true, false, true, false},
                     {"ds_read_u8", 8, false, false, false, false},         {"ds_read_i8", 8, false, true, false, false},
                     {"ds_read_u16", 16, false, false, false, false},       {"ds_read_i16", 16, false, true, false, false},
                     {"ds_read_u8_d16", 8, false, false, false, true},      {"ds_read_i8_d16", 8, false, true, false, true},
                     {"ds_read_u16_d16", 16, false, false, false, true},    {"ds_read_u8_d16_hi", 8, false, false, true, true},
                     {"ds_read_i8_d16_hi", 8, false, true, true, true},     {"ds_read_u16_d16_hi", 16, false, false, true, true}};
      for (const auto& f : kNarrow) {
        if (name != f.n) continue;
        const uint32_t off = o0 | o1 << 8;
        const Value full = off ? m.add(addr, m.u32(off)) : addr;
        Value ptr;
        if (!lds_ptr(full, 0, ptr)) return false;
        const Value sh = m.bin(dxil::Bin::Shl, m.and_(full, m.u32(3)), m.u32(3));
        const uint32_t ones = f.bits == 8 ? 0xFFu : 0xFFFFu;
        if (f.write) {
          Value d;
          if (!vreg(d0, d)) return false;
          d = m.and_(f.hi ? m.bin(dxil::Bin::LShr, i32(d), m.u32(16)) : i32(d), m.u32(ones));
          m.atomic_rmw(dxil::Rmw::And, ptr, m.xor_(m.bin(dxil::Bin::Shl, m.u32(ones), sh), m.u32(0xFFFFFFFFu)));
          m.atomic_rmw(dxil::Rmw::Or, ptr, m.bin(dxil::Bin::Shl, d, sh));
          wrote();
          return true;
        }
        Value r = m.and_(m.bin(dxil::Bin::LShr, m.load(ti, ptr, 4), sh), m.u32(ones));
        if (f.sign) r = m.bin(dxil::Bin::AShr, m.bin(dxil::Bin::Shl, r, m.u32(32 - f.bits)), m.u32(32 - f.bits));
        if (f.keep) {
          if (f.sign || f.bits == 8) r = m.and_(r, m.u32(0xFFFF));
          const Value old = v[vd] != kNone ? i32(v[vd]) : m.u32(0);
          r = f.hi ? m.or_(m.and_(old, m.u32(0xFFFF)), m.bin(dxil::Bin::Shl, r, m.u32(16))) : m.or_(m.and_(old, m.u32(0xFFFF0000u)), r);
        }
        v[vd] = mark(r, false);
        return true;
      }
    }
    // Two dwords (or pairs) at offset0 and offset1, in dwords (st64: 64 dwords).
    if (name.starts_with("ds_write2") || name.starts_with("ds_read2")) {
      const bool write = name.starts_with("ds_write2");
      const bool st64 = name.find("st64") != std::string_view::npos;
      const uint32_t w = name.ends_with("_b64") ? 2 : 1;
      const uint32_t unit = 4 * w * (st64 ? 64 : 1);
      for (uint32_t half = 0; half < 2; ++half) {
        const uint32_t off = (half ? o1 : o0) * unit;
        for (uint32_t j = 0; j < w; ++j) {
          Value ptr;
          if (!lds_ptr(addr, off + 4 * j, ptr)) return false;
          if (write) {
            Value d;
            if (!vreg((half ? d1 : d0) + j, d)) return false;
            m.store(ptr, d, 4);
          } else {
            v[vd + half * w + j] = mark(m.load(ti, ptr, 4), false);
          }
        }
      }
      if (write) wrote();
      return true;
    }
    // InterlockedAdd / ... on groupshared: atomicrmw (the _rtn forms return the value before).
    static const std::pair<const char*, dxil::Rmw> kAtomics[] = {
        {"add", dxil::Rmw::Add}, {"sub", dxil::Rmw::Sub},   {"and", dxil::Rmw::And},   {"or", dxil::Rmw::Or},     {"xor", dxil::Rmw::Xor},
        {"min_i32", dxil::Rmw::Min}, {"max_i32", dxil::Rmw::Max}, {"min_u32", dxil::Rmw::UMin}, {"max_u32", dxil::Rmw::UMax},
        {"wrxchg", dxil::Rmw::Xchg}};
    std::string_view op = name.substr(3);
    const bool rtn = op.find("_rtn") != std::string_view::npos;
    std::string opn(op);
    if (rtn) opn.erase(opn.find("_rtn"), 4);
    if (opn.ends_with("_u32") && opn != "min_u32" && opn != "max_u32") opn.resize(opn.size() - 4);
    if (opn.ends_with("_b32")) opn.resize(opn.size() - 4);
    const uint32_t off = o0 | o1 << 8;
    if (opn == "cmpst" || opn == "cmpst_b32") {
      // ds_cmpst_b32: DATA0 the compare value, DATA1 the new one.
      Value ptr, cmp, val;
      if (!lds_ptr(addr, off, ptr) || !vreg(d0, cmp) || !vreg(d1, val)) return false;
      const Value r = m.cmpxchg(ptr, cmp, val);
      wrote();
      if (rtn) v[vd] = mark(r, false);
      return true;
    }
    for (const auto& [n, rmw] : kAtomics) {
      if (opn != n) continue;
      Value ptr, val;
      if (!lds_ptr(addr, off, ptr) || !vreg(d0, val)) return false;
      const Value r = m.atomic_rmw(rmw, ptr, val);
      wrote();
      if (rtn) v[vd] = mark(r, false);
      return true;
    }
    return fail(std::string(name) + " (DS)");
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
    infer(index,
          format && !offen ? dxil::ResourceKind::TypedBuffer : idxen ? dxil::ResourceKind::StructuredBuffer : dxil::ResourceKind::RawBuffer,
          !name.starts_with("buffer_load"));
    // 16-bit elements (two to a register): typed loads only (below).
    const bool d16 = name.find("_d16") != std::string_view::npos;
    if (d16 && !((name.starts_with("buffer_load_format_d16_") || name.starts_with("buffer_store_format_d16_")) && format && !offen)) {
      return fail(std::string(name) + " (16-bit elements)");
    }
    const bool store = name.starts_with("buffer_store");
    const uint32_t comps = count_of(name);
    const auto vreg = [&](uint32_t r, Value& out) {
      out = v[r];
      return out != kNone || fail("v" + std::to_string(r) + " read before written");
    };
    if (name.starts_with("buffer_atomic_")) {
      // InterlockedAdd / And / Or / Xor / Min / Max / Exchange / CompareExchange: DXIL atomicBinOp
      // (78; Add 0, And 1, Or 2, Xor 3, IMin 4, IMax 5, UMin 6, UMax 7, Exchange 8) and
      // atomicCompareExchange (79), at the resource's coordinates (raw: the byte; structured: the
      // element and the byte; typed: the index). GLC returns the value before.
      const std::string_view op = name.substr(std::string_view("buffer_atomic_").size());
      static const std::pair<const char*, uint32_t> kOps[] = {{"add", 0}, {"and", 1}, {"or", 2},   {"xor", 3},  {"smin", 4},
                                                               {"smax", 5}, {"umin", 6}, {"umax", 7}, {"swap", 8}, {"cmpswap", 99}};
      const auto it = std::find_if(std::begin(kOps), std::end(kOps), [&](const auto& e) { return op == e.first; });
      if (it == std::end(kOps)) return fail(std::string(name));
      const uint32_t kind = kind_of(index);
      if (kind == 0) return false;
      const dxil::Type ti = m.i32();
      const Value ui = m.undef(ti);
      Value c0 = kNone, c1 = ui, c2 = ui;
      if (kind == static_cast<uint32_t>(dxil::ResourceKind::TypedBuffer)) {
        if (offen || imm != 0 || !so_zero) return fail(std::string(name) + " on a typed buffer at an offset");
        c0 = m.u32(0);  // (no index: element 0)
        if (idxen && !vreg(vaddr, c0)) return false;
        if (!atomic_u32(index, name)) return false;
      } else if (kind == static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
        // (No index: element 0, as the back end addresses `o[0]`.)
        Value at = kNone;
        if (idxen && !vreg(vaddr, c0)) return false;
        if (!idxen) c0 = m.u32(0);
        if (offen && !vreg(vaddr + (idxen ? 1 : 0), at)) return false;
        if (at == kNone) at = m.u32(imm);
        else if (imm) at = m.add(at, m.u32(imm));
        if (!so_zero) at = m.add(at, so);
        c1 = at;
      } else if (kind == static_cast<uint32_t>(dxil::ResourceKind::RawBuffer) && !idxen) {
        Value at = kNone;
        if (offen && !vreg(vaddr, at)) return false;
        if (at == kNone) at = m.u32(imm);
        else if (imm) at = m.add(at, m.u32(imm));
        if (!so_zero) at = m.add(at, so);
        c0 = at;
      } else {
        return fail(std::string(name) + (idxen ? " idxen" : "") + " on PSV0 kind " + std::to_string(kind));
      }
      const Value h = use(index, static_cast<dxil::ResourceKind>(kind));
      if (h == kNone) return false;
      Value val, cmp = kNone;
      if (!vreg(vdata, val)) return false;
      if (it->second == 99 && !vreg(vdata + 1, cmp)) return false;
      // In an atomic head, the sum of a value every lane has its own of: each thread adds its own.
      Value own = val;
      if (const auto ws = wave_sums.find(val); atomic_end && it->second == 0 && ws != wave_sums.end()) own = ws->second;
      const Value r = it->second == 99
                          ? m.dx_call(79, "atomicCompareExchange", ti, ti, {m.handle_type(), ti, ti, ti, ti, ti}, dxil::Attr::None, {h, c0, c1, c2, cmp, val})
                          : m.dx_call(78, "atomicBinOp", ti, ti, {m.handle_type(), ti, ti, ti, ti, ti}, dxil::Attr::None, {h, m.u32(it->second), c0, c1, c2, own});
      wrote();
      if (x.field(Field::GLC)) {
        v[vdata] = mark(r, false);
        // In an atomic head: the first lane's result, which only the tail may read.
        if (atomic_end) v[vdata] = div_value(Div::AtomicOld, r, val);
      }
      return true;
    }
    if (format && !offen) {
      // A typed buffer (Buffer, RWBuffer): the element at the index (none: element 0, DXC's
      // constant index folded).
      if (imm != 0 || !so_zero) return fail(std::string(name) + " with an offset into the element");
      Value at = m.u32(0);
      if (idxen && !vreg(vaddr, at)) return false;
      const Value h = use(index, dxil::ResourceKind::TypedBuffer);
      if (h == kNone) return false;
      // d16: a min16float buffer (learned; the resources are declared ahead).
      if (d16 || (!is_heap(index) && m.resource(decl[psv_of(index) - info.resources.data()]).comp_type == 8)) {
        if (is_heap(index)) return fail(std::string(name) + " of a heap buffer (16-bit elements)");
        const uint32_t k = static_cast<uint32_t>(psv_of(index) - info.resources.data());
        if (!d16) return fail(std::string(name) + " of a min16float buffer without d16");
        if (m.resource(decl[k]).comp_type != 8) {
          if (hints) {
            (*hints)[{0, kHalfHint + k}] = 'h';
            retry = true;
          }
          return fail("a min16float typed buffer (learned; lifted again)");
        }
      }
      if (store) {
        if (comps != 4) return fail(std::string(name) + " (a store of fewer components)");
        std::vector<Value> vals(4);
        for (uint32_t k = 0; k < 4; ++k) {
          // 16-bit elements: min16floats, two to a register (low first): bufferStore.f16.
          if (!vreg(vdata + (d16 ? k / 2 : k), vals[k])) return false;
          vals[k] = d16 ? half_of(vals[k], k % 2 != 0) : f32(vals[k]);
        }
        m.buffer_store(h, at, vals, 15);
        wrote();
        return true;
      }
      const Value rr = m.buffer_load(d16 ? m.f16() : m.f32(), h, at);
      if (d16) {
        // min16float elements (bufferLoad.f16), two halves to a register, low first.
        const uint32_t n = name.ends_with("_xyzw") ? 4 : name.ends_with("_xyz") ? 3 : name.ends_with("_xy") ? 2 : 1;
        for (uint32_t k = 0; k < n; k += 2) {
          const Value lo = m.extract(rr, k);
          const Value hi = k + 1 < n ? m.extract(rr, k + 1) : kNone;
          v[vdata + k / 2] = half_pair(lo, hi, uniform(at));
        }
        return true;
      }
      for (uint32_t k = 0; k < comps; ++k) v[vdata + k] = mark(i32(m.extract(rr, k)), uniform(at));
      return true;
    }
    if (format) return fail(std::string(name) + (idxen ? " idxen" : "") + (offen ? " offen" : ""));
    if (!name.starts_with("buffer_store_dword") && !name.starts_with("buffer_load_dword")) return fail(std::string(name));
    // Raw (ByteAddressBuffer: a byte address) or structured (StructuredBuffer: an element and
    // a byte in it): dwords.
    const bool structured = idxen;
    // A heap descriptor's kind is this access's (an index used as two kinds: use_heap).
    const uint32_t kind = is_heap(index) && heap[index - p.used.size()].kind != static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)
                              ? static_cast<uint32_t>(structured ? dxil::ResourceKind::StructuredBuffer : dxil::ResourceKind::RawBuffer)
                              : kind_of(index);
    if (kind == 0) return false;
    if (!structured && kind == static_cast<uint32_t>(dxil::ResourceKind::StructuredBuffer)) {
      // A structured buffer at a byte offset the code made (element_of): its element and the
      // byte in it, as DXC wrote them.
      const uint32_t stride = is_heap(index) ? 0 : p.used[index].stride;
      Value off = kNone;
      if (offen && !vreg(vaddr, off)) return false;
      if (!so_zero) {
        if (off != kNone) return fail(std::string(name) + " on a structured buffer at two register offsets");
        off = so;
      }
      Value element, offset;
      uint32_t in_element = 0;
      bool dynamic = false;
      if (stride == 0 || stride % 4 || !element_of(off, imm, stride, element, offset, in_element, dynamic)) {
        return fail(std::string(name) + " on a structured buffer at an offset not a whole number of elements");
      }
      if (!dynamic && in_element + 4 * comps > stride) return fail(std::string(name) + " on a structured buffer, across elements");
      const Value h = use(index, dxil::ResourceKind::StructuredBuffer);
      if (h == kNone) return false;
      if (store) {
        std::vector<Value> vals(comps);
        for (uint32_t k = 0; k < comps; ++k) {
          if (!vreg(vdata + k, vals[k])) return false;
        }
        m.raw_store(h, element, vals, 4, offset);
        wrote();
        return true;
      }
      const Value rr = m.raw_load(m.i32(), h, element, (1u << comps) - 1u, 4, offset);
      for (uint32_t k = 0; k < comps; ++k) v[vdata + k] = mark(m.extract(rr, k), uniform(element) && uniform(offset));
      return true;
    }
    if (structured && !offen && !store && kind == static_cast<uint32_t>(dxil::ResourceKind::CBuffer)) {
      // A constant buffer's array at a row a lane chooses (`a[i]`): the back end's V# for it has
      // a 16-byte stride (the lab: `s_bitset1` of the stride's bit 20 on a root CBV's), so the
      // element is the row, the offset the place in it (CBufferLoadLegacy).
      Value row;
      if (!vreg(vaddr, row)) return false;
      if (!so_zero) return fail(std::string(name) + " idxen on a constant buffer with an soffset");
      for (uint32_t k = 0; k < comps; ++k) {
        const uint32_t at = imm + 4 * k;
        Value r = row, a, b;
        uint32_t c = 0;
        if (at / 16) r = bin_of(row, dxil::Bin::Add, a, b) && constant(b, c) ? m.add(a, m.u32(c + at / 16)) : m.add(row, m.u32(at / 16));
        const Value h = use(index, dxil::ResourceKind::CBuffer);
        if (h == kNone) return false;
        v[vdata + k] = mark(m.extract(cb_row(h, r), (at % 16) / 4), uniform(row));
      }
      return true;
    }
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

  // A typed load from a ByteAddressBuffer (tbuffer_load_format_*): the Xbox intrinsic
  // XB_TypedLoad(byteOffset, typemask), the format imposed on the bytes. The typemask is the CI
  // convention, data format | numeric format << 4 (dxc-xbox-intrinsics.md); the code holds RDNA's
  // unified format, read back for the ones the game uses (checked through the console compiler).
  // The PC form reads the dwords and converts them as the format does.
  bool mtbuf(const rd::Instruction& x, std::string_view name) {
    const std::string nm(name);
    if (!name.starts_with("tbuffer_load_format_") || name.find("_d16") != std::string_view::npos) return fail(nm + " (MTBUF)");
    const bool idxen = x.field(Field::IDXEN) != 0, offen = x.field(Field::OFFEN) != 0;
    if (idxen) return fail(nm + " idxen (a typed load from a Buffer: not lifted yet)");
    const uint32_t vaddr = x.field(Field::VADDR), vdata = x.field(Field::VDATA), imm = x.field(Field::OFFSET);
    const uint32_t comps = static_cast<uint32_t>(name.size() - std::string_view("tbuffer_load_format_").size());
    struct Fmt {
      uint32_t ufmt, typemask, dwords;
    };
    // 16_16 snorm, 8_8_8_8 unorm, 8_8_8_8 uint, 2_10_10_10 unorm, 16_16_16_16 uint.
    static const Fmt kFmts[] = {{24, 0x15, 1}, {56, 0x0A, 1}, {60, 0x4A, 1}, {50, 0x09, 1}, {69, 0x4C, 2}};
    const uint32_t ufmt = x.field(Field::FORMAT);
    const Fmt* f = nullptr;
    for (const Fmt& k : kFmts) {
      if (k.ufmt == ufmt) f = &k;
    }
    if (!f) return fail(nm + " of format " + std::to_string(ufmt));
    uint32_t index = 0;
    if (!descriptor(x.field(Field::SRSRC) * 4, 4, index)) return false;
    infer(index, dxil::ResourceKind::RawBuffer, false);
    if (!is_heap(index) && kind_of(index) != static_cast<uint32_t>(dxil::ResourceKind::RawBuffer)) return fail(nm + " not on a ByteAddressBuffer");
    Value so;
    if (!source(x.field(Field::SOFFSET), x, so)) return false;
    uint32_t c = 1;
    Value at = kNone;
    if (offen) {
      at = v[vaddr];
      if (at == kNone) return fail("v" + std::to_string(vaddr) + " read before written");
    }
    if (at == kNone) at = m.u32(imm);
    else if (imm) at = m.add(at, m.u32(imm));
    if (!(constant(so, c) && c == 0)) at = m.add(at, so);
    const bool uni = uniform(at);
    const Value h = use(index, dxil::ResourceKind::RawBuffer);
    if (h == kNone) return false;
    if (form == LiftForm::Console) {
      const dxil::Type rr = m.named_struct("dx.types.ResRet.i32", {m.i32(), m.i32(), m.i32(), m.i32(), m.i32()});
      const Value r = xbox_call(kTypedLoad, rr, {h, at, m.u32(f->typemask)}, dxil::Attr::ReadOnly);
      for (uint32_t k = 0; k < comps; ++k) v[vdata + k] = mark(m.extract(r, k), uni);
      return true;
    }
    const Value raw = m.raw_load(m.i32(), h, at, (1u << f->dwords) - 1u, 4);
    const Value d0 = m.extract(raw, 0), d1 = f->dwords > 1 ? m.extract(raw, 1) : kNone;
    for (uint32_t k = 0; k < comps; ++k) {
      Value r = kNone;
      const auto to_float = [&](Value u) { return m.cast(dxil::Cast::UiToFp, u, m.f32()); };
      const auto scaled = [&](Value fl, float by) { return i32(m.bin(dxil::Bin::Mul, fl, m.f32c(1.0f / by), dxil::kFastMath)); };
      switch (f->typemask) {
        case 0x15: {  // snorm16: max(i16 / 32767, -1)
          const Value i16 = bitfield(d0, 16 * k, 16, true);
          const Value fl = m.bin(dxil::Bin::Mul, m.cast(dxil::Cast::SiToFp, i16, m.f32()), m.f32c(1.0f / 32767.0f), dxil::kFastMath);
          r = i32(dx_f32(35, {fl, m.f32c(-1.0f)}));
          break;
        }
        case 0x0A: r = scaled(to_float(bitfield(d0, 8 * k, 8, false)), 255.0f); break;
        case 0x4A: r = bitfield(d0, 8 * k, 8, false); break;
        case 0x09: r = k < 3 ? scaled(to_float(bitfield(d0, 10 * k, 10, false)), 1023.0f) : scaled(to_float(bitfield(d0, 30, 2, false)), 3.0f); break;
        default: r = bitfield(k < 2 ? d0 : d1, 16 * (k % 2), 16, false); break;  // 16_16_16_16 uint
      }
      if (r == kNone) return false;
      v[vdata + k] = mark(r, uni);
    }
    return true;
  }

  // ---- images ----
  // The T# from a table (a used resource of 8 dwords), the S# from immediate words (a static
  // sampler: its words go to the root signature). DXIL as DXC writes HLSL's Load, operator[],
  // SampleLevel, GatherRed..Alpha and stores (docs/notes/decompile.md, Images).
  bool sampler_of(uint32_t first, uint32_t& index) {
    if (first < s.size() && s[first].kind == SKind::Desc) return descriptor(first, 4, index);  // from a table
    uint32_t w[4];
    for (uint32_t k = 0; k < 4; ++k) {
      if (first + k >= s.size() || s[first + k].kind != SKind::Value || !constant(s[first + k].v, w[k])) {
        return fail("an S# not made of immediate words (a sampler from a table or the heap: not lifted yet)");
      }
    }
    // Each S# a static sampler of the used ones, in the order the code first uses them (which
    // gets which does not change the code; the root signature gives each its words).
    size_t n = 0;
    for (; n < samplers.size(); ++n) {
      if (std::equal(w, w + 4, samplers[n].words)) break;
    }
    std::vector<uint32_t> statics;
    for (uint32_t u = 0; u < p.used.size(); ++u) {
      if (p.used[u].kind == 1 && p.used[u].root == 4) statics.push_back(u);
    }
    if (n >= statics.size()) return fail("more S#s than the program's static samplers");
    if (n == samplers.size()) {
      LiftSampler sm;
      sm.reg = p.used[statics[n]].reg;
      sm.known = true;
      std::copy(w, w + 4, sm.words);
      samplers.push_back(sm);
    }
    index = statics[n];
    return true;
  }

  // A compare sample's sampler: SamplerComparisonState (declared so where an earlier attempt
  // learned it; otherwise learned now and the program lifted again), a COMPARISON filter in the
  // root signature.
  bool comparison_sampler(uint32_t si) {
    const LiftResource* r = psv_of(si);
    if (!r) return false;
    const uint32_t k = static_cast<uint32_t>(r - info.resources.data());
    for (LiftSampler& sm : samplers) {
      if (sm.reg == p.used[si].reg) sm.cmp = true;
    }
    if (m.resource(decl[k]).cmp) return true;
    if (hints) {
      (*hints)[{0, kSamplerCmpHint + k}] = 'c';
      retry = true;
    }
    return fail("a comparison sampler (learned; lifted again)");
  }

  // A 32-bit atomic on typed UAV `index`: its elements must be u32 x 1 (kU32Hint).
  bool atomic_u32(uint32_t index, std::string_view name) {
    if (is_heap(index)) return fail(std::string(name) + " of a heap typed resource (its format is the descriptor's)");
    const LiftResource* r = psv_of(index);
    if (!r) return false;
    const uint32_t k = static_cast<uint32_t>(r - info.resources.data());
    if (m.resource(decl[k]).comp_type == 5 && m.resource(decl[k]).comps == 1) return true;
    if (hints) {
      (*hints)[{0, kU32Hint + k}] = 'a';
      retry = true;
    }
    return fail(std::string(name) + " on a typed UAV (u32 elements learned; lifted again)");
  }

  // InterlockedAdd / And / Or / Xor / Min / Max / Exchange / CompareExchange on an RWTexture:
  // atomicBinOp (78) / atomicCompareExchange (79) at the texel's coordinates (as the buffer
  // atomics); GLC returns the value before.
  bool image_atomic(const rd::Instruction& x, std::string_view name) {
    const std::string nm(name);
    const std::string_view op = name.substr(std::string_view("image_atomic_").size());
    static const std::pair<const char*, uint32_t> kOps[] = {{"add", 0}, {"and", 1}, {"or", 2},   {"xor", 3},  {"smin", 4},
                                                             {"smax", 5}, {"umin", 6}, {"umax", 7}, {"swap", 8}, {"cmpswap", 99}};
    const auto it = std::find_if(std::begin(kOps), std::end(kOps), [&](const auto& e) { return op == e.first; });
    if (it == std::end(kOps)) return fail(nm + " (MIMG)");
    if (x.field(Field::TFE) || x.field(Field::LWE) || x.field(Field::R128) || x.field(Field::A16) || x.field(Field::D16)) return fail(nm + " with tfe, lwe, r128, a16 or d16");
    const uint32_t dim = x.field(Field::DIM), dmask = x.field(Field::DMASK), vd = x.field(Field::VDATA);
    if (dim >= 6 || dim == 3) return fail(nm + " of a cube or multisampled texture");
    // dmask 3 (15 for cmpswap): a 64-bit atomic, two registers a value (low first).
    const bool wide = dmask == (it->second == 99 ? 15u : 3u);
    if (dmask != (it->second == 99 ? 3u : 1u) && !wide) return fail(nm + " of dmask " + std::to_string(dmask));
    static const uint32_t kCoords[] = {1, 2, 3, 3, 2, 3};
    static const dxil::ResourceKind kKinds[] = {dxil::ResourceKind::Texture1D, dxil::ResourceKind::Texture2D, dxil::ResourceKind::Texture3D,
                                                dxil::ResourceKind::TextureCube, dxil::ResourceKind::Texture1DArray, dxil::ResourceKind::Texture2DArray};
    const bool nsa = x.has_field(Field::NSA) && x.field(Field::NSA) != 0;
    static const Field kNsa[] = {Field::VADDRA, Field::VADDRB};
    const dxil::Type ti = m.i32();
    Value c[3] = {m.undef(ti), m.undef(ti), m.undef(ti)};
    for (uint32_t j = 0; j < kCoords[dim]; ++j) {
      const uint32_t r = nsa && j > 0 ? x.field(kNsa[j - 1]) : x.field(Field::VADDR) + j;
      c[j] = v[r];
      if (c[j] == kNone) return fail("v" + std::to_string(r) + " read before written");
      if (!image_address(c[j], std::string(name))) return false;
    }
    uint32_t index = 0;
    if (!descriptor(x.field(Field::SRSRC) * 4, 8, index)) return false;
    infer(index, kKinds[dim], true);
    if (wide) {
      if (is_heap(index)) return fail(nm + " (64-bit) of a heap texture");
      const uint32_t k = static_cast<uint32_t>(psv_of(index) - info.resources.data());
      if (m.resource(decl[k]).comp_type != (form == LiftForm::Console ? 5 : 7) || m.resource(decl[k]).comps != (form == LiftForm::Console ? 2 : 1)) {
        if (hints) {
          (*hints)[{0, kU64Hint + k}] = 'q';
          retry = true;
        }
        return fail("a 64-bit texture atomic (u64 elements learned; lifted again)");
      }
    }
    if (!wide && !atomic_u32(index, nm)) return false;
    const Value h = use(index, kKinds[dim]);
    if (h == kNone) return false;
    if (wide) {
      // The value (and the compare) as i64 from two registers.
      const dxil::Type tl = m.i64();
      const auto pair = [&](uint32_t r0, Value& out) {
        if (v[r0] == kNone || v[r0 + 1] == kNone) return false;
        const Value lo = m.cast(dxil::Cast::ZExt, i32(v[r0]), tl), hi = m.cast(dxil::Cast::ZExt, i32(v[r0 + 1]), tl);
        out = m.or_(lo, m.bin(dxil::Bin::Shl, hi, m.u64(32)));
        return true;
      };
      Value val = kNone, cmp = kNone;
      if (!pair(vd, val) || (it->second == 99 && !pair(vd + 2, cmp))) return fail(nm + " of a register read before written");
      Value r = kNone;
      if (form == LiftForm::Console) {
        // XB_AtomicOp64b(uint3 coord, uint64_t value, op | kind << 24) (dxc-xbox-extensions.md,
        // "RWTexture Atomics"; the GDK's dxc: xbox.ImageAtomicOp64b, ResRet.i64): Texture1D, 2D
        // and 3D (DXIL's kind numbers), no compare-exchange.
        if (it->second == 99 || (dim != 0 && dim != 1 && dim != 2)) return fail(nm + " (64-bit) with no Xbox texture atomic");
        for (uint32_t j = kCoords[dim]; j < 3; ++j) c[j] = m.u32(0);
        const dxil::Type rr = m.named_struct("dx.types.ResRet.i64", {tl, tl, tl, tl, ti});
        const Value call = xbox_call(kImageAtomicOp64b, rr, {h, c[0], c[1], c[2], val, m.u32(it->second | static_cast<uint32_t>(kKinds[dim]) << 24)},
                                     dxil::Attr::None);
        r = m.extract(call, 0);
      } else {
        r = it->second == 99
                          ? m.dx_call(79, "atomicCompareExchange", tl, tl, {m.handle_type(), ti, ti, ti, tl, tl}, dxil::Attr::None, {h, c[0], c[1], c[2], cmp, val})
                          : m.dx_call(78, "atomicBinOp", tl, tl, {m.handle_type(), ti, ti, ti, ti, tl}, dxil::Attr::None, {h, m.u32(it->second), c[0], c[1], c[2], val});
      }
      wrote();
      if (x.field(Field::GLC)) {
        v[vd] = mark(m.cast(dxil::Cast::Trunc, r, ti), false);
        v[vd + 1] = mark(m.cast(dxil::Cast::Trunc, m.bin(dxil::Bin::LShr, r, m.u64(32)), ti), false);
      }
      return true;
    }
    const Value val = v[vd], cmp = it->second == 99 ? v[vd + 1] : kNone;
    if (val == kNone || (it->second == 99 && cmp == kNone)) return fail(nm + " of a register read before written");
    const Value r = it->second == 99
                        ? m.dx_call(79, "atomicCompareExchange", ti, ti, {m.handle_type(), ti, ti, ti, ti, ti}, dxil::Attr::None, {h, c[0], c[1], c[2], cmp, val})
                        : m.dx_call(78, "atomicBinOp", ti, ti, {m.handle_type(), ti, ti, ti, ti, ti}, dxil::Attr::None, {h, m.u32(it->second), c[0], c[1], c[2], val});
    wrote();
    if (x.field(Field::GLC)) v[vd] = mark(r, false);
    return true;
  }

  // image_get_resinfo: GetDimensions at a mip level in a register (at mip 0 the back end reads the
  // descriptor instead: dims_field). The hardware's four results are DXIL's Dimensions members in
  // order (width, height, depth or array size, levels); the dmask picks which come back.
  bool resinfo(const rd::Instruction& x, std::string_view name) {
    const std::string nm(name);
    const uint32_t dim = x.field(Field::DIM), dmask = x.field(Field::DMASK), vd = x.field(Field::VDATA), va = x.field(Field::VADDR);
    if (dim >= 6) return fail(nm + " of a multisampled texture");
    if (dmask == 0) return fail(nm + " of dmask 0");
    static const dxil::ResourceKind kKinds[] = {dxil::ResourceKind::Texture1D, dxil::ResourceKind::Texture2D, dxil::ResourceKind::Texture3D,
                                                dxil::ResourceKind::TextureCube, dxil::ResourceKind::Texture1DArray, dxil::ResourceKind::Texture2DArray};
    const Value mip = v[va];
    if (mip == kNone) return fail("v" + std::to_string(va) + " read before written");
    uint32_t index = 0;
    if (!descriptor(x.field(Field::SRSRC) * 4, 8, index)) return false;
    infer(index, kKinds[dim], false);
    const Value h = use(index, kKinds[dim]);
    if (h == kNone) return false;
    const dxil::Type i = m.i32();
    const Value d = m.dx_call(72, "getDimensions", kNone, m.named_struct("dx.types.Dimensions", {i, i, i, i}), {m.handle_type(), i},
                              dxil::Attr::ReadOnly, {h, i32(mip)});
    const bool u = uniform(mip) && !is_heap(index);
    uint32_t r = vd;
    for (uint32_t k = 0; k < 4; ++k) {
      if ((dmask >> k) & 1) v[r++] = mark(m.extract(d, k), u);
    }
    return true;
  }

  // The node test (rt_call): its addresses in order (VADDR, or the NSA list), its T#, four results.
  bool node_test(const rd::Instruction& x, std::string_view name) {
    const bool wide = name == "image_bvh64_intersect_ray";
    if (x.field(Field::A16)) return fail(std::string(name) + " with 16-bit addresses (not lifted yet)");
    const bool nsa = x.has_field(Field::NSA) && x.field(Field::NSA) != 0;
    static const Field kNsa[] = {Field::VADDRA, Field::VADDRB, Field::VADDRC, Field::VADDRD, Field::VADDRE, Field::VADDRF,
                                 Field::VADDRG, Field::VADDRH, Field::VADDRI, Field::VADDRJ, Field::VADDRK, Field::VADDRL};
    std::vector<Value> args;
    for (uint32_t j = 0; j < (wide ? 12u : 11u); ++j) {
      const uint32_t r = nsa && j > 0 ? x.field(kNsa[j - 1]) : x.field(Field::VADDR) + j;
      if (v[r] == kNone) return fail("v" + std::to_string(r) + " read before written");
      args.push_back(i32(v[r]));
    }
    const uint32_t t = x.field(Field::SRSRC) * 4;
    for (uint32_t k = 0; k < 4; ++k) {
      Value w = kNone;
      if (!scalar(t + k, w)) return false;
      args.push_back(i32(w));
    }
    const dxil::Type i = m.i32();
    const Value res = rt_call(wide ? "am.rt.test64" : "am.rt.test32", m.named_struct("am.rt.result", {i, i, i, i}), args);
    for (uint32_t k = 0; k < 4; ++k) v[x.field(Field::VDATA) + k] = mark(m.extract(res, k), false);
    return true;
  }

  bool mimg(const rd::Instruction& x, std::string_view name) {
    const std::string nm(name);
    // (The node test has R128 set, as the ISA asks of it.)
    if (name == "image_bvh_intersect_ray" || name == "image_bvh64_intersect_ray") return node_test(x, name);
    if (x.field(Field::TFE) || x.field(Field::LWE) || x.field(Field::R128)) return fail(nm + " (tfe, lwe or r128)");
    const bool a16 = x.field(Field::A16) != 0;
    const bool d16 = x.field(Field::D16) != 0;
    if (a16 && name != "image_load" && name != "image_load_mip" && name != "image_store" && name != "image_sample" && name != "image_sample_b" &&
        name != "image_sample_d" && name != "image_sample_lz" && name != "image_sample_l" && name != "image_gather4_lz") {
      return fail(nm + " with 16-bit addresses (not lifted yet)");
    }
    if (name.starts_with("image_atomic_")) return image_atomic(x, name);
    if (name == "image_get_resinfo") return resinfo(x, name);
    if (name == "image_bvh_intersect_ray" || name == "image_bvh64_intersect_ray") return node_test(x, name);
    enum class K { Load, LoadMip, Store, Sample, SampleLz, SampleL, GatherLz, GatherL, SampleCLz, SampleB, SampleD, SampleC, GetLod } k;
    if (name == "image_load") k = K::Load;
    else if (name == "image_load_mip") k = K::LoadMip;
    else if (name == "image_store") k = K::Store;
    else if (name == "image_sample" || name == "image_sample_o") k = K::Sample;  // implicit LOD (compute: SM 6.6's quad derivatives)
    else if (name == "image_sample_lz" || name == "image_sample_lz_o") k = K::SampleLz;
    else if (name == "image_sample_l" || name == "image_sample_l_o") k = K::SampleL;
    else if (name == "image_gather4_lz" || name == "image_gather4_lz_o") k = K::GatherLz;
    else if (name == "image_gather4_l" || name == "image_gather4_l_o") k = K::GatherL;  // XB_GatherLevel
    else if (name == "image_sample_c_lz" || name == "image_sample_c_lz_o") k = K::SampleCLz;  // SampleCmpLevelZero: the compare value first
    // Implicit derivatives (pixel programs; compute: SM 6.6's quad derivatives): SampleBias, SampleGrad
    // (its gradients before the coordinates), SampleCmp, CalculateLevelOfDetail(Unclamped).
    else if (name == "image_sample_b" || name == "image_sample_b_o") k = K::SampleB;
    else if (name == "image_sample_d" || name == "image_sample_d_o" || name == "image_sample_d_cl" || name == "image_sample_d_cl_o") k = K::SampleD;
    else if (name == "image_sample_c" || name == "image_sample_c_o") k = K::SampleC;
    else if (name == "image_get_lod") k = K::GetLod;
    else return fail(nm + " (MIMG)");
    // d16: a Texture<half4>'s sample (DXIL's f16 overload), two components to a register.
    if (d16 && k != K::Sample && k != K::SampleLz && k != K::SampleL && k != K::SampleB && k != K::SampleC && k != K::SampleCLz && k != K::SampleD &&
        k != K::Load && k != K::LoadMip) {
      return fail(nm + " with 16-bit data (not lifted yet)");
    }
    const uint32_t dim = x.field(Field::DIM), dmask = x.field(Field::DMASK), vd = x.field(Field::VDATA);
    // dim: 1D, 2D, 3D, cube, 1D array, 2D array, 2D MSAA, 2D MSAA array.
    static const uint32_t kCoords[] = {1, 2, 3, 3, 2, 3, 3, 4};
    static const dxil::ResourceKind kKinds[] = {dxil::ResourceKind::Texture1D,      dxil::ResourceKind::Texture2D,
                                                dxil::ResourceKind::Texture3D,      dxil::ResourceKind::TextureCube,
                                                dxil::ResourceKind::Texture1DArray, dxil::ResourceKind::Texture2DArray,
                                                dxil::ResourceKind::Texture2DMS,    dxil::ResourceKind::Texture2DMSArray};
    if (dim >= 6) return fail(nm + " of a multisampled texture (not lifted yet)");
    if (dim == 3 && (k == K::Load || k == K::LoadMip || k == K::Store)) return fail(nm + " of a cube (not lifted yet)");
    const bool nsa = x.has_field(Field::NSA) && x.field(Field::NSA) != 0;
    static const Field kNsa[] = {Field::VADDRA, Field::VADDRB, Field::VADDRC, Field::VADDRD, Field::VADDRE, Field::VADDRF,
                                 Field::VADDRG, Field::VADDRH, Field::VADDRI, Field::VADDRJ, Field::VADDRK, Field::VADDRL};
    const bool sampled = k == K::Sample || k == K::SampleLz || k == K::SampleL || k == K::GatherLz || k == K::GatherL || k == K::SampleCLz ||
                         k == K::SampleB || k == K::SampleD || k == K::SampleC || k == K::GetLod;
    // The address registers, in GFX10's order: the offsets (_o), the bias (_b), the compare value
    // (_c), a dword each; the gradients (_d); the coordinates and the level. With a16 the gradients
    // and the coordinates are 16 bits, two to a register, each group from a register of its own.
    const bool offs = name.ends_with("_o");
    bool cube_array = false;  // a TextureCubeArray's sample (dim 5, its face and index apart)
    // _cl: SampleGrad's clamp (the least level), the address after the coordinates.
    const bool cl = name.find("_cl") != std::string_view::npos;
    const uint32_t extras = (offs ? 1 : 0) + (k == K::SampleB ? 1 : 0) + (k == K::SampleCLz || k == K::SampleC ? 1 : 0);
    const uint32_t grad_dims = dim == 0 || dim == 4 ? 1 : dim == 2 ? 3 : 2;
    const uint32_t grads = k == K::SampleD ? 2 * grad_dims : 0;
    uint32_t gdims = grad_dims;  // the call's (a cube's: its 3D gradients)
    // Address j's register (from VADDR, or the NSA list) and half (-1: the whole register).
    const auto slot = [&](uint32_t j, uint32_t& dword, int& half) {
      half = -1;
      if (!a16 || (sampled && j < extras)) {
        dword = j;
        return;
      }
      if (!sampled) {
        dword = j / 2, half = static_cast<int>(j % 2);
        return;
      }
      const uint32_t g = j - extras;
      if (g < grads) dword = extras + g / 2, half = static_cast<int>(g % 2);
      else dword = extras + (grads + 1) / 2 + (g - grads) / 2, half = static_cast<int>((g - grads) % 2);
    };
    const auto addr = [&](uint32_t j, Value& out) {
      // a16: two to a register, each 16 bits. The back end packs constants that fit (the lab:
      // Load(int3(0, 0, 0))): the halves of the constant. A sampled address is a min16float's
      // fpext (DXC's: the back end folds it into a16).
      int half_i = -1;
      slot(j, j, half_i);
      const uint32_t half = half_i > 0 ? 1u : 0u;
      uint32_t r = x.field(Field::VADDR) + j;
      if (nsa && j > 0) {
        if (j - 1 >= 12) return fail(nm + " address");
        r = x.field(kNsa[j - 1]);
      }
      out = v[r];
      if (out == kNone) return fail("v" + std::to_string(r) + " read before written");
      if (!image_address(out, nm)) return false;
      if (half_i >= 0 && sampled) {
        out = m.cast(dxil::Cast::FpExt, half_of(out, half != 0), m.f32());
        return true;
      }
      if (half_i >= 0) {
        // (A variable one: its 16-bit half, zero-extended: a uint16_t coordinate's.)
        uint32_t c = 0;
        if (!constant(out, c)) {
          const bool u = uniform(out);
          out = mark(half ? shift(dxil::Bin::LShr, i32(out), m.u32(16)) : m.and_(i32(out), m.u32(0xFFFFu)), u);
          return true;
        }
        out = m.u32(half ? c >> 16 : c & 0xFFFFu);
      }
      return true;
    };
    const uint32_t first = extras + grads;
    // (Loads and stores address texels: unnormalized, as they always are.)
    if (sampled && x.field(Field::UNORM)) return fail(nm + " with unnormalized coordinates");
    uint32_t nc = kCoords[dim];
    std::vector<Value> co(nc);
    for (uint32_t j = 0; j < nc; ++j) {
      if (!addr(first + j, co[j])) return false;
    }
    Value lod = kNone, compare = kNone, bias = kNone;
    if ((k == K::LoadMip || k == K::SampleL || k == K::GatherL) && !addr(first + nc, lod)) return false;
    Value clamp = kNone;
    if (cl && !addr(first + nc, clamp)) return false;
    if ((k == K::SampleCLz || k == K::SampleC) && !addr(extras - 1, compare)) return false;
    if (k == K::SampleB && !addr(offs ? 1 : 0, bias)) return false;
    std::vector<Value> grad(grads);
    for (uint32_t j = 0; j < grads; ++j) {
      if (!addr(extras + j, grad[j])) return false;
    }
    // _o: the texel offsets, 6-bit signed fields at bits 0, 8, 16 of a constant (HLSL's
    // immediate offsets).
    int32_t texel_off[3] = {0, 0, 0};
    if (offs) {
      Value o;
      uint32_t c = 0;
      if (!addr(0, o)) return false;
      if (!constant(o, c)) return fail(nm + " with offsets not constants (not lifted yet)");
      for (uint32_t j = 0; j < 3; ++j) texel_off[j] = static_cast<int32_t>(((c >> (8 * j)) & 63u) << 26) >> 26;
    }
    bool all_uniform = true;
    for (const Value c : co) all_uniform = all_uniform && uniform(c);
    if (lod != kNone) all_uniform = all_uniform && uniform(lod);
    if (clamp != kNone) all_uniform = all_uniform && uniform(clamp);
    if (compare != kNone) all_uniform = all_uniform && uniform(compare);
    if (bias != kNone) all_uniform = all_uniform && uniform(bias);
    for (const Value g : grad) all_uniform = all_uniform && uniform(g);
    // (A16's halves come as floats already.)
    const auto fl = [&](Value a) { return m.type_of(a) == m.f32() ? a : f32(a); };
    if (sampled) {
      for (Value& c : co) c = fl(c);
      for (Value& g : grad) g = fl(g);
      // A float array slice: the back end rounds it (v_rndne_f32); DXC's is the slice itself.
      std::vector<Value> g;
      if ((dim == 4 || dim == 5) && dx_args(co[nc - 1], 26, g) && g.size() == 1) co[nc - 1] = g[0];
      // A cube array (TextureCubeArray: the hardware's 2D array, slice = face + 8 x the array
      // index): the face and the index taken apart (an add of v_cubeid and the index x 8, an
      // FMad of the index, 8 and the face, or the face alone: index 0).
      Value cube_slice = kNone;
      const std::vector<Value> co_2d = co;  // a 2D array's own (the game's own cube math, below)
      if (dim == 5) {
        const Value z = peel(co[2]);
        const auto is_face = [&](Value f) {
          const auto it = cube_of.find(peel(f));
          return it != cube_of.end() && it->second.kind == 0;
        };
        const auto eighth = [&](Value s8) {
          Value a, b;
          uint32_t c = 0;
          if (bin_of(peel(s8), dxil::Bin::Mul, a, b)) {
            if (fconst(b, c) && c == 0x41000000u) return a;
            if (fconst(a, c) && c == 0x41000000u) return b;
          }
          return m.bin(dxil::Bin::Mul, f32(s8), m.f32c(0.125f), dxil::kFastMath);
        };
        Value a, b;
        std::vector<Value> fm;
        uint32_t c = 0;
        if (is_face(z)) {
          cube_slice = m.f32c(0.0f);
          co[2] = z;
        } else if (bin_of(z, dxil::Bin::Add, a, b) && (is_face(a) || is_face(b))) {
          cube_slice = eighth(is_face(b) ? a : b);
          co[2] = is_face(b) ? b : a;
        } else if (dx_args(z, 46, fm) && fm.size() == 3 && is_face(fm[2]) && ((fconst(fm[1], c) && c == 0x41000000u) || (fconst(fm[0], c) && c == 0x41000000u))) {
          cube_slice = fconst(fm[1], c) && c == 0x41000000u ? fm[0] : fm[1];
          co[2] = fm[2];
        }
        if (cube_slice != kNone) {
          uint32_t zc = 0;
          if (fconst(cube_slice, zc) && zc == 0) cube_slice = m.f32c(0.0f);
          // The s, t of the back end's cube form, or a 2D array the program maps faces onto itself
          // (its slice v_cubeid's, its s, t its own: sampled as the 2D array it is).
          const auto face = cube_of.find(peel(co[2]));
          int budget = 16;
          if (face == cube_of.end() || !cube_in(co[0], 1, face->second, budget) || !cube_in(co[1], 2, face->second, budget)) {
            cube_slice = kNone;
            co = co_2d;
          }
        }
      }
      // A cube: the back end's face (v_cubeid) and the face's s, t (v_cubesc, v_cubetc over
      // |v_cubema|, + 1.5) of DXC's direction.
      if (dim == 3 || cube_slice != kNone) {
        const auto face = cube_of.find(peel(co[2]));
        if (face == cube_of.end() || face->second.kind != 0) {
          // A join between the faces and the sample (the back end shared the sample between two
          // paths, each with its own direction: a phi of faces): the jumping path lifts its own
          // copy of the stretch (kDupHint, tail_copy), so each path samples its own direction.
          if (hints) {
            auto t = branch_targets.upper_bound(last_here);
            if (t != branch_targets.begin() && *--t + 64 > last_here && !hints->count({*t, kDupHint})) {
              (*hints)[{*t, kDupHint}] = 'd';
              retry = true;
            }
          }
          return fail(nm + " of a cube whose face is not v_cubeid's");
        }
        const Cube& c = face->second;
        int budget = 16;
        if (!cube_in(co[0], 1, c, budget) || !cube_in(co[1], 2, c, budget)) return fail(nm + " of a cube whose s, t are not v_cubesc's, v_cubetc's");
        // SampleGrad: the back end's face-space gradients of each 3D gradient G (A = |ma(P)| / 2:
        // dS = (A sc(G) - sc(P) ma(G) / 2) / (2 A^2), dT the same of tc; the lab, cube-grad):
        // G back from its v_cubesc (dS) and v_cubetc (dT), the same direction in both.
        if (k == K::SampleD) {
          if (a16) return fail(nm + " of a cube with 16-bit gradients");
          std::vector<Value> g3;
          for (uint32_t d = 0; d < 2; ++d) {
            Cube gs{}, gt{};
            int b1 = 24, b2 = 24;
            if (!cube_dir(grad[2 * d], 1, c, gs, b1) || !cube_dir(grad[2 * d + 1], 2, c, gt, b2) || !same(gs.x, gt.x) || !same(gs.y, gt.y) ||
                !same(gs.z, gt.z)) {
              return fail(nm + " of a cube whose gradients are not v_cubesc's, v_cubetc's of one direction");
            }
            g3.insert(g3.end(), {gs.x, gs.y, gs.z});
          }
          grad = g3;
          gdims = 3;
        }
        co = {c.x, c.y, c.z};
        if (cube_slice != kNone) {
          co.push_back(fl(cube_slice));
          nc = 4;
        }
      }
      if (cube_slice != kNone) cube_array = true;
    }
    uint32_t index = 0;
    if (!descriptor(x.field(Field::SRSRC) * 4, 8, index)) return false;
    const dxil::ResourceKind want = cube_array ? dxil::ResourceKind::TextureCubeArray : kKinds[dim];
    infer(index, want, k == K::Store);
    const bool uav = cls_of(index) == 3;
    const dxil::Type ti = m.i32(), f32t = m.f32();
    const Value ui = m.undef(ti), uf = m.undef(f32t);
    const auto coord = [&](uint32_t j, bool fl) { return j < nc ? co[j] : fl ? uf : ui; };
    const dxil::Type rr = m.named_struct("dx.types.ResRet.f32", {f32t, f32t, f32t, f32t, ti});
    Value result = kNone;
    if (k == K::Store) {
      if (dmask != 15) return fail(nm + " of dmask " + std::to_string(dmask));
      std::vector<Value> vals(4);
      for (uint32_t j = 0; j < 4; ++j) {
        vals[j] = v[vd + j];
        if (vals[j] == kNone) return fail("v" + std::to_string(vd + j) + " read before written");
        vals[j] = f32(vals[j]);
      }
      const Value h = use(index, want);
      if (h == kNone) return false;
      m.dx_call(67, "textureStore", f32t, m.void_type(), {m.handle_type(), ti, ti, ti, f32t, f32t, f32t, f32t, m.i8()},
                dxil::Attr::None, {h, coord(0, false), coord(1, false), coord(2, false), vals[0], vals[1], vals[2], vals[3], m.u8(15)});
      wrote();
      return true;
    }
    const Value h = use(index, want);
    if (h == kNone) return false;
    if (k == K::Load || k == K::LoadMip) {
      const Value mip = k == K::LoadMip ? lod : uav ? ui : m.u32(0);
      // d16: a Texture<half4>'s load (textureLoad.f16), two components to a register.
      const dxil::Type over = d16 ? m.f16() : f32t;
      const dxil::Type ret = d16 ? m.named_struct("dx.types.ResRet.f16", {over, over, over, over, ti}) : rr;
      result = m.dx_call(66, "textureLoad", over, ret, {m.handle_type(), ti, ti, ti, ti, ti, ti, ti}, dxil::Attr::ReadOnly,
                         {h, mip, coord(0, false), coord(1, false), coord(2, false), ui, ui, ui});
    } else {
      uint32_t si = 0;
      if (!sampler_of(x.field(Field::SSAMP) * 4, si)) return false;
      if ((k == K::SampleCLz || k == K::SampleC) && !comparison_sampler(si)) return false;
      const Value sh = use(si, dxil::ResourceKind::Sampler);
      if (sh == kNone) return false;
      // Offsets: 0 for the texture's dimensions, undef past them.
      const uint32_t dims = dim == 3 || cube_array ? 0 : dim == 0 || dim == 4 ? 1 : dim == 2 ? 3 : 2;
      const auto off = [&](uint32_t j) { return j < dims ? m.u32(static_cast<uint32_t>(texel_off[j])) : ui; };
      if (k == K::GatherLz) {
        if (dmask != 1 && dmask != 2 && dmask != 4 && dmask != 8) return fail(nm + " of dmask " + std::to_string(dmask));
        const uint32_t channel = dmask == 1 ? 0 : dmask == 2 ? 1 : dmask == 4 ? 2 : 3;
        result = m.dx_call(73, "textureGather", f32t, rr, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti},
                           dxil::Attr::ReadOnly, {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), m.u32(channel)});
        for (uint32_t j = 0; j < 4; ++j) v[vd + j] = mark(i32(m.extract(result, j)), all_uniform);
        return true;
      }
      if (k == K::GatherL) {
        if (dmask != 1 && dmask != 2 && dmask != 4 && dmask != 8) return fail(nm + " of dmask " + std::to_string(dmask));
        const uint32_t channel = dmask == 1 ? 0 : dmask == 2 ? 1 : dmask == 4 ? 2 : 3;
        if (dim != 1 && dim != 3 && dim != 5) return fail(nm + " of dim " + std::to_string(dim));
        if (form == LiftForm::Console) {
          // DXC's offsets: the call's (two), undef without them.
          const Value o0 = offs ? off(0) : ui, o1 = offs ? off(1) : ui;
          result = xbox_call(kGatherLevel[channel], rr, {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), o0, o1, ui, f32(lod)},
                             dxil::Attr::ReadOnly);
        } else {
          // The PC form (D3D has no gather at a level): the four texels of the footprint at the
          // mip the level selects (nearest, as a gather's), each read by sampleLevel at its centre
          // through the same sampler (its addressing, its border), in the gather's order.
          if (dim == 3 || cube_array) return fail(nm + " of a cube (the PC form is not lifted yet)");
          const Value mipf = dx_f32(26, {dx_f32(35, {f32(lod), m.f32c(0.0f)})});  // Round_ne(max(level, 0))
          const Value mip = m.cast(dxil::Cast::FpToUi, mipf, ti);
          const Value d = m.dx_call(72, "getDimensions", kNone, m.named_struct("dx.types.Dimensions", {ti, ti, ti, ti}), {m.handle_type(), ti},
                                    dxil::Attr::ReadOnly, {h, mip});
          Value lo[2], hi[2];
          for (uint32_t j = 0; j < 2; ++j) {
            const Value size = m.cast(dxil::Cast::UiToFp, m.extract(d, j), f32t);
            Value t = dx_f32(27, {m.sub(m.mul(co[j], size), m.f32c(0.5f))});  // Round_ni: the first texel
            if (texel_off[j]) t = m.add(t, m.f32c(static_cast<float>(texel_off[j])));
            lo[j] = m.bin(dxil::Bin::SDiv, m.add(t, m.f32c(0.5f)), size);
            hi[j] = m.bin(dxil::Bin::SDiv, m.add(t, m.f32c(1.5f)), size);
          }
          const Value slice = dim == 5 ? co[2] : uf;
          const auto texel = [&](Value cx, Value cy) {
            const Value r = m.dx_call(62, "sampleLevel", f32t, rr, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t},
                                      dxil::Attr::ReadOnly, {h, sh, cx, cy, slice, uf, m.u32(0), m.u32(0), ui, mipf});
            return m.extract(r, channel);
          };
          const Value t4[4] = {texel(lo[0], hi[1]), texel(hi[0], hi[1]), texel(hi[0], lo[1]), texel(lo[0], lo[1])};
          for (uint32_t j = 0; j < 4; ++j) v[vd + j] = mark(i32(t4[j]), all_uniform);
          return true;
        }
        for (uint32_t j = 0; j < 4; ++j) v[vd + j] = mark(i32(m.extract(result, j)), all_uniform);
        return true;
      }
      // d16: the f16 overload (ResRet.f16), as for every sample below.
      const dxil::Type over16 = d16 ? m.f16() : f32t;
      const dxil::Type ret16 = d16 ? m.named_struct("dx.types.ResRet.f16", {over16, over16, over16, over16, ti}) : rr;
      if (k == K::SampleCLz) {
        result = m.dx_call(65, "sampleCmpLevelZero", over16, ret16,
                           {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t}, dxil::Attr::ReadOnly,
                           {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), fl(compare)});
      }
      if (k == K::Sample && !d16) {
        result = m.dx_call(60, "sample", f32t, rr, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t},
                           dxil::Attr::ReadOnly, {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), uf});
      }
      if (k == K::SampleB) {
        result = m.dx_call(61, "sampleBias", over16, ret16, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t, f32t},
                           dxil::Attr::ReadOnly,
                           {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), fl(bias), uf});
      }
      if (k == K::SampleC) {
        result = m.dx_call(64, "sampleCmp", over16, ret16, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t, f32t},
                           dxil::Attr::ReadOnly,
                           {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), fl(compare), uf});
      }
      if (k == K::SampleD) {
        // ddx's components, then ddy's; undef past the texture's dimensions.
        const auto g = [&](uint32_t axis, uint32_t c) { return c < gdims ? grad[axis * gdims + c] : uf; };
        result = m.dx_call(63, "sampleGrad", over16, ret16,
                           {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t, f32t, f32t, f32t, f32t, f32t, f32t},
                           dxil::Attr::ReadOnly,
                           {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), g(0, 0), g(0, 1), g(0, 2),
                            g(1, 0), g(1, 1), g(1, 2), clamp != kNone ? fl(clamp) : uf});
      }
      if (k == K::GetLod) {
        // x: the level clamped to the texture's (CalculateLevelOfDetail), y: unclamped.
        if (dmask & ~3u) return fail(nm + " of dmask " + std::to_string(dmask));
        // An array's: the coordinates without the slice (CalculateLevelOfDetail takes none).
        const uint32_t lod_dims = dim == 4 ? 1 : dim == 5 ? 2 : kCoords[dim];
        uint32_t n = 0;
        for (uint32_t j = 0; j < 2; ++j) {
          if (!(dmask >> j & 1)) continue;
          const Value lv = m.dx_call(81, "calculateLOD", f32t, f32t, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, m.i1()}, dxil::Attr::ReadOnly,
                                     {h, sh, coord(0, true), lod_dims > 1 ? coord(1, true) : uf, lod_dims > 2 ? coord(2, true) : uf, m.boolean(j == 0)});
          v[vd + n++] = mark(i32(lv), all_uniform);
        }
        return true;
      }
      const Value l = k == K::SampleLz ? m.f32c(0.0f) : lod != kNone ? fl(lod) : kNone;
      const dxil::Type over = d16 ? m.f16() : f32t;
      const dxil::Type ret = d16 ? m.named_struct("dx.types.ResRet.f16", {over, over, over, over, ti}) : rr;
      if (k == K::Sample && d16) {
        result = m.dx_call(60, "sample", over, ret, {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t},
                           dxil::Attr::ReadOnly, {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), uf});
      }
      if (k == K::SampleLz || k == K::SampleL) result = m.dx_call(62, "sampleLevel", over, ret,
                         {m.handle_type(), m.handle_type(), f32t, f32t, f32t, f32t, ti, ti, ti, f32t}, dxil::Attr::ReadOnly,
                         {h, sh, coord(0, true), coord(1, true), coord(2, true), coord(3, true), off(0), off(1), off(2), l});
    }
    if (d16) {
      // The halves dmask selects, two to a register (the first low).
      std::vector<Value> hs;
      for (uint32_t j = 0; j < 4; ++j) {
        if (dmask >> j & 1) hs.push_back(m.extract(result, j));
      }
      for (size_t j = 0; j < hs.size(); j += 2) v[vd + j / 2] = half_pair(hs[j], j + 1 < hs.size() ? hs[j + 1] : kNone, all_uniform);
      return true;
    }
    // The result registers hold the components dmask selects, in order.
    uint32_t n = 0;
    for (uint32_t j = 0; j < 4; ++j) {
      if (dmask >> j & 1) v[vd + n++] = mark(i32(m.extract(result, j)), all_uniform);
    }
    return true;
  }

  // A branch forward (backwards: a loop, not lifted yet). `next`: the offset after it.
  bool last_resort = false;  // the last resort's layout (lift(): every other one failed)
  size_t gone_to = SIZE_MAX;  // where the last s_branch that ended the path went (until a target)
  void go_to(size_t target) {
    targets[target].in.push_back({m.current(), capture()});
    m.br(block_at(target));
    reachable = false;
    gone_to = target;
  }
  // A far branch at `at` (the back end's long-branch expansion, past an s_cbranch's 16-bit
  // reach: `s_getpc_b64 sX`, `s_add_u32 sX, sX, lit`, `s_addc_u32 sX+1, sX+1, 0`, `s_setpc_b64
  // sX`): where it goes and where the code after it starts.
  bool far_jump(size_t at, size_t& target, size_t& end) const {
    rd::Instruction a, b, c, d;
    size_t q = at;
    if (rd::decode(code, q, a) != rd::DecodeStatus::Ok || !a.info || std::string_view(a.info->name) != "s_getpc_b64") return false;
    q += a.dwords;
    const uint32_t r = a.field(Field::SDST);
    // (Backward: `s_sub_u32`, `s_subb_u32`.)
    if (rd::decode(code, q, b) != rd::DecodeStatus::Ok || !b.info || b.field(Field::SDST) != r || b.field(Field::SSRC0) != r || b.field(Field::SSRC1) != kLiteral) return false;
    const bool back = std::string_view(b.info->name) == "s_sub_u32";
    if (!back && std::string_view(b.info->name) != "s_add_u32") return false;
    q += b.dwords;
    if (rd::decode(code, q, c) != rd::DecodeStatus::Ok || !c.info || std::string_view(c.info->name) != (back ? "s_subb_u32" : "s_addc_u32") ||
        c.field(Field::SDST) != r + 1 || c.field(Field::SSRC0) != r + 1 || c.field(Field::SSRC1) != 128) {
      return false;
    }
    q += c.dwords;
    if (rd::decode(code, q, d) != rd::DecodeStatus::Ok || !d.info || std::string_view(d.info->name) != "s_setpc_b64" || d.field(Field::SSRC0) != r) return false;
    const int64_t t = static_cast<int64_t>(at + a.dwords) * 4 + (back ? -static_cast<int64_t>(b.literal()) : static_cast<int64_t>(static_cast<int32_t>(b.literal())));
    if (t < 0 || t % 4 != 0 || static_cast<size_t>(t / 4) >= code.size()) return false;
    target = static_cast<size_t>(t / 4);
    end = q + d.dwords;
    return true;
  }
  // A conditional branch at `at` right over a far branch: the opposite branch to the far one's target.
  bool over_far(const rd::Instruction& x, size_t at, size_t& target, size_t& end, std::string& opposite) const {
    static const std::pair<std::string_view, std::string_view> opp[] = {{"s_cbranch_execnz", "s_cbranch_execz"}, {"s_cbranch_execz", "s_cbranch_execnz"},
                                                                         {"s_cbranch_scc0", "s_cbranch_scc1"},    {"s_cbranch_scc1", "s_cbranch_scc0"},
                                                                         {"s_cbranch_vccz", "s_cbranch_vccnz"},   {"s_cbranch_vccnz", "s_cbranch_vccz"}};
    const std::string_view name = x.info->name;
    const size_t next = at + x.dwords;
    for (const auto& [a, b] : opp) {
      if (a != name) continue;
      const int64_t l = static_cast<int64_t>(next) + static_cast<int16_t>(x.field(Field::SIMM16));
      if (!far_jump(next, target, end) || static_cast<int64_t>(end) != l) return false;
      opposite = b;
      return true;
    }
    return false;
  }
  bool branch(const rd::Instruction& x, std::string_view name, size_t next, size_t far_target = SIZE_MAX) {
    const int64_t to = far_target != SIZE_MAX ? static_cast<int64_t>(far_target) : static_cast<int64_t>(next) + static_cast<int16_t>(x.field(Field::SIMM16));
    const size_t target = static_cast<size_t>(to);
    if (const DivTag* t = reads_tag(x)) return fail(std::string("a division's ") + div_name(t->step) + " used by " + std::string(name));
    pos = next;  // a block made here starts after the branch
    // Back to the program's end (an s_endpgm several paths share): the path ends (s_branch: the
    // regions it is in end with it, as at s_endpgm), or the threads EXEC leaves out end
    // (s_cbranch_execz: they wait out the rest of the wave's code and end with it).
    if (to < static_cast<int64_t>(next) && is_end(target)) {
      if (name == "s_branch") {
        while (!open.empty()) {
          if (!join_open_region()) return false;
        }
        m.br(end_block());
        reachable = false;
        return true;
      }
      if (name == "s_cbranch_execz") {
        if (exec_true()) return true;
        Region r = split();
        close_branch(r, end_block());
        return true;
      }
      // A uniform condition (no region open: every thread running takes the same way).
      Value c = kNone;
      if ((name == "s_cbranch_scc0" || name == "s_cbranch_scc1") && scc != kNone) {
        c = name == "s_cbranch_scc1" ? scc : b_not(scc);
      } else if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
        Value bit;
        if (!mask(kVcc, bit)) return false;
        if (uniform(bit)) c = name == "s_cbranch_vccnz" ? bit : b_not(bit);
      }
      if (c == kNone || !open.empty()) return fail(std::string(name) + " back to the program's end");
      bool k = false;
      if (known(c, k)) {
        if (k) {
          m.br(end_block());
          reachable = false;
        }
        return true;
      }
      const dxil::Block on = new_block(m.current());
      m.cond_br(c, end_block(), on);
      m.at(on);
      return true;
    }
    if (to < static_cast<int64_t>(next)) {
      // A loop's latch: back to its header while the condition holds.
      Value c = kNone;
      const auto tail = tails.find(target);
      // A divergent loop (the back end's form): sN holds the loop's lanes, those leaving dropped
      // (`s_andn2 sN, sN, exec`); the wave goes back while any is left, and the back-edge tail
      // starts `s_and exec, sA, sN`, so a lane whose bit is clear stays out. A thread goes back
      // while its own bit is set.
      // The other form (LLVM's SI_LOOP on a break mask): `s_or sB, sC, sB` gathers the lanes
      // leaving (sB is 0 on the way in), `s_andn2 exec, exec, sB` drops them, `s_cbranch_execnz`
      // goes back while any is left, and `s_or exec, exec, sB` after the loop gives them back. A
      // thread goes back while its EXEC bit is set; on the way out it runs again (EXEC true).
      const bool on_scc = name == "s_cbranch_scc1" && scc == kNone && scc_any != kNone && tail != tails.end() && loop_mask_tail(tail->first, scc_any);
      const bool on_exec = name == "s_cbranch_execnz" && s[kExecLo].kind == SKind::Mask && !exec_true();
      if (on_scc || on_exec) {
        // An if opened inside the loop and still open at the latch (`if (c) { ...; break; }` at
        // the loop's end: its threads dropped themselves from the loop's mask): it joins here.
        // (A region open around the whole loop stays open: inside it EXEC is true.)
        bool around = false;
        if (const auto lit = loops.find(on_scc ? tail->second : target); lit != loops.end() && lit->second.header != kNone) {
          while (!open.empty() && dominates(lit->second.header, open.back().from)) {
            if (!join_open_region()) return false;
          }
          // (Regions left open began before the loop: around it, as the loop's lanes are the
          // region's, in either form.)
          around = true;
        }
        if (!open.empty() && !around) return fail("a divergent loop's latch inside a region");
        const uint32_t lanes = on_scc ? scc_any : kExecLo;
        if (s[lanes].kind != SKind::Mask) return fail("a divergent loop's latch on a mask the join lost");
        c = s[lanes].v;
        bool k = false;
        if (known(c, k)) return fail("a divergent loop's latch on a known lane mask");
        // The way out: the masks as they are where the thread's bit is clear.
        const State keep = capture();
        assume_all(c, false);
        if (on_exec) set_mask(kExecLo, m.boolean(true));
        const State leaving = capture();
        restore(keep);
        assume_all(c, true);
        if (on_scc) loop_lanes_kept(tail->first, tail->second, next, scc_any);
        if (on_exec && tail == tails.end()) return loop_back(target, c, next, &leaving);
        const dxil::Block here_block = m.current();
        targets[next].in.push_back({here_block, leaving});
        const dxil::Block out = block_at(next);
        const dxil::Block back = new_block(here_block);
        m.set_layout(back, next - 1);
        m.cond_br(c, back, out);
        m.at(back);
        if (!lift_tail(tail->first, tail->second, next)) return false;
        pos = next;
        return loop_back(tail->second, kNone, next);
      }
      if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1") {
        if (scc == kNone) return fail(std::string(name) + " backwards on an SCC the lifter does not know");
        c = name == "s_cbranch_scc1" ? scc : b_not(scc);
      } else if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
        Value bit;
        if (!mask(kVcc, bit)) return false;
        if (!uniform(bit)) bit = over_mask_lanes(s[kVcc].blk, bit, 113, [&] { return any_true(bit); });
        c = name == "s_cbranch_vccnz" ? bit : b_not(bit);
      } else if (name == "s_cbranch_execz" && tail != tails.end() && tail_gives_exec_back(tail->first)) {
        // An if in the loop whose skipped threads go straight back (`if (c) { ... }` at the
        // loop's end): to the tail, whose first instruction gives EXEC back (the if's end). The
        // region stays open; the latch after it lifts the tail, which joins it.
        if (!exec_true()) open.push_back(split());
        return true;
      } else if (name != "s_branch") {
        return fail(std::string(name) + " backwards (a loop on EXEC: not lifted yet)");
      }
      if (tail == tails.end()) return loop_back(target, c, next);
      // The tail laid out above the header: on the way back (its block between the latch and the
      // way out, where DXC has the loop's latch).
      if (c != kNone) {
        const dxil::Block here_block = m.current();
        targets[next].in.push_back({here_block, capture()});
        const dxil::Block out = block_at(next);
        const dxil::Block back = new_block(here_block);
        m.set_layout(back, next - 1);
        m.cond_br(c, back, out);
        m.at(back);
      }
      if (!lift_tail(tail->first, tail->second, next)) return false;
      pos = next;
      return loop_back(tail->second, kNone, next);
    }
    // EXEC empty (set_exec): the jump is always taken.
    if (bool k = true; name == "s_cbranch_execz" && s[kExecLo].kind == SKind::Mask && known(s[kExecLo].v, k) && !k) {
      go_to(target);
      return true;
    }
    if (name == "s_branch") {
      if (hint(target, kDupHint)) {
        size_t end = 0;
        if (!tail_copy(target, end)) return false;
        go_to(end);
        return true;
      }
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
    // A break from a divergent loop: the breaking lanes dropped from the loop's mask
    // (`s_andn2 sN, sN, exec`), the wave out once none is left (scc0). A thread leaves while its
    // own bit is clear; the others go on.
    if (name == "s_cbranch_scc0" && scc == kNone && scc_any != kNone) {
      const Value c = s[scc_any].v;
      bool k = false;
      if (known(c, k)) {
        if (k) return true;
        go_to(target);
        // Inside an if (`if (c) { ...; break; }`): every thread in it left, so what follows is
        // the threads it skipped (`s_and exec, saved, sN` widens EXEC back): the if ends here.
        if (!open.empty() && !join_open_region()) return false;
        return true;
      }
      const State keep = capture();
      assume_all(c, false);
      const dxil::Block here_block = m.current();
      targets[target].in.push_back({here_block, capture()});
      restore(keep);
      assume_all(c, true);
      const dxil::Block on = new_block(here_block);
      m.cond_br(c, on, block_at(target));
      m.at(on);
      return true;
    }
    // The IR's branch, from how the console compiler makes code of `br cond, T, F` (lab5,
    // docs/notes/decompile.md "Branch polarity and layout"): ISel jumps to the side that does not
    // follow in the IR (the compare inverted where the true side follows; on a kept bool,
    // `s_andn2 vcc, exec, m` for !m, `s_and` for m); block placement then puts the likelier side
    // first (a tie: the true side; `x == 0` and `x < 0` are unlikely) and, where that swaps the
    // IR's order, turns the branch round (scc1 <-> scc0, vccnz <-> vccz) with the compare as it was.
    // So scc0 and vccz came from an IR with the jump's side first.
    Value c = kNone;       // the jump's condition
    Value cond = kNone;    // the IR's branch condition (kNone: !c, the way on its true side)
    bool to_true = false;  // the jump goes to cond's true side
    bool turned = false;   // placement turned the branch round
    if (name == "s_cbranch_scc0" || name == "s_cbranch_scc1") {
      if (scc == kNone) return fail("dword " + std::to_string(next - 1) + ": " + std::string(name) + " on an SCC the lifter does not know");
      c = name == "s_cbranch_scc1" ? scc : b_not(scc);
      turned = name == "s_cbranch_scc0";
      // scc0 `s_cmp_lg x, 0`: DXC's `br (x == 0), X, on` (the bool a lane mask may share: e68e4cd9).
      // Other scc0: `br P, on, X` (P the s_cmp's, X first in the IR: c4, c14 of lab5).
      if (turned) {
        cond = eq_zero(c) ? c : scc;
        to_true = cond == c;
      }
    } else if (name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") {
      // Whether any lane's VCC bit is set: the lane's own bit where it is the same in every lane.
      Value bit;
      if (!mask(kVcc, bit)) return false;
      const bool nz = name == "s_cbranch_vccnz";
      if (uniform(bit) && bit == vcc_of.result && vcc_of.block == m.current()) {
        // A branch on a kept bool m: `br m, X, on` for and + vccnz and andn2 + vccz, else
        // `br m, on, X` (lab4: E and N).
        c = nz ? bit : b_not(bit);
        cond = vcc_of.kept;
        to_true = vcc_of.negated != nz;
        turned = !nz;
        // and + vccnz on an if / else where placement had no likelier side (a tie puts the true
        // side first): the way on was the true side, the IR's `br (xor m, true), on, X` (one
        // compare for both, ISel's s_and for the not; 0f619b23, 230374f2). A compare inverted
        // instead is a second compare (`x & 2^n != 0` made a bit test).
        if (nz && !vcc_of.negated && !weighted(cond) && else_join(next, target)) {
          cond = mark(m.xor_(cond, m.boolean(true)), uniform(cond));
          to_true = false;
        }
      } else {
        // Not known the same in every lane: whether any running lane's is set (WaveActiveAnyTrue,
        // 113; where the back end knew it uniform, the lane's own bit is the same).
        if (!uniform(bit)) bit = over_mask_lanes(s[kVcc].blk, bit, 113, [&] { return any_true(bit); });
        c = nz ? bit : b_not(bit);
      }
    } else {
      return fail(std::string(name));
    }
    bool k;
    if (known(c, k)) {
      if (k) go_to(target);
      return true;
    }
    // The way on is the branch's true side (DXC's `if`: the console compiler lays the true side
    // out first, the branch jumping past it), but where the IR's condition says otherwise.
    const dxil::Block here = m.current();
    targets[target].in.push_back({here, capture()});
    const dxil::Block on = new_block(here);
    if (cond == kNone) m.cond_br(b_not(c), on, block_at(target));
    else if (to_true) m.cond_br(cond, block_at(target), on);
    else m.cond_br(cond, on, block_at(target));
    // Turned round on an if / else: the jump's side before the way on in the IR.
    if (turned) {
      if (const size_t j = else_join(next, target)) {
        m.set_layout(on, next);
        swapped_ifs.push_back({next, target, j});
      }
    }
    m.at(on);
    return true;
  }
  // A condition LLVM's branch probabilities weigh (BranchProbabilityInfo's zero and float
  // heuristics): a compare with 0 (eq / ne / slt / sgt), x < 1, with -1 (eq / ne / sgt), but not of
  // `x & 2^n`; an fcmp oeq / ueq / one / une / ord / uno. Others are a tie (the true side first).
  bool weighted(Value b) const {
    const dxil::ValueInfo& vi = m.value(b);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    if (in.op != dxil::Op::Cmp || in.ops.size() < 2) return false;
    const auto pr = static_cast<dxil::Pred>(in.code);
    switch (pr) {
      case dxil::Pred::FOeq: case dxil::Pred::FUeq: case dxil::Pred::FOne: case dxil::Pred::FUne:
      case dxil::Pred::FOrd: case dxil::Pred::FUno:
        return true;
      default:
        break;
    }
    uint32_t k;
    if (!constant(in.ops[1], k)) return false;
    Value a, mask;
    uint32_t mk;
    if (bin_of(in.ops[0], dxil::Bin::And, a, mask) && constant(mask, mk) && mk != 0 && (mk & (mk - 1)) == 0) return false;
    if (k == 0) return pr == dxil::Pred::IEq || pr == dxil::Pred::INe || pr == dxil::Pred::ISlt || pr == dxil::Pred::ISgt;
    if (k == 1) return pr == dxil::Pred::ISlt;
    if (k == 0xffffffffu) return pr == dxil::Pred::IEq || pr == dxil::Pred::INe || pr == dxil::Pred::ISgt;
    return false;
  }
  // `icmp eq x, 0`.
  bool eq_zero(Value b) const {
    const dxil::ValueInfo& vi = m.value(b);
    if (vi.kind != dxil::ValueKind::Inst) return false;
    const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
    uint32_t z = 1;
    return in.op == dxil::Op::Cmp && static_cast<dxil::Pred>(in.code) == dxil::Pred::IEq && in.ops.size() >= 2 &&
           (constant(in.ops[1], z) || constant(in.ops[0], z)) && z == 0;
  }

  // The back end's tail merge into a region: a uniform jump to the straight stretch [at, end) that
  // another path runs inside a region it opened, up to the EXEC restore that ends it (`end`). The
  // jumping path runs the stretch under its own EXEC: lifted here, its own copy.
  bool tail_copy(size_t at, size_t& end) {
    std::vector<std::pair<size_t, rd::Instruction>> body;
    for (size_t q = at;;) {
      rd::Instruction y;
      if (q >= code.size() || rd::decode(code, q, y) != rd::DecodeStatus::Ok || !y.info) return fail("undecodable at dword " + std::to_string(q));
      const std::string_view n = y.info->name;
      const bool exec_write = ((y.encoding == rd::Encoding::Sop1 || y.encoding == rd::Encoding::Sop2) &&
                               (y.field(Field::SDST) == kExecLo || y.field(Field::SDST) == kExecHi)) ||
                              n.starts_with("v_cmpx") || n.find("saveexec") != std::string_view::npos || n.find("wrexec") != std::string_view::npos;
      if (exec_write) {
        if (n != "s_mov_b32" && n != "s_mov_b64") return fail("a branch into a region (dword " + std::to_string(at) + ") whose stretch ends on " + std::string(n));
        end = q;
        break;
      }
      // (Or on a jump: the stretch's own way on, taken from where the copy ends.)
      if (n == "s_branch" && q != at) {
        end = q;
        break;
      }
      if ((y.info->flags & rd::kBranch) || n == "s_endpgm" || (q != at && targets.count(q))) {
        return fail("a branch into a region (dword " + std::to_string(at) + ") whose stretch is not straight");
      }
      body.push_back({q, y});
      q += y.dwords;
    }
    for (const auto& [q, y] : body) {
      const std::string_view n = y.info->name;
      if (n == "v_nop" || n == "s_inst_prefetch" || n == "s_nop" || n.starts_with("s_waitcnt") || n == "s_clause") continue;
      if (!step(y, n, q)) return false;
    }
    return true;
  }

  static bool writes_exec(const rd::Instruction& y, std::string_view n) {
    return ((y.encoding == rd::Encoding::Sop1 || y.encoding == rd::Encoding::Sop2) &&
            (y.field(Field::SDST) == kExecLo || y.field(Field::SDST) == kExecHi)) ||
           n.starts_with("v_cmpx") || n.find("saveexec") != std::string_view::npos || n.find("wrexec") != std::string_view::npos;
  }
  // A mesh program's output request: the back end runs SetMeshOutputCounts in one lane
  // (`v_cmpx_eq_u32 exec, 0, v0`), the counts in M0 (vertices in bits 0-11, primitives from bit
  // 12; 1 and 1 where they are 0 or past the maxima) for `s_sendmsg MSG_GS_ALLOC_REQ`, then where
  // the counts were bad a culled primitive and an empty position (061322fe). Lifted for every
  // lane (DXIL's SetMeshOutputCounts is the group's, in uniform flow): the narrowing whose stretch,
  // up to the next EXEC write, holds the request (`at`: the dword past the narrowing).
  bool in_alloc = false;
  Value mesh_flat = kNone;  // SV_GroupIndex
  bool mesh_alloc_at(size_t at) const {
    for (size_t q = at; q < code.size();) {
      rd::Instruction y;
      if (rd::decode(code, q, y) != rd::DecodeStatus::Ok || !y.info) return false;
      const std::string_view n = y.info->name;
      if (n == "s_sendmsg" && (y.field(Field::SIMM16) & 0xF) == 9) return true;
      if (n == "s_endpgm" || writes_exec(y, n)) return false;
      q += y.dwords;
    }
    return false;
  }
  // GS_ALLOC_REQ: SetMeshOutputCounts(M0's vertices, M0's primitives); M0 as the back end makes
  // it, `prims << 12 | verts`, read back to the two.
  bool mesh_counts() {
    if (p.stage != HwStage::Ms) return fail("s_sendmsg MSG_GS_ALLOC_REQ outside a mesh program");
    if (!exec_true() || !open.empty()) return fail("SetMeshOutputCounts under a narrowed EXEC");
    if (mesh_counted) return fail("a second SetMeshOutputCounts");
    const S& r = s[124];  // M0
    if (r.kind != SKind::Value || r.v == kNone) return fail("SetMeshOutputCounts of an unknown M0");
    Value hi, lo, pr, twelve;
    uint32_t k = 0;
    Value verts, prims;
    if (bin_of(r.v, dxil::Bin::Or, hi, lo) && bin_of(hi, dxil::Bin::Shl, pr, twelve) && constant(twelve, k) && k == 12) {
      verts = lo;
      prims = pr;
    } else if (bin_of(r.v, dxil::Bin::Or, lo, hi) && bin_of(hi, dxil::Bin::Shl, pr, twelve) && constant(twelve, k) && k == 12) {
      verts = lo;
      prims = pr;
    } else {
      verts = m.and_(r.v, m.u32(0xFFF));
      prims = m.lshr(r.v, m.u32(12));
    }
    // The back end's own check (1 and 1 where a count is 0 or past the maxima, and the culled
    // primitive below): DXC's SetMeshOutputCounts has the counts as the source gave them, and the
    // console compiler puts the check back (000c62f8: kept, it ran twice, the second time through
    // LDS). The flag is false from here: what reads it (the exports' `counts good` mask) folds.
    // AMD's PC compiler puts back only the zero case, so the PC form has the check on the counts
    // themselves instead (Module::mesh_count_guard; kept as the console has it, its masks keep the
    // output stores out of the ifs that compute them: 2 KiB more LDS a group, 619 of 619 programs).
    {
      const auto sel = [&](Value x, Value& c, Value& t, Value& f) {
        const dxil::ValueInfo& vi = m.value(x);
        if (vi.kind != dxil::ValueKind::Inst) return false;
        const dxil::Inst& in = m.inst(static_cast<uint32_t>(vi.bits));
        if (in.op != dxil::Op::Select || in.ops.size() != 3) return false;
        c = in.ops[0], t = in.ops[1], f = in.ops[2];
        return true;
      };
      Value c1, t1, f1, c2, t2, f2;
      uint32_t k1 = 0, k2 = 0;
      if (sel(verts, c1, t1, f1) && sel(prims, c2, t2, f2) && c1 == c2 && constant(t1, k1) && constant(t2, k2) && k1 == 1 && k2 == 1) {
        verts = f1;
        prims = f2;
        // The flag's forms: c, and back through `icmp eq (and (select r, 1, 0), 1), 1`.
        std::vector<Value> bad{c1};
        std::vector<Value> bad_words;
        const dxil::ValueInfo& ci = m.value(c1);
        if (ci.kind == dxil::ValueKind::Inst) {
          const dxil::Inst& cmp = m.inst(static_cast<uint32_t>(ci.bits));
          uint32_t one = 0;
          if (cmp.op == dxil::Op::Cmp && cmp.ops.size() == 2 && constant(cmp.ops[1], one) && one == 1) {
            Value w = cmp.ops[0], a, b, cr, tr, fr;
            uint32_t kk = 0, kt = 0, kf = 1;
            bad_words.push_back(w);
            if (bin_of(w, dxil::Bin::And, a, b) && constant(b, kk) && kk == 1) bad_words.push_back(w = a);
            if (sel(w, cr, tr, fr) && constant(tr, kt) && constant(fr, kf) && kt == 1 && kf == 0) bad.push_back(cr);
          }
        }
        // Its negation, the exports' `counts good` mask (`s_xor_b64 good, bad, -1` before the
        // request; 0024f914): `icmp ne w, 1` of a flag word, or `xor bad, true`.
        const auto is_good = [&](Value x) {
          if (x == kNone) return false;
          const dxil::ValueInfo& xi = m.value(x);
          if (xi.kind != dxil::ValueKind::Inst) return false;
          const dxil::Inst& in = m.inst(static_cast<uint32_t>(xi.bits));
          if (in.ops.size() != 2) return false;
          uint32_t k = 0;
          if (in.op == dxil::Op::Cmp && in.code == static_cast<uint8_t>(dxil::Pred::INe) && constant(in.ops[1], k) && k == 1)
            return std::find(bad_words.begin(), bad_words.end(), in.ops[0]) != bad_words.end();
          if (in.op == dxil::Op::Bin && in.code == static_cast<uint8_t>(dxil::Bin::Xor)) {
            const bool a = std::find(bad.begin(), bad.end(), in.ops[0]) != bad.end();
            const bool b = std::find(bad.begin(), bad.end(), in.ops[1]) != bad.end();
            return (a && in.ops[1] == m.boolean(true)) || (b && in.ops[0] == m.boolean(true));
          }
          return false;
        };
        for (S& reg : s) {
          if (reg.kind == SKind::Value && std::find(bad_words.begin(), bad_words.end(), reg.v) != bad_words.end()) reg.v = m.u32(0);
          if ((reg.kind == SKind::Mask || reg.kind == SKind::MaskHi) && std::find(bad.begin(), bad.end(), reg.v) != bad.end()) reg.v = m.boolean(false);
          else if ((reg.kind == SKind::Mask || reg.kind == SKind::MaskHi) && is_good(reg.v)) reg.v = m.boolean(true);
        }
        mesh_checked = true;
        if (form == LiftForm::Pc) m.set_mesh_count_guard(p.ms_max_vertices, p.ms_max_primitives, mesh_max_v, mesh_max_p);
      }
    }
    if (mesh_capped) {
      verts = dx_i32(40, "binary", {verts, m.u32(mesh_max_v)});  // UMin
      prims = dx_i32(40, "binary", {prims, m.u32(mesh_max_p)});
    }
    m.dx_call(168, "setMeshOutputCounts", kNone, m.void_type(), {m.i32(), m.i32()}, dxil::Attr::None, {verts, prims});
    mesh_counted = true;
    wrote();
    return true;
  }
  bool mesh_counted = false;
  bool mesh_checked = false;  // the back end's count check was taken off (the culled primitives go too)
  uint32_t mesh_max_v = 0, mesh_max_p = 0;  // the maxima declared
  bool mesh_capped = false;                 // below the record's (the 32 KiB cap)
  // The lane's index in the console's wave: the group's flat index modulo the wave.
  Value mesh_lane() { return mark(m.and_(mesh_flat, m.u32(wave64 ? 63 : 31)), false); }

  // An instruction that is not a branch, an end or timing: the walk's body (also a loop's
  // back-edge tail's, lifted at its latch).
  bool step(const rd::Instruction& x, std::string_view name, size_t here) {
    // Vector work under a narrowed EXEC: the paths split (a region, until EXEC is widened).
    const bool vector = x.encoding == rd::Encoding::Vop1 || x.encoding == rd::Encoding::Vop2 || x.encoding == rd::Encoding::Vop3 ||
                        x.encoding == rd::Encoding::Vopc || x.encoding == rd::Encoding::Mubuf || x.encoding == rd::Encoding::Mtbuf ||
                        x.encoding == rd::Encoding::Mimg || x.encoding == rd::Encoding::Vop3p || x.encoding == rd::Encoding::Ds ||
                        x.encoding == rd::Encoding::FlatGlobal;
    // (Lane moves are scalar work: they ignore EXEC.)
    const bool lanes = name == "v_writelane_b32" || name == "v_readlane_b32";
    if (p.stage == HwStage::Ms) {
      // A mesh program's output request (mesh_alloc_at) runs for every lane; its exports are
      // vector work (a lane writes its own vertex and primitive).
      if (name.starts_with("v_cmpx") && mesh_alloc_at(here + x.dwords)) {
        in_alloc = true;
        return true;
      }
      if (in_alloc && writes_exec(x, name)) in_alloc = false;
      if (x.encoding == rd::Encoding::Exp && !in_alloc && !exec_true()) open.push_back(split());
    }
    if (vector && !lanes && !name.starts_with("v_cmpx") && !exec_true()) open.push_back(split());
    scc_any = kNone;
    bool ok = false, handled = false;
    const std::array<Value, 256> before = v;
    const std::array<S, 128> s_before = s;
    if (!division(x, name, handled)) {
      error = "dword " + std::to_string(here) + ": " + error;
      return false;
    }
    if (handled) ok = true;
    else if (const int c = choice_of(x); c >= 0) ok = split_access(x, name, static_cast<uint32_t>(c));
    else if (sampler_chosen(x)) ok = split_sampler(x, name);
    else ok = dispatch(x, name);
    if (!ok) {
      error = "dword " + std::to_string(here) + ": " + error;
      return false;
    }
    return after_step(x, name, here, before, s_before);
  }
  // The descriptor registers an access reads: a choice among them (Choice), or -1.
  // A sampler whose S# words the path chose (`if (c) s0 = 0x92; else s0 = 0`: two static samplers,
  // one sample the back end made of the two): its words that are phis of constants at one join.
  struct ConstPhi { uint32_t merge; std::vector<uint32_t> values; };
  std::unordered_map<Value, ConstPhi> const_phis;
  uint32_t merges = 0;
  bool sampler_chosen(const rd::Instruction& x) const {
    if (x.encoding != rd::Encoding::Mimg) return false;
    const std::string_view n = x.info->name;
    if (!n.starts_with("image_sample") && !n.starts_with("image_gather")) return false;
    const uint32_t first = x.field(Field::SSAMP) * 4;
    uint32_t merge = 0;
    size_t paths = 0;
    bool any = false;
    for (uint32_t k = 0; k < 4; ++k) {
      if (first + k >= s.size() || s[first + k].kind != SKind::Value) return false;
      uint32_t c = 0;
      if (constant(s[first + k].v, c)) continue;
      const auto it = const_phis.find(s[first + k].v);
      if (it == const_phis.end() || (any && (it->second.merge != merge || it->second.values.size() != paths))) return false;
      merge = it->second.merge, paths = it->second.values.size(), any = true;
    }
    return any;
  }
  // The access once per S# the paths give (DXC's: a sample in each side, each its own static
  // sampler), chosen by the words' values, joined after.
  bool split_sampler(const rd::Instruction& x, std::string_view name) {
    const uint32_t first = x.field(Field::SSAMP) * 4;
    const State st = capture();
    std::vector<std::vector<uint32_t>> combos;
    size_t paths = 0;
    for (uint32_t k = 0; k < 4; ++k) {
      if (const auto it = const_phis.find(s[first + k].v); it != const_phis.end()) paths = it->second.values.size();
    }
    for (size_t e = 0; e < paths; ++e) {
      std::vector<uint32_t> w(4);
      for (uint32_t k = 0; k < 4; ++k) {
        const auto it = const_phis.find(s[first + k].v);
        if (it != const_phis.end()) w[k] = it->second.values[e];
        else constant(s[first + k].v, w[k]);
      }
      if (std::find(combos.begin(), combos.end(), w) == combos.end()) combos.push_back(w);
    }
    const dxil::Block here = m.current();
    std::vector<Edge> edges;
    dxil::Block at = here;
    for (size_t c = 0; c < combos.size(); ++c) {
      m.at(at);
      const dxil::Block side = new_block(at);
      if (c + 1 < combos.size()) {
        Value cond = kNone;
        for (uint32_t k = 0; k < 4; ++k) {
          if (!const_phis.count(st.s[first + k].v)) continue;
          const Value eq = m.cmp(dxil::Pred::IEq, st.s[first + k].v, m.u32(combos[c][k]));
          cond = cond == kNone ? eq : m.and_(cond, eq);
        }
        const dxil::Block rest = new_block(at);
        m.cond_br(mark(cond, true), side, rest);
        at = rest;
      } else {
        m.br(side);
      }
      m.at(side);
      restore(st);
      for (uint32_t k = 0; k < 4; ++k) s[first + k] = {SKind::Value, mark(m.u32(combos[c][k]), true)};
      if (!dispatch(x, name)) return false;
      edges.push_back({m.current(), capture()});
    }
    const dxil::Block join = new_block(here);
    for (Edge& e : edges) {
      m.at(e.from);
      m.br(join);
      for (uint32_t k = 0; k < 4; ++k) e.st.s[first + k] = st.s[first + k];
    }
    m.at(join);
    return merge(edges);
  }
  int choice_of(const rd::Instruction& x) const {
    std::vector<uint32_t> regs;
    if (x.encoding == rd::Encoding::Mimg) {
      regs = {x.field(Field::SRSRC) * 4};
      const std::string_view n = x.info->name;
      if (n.starts_with("image_sample") || n.starts_with("image_gather")) regs.push_back(x.field(Field::SSAMP) * 4);
    } else if (x.encoding == rd::Encoding::Mubuf || x.encoding == rd::Encoding::Mtbuf) {
      regs = {x.field(Field::SRSRC) * 4};
    } else if (x.encoding == rd::Encoding::Smem && std::string_view(x.info->name).starts_with("s_buffer_load")) {
      regs = {x.field(Field::SBASE) * 2};
    }
    for (const uint32_t r : regs) {
      if (r < s.size() && s[r].kind == SKind::Choice) return static_cast<int>(s[r].a);
    }
    return -1;
  }
  // An access through a chosen descriptor: one per path (DXC's: the access in each side of the
  // if), the path's descriptor in it, joined after (its results' phis). The console compiler's
  // jump threading takes the branch on the path's number back into the paths.
  bool split_access(const rd::Instruction& x, std::string_view name, uint32_t id) {
    const DescChoice ch = choices[id];
    const State st = capture();
    const dxil::Block here = m.current();
    std::vector<Edge> edges;
    const size_t n = ch.index.size();
    dxil::Block at = here;
    for (size_t k = 0; k < n; ++k) {
      m.at(at);
      const dxil::Block side = new_block(at);
      if (k + 1 < n) {
        const dxil::Block rest = new_block(at);
        m.cond_br(m.cmp(dxil::Pred::IEq, ch.sel, m.u32(static_cast<uint32_t>(k))), side, rest);
        at = rest;
      } else {
        m.br(side);
      }
      m.at(side);
      restore(st);
      // Every descriptor chosen at the same join (the same path number) takes this path's.
      for (S& w : s) {
        if (w.kind == SKind::Choice && choices[w.a].sel == ch.sel && choices[w.a].index.size() == n) w = {SKind::Desc, kNone, choices[w.a].index[k], w.b};
      }
      if (!dispatch(x, name)) return false;
      edges.push_back({m.current(), capture()});
    }
    const dxil::Block join = new_block(here);
    for (Edge& e : edges) {
      m.at(e.from);
      m.br(join);
      // The descriptors stay chosen after the join (each side's register held its own).
      for (size_t r = 0; r < s.size(); ++r) {
        if (st.s[r].kind == SKind::Choice && e.st.s[r].kind == SKind::Desc && e.st.s[r].b == st.s[r].b) e.st.s[r] = st.s[r];
      }
    }
    m.at(join);
    return merge(edges);
  }
  bool dispatch(const rd::Instruction& x, std::string_view name) {
    bool ok = false;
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
      case rd::Encoding::Mtbuf: ok = mtbuf(x, name); break;
      case rd::Encoding::Mimg: ok = mimg(x, name); break;
      case rd::Encoding::Vop3p: ok = vop3p(x, name); break;
      case rd::Encoding::Ds: ok = ds(x, name); break;
      case rd::Encoding::FlatGlobal: ok = global(x, name); break;
      case rd::Encoding::Vintrp: {
        // A 16-bit attribute's dword (nointerpolation): its two halves in the register.
        Value lo = kNone, hi = kNone;
        bool is16 = false;
        if (name == "v_interp_mov_f32") {
          if (!ps.mov_halves(x, lo, hi, is16, error)) {
            ok = false;
            break;
          }
        }
        if (is16) {
          v[x.field(Field::VDST)] = half_pair(lo, hi, false);
          ok = true;
          break;
        }
        ok = ps.interp(x, name, v, error);
        break;
      }
      case rd::Encoding::Exp: ok = p.stage == HwStage::Ps ? (exec_true() ? ps.exp(x, v, error) : fail("exp under a narrowed EXEC")) : export_(x); break;
      default: ok = fail(std::string(name) + " (" + rd::encoding_name(x.encoding) + ")"); break;
    }
    return ok;
  }
  bool after_step(const rd::Instruction& x, std::string_view name, size_t here, const std::array<Value, 256>& before,
                  const std::array<S, 128>& s_before) {
    if (!desc_words.empty() && !read_back_dims(s_before, before)) return fail("dword " + std::to_string(here) + ": " + error);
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
      // `s_mov d, s` of what s held at a region's split: the wave copies it whatever EXEC is, so
      // the skipped threads have it too (a saved mask, 0e25c0c0's siblings).
      const bool move = name == (wave64 ? "s_mov_b64" : "s_mov_b32") && x.field(Field::SDST) < s.size() && x.field(Field::SSRC0) < s.size();
      // `s_andn2 d, d, exec`: the threads EXEC has drop out of d (a loop's break, the lanes
      // leaving its mask); a region's skipped threads, EXEC clear, keep their bit. Not a write for
      // them (5c6210ac: an if's skipped threads go on in the loop, its counter advanced for them
      // too; taken as written, the if stayed open and they looped on the same element forever).
      const bool drops = name == (wave64 ? "s_andn2_b64" : "s_andn2_b32") && x.encoding == rd::Encoding::Sop2 &&
                         x.field(Field::SDST) < s.size() && x.field(Field::SSRC0) == x.field(Field::SDST) && x.field(Field::SSRC1) == kExecLo;
      for (Region& r : open) {
        if (r.made_at == here) continue;
        if (drops) {
          const uint32_t d = x.field(Field::SDST);
          for (size_t k = 0; k < s.size(); ++k) {
            if (k != d && !(wave64 && k == d + 1)) r.dirty[k] = r.dirty[k] || wrote[k];
          }
          continue;
        }
        if (move) {
          const uint32_t d = x.field(Field::SDST), f = x.field(Field::SSRC0);
          const S& h = r.skip.s[f];
          const bool same = !r.dirty[f] && h.kind == s[d].kind && h.v == s[d].v && h.a == s[d].a && h.b == s[d].b &&
                            (!wave64 || (d + 1 < s.size() && f + 1 < s.size() && !r.dirty[f + 1] && r.skip.s[f + 1].kind == s[d + 1].kind &&
                                         r.skip.s[f + 1].v == s[d + 1].v));
          if (same) {
            r.skip.s[d] = s[d];
            if (wave64) r.skip.s[d + 1] = s[d + 1];
            for (size_t k = 0; k < s.size(); ++k) {
              if (k != d && !(wave64 && k == d + 1)) r.dirty[k] = r.dirty[k] || wrote[k];
            }
            continue;
          }
        }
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
    return true;
  }

  // A loop's back-edge tail the back end laid out above the loop's header ([from, to)): lifted
  // on the way back, after the latch.
  // A wave reduction (HLSL WaveActiveBitOr / And / Xor, WaveActiveSum / Min / Max), as the back
  // end writes it: whole-wave mode (`s_or_saveexec sS, -1`), the lanes left out given the op's
  // identity (`v_cndmask vT, identity, vX, mask`), butterflies of the op (DPP8, row_mirror,
  // v_permlanex16; wave64 adds lane 32's half) and `v_readlane sR, vT, 0`, then `s_mov exec, sS`.
  // One DXIL wave op of vX; the registers the section wrote are dead after it. `i`: the dword
  // after the section.
  bool wave_reduce(size_t at, size_t& i) {
    struct Op { const char* name; bool bit; uint8_t op, sop; bool fl; uint32_t identity; };
    static const Op ops[] = {
        {"v_or_b32", true, 1, 0, false, 0},           {"v_and_b32", true, 0, 0, false, 0xFFFFFFFFu},
        {"v_xor_b32", true, 2, 0, false, 0},          {"v_add_nc_u32", false, 0, 1, false, 0},
        {"v_add_f32", false, 0, 0, true, 0},          {"v_min_f32", false, 2, 0, true, 0x7f800000u},
        {"v_max_f32", false, 3, 0, true, 0xff800000u}, {"v_min_u32", false, 2, 1, false, 0xFFFFFFFFu},
        {"v_max_u32", false, 3, 1, false, 0},         {"v_min_i32", false, 2, 0, false, 0x7FFFFFFFu},
        {"v_max_i32", false, 3, 0, false, 0x80000000u},
        // 64-bit (two registers, low first; the identity's high half below): uint64_t's sum
        // (v_add_co_u32 + v_add_co_ci_u32), double's sum, minimum, maximum.
        {"v_add_co_u32", false, 0, 1, false, 0},       {"v_add_f64", false, 0, 0, true, 0},
        {"v_min_f64", false, 2, 0, true, 0},          {"v_max_f64", false, 3, 0, true, 0},
        // half's (the value in a register's low half).
        {"v_add_f16", false, 0, 0, true, 0},          {"v_min_f16", false, 2, 0, true, 0x7c00u},
        {"v_max_f16", false, 3, 0, true, 0xfc00u},
    };
    const auto wide_op = [](const Op* o) { return o && (std::string_view(o->name) == "v_add_co_u32" || std::string_view(o->name).ends_with("_f64")); };
    const auto wide_ident_hi = [](const Op* o) -> uint32_t {
      const std::string_view n = o->name;
      return n == "v_min_f64" ? 0x7ff00000u : n == "v_max_f64" ? 0xfff00000u : 0u;
    };
    rd::Instruction first;
    rd::decode(code, at, first);
    const uint32_t saved = first.field(Field::SDST);
    std::map<uint32_t, uint32_t> consts;  // VGPRs given a constant in the section
    std::vector<uint32_t> vdst, sdst;
    uint32_t mask_reg = saved, ident = 0, value = kNone, result = kNone, and_other = kNone;
    uint32_t ident_hi = 0, value_hi = kNone, result_hi = kNone, acc = kNone, acc_hi = kNone;
    std::vector<std::pair<uint32_t, uint32_t>> copies;  // `s_mov_b32 sD, sR` of a result, in the section
    bool have_ident = false;
    const Op* op = nullptr;
    size_t k = at + first.dwords;
    for (;;) {
      if (k >= code.size()) return fail("a whole-wave section with no end");
      if (k != at && targets.count(k)) return fail("a branch into a whole-wave section");
      rd::Instruction x;
      if (rd::decode(code, k, x) != rd::DecodeStatus::Ok || !x.info) return fail("undecodable at dword " + std::to_string(k));
      const std::string_view name = x.info->name;
      k += x.dwords;
      if (name == "v_nop" || name == "s_nop" || name.starts_with("s_waitcnt")) continue;
      // (The float mode for the section's double arithmetic: DXIL's is the program's.)
      if (name == "s_setreg_imm32_b32" && (x.field(Field::SIMM16) & 63) == 1) continue;
      if ((name == "s_mov_b32" || name == "s_mov_b64") && x.field(Field::SDST) == kExecLo) {
        if (x.field(Field::SSRC0) != saved) return fail("a whole-wave section ending on another EXEC");
        break;
      }
      // (Copies of the lanes' partial results; the last of each register's is the result's.)
      if (name == "s_mov_b32" && x.field(Field::SDST) < kVcc && x.field(Field::SSRC0) < kVcc) {
        copies.push_back({x.field(Field::SDST), x.field(Field::SSRC0)});
        continue;
      }
      if (name == "s_and_b32" || name == "s_and_b64") {
        const uint32_t a = x.field(Field::SSRC0), b = x.field(Field::SSRC1);
        if (a != saved && b != saved) return fail("a whole-wave section's s_and not of the saved EXEC");
        and_other = a == saved ? b : a;
        mask_reg = x.field(Field::SDST);
        sdst.push_back(mask_reg);
        continue;
      }
      if (name == "v_mov_b32" && x.form == rd::Form::Plain) {
        Value c;
        uint32_t kc = 0;
        if (!source(x.field(Field::SRC0), x, c) || !constant(c, kc)) return fail("a whole-wave section's v_mov_b32 not of a constant");
        consts[x.field(Field::VDST)] = kc;
        vdst.push_back(x.field(Field::VDST));
        continue;
      }
      if (name == "v_cndmask_b32") {
        // (A second one of the same mask: a 64-bit value's high half.)
        const bool hi = value != kNone && value_hi == kNone && op == nullptr;
        if (x.encoding != rd::Encoding::Vop3 || (value != kNone && !hi) || x.field(Field::SRC2) != mask_reg || x.field(Field::SRC1) < 256) {
          return fail("a whole-wave section's v_cndmask_b32 not of the lanes running");
        }
        const uint32_t s0 = x.field(Field::SRC0);
        uint32_t id = 0;
        if (s0 >= 256) {
          const auto it = consts.find(s0 - 256);
          if (it == consts.end()) return fail("a wave reduction's identity not a constant");
          id = it->second;
        } else {
          Value c;
          if (!source(s0, x, c) || !constant(c, id)) return fail("a wave reduction's identity not a constant");
        }
        have_ident = true;
        (hi ? ident_hi : ident) = id;
        (hi ? value_hi : value) = x.field(Field::SRC1) - 256;
        (hi ? acc_hi : acc) = x.field(Field::VDST);
        vdst.push_back(x.field(Field::VDST));
        continue;
      }
      if (name == "v_readlane_b32") {
        uint32_t lane = 0;
        Value c;
        if (!source(x.field(Field::SRC1), x, c) || !constant(c, lane)) return fail("a wave reduction's v_readlane_b32 of a variable lane");
        if (value_hi != kNone && x.field(Field::SRC0) == 256 + acc_hi) {
          if (lane == 0) result_hi = x.field(Field::VDST);
        } else {
          result = lane == 0 ? x.field(Field::VDST) : kNone;
        }
        sdst.push_back(x.field(Field::VDST));
        continue;
      }
      if (name == "v_permlanex16_b32" || (name == "v_mov_b32" && x.form != rd::Form::Plain && value_hi != kNone)) {
        vdst.push_back(x.field(Field::VDST));  // (a 64-bit reduction's butterflies move each half: DPP v_mov)
        continue;
      }
      const std::string_view base = name == "v_add_co_ci_u32" ? std::string_view("v_add_co_u32") : name;
      const auto it = std::find_if(std::begin(ops), std::end(ops), [&](const Op& o) { return base == o.name; });
      if (it == std::end(ops) || (op && op != it)) return fail(std::string(name) + " in a whole-wave section");
      op = it;
      vdst.push_back(x.field(Field::VDST));
      if (std::string_view(it->name).ends_with("_f64")) vdst.push_back(x.field(Field::VDST) + 1);
    }
    if (!op || value == kNone || result == kNone || !have_ident) return fail("a whole-wave section not a wave reduction");
    if (wide_op(op) != (value_hi != kNone) || (value_hi != kNone && result_hi == kNone)) return fail("a 64-bit wave reduction's halves");
    if (ident != op->identity || (value_hi != kNone && ident_hi != wide_ident_hi(op))) {
      return fail(std::string(op->name) + " reduction with identity " + std::to_string(ident));
    }
    // Per thread: the reduction over the threads running (a region split first, as for vector
    // work under a narrowed EXEC); a mask narrower than them is not one of HLSL's.
    if (!exec_true()) open.push_back(split());
    if (and_other != kNone) {
      Value b;
      bool kb = false;
      if (!mask(and_other, b)) return false;
      if (!known(b, kb) || !kb) return fail("a wave reduction over part of the threads running");
    }
    Value xv = v[value];
    if (xv == kNone) return fail("v" + std::to_string(value) + " read before written");
    Value r;
    if (value_hi != kNone) {
      // The pair as one 64-bit value, reduced, and its halves back.
      if (v[value_hi] == kNone) return fail("v" + std::to_string(value_hi) + " read before written");
      if (result >= kVcc || result_hi >= kVcc) return fail("a wave reduction into s" + std::to_string(result));
      const dxil::Type tl = m.i64();
      const Value lo = m.cast(dxil::Cast::ZExt, i32(xv), tl), hi = m.cast(dxil::Cast::ZExt, i32(v[value_hi]), tl);
      Value w = m.or_(lo, m.bin(dxil::Bin::Shl, hi, m.u64(32)));
      if (op->fl) {
        w = m.bitcast(w, m.f64());
        w = m.dx_call(119, "waveActiveOp", m.f64(), m.f64(), {m.f64(), m.i8(), m.i8()}, dxil::Attr::None, {w, m.u8(op->op), m.u8(op->sop)});
        w = m.bitcast(w, tl);
      } else {
        w = m.dx_call(119, "waveActiveOp", tl, tl, {tl, m.i8(), m.i8()}, dxil::Attr::None, {w, m.u8(op->op), m.u8(op->sop)});
      }
      for (const uint32_t d : vdst) v[d] = kNone;
      for (const uint32_t d : sdst) {
        if (d < s.size()) s[d] = {SKind::Unknown};
      }
      s[result] = {SKind::Value, mark(m.cast(dxil::Cast::Trunc, w, m.i32()), true)};
      s[result_hi] = {SKind::Value, mark(m.cast(dxil::Cast::Trunc, m.bin(dxil::Bin::LShr, w, m.u64(32)), m.i32()), true)};
      for (const auto& [d, f] : copies) s[d] = s[f];
      set_mask(saved, m.boolean(true));
      scc = kNone;
      i = k;
      return true;
    }
    if (std::string_view(op->name).ends_with("_f16")) {
      const Value h = half_of(xv, false);
      const Value hr = m.dx_call(119, "waveActiveOp", m.f16(), m.f16(), {m.f16(), m.i8(), m.i8()}, dxil::Attr::None, {h, m.u8(op->op), m.u8(op->sop)});
      r = half_reg(hr, false);
    } else if (op->bit) {
      r = m.dx_call(120, "waveActiveBit", m.i32(), m.i32(), {m.i32(), m.i8()}, dxil::Attr::None, {xv, m.u8(op->op)});
    } else {
      const dxil::Type t = op->fl ? m.f32() : m.i32();
      if (op->fl) xv = f32(xv);
      r = m.dx_call(119, "waveActiveOp", t, t, {t, m.i8(), m.i8()}, dxil::Attr::None, {xv, m.u8(op->op), m.u8(op->sop)});
      if (op->fl) r = i32(r);
    }
    for (const uint32_t d : vdst) v[d] = kNone;
    for (const uint32_t d : sdst) {
      if (d < s.size()) s[d] = {SKind::Unknown};
    }
    if (result >= kVcc) return fail("a wave reduction into s" + std::to_string(result));
    s[result] = {SKind::Value, mark(r, true)};
    if (std::string_view(op->name) == "v_add_nc_u32") wave_sums[s[result].v] = xv;
    for (const auto& [d, f] : copies) s[d] = s[f];
    set_mask(saved, m.boolean(true));
    scc = kNone;
    i = k;
    return true;
  }

  // A wave prefix sum (HLSL WavePrefixSum of an integer), as the back end writes it: whole-wave
  // mode, the lanes left out given 0 (`v_cndmask vT, 0, vX, sS`), a copy (`v_mov vU, vT`), the
  // inclusive scan in each row (DPP row_shr 1, 2, 4, 8), the rows' carries (v_permlanex16 under
  // EXEC 0xffff0000; wave64: lane 31's total added to the high half), then `v_sub vU, vU, vT`
  // (exclusive) and `s_mov exec, sS`. `matched`: the section is one (else the caller tries a
  // reduction); `i`: the dword after it.
  bool wave_scan(size_t at, size_t& i, bool& matched) {
    matched = false;
    rd::Instruction first;
    rd::decode(code, at, first);
    const uint32_t saved = first.field(Field::SDST);
    size_t k = at + first.dwords;
    const auto next = [&](rd::Instruction& x) {
      for (;;) {
        if (k >= code.size() || rd::decode(code, k, x) != rd::DecodeStatus::Ok || !x.info) return false;
        k += x.dwords;
        const std::string_view n = x.info->name;
        if (n != "v_nop" && n != "s_nop" && !n.starts_with("s_waitcnt")) return true;
      }
    };
    rd::Instruction x;
    // (Or the lanes of a mask M given their value, the others 0: `s_and sA, sM, sS` first; the
    // prefix sum of `cond ? x : 0`, 0fd5a201's.)
    uint32_t sel = saved, only = kNone;
    {
      const size_t k0 = k;
      rd::Instruction y;
      if (next(y) && std::string_view(y.info->name) == (wave64 ? "s_and_b64" : "s_and_b32") && y.field(Field::SDST) < kVcc) {
        const uint32_t a0 = y.field(Field::SSRC0), a1 = y.field(Field::SSRC1);
        const uint32_t other = a0 == saved ? a1 : a1 == saved ? a0 : kNone;
        if (other != kNone && is_mask(other)) {
          sel = y.field(Field::SDST);
          only = other;
        } else {
          k = k0;
        }
      } else {
        k = k0;
      }
    }
    if (!next(x) || std::string_view(x.info->name) != "v_cndmask_b32" || x.encoding != rd::Encoding::Vop3 || x.field(Field::SRC2) != sel ||
        x.field(Field::SRC0) != 128 || x.field(Field::SRC1) < 256) {
      return true;
    }
    const uint32_t value = x.field(Field::SRC1) - 256, t = x.field(Field::VDST);
    if (!next(x) || std::string_view(x.info->name) != "v_mov_b32" || x.form != rd::Form::Plain || x.field(Field::SRC0) != 256 + t) return true;
    const uint32_t u = x.field(Field::VDST);
    for (const uint32_t sh : {1u, 2u, 4u, 8u}) {
      if (!next(x) || std::string_view(x.info->name) != "v_add_nc_u32" || x.form != rd::Form::Dpp16 || x.field(Field::DPP_CTRL) != 0x110 + sh ||
          x.field(Field::VDST) != u || x.field(Field::VSRC0) != u || x.field(Field::VSRC1) != u) {
        return true;
      }
    }
    matched = true;
    const auto exec_set = [&](uint32_t reg, uint32_t want) {
      Value c;
      uint32_t kc = 0;
      return next(x) && std::string_view(x.info->name) == "s_mov_b32" && x.field(Field::SDST) == reg && source(x.field(Field::SSRC0), x, c) && constant(c, kc) &&
             kc == want;
    };
    const auto bad = [&]() { return fail("a whole-wave section not a wave prefix sum"); };
    if (!exec_set(kExecLo, 0xFFFF0000u) || (wave64 && !exec_set(kExecHi, 0xFFFF0000u))) return bad();
    if (!next(x) || std::string_view(x.info->name) != "v_permlanex16_b32" || x.field(Field::SRC0) != 256 + u) return bad();
    const uint32_t w = x.field(Field::VDST);
    const auto adds_to_u = [&](uint32_t other) {
      return next(x) && std::string_view(x.info->name) == "v_add_nc_u32" && x.form == rd::Form::Plain && x.field(Field::VDST) == u &&
             ((x.field(Field::SRC0) == other && x.field(Field::VSRC1) == u) || (x.field(Field::SRC0) == 256 + u && 256 + x.field(Field::VSRC1) == other));
    };
    if (!adds_to_u(256 + w)) return bad();
    uint32_t sr = kNone;
    if (wave64) {
      Value c;
      uint32_t lane = 0;
      if (!next(x) || std::string_view(x.info->name) != "v_readlane_b32" || x.field(Field::SRC0) != 256 + u || !source(x.field(Field::SRC1), x, c) ||
          !constant(c, lane) || lane != 31) {
        return bad();
      }
      sr = x.field(Field::VDST);
      if (!exec_set(kExecLo, 0) || !exec_set(kExecHi, 0xFFFFFFFFu) || !adds_to_u(sr) || !exec_set(kExecLo, 0xFFFFFFFFu) || !exec_set(kExecHi, 0xFFFFFFFFu)) return bad();
    } else if (!exec_set(kExecLo, 0xFFFFFFFFu)) {
      return bad();
    }
    if (!next(x) || std::string_view(x.info->name) != "v_sub_nc_u32" || x.form != rd::Form::Plain || x.field(Field::VDST) != u ||
        x.field(Field::SRC0) != 256 + u || x.field(Field::VSRC1) != t) {
      return fail("an inclusive wave prefix sum");
    }
    if (!next(x) || !(std::string_view(x.info->name) == "s_mov_b32" || std::string_view(x.info->name) == "s_mov_b64") || x.field(Field::SDST) != kExecLo ||
        x.field(Field::SSRC0) != saved) {
      return bad();
    }
    if (!exec_true()) open.push_back(split());
    Value xv = v[value];
    if (xv == kNone) return fail("v" + std::to_string(value) + " read before written");
    if (only != kNone) xv = m.select(s[only].v, i32(xv), m.u32(0));
    const Value r = mark(m.dx_call(121, "wavePrefixOp", m.i32(), m.i32(), {m.i32(), m.i8(), m.i8()}, dxil::Attr::None, {xv, m.u8(0), m.u8(1)}), false);
    wave_prefix_sums[r] = xv;
    v[t] = v[w] = kNone;
    v[u] = r;
    if (sr != kNone && sr < s.size()) s[sr] = {SKind::Unknown};
    if (sel != saved) s[sel] = {SKind::Unknown};
    set_mask(saved, m.boolean(true));
    scc = kNone;
    i = k;
    return true;
  }

  // Masks as they are where `c` is `value` (a branch's side): the ones that fold become constants.
  void assume_all(Value c, bool value) {
    for (size_t k = 0; k < s.size(); ++k) {
      if (s[k].kind != SKind::Mask) continue;
      const int a = assume(s[k].v, c, value);
      if (a >= 0) s[k].v = m.boolean(a == 1);
    }
  }
  // A back-edge tail that starts `s_and exec, sA, sN` (either order; s_nop before it).
  bool loop_mask_tail(size_t from, uint32_t reg) const {
    for (size_t i = from; i < code.size();) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return false;
      const std::string_view name = x.info->name;
      i += x.dwords;
      if (name == "s_nop") continue;
      if (name != (wave64 ? "s_and_b64" : "s_and_b32") || x.field(Field::SDST) != kExecLo) return false;
      return x.field(Field::SSRC0) == reg || x.field(Field::SSRC1) == reg;
    }
    return false;
  }
  // The divergent loop's back edge `s_and exec, sA, sN` (5c6210ac): where the thread's bit of sN
  // is set, its bit of sA is too, when every write of sN in the loop is `s_andn2 sN, sN, exec`
  // (only running lanes leave; a lane in sN with sA clear would sit out with its bit never
  // cleared, the wave looping for ever). sA is then true on the back edge, also where the lifter
  // lost it (sA saved under an `if (sN)` that a break mid-loop opened, joined at the latch).
  void loop_lanes_kept(size_t tail_from, size_t header, size_t latch_next, uint32_t lanes) {
    uint32_t other = 0xFFFFFFFFu;
    for (size_t i = tail_from; i < code.size();) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return;
      i += x.dwords;
      if (std::string_view(x.info->name) == "s_nop") continue;
      other = x.field(Field::SSRC0) == lanes ? x.field(Field::SSRC1) : x.field(Field::SSRC0);
      break;
    }
    if (other >= 128 || s[other].kind != SKind::Mask) return;
    if (bool k; known(s[other].v, k) && k) return;
    const std::string_view andn2 = wave64 ? "s_andn2_b64" : "s_andn2_b32";
    for (size_t i = header; i < latch_next;) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return;
      i += x.dwords;
      if (!x.has_field(Field::SDST) || x.field(Field::SDST) != lanes) continue;
      if (std::string_view(x.info->name) != andn2 || x.field(Field::SSRC0) != lanes || x.field(Field::SSRC1) != kExecLo) return;
    }
    set_mask(other, m.boolean(true));
  }
  // A back-edge tail whose first instruction (s_nop before it) writes EXEC back from a saved mask.
  bool tail_gives_exec_back(size_t from) const {
    for (size_t i = from; i < code.size();) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return false;
      const std::string_view name = x.info->name;
      i += x.dwords;
      if (name == "s_nop") continue;
      return (name == (wave64 ? "s_mov_b64" : "s_mov_b32") || name == (wave64 ? "s_or_b64" : "s_or_b32")) && x.field(Field::SDST) == kExecLo;
    }
    return false;
  }
  // `latch_next`: the dword after the latch, where the tail's blocks are laid out.
  bool lift_tail(size_t from, size_t to, size_t latch_next) {
    for (size_t i = from; i < to;) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return fail("undecodable at dword " + std::to_string(i));
      const std::string_view name = x.info->name;
      const size_t here = i;
      i += x.dwords;
      // A uniform way out of the loop (`for (...; ++i < n;)`'s count checked in the tail): a
      // forward branch past the latch, as anywhere else.
      if ((name == "s_cbranch_scc0" || name == "s_cbranch_scc1" || name == "s_cbranch_vccz" || name == "s_cbranch_vccnz") && open.empty()) {
        const int64_t t = static_cast<int64_t>(i) + static_cast<int16_t>(x.field(Field::SIMM16));
        if (t >= static_cast<int64_t>(latch_next)) {
          if (!branch(x, name, i)) return false;
          m.set_layout(m.current(), latch_next - 1);
          continue;
        }
      }
      // (An `s_branch` to the header right after it: the tail's end, where a layout moved the
      // code that was between them.)
      if (name == "s_branch" && static_cast<int64_t>(i) + static_cast<int16_t>(x.field(Field::SIMM16)) == static_cast<int64_t>(to) && i == to) continue;
      if ((x.info->flags & rd::kBranch) || name == "s_endpgm" || name == "s_waitcnt_vscnt") {
        return fail("dword " + std::to_string(here) + ": " + std::string(name) + " in a loop's back-edge tail");
      }
      if (name == "v_nop" || name == "s_inst_prefetch" || name == "s_nop" || name.starts_with("s_waitcnt") || name == "s_clause" ||
          name == "s_code_end") {
        continue;
      }
      pos = here;
      if (!step(x, name, here)) return false;
    }
    return true;
  }

  size_t endings = 0;              // the program's s_endpgm instructions (and jumps back to one)
  dxil::Block ret_block = kNone;   // the one return block, where there are several ends
  bool is_end(size_t at) const {
    rd::Instruction y;
    return at < code.size() && rd::decode(code, at, y) == rd::DecodeStatus::Ok && y.info && std::string_view(y.info->name) == "s_endpgm";
  }
  dxil::Block end_block() {
    if (ret_block == kNone) {
      const size_t keep = pos;
      pos = code.size();
      ret_block = new_block(0);
      pos = keep;
    }
    return ret_block;
  }
  bool run() {
    idom.assign(1, 0);  // the entry
    if (!start()) return false;
    std::vector<size_t> starts;                  // where each instruction starts
    std::map<size_t, std::vector<size_t>> into;  // a branch target -> the branches to it
    find_data();
    const size_t code_end = data_end > data_begin ? data_begin / 4 - 1 : code.size();  // (the data is no code)
    for (size_t i = 0; i < code_end;) {
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) break;
      const std::string_view nm = x.info->name;
      if (nm == "s_endpgm") ++endings;
      if (nm == "v_movrels_b32") movrel_bases.insert(x.field(Field::SRC0) - 256);
      if (nm == "v_movreld_b32") movrel_bases.insert(x.field(Field::VDST));
      starts.push_back(i);
      if (size_t ft, fe; nm == "s_getpc_b64" && !far_jump(i, ft, fe)) {
        rd::Instruction y;
        size_t j = i + x.dwords;
        if (rd::decode(code, j, y) == rd::DecodeStatus::Ok && y.info && std::string_view(y.info->name) == "s_add_u32" &&
            y.field(Field::SSRC0) == x.field(Field::SDST) && y.field(Field::SSRC1) == kLiteral) {
          table_starts.insert(static_cast<uint32_t>((i + x.dwords) * 4 + y.literal()));
        }
      }
      // (Far branches: their targets, see far_jump.)
      if (size_t ft, fe; nm == "s_getpc_b64" && far_jump(i, ft, fe)) {
        if (ft <= i) loop_headers.insert(ft);
        into[ft].push_back(i);
        branch_targets.insert(ft);
        for (size_t q = i + x.dwords; q < fe;) {
          rd::Instruction y;
          rd::decode(code, q, y);
          starts.push_back(q);
          q += y.dwords;
        }
        i = fe;
        continue;
      }
      if (size_t ft, fe; nm.starts_with("s_cbranch_")) {
        std::string opposite;
        if (over_far(x, i, ft, fe, opposite)) {
          if (ft <= i) loop_headers.insert(ft);
          into[ft].push_back(i);
          branch_targets.insert(ft);
          for (size_t q = i + x.dwords; q < fe;) {
            rd::Instruction y;
            rd::decode(code, q, y);
            starts.push_back(q);
            q += y.dwords;
          }
          i = fe;
          continue;
        }
      }
      if (nm == "s_branch" || nm.starts_with("s_cbranch_")) {
        const int64_t to = static_cast<int64_t>(i + x.dwords) + static_cast<int16_t>(x.field(Field::SIMM16));
        // Back to an s_endpgm: the program's end several paths share (no loop), one more end.
        if (to <= static_cast<int64_t>(i) && to >= 0 && is_end(static_cast<size_t>(to))) {
          ++endings;
          i += x.dwords;
          continue;
        }
        if (to <= static_cast<int64_t>(i) && to >= 0) loop_headers.insert(static_cast<size_t>(to));
        if (to >= 0) into[static_cast<size_t>(to)].push_back(i);
        if (to >= 0) branch_targets.insert(static_cast<size_t>(to));
      }
      i += x.dwords;
    }
    data_tables();
    // NonUniformResourceIndex waterfalls first (their latch is no loop the tail pass may move).
    for (const size_t h : std::vector<size_t>(loop_headers.begin(), loop_headers.end())) {
      const auto at = std::lower_bound(starts.begin(), starts.end(), h);
      if (at == starts.end() || *at != h || into[h].size() != 1) continue;
      rd::Instruction a, b, c, d;
      size_t j = h, head = h;
      // (`s_mov_b32 null, 0` or s_nop first: the back end's hazard fillers)
      while (rd::decode(code, j, a) == rd::DecodeStatus::Ok && a.info &&
             (std::string_view(a.info->name) == "s_nop" || (std::string_view(a.info->name) == "s_mov_b32" && a.field(Field::SDST) == kNull))) {
        j += a.dwords;
        head = j;
      }
      if (rd::decode(code, j, a) != rd::DecodeStatus::Ok || !a.info || std::string_view(a.info->name) != "v_readfirstlane_b32") continue;
      j += a.dwords;
      if (rd::decode(code, j, b) != rd::DecodeStatus::Ok || !b.info || std::string_view(b.info->name) != "v_cmpx_eq_u32") continue;
      const uint32_t sx = a.field(Field::VDST), vi = a.field(Field::SRC0);
      if (b.encoding != rd::Encoding::Vopc || b.field(Field::SRC0) != sx || b.field(Field::VSRC1) + 256 != vi) continue;
      // The latch: s_andn2_wrexec (s_nop between) right before the backward s_cbranch_execnz.
      const size_t br = into[h][0];
      j = br;
      if (rd::decode(code, j, c) != rd::DecodeStatus::Ok || !c.info || std::string_view(c.info->name) != "s_cbranch_execnz") continue;
      auto k = std::lower_bound(starts.begin(), starts.end(), br);
      bool ok = false;
      while (k != starts.begin()) {
        --k;
        size_t q = *k;
        if (rd::decode(code, q, d) != rd::DecodeStatus::Ok || !d.info) break;
        const std::string_view dn = d.info->name;
        if (dn == "s_nop") continue;
        ok = dn == (wave64 ? "s_andn2_wrexec_b64" : "s_andn2_wrexec_b32") && d.field(Field::SDST) == d.field(Field::SSRC0);
        break;
      }
      if (!ok) continue;
      loop_headers.erase(h);
      waterfall_heads.insert(head);
      waterfall_latches.insert(*k);
    }
    for (const size_t h : std::vector<size_t>(loop_headers.begin(), loop_headers.end())) {
      const auto at = std::lower_bound(starts.begin(), starts.end(), h);
      if (at == starts.end() || *at != h || into[h].size() != 1) continue;
      rd::Instruction a;
      size_t j = h, head = h;
      while (rd::decode(code, j, a) == rd::DecodeStatus::Ok && a.info &&
             (std::string_view(a.info->name) == "s_nop" || (std::string_view(a.info->name) == "s_mov_b32" && a.field(Field::SDST) == kNull))) {
        j += a.dwords;
        head = j;
      }
      DescWaterfall w;
      for (;;) {
        if (rd::decode(code, j, a) != rd::DecodeStatus::Ok || !a.info) break;
        // (The compares and ands of the pairs read already may stand between: e64e1a81.)
        if (const std::string_view n = a.info->name;
            w.dwords >= 2 && (n == "v_cmp_eq_u64" || n == (wave64 ? "s_and_b64" : "s_and_b32") || n == "s_nop" || (n == "s_mov_b32" && a.field(Field::SDST) == kNull))) {
          j += a.dwords;
          continue;
        }
        if (std::string_view(a.info->name) != "v_readfirstlane_b32") break;
        const uint32_t sk = a.field(Field::VDST), src = a.field(Field::SRC0);
        if (src < 256 || (w.dwords && (sk != w.sk + w.dwords || src - 256 != w.vi + w.dwords))) break;
        if (!w.dwords) w.sk = sk, w.vi = src - 256;
        ++w.dwords;
        j += a.dwords;
      }
      if (w.dwords == 0) {
        // The scalar form: `s_cmp_eq_u32 sX, sX`, `s_cselect sR, exec, 0`.
        if (!a.info || std::string_view(a.info->name) != "s_cmp_eq_u32" || a.field(Field::SSRC0) != a.field(Field::SSRC1)) continue;
        j += a.dwords;
        if (rd::decode(code, j, a) != rd::DecodeStatus::Ok || !a.info || std::string_view(a.info->name) != (wave64 ? "s_cselect_b64" : "s_cselect_b32") ||
            a.field(Field::SSRC0) != kExecLo || a.field(Field::SSRC1) != 128)
          continue;
        j += a.dwords;
      } else if (w.dwords != 1 && w.dwords != 4 && w.dwords != 8) {
        continue;
      }
      // The compares and their and, up to the saveexec.
      uint32_t saved = kNone;
      while (rd::decode(code, j, a) == rd::DecodeStatus::Ok && a.info) {
        const std::string_view n = a.info->name;
        j += a.dwords;
        if (n == (wave64 ? "s_and_saveexec_b64" : "s_and_saveexec_b32")) {
          saved = a.field(Field::SDST);
          break;
        }
        // (`s_mov_b32 null, 0`: a hazard filler, 50eb030f)
        if (n != (w.dwords == 1 ? "v_cmp_eq_u32" : "v_cmp_eq_u64") && n != (wave64 ? "s_and_b64" : "s_and_b32") && n != "s_nop" &&
            !(n == "s_mov_b32" && a.field(Field::SDST) == kNull))
          break;
      }
      if (saved == kNone) continue;
      w.body = j;
      // The latch: `s_xor exec, exec, sR` (s_nop between) right before the backward execnz.
      const size_t br = into[h][0];
      rd::Instruction c, d;
      size_t q = br;
      if (rd::decode(code, q, c) != rd::DecodeStatus::Ok || !c.info || std::string_view(c.info->name) != "s_cbranch_execnz") continue;
      auto k = std::lower_bound(starts.begin(), starts.end(), br);
      bool ok = false;
      while (k != starts.begin()) {
        --k;
        size_t t = *k;
        if (rd::decode(code, t, d) != rd::DecodeStatus::Ok || !d.info) break;
        const std::string_view dn = d.info->name;
        if (dn == "s_nop") continue;
        ok = dn == (wave64 ? "s_xor_b64" : "s_xor_b32") && d.field(Field::SDST) == kExecLo && d.field(Field::SSRC0) == kExecLo &&
             d.field(Field::SSRC1) == saved;
        break;
      }
      if (!ok) continue;
      loop_headers.erase(h);
      desc_waterfalls[head] = w;
      desc_waterfall_latches.insert(*k);
    }
    // A loop whose back edge's tail the back end laid out above its header (LLVM's loop-top
    // placement): `s_branch H2`, the tail [H, H2) only the latches branch to, then the header H2
    // the way in jumps to (268 compute programs stopped at "a loop no path enters": a phi's copy,
    // EXEC for the next round, loads). H2 is the header; the tail is lifted at the latch.
    for (const size_t h : std::vector<size_t>(loop_headers.begin(), loop_headers.end())) {
      size_t latch = 0;
      bool only_back = true;
      for (const size_t b : into[h]) {
        if (b < h) only_back = false;
        latch = std::max(latch, b);
      }
      const auto at = std::lower_bound(starts.begin(), starts.end(), h);
      if (!only_back || at == starts.end() || *at != h || at == starts.begin()) continue;
      rd::Instruction before;
      bool found = false;
      // (A block that ends the program, a discard's exit, may sit between the jump and the tail:
      // only branches enter it, so the jump is the unconditional branch before it.)
      bool exit_block = false;
      bool after_end = false;  // (the tail's first instruction follows s_endpgm: nothing falls into it)
      for (auto k = at; k != starts.begin();) {
        --k;
        size_t j = *k;
        if (rd::decode(code, j, before) != rd::DecodeStatus::Ok || !before.info) break;
        const std::string_view bn = before.info->name;
        if (bn == "s_nop") continue;
        if (!exit_block && bn == "s_endpgm") {
          exit_block = true;
          after_end = true;
          continue;
        }
        if (exit_block && bn != "s_branch" && !bn.starts_with("s_cbranch") && bn != "s_endpgm" && !bn.starts_with("s_setpc")) continue;
        found = bn == "s_branch";
        // (Code ending the program before the tail, reached by branches and its own fall-through,
        // with no jump over it: the loop is entered by a branch from elsewhere, below.)
        if (!found && after_end) {
          const auto t = into.upper_bound(h);
          if (t != into.end() && t->first <= latch) {
            for (const size_t b : t->second) found = found || b < h || b > latch;
            if (found) {
              tails[h] = t->first;
              loop_headers.erase(h);
              loop_headers.insert(t->first);
            }
          }
          break;
        }
        if (found) {
          int64_t h2 = static_cast<int64_t>(*k + before.dwords) + static_cast<int16_t>(before.field(Field::SIMM16));
          found = h2 > static_cast<int64_t>(h) && h2 <= static_cast<int64_t>(latch) &&
                  std::binary_search(starts.begin(), starts.end(), static_cast<size_t>(h2));
          if (found) {
            for (auto t = into.upper_bound(h); t != into.end() && t->first < static_cast<size_t>(h2); ++t) found = false;
          }
          // The jump before the tail goes elsewhere (code the back end moved out of line): the
          // header is the first target after the tail, if a branch from outside the loop enters it.
          if (!found) {
            const auto t = into.upper_bound(h);
            if (t != into.end() && t->first <= latch) {
              for (const size_t b : t->second) found = found || b < h || b > latch;
              h2 = static_cast<int64_t>(t->first);
            }
          }
          if (found) {
            tails[h] = static_cast<size_t>(h2);
            loop_headers.erase(h);
            loop_headers.insert(static_cast<size_t>(h2));
          }
        }
        break;
      }
    }
    size_t i = 0;
    size_t loads_waited_at = SIZE_MAX;  // the dword after the last `s_waitcnt vmcnt(0)`
    // What the lgkm counter waits on since its last wait to 0: LDS writes (nothing returns), or
    // anything whose data comes back (scalar loads, LDS reads); unknown where paths meet.
    bool lds_writes_in_flight = false, lgkm_reads_in_flight = false;
    // Whether `at` starts an s_barrier, past waits and nops.
    const auto barrier_at = [&](size_t at) {
      for (rd::Instruction y; at < code.size() && rd::decode(code, at, y) == rd::DecodeStatus::Ok && y.info; at += y.dwords) {
        const std::string_view n = y.info->name;
        if (n == "s_barrier") return true;
        if (!n.starts_with("s_waitcnt") && n != "s_nop") return false;
      }
      return false;
    };
    // The registers an instruction names (scalar: 0..105, vector: 256 + n), each dword of a range.
    const auto registers_of = [](const rd::Instruction& y, uint8_t want, std::vector<uint32_t>& out) {
      for (int k = 0; k < y.info->operand_count; ++k) {
        const rd::OperandInfo& o = y.info->operands[k];
        if (!(o.flags & want) || (o.flags & rd::kImplicit) || !y.has_field(o.field)) continue;
        // (SBASE counts register pairs, SRSRC and SSAMP quads.)
        uint32_t r = y.field(o.field) * (y.encoding == rd::Encoding::Smem && o.field == Field::SBASE ? 2
                                         : o.field == Field::SRSRC || o.field == Field::SSAMP ? 4 : 1);
        switch (o.type) {
          case rd::OperandType::OPR_VGPR:
          case rd::OperandType::OPR_VGPR_OR_LDS: r += 256; break;
          case rd::OperandType::OPR_VCC: r = 106; break;
          default:
            if (r >= 106 && r < 256) continue;  // constants, exec, m0, null, literal
            break;
        }
        for (uint32_t d = 0; d < std::max<uint32_t>(1, (o.bits + 31) / 32); ++d) out.push_back(r + d);
      }
    };
    // What a wait on the lgkm counter can be for: the registers scalar loads and LDS reads write.
    // The back end waits right before the first instruction that needs one; a wait to 0 the
    // next instruction does not need is a fence (150139f9: GroupMemoryBarrierWithGroupSync in a
    // group of one wave, at a join the walk reaches before the LDS writes laid out after it).
    std::unordered_set<uint32_t> lgkm_returns;
    bool lds_writes = false;
    {
      std::vector<uint32_t> regs;
      for (const uint32_t at : rd::scan_program(code).starts) {
        rd::Instruction y;
        if (rd::decode(code, at, y) != rd::DecodeStatus::Ok || !y.info) continue;
        const std::string_view n = y.info->name;
        if (y.encoding == rd::Encoding::Ds) {
          const bool back = n.starts_with("ds_read") || n.find("_rtn") != std::string_view::npos || n.starts_with("ds_swizzle") ||
                            n.starts_with("ds_permute") || n.starts_with("ds_bpermute") || n.starts_with("ds_append") ||
                            n.starts_with("ds_consume") || n.starts_with("ds_gws");
          lds_writes = lds_writes || !back;
        } else if (y.encoding != rd::Encoding::Smem) {
          continue;
        }
        regs.clear();
        registers_of(y, rd::kOut, regs);
        lgkm_returns.insert(regs.begin(), regs.end());
      }
    }
    const auto wait_unneeded = [&](size_t at) {
      std::vector<uint32_t> regs;
      for (rd::Instruction y; at < code.size() && rd::decode(code, at, y) == rd::DecodeStatus::Ok && y.info; at += y.dwords) {
        const std::string_view n = y.info->name;
        if (n.starts_with("s_waitcnt") || n == "s_nop" || n == "s_clause" || n == "s_inst_prefetch") continue;
        if ((y.info->flags & rd::kBranch) || n == "s_endpgm" || n.starts_with("s_sendmsg") || n == "s_barrier" ||
            y.encoding == rd::Encoding::Smem || y.encoding == rd::Encoding::Ds) {
          return false;
        }
        // (Before EXEC changes, control flow, the back end waits on what the other path needs.)
        for (int k = 0; k < y.info->operand_count; ++k) {
          const rd::OperandInfo& o = y.info->operands[k];
          if ((o.flags & rd::kOut) && (o.type == rd::OperandType::OPR_SDST_EXEC || o.type == rd::OperandType::OPR_EXEC ||
                                       (y.has_field(o.field) && y.field(o.field) == 126))) {
            return false;
          }
        }
        registers_of(y, rd::kIn | rd::kOut, regs);
        return !regs.empty() && std::none_of(regs.begin(), regs.end(), [&](uint32_t r) { return lgkm_returns.count(r) != 0; });
      }
      return false;
    };
    // (Up to the constant data after the code, data_tables: its count and dwords are no code.)
    const size_t walk_end = data_end > data_begin ? data_begin / 4 - 1 : code.size();
    while (i < walk_end) {
      if (targets.count(i)) lgkm_reads_in_flight = true;
      if (!arrive(i)) return fail("dword " + std::to_string(i) + ": " + error);
      rd::Instruction x;
      if (rd::decode(code, i, x) != rd::DecodeStatus::Ok || !x.info) return fail("undecodable at dword " + std::to_string(i));
      const std::string_view name = x.info->name;
      const size_t here = i;
      pos = here;
      last_here = here;
      i += x.dwords;
      if (!reachable) continue;  // after an unconditional branch: no path here
      if (name == "s_endpgm") {
        // Regions no s_cbranch_execz bound end here too; the program may go on past it (other
        // paths' code), until no branch goes further.
        while (!open.empty()) {
          if (!join_open_region()) return fail("dword " + std::to_string(here) + ": " + error);
        }
        // DXC's function has one return (LLVM's simplifycfg merges them); the back end copies
        // it to each path's end. With several ends, each goes to one last block that returns:
        // the first block that is only an end (where a skipped if's threads went), else one
        // made after the code.
        bool only_end = ret_block == kNone && m.current() != 0;
        for (const uint32_t ii : m.block_info(m.current()).insts) only_end = only_end && m.inst(ii).op == dxil::Op::Read;
        if (endings > 1 && only_end) {
          ret_block = m.current();
          m.set_layout(ret_block, code.size());
          m.ret();
        } else if (endings > 1) {
          if (ret_block == kNone) {
            const size_t keep = pos;
            pos = code.size();
            ret_block = new_block(0);
            pos = keep;
          }
          m.br(ret_block);
        } else {
          m.ret();
        }
        reachable = false;
        if (targets.empty()) {
          if (ret_block != kNone && !m.terminated(ret_block)) {
            m.at(ret_block);
            m.ret();
          }
          return table_vars_ok();
        }
        continue;
      }
      if (name == "s_swappc_b64" && fetch_call(x)) continue;
      // Far branches forward (far_jump): an s_branch there; a conditional branch right over one,
      // the opposite branch to its target (35af8e6d: an `if` 120,000 dwords long; backward, a
      // conditional latch: 8ae931bd).
      if (size_t ft, fe; name == "s_getpc_b64" && far_jump(here, ft, fe)) {
        // (Back: a loop's latch, as an s_branch's.)
        if (ft <= here) {
          if (!branch(x, "s_branch", fe, ft)) return fail("dword " + std::to_string(here) + ": " + error);
          i = fe;
          continue;
        }
        if (!open.empty() && is_end(ft)) {
          while (!open.empty()) {
            if (!join_open_region()) return false;
          }
        }
        pos = fe;
        go_to(ft);
        i = fe;
        continue;
      }
      if (size_t ft, fe; (x.info->flags & rd::kBranch)) {
        std::string opposite;
        if (over_far(x, here, ft, fe, opposite)) {
          if (!branch(x, opposite, fe, ft)) return fail("dword " + std::to_string(here) + ": " + error);
          i = fe;
          continue;
        }
      }
      if (x.info->flags & rd::kBranch) {
        if (!branch(x, name, i)) return fail("dword " + std::to_string(here) + ": " + error);
        continue;
      }
      // Waiting for the stores to land: a memory fence, DeviceMemoryBarrier() (DXIL barrier
      // mode 2, UAV fence global: `s_waitcnt vmcnt(0) lgkmcnt(0)`, `s_waitcnt_vscnt null, 0`;
      // with no group shared memory AllMemoryBarrier(), 2 | 8, is the same code). Before an
      // s_barrier the console compiler waits on stores for the barrier alone (lab: a group of
      // several waves, GroupMemoryBarrierWithGroupSync: `lgkmcnt(0)`, `vscnt`, `s_barrier`): a
      // fence there only where the loads were waited on too.
      // GroupMemoryBarrierWithGroupSync (sync and group shared fence, 1 | 8).
      // A mesh program's barriers order its output request (one lane on the console) and its
      // LDS; with no LDS there is nothing to order.
      if (name == "s_barrier" && p.stage == HwStage::Ms && p.lds_bytes == 0) continue;
      if (name == "s_sendmsg" && (x.field(Field::SIMM16) & 0xF) == 9) {
        if (!mesh_counts()) return fail("dword " + std::to_string(here) + ": " + error);
        continue;
      }
      if (name == "s_sendmsg" && p.stage == HwStage::Gs && ((x.field(Field::SIMM16) & 0xF) == 2 || (x.field(Field::SIMM16) & 0xF) == 3)) {
        if (!gs_message(x.field(Field::SIMM16))) return fail("dword " + std::to_string(here) + ": " + error);
        continue;
      }
      if (name == "s_barrier") {
        if (!exec_true() || !open.empty()) return fail("dword " + std::to_string(here) + ": s_barrier under a narrowed EXEC");
        m.dx_call(80, "barrier", kNone, m.void_type(), {m.i32()}, dxil::Attr::NoDuplicate, {m.u32(9)});
        wrote();
        continue;
      }
      if (name == "s_waitcnt_vscnt") {
        if (x.field(Field::SDST) != kNull || x.field(Field::SIMM16) != 0) {
          error = "dword " + std::to_string(here) + ": s_waitcnt_vscnt with a count";
          return false;
        }
        if (loads_waited_at == here || !barrier_at(i)) {
          m.dx_call(80, "barrier", kNone, m.void_type(), {m.i32()}, dxil::Attr::NoDuplicate, {m.u32(2)});
          wrote();
        }
        continue;
      }
      if (name == "s_waitcnt") {
        // vmcnt: SIMM16 bits 3:0 and 15:14.
        const uint32_t k = x.field(Field::SIMM16);
        if (((k & 15) | ((k >> 14) & 3) << 4) == 0) loads_waited_at = i;
        // lgkmcnt(0) (bits 13:8) with only LDS writes in flight (nothing comes back to wait for)
        // and no s_barrier after it: GroupMemoryBarrier's fence. In a group of one wave the back
        // end drops WithGroupSync's s_barrier and keeps the wait (lab10 gb2..gb4 on 1ea99928: the
        // wait after an InterlockedMax nothing reads); with more waves it is the fence alone.
        if (((k >> 8) & 63) == 0) {
          const bool vm_too = (k & 15) != 15 || ((k >> 14) & 3) != 3;
          const bool fence = (lds_writes_in_flight && !lgkm_reads_in_flight) ||
                             (lds_writes && !vm_too && wait_unneeded(i));
          if (fence && !barrier_at(i) && p.stage == HwStage::Cs) {
            const uint32_t threads = p.cs_threads[0] * p.cs_threads[1] * p.cs_threads[2];
            const bool sync = threads <= (p.wave32 ? 32u : 64u) && exec_true() && open.empty();
            m.dx_call(80, "barrier", kNone, m.void_type(), {m.i32()}, dxil::Attr::NoDuplicate, {m.u32(sync ? 9 : 8)});
            wrote();
          }
          lds_writes_in_flight = lgkm_reads_in_flight = false;
        }
      }
      if (x.encoding == rd::Encoding::Smem || name == "s_sendmsg" || name == "s_sendmsghalt") lgkm_reads_in_flight = true;
      if (x.encoding == rd::Encoding::Ds) {
        const bool back = name.starts_with("ds_read") || name.find("_rtn") != std::string_view::npos || name.starts_with("ds_swizzle") ||
                          name.starts_with("ds_permute") || name.starts_with("ds_bpermute") || name.starts_with("ds_append") ||
                          name.starts_with("ds_consume") || name.starts_with("ds_gws");
        (back ? lgkm_reads_in_flight : lds_writes_in_flight) = true;
      }
      // The program's first two instructions (v_nop in VOP3 form: the GDK's v_nop_xbox_data) hold
      // the DXIL's hash; the rest of these only time the hardware.
      if (name == "v_nop" || name == "s_inst_prefetch" || name == "s_nop" || name.starts_with("s_waitcnt") ||
          name == "s_clause" || name == "s_code_end") {
        continue;
      }
      if (waterfall_heads.count(here)) {
        // The lane's own index (not the first lane's); the v_cmpx after it keeps the lane.
        const uint32_t vi = x.field(Field::SRC0);
        if (vi < 256 || v[vi - 256] == kNone) return fail("dword " + std::to_string(here) + ": a waterfall's index not a VGPR");
        const uint32_t sx = x.field(Field::VDST);
        if (sx >= kVcc) return fail("dword " + std::to_string(here) + ": a waterfall's index into s" + std::to_string(sx));
        s[sx] = {SKind::Value, v[vi - 256]};
        waterfall_values.insert(v[vi - 256]);
        rd::Instruction cmpx;
        rd::decode(code, i, cmpx);
        i += cmpx.dwords;
        continue;
      }
      if (const auto dw = desc_waterfalls.find(here); dw != desc_waterfalls.end()) {
        // Each lane's own descriptor (the copy its VGPRs hold); EXEC stays (per thread the body
        // runs once).
        const DescWaterfall& w = dw->second;
        if (w.dwords == 1) {
          if (v[w.vi] == kNone) return fail("dword " + std::to_string(here) + ": a waterfall over v" + std::to_string(w.vi) + ", unwritten");
          s[w.sk] = {SKind::Value, v[w.vi]};
          waterfall_values.insert(v[w.vi]);
        }
        for (uint32_t k = 0; w.dwords != 1 && k < w.dwords; ++k) {
          const auto c = vcopy.find(w.vi + k);
          if (v[w.vi + k] != kNone || c == vcopy.end()) {
            return fail("dword " + std::to_string(here) + ": a waterfall over v" + std::to_string(w.vi + k) + ", not a descriptor the lifter holds");
          }
          s[w.sk + k] = c->second;
          if (c->second.kind == SKind::Desc && is_heap(c->second.a)) heap[c->second.a - p.used.size()].waterfall = true;
        }
        i = w.body;
        continue;
      }
      if (desc_waterfall_latches.count(here)) {
        size_t q = i;
        for (;;) {
          rd::Instruction nx;
          if (rd::decode(code, q, nx) != rd::DecodeStatus::Ok || !nx.info) return fail("undecodable at dword " + std::to_string(q));
          q += nx.dwords;
          if (std::string_view(nx.info->name) == "s_cbranch_execnz") break;
        }
        i = q;
        continue;
      }
      if (waterfall_latches.count(here)) {
        // The lanes done leave; per thread the loop is over (the branch back is not taken).
        set_mask(x.field(Field::SDST), m.boolean(false));
        // SCC: whether a lane is left, which it is not where the wave leaves (6477bea8 reads it).
        scc = m.boolean(false);
        size_t q = i;
        for (;;) {
          rd::Instruction nx;
          if (rd::decode(code, q, nx) != rd::DecodeStatus::Ok || !nx.info) return fail("undecodable at dword " + std::to_string(q));
          q += nx.dwords;
          if (std::string_view(nx.info->name) == "s_cbranch_execnz") break;
        }
        i = q;
        continue;
      }
      if (atomic_end && here >= atomic_end) atomic_end = 0;
      if (p.stage == HwStage::Ps && name == (wave64 ? "s_andn2_b64" : "s_andn2_b32")) {
        bool matched = false;
        if (!kill(x, i, matched)) return fail("dword " + std::to_string(here) + ": " + error);
        if (matched) continue;
      }
      if (name == "v_cmpx_eq_i32" || name == "v_cmpx_eq_u32") {
        bool matched = false;
        if (!atomic_head(x, i, matched)) return fail("dword " + std::to_string(here) + ": " + error);
        if (matched) continue;
      }
      if ((name == "s_or_saveexec_b32" || name == "s_or_saveexec_b64") && x.field(Field::SSRC0) == 193) {
        bool scanned = false;
        if (!wave_scan(here, i, scanned)) return fail("dword " + std::to_string(here) + ": " + error);
        if (scanned) continue;
        if (!wave_reduce(here, i)) return fail("dword " + std::to_string(here) + ": " + error);
        continue;
      }
      if (!step(x, name, here)) return false;
    }
    // The code's last block a loop's tail laid out after the last s_endpgm (its back edge the
    // last instruction, 1a76a95f): every path ended.
    if (targets.empty() && !reachable && endings > 0) {
      if (ret_block != kNone && !m.terminated(ret_block)) {
        m.at(ret_block);
        m.ret();
      }
      return table_vars_ok();
    }
    return fail(targets.empty() ? "no s_endpgm" : "a branch past the program's end");
  }
};

}  // namespace
// An if's true side the back end laid out after the false side's start (LLVM's block placement):
// `P: s_branch B` over the else's EXEC flip H (right after P), the true side [B, J) ending
// `J: s_branch T`, and T, a block past the program's end, `s_branch H` back. The walk goes
// forward only (that back jump looked like a loop under a partial EXEC: 110 compute programs),
// so the true side goes back where LLVM's code had it, at P, falling into H. The length stays (the
// branches that went become s_nop), every branch's offset follows, and s_getpc_b64 table
// addresses in moved code are adjusted.

namespace {
std::atomic<uint64_t> attempts{0};

// Whether a finished module reads lanes by their place in the wave: quad reads, lane reads and
// indices, ballots, prefixes, reductions (which threads share a wave), implicit-derivative samples
// (a compute program's quads); its derivatives are `unary` calls (Lifter::derivatives says).
bool lane_placed(const dxil::Module& m) {
  for (const dxil::Module::FunctionInfo& f : m.functions()) {
    if (!f.used || f.body) continue;
    const std::string_view n = f.name;
    for (const std::string_view k : {"dx.op.wave", "dx.op.quad", "dx.op.sample.", "dx.op.sampleBias.", "dx.op.sampleCmp.", "dx.op.sampleCmpBias.",
                                     "dx.op.calculateLOD."}) {
      if (n.substr(0, k.size()) == k) return true;
    }
  }
  return false;
}
}  // namespace

uint64_t lift_attempts() { return attempts.load(); }

bool lift(const NativeProgram& program, std::span<const uint32_t> original, const LiftInfo& info, LiftForm form, dxil::Module& m,
          std::string& error, std::vector<LiftSampler>* samplers, LiftLearned* learned) {
  std::vector<uint32_t> relaid(original.begin(), original.end());
  // A pixel program's exports in their 32-bit form (lift_ps.cpp).
  if (program.stage == HwStage::Ps && !PsLift::patch_exports(program, relaid, error)) return false;
  if (program.stage == HwStage::Ps && ((program.ps_rsrc2 >> 25) & 1) != 0) pops_unwait(relaid);
  if (program.stage == HwStage::Es || program.stage == HwStage::Gs) merged_patches(program.stage, relaid);
  // (The ends where EXEC is empty go only in the second layout: far_endpgm.)
  const bool loose_first = learned && learned->loose;
  std::vector<uint32_t> loose_code(relaid);
  // (The last resort's: the ends kept, as the strict layout has them.)
  std::vector<uint32_t> extra_code(relaid);
  far_endpgm(extra_code, false);
  far_endpgm(loose_code, program.stage != HwStage::Ps);
  far_endpgm(relaid, loose_first && program.stage != HwStage::Ps);
  // Each dword's place in the original code (the program's descriptor loads are listed by it).
  std::vector<int64_t> origin(relaid.size());
  for (size_t q = 0; q < origin.size(); ++q) origin[q] = static_cast<int64_t>(q);
  // (Each step makes a branch an s_nop, moves a block or unshares one: bounded by the code.)
  const auto relayout = [](std::vector<uint32_t>& c, std::vector<int64_t>& o, bool loose, bool extra = false) {
    const size_t steps = c.size();
    for (size_t n = 0; n < steps && (relayout_once(c, o) || relayout_tail(c, o) || relayout_unshare(c, o, loose) || relayout_tail_body(c, o) ||
                                      relayout_cross(c, o) || relayout_rotate(c, o) || relayout_wwm_tail(c, o) ||
                                      (loose && relayout_latch_above(c, o)) || (extra && relayout_extra(c, o)));
         ++n) {
    }
  };
  // The loose unsharing's layout (and the empty ends gone), kept for a second try where the
  // first layout's lift fails.
  std::vector<int64_t> loose_origin(origin);
  // The last resort's layout (the loose one with the extra steps), where every other one fails.
  std::vector<int64_t> extra_origin(origin);
  bool extra_tried = learned && learned->extra;
  bool extra_in_use = extra_tried;
  const auto make_extra = [&] {
    // (Turned latches first, before the other steps move their headers' code: 02eeb74f.)
    for (size_t n = 0; n < extra_code.size() && relayout_latch_turn(extra_code, extra_origin); ++n) {
    }
    relayout(extra_code, extra_origin, true);
    bool moved = false;
    for (size_t n = 0; n < extra_code.size() && relayout_extra(extra_code, extra_origin); ++n) moved = true;
    if (moved) relayout(extra_code, extra_origin, true, true);
  };
  if (extra_tried) {
    make_extra();
    relaid = extra_code;
    origin = extra_origin;
  } else {
    relayout(relaid, origin, loose_first);
  }
  const std::vector<uint32_t> first_code(relaid);
  bool loose_tried = loose_first || extra_tried;
  std::span<const uint32_t> code(relaid);
  // AMERICAS_LIFT_RELAID=<file>: the code as the lift sees it (after the relayouts), one line each
  // (and the first layout's refusal, where the reverse post-order layout is tried next, on stderr).
#pragma warning(suppress : 4996)
  if (const char* dump = std::getenv("AMERICAS_LIFT_RELAID")) {
#pragma warning(suppress : 4996)
    if (FILE* f = std::fopen(dump, "w")) {
      for (size_t i = 0; i < relaid.size();) {
        rd::Instruction x;
        if (rd::decode(relaid, i, x) != rd::DecodeStatus::Ok || !x.info) break;
        std::fprintf(f, "%zu (origin %lld): %s\n", i, static_cast<long long>(i < origin.size() ? origin[i] : -1), rd::describe(x).c_str());
        i += x.dwords;
      }
      std::fclose(f);
    }
  }
  // Lifted again while a loop header's guess was wrong (each attempt learns at least one more).
  LoopHints own;
  LoopHints& hints = learned ? learned->hints : own;
  bool rpo = false;  // the whole code laid out again (relayout_rpo), once
  if (learned && learned->rpo) {
    rpo = true;
    if (!relayout_rpo(relaid, origin)) {
      error = "the reverse post-order layout an earlier lift used failed";
      return false;
    }
    code = std::span<const uint32_t>(relaid);
  }
  std::vector<uint32_t> dumped(relaid);
  int dumps = 0;
  for (;;) {
    ++attempts;
#pragma warning(suppress : 4996)
    if (std::getenv("AMERICAS_LIFT_EXTRA_TRACE")) std::fprintf(stderr, "attempt (hints %zu): %s\n", hints.size(), error.c_str());
    error.clear();
#pragma warning(suppress : 4996)
    if (const char* dump = std::getenv("AMERICAS_LIFT_RELAID"); dump && relaid != dumped) {
      // (Each later layout in <file>.1, .2, ...)
      dumped = relaid;
      const std::string name = std::string(dump) + "." + std::to_string(++dumps);
#pragma warning(suppress : 4996)
      if (FILE* f = std::fopen(name.c_str(), "w")) {
        for (size_t i = 0; i < relaid.size();) {
          rd::Instruction x;
          if (rd::decode(relaid, i, x) != rd::DecodeStatus::Ok || !x.info) break;
          std::fprintf(f, "%zu (origin %lld): %s\n", i, static_cast<long long>(i < origin.size() ? origin[i] : -1), rd::describe(x).c_str());
          i += x.dwords;
        }
        std::fclose(f);
      }
    }
    m = dxil::Module();
    m.set_dxc_layout();
    if (form == LiftForm::Pc) m.set_chains_kept();
    m.set_branch_hints();
    if (form == LiftForm::Pc) m.set_ray_queries();
    if (form == LiftForm::Pc) m.set_flatten();
    if (form == LiftForm::Pc && program.stage == HwStage::Ps) m.set_drop_unread_inputs();
    Lifter l(program, code, info, form, m, error);
    l.hints = &hints;
    l.origin = &origin;
    l.last_resort = extra_in_use;
    if (l.run() && !l.retry) {
      l.unswap_ifs();
      if ((program.stage == HwStage::Ps || !l.quad_reads.empty()) && !m.finish(error)) return false;
      // A quad read used other than by a derivative: made there on the next attempt.
      bool again = false;
      for (const auto& [x, q] : l.quad_reads) {
        if (m.resolve(x) == x) again = hints.emplace(std::make_pair(q.at, Lifter::kQuadHint), char{1}).second || again;
      }
      if (again) continue;
      // A PC-form compute program of more than one row whose code reads lanes by their place:
      // lifted again as one row, the console's lane order (kLinearLanesHint). (D3D12 asks a
      // one-row group that uses quads for a multiple of 4 threads.)
      const uint32_t threads = program.cs_threads[0] * program.cs_threads[1] * program.cs_threads[2];
      if (form == LiftForm::Pc && program.stage == HwStage::Cs && threads != program.cs_threads[0] && threads % 4 == 0 &&
          !hints.count({0, Lifter::kLinearLanesHint})) {
        if (!m.finish(error)) return false;
        if (l.derivatives || lane_placed(m)) {
          hints.emplace(std::make_pair(size_t{0}, Lifter::kLinearLanesHint), char{1});
          continue;
        }
      }
      if (program.stage == HwStage::Ps && !l.ps.stand_ins_gone(m, error)) return false;
      // A descriptor's dwords used as data other than GetDimensions' fields: not lifted.
      if (!l.stand_ins.empty()) {
        if (!m.finish(error)) return false;
        for (const Value x : l.stand_ins) {
          if (m.resolve(x) == x) {
            error = "a texture descriptor's dwords used as data (not GetDimensions at mip 0)";
            return false;
          }
        }
      }
      if (samplers) *samplers = l.samplers;
      return true;
    }
#pragma warning(suppress : 4996)
    if (!l.retry && std::getenv("AMERICAS_LIFT_RELAID")) std::fprintf(stderr, "layout %d%s: %s\n", dumps, rpo ? " (rpo)" : "", error.c_str());
    // (Where the strict layout and its reverse post-order both fail, or the strict one fails
    // otherwise: the loose one, and its reverse post-order after it.)
    if (!l.retry && !loose_tried && (rpo || error.find("a loop entered under a partial EXEC") == std::string::npos)) {
      loose_tried = true;
      relayout(loose_code, loose_origin, true);
      if (loose_code != first_code) {
        hints.clear();
        rpo = false;
        if (learned) learned->loose = true, learned->rpo = false;
        relaid = std::move(loose_code);
        origin = std::move(loose_origin);
        code = std::span<const uint32_t>(relaid);
        continue;
      }
    }
    if (!l.retry && !rpo && error.find("a loop entered under a partial EXEC") != std::string::npos) {
      std::vector<int64_t> o2(origin);
      std::vector<uint32_t> again(relaid);
      if (relayout_rpo(again, o2)) {
        rpo = true;
        hints.clear();  // (learned at the old layout's places)
        if (learned) learned->rpo = true;
        relaid = std::move(again);
        origin = std::move(o2);
        code = std::span<const uint32_t>(relaid);
        continue;
      }
    }
    if (!l.retry && !extra_tried) {
      extra_tried = true;
      make_extra();
      {  // (also where no step moved code: the walk has last-resort rules too)
        hints.clear();
        rpo = false;
        loose_tried = true;
        if (learned) learned->extra = true, learned->rpo = false;
        extra_in_use = true;
        relaid = std::move(extra_code);
        origin = std::move(extra_origin);
        code = std::span<const uint32_t>(relaid);
        continue;
      }
    }
    if (!l.retry) {
      // Where the walk was, if the refusal does not say.
      if (!error.starts_with("dword ") && error.find("dword") == std::string::npos) error = "dword " + std::to_string(l.last_here) + ": " + error;
      return false;
    }
  }
}

}  // namespace am::shader

// The decompile's pixel stage (lift_ps.h, docs/notes/decompile-ps.md).

#include "shader/lift_ps.h"

#include <algorithm>
#include <cstring>
#include <set>

namespace am::shader {
namespace {

namespace rd = rdna2;
using dxil::kNone;
using dxil::Value;
using rd::Field;

uint32_t rd32(std::span<const uint8_t> d, size_t at) {
  uint32_t v = 0;
  if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4);
  return v;
}

// SPI_PS_INPUT_ADDR: one group of VGPRs per bit set, in bit order (ref lobomfz--victory-xmem
// crates\victory-shader\src\io.rs, PS_VGPRS; the GDK's dump names the bits): 0 persp_sample,
// 1 persp_center, 2 persp_centroid (i, j), 3 persp_pull_model (3), 4 linear_sample, 5
// linear_center, 6 linear_centroid (i, j), then one each: 7 line stipple, 8-11 position x y z w,
// 12 front face, 13 ancillary, 14 sample coverage, 15 fixed-point position.
constexpr uint32_t kVgprs[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
// DXIL's interpolation mode for each barycentric pair (DXIL::InterpolationMode: 2 linear, 3
// centroid, 4 noperspective, 5 noperspective centroid, 6 sample, 7 noperspective sample).
constexpr uint8_t kInterp[7] = {6, 2, 3, 0, 7, 4, 5};

// DXIL's names of the system values PSV0 keeps by kind only (DXIL::SemanticKind).
const char* system_name(uint8_t kind) {
  switch (kind) {
    case 1: return "SV_VertexID";
    case 2: return "SV_InstanceID";
    case 3: return "SV_Position";
    case 4: return "SV_RenderTargetArrayIndex";
    case 5: return "SV_ViewportArrayIndex";
    case 6: return "SV_ClipDistance";
    case 7: return "SV_CullDistance";
    case 10: return "SV_PrimitiveID";
    case 12: return "SV_SampleIndex";
    case 13: return "SV_IsFrontFace";
    case 14: return "SV_Coverage";
    case 15: return "SV_InnerCoverage";
    case 16: return "SV_Target";
    case 17: return "SV_Depth";
    case 18: return "SV_DepthLessEqual";
    case 19: return "SV_DepthGreaterEqual";
    case 20: return "SV_StencilRef";
    case 27: return "SV_ViewID";
    case 28: return "SV_Barycentrics";
    case 29: return "SV_ShadingRate";
    default: return nullptr;
  }
}

// PSV0's component type (DxilProgramSigCompType: 0 unknown, 1 u32, 2 i32, 3 f32, 4 u16, 5 i16,
// 6 f16, 7 u64, 8 i64, 9 f64) as DXIL's (CompType: 1 i1, 2 i16, 3 u16, 4 i32, 5 u32, 6 i64, 7
// u64, 8 f16, 9 f32, 10 f64). Unknown is a bool (SV_IsFrontFace: DXC's i1).
uint8_t dxil_comp(uint8_t psv) {
  static const uint8_t map[10] = {1, 5, 4, 9, 3, 2, 8, 7, 6, 10};
  return psv < 10 ? map[psv] : 0;
}

bool is_float_comp(uint8_t c) { return c == 8 || c == 9 || c == 10; }

}  // namespace

// PSV0 (DxilPipelineStateValidation.h), past what read_psv0 reads: PSVRuntimeInfo1's signature
// counts (info + 28: inputs, outputs, patch constants), then after the resources the string table
// (u32 size, the strings), the semantic index table (u32 count, u32 each), and the elements (u32
// size, then 16 bytes each: u32 name, u32 first semantic index, u8 rows, u8 start row, u8 columns
// [3:0] | start column [5:4] | allocated [6], u8 semantic kind, u8 component type, u8
// interpolation, u8 dynamic mask and stream, u8 0), inputs first. A pixel shader's info + 0: u8
// depth output, u8 sample frequency.
bool read_psv0_signatures(std::span<const uint8_t> d, LiftInfo& out, std::string& error) {
  out.inputs.clear();
  out.outputs.clear();
  const uint32_t info_size = rd32(d, 0);
  if (info_size < 36) return true;  // version 0: no signatures
  out.depth_output = d.size() > 4 ? d[4] : 0;
  out.sample_frequency = d.size() > 5 ? d[5] : 0;
  const uint32_t n_in = d[4 + 28], n_out = d[4 + 29], n_pc = d[4 + 30];
  size_t at = 4 + static_cast<size_t>(info_size);
  const uint32_t resources = rd32(d, at);
  at += 4;
  if (resources) at += 4 + static_cast<size_t>(rd32(d, at)) * resources;
  const uint32_t strings = rd32(d, at);
  const size_t string_base = at + 4;
  at = string_base + strings;
  const uint32_t indices = rd32(d, at);
  const size_t index_base = at + 4;
  at = index_base + size_t{indices} * 4;
  if (n_in + n_out + n_pc == 0) return true;
  const uint32_t size = rd32(d, at);
  at += 4;
  if (size < 16 || at + size_t{size} * (n_in + n_out + n_pc) > d.size() || string_base + strings > d.size()) {
    error = "PSV0 signature elements past the part";
    return false;
  }
  for (uint32_t k = 0; k < n_in + n_out; ++k, at += size) {
    dxil::SigElement e;
    const uint32_t name = rd32(d, at), index = rd32(d, at + 4);
    const uint8_t rows = d[at + 8], start_row = d[at + 9], cols = d[at + 10], kind = d[at + 11];
    if (name < strings) {
      const char* s = reinterpret_cast<const char*>(d.data() + string_base + name);
      e.name.assign(s, strnlen(s, strings - name));
    }
    if (kind && e.name.empty()) {
      const char* sys = system_name(kind);
      if (!sys) {
        error = "PSV0 signature element of semantic kind " + std::to_string(kind);
        return false;
      }
      e.name = sys;
    }
    e.index = index < indices ? rd32(d, index_base + size_t{index} * 4) : 0;
    e.rows = rows;
    e.cols = cols & 15;
    const bool allocated = (cols >> 6) & 1;
    e.row = allocated ? start_row : -1;
    e.col = allocated ? static_cast<int8_t>((cols >> 4) & 3) : -1;
    e.kind = kind;
    e.comp = dxil_comp(d[at + 12]);
    e.interp = d[at + 13];
    (k < n_in ? out.inputs : out.outputs).push_back(e);
  }
  out.view_id_state.clear();
  // Then (a vertex or pixel shader that does not use SV_ViewID) the table of which inputs each
  // output depends on: for each of 4 x the input vectors, a bit per output scalar. It is DXIL's
  // dx.viewIdState as the validator wrote it (number of input scalars, of output scalars, then each
  // input scalar's mask): the console compiler reads it (which attribute an input gets: lab,
  // docs/notes/decompile-ps.md), so the lift gives it back.
  at += size_t{size} * n_pc;
  const uint8_t stage = d[4 + 24], uses_view_id = d[4 + 25], in_vectors = d[4 + 31], out_vectors = d[4 + 32];
  if ((stage == 0 || stage == 1) && !uses_view_id && in_vectors && out_vectors) {
    const uint32_t words = (out_vectors * 4u + 31) / 32;
    const auto scalars = [](const std::vector<dxil::SigElement>& els) {
      uint32_t n = 0;
      for (const dxil::SigElement& e : els) {
        if (e.row >= 0) n = std::max<uint32_t>(n, (static_cast<uint32_t>(e.row) + e.rows - 1) * 4 + e.col + e.cols);
      }
      return n;
    };
    const uint32_t n_in_scalars = scalars(out.inputs), n_out_scalars = scalars(out.outputs);
    if (words == 1 && n_in_scalars <= in_vectors * 4u && n_out_scalars <= 32 && at + size_t{in_vectors} * 4 * 4 <= d.size()) {
      out.view_id_state = {n_in_scalars, n_out_scalars};
      for (uint32_t k = 0; k < n_in_scalars; ++k) out.view_id_state.push_back(rd32(d, at + size_t{k} * 4));
    }
  }
  return true;
}

bool PsLift::patch_exports(const NativeProgram& p, std::vector<uint32_t>& code, std::string& error) {
  for (const NativeProgram::ExportPatch& patch : p.ps_patches) {
    if (size_t{patch.offset} + p.ps_patch_dwords > code.size()) {
      error = "an export patch past the code";
      return false;
    }
    const uint32_t* full = patch.code[9];
    bool any = false;
    for (uint32_t k = 0; k < p.ps_patch_dwords; ++k) any = any || full[k] != 0;
    if (!any) {
      error = "render target " + std::to_string(patch.mrt) + "'s export patch has no 32-bit form";
      return false;
    }
    std::memcpy(code.data() + patch.offset, full, p.ps_patch_dwords * 4);
  }
  return true;
}

std::vector<int> PsLift::export_formats(const NativeProgram& p, std::span<const uint32_t> code) {
  std::vector<int> out(8, -1);
  for (const NativeProgram::ExportPatch& patch : p.ps_patches) {
    if (size_t{patch.offset} + p.ps_patch_dwords > code.size()) continue;
    for (int slot = 0; slot < 10; ++slot) {
      if (std::memcmp(code.data() + patch.offset, patch.code[slot], p.ps_patch_dwords * 4) == 0) {
        out[patch.mrt] = slot;
        break;
      }
    }
  }
  return out;
}

bool PsLift::begin(const NativeProgram& p, const LiftInfo& info, dxil::Module& m, Vgprs& v, std::string& error) {
  p_ = &p;
  info_ = &info;
  m_ = &m;
  m.set_graphics(dxil::Stage::Pixel);
  m.set_view_id_state(info.view_id_state);
  if (info.inputs.empty() && info.outputs.empty() && !p.ps_inputs.empty()) {
    error = "a pixel program with inputs and no PSV0 signature";
    return false;
  }
  for (const dxil::SigElement& e : info.inputs) m.add_input(e);
  for (const dxil::SigElement& e : info.outputs) output_ids_.push_back(m.add_output(e));
  // Every input component loaded at the start, the last element first, as dxc's signature
  // lowering leaves them (lab: the console compiler's schedule, and so the code, follows this
  // order; docs/notes/decompile-ps.md). The ones the code does not read are dead.
  for (size_t id = info.inputs.size(); id-- > 0;) {
    const dxil::SigElement& e = info.inputs[id];
    if (e.row < 0) continue;
    for (uint32_t row = 0; row < e.rows; ++row) {
      for (uint32_t col = 0; col < e.cols; ++col) load(static_cast<uint32_t>(id), row, col);
    }
  }
  // The VGPRs the hardware fills, in SPI_PS_INPUT_ADDR's order.
  uint32_t r = 0;
  for (uint32_t bit = 0; bit < 16; ++bit) {
    if (!((p.ps_input_addr >> bit) & 1)) continue;
    for (uint32_t k = 0; k < kVgprs[bit] && r + k < v.size(); ++k) {
      Value x = kNone;
      if (bit < 7) {
        // (Of defined values: a loop's phi of the register, dead once v_interp took the
        // barycentrics, may keep it; read_beyond_phis.)
        x = m.xor_(m.u32(0), m.u32(next_tag_++));
        bary_[x] = {bit, k};
        stand_ins_.push_back(x);
      } else if (bit >= 8 && bit <= 11) {
        // SV_Position's x, y, z, w.
        for (size_t id = 0; id < info.inputs.size(); ++id) {
          if (info.inputs[id].kind == 3) x = m.bitcast(load(static_cast<uint32_t>(id), 0, bit - 8), m.i32());
        }
        if (x == kNone) {
          // The hardware gives it, the signature does not: something reads it the lifter does
          // not know yet.
          x = m.xor_(m.undef(m.i32()), m.u32(next_tag_++));
          stand_ins_.push_back(x);
        }
      } else if (bit == 12) {
        // Front face: SV_IsFrontFace (a u32, nonzero for a front face; the lab: dxc's `icmp eq
        // %ff, 0` is v_cmp_eq_u32 0 of the register).
        for (size_t id = 0; id < info.inputs.size(); ++id) {
          if (info.inputs[id].kind == 13 && info.inputs[id].comp == 5) x = load(static_cast<uint32_t>(id), 0, 0);
        }
        if (x == kNone) {
          x = m.xor_(m.undef(m.i32()), m.u32(next_tag_++));
          stand_ins_.push_back(x);
          system_[x] = bit;
        }
      } else {
        // Ancillary (its fields: system_field), coverage, fixed-point position, line stipple:
        // stand-ins.
        x = m.xor_(m.undef(m.i32()), m.u32(next_tag_++));
        stand_ins_.push_back(x);
        system_[x] = bit;
      }
      v[r + k] = x;
    }
    r += kVgprs[bit];
  }
  return true;
}

void PsLift::joined(Value phi, const std::vector<Value>& incoming) {
  const Bary* one = nullptr;
  for (const Value x : incoming) {
    const auto it = bary_.find(x);
    if (it == bary_.end()) continue;
    if (one && (one->bit != it->second.bit || one->part != it->second.part)) return;
    one = &it->second;
  }
  if (one) bary_[phi] = *one;
}

Value PsLift::system_field(Value reg, uint32_t offset, uint32_t width) {
  const auto it = system_.find(reg);
  if (it == system_.end()) return kNone;
  dxil::Module& m = *m_;
  // The ancillary (RDNA 2's SPI_PS_INPUT_ADDR bit 13): bits 8-11 the sample index (the lab: dxc's
  // dx.op.sampleIndex is v_bfe_u32 of it, 8, 4).
  if (it->second == 13 && offset == 8 && width == 4) return m.dx_call(90, "sampleIndex", m.i32(), m.i32(), {}, dxil::Attr::ReadNone, {});
  return kNone;
}

Value PsLift::load(uint32_t id, uint32_t row, uint32_t col) {
  dxil::Module& m = *m_;
  const auto key = std::array<uint32_t, 3>{id, row, col};
  if (const auto it = loads_.find(key); it != loads_.end()) return it->second;
  const dxil::SigElement& e = info_->inputs[id];
  const dxil::Type t = e.comp == 9 ? m.f32() : e.comp == 8 ? m.f16() : e.comp == 1 ? m.i1() : m.i32();
  return loads_[key] = m.dx_call(4, "loadInput", t, t, {m.i32(), m.i32(), m.i8(), m.i32()}, dxil::Attr::ReadNone,
                                 {m.u32(id), m.u32(row), m.u8(static_cast<uint8_t>(col)), m.undef(m.i32())});
}

// The record's input that attribute `attr` (v_interp's ATTR) is.
const NativeProgram::PsInput* PsLift::input_of(uint32_t attr, std::string& error) const {
  for (const NativeProgram::PsInput& x : p_->ps_inputs) {
    if (x.attr == attr) return &x;
  }
  error = "v_interp of attribute " + std::to_string(attr) + " the program's inputs do not list";
  return nullptr;
}

bool PsLift::element_at(uint32_t reg, uint32_t comp, uint32_t& id, uint32_t& row, uint32_t& col, std::string& error) const {
  for (size_t k = 0; k < info_->inputs.size(); ++k) {
    const dxil::SigElement& e = info_->inputs[k];
    if (e.row < 0 || reg < static_cast<uint32_t>(e.row) || reg >= static_cast<uint32_t>(e.row) + e.rows) continue;
    if (comp < static_cast<uint32_t>(e.col) || comp >= static_cast<uint32_t>(e.col) + e.cols) continue;
    id = static_cast<uint32_t>(k);
    row = reg - static_cast<uint32_t>(e.row);
    col = comp - static_cast<uint32_t>(e.col);
    return true;
  }
  error = "register " + std::to_string(reg) + " component " + std::to_string(comp) + " is no signature element";
  return false;
}

// Attribute `attr`'s channel `chan` (ATTRCHAN): the element in the attribute's register holding it.
bool PsLift::element_of(uint32_t attr, uint32_t chan, uint32_t& id, uint32_t& row, uint32_t& col, std::string& error) const {
  const NativeProgram::PsInput* in = input_of(attr, error);
  if (!in) return false;
  if (in->flags & 0x18) {
    error = "v_interp_*_f32 of a 16-bit attribute";
    return false;
  }
  return element_at(in->reg, chan, id, row, col, error);
}

// 16-bit attributes (the record's input flags: 8 fp16, 0x10 two halves a dword). One a dword: half
// 2c is register `reg`'s component c. Two a dword: the parameter packs the 16-bit elements of
// two registers (`reg`, `reg2`), each element in whole dwords, two components a dword, low half
// first: the first element of the first register from dword 0, then the first element of the
// second; an element behind another in its register (packed into its free columns) follows in
// the first packed parameter, in register order, that has whole dwords left. A packed input whose
// second register the record does not give (reg2 = reg) takes the next 16-bit register no input
// names. The rule as lobomfz--victory-xmem documents and checked it on the title's pedestrian
// shaders (crates\victory-shader\src\emit\lower.rs, packed_layout, half_input_partners).
bool PsLift::half_of(const NativeProgram::PsInput& in, uint32_t h, uint32_t& reg, uint32_t& comp, std::string& error) const {
  if (!(in.flags & 0x10)) {
    if (h & 1) return error = "the high half of a 16-bit attribute packed one a dword", false;
    reg = in.reg;
    comp = h / 2;
    return true;
  }
  const auto& els = info_->inputs;
  const auto of_row = [&](uint32_t r) {
    std::vector<const dxil::SigElement*> out;
    for (const dxil::SigElement& e : els) {
      if (e.row == static_cast<int32_t>(r)) out.push_back(&e);
    }
    std::sort(out.begin(), out.end(), [](const dxil::SigElement* a, const dxil::SigElement* b) { return a->col < b->col; });
    return out;
  };
  const auto& inputs = p_->ps_inputs;
  const auto named = [&](uint32_t r) {
    for (const NativeProgram::PsInput& x : inputs) {
      if (x.reg == r || ((x.flags & 0x18) == 0x18 && x.reg2 != x.reg && x.reg2 == r)) return true;
    }
    return false;
  };
  // Free 16-bit rows (no input names them), for packed inputs the record gives one row of.
  std::vector<uint32_t> free;
  for (const dxil::SigElement& e : els) {
    if (e.comp == 8 && e.kind == 0 && e.row >= 0 && !named(static_cast<uint32_t>(e.row))) free.push_back(static_cast<uint32_t>(e.row));
  }
  std::sort(free.begin(), free.end());
  free.erase(std::unique(free.begin(), free.end()), free.end());
  std::vector<std::pair<uint32_t, int32_t>> packs;  // (first row, second row or -1)
  for (const NativeProgram::PsInput& x : inputs) {
    if ((x.flags & 0x18) == 0x18) packs.push_back({x.reg, x.reg2 != x.reg ? static_cast<int32_t>(x.reg2) : -2});
  }
  std::sort(packs.begin(), packs.end());
  packs.erase(std::unique(packs.begin(), packs.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), packs.end());
  for (auto& [a, b] : packs) {
    if (b != -2) continue;
    b = -1;
    for (size_t k = 0; k < free.size(); ++k) {
      if (free[k] > a) {
        b = static_cast<int32_t>(free[k]);
        free.erase(free.begin() + static_cast<std::ptrdiff_t>(k));
        break;
      }
    }
  }
  struct Placed {
    uint32_t dword, reg, col, cols;
  };
  struct Param {
    uint32_t first, used = 0;
    std::vector<Placed> placed;
  };
  std::vector<Param> layout;
  std::vector<std::array<uint32_t, 3>> behind;  // (row, column, columns)
  for (const auto& [a, b] : packs) {
    Param prm{a};
    if (!of_row(a).empty()) {
      for (const int32_t r : {static_cast<int32_t>(a), b}) {
        if (r < 0) continue;
        const auto of = of_row(static_cast<uint32_t>(r));
        if (of.empty()) continue;
        prm.placed.push_back({prm.used, static_cast<uint32_t>(r), static_cast<uint32_t>(of[0]->col), of[0]->cols});
        prm.used += (of[0]->cols + 1u) / 2;
        for (size_t k = 1; k < of.size(); ++k) behind.push_back({static_cast<uint32_t>(r), static_cast<uint32_t>(of[k]->col), of[k]->cols});
      }
    }
    layout.push_back(prm);
  }
  std::sort(behind.begin(), behind.end());
  for (const auto& [r, col, cols] : behind) {
    const uint32_t need = (cols + 1) / 2;
    for (Param& prm : layout) {
      if (prm.used + need > 4) continue;
      prm.placed.push_back({prm.used, r, col, cols});
      prm.used += need;
      break;
    }
  }
  for (const Param& prm : layout) {
    if (prm.first != in.reg) continue;
    for (const Placed& pl : prm.placed) {
      if (h < 2 * pl.dword || h - 2 * pl.dword >= pl.cols) continue;
      reg = pl.reg;
      comp = pl.col + (h - 2 * pl.dword);
      return true;
    }
  }
  return error = "a packed 16-bit attribute's half no element holds", false;
}

bool PsLift::interp_check(uint32_t id, const Bary& b, std::string& error) const {
  const dxil::SigElement& e = info_->inputs[id];
  if (e.interp != kInterp[b.bit]) {
    return error = "an element interpolated as mode " + std::to_string(e.interp) + " read with barycentrics " + std::to_string(b.bit), false;
  }
  return true;
}

bool PsLift::interp_vop3(const rd::Instruction& x, std::string_view name, Vgprs& v, Value& out, bool& half, std::string& error) {
  dxil::Module& m = *m_;
  half = false;
  if (x.field(Field::ABS) || x.field(Field::NEG) || x.field(Field::CLAMP) || x.field(Field::OMOD)) {
    return error = std::string(name) + " with modifiers", false;
  }
  const uint32_t sel = x.field(Field::SRC0), bsrc = x.field(Field::SRC1);
  const uint32_t attr = sel & 63, chan = (sel >> 6) & 3, high = (sel >> 8) & 1;
  if (bsrc < 256) return error = std::string(name) + " with scalar barycentrics", false;
  const auto b = bary_.find(v[bsrc - 256]);
  if (b == bary_.end()) return error = std::string(name) + " with barycentrics the hardware did not give", false;
  if (name == "v_interp_p1ll_f16") {
    if (b->second.part != 0 || x.field(Field::OP_SEL)) return error = "v_interp_p1ll_f16 of a j barycentric or with op_sel", false;
    const Value t = m.xor_(m.undef(m.i32()), m.u32(next_tag_++));
    partial_[t] = {attr, chan + 4 * high, b->second.bit};
    stand_ins_.push_back(t);
    out = t;
    return true;
  }
  if (name == "v_interp_p2_f16") {
    const uint32_t s2 = x.field(Field::SRC2);
    const auto q = s2 >= 256 ? partial_.find(v[s2 - 256]) : partial_.end();
    if (b->second.part != 1 || q == partial_.end() || q->second.attr != attr || q->second.chan != chan + 4 * high ||
        q->second.bit != b->second.bit) {
      return error = "v_interp_p2_f16 not after its p1ll", false;
    }
    if (x.field(Field::OP_SEL) & 8) return error = "v_interp_p2_f16 into a high half", false;
    const NativeProgram::PsInput* in = input_of(attr, error);
    if (!in) return false;
    if (!(in->flags & 8)) return error = "a 16-bit interpolation of a 32-bit attribute", false;
    uint32_t reg = 0, comp = 0, id = 0, row = 0, col = 0;
    if (!half_of(*in, 2 * chan + high, reg, comp, error) || !element_at(reg, comp, id, row, col, error) || !interp_check(id, b->second, error)) {
      return false;
    }
    if (info_->inputs[id].comp != 8) return error = "a packed 16-bit attribute's half in a 32-bit element", false;
    out = load(id, row, col);
    half = true;
    return true;
  }
  return error = std::string(name) + " (not yet)", false;
}

bool PsLift::mov_halves(const rd::Instruction& x, Value& lo, Value& hi, bool& is16, std::string& error) {
  is16 = false;
  const NativeProgram::PsInput* in = input_of(x.field(Field::ATTR), error);
  if (!in) return false;
  if (!(in->flags & 0x18)) return true;
  is16 = true;
  if (x.field(Field::VSRC) != 2) return error = "v_interp_mov_f32 of P1" + std::to_string(x.field(Field::VSRC)) + " of a 16-bit attribute (not yet)", false;
  const uint32_t chan = x.field(Field::ATTRCHAN);
  Value out[2] = {kNone, kNone};
  for (uint32_t k = 0; k < 2; ++k) {
    // Halves 2c and 2c + 1 of the attribute (one a dword: the high half is no element's).
    uint32_t reg = 0, comp = 0, id = 0, row = 0, col = 0;
    std::string why;
    if (!half_of(*in, 2 * chan + k, reg, comp, why) || !element_at(reg, comp, id, row, col, why)) {
      if (k == 0) return error = why, false;
      continue;
    }
    const dxil::SigElement& e = info_->inputs[id];
    if (e.comp != 8) return error = "a 16-bit attribute's half in a 32-bit element", false;
    if (e.interp != 1) return error = "v_interp_mov_f32 of an interpolated 16-bit element", false;
    out[k] = load(id, row, col);
  }
  lo = out[0];
  hi = out[1];
  return true;
}

bool PsLift::interp(const rd::Instruction& x, std::string_view name, Vgprs& v, std::string& error) {
  dxil::Module& m = *m_;
  const uint32_t vd = x.field(Field::VDST), src = x.field(Field::VSRC);
  const uint32_t attr = x.field(Field::ATTR), chan = x.field(Field::ATTRCHAN);
  uint32_t id = 0, row = 0, col = 0;
  if (!element_of(attr, chan, id, row, col, error)) return false;
  const dxil::SigElement& e = info_->inputs[id];
  const auto as_i32 = [&](Value a) { return m.type_of(a) == m.i32() ? a : m.type_of(a) == m.i1() ? m.cast(dxil::Cast::ZExt, a, m.i32()) : m.bitcast(a, m.i32()); };
  if (name == "v_interp_mov_f32") {
    // P0 (2): the provoking vertex's value, nointerpolation. P10 / P20 (0, 1): a vertex's
    // difference, for hand-made interpolation (GetAttributeAtVertex): not yet.
    if (src != 2) return error = "v_interp_mov_f32 of P1" + std::to_string(src) + " (not yet)", false;
    if (e.interp != 1) return error = "v_interp_mov_f32 of an interpolated element", false;
    v[vd] = as_i32(load(id, row, col));
    return true;
  }
  const auto b = bary_.find(v[src]);
  if (b == bary_.end()) return error = std::string(name) + " with barycentrics the hardware did not give", false;
  if (name == "v_interp_p1_f32") {
    if (b->second.part != 0) return error = "v_interp_p1_f32 of a j barycentric", false;
    const Value t = m.xor_(m.undef(m.i32()), m.u32(next_tag_++));
    partial_[t] = {attr, chan, b->second.bit};
    stand_ins_.push_back(t);
    v[vd] = t;
    return true;
  }
  if (name == "v_interp_p2_f32") {
    const auto q = partial_.find(v[vd]);
    if (b->second.part != 1 || q == partial_.end() || q->second.attr != attr || q->second.chan != chan || q->second.bit != b->second.bit) {
      return error = "v_interp_p2_f32 not after its p1", false;
    }
    if (!interp_check(id, b->second, error)) return false;
    v[vd] = as_i32(load(id, row, col));
    return true;
  }
  return error = std::string(name) + " (not yet)", false;
}

bool PsLift::exp(const rd::Instruction& x, Vgprs& v, std::string& error) {
  dxil::Module& m = *m_;
  const uint32_t tgt = x.field(Field::TGT), en = x.field(Field::EN), compr = x.field(Field::COMPR);
  const uint32_t src[4] = {x.field(Field::VSRC0), x.field(Field::VSRC1), x.field(Field::VSRC2), x.field(Field::VSRC3)};
  if (tgt == 9) return true;  // null: the program exports nothing (the hardware wants one export)
  if (compr) return error = "a 16-bit export to target " + std::to_string(tgt) + " after the 32-bit patch", false;
  const auto store = [&](uint32_t id, uint32_t col, uint32_t reg) {
    const Value a = v[reg];
    if (a == kNone) return error = "v" + std::to_string(reg) + " exported before written", false;
    const dxil::SigElement& e = info_->outputs[id];
    const Value val = is_float_comp(e.comp) ? m.bitcast(a, m.f32()) : a;
    m.dx_call(5, "storeOutput", m.type_of(val), m.void_type(), {m.i32(), m.i32(), m.i8(), m.type_of(val)}, dxil::Attr::None,
              {m.u32(output_ids_[id]), m.u32(0), m.u8(static_cast<uint8_t>(col)), val});
    return true;
  };
  if (tgt < 8) {
    // The hardware's targets are the declared ones compacted: mrt N is the N-th SV_Target by index
    // (020de16a: SV_Target0, 2, 4 export to mrt0, 1, 2).
    std::vector<std::pair<uint32_t, size_t>> targets;
    for (size_t id = 0; id < info_->outputs.size(); ++id) {
      if (info_->outputs[id].kind == 16) targets.push_back({info_->outputs[id].index, id});
    }
    std::sort(targets.begin(), targets.end());
    for (size_t id = 0; id < info_->outputs.size(); ++id) {
      const dxil::SigElement& e = info_->outputs[id];
      if (e.kind != 16 || tgt >= targets.size() || targets[tgt].second != id) continue;
      for (uint32_t k = 0; k < e.cols; ++k) {
        if (!((en >> k) & 1)) continue;  // a component the program never writes
        if (!store(static_cast<uint32_t>(id), k, src[k])) return false;
      }
      return true;
    }
    return error = "an export to render target " + std::to_string(tgt) + " the signature does not declare", false;
  }
  if (tgt == 8) {
    // MRTZ: depth (x), stencil reference (y), the sample mask (z).
    static const uint8_t kinds[3][3] = {{17, 18, 19}, {20, 20, 20}, {14, 14, 14}};
    for (uint32_t k = 0; k < 3; ++k) {
      if (!((en >> k) & 1)) continue;
      bool found = false;
      for (size_t id = 0; id < info_->outputs.size() && !found; ++id) {
        const uint8_t kind = info_->outputs[id].kind;
        if (kind != kinds[k][0] && kind != kinds[k][1] && kind != kinds[k][2]) continue;
        if (!store(static_cast<uint32_t>(id), 0, src[k])) return false;
        found = true;
      }
      if (!found) return error = "exp mrtz component " + std::to_string(k) + " the signature does not declare", false;
    }
    if ((en >> 3) & 1) return error = "exp mrtz alpha (alpha to coverage)", false;
    return true;
  }
  return error = "exp to target " + std::to_string(tgt) + " in a pixel program", false;
}

// Whether x is read by an instruction other than phis (through phis: the web of phis it is in).
bool PsLift::read_beyond_phis(const dxil::Module& m, Value x) {
  std::vector<Value> of_inst(m.inst_count(), kNone);
  for (Value r = 0; r < m.value_count(); ++r) {
    if (m.value(r).kind == dxil::ValueKind::Inst && m.value(r).bits < of_inst.size()) of_inst[m.value(r).bits] = r;
  }
  std::vector<Value> work{x};
  std::set<Value> seen{x};
  for (size_t w = 0; w < work.size(); ++w) {
    for (uint32_t i = 0; i < m.inst_count(); ++i) {
      const dxil::Inst& in = m.inst(i);
      if (in.op == dxil::Op::Read || in.op == dxil::Op::Write) continue;  // variables: gone in finish()
      if (std::find(in.ops.begin(), in.ops.end(), work[w]) == in.ops.end()) continue;
      if (in.op != dxil::Op::Phi || of_inst[i] == kNone) return true;
      if (seen.insert(of_inst[i]).second) work.push_back(of_inst[i]);
    }
  }
  return false;
}

bool PsLift::stand_ins_gone(const dxil::Module& m, std::string& error) const {
  for (const Value x : stand_ins_) {
    if (m.resolve(x) != x) continue;
    if (bary_.count(x)) {
      // (Kept only by phis nothing else reads: a loop's phis of a register the hardware's
      // barycentrics entered, all of its reads aliased to them.)
      if (!read_beyond_phis(m, x)) continue;
      error = "barycentrics read other than by v_interp";
    }
    else if (partial_.count(x)) error = "v_interp_p1_f32 without its p2";
    else if (const auto it = system_.find(x); it != system_.end()) {
      static const char* const kNames[16] = {"", "", "", "", "", "", "", "line stipple", "", "", "", "", "front face", "ancillary (sample index)",
                                             "sample coverage", "fixed-point position"};
      error = std::string("a pixel system value read: ") + kNames[it->second] + " (not lifted yet)";
    } else {
      error = "SV_Position read where the signature has none";
    }
    return false;
  }
  return true;
}

bool partner_vs(const LiftInfo& info, LiftForm form, dxil::Module& m, std::string& error) {
  m = dxil::Module();
  m.set_graphics(dxil::Stage::Vertex);
  if (form == LiftForm::Console) m.set_triple("dxil-ms-xb2");
  dxil::SigElement vid;
  vid.name = "SV_VertexID";
  vid.comp = 5;
  vid.kind = 1;
  vid.cols = 1;
  const uint32_t in = m.add_input(vid);
  const Value id = m.dx_call(4, "loadInput", m.i32(), m.i32(), {m.i32(), m.i32(), m.i8(), m.i32()}, dxil::Attr::ReadNone,
                             {m.u32(in), m.u32(0), m.u8(0), m.undef(m.i32())});
  // The system values the rasterizer gives a pixel shader (primitive id, sample index, front face,
  // coverage, inner coverage, view id, barycentrics, shading rate): no vertex output.
  const auto made_by_rasterizer = [](uint8_t kind) {
    return kind == 10 || kind == 12 || kind == 13 || kind == 14 || kind == 15 || kind == 27 || kind == 28 || kind == 29;
  };
  struct Out {
    uint32_t id;
    dxil::SigElement e;
  };
  std::vector<Out> outs;
  int32_t last_row = -1;
  bool position = false;
  for (const dxil::SigElement& e : info.inputs) {
    if (made_by_rasterizer(e.kind)) continue;
    if (e.row < 0) return error = "a partner vertex output for the unpacked input " + e.name, false;
    if (e.kind == 3) position = true;
    last_row = std::max<int32_t>(last_row, e.row + static_cast<int32_t>(e.rows) - 1);
    outs.push_back({m.add_output(e), e});
  }
  if (!position) {
    dxil::SigElement pos;
    pos.name = "SV_Position";
    pos.kind = 3;
    pos.interp = 4;
    pos.row = last_row + 1;
    outs.push_back({m.add_output(pos), pos});
  }
  // Every component a value of its own (the vertex id plus its number), so the compiler keeps
  // each output's parameter export apart (equal values would share one and move the pixel
  // program's attributes).
  uint32_t k = 0;
  for (const Out& o : outs) {
    const dxil::SigElement& e = o.e;
    for (uint32_t r = 0; r < e.rows; ++r) {
      for (uint32_t c = 0; c < e.cols; ++c) {
        const Value n = m.bin(dxil::Bin::Add, id, m.u32(k++));
        Value val = kNone;
        switch (e.comp) {
          case 9: val = m.cast(dxil::Cast::UiToFp, n, m.f32()); break;
          case 8: val = m.cast(dxil::Cast::UiToFp, n, m.f16()); break;
          case 4:
          case 5: val = n; break;
          case 2:
          case 3: val = m.cast(dxil::Cast::Trunc, n, m.i16()); break;
          default: return error = "a partner vertex output of component type " + std::to_string(e.comp), false;
        }
        const dxil::Type t = m.type_of(val);
        m.dx_call(5, "storeOutput", t, m.void_type(), {m.i32(), m.i32(), m.i8(), t}, dxil::Attr::None,
                  {m.u32(o.id), m.u32(r), m.u8(static_cast<uint8_t>(c)), val});
      }
    }
  }
  // SV_VertexID feeds every output (dx.viewIdState, as dxc writes it).
  uint32_t out_scalars = 0;
  for (const Out& o : outs) out_scalars = std::max<uint32_t>(out_scalars, (static_cast<uint32_t>(o.e.row) + o.e.rows - 1) * 4 + o.e.col + o.e.cols);
  if (out_scalars <= 32) {
    uint32_t mask = 0;
    for (const Out& o : outs) {
      for (uint32_t r = 0; r < o.e.rows; ++r) {
        for (uint32_t c = 0; c < o.e.cols; ++c) mask |= 1u << ((o.e.row + r) * 4 + o.e.col + c);
      }
    }
    m.set_view_id_state({1, out_scalars, mask});
  }
  m.ret();
  return true;
}

std::string rtv_formats(const NativeProgram& p, std::span<const uint32_t> code, const LiftInfo& info) {
  // The patch slots' formats (NativeProgram::ExportPatch): ZERO, 32_R, 32_GR, 32_AR, FP16_ABGR,
  // UNORM16, SNORM16, UINT16, SINT16, 32_ABGR as DXGI formats that export so (0: none fits).
  static const uint32_t kFormat[10] = {0, 41, 16, 41, 10, 11, 13, 12, 14, 2};
  std::vector<uint32_t> targets;
  for (const dxil::SigElement& e : info.outputs) {
    if (e.kind == 16) targets.push_back(e.index);
  }
  if (targets.empty()) return {};
  std::sort(targets.begin(), targets.end());
  const std::vector<int> slots = PsLift::export_formats(p, code);
  std::vector<uint32_t> formats(targets.back() + 1, 0);
  for (size_t n = 0; n < targets.size() && n < slots.size(); ++n) {
    formats[targets[n]] = slots[n] >= 0 ? kFormat[slots[n]] : 10;  // (unpatched: dxc's default, FP16)
  }
  std::string out;
  for (const uint32_t f : formats) out += (out.empty() ? "" : ",") + std::to_string(f);
  return out;
}

}  // namespace am::shader

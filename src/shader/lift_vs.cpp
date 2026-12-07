#include "shader/lift_vs.h"

#include <algorithm>
#include <cstring>
#include <optional>

#include "shader/container.h"

namespace am::shader {
namespace {

uint32_t u32(std::span<const uint8_t> d, size_t at) {
  uint32_t v = 0;
  if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4);
  return v;
}

// ISG1 / OSG1: count, 8 (the elements' offset), then 32-byte elements: stream, name offset (from
// the part's start), semantic index, system value, component type, register, mask, precision.
std::vector<LiftSig> read_signature(const Part* part) {
  std::vector<LiftSig> out;
  if (!part) return out;
  const std::span<const uint8_t> d = part->data;
  const uint32_t count = u32(d, 0);
  for (uint32_t k = 0; k < count && k < 128; ++k) {
    const size_t at = 8 + size_t{k} * 32;
    if (at + 32 > d.size()) break;
    LiftSig e;
    for (size_t i = u32(d, at + 4); i < d.size() && d[i]; ++i) e.name += static_cast<char>(d[i]);
    e.index = u32(d, at + 8);
    e.system_value = u32(d, at + 12);
    e.type = u32(d, at + 16);
    e.reg = u32(d, at + 20);
    e.mask = u32(d, at + 24) & 0xF;
    e.precision = u32(d, at + 28);
    out.push_back(e);
  }
  return out;
}

// D3D_NAME to DXIL's semantic kind.
bool semantic_kind(uint32_t system_value, uint8_t& kind) {
  switch (system_value) {
    case 0: kind = 0; return true;   // arbitrary
    case 1: kind = 3; return true;   // SV_Position
    case 2: kind = 6; return true;   // SV_ClipDistance
    case 3: kind = 7; return true;   // SV_CullDistance
    case 4: kind = 4; return true;   // SV_RenderTargetArrayIndex
    case 5: kind = 5; return true;   // SV_ViewportArrayIndex
    case 6: kind = 1; return true;   // SV_VertexID
    case 7: kind = 10; return true;  // SV_PrimitiveID
    case 8: kind = 2; return true;   // SV_InstanceID
    default: return false;
  }
}

// DXIL's component type: 5 u32, 4 i32, 9 f32, 8 f16, 3 u16, 2 i16. The signature's types: 1
// uint, 2 sint, 3 float, 4 uint16, 5 sint16, 6 float16 (the game's 16-bit outputs: native halves,
// -enable-16bit-types; min16float is float16 with precision 1; the lab: the same code).
bool component_type(const LiftSig& e, uint8_t& comp) {
  if (e.type == 6 && (e.precision == 0 || e.precision == 1)) {
    comp = 8;
  } else if (e.type == 4 && (e.precision == 0 || e.precision == 5)) {
    comp = 3;
  } else if (e.type == 5 && (e.precision == 0 || e.precision == 4)) {
    comp = 2;
  } else if (e.precision == 0) {
    comp = e.type == 1 ? 5 : e.type == 2 ? 4 : e.type == 3 ? 9 : 0;
  } else if (e.precision == 1 && e.type == 3) {
    comp = 8;
  } else if (e.precision == 4 && e.type == 2) {
    comp = 2;
  } else if (e.precision == 5 && e.type == 1) {
    comp = 3;
  } else {
    comp = 0;
  }
  return comp != 0;
}

bool is_float(uint8_t comp) { return comp == 9 || comp == 8; }
bool is_16(uint8_t comp) { return comp == 8 || comp == 3 || comp == 2; }

bool element(const LiftSig& s, bool input, bool constant, dxil::SigElement& e, std::string& error) {
  e.name = s.name;
  e.index = s.index;
  if (!component_type(s, e.comp)) {
    error = "signature element " + s.name + " of type " + std::to_string(s.type) + ", precision " + std::to_string(s.precision);
    return false;
  }
  if (!semantic_kind(s.system_value, e.kind)) {
    error = "signature element " + s.name + ": system value " + std::to_string(s.system_value);
    return false;
  }
  if (!s.mask) {
    error = "signature element " + s.name + " with no components";
    return false;
  }
  uint32_t lo = 0, hi = 3;
  while (!((s.mask >> lo) & 1u)) ++lo;
  while (!((s.mask >> hi) & 1u)) --hi;
  e.rows = 1;
  e.cols = static_cast<uint8_t>(hi - lo + 1);
  e.row = static_cast<int32_t>(s.reg);
  e.col = static_cast<int8_t>(lo);
  // Interpolation as DXC writes a VS's: none for inputs; outputs linear (2), integers constant
  // (1), SV_Position linear without perspective (4). DXC packs only elements of one mode into a
  // register: a float beside an integer is constant too (`constant`).
  e.interp = input ? 0 : e.kind == 3 ? 4 : is_float(e.comp) && !constant ? 2 : 1;
  return true;
}

}  // namespace

bool read_vs_io(std::span<const uint8_t> container, std::span<const uint8_t> record, LiftVsIo& out, std::string& error) {
  std::string why;
  const std::optional<Container> c = parse_container(container, why);
  if (!c) {
    error = why;
    return false;
  }
  out.inputs = read_signature(c->find("ISG1"));
  out.outputs = read_signature(c->find("OSG1"));
  out.attrs.clear();
  for (size_t at = 0x78; at + 5 <= record.size() && out.attrs.size() < 32; at += 5) {
    const uint8_t type = record[at];
    if (!type) break;
    out.attrs.push_back({type, record[at + 1], record[at + 2], record[at + 3], static_cast<uint32_t>(record[at + 4]) + 1});
  }
  out.table.clear();
  for (size_t at = 0x11c; at + 6 <= record.size() && out.table.size() < 32 && record[at]; at += 6) {
    out.table.push_back({record[at + 1], record[at + 2], (record[at + 5] & 2) != 0});
  }
  return true;
}

bool LiftVsIo::packed() const {
  return std::any_of(table.begin(), table.end(), [](const Out& o) { return o.packed; });
}

bool vs_declare(dxil::Module& m, const LiftVsIo& io, VsLift& out, std::string& error) {
  out = {};
  for (const LiftSig& s : io.inputs) {
    dxil::SigElement e;
    if (!element(s, true, false, e, error)) return false;
    out.in_id.push_back(m.add_input(e));
  }
  std::vector<uint32_t> regs;  // the registers parameters hold: every output's but SV_Position's
  for (const LiftSig& s : io.outputs) {
    if (io.drop.size() > out.out_id.size() && io.drop[out.out_id.size()]) {
      out.out_id.push_back(kDropped);
      if (s.system_value != 1 && std::find(regs.begin(), regs.end(), s.reg) == regs.end()) regs.push_back(s.reg);
      continue;
    }
    bool constant = false;
    for (const LiftSig& o : io.outputs) {
      uint8_t comp = 0;
      if (o.reg == s.reg && o.system_value != 1 && s.system_value != 1 && component_type(o, comp) && !is_float(comp)) constant = true;
    }
    dxil::SigElement e;
    if (!element(s, false, constant, e, error)) return false;
    out.out_id.push_back(m.add_output(e));
    if (s.system_value != 1 && std::find(regs.begin(), regs.end(), s.reg) == regs.end()) regs.push_back(s.reg);
  }
  std::sort(regs.begin(), regs.end());
  if (!io.packed()) {
    for (const uint32_t r : regs) out.params.push_back({{r}, {0}, false});
    return true;
  }
  // Packed: the record's table names each parameter's (first) register; a register it does not
  // name is the second half of the nearest packed parameter before it with room (lab: pairs in
  // register order, of the same interpolation; the first register's dwords, then the second's).
  const auto dwords = [&](uint32_t reg) {
    uint32_t mask = 0;
    for (const LiftSig& s : io.outputs) {
      if (s.reg == reg && s.system_value != 1) mask |= s.mask;
    }
    uint32_t hi = 0;
    for (uint32_t c = 0; c < 4; ++c) {
      if ((mask >> c) & 1u) hi = c;
    }
    return hi / 2 + 1;  // two halves to a dword
  };
  for (const LiftVsIo::Out& o : io.table) {
    if (o.param >= 32) {
      error = "an output table's parameter " + std::to_string(o.param);
      return false;
    }
    if (out.params.size() <= o.param) out.params.resize(o.param + 1);
    out.params[o.param] = {{o.reg}, {0}, o.packed};
  }
  for (const uint32_t r : regs) {
    if (std::any_of(io.table.begin(), io.table.end(), [&](const LiftVsIo::Out& o) { return o.reg == r; })) continue;
    VsLift::Param* to = nullptr;
    for (VsLift::Param& p : out.params) {
      if (p.packed && p.regs.size() == 1 && p.regs[0] < r && (!to || p.regs[0] > to->regs[0])) to = &p;
    }
    if (!to) {
      error = "output register " + std::to_string(r) + " in no parameter";
      return false;
    }
    to->dword.push_back(dwords(to->regs[0]));
    to->regs.push_back(r);
  }
  return true;
}

bool vs_inputs(dxil::Module& m, const LiftVsIo& io, const VsLift& vs, dxil::Value* v, std::string& error, uint32_t vertex_id_vgpr,
               uint32_t instance_id_vgpr) {
  // Each input register's components: the VGPR the fetch shader or the hardware puts them in.
  struct Slot {
    size_t element;
    uint32_t col, vgpr;
  };
  std::vector<Slot> slots;
  for (size_t k = 0; k < io.inputs.size(); ++k) {
    const LiftSig& s = io.inputs[k];
    if (s.system_value == 6) {
      slots.push_back({k, 0, vertex_id_vgpr});  // SV_VertexID: v0 (a merged ES: v5)
    } else if (s.system_value == 8) {
      slots.push_back({k, 0, instance_id_vgpr});  // SV_InstanceID: v3 (a merged ES: v8)
    } else if (s.system_value) {
      error = "vertex input system value " + std::to_string(s.system_value);
      return false;
    }
  }
  for (const LiftVsIo::Attr& a : io.attrs) {
    if (a.type != 6) {
      error = "vertex attribute type " + std::to_string(a.type) + " (16-bit inputs?)";
      return false;
    }
    for (uint32_t c = 0; c < a.comps && c < 4; ++c) {
      size_t found = io.inputs.size();
      for (size_t k = 0; k < io.inputs.size(); ++k) {
        const LiftSig& s = io.inputs[k];
        if (s.reg == a.reg && s.system_value == 0 && ((s.mask >> c) & 1u)) found = k;
      }
      if (found == io.inputs.size()) continue;  // a component no element has
      if (a.vgpr + c >= 256) {
        error = "vertex attribute past the VGPRs";
        return false;
      }
      slots.push_back({found, c, a.vgpr + c});
    }
  }
  // DXC's order: the last row first, each row's components in order.
  std::stable_sort(slots.begin(), slots.end(), [&](const Slot& x, const Slot& y) {
    const uint32_t rx = io.inputs[x.element].reg, ry = io.inputs[y.element].reg;
    return rx != ry ? rx > ry : x.col < y.col;
  });
  for (const Slot& sl : slots) {
    const LiftSig& s = io.inputs[sl.element];
    uint8_t comp = 0;
    component_type(s, comp);
    if (is_16(comp)) {
      error = "a 16-bit vertex input (" + s.name + ")";
      return false;
    }
    uint32_t lo = 0;
    while (!((s.mask >> lo) & 1u)) ++lo;
    const dxil::Value x = m.load_input(vs.in_id[sl.element], static_cast<uint8_t>(sl.col - lo), comp == 9);
    v[sl.vgpr] = comp == 9 ? m.bitcast(x, m.i32()) : x;
  }
  return true;
}

bool vs_export(dxil::Module& m, const LiftVsIo& io, const VsLift& vs, uint32_t tgt, uint32_t en, bool compr, const dxil::Value (&src)[4],
               const std::unordered_map<dxil::Value, dxil::Value>& halves, const std::unordered_map<dxil::Value, dxil::Value>& halves_hi,
               std::string& error, dxil::Value vertex) {
  // A mesh program's lane writes vertex `vertex` (kNone: a vertex program's one output).
  const auto store = [&](uint32_t id, uint8_t col, dxil::Value val) {
    if (id == kDropped) return;
    if (vertex == dxil::kNone) m.store_output(id, col, val);
    else m.store_vertex_output(id, col, val, vertex);
  };
  // The half a register's low or high half holds: the lifter's where it knows it, else its
  // bits' (f16tof32, then to half: the same value; a register a join merged, a phi).
  const auto half_in = [&](dxil::Value r, bool hi) {
    const auto& map = hi ? halves_hi : halves;
    if (const auto it = map.find(r); it != map.end()) return it->second;
    const dxil::Value bits = hi ? m.bin(dxil::Bin::LShr, r, m.u32(16)) : r;
    const dxil::Value f = m.dx_call(131, "legacyF16ToF32", dxil::kNone, m.f32(), {m.i32()}, dxil::Attr::ReadNone, {bits});
    return m.cast(dxil::Cast::FpTrunc, f, m.f16());
  };
  if (compr) {
    error = "a 16-bit export (exp compr)";
    return false;
  }
  // The elements this target writes, and which register component each takes.
  std::vector<size_t> els;
  if (tgt == 12) {
    for (size_t k = 0; k < io.outputs.size(); ++k) {
      if (io.outputs[k].system_value == 1) els.push_back(k);
    }
  } else if (tgt >= 13 && tgt <= 15) {
    // Clip and cull distances (pos1, pos2: clip 0-3, then the rest and the cull distances): the
    // same values go out as parameters too (lab), stored there.
    return true;
  } else if (tgt >= 32 && tgt < 64) {
    // A VS with no parameters still exports one (the hardware's least): param0 of 0, 0, 0, 1.
    if (tgt == 32 && vs.params.empty()) return true;
    if (tgt - 32 >= vs.params.size()) {
      error = "exp param" + std::to_string(tgt - 32) + " past the signature's outputs";
      return false;
    }
    const VsLift::Param& p = vs.params[tgt - 32];
    if (p.regs.empty()) {
      error = "exp param" + std::to_string(tgt - 32) + " of no register";
      return false;
    }
    if (p.packed) {
      // Two halves to a dword: component c of a register in dword (its first) + c / 2, the high
      // half where c is odd.
      for (size_t r = 0; r < p.regs.size(); ++r) {
        for (size_t k = 0; k < io.outputs.size(); ++k) {
          const LiftSig& s = io.outputs[k];
          if (s.reg != p.regs[r] || s.system_value == 1) continue;
          uint8_t comp = 0;
          component_type(s, comp);
          if (comp != 8) {
            error = "a packed output (" + s.name + ") that is not a half";
            return false;
          }
          uint32_t lo = 0;
          while (!((s.mask >> lo) & 1u)) ++lo;
          for (uint32_t c = 0; c < 4; ++c) {
            if (!((s.mask >> c) & 1u)) continue;
            const uint32_t d = p.dword[r] + c / 2;
            if (d >= 4 || !((en >> d) & 1u)) continue;
            if (src[d] == dxil::kNone) {
              error = "exp of a register not written";
              return false;
            }
            store(vs.out_id[k], static_cast<uint8_t>(c - lo), half_in(src[d], c % 2 != 0));
          }
        }
      }
      return true;
    }
    const uint32_t reg = p.regs[0];
    for (size_t k = 0; k < io.outputs.size(); ++k) {
      if (io.outputs[k].reg == reg && io.outputs[k].system_value != 1) els.push_back(k);
    }
  } else if (tgt == 9) {
    return true;  // null
  } else {
    error = "exp to target " + std::to_string(tgt);
    return false;
  }
  if (els.empty()) {
    error = "exp to target " + std::to_string(tgt) + ": no signature element";
    return false;
  }
  for (uint32_t c = 0; c < 4; ++c) {
    if (!((en >> c) & 1u)) continue;
    for (const size_t k : els) {
      const LiftSig& s = io.outputs[k];
      if (!((s.mask >> c) & 1u)) continue;
      if (src[c] == dxil::kNone) {
        error = "exp of a register not written";
        return false;
      }
      uint8_t comp = 0;
      component_type(s, comp);
      uint32_t lo = 0;
      while (!((s.mask >> lo) & 1u)) ++lo;
      dxil::Value val = src[c];
      if (comp == 8) {
        // A half: the one the register's low half holds (exported in a 32-bit register each).
        val = half_in(src[c], false);
      } else if (is_16(comp)) {
        val = m.cast(dxil::Cast::Trunc, src[c], m.i16());
      } else if (comp == 9) {
        val = m.bitcast(src[c], m.f32());
      }
      store(vs.out_id[k], static_cast<uint8_t>(c - lo), val);
    }
  }
  return true;
}

}  // namespace am::shader

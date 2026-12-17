// Program metadata for the lift (lift.h): PSV0 read, the root signature a lifted program is
// compiled against and its serialized form. Moved out of lift.cpp (its size), unchanged.

#include "shader/lift.h"

#include <cstring>
#include <string>
#include <vector>

namespace am::shader {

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

namespace {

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

bool lift_raw_cbv(const NativeProgram& program, const LiftResource& r) {
  if (r.type != 2) return false;
  bool table = false;
  for (const UsedResource& u : program.used) {
    if (u.kind != 2 || u.reg < r.lo || u.reg > r.hi) continue;
    if (u.root != 3) return false;
    table = true;
  }
  return table;
}

bool lift_root_signature(const NativeProgram& program, const LiftInfo& info, LiftRootSignature& out, std::string& error, LiftForm form) {
  out = {};
  // A VS may have an input layout (the flag does not change its code: lab, decompile-vs.md).
  out.input_layout = program.stage == HwStage::Vs;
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
      if (form == LiftForm::Pc && psv && range.type == 2 && lift_raw_cbv(program, *psv)) {
        range.type = 0;
        range.space = psv->space + kLiftRawCbvSpace;
      }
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
  if (rs.input_layout) flags |= 0x1;     // D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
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
    const auto fbits = [](float f) {
      uint32_t b = 0;
      std::memcpy(&b, &f, 4);
      return b;
    };
    uint32_t desc[13] = {0x15 /* linear */, 1, 1, 1, 0, 16, 4 /* LESS_EQUAL */, 2 /* opaque white */, 0, fbits(max_lod),
                         sm.reg, sm.space, 0};
    if (sm.known) {
      // The S# words back to D3D12_STATIC_SAMPLER_DESC (calibrated with the GDK's compiler:
      // docs/notes/decompile.md, Images).
      const uint32_t w0 = sm.words[0], w1 = sm.words[1], w2 = sm.words[2], w3 = sm.words[3];
      static const uint32_t address[8] = {1 /* wrap */, 2 /* mirror */, 3 /* clamp */, 5 /* mirror once */, 3, 3, 4 /* border */, 3};
      const uint32_t mag = (w2 >> 20) & 3, min = (w2 >> 22) & 3, mip = ((w2 >> 26) & 3) == 2 ? 1u : 0u;
      const uint32_t reduction = (w0 >> 29) & 3;  // 1 minimum, 2 maximum: D3D12's 2, 3
      // A comparison sampler's filter is a COMPARISON one (reduction 1; the S# only has the
      // compare function, the instruction says it compares).
      const uint32_t red = reduction ? reduction + 1 : sm.cmp ? 1 : 0;
      desc[0] = (mag == 3 || min == 3) ? (0x55u | red << 7) : ((min & 1) << 4 | (mag & 1) << 2 | mip | red << 7);
      desc[1] = address[w0 & 7];
      desc[2] = address[(w0 >> 3) & 7];
      desc[3] = address[(w0 >> 6) & 7];
      desc[4] = fbits(static_cast<float>(static_cast<int32_t>((w2 & 0x3fff) << 18) >> 18) / 256.0f);
      desc[5] = 1u << ((w0 >> 9) & 7);
      desc[6] = ((w0 >> 12) & 7) + 1;
      desc[7] = (w3 >> 30) & 3;
      desc[8] = fbits(static_cast<float>(w1 & 0xfff) / 256.0f);
      desc[9] = (w1 >> 12 & 0xfff) == 0xfff ? fbits(max_lod) : fbits(static_cast<float>(w1 >> 12 & 0xfff) / 256.0f);
    }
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

}  // namespace am::shader

#pragma once

// The decompile of vertex programs (docs/notes/decompile-vs.md): the hardware VS stage's
// interface, for shader/lift.cpp. A legacy VS (the game's 2,191: `pipeline: GCN`) gets
// SV_VertexID in v0 and SV_InstanceID in v3; a VS with an input layout first calls the fetch
// shader (`s_swappc_b64 s[4:5], s[4:5]`), which leaves each attribute's components in the VGPRs
// the program's record names (record + 0x78: 5-byte entries until a 0 type: type, signature
// register, component mask, first VGPR, components - 1; stage_io.cpp reads them for the
// translator). It writes SV_Position with `exp pos0` and its other outputs with `exp paramN`:
// parameter N is the N-th output register (by register) holding an element that is not a
// system value. A program the front end compiled with __XBOX_ENABLE_SIGNATURE_PACKING (the
// record's output table: a parameter's fp16_pack2) puts two 16-bit registers in one parameter,
// two halves to a dword (docs/notes/decompile-vs.md, "Packed halves").
//
// DXIL: the signatures from the container's ISG1 / OSG1 (row = register, columns from the mask),
// loadInput for every input at the entry (rows from the last down, as DXC writes them) and
// storeOutput where the program exports.

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "shader/dxil/dxil.h"

namespace am::shader {

// An ISG1 / OSG1 element: semantic, index, system value (D3D_NAME), component type (1 uint,
// 2 sint, 3 float), register, mask, minimum precision (D3D_MIN_PRECISION).
struct LiftSig {
  std::string name;
  uint32_t index = 0, system_value = 0, type = 0, reg = 0, mask = 0, precision = 0;
};
struct LiftVsIo {
  std::vector<LiftSig> inputs, outputs;
  struct Attr {
    uint32_t type = 0, reg = 0, mask = 0, vgpr = 0, comps = 0;
  };
  std::vector<Attr> attrs;  // the fetch shader's: record + 0x78
  // The record's output table (record + 0x11c, 6-byte entries until a 0 usage: usage, register,
  // parameter, the register again, 0, flags: bit 0 fp16_mode, bit 1 fp16_pack2). A packed
  // parameter's entry names its first register only.
  struct Out {
    uint32_t reg = 0, param = 0;
    bool packed = false;
  };
  std::vector<Out> table;
  // A mesh program's output registers no pixel program it can pair with reads (scripts/
  // ms-unread.py; the runtime: its pixel program's). The PC form leaves them out where the
  // outputs do not fit D3D12's 32 KiB; `drop`: the elements left out (vs_declare, vs_export).
  std::vector<uint32_t> unread;
  std::vector<bool> drop;
  bool packed() const;  // any parameter packed: the program needs the front end's option
};
// The console option __XBOX_ENABLE_SIGNATURE_PACKING (the GDK's dxc writes it as this key).
constexpr uint32_t kOptionSignaturePacking = 0x2a6;
// From the program's container and its record (NativeBlob::record).
bool read_vs_io(std::span<const uint8_t> container, std::span<const uint8_t> record, LiftVsIo& out, std::string& error);

// What the lift made of the interface: each signature element's id (kDropped: left out).
constexpr uint32_t kDropped = 0xFFFFFFFFu;
struct VsLift {
  std::vector<uint32_t> in_id, out_id;
  // Parameter N: its registers (two where packed), each register's first dword in it.
  struct Param {
    std::vector<uint32_t> regs, dword;
    bool packed = false;
  };
  std::vector<Param> params;
};
// Declares the signatures (m.set_graphics first).
bool vs_declare(dxil::Module& m, const LiftVsIo& io, VsLift& out, std::string& error);
// The inputs at the entry: the VGPRs the hardware and the fetch shader fill, as i32 values (a
// float's bits), in `v` (VGPRs 0-255).
bool vs_inputs(dxil::Module& m, const LiftVsIo& io, const VsLift& vs, dxil::Value* v, std::string& error, uint32_t vertex_id_vgpr = 0,
               uint32_t instance_id_vgpr = 3);
// `exp` to target `tgt` (12-15 pos0-3, 32+ paramN) of the four registers' values `src` (i32;
// kNone where a register was not written) where `en` enables them. `halves`, `halves_hi`: the
// f16 a register's low / high half holds, where the lifter knows it (a 16-bit output's value).
bool vs_export(dxil::Module& m, const LiftVsIo& io, const VsLift& vs, uint32_t tgt, uint32_t en, bool compr, const dxil::Value (&src)[4],
               const std::unordered_map<dxil::Value, dxil::Value>& halves, const std::unordered_map<dxil::Value, dxil::Value>& halves_hi,
               std::string& error, dxil::Value vertex = dxil::kNone);  // vertex: a mesh lane's (lane n: vertex n)

}  // namespace am::shader

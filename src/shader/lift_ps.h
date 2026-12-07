#pragma once

// The decompile's pixel stage (docs/notes/decompile-ps.md): what lift.cpp's lifter hands a
// pixel program's interface to. The hardware's start (SPI_PS_INPUT_ADDR: barycentrics and system
// values in the first VGPRs), attribute interpolation (v_interp_*: DXIL loadInput) and exports
// (exp mrt0-7, mrtz, null: storeOutput). Registers stay the lifter's: these functions take its
// VGPR file.

#include <array>
#include <span>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "shader/console_program.h"
#include "shader/dxil/dxil.h"
#include "shader/lift.h"
#include "shader/rdna2.h"

namespace am::shader {

class PsLift {
 public:
  using Vgprs = std::array<dxil::Value, 256>;

  // Each render target's export patch in its 32-bit form (32_ABGR) put into `code`: the exports
  // then carry the shader's own values, as DXC's storeOutput wrote them, whatever format the
  // game's pipeline patched in (the round trip finds that format from the game's code).
  static bool patch_exports(const NativeProgram& p, std::vector<uint32_t>& code, std::string& error);
  // Which format slot (0-9, NativeProgram::ExportPatch) the game's code holds for each patched
  // render target (-1: none matches).
  static std::vector<int> export_formats(const NativeProgram& p, std::span<const uint32_t> code);

  // The signatures declared (PSV0's elements), the VGPRs the hardware fills at the start made
  // values (system values) or stand-ins (barycentrics, read only by v_interp).
  bool begin(const NativeProgram& p, const LiftInfo& info, dxil::Module& m, Vgprs& v, std::string& error);
  // v_interp_p1_f32 / p2_f32 / mov_f32 (VINTRP).
  bool interp(const rdna2::Instruction& x, std::string_view name, Vgprs& v, std::string& error);
  // v_interp_mov_f32 of a 16-bit attribute (`is16`): the dword's two halves (f16; `hi` kNone
  // where nothing holds it), the provoking vertex's.
  bool mov_halves(const rdna2::Instruction& x, dxil::Value& lo, dxil::Value& hi, bool& is16, std::string& error);
  // v_interp_p1ll_f16 / p2_f16 (VOP3: 16-bit attributes, one or two halves a dword). `half`: `out`
  // is a min16float (the lifter keeps its register's bits beside it).
  bool interp_vop3(const rdna2::Instruction& x, std::string_view name, Vgprs& v, dxil::Value& out, bool& half, std::string& error);
  // exp mrt0-7 / mrtz / null.
  bool exp(const rdna2::Instruction& x, Vgprs& v, std::string& error);
  // A bit field (v_bfe_u32 of a constant offset, width) of a system value's register, as DXIL
  // gives it: the ancillary's bits 8-11, the sample index (dx.op.sampleIndex). kNone if not one.
  dxil::Value system_field(dxil::Value reg, uint32_t offset, uint32_t width);
  // A join of a VGPR (`phi`, made of `incoming`): when exactly one of the values is a barycentric
  // stand-in, the phi is that barycentric for v_interp (an else arm's lanes after a then arm that
  // wrote the register: the lanes v_interp runs on hold the hardware's value). Anything else that
  // reads the phi keeps the stand-in live, which stand_ins_gone() refuses.
  void joined(dxil::Value phi, const std::vector<dxil::Value>& incoming);
  // After the module's finish(): no stand-in is left (else something read the hardware's inputs
  // in a way not lifted yet).
  bool stand_ins_gone(const dxil::Module& m, std::string& error) const;
  static bool read_beyond_phis(const dxil::Module& m, dxil::Value x);

 private:
  struct Bary {
    uint32_t bit = 0;  // SPI_PS_INPUT_ADDR's bit: 0-6
    uint32_t part = 0;  // 0: i, 1: j (2: the pull model's third)
  };
  struct Partial {  // what v_interp_p1 left: attribute, channel (+ 4 for a high half), the barycentrics' bit
    uint32_t attr = 0, chan = 0, bit = 0;
  };
  const NativeProgram::PsInput* input_of(uint32_t attr, std::string& error) const;
  // The signature element (id, its row and column) at register `reg`, component `comp`.
  bool element_at(uint32_t reg, uint32_t comp, uint32_t& id, uint32_t& row, uint32_t& col, std::string& error) const;
  bool element_of(uint32_t attr, uint32_t chan, uint32_t& id, uint32_t& row, uint32_t& col, std::string& error) const;
  // A 16-bit attribute's half `h` (2 * channel + high): the register and component it holds.
  bool half_of(const NativeProgram::PsInput& in, uint32_t h, uint32_t& reg, uint32_t& comp, std::string& error) const;
  bool interp_check(uint32_t id, const Bary& b, std::string& error) const;
  dxil::Value load(uint32_t id, uint32_t row, uint32_t col);
  std::map<std::array<uint32_t, 3>, dxil::Value> loads_;  // each input component's loadInput

  const NativeProgram* p_ = nullptr;
  const LiftInfo* info_ = nullptr;
  dxil::Module* m_ = nullptr;
  std::map<dxil::Value, Bary> bary_;
  std::map<dxil::Value, Partial> partial_;
  std::vector<dxil::Value> stand_ins_;
  std::map<dxil::Value, uint32_t> system_;  // a system value's stand-in: its SPI_PS_INPUT_ADDR bit
  uint32_t next_tag_ = 0x5053'0000u;
  std::vector<uint32_t> output_ids_;  // per output element: its id (declaration order)
};

// For the round trip (a graphics pipeline needs a vertex program; docs/notes/decompile-ps.md): a
// vertex program whose outputs are the pixel program's inputs as PSV0 gives them (the same
// elements, rows, columns and interpolation; SV_Position added where the pixel program does not
// read it; the system values the rasterizer makes left out), each written from SV_VertexID (no
// input layout, nothing constant the compiler could fold across the stages).
bool partner_vs(const LiftInfo& info, LiftForm form, dxil::Module& m, std::string& error);
// The render target formats the game's export patches show, by SV_Target index, as
// xbox-roundtrip's --rtv takes them (DXGI numbers; 0 where no target); empty without targets.
std::string rtv_formats(const NativeProgram& p, std::span<const uint32_t> code, const LiftInfo& info);

}  // namespace am::shader

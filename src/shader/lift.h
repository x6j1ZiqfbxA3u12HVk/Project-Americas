#pragma once

// The decompile (docs/notes/decompile.md): a console program back to the DXIL it was compiled
// from, the inverse of the console compiler's back end (newbe_xs: DXIL -> RDNA 2). Not an
// emulation of the console GPU: registers become values, lane masks per-lane booleans, scalar
// registers uniform values, and each descriptor the resource it is (by where it was loaded from:
// the root parameter and the place in its table, which the program's own used-resource list
// names; its space, register and kind from the container's PSV0 part). The proof is the console
// compiler: the DXIL lifted from a program, compiled by it, gives back the program bit for bit
// (xbox-roundtrip, lab only).
//
// The DXIL is the program Rockstar's build gave the console compiler, as far as its code shows
// it: float operations carry the flags the code shows they had (the compiler turns `fmul fast`
// into v_mul_legacy_f32 and a flagless fmul into v_mul_f32; fast fmul + fadd into v_fma_f32,
// flagless ones into v_mad_f32), and nothing more, so nothing is re-fused or reordered.
//
// Two forms. The console form is that program exactly, with the Xbox front end's intrinsics
// where it used them (HLSL clamp is xbox.Med3_F32: the median of three); the round trip proves
// it, and only the console compiler takes it. The PC form is the same program with each Xbox
// intrinsic written as standard DXIL that gives the same results (the median, not min(max())).
//
// What is lifted so far: compute programs without branches. Anything else is refused with the
// first thing met that is not, never guessed.

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "shader/console_program.h"
#include "shader/dxil/dxil.h"
#include "shader/lift_vs.h"

namespace am::shader {

// The null slots of the host's shader-visible heaps (the runtime's native heaps, native_views.cpp).
// A lifted program clamps every heap index it does not know as a constant to these (umin): the
// index comes from data (a material record whose view is 0xFFFFFFFF, "none"; a record of a mesh
// long gone), and a read past a host heap's end is undefined: on AMD a wild address, a page fault
// that removes the device (0cef80d5, runs 126, 163, 164: its material table's +56 is 0xFFFFFFFF
// for 871 of 5,120 records). The runtime makes every host view heap kLiftViewHeapSlots slots and
// every sampler heap kLiftSamplerHeapSlots (D3D12's limit), each at least the title's count, and
// keeps the slots past the title's null; the last is the null slot. As
// ref\lobomfz--victory-xmem's victory-shader emit/shader.rs VIEW_LIMIT does.
inline constexpr uint32_t kLiftViewHeapSlots = 1u << 21;
inline constexpr uint32_t kLiftViewNullSlot = kLiftViewHeapSlots - 1;
inline constexpr uint32_t kLiftSamplerHeapSlots = 2048;
inline constexpr uint32_t kLiftSamplerNullSlot = kLiftSamplerHeapSlots - 1;

// What the container's PSV0 part (the PC's pipeline state validation data, which the game's
// containers keep) says of the program: each resource it uses (DXIL's PSV resource type: 1
// sampler, 2 CBV, 3 / 4 / 5 SRV typed / raw / structured, 6 / 7 / 8 / 9 UAV typed / raw /
// structured / structured with a counter; its space and registers; its kind as
// dxil::ResourceKind numbers it), its thread group and its entry's name.
struct LiftResource {
  uint32_t type = 0, space = 0, lo = 0, hi = 0, kind = 0;
};
struct LiftInfo {
  std::vector<LiftResource> resources;
  uint32_t threads[3] = {0, 0, 0};
  std::string entry;
  // Graphics stages (read_psv0_signatures, lift_ps.cpp): PSV0's signature elements, as DXIL's
  // signature metadata has them (name, index, component type, semantic kind, interpolation, rows,
  // columns, start row and column), and a pixel shader's depth output and sample frequency.
  std::vector<dxil::SigElement> inputs, outputs;
  uint8_t depth_output = 0, sample_frequency = 0;
  // DXIL's dx.viewIdState from PSV0's input-output dependency table (empty: not given).
  std::vector<uint32_t> view_id_state;
  LiftVsIo vs;  // a vertex program's interface (lift_vs.h; read_vs_io)
};
bool read_psv0(std::span<const uint8_t> psv0, LiftInfo& out, std::string& error);
// PSV0's resource types by the console's classes (0 SRV, 1 sampler, 2 CBV, 3 UAV), and the PSV0
// resource a used resource is (lift_meta.cpp; lift.cpp reads them too).
bool same_class(uint32_t psv_type, uint8_t console_kind);
const LiftResource* psv_for(const LiftInfo& info, uint8_t console_kind, uint32_t reg);
bool read_psv0_signatures(std::span<const uint8_t> psv0, LiftInfo& out, std::string& error);

// The root signature a program was compiled against, rebuilt from its root layout, used
// resources and PSV0: D3D12's terms (version 1.1). A range's class and space are the used
// resource's where one uses it; a range nothing uses gets a space of its own (they do not
// change the code, and must not overlap the used ones).
struct LiftRange {
  uint8_t type = 0;  // D3D12_DESCRIPTOR_RANGE_TYPE: 0 SRV, 1 UAV, 2 CBV, 3 sampler
  uint32_t reg = 0, space = 0, offset = 0;  // offset: descriptors from the table's start
};
struct LiftParameter {
  uint8_t type = 0;  // D3D12_ROOT_PARAMETER_TYPE: 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV
  uint32_t reg = 0, space = 0, count = 0;  // constants: count 32-bit values
  std::vector<LiftRange> ranges;
};
// A static sampler: its state as the program's immediate S# words (words[], `known`), which the
// console compiler bakes into the code from the root signature's description; without them a
// default state (a sampler the code does not use).
struct LiftSampler {
  uint32_t reg = 0, space = 0;
  bool known = false;
  uint32_t words[4] = {};
  bool cmp = false;  // a comparison sampler (SamplerComparisonState: a COMPARISON filter)
};
struct LiftRootSignature {
  std::vector<LiftParameter> parameters;
  std::vector<LiftSampler> static_samplers;
  bool resource_heap = false, sampler_heap = false;  // directly indexed heaps
  bool input_layout = false;  // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT (a VS)
};
enum class LiftForm : uint8_t { Console, Pc };
// Table constant buffers in the PC form: read as raw buffers (ByteAddressBuffer), declared as
// SRVs at their register in space kLiftRawCbvSpace + their space, and so in the PC form's root
// signature (the runtime makes those ranges' slots raw views of the CBV's bytes: root_signature.h
// kRangeRawCbv). D3D12 places a CBV on 256 bytes only, a raw view by byte offset on 16; the
// console reads a V# anywhere, and the title's constant buffers lie on 16 bytes (run 1216-2122:
// 7.5M CBV views bound on copies). Root constants and root CBVs stay constant buffers.
constexpr uint32_t kLiftRawCbvSpace = 500;
// Whether PSV0 CBV `r` is read through descriptor tables only (its used resources' root type 3).
bool lift_raw_cbv(const NativeProgram& program, const LiftResource& r);
// `form`: the PC form's (table CBVs as raw SRVs, lift_raw_cbv) or the console form's.
bool lift_root_signature(const NativeProgram& program, const LiftInfo& info, LiftRootSignature& out, std::string& error,
                         LiftForm form = LiftForm::Console);
// As D3D12 serializes it: a DXBC container with one RTS0 part (version 1.1), for
// ID3D12Device::CreateRootSignature.
std::vector<uint8_t> serialize_root_signature(const LiftRootSignature& rs);

// Lifts `program` (`code`: its code) into `m` (then m.finish() and dxil::write_bitcode).
// What lift() learned about a program over its attempts (a loop header's registers, a heap's
// kind, 16-bit and 64-bit resources, quad reads): facts of the program, not of the form. Given to
// the console form's lift after the PC form's, it starts where the PC form ended instead of
// lifting the program again for each of them (about 15 attempts a program).
struct LiftLearned {
  std::map<std::pair<size_t, uint32_t>, char> hints;
  bool rpo = false;  // the code laid out again in reverse post-order (lift.cpp, relayout_rpo)
  bool loose = false;  // the loose unsharing's layout (lift_relayout.cpp, relayout_unshare)
  bool extra = false;  // the last resort's layout (lift_relayout.cpp: relayout_body_above and kin)
};
// `samplers`: the static samplers the code uses, with their S# words (for the root signature).
// `learned`: what earlier lifts of this program learned (in) and what this one did (out).
bool lift(const NativeProgram& program, std::span<const uint32_t> code, const LiftInfo& info, LiftForm form, dxil::Module& m,
          std::string& error, std::vector<LiftSampler>* samplers = nullptr, LiftLearned* learned = nullptr);
// How many attempts lift() has made in this process (each lifts the program from the start), for
// am-shaders lift's summary.
uint64_t lift_attempts();

}  // namespace am::shader

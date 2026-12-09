#pragma once

// The console's native GPU programs inside a container's DXIL part. Layout, checked on all
// 25,889 containers of the game's shader pack:
//
//   DXIL part +0x18  "XDAT", u32 entry count, u32 0x24, then entries of u32 kind, offset, size
//                    (offsets from the part's start). Kind 0x0d is a native program blob; the
//                    others seen are 7 (the PC program header and a dummy bitcode) and 0x12.
//   blob             "XBCH", u32 version 3, u64 packed size, u64 unpacked size, a zlib stream
//   unpacked         "FSSM", u32 version 0x101, u64 payload size, the payload
//   payload +0x00    u64 count of graphics stage slots (6)
//           +0x08..  u64 record offsets: LS HS ES GS VS PS at 0x08..0x30, mesh at 0x48, compute
//                    at 0x60; 0xDEADBEEFDEADBEEF where a stage is absent
//   record  +0x00    u64 code offset, +0x08 u64 code size (from the payload's start)
//           +0x14    u32 flags: bit 5 wave32 (else wave64)
//           +0x4c    u32 LDS bytes; +0x50 u32 registers: bits 0-9 VGPRs, 20-27 SGPRs
//   stage data follows the record (inputs, outputs, export patches; read by the translator).
//   Compute: +0x54+0x24 u32 COMPUTE_PGM_RSRC2, +0x54+0x28 u32 x3 thread-group size.
//   Mesh: +0x54+0xc8 outputs as a vertex shader's (param bit 7: per primitive), +0x54+0x18c
//   eight registers (SPI_SHADER_PGM_RSRC2_GS the fifth), +0x54+0x448 u16 lanes, u16 most
//   vertices, u16 most primitives, u8 user SGPRs, u8 topology.
//
// A vertex shader can carry two blobs (for use with and without a geometry shader).

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace am::shader {

enum class HwStage : uint8_t { Ls, Hs, Es, Gs, Vs, Ps, Ms, Cs };
const char* hw_stage_name(HwStage s);

// One root parameter as a program receives it: its root type (0 constants, 1 a 64-bit address,
// 3 a table, 4 a static sampler, 5 / 6 the resource / sampler heap), the first user-data dword
// (sN for compute, pixel and vertex programs; s(N + 8) for merged stages and mesh), the root
// parameter, and its user SGPRs. A table has one entry per range: the range's place in the
// table (dwords) and its first register (the root signature's BaseShaderRegister). The names
// are the GDK dump's (dxc -dumpbin -Fc: rootsig_layout); all 9.7 million fields of 10,176
// containers read the same (docs/notes/decompile.md).
struct RootArrival {
  uint8_t root = 0, user = 0, slot = 0, sgprs = 0;
  uint32_t table_offset = 0;   // dwords
  uint32_t base_register = 0;
};

// A resource the program uses, as the console compiler records it (the GDK dump's
// used_resource; record + 0x30 the list, + 0x3c its count; 20-byte entries): its class (0 SRV,
// 1 sampler, 2 CBV, 3 UAV), its root type (as RootArrival), its place in the table (dwords),
// its register (lower bound), its stride (bytes; 0 for root constants), its descriptor's size
// (dwords: 4 a buffer or sampler, 8 an image), its first user-data dword and root parameter.
struct UsedResource {
  uint8_t kind = 0, root = 0, regs = 0, user = 0, slot = 0;
  uint32_t table_offset = 0, reg = 0, stride = 0;
};

// A descriptor the code loads, as the console compiler records it (the GDK dump's
// bound_descriptor_loads / dynamic_descriptor_loads): u32 at record + 0x70 is B (in the payload);
// at B: u64 0xDEADBEEFDEADBEEF, u32 the list (B + 0x18), u32 0, u32 the list's bytes, u32 7;
// 16-byte entries, not aligned: u32 the load's byte offset in the code, u8 type (1 from a table,
// 2 from the heap), u8 class (0 SRV, 1 UAV, 2 CBV, 3 sampler: not UsedResource's order), u16
// DXIL resource kind, u32 register, u32 space (both 0 from the heap). Checked against the dump on
// all 2,652 compute programs that have one (docs/notes/decompile.md).
struct DescriptorLoad {
  uint32_t code_offset = 0;
  uint8_t type = 0, cls = 0;
  uint16_t kind = 0;
  uint32_t reg = 0, space = 0;
};

struct NativeProgram {
  HwStage stage = HwStage::Vs;
  std::vector<RootArrival> root_layout;
  std::vector<UsedResource> used;
  std::vector<DescriptorLoad> descriptor_loads;
  uint64_t record_offset = 0;  // in the payload
  uint64_t code_offset = 0;
  uint64_t code_size = 0;
  uint32_t flags = 0;
  bool wave32 = false;
  uint32_t vgprs = 0, sgprs = 0;  // the record's raw counts
  uint32_t lds_bytes = 0;
  // Compute only: COMPUTE_PGM_RSRC2 (user SGPRs, group id SGPRs, thread id VGPRs) and the
  // thread-group size, from the stage data after the record (record + 0x54 + 0x24 / + 0x28).
  uint32_t cs_rsrc2 = 0;
  uint32_t cs_threads[3] = {0, 0, 0};
  // Mesh only (stage data E + 0x18c + 16, E + 0x448): SPI_SHADER_PGM_RSRC2_GS, the group's
  // lanes, the most vertices and primitives it outputs, its user SGPRs, its topology (2
  // triangles). Lane n exports vertex n and primitive n.
  uint32_t ms_rsrc2 = 0, ms_threads = 0, ms_max_vertices = 0, ms_max_primitives = 0, ms_user_sgprs = 0, ms_topology = 0;
  // Geometry only (stage data E + 0x284, E + 0x28c; lobomfz--victory-xmem's native.rs, checked
  // against the GDK's dump: stream_vertex_size[0]): the most vertices one invocation emits, the
  // dwords of an output vertex in the GS-VS ring.
  uint32_t gs_max_vertices = 0, gs_vertex_dwords = 0;
  // Pixel only (stage data E + 0x134): SPI_PS_INPUT_ADDR, the system values the hardware puts
  // in the first VGPRs, one group per bit in a fixed order (barycentrics, line stipple,
  // position x y z w, front face, ancillary, sample coverage, fixed-point position). The same
  // offset in ref\VIctory-7900XTX-main crates\victory-shader\src\native.rs.
  uint32_t ps_input_addr = 0;
  // Pixel only, the rest of the stage data (E = record + 0x54; the layout lobomfz--victory-xmem
  // crates\victory-shader\src\native.rs `ps_io` documents, checked against the GDK's dump):
  // E + 0x24 up to 32 inputs of 8 bytes (usage, signature register, component mask, the v_interp
  // attribute, default value, second register of a packed pair, parameter slot, flags: bit 0 flat,
  // 1 linear, 3 fp16, 4 two fp16 values a dword), E + 0x124 their count, E + 0x128
  // SPI_SHADER_PGM_RSRC2_PS (user SGPRs in bits 1-5), E + 0x138 DB_SHADER_CONTROL, E + 0x148 the
  // export patches' size in dwords, E + 0x14c one patch per render target: u32 its place in the
  // code (dwords, -1: none), then the export code for each color export format in 10 slots of 10
  // dwords (ZERO, 32_R, 32_GR, 32_AR, FP16_ABGR, UNORM16, SNORM16, UINT16, SINT16, 32_ABGR). The
  // console's pipeline creation copies one slot into the code for the target's format (GDKX
  // graphics-pso-overview.md, "Constraints on Derived Pipeline State Objects").
  struct PsInput {
    uint8_t usage = 0, reg = 0, mask = 0, attr = 0, def = 0, reg2 = 0, slot = 0, flags = 0;
  };
  struct ExportPatch {
    uint32_t mrt = 0, offset = 0;
    uint32_t code[10][10] = {};
  };
  std::vector<PsInput> ps_inputs;
  uint32_t ps_rsrc2 = 0, ps_db_shader_control = 0, ps_patch_dwords = 0;
  std::vector<ExportPatch> ps_patches;
};

struct NativeBlob {
  std::vector<uint8_t> payload;  // the FSSM payload
  std::vector<NativeProgram> programs;
  std::span<const uint8_t> code(const NativeProgram& p) const {
    return std::span<const uint8_t>(payload).subspan(p.code_offset, p.code_size);
  }
  std::span<const uint8_t> record(const NativeProgram& p) const {
    return std::span<const uint8_t>(payload).subspan(p.record_offset);
  }
};

struct ConsoleShader {
  std::vector<NativeBlob> blobs;
};

// From a DXIL part's data. Unknown versions are refused, so a format change shows as an error.
std::optional<ConsoleShader> read_console_shader(std::span<const uint8_t> dxil_part, std::string& error);

// A compute program that a title's own DLL carries (AMD's FidelityFX upscaler,
// amd_fidelityfx_upscaler_xbox.dll): its container has no DXIL part but an ACCC part in FSPX
// form, which the title hands to pipeline creation as it is (the runtime's .cpipe blocks are its
// entries). Layout, read on all 20 of the DLL's programs:
//
//   +0x00 "FSPX", u32 version 1, u32 entry count, u32 total bytes; entries from +0x10 of u32 kind,
//         offset, size, 0. Kind 0 the registers (28 bytes), 1 (20 bytes, unread), 6 the code (its
//         first 24 bytes the runtime's marker), 7 the resource records.
//   kind 0 +0x0c u16 x, u16 y threads; +0x10 u16 z threads, bit 20 wave32; +0x14
//         COMPUTE_PGM_RSRC1; +0x18 COMPUTE_PGM_RSRC2 (user SGPRs, group ids, LDS granules).
//   kind 7 u32 0x403, u32 the records' bytes, u32 the code's dwords, u32 0, u32 0, u32 info
//         (bits 8-14 the first user SGPR, 15 a static sampler used, 16-31 used records), then
//         32-byte records: u32 tag, then 0x41 a used resource (UsedResource's 20 bytes),
//         0x42 a descriptor load (DescriptorLoad's 16 bytes; code offset 0), 0x43 the HASH part.
//
// The root layout is not recorded; it follows from `rts0` (the container's RTS0 part), checked
// against every used record's user SGPR and table place and against RSRC2's user SGPRs.
std::optional<ConsoleShader> read_fspx_shader(std::span<const uint8_t> accc, std::span<const uint8_t> rts0, std::string& error);

}  // namespace am::shader

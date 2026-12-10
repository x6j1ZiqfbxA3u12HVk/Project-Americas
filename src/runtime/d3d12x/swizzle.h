#pragma once

// GFX10's swizzle patterns: where each element of a tiled texture lies inside its block, for every
// swizzle mode the console's GPU addresses (the modes in layout.h), from AMD's address library.
//
// A block's address bits each XOR some bits of the element's coordinates (x, y, and z: the depth
// slice of a 3D texture or the array slice of a 2D one); the XOR modes (_X, _T: 16 and up) also
// take coordinate bits above the block, which spread neighbouring blocks over the GPU's pipes and
// banks, so their patterns depend on the console: 8 pipes and 4 packers on a Series S (Lockhart),
// 32 pipes and 8 packers on a Series X (Anaconda) (the GDK: features\graphics\scarlett-tex-layouts.md,
// "care must be taken when swizzling offline"; the reference's Pipes::SERIES_S and SERIES_X).
//
// An element's address in a tiled mip (addrlib Gfx10Lib::ComputeSurfaceAddrFromCoordTiled, one
// sample): the mip's offset, plus its block's index (row by row across the mip's pitch in blocks)
// times the block's bytes, plus the pattern's offset for (x, y, z); in the mip tail, the tail's
// block with (x, y) moved by the mip's place in it. The base swizzle (addrlib's pipeBankXor) is 0,
// as the reference has it for every texture.

#include <cstdint>
#include <string>

#include "runtime/console.h"

namespace am::rt::d3d12x {

// One mode's pattern for one element size, read by coordinate bit: the offset bits (inside the
// block) each bit of x, y and z flips. An element's offset in its block is the XOR of the flips of
// its coordinates' set bits (addrlib keeps it by address bit: ADDR_BIT_SETTING).
struct SwizzlePattern {
  uint32_t block_log2 = 0;  // 8, 12 or 16
  uint32_t x[16]{}, y[16]{}, z[16]{};
  uint32_t offset(uint32_t ex, uint32_t ey, uint32_t ez) const;
};

// Whether a 3D texture in `mode` is laid out in 3D blocks (addrlib's HwlIsThick: the S and D
// modes; Z and R stay in 2D blocks, a slice at a time).
bool swizzle_is_thick(uint32_t mode);

// The pattern of `mode` for elements of 2^element_log2 bytes (0-4) on `console`; `three_d` for a 3D
// texture (thick or thin as swizzle_is_thick says). Null for linear and for the modes GFX10 has no
// pattern for (addrlib's Gfx10Rsrc2dSwModeMask and Gfx10Rsrc3dSwModeMask; SW_4KB_R_X; the VAR
// modes, whose block size is the console's).
const SwizzlePattern* swizzle_pattern(uint32_t mode, uint32_t element_log2, bool three_d, Console console);
const SwizzlePattern* swizzle_pattern(uint32_t mode, uint32_t element_log2, bool three_d);  // the console being run

// The patterns of 2D (and thin 3D) textures on the console being run, for the texture upload
// program: an HLSL table and am_pattern_offset(pattern, x, y, z), am_pattern_block_log2(pattern).
// swizzle_pattern_index numbers a mode and element size in it (UINT32_MAX: none).
std::string swizzle_patterns_hlsl();
uint32_t swizzle_pattern_index(uint32_t mode, uint32_t element_log2);

}  // namespace am::rt::d3d12x

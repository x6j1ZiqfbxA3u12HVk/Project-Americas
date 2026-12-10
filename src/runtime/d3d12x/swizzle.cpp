#include "runtime/d3d12x/swizzle.h"

#include <array>
#include <bit>

// AMD's address library's pattern tables (addrlib, gfx10SwizzlePattern.h, kept as AMD ships it under
// the MIT licence; its notice is in the file), with the names it expects: an address bit's setting
// is 64 bits, the x bits it takes in bits 0-15, then y, z and sample bits (addrlib's
// ADDR_BIT_SETTING); a pattern is 8 settings from NIBBLE01 and 4 from each of NIBBLE2, 3 and 4, the
// first maxItemCount nibbles used (1 for 256-byte blocks, 2 for 4 KiB, 3 for 64 KiB).
namespace Addr::V2 {
using UINT_8 = uint8_t;
using UINT_16 = uint16_t;
using UINT_64 = uint64_t;
struct ADDR_SW_PATINFO {
  UINT_8 maxItemCount;
  UINT_8 nibble01Idx;
  UINT_16 nibble2Idx;
  UINT_16 nibble3Idx;
  UINT_8 nibble4Idx;
};
constexpr UINT_64 X0 = 1ull << 0, X1 = 1ull << 1, X2 = 1ull << 2, X3 = 1ull << 3, X4 = 1ull << 4, X5 = 1ull << 5,
                  X6 = 1ull << 6, X7 = 1ull << 7, X8 = 1ull << 8, X9 = 1ull << 9, X10 = 1ull << 10, X11 = 1ull << 11;
constexpr UINT_64 Y0 = 1ull << 16, Y1 = 1ull << 17, Y2 = 1ull << 18, Y3 = 1ull << 19, Y4 = 1ull << 20, Y5 = 1ull << 21,
                  Y6 = 1ull << 22, Y7 = 1ull << 23, Y8 = 1ull << 24, Y9 = 1ull << 25, Y10 = 1ull << 26, Y11 = 1ull << 27;
constexpr UINT_64 Z0 = 1ull << 32, Z1 = 1ull << 33, Z2 = 1ull << 34, Z3 = 1ull << 35, Z4 = 1ull << 36, Z5 = 1ull << 37,
                  Z6 = 1ull << 38, Z7 = 1ull << 39, Z8 = 1ull << 40;
constexpr UINT_64 S0 = 1ull << 48, S1 = 1ull << 49, S2 = 1ull << 50;
}  // namespace Addr::V2

#include "third_party/addrlib/gfx10SwizzlePattern.h"

namespace am::rt::d3d12x {
namespace {

using Addr::V2::ADDR_SW_PATINFO;

uint32_t block_log2_of(uint32_t mode) {
  if (mode >= 1 && mode <= 3) return 8;
  if ((mode >= 4 && mode <= 7) || (mode >= 20 && mode <= 23)) return 12;
  return 16;
}

// The table of a mode (addrlib Gfx10Lib::GetSwizzlePatternInfo, one sample, RB+: the consoles' GPUs
// are GFX10.3), by 2D or 3D texture. Modes outside GFX10's masks have none.
const ADDR_SW_PATINFO* table_of(uint32_t mode, bool three_d) {
  using namespace Addr::V2;
  if (three_d) {
    switch (mode) {
      case 5: return GFX10_SW_4K_S3_RBPLUS_PATINFO;
      case 9: return GFX10_SW_64K_S3_RBPLUS_PATINFO;
      case 17: return GFX10_SW_64K_S3_T_RBPLUS_PATINFO;
      case 21: return GFX10_SW_4K_S3_X_RBPLUS_PATINFO;
      case 24: return GFX10_SW_64K_Z_X_1xaa_RBPLUS_PATINFO;  // thin
      case 25: return GFX10_SW_64K_S3_X_RBPLUS_PATINFO;
      case 26: return GFX10_SW_64K_D3_X_RBPLUS_PATINFO;
      case 27: return GFX10_SW_64K_R_X_1xaa_RBPLUS_PATINFO;  // thin
      default: return nullptr;
    }
  }
  switch (mode) {
    case 1: return GFX10_SW_256_S_RBPLUS_PATINFO;
    case 2: return GFX10_SW_256_D_RBPLUS_PATINFO;
    case 5: return GFX10_SW_4K_S_RBPLUS_PATINFO;
    case 6: return GFX10_SW_4K_D_RBPLUS_PATINFO;
    case 9: return GFX10_SW_64K_S_RBPLUS_PATINFO;
    case 10: return GFX10_SW_64K_D_RBPLUS_PATINFO;
    case 17: return GFX10_SW_64K_S_T_RBPLUS_PATINFO;
    case 18: return GFX10_SW_64K_D_T_RBPLUS_PATINFO;
    case 21: return GFX10_SW_4K_S_X_RBPLUS_PATINFO;
    case 22: return GFX10_SW_4K_D_X_RBPLUS_PATINFO;
    case 24: return GFX10_SW_64K_Z_X_1xaa_RBPLUS_PATINFO;
    case 25: return GFX10_SW_64K_S_X_RBPLUS_PATINFO;
    case 26: return GFX10_SW_64K_D_X_RBPLUS_PATINFO;
    case 27: return GFX10_SW_64K_R_X_1xaa_RBPLUS_PATINFO;
    default: return nullptr;
  }
}

bool is_xor(uint32_t mode) { return mode >= 16; }

// The XOR modes' row in a table (Gfx10Lib::HwlInitGlobalParams' m_colorBaseIndex): five element
// sizes per configuration, from log2 of the pipes and of the packers. Series S: 8 pipes and 4
// packers, row 25 ("8 pipes (4 PKRs)"); Series X: 32 and 8, row 45 ("32 pipes (8 PKRs)").
uint32_t xor_row(Console console) {
  const uint32_t pipes_log2 = console == Console::SeriesX ? 5 : 3;
  const uint32_t packers_log2 = console == Console::SeriesX ? 3 : 2;
  return 5 * (pipes_log2 + (packers_log2 >= 2 ? 2 * packers_log2 - 2 : 0));
}

SwizzlePattern decode(const ADDR_SW_PATINFO& info, uint32_t block_log2) {
  using namespace Addr::V2;
  uint64_t bits[20]{};
  for (int i = 0; i < 8; ++i) bits[i] = GFX10_SW_PATTERN_NIBBLE01[info.nibble01Idx][i];
  for (int i = 0; i < 4; ++i) {
    bits[8 + i] = GFX10_SW_PATTERN_NIBBLE2[info.nibble2Idx][i];
    bits[12 + i] = GFX10_SW_PATTERN_NIBBLE3[info.nibble3Idx][i];
    bits[16 + i] = GFX10_SW_PATTERN_NIBBLE4[info.nibble4Idx][i];
  }
  SwizzlePattern p;
  p.block_log2 = block_log2;
  for (uint32_t i = 0; i < block_log2; ++i) {
    for (uint32_t j = 0; j < 16; ++j) {
      if ((bits[i] >> j) & 1) p.x[j] |= 1u << i;
      if ((bits[i] >> (16 + j)) & 1) p.y[j] |= 1u << i;
      if ((bits[i] >> (32 + j)) & 1) p.z[j] |= 1u << i;
    }
  }
  return p;
}

constexpr uint32_t kModes = 32, kSizes = 5;

struct Patterns {
  std::array<SwizzlePattern, kModes * kSizes * 2> p{};
  std::array<bool, kModes * kSizes * 2> valid{};
};

Patterns build(Console console) {
  Patterns out;
  for (uint32_t mode = 0; mode < kModes; ++mode) {
    for (uint32_t three_d = 0; three_d < 2; ++three_d) {
      const ADDR_SW_PATINFO* table = table_of(mode, three_d != 0);
      if (!table) continue;
      for (uint32_t lg = 0; lg < kSizes; ++lg) {
        const uint32_t at = (mode * kSizes + lg) * 2 + three_d;
        out.p[at] = decode(table[(is_xor(mode) ? xor_row(console) : 0) + lg], block_log2_of(mode));
        out.valid[at] = true;
      }
    }
  }
  return out;
}

const Patterns& patterns(Console console) {
  static const Patterns s = build(Console::SeriesS), x = build(Console::SeriesX);
  return console == Console::SeriesX ? x : s;
}

// The 2D modes with patterns, in the upload program's table order.
constexpr uint32_t kThinModes[] = {1, 2, 5, 6, 9, 10, 17, 18, 21, 22, 24, 25, 26, 27};

}  // namespace

uint32_t SwizzlePattern::offset(uint32_t ex, uint32_t ey, uint32_t ez) const {
  uint32_t o = 0;
  for (ex &= 0xFFFF; ex; ex &= ex - 1) o ^= x[std::countr_zero(ex)];
  for (ey &= 0xFFFF; ey; ey &= ey - 1) o ^= y[std::countr_zero(ey)];
  for (ez &= 0xFFFF; ez; ez &= ez - 1) o ^= z[std::countr_zero(ez)];
  return o;
}

bool swizzle_is_thick(uint32_t mode) {
  switch (mode) {
    case 1: case 5: case 9: case 17: case 21: case 25:  // S (Gfx10StandardSwModeMask)
    case 2: case 6: case 10: case 18: case 22: case 26:  // D (Gfx10DisplaySwModeMask)
      return true;
    default:
      return false;
  }
}

const SwizzlePattern* swizzle_pattern(uint32_t mode, uint32_t element_log2, bool three_d, Console console) {
  if (mode >= kModes || element_log2 >= kSizes) return nullptr;
  const Patterns& t = patterns(console);
  const uint32_t at = (mode * kSizes + element_log2) * 2 + (three_d ? 1 : 0);
  return t.valid[at] ? &t.p[at] : nullptr;
}

const SwizzlePattern* swizzle_pattern(uint32_t mode, uint32_t element_log2, bool three_d) {
  return swizzle_pattern(mode, element_log2, three_d, current_console().console);
}

uint32_t swizzle_pattern_index(uint32_t mode, uint32_t element_log2) {
  if (element_log2 >= kSizes) return UINT32_MAX;
  for (uint32_t i = 0; i < std::size(kThinModes); ++i) {
    if (kThinModes[i] == mode) return i * kSizes + element_log2;
  }
  return UINT32_MAX;
}

std::string swizzle_patterns_hlsl() {
  constexpr uint32_t n = static_cast<uint32_t>(std::size(kThinModes)) * kSizes;
  std::string flips = "static const uint am_flips[" + std::to_string(n * 24) + "] = {";
  std::string blocks = "static const uint am_block_log2[" + std::to_string(n) + "] = {";
  for (const uint32_t mode : kThinModes) {
    for (uint32_t lg = 0; lg < kSizes; ++lg) {
      const SwizzlePattern* p = swizzle_pattern(mode, lg, false);
      uint32_t half[48]{};
      for (int j = 0; j < 16 && p; ++j) {
        half[j] = p->x[j];
        half[16 + j] = p->y[j];
        half[32 + j] = p->z[j];
      }
      for (int j = 0; j < 48; j += 2) flips += std::to_string(half[j] | (half[j + 1] << 16)) + "u,";
      blocks += std::to_string(p ? p->block_log2 : 0) + "u,";
    }
  }
  flips.back() = '}';
  blocks.back() = '}';
  return flips + ";\n" + blocks + ";\n" + R"(
uint am_flip_bits(uint p, uint c, uint v) {
  uint o = 0u;
  for (v &= 0xFFFFu; v != 0u; v &= v - 1u) {
    const uint i = c * 16u + firstbitlow(v);
    o ^= (am_flips[p * 24u + (i >> 1)] >> ((i & 1u) * 16u)) & 0xFFFFu;
  }
  return o;
}
uint am_pattern_offset(uint p, uint x, uint y, uint z) { return am_flip_bits(p, 0u, x) ^ am_flip_bits(p, 1u, y) ^ am_flip_bits(p, 2u, z); }
uint am_pattern_block_log2(uint p) { return am_block_log2[p]; }
)";
}

}  // namespace am::rt::d3d12x

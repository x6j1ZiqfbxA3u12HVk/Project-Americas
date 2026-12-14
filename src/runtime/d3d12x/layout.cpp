#include "runtime/d3d12x/layout.h"

#include <algorithm>
#include <atomic>
#include <bit>

#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/swizzle.h"
#include "runtime/log.h"

namespace am::rt::d3d12x {
namespace {

constexpr uint64_t k4K = 4096, k64K = 65536;

// RDNA's swizzle modes by usage: Z for depth, R for render targets and storage, S for sampled
// textures; the _X variants (4 KiB: 20-23, 64 KiB: 24-27) are the GPU's usual choice.
constexpr uint32_t kS4K = 21, kZ64K = 24, kS64K = 25, kR64K = 27;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

FormatSize element_of(uint32_t format) {
  FormatSize f = format_size(format);
  if (!f.bytes) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("d3d12x: no size for format %u; assuming 4 bytes per texel", format);
    }
    f = {4, 1};
  }
  return f;
}

uint32_t mip_count(const D3D12_RESOURCE_DESC& d) {
  if (d.MipLevels) return d.MipLevels;
  const bool is_3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  uint64_t largest = std::max<uint64_t>({d.Width, d.Height, is_3d ? d.DepthOrArraySize : 1u});
  uint32_t n = 0;
  while (largest) {
    ++n;
    largest >>= 1;
  }
  return std::max(n, 1u);
}

}  // namespace

uint32_t swizzle_block_bytes(uint32_t mode) {
  if (mode <= 3) return 256;  // linear (256-byte pitch alignment) and the 256-byte modes
  if (mode <= 7 || (mode >= 20 && mode <= 23)) return 4096;
  return 65536;
}

uint32_t suggest_swizzle_mode(const D3D12_RESOURCE_DESC& d) {
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) return 0;
  const bool depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
  const bool target =
      (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
  if (depth) return kZ64K;
  if (target) return kR64K;
  // Small sampled textures get 4 KiB blocks: when the description asks for 4 KiB alignment
  // (D3D12's small-resource rule) or the first mip is smaller than one 64 KiB block. Render
  // targets and depth always get 64 KiB blocks, as in D3D12.
  const FormatSize f = element_of(d.Format);
  const uint64_t w = (d.Width + f.block - 1) / f.block, h = (uint64_t{d.Height} + f.block - 1) / f.block;
  const bool small_texture = d.Alignment == k4K || w * h * f.bytes < k64K;
  const bool single_sample = d.SampleDesc.Count <= 1;
  return small_texture && single_sample ? kS4K : kS64K;
}

uint32_t swizzle_mode_of(const D3D12_RESOURCE_DESC& d) {
  const uint32_t layout = static_cast<uint32_t>(d.Layout);
  if ((layout & ~0xFFu) == kLayoutSwizzleFlag && (layout & 0xFF) <= 31) return layout & 0xFF;
  return suggest_swizzle_mode(d);
}

// A 3D texture in an S or D mode: thick, as AMD's address library lays it out for GFX10
// (gfx10addrlib.cpp ComputeSurfaceInfoMacroTiled; addrlib's HwlIsThick, ComputeThickBlockDimension,
// GetMipTailDim and GetMaxNumMipsInTail): blocks of 3D micro tiles (16x8x8 elements of 1 byte down to
// 4x4x4 of 16, a KiB each) grown by the block's size, a KiB times 4 (4 KiB: height and depth doubled,
// 16x16x16 elements of 1 byte to 4x8x8 of 16) or 64 (64 KiB: each side times 4); mips stored whole
// from the smallest up, after the mip tail's block, which holds the mips that fit its shape (the
// block with one side halved: the height for 4 KiB, the width for 64 KiB), at most 5 of them (4 KiB)
// or 10 (64 KiB). Mips in the tail are left out (`mips` is the count above it); a chain all in the
// tail is not laid out. The address library keeps the depth slabs of every mip together (the chain's
// first block-deep slab, then the next); this model keeps each mip whole, which is the same for
// textures of one mip or one slab, the only thick ones the game has made (runs 93, 94: 17x17x17, one mip).
static bool texture_layout_thick(const D3D12_RESOURCE_DESC& d, const FormatSize& f, TextureLayout& out) {
  static constexpr uint32_t kMicro[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};  // Block1K_3d
  const int lg = std::countr_zero(f.bytes);
  if (lg > 4 || !std::has_single_bit(f.bytes)) return false;
  const uint32_t block_bytes = swizzle_block_bytes(out.swizzle_mode);
  const uint32_t block_log2 = std::countr_zero(block_bytes);
  const uint32_t kib_log2 = block_log2 - 10, even = kib_log2 / 3, rest = kib_log2 % 3;
  const uint32_t bw = kMicro[lg][0] << even, bh = kMicro[lg][1] << (even + rest / 2), bd = kMicro[lg][2] << (even + (rest ? 1 : 0));
  uint32_t tail_w = bw, tail_h = bh;
  if (block_log2 % 3 == 0) tail_h >>= 1;
  else if (block_log2 % 3 == 1) tail_w >>= 1;
  const uint32_t effective_log2 = block_log2 - (block_log2 - 8) / 3;
  const uint32_t max_in_tail = effective_log2 <= 11 ? 1 + (1u << (effective_log2 - 9)) : effective_log2 - 4;
  out.thick = true;
  out.block_bytes = block_bytes;
  out.block_width = bw;
  out.block_height = bh;
  out.block_depth = bd;
  out.layers = 1;
  const uint32_t w0 = static_cast<uint32_t>((d.Width + f.block - 1) / f.block), h0 = (d.Height + f.block - 1) / f.block;
  const uint32_t d0 = std::max<uint32_t>(d.DepthOrArraySize, 1);
  const uint32_t total = mip_count(d);
  uint32_t first_tail = total;
  for (uint32_t m = 0; total > 1 && m < total; ++m) {
    if (std::max(w0 >> m, 1u) <= tail_w && std::max(h0 >> m, 1u) <= tail_h && total - m <= max_in_tail) {
      first_tail = m;
      break;
    }
  }
  if (first_tail == 0) return false;
  uint64_t at = 0, chain_slice = 0;
  if (first_tail < total) {
    at = block_bytes * align_up(std::max(d0 >> first_tail, 1u), bd) / bd;
    chain_slice += block_bytes / bd;
  }
  std::vector<SubresourceLayout> chain(first_tail);
  for (int m = static_cast<int>(first_tail) - 1; m >= 0; --m) {
    SubresourceLayout& s = chain[m];
    s.width_elements = std::max(w0 >> m, 1u);
    s.rows = std::max(h0 >> m, 1u);
    s.depth = std::max(d0 >> m, 1u);
    s.row_pitch = static_cast<uint32_t>(align_up(s.width_elements, bw) * f.bytes);
    s.padded_rows = static_cast<uint32_t>(align_up(s.rows, bh));
    s.offset = at;
    s.size = uint64_t{s.row_pitch} * s.padded_rows * align_up(s.depth, bd);
    at += s.size;
    chain_slice += uint64_t{s.row_pitch} * s.padded_rows;
  }
  out.mips = first_tail;
  out.first_tail_mip = first_tail;
  out.subresources = std::move(chain);
  out.alignment = block_bytes;
  out.size = align_up(std::max(chain_slice * align_up(d0, bd), at), block_bytes);
  return true;
}

static bool texture_layout_one(const D3D12_RESOURCE_DESC& d, TextureLayout& out) {
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
      d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
    return false;
  }
  if (!d.Width || !d.Height) return false;
  out = {};
  const FormatSize f = element_of(d.Format);
  out.element_bytes = f.bytes;
  out.element_texels = f.block;
  out.swizzle_mode = swizzle_mode_of(d);
  // Elements of a size that is not a power of two (96-bit formats) only exist linear.
  if (!std::has_single_bit(f.bytes)) out.swizzle_mode = 0;
  const bool linear = out.swizzle_mode == 0;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && swizzle_is_thick(out.swizzle_mode) &&
      swizzle_block_bytes(out.swizzle_mode) >= k4K && d.SampleDesc.Count <= 1) {
    return texture_layout_thick(d, f, out);
  }
  out.block_bytes = swizzle_block_bytes(out.swizzle_mode);
  if (!linear) {
    const uint32_t n = std::countr_zero(out.block_bytes) - std::countr_zero(f.bytes);
    out.block_width = 1u << ((n + 1) / 2);
    out.block_height = 1u << (n / 2);
  }
  const bool is_3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  out.mips = mip_count(d);
  out.layers = is_3d ? 1 : std::max<uint32_t>(d.DepthOrArraySize, 1);
  out.samples = std::max<uint32_t>(d.SampleDesc.Count, 1);

  // One layer's mip chain.
  std::vector<SubresourceLayout> chain(out.mips);
  out.first_tail_mip = out.mips;
  uint64_t at = 0;
  // Placed by the tail model below, smallest first, also when no mip is small enough for the tail
  // (addrlib's ComputeSurfaceInfoMacroTiled; ref\larp larp-formats texture.rs `tiled`). The loop
  // after it is for the other layouts only: run after this one too (a chain whose smallest mip is
  // wider than the tail: a 2048x128 BC7 of 6 mips), it placed the mips again largest first from
  // this chain's end, past the texture into the next one's memory (run cloth-metal-lab: the
  // inmates' cloth read its metalness from another texture's bytes).
  bool placed = false;
  if (!linear && !is_3d && out.samples == 1 && out.mips > 1 && out.block_bytes >= k4K) {
    placed = true;
    // With a mip tail (see layout.h).
    const uint32_t block_log2 = std::countr_zero(out.block_bytes);
    const uint32_t max_in_tail = block_log2 - 4;  // 8 for 4 KiB blocks, 12 for 64 KiB
    const uint32_t tail_w = out.block_width / 2, tail_h = out.block_height;
    const uint64_t w0 = (d.Width + f.block - 1) / f.block, h0 = (uint64_t{d.Height} + f.block - 1) / f.block;
    // Mip sizes for placement: mip 0's elements halved, rounding up.
    const auto padded = [](uint64_t elements, uint32_t m) { return static_cast<uint32_t>((elements + (1ull << m) - 1) >> m); };
    for (uint32_t m = 0; m < out.mips; ++m) {
      if (padded(w0, m) <= tail_w && padded(h0, m) <= tail_h && out.mips - m <= max_in_tail) {
        out.first_tail_mip = m;
        break;
      }
    }
    const int element_log2 = std::countr_zero(f.bytes);
    static constexpr uint32_t kMicro[5][2] = {{16, 16}, {16, 8}, {8, 8}, {8, 4}, {4, 4}};  // 256-byte tiles, in elements
    const uint32_t micro_w = kMicro[std::min(element_log2, 4)][0], micro_h = kMicro[std::min(element_log2, 4)][1];
    // Standard mips from the smallest up, after the tail.
    at = out.first_tail_mip < out.mips ? out.block_bytes : 0;
    for (int m = static_cast<int>(out.first_tail_mip) - 1; m >= 0; --m) {
      SubresourceLayout& s = chain[m];
      const uint64_t w = std::max<uint64_t>(d.Width >> m, 1), h = std::max<uint64_t>(d.Height >> m, 1);
      s.width_elements = static_cast<uint32_t>((w + f.block - 1) / f.block);
      s.rows = static_cast<uint32_t>((h + f.block - 1) / f.block);
      s.row_pitch = static_cast<uint32_t>(align_up(padded(w0, m), out.block_width) * f.bytes);
      s.padded_rows = static_cast<uint32_t>(align_up(padded(h0, m), out.block_height));
      s.offset = at;
      s.size = uint64_t{s.row_pitch} * s.padded_rows;
      at += s.size;
    }
    uint32_t pitch = tail_w, rows = tail_h;
    for (uint32_t m = out.first_tail_mip; m < out.mips; ++m) {
      SubresourceLayout& s = chain[m];
      const uint64_t w = std::max<uint64_t>(d.Width >> m, 1), h = std::max<uint64_t>(d.Height >> m, 1);
      s.width_elements = static_cast<uint32_t>((w + f.block - 1) / f.block);
      s.rows = static_cast<uint32_t>((h + f.block - 1) / f.block);
      const uint32_t slot = max_in_tail - 1 - (m - out.first_tail_mip);
      const uint32_t byte = slot > 6 ? 16u << slot : slot << 8;
      // The byte offset's bits from 8 up: odd ones x, even ones y, in 256-byte tiles.
      uint32_t x = 0, y = 0;
      for (uint32_t b = 0; b < 6; ++b) {
        x |= ((byte >> (9 + 2 * b)) & 1) << b;
        y |= ((byte >> (8 + 2 * b)) & 1) << b;
      }
      s.in_tail = true;
      s.tail_x = x * micro_w;
      s.tail_y = y * micro_h;
      s.offset = 0;  // the tail block, at the chain's start
      s.row_pitch = pitch * f.bytes;
      s.padded_rows = rows;
      s.size = std::min<uint64_t>(uint64_t{pitch} * rows * f.bytes, out.block_bytes);
      pitch = std::max(pitch >> 1, micro_w);
      rows = std::max(rows >> 1, micro_h);
    }
  }
  for (uint32_t m = 0; !placed && m < out.mips; ++m) {
    const uint64_t w = std::max<uint64_t>(d.Width >> m, 1), h = std::max<uint64_t>(d.Height >> m, 1);
    SubresourceLayout& s = chain[m];
    s.width_elements = static_cast<uint32_t>((w + f.block - 1) / f.block);
    s.rows = static_cast<uint32_t>((h + f.block - 1) / f.block);
    s.depth = is_3d ? std::max<uint32_t>(d.DepthOrArraySize >> m, 1) : 1;
    if (linear) {
      s.row_pitch = static_cast<uint32_t>(align_up(uint64_t{s.width_elements} * f.bytes, 256));
      s.padded_rows = s.rows;
      at = align_up(at, 256);
    } else {
      s.row_pitch = static_cast<uint32_t>(align_up(s.width_elements, out.block_width) * f.bytes);
      s.padded_rows = static_cast<uint32_t>(align_up(s.rows, out.block_height));
    }
    s.offset = at;
    s.size = uint64_t{s.row_pitch} * s.padded_rows * s.depth * out.samples;
    at += s.size;
  }
  if (out.first_tail_mip < out.mips && at < out.block_bytes) at = out.block_bytes;
  const uint64_t layer_stride = align_up(at, out.block_bytes);
  out.subresources.reserve(uint64_t{out.mips} * out.layers);
  for (uint32_t l = 0; l < out.layers; ++l) {
    for (const SubresourceLayout& s : chain) {
      SubresourceLayout t = s;
      t.offset += layer_stride * l;
      out.subresources.push_back(t);
    }
  }
  out.alignment = out.block_bytes >= k64K || out.samples > 1 ? k64K : k4K;
  out.size = align_up(layer_stride * out.layers, out.alignment);
  return true;
}


// The console's depth formats with stencil keep two planes, one after the other (the SDK docs'
// texture layouts: a DEPTH plane, then a STENCIL plane; each is its own subresources, D3D12's
// plane slice): the depth plane in 32 bits (formats 19-22 and the 24-bit ones, 44-47) or 16
// (118-120), then 8 bits of stencil, each laid out in the texture's swizzle mode. Laid out as
// one plane of 8 bytes (or 2) a texel, copies of the depth plane out of the main depth buffer
// were left undone ("between element sizes").
bool texture_layout(const D3D12_RESOURCE_DESC& d, TextureLayout& out) {
  uint32_t depth_plane = 0;
  switch (static_cast<uint32_t>(d.Format)) {
    case 19: case 20: case 21: case 22: case 44: case 45: case 46: case 47: depth_plane = 39; break;  // R32_TYPELESS
    case 118: case 119: case 120: depth_plane = 53; break;  // R16_TYPELESS
    default: return texture_layout_one(d, out);
  }
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return texture_layout_one(d, out);
  D3D12_RESOURCE_DESC p = d;
  p.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(kLayoutSwizzleFlag | swizzle_mode_of(d));  // the texture's mode for both planes
  p.Format = static_cast<DXGI_FORMAT>(depth_plane);
  TextureLayout stencil;
  if (!texture_layout_one(p, out)) return false;
  p.Format = DXGI_FORMAT_R8_TYPELESS;
  if (!texture_layout_one(p, stencil)) return false;
  for (SubresourceLayout& s : out.subresources) {
    s.element_bytes = out.element_bytes;
    s.block_width = out.block_width;
    s.block_bytes = out.block_bytes;
  }
  const uint64_t at = align_up(out.size, std::max<uint64_t>(stencil.alignment, 1));
  for (SubresourceLayout s : stencil.subresources) {
    s.offset += at;
    s.plane = 1;
    s.element_bytes = stencil.element_bytes;
    s.block_width = stencil.block_width;
    s.block_bytes = stencil.block_bytes;
    out.subresources.push_back(s);
  }
  out.planes = 2;
  out.alignment = std::max(out.alignment, stencil.alignment);
  out.size = align_up(at + stencil.size, out.alignment);
  return true;
}

TextureLayout layout_plane(const TextureLayout& l, uint32_t plane) {
  if (l.planes < 2) return l;
  TextureLayout out = l;
  out.subresources.clear();
  for (const SubresourceLayout& s : l.subresources) {
    if (s.plane != plane) continue;
    out.subresources.push_back(s);
    out.subresources.back().plane = 0;
  }
  if (!out.subresources.empty()) {
    const SubresourceLayout& s = out.subresources.front();
    out.element_bytes = s.element_bytes;
    out.block_width = s.block_width;
    out.block_bytes = s.block_bytes;
    out.block_height = std::max<uint32_t>(s.block_bytes / std::max(s.element_bytes, 1u) / std::max(s.block_width, 1u), 1u);
  }
  out.planes = 1;
  return out;
}

}  // namespace am::rt::d3d12x

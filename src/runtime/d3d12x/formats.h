#pragma once

// DXGI formats: how many bytes a texel (or a compressed block) takes.

#include <cstdint>

namespace am::rt::d3d12x {

struct FormatSize {
  uint32_t bytes = 0;  // per texel, or per block for block-compressed formats; 0: unknown
  uint32_t block = 1;  // block width and height in texels (4 for BC formats)
};

FormatSize format_size(uint32_t dxgi_format);

// The console's own formats, which D3D12 on PC lacks, as the host's nearest: 16-bit depth with
// stencil (118, DXGI_FORMAT_D16_UNORM_S8_UINT) as 24-bit depth with stencil, its depth and
// stencil views (119 R16_UNORM_X8_TYPELESS, 120 X16_TYPELESS_G8_UINT) likewise; the 10-bit floats
// with 2-bit alpha (116 R10G10B10_7E3_A2_FLOAT, 117 R10G10B10_6E4_A2_FLOAT) as 16-bit floats.
// Other formats as they are.
uint32_t host_format(uint32_t dxgi_format);

}  // namespace am::rt::d3d12x

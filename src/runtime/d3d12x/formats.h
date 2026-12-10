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
// The format of a texture made from title memory: the 16-bit depth formats' planes as the colour
// formats of their bytes there, R16_UNORM (118, 119: the depth plane, 2 bytes a texel) and
// R8_UINT (120: the stencil plane), as the reference makes their depth plane (R16); else
// host_format's. Its depth formats are for depth targets: D3D12 makes a texture of one without
// the depth flag, but any view of it removes the device (runs 74 and 76: a 1280x720 texture of 119
// from title memory as R24_UNORM_X8_TYPELESS, 0x887a0001).
uint32_t title_texture_format(uint32_t dxgi_format);
// Of a texture of the 16-bit depth with stencil (118-120) made from title memory, the plane its
// view reads, which is the one plane the texture has (title_texture_format): 1, the stencil
// plane, for a view of 120; else 0, the depth plane. -1 for other formats. Its layout keeps that
// plane only (layout_plane): with both, uploads copied the stencil plane into a subresource the
// host texture lacks (run 78's debug layer: CopyTextureRegion of subresource 1 of 1, and its
// footprint's depth of -1 in the texel upload's Dispatch, 5 x 720 x 4294967295 groups).
int title_texture_plane(uint32_t resource_format, uint32_t view_format);

}  // namespace am::rt::d3d12x

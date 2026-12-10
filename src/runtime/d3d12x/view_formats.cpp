#include "runtime/d3d12x/bindings_internal.h"

#include <tuple>

namespace am::rt::d3d12x {

// A texture view the host accepts, from the title's (host.h).
// A typeless colour format's member a view reads it as when the view names no type of its own:
// float, or unorm for the 8- and 10-bit families (D3D12 takes no typeless shader view; the
// title's views of these were refused, and shaders read zeros through them).
DXGI_FORMAT typed_member(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS: return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
  }
}

// The typeless group a format belongs to (D3D12 casts a view only within its resource's group);
// a format of no group is its own.
uint32_t format_family(DXGI_FORMAT f) {
  static constexpr std::pair<uint32_t, uint32_t> kGroups[] = {
      {1, 4}, {5, 8}, {9, 14}, {15, 18}, {19, 22}, {23, 25}, {27, 32}, {33, 38}, {39, 43}, {44, 47}, {48, 52}, {53, 59},
      {60, 64}, {70, 72}, {73, 75}, {76, 78}, {79, 81}, {82, 84}, {94, 96}, {97, 99}};
  const uint32_t n = static_cast<uint32_t>(f);
  for (const auto& [first, last] : kGroups) {
    if (n >= first && n <= last) return first;
  }
  if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
  if (f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8X8_TYPELESS;
  return n;
}

// What a texture of `f` is read as when the view asked for doesn't fit it: its depth (a depth
// format's or its typeless group's), else its typed member.
DXGI_FORMAT readable_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return typed_member(f);
  }
}

namespace {

// Of a view's format, what each of the console format's channels X-W is (a T#'s selects name the
// format's channels, a D3D12 mapping the view format's components, 0-3, or 4 zero, 5 one).
// B8G8R8A8 is the console's 8_8_8_8 with its channels Z Y X W (bind_texture_view's selects); a
// depth texture's stencil view (X24_TYPELESS_G8_UINT, X32_TYPELESS_G8X24_UINT) holds the
// console's 8-bit stencil, channel X, in component 1, and no other channel. Our own T#s of
// formats without a console code (256 + DXGI: view_format_code) name the view format's own
// components (bind_texture_view writes them so).
using Channels = std::array<uint32_t, 4>;
constexpr Channels kInOrder = {0, 1, 2, 3};
Channels channel_components(uint32_t tsharp_format, DXGI_FORMAT view) {
  if (tsharp_format >= 256) return kInOrder;
  switch (view) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return {2, 1, 0, 3};
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
      return {1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
              D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1};
    default: return kInOrder;
  }
}

constexpr uint32_t kAlwaysSet = D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;

// (census) The views whose T# routes channels other than in the view format's own order: each
// kind (selects, T# format, view format) said once, with the count of such views so far.
void note_selects(const uint32_t words[8], DXGI_FORMAT view, uint32_t mapping) {
  if (mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) return;
  static std::atomic<uint64_t> views{0};
  const uint64_t n = views.fetch_add(1, std::memory_order_relaxed) + 1;
  static std::mutex lock;
  static std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
  const uint32_t sel = words[3] & 0xFFF, format = (words[1] >> 20) & 0x1FF;
  std::lock_guard g(lock);
  if (seen.size() >= 64 || !seen.insert({sel, format, static_cast<uint32_t>(view)}).second) return;
  static constexpr char kSel[] = "01??XYZW";
  logf("gpu: a T# routes its channels %c%c%c%c (format %u, type %u, %ux%u) through a view of format %u: mapping 0x%x (%llu such views so far)",
       kSel[sel & 7], kSel[(sel >> 3) & 7], kSel[(sel >> 6) & 7], kSel[(sel >> 9) & 7], format, words[3] >> 28,
       ((((words[2] & 0x3FFF) << 2) | (words[1] >> 30)) + 1), ((words[2] >> 14) & 0xFFFF) + 1, static_cast<uint32_t>(view), mapping,
       static_cast<unsigned long long>(n));
}

}  // namespace

uint32_t tsharp_mapping(const uint32_t words[8], DXGI_FORMAT view) {
  const Channels at = channel_components((words[1] >> 20) & 0x1FF, view);
  uint32_t mapping = kAlwaysSet;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t sel = (words[3] >> (3 * i)) & 7;  // 0 zero, 1 one, 4-7 X-W (2 and 3 are reserved: zero)
    const uint32_t from = sel >= 4 ? at[sel - 4]
                          : sel == 1 ? uint32_t{D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1}
                                     : uint32_t{D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0};
    mapping |= from << (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * i);
  }
  return mapping;
}

uint32_t tsharp_selects(uint32_t format, uint32_t mapping) {
  if (!(mapping & kAlwaysSet)) mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;  // none given (a zeroed description)
  const Channels at = channel_components(view_format_code(format), static_cast<DXGI_FORMAT>(format));
  uint32_t selects = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t from = (mapping >> (D3D12_SHADER_COMPONENT_MAPPING_SHIFT * i)) & D3D12_SHADER_COMPONENT_MAPPING_MASK;
    uint32_t sel = from == D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 ? 1u : 0u;
    for (uint32_t c = 0; c < 4 && from <= 3; ++c) {
      if (at[c] == from) sel = 4 + c;
    }
    selects |= sel << (3 * i);
  }
  return selects;
}

bool host_view_desc(ID3D12Device* device, DXGI_FORMAT resource_format, const uint32_t tsharp[8], D3D12_SHADER_RESOURCE_VIEW_DESC& v,
                    UINT mips, uint32_t& image_flags, ID3D12Resource* texture) {
  resource_format = static_cast<DXGI_FORMAT>(host_format(resource_format));  // the console's own formats: the host's
  DXGI_FORMAT f = static_cast<DXGI_FORMAT>(host_format(v.Format ? v.Format : resource_format));
  UINT plane = 0;
  image_flags = shader::kImageFloat;
  // A depth texture: its depth in the one format the host reads that plane as, whatever the view
  // says (the console's 16-bit depth is 24-bit here); an 8-bit view is of its stencil (the
  // console's own plane), read on plane 1 as unsigned integers. D3D12 takes no other view of it.
  DXGI_FORMAT depth_view = DXGI_FORMAT_UNKNOWN, stencil_view = DXGI_FORMAT_UNKNOWN;
  switch (resource_format) {
    case DXGI_FORMAT_D32_FLOAT: depth_view = DXGI_FORMAT_R32_FLOAT; break;
    case DXGI_FORMAT_D16_UNORM: depth_view = DXGI_FORMAT_R16_UNORM; break;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
      depth_view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      stencil_view = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
      break;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
      depth_view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
      stencil_view = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
      break;
    default: break;
  }
  if (depth_view) {
    switch (f) {
      case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
      case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
      case DXGI_FORMAT_R8_TYPELESS:
      case DXGI_FORMAT_R8_UINT:
      case DXGI_FORMAT_R8_SINT:
      case DXGI_FORMAT_R8_UNORM:
      case DXGI_FORMAT_R8_SNORM:
        if (!stencil_view) {
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            logf("gpu: no stencil view (format %u) of depth texture format %u: it has no stencil", f, resource_format);
          }
          return false;
        }
        f = stencil_view;
        plane = 1;
        image_flags = shader::kImageUint;
        break;
      default: f = depth_view; break;
    }
  } else {
    // Another texture: depth formats in its views as their readable twins.
    switch (f) {
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_TYPELESS: f = DXGI_FORMAT_R32_FLOAT; break;
      case DXGI_FORMAT_D16_UNORM:
      case DXGI_FORMAT_R16_TYPELESS: f = DXGI_FORMAT_R16_UNORM; break;
      default: f = typed_member(f); break;
    }
  }
  // A view D3D12 cannot cast from the texture's format is an invalid call that removes the device
  // (run 1203-0225: a T# of a depth with stencil, R32_FLOAT_X8X24, on the 32-bit depth texture
  // the title placed at the same memory, R32_TYPELESS). It reads the texture's own format.
  // A texture made castable to the view's format (relaxed casting, host_resources.cpp
  // create_castable) takes the view as asked: the lighting's R32_UINT results read as
  // R9G9B9E5 through the title's own views. Read as R32_UINT instead, the light PS 630380d5 took
  // the raw bits as a float (red hugely negative, green and blue 0) and the world's light target
  // went negative (frame lab, run 1203-1147).
  const bool cast = texture && host_texture_castable(texture, static_cast<uint32_t>(f));
  if (resource_format && !cast && format_family(f) != format_family(resource_format)) {
    const DXGI_FORMAT own = readable_format(resource_format);
    const bool stencil = plane == 1 || f == DXGI_FORMAT_X24_TYPELESS_G8_UINT || f == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a shader view of format %u on a texture of format %u: %s", f, resource_format,
           stencil ? "a stencil view of a texture without one, not made" : ("read as " + std::to_string(own)).c_str());
    }
    if (stencil || format_family(own) != format_family(resource_format)) return false;
    f = own;
  }
  D3D12_FEATURE_DATA_FORMAT_SUPPORT support{f, {}, {}};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
      !(support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: no shader view of format %u (texture format %u): not one the host reads", f, resource_format);
    }
    return false;
  }
  v.Format = f;
  // The T#'s channel selects (DST_SEL), as the console's fetch applies them (the GDK's
  // D3D12_SHADER_COMPONENT_MAPPING: the view routes the fetched components to the shader's).
  v.Shader4ComponentMapping = tsharp_mapping(tsharp, f);
  note_selects(tsharp, f, v.Shader4ComponentMapping);
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Texture2D = {0, mips, plane, 0.0f};
  return true;
}

uint32_t image_format(uint32_t dxgi) {
  switch (typed_member(static_cast<DXGI_FORMAT>(dxgi))) {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8_SNORM: return 2;
    case DXGI_FORMAT_R8_UINT: return 5;
    case DXGI_FORMAT_R16_UNORM: return 7;
    case DXGI_FORMAT_R16_FLOAT: return 13;
    case DXGI_FORMAT_R8G8_UNORM: return 14;
    case DXGI_FORMAT_R32_UINT: return 20;
    case DXGI_FORMAT_R32_FLOAT: return 22;
    case DXGI_FORMAT_R16G16_FLOAT: return 29;
    case DXGI_FORMAT_R11G11B10_FLOAT: return 36;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 50;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: return 56;
    case DXGI_FORMAT_R32G32_FLOAT: return 64;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 71;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 77;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 130;
    case DXGI_FORMAT_BC1_UNORM: return 169;
    case DXGI_FORMAT_BC1_UNORM_SRGB: return 170;
    case DXGI_FORMAT_BC2_UNORM: return 171;
    case DXGI_FORMAT_BC2_UNORM_SRGB: return 172;
    case DXGI_FORMAT_BC3_UNORM: return 173;
    case DXGI_FORMAT_BC3_UNORM_SRGB: return 174;
    case DXGI_FORMAT_BC4_UNORM: return 175;
    case DXGI_FORMAT_BC4_SNORM: return 176;
    case DXGI_FORMAT_BC5_UNORM: return 177;
    case DXGI_FORMAT_BC5_SNORM: return 178;
    case DXGI_FORMAT_BC6H_UF16: return 179;
    case DXGI_FORMAT_BC6H_SF16: return 180;
    case DXGI_FORMAT_BC7_UNORM: return 181;
    case DXGI_FORMAT_BC7_UNORM_SRGB: return 182;
    default: return 0;
  }
}

// The format field of a T# we write for a view: the console's image format, or for a format
// without one, 256 + the DXGI format (the field has 9 bits; the console's codes are under 256,
// and texture_from_descriptor never takes these). The binding table keys images by their whole
// T#: with 0 for every such format, a depth-stencil texture's depth view (R32_FLOAT_X8X24) and
// stencil view (X32_TYPELESS_G8X24_UINT) had the same T#, one of them was lost, and the
// deferred lights' read of the stencil plane (each pixel's material class and flags, `.y`) got
// zeros: no light reached any surface (frame lab, run 1202-0642).
uint32_t view_format_code(uint32_t dxgi) {
  const uint32_t code = image_format(dxgi);
  return code ? code : 256u + (dxgi & 0xFFu);
}

}  // namespace am::rt::d3d12x

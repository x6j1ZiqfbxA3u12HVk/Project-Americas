// Views and descriptor copies (device slots 17-25, which follow D3D12's order), and resource
// allocation sizes (slots 25 and 108).
//
// On the console a descriptor is memory the title owns: its own code copies descriptors and the
// GPU reads them. Each view therefore writes a small record into its descriptor slot (which view,
// of which resource); copies move those records like any memory, so a copied descriptor keeps
// its meaning. The GPU back end will turn records into host descriptors.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/object.h"
#include "runtime/log.h"

namespace am::rt::d3d12x {
namespace {

constexpr uint32_t kRecordMagic = 0x56444D41;  // "AMDV"

// Structure: a view of a ray-tracing structure, `resource` the title's address of it (the host's
// view of it is made where the slot is: native_views.cpp, ray_tracing.cpp rt_structure_view).
enum class ViewKind : uint16_t { Null = 0, Cbv, Srv, Uav, Rtv, Dsv, Sampler, Structure };

// The first 16 bytes of every descriptor slot we write (sampler slots are only 16 bytes).
struct Record {
  uint32_t magic;
  ViewKind kind;
  uint16_t format;
  uint64_t resource;  // the resource object, or a GPU address for CBVs
};
static_assert(sizeof(Record) == 16);

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// Views of depth textures, once per resource, kind and format (the log names a resource as the
// world frame's description does, #<address bits>): whether the title reads or writes a depth
// texture's planes through views (a writable view of a depth texture has no host texture to go
// to: our depth textures have no unordered access).
void note_depth_view(const Object* resource, const D3D12_RESOURCE_DESC& d, const char* kind, uint32_t format) {
  if (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return;
  static std::mutex lock;
  static std::set<std::tuple<const Object*, std::string, uint32_t>> seen;
  std::lock_guard g(lock);
  if (seen.size() >= 256 || !seen.insert({resource, kind, format}).second) return;
  logf("d3d12x: %s of depth texture #%04llx (%llux%u, format %u, flags 0x%x) in format %u", kind,
       static_cast<unsigned long long>((reinterpret_cast<uint64_t>(resource) >> 4) & 0xFFFF), static_cast<unsigned long long>(d.Width),
       d.Height, d.Format, d.Flags, format);
}

void write_record(uint64_t dest, ViewKind kind, uint32_t format, uint64_t resource) {
  if (!dest) return;
  Record r{kRecordMagic, kind, static_cast<uint16_t>(format), resource};
  std::memcpy(reinterpret_cast<void*>(dest), &r, sizeof r);
}

// A render-target or depth view's subresource, after its record (their descriptors are 64 bytes,
// copied whole by CopyDescriptors): which mip and slices the view draws into. Dropped, every view
// of a texture drew into its first mip and slice: the bloom's levels landed one inside another in
// its top-left corner, smaller each time, and a shadow map's faces all in its first.
constexpr uint32_t kSubresourceMagic = 0x53444D41;  // "AMDS"
struct Subresource {
  uint32_t magic;
  uint16_t mip, first_slice, slices, unused;
};
static_assert(sizeof(Record) + sizeof(Subresource) <= 64);

uint16_t clamp16(UINT v) { return v >= 0xFFFF ? 0 : static_cast<uint16_t>(v); }  // (UINT(-1): all of them, as 0)

void write_target_record(uint64_t dest, ViewKind kind, uint32_t format, uint64_t resource, UINT mip, UINT first_slice, UINT slices) {
  if (!dest) return;
  write_record(dest, kind, format, resource);
  const Subresource s{kSubresourceMagic, clamp16(mip), clamp16(first_slice), clamp16(slices), 0};
  std::memcpy(reinterpret_cast<void*>(dest + sizeof(Record)), &s, sizeof s);
}

// A CBV is a buffer descriptor (V#) over its range, the slot's other 16 bytes zero: translated
// shaders read it with s_buffer_load as the console GPU does, and native heaps make a CBV from
// the V#'s address and size (all a CBV is; no buffer-view entry). The title's inlined
// CreateConstantBufferView comes here too (device.cpp, byte +0x18): whole, a slot keeps nothing
// of the view before it.
void WINAPI create_cbv(Object* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, uint64_t dest) {
  const ViewWritten written{dest, D3D12_DESCRIPTOR_RANGE_TYPE_CBV};  // (made on the host at the call: native_views.h)
  trace(self, 17, "CreateConstantBufferView", reinterpret_cast<uint64_t>(desc), dest, 0);
  if (!dest) return;
  uint32_t v[8] = {};
  if (desc) encode_buffer_descriptor(v, desc->BufferLocation, desc->SizeInBytes, 0);
  std::memcpy(reinterpret_cast<void*>(dest), v, sizeof v);
}

void WINAPI create_srv(Object* self, Object* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, uint64_t dest) {
  const ViewWritten written{dest, D3D12_DESCRIPTOR_RANGE_TYPE_SRV};
  trace(self, 18, "CreateShaderResourceView", reinterpret_cast<uint64_t>(resource), reinterpret_cast<uint64_t>(desc), dest);
  if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {  // no resource: the structure's address
    write_record(dest, ViewKind::Structure, 0, desc->RaytracingAccelerationStructure.Location);
    return;
  }
  // What translated shaders read: a V# for buffers, a T# for textures (the GPU's own texture for
  // render and depth targets, which the GPU draws into).
  D3D12_RESOURCE_DESC d{};
  uint64_t address = 0;
  if (resource && dest && resource_memory(resource, &d, &address)) {
    note_depth_view(resource, d, "SRV", desc ? desc->Format : d.Format);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    if (desc) {
      v = *desc;
    } else {
      v.Format = d.Format;
      v.ViewDimension = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_SRV_DIMENSION_BUFFER : D3D12_SRV_DIMENSION_TEXTURE2D;
    }
    const bool target = (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && target) {
      uint32_t words[8] = {};
      bind_texture_view(d, v, address, words, host_texture(resource));
      std::memcpy(reinterpret_cast<void*>(dest), words, sizeof words);
      return;
    }
    if (desc || d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
      write_shader_view(dest, &d, v, address);
      return;
    }
  }
  write_record(dest, resource ? ViewKind::Srv : ViewKind::Null, desc ? desc->Format : 0, reinterpret_cast<uint64_t>(resource));
}

void WINAPI create_uav(Object* self, Object* resource, Object* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                       uint64_t dest) {
  const ViewWritten written{dest, D3D12_DESCRIPTOR_RANGE_TYPE_UAV};
  trace(self, 19, "CreateUnorderedAccessView", reinterpret_cast<uint64_t>(resource), reinterpret_cast<uint64_t>(counter), dest);
  // What translated shaders read and write through: a V# for buffers, a T# for textures (the
  // GPU's own texture, which the table gives a writable view).
  D3D12_RESOURCE_DESC d{};
  uint64_t address = 0;
  if (resource && dest && resource_memory(resource, &d, &address)) {
    note_depth_view(resource, d, "UAV", desc ? desc->Format : d.Format);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {  // (diagnosis) texture UAVs: each size and format once
      static std::mutex uav_lock;
      static std::set<std::tuple<uint64_t, uint32_t, uint32_t, uint32_t>> uav_seen;
      std::lock_guard g(uav_lock);
      if (uav_seen.size() < 256 && uav_seen.insert({d.Width, d.Height, static_cast<uint32_t>(d.Format), desc ? static_cast<uint32_t>(desc->Format) : 0u}).second) {
        logf("d3d12x: texture UAV #%04llx: %llux%u x%u format %u, flags 0x%x, view format %u dimension %u, at 0x%llx, host %s",
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(resource) >> 4) & 0xFFFF), static_cast<unsigned long long>(d.Width),
             d.Height, d.DepthOrArraySize, d.Format, d.Flags, desc ? desc->Format : 0, desc ? desc->ViewDimension : 0,
             static_cast<unsigned long long>(address), host_texture(resource) ? "yes" : "no");
      }
      // AMERICAS_DUMP_TARGETS: small textures shaders write (the lighting's per-tile masks), with
      // their values.
      if (d.Width * d.Height <= 512 && d.DepthOrArraySize == 1) {
        char label[96];
        std::snprintf(label, sizeof label, "UAV %llux%u f%u #%04llx", static_cast<unsigned long long>(d.Width), d.Height,
                      desc && desc->Format ? desc->Format : d.Format, static_cast<unsigned long long>((reinterpret_cast<uint64_t>(resource) >> 4) & 0xFFFF));
        note_uav_texture(host_texture(resource), d.Format, label);
      }
    }
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      // No description: the whole buffer, raw.
      uint32_t v[8] = {};
      write_buffer_view(v, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, address, d.Width, desc ? desc->Format : 0u, desc ? desc->Buffer.FirstElement : 0,
                        desc ? desc->Buffer.NumElements : 0u, desc ? desc->Buffer.StructureByteStride : 0u,
                        desc ? static_cast<uint32_t>(desc->Buffer.Flags) : static_cast<uint32_t>(D3D12_BUFFER_UAV_FLAG_RAW));
      std::memcpy(reinterpret_cast<void*>(dest), v, sizeof v);
      return;
    }
    if (ID3D12Resource* host = host_texture(resource)) {
      D3D12_SHADER_RESOURCE_VIEW_DESC v{};
      v.Format = desc ? desc->Format : d.Format;
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      // The one mip it writes (every texture kind's UAV starts with its mip): its own T#, so its
      // own views (bind_texture_view). The bloom writes its levels one by one, each through a
      // UAV of that level; taken as the first, each landed in the first level's corner.
      if (desc) {
        switch (desc->ViewDimension) {
          case D3D12_UAV_DIMENSION_TEXTURE1D: v.Texture2D.MostDetailedMip = desc->Texture1D.MipSlice; break;
          case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: v.Texture2D.MostDetailedMip = desc->Texture1DArray.MipSlice; break;
          case D3D12_UAV_DIMENSION_TEXTURE2D: v.Texture2D.MostDetailedMip = desc->Texture2D.MipSlice; break;
          case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: v.Texture2D.MostDetailedMip = desc->Texture2DArray.MipSlice; break;
          case D3D12_UAV_DIMENSION_TEXTURE3D: v.Texture2D.MostDetailedMip = desc->Texture3D.MipSlice; break;
          default: break;
        }
      }
      v.Texture2D.MipLevels = 1;
      // A UAV of the depth plane of the console's 16-bit depth with stencil (118-120) in a 16-bit
      // format: its colour twin, which the plane pass draws into the depth plane (a host depth
      // texture takes no UAV). The tiled lighting writes each pixel's material class there and
      // then tests "equal" against it; written to the depth texture, the classes were dropped and
      // the world was unlit. (The main depth's UAVs stay as they were: it is drawn into too, and
      // the pass would draw an older twin over it.)
      const uint32_t own = static_cast<uint32_t>(d.Format), as = static_cast<uint32_t>(v.Format);
      if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && own >= 118 && own <= 120 && as >= 53 && as <= 59) {
        if (ID3D12Resource* twin = host_depth_twin(resource)) host = twin;
      }
      uint32_t words[8] = {};
      bind_texture_view(d, v, address, words, host);
      std::memcpy(reinterpret_cast<void*>(dest), words, sizeof words);
      return;
    }
  }
  write_record(dest, resource ? ViewKind::Uav : ViewKind::Null, desc ? desc->Format : 0, reinterpret_cast<uint64_t>(resource));
}

void WINAPI create_rtv(Object* self, Object* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, uint64_t dest) {
  trace(self, 20, "CreateRenderTargetView", reinterpret_cast<uint64_t>(resource), reinterpret_cast<uint64_t>(desc), dest);
  UINT mip = 0, first = 0, slices = 0;
  if (desc) {
    switch (desc->ViewDimension) {
      case D3D12_RTV_DIMENSION_TEXTURE1D: mip = desc->Texture1D.MipSlice; break;
      case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        mip = desc->Texture1DArray.MipSlice;
        first = desc->Texture1DArray.FirstArraySlice;
        slices = desc->Texture1DArray.ArraySize;
        break;
      case D3D12_RTV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
      case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        mip = desc->Texture2DArray.MipSlice;
        first = desc->Texture2DArray.FirstArraySlice;
        slices = desc->Texture2DArray.ArraySize;
        break;
      case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        first = desc->Texture2DMSArray.FirstArraySlice;
        slices = desc->Texture2DMSArray.ArraySize;
        break;
      case D3D12_RTV_DIMENSION_TEXTURE3D:
        mip = desc->Texture3D.MipSlice;
        first = desc->Texture3D.FirstWSlice;
        slices = desc->Texture3D.WSize;
        break;
      default: break;
    }
  }
  write_target_record(dest, resource ? ViewKind::Rtv : ViewKind::Null, desc ? desc->Format : 0, reinterpret_cast<uint64_t>(resource), mip, first,
                      slices);
}

void WINAPI create_dsv(Object* self, Object* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, uint64_t dest) {
  trace(self, 21, "CreateDepthStencilView", reinterpret_cast<uint64_t>(resource), reinterpret_cast<uint64_t>(desc), dest);
  UINT mip = 0, first = 0, slices = 0;
  if (desc) {
    switch (desc->ViewDimension) {
      case D3D12_DSV_DIMENSION_TEXTURE1D: mip = desc->Texture1D.MipSlice; break;
      case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        mip = desc->Texture1DArray.MipSlice;
        first = desc->Texture1DArray.FirstArraySlice;
        slices = desc->Texture1DArray.ArraySize;
        break;
      case D3D12_DSV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
      case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        mip = desc->Texture2DArray.MipSlice;
        first = desc->Texture2DArray.FirstArraySlice;
        slices = desc->Texture2DArray.ArraySize;
        break;
      case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        first = desc->Texture2DMSArray.FirstArraySlice;
        slices = desc->Texture2DMSArray.ArraySize;
        break;
      default: break;
    }
  }
  write_target_record(dest, resource ? ViewKind::Dsv : ViewKind::Null, desc ? desc->Format : 0, reinterpret_cast<uint64_t>(resource), mip, first,
                      slices);
}

void WINAPI create_sampler(Object* self, const D3D12_SAMPLER_DESC* desc, uint64_t dest) {
  const ViewWritten written{dest, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER};
  trace(self, 22, "CreateSampler", reinterpret_cast<uint64_t>(desc), dest, 0);
  write_record(dest, ViewKind::Sampler, desc ? static_cast<uint32_t>(desc->Filter) : 0, desc ? native_note_sampler(*desc) : 0);
}

// Device slot 61: CreateSamplerX(console description, destination). The console's description
// is 27 dwords: flags, then magnification, minification and mip filters (1-3), ... Shaders
// build their samplers' words themselves (bindings.cpp); the record keeps the filter, as
// CreateSampler's does: linear magnification, minification and mips as D3D12 numbers them.
void WINAPI create_sampler_x(Object* self, const uint32_t* desc, uint64_t dest) {
  const ViewWritten written{dest, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER};
  trace(self, 61, "CreateSamplerX", reinterpret_cast<uint64_t>(desc), dest, 0);
  uint32_t filter = 0;
  if (desc) filter = (desc[3] == 2 ? 0x1u : 0u) | (desc[1] == 1 ? 0x4u : 0u) | (desc[2] == 1 ? 0x10u : 0u);
  write_record(dest, ViewKind::Sampler, filter, desc ? native_note_sampler(sampler_desc_from_x(desc)) : 0);
}

// Slot 23: CopyDescriptors(dest ranges, source ranges, heap type). A null size array means
// ranges of one descriptor.
void WINAPI copy_descriptors(Object*, UINT dest_count, const uint64_t* dest_starts, const UINT* dest_sizes, UINT src_count,
                             const uint64_t* src_starts, const UINT* src_sizes, UINT type) {
  const uint32_t size = descriptor_size(type);
  UINT di = 0, si = 0, d_off = 0, s_off = 0;
  while (di < dest_count && si < src_count) {
    const UINT d_len = dest_sizes ? dest_sizes[di] : 1;
    const UINT s_len = src_sizes ? src_sizes[si] : 1;
    const UINT n = std::min(d_len - d_off, s_len - s_off);
    std::memmove(reinterpret_cast<void*>(dest_starts[di] + uint64_t{d_off} * size),
                 reinterpret_cast<const void*>(src_starts[si] + uint64_t{s_off} * size), uint64_t{n} * size);
    native_views_copied(dest_starts[di] + uint64_t{d_off} * size, src_starts[si] + uint64_t{s_off} * size, n, type);
    d_off += n;
    s_off += n;
    if (d_off == d_len) {
      ++di;
      d_off = 0;
    }
    if (s_off == s_len) {
      ++si;
      s_off = 0;
    }
  }
}

// Slot 24: CopyDescriptorsSimple(count, dest start, source start, heap type).
void WINAPI copy_descriptors_simple(Object*, UINT count, uint64_t dest, uint64_t src, UINT type) {
  if (!dest || !src || !count) return;
  std::memmove(reinterpret_cast<void*>(dest), reinterpret_cast<const void*>(src), uint64_t{count} * descriptor_size(type));
  native_views_copied(dest, src, count, type);
}

// Slot 25: GetResourceAllocationInfo(visible mask, count, descriptions): struct return.
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_resource_allocation_info(uint64_t a0, uint64_t a1, UINT, UINT count,
                                                                    const D3D12_RESOURCE_DESC* descs) {
  D3D12_RESOURCE_ALLOCATION_INFO* out = reinterpret_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(is_object(reinterpret_cast<void*>(a1)) ? a0 : a1);
  uint64_t size = 0, alignment = 0;
  for (UINT i = 0; descs && i < count; ++i) {
    const D3D12_RESOURCE_ALLOCATION_INFO r = allocation_info(descs[i]);
    if (r.SizeInBytes == UINT64_MAX) {
      size = UINT64_MAX;
      break;
    }
    alignment = std::max<uint64_t>(alignment, r.Alignment);
    size = align_up(size, r.Alignment) + r.SizeInBytes;
  }
  *out = {size, alignment};
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 24 && descs && count) {
    logf("d3d12x: GetResourceAllocationInfo(dim %u, %llux%u x%u, %u mips, format %u, %u samples, flags 0x%x, alignment %llu) = %llu bytes, alignment %llu",
         descs[0].Dimension, static_cast<unsigned long long>(descs[0].Width), descs[0].Height, descs[0].DepthOrArraySize,
         descs[0].MipLevels, descs[0].Format, descs[0].SampleDesc.Count, descs[0].Flags,
         static_cast<unsigned long long>(descs[0].Alignment), static_cast<unsigned long long>(size),
         static_cast<unsigned long long>(alignment));
  }
  return out;
}

// Slot 108: GetResourceAllocationInfo2(visible mask, count, D3D12_RESOURCE_DESC1 array,
// D3D12_RESOURCE_ALLOCATION_INFO1 array or null): struct return. The game asks with 4 KiB
// alignment first and again without when the answer's alignment differs.
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_resource_allocation_info2(uint64_t a0, uint64_t a1, UINT, UINT count,
                                                                     const D3D12_RESOURCE_DESC1* descs,
                                                                     D3D12_RESOURCE_ALLOCATION_INFO1* each) {
  D3D12_RESOURCE_ALLOCATION_INFO* out = reinterpret_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(is_object(reinterpret_cast<void*>(a1)) ? a0 : a1);
  uint64_t size = 0, alignment = 0;
  for (UINT i = 0; descs && i < count; ++i) {
    D3D12_RESOURCE_DESC d{};
    std::memcpy(&d, &descs[i], sizeof d);  // DESC1 begins with DESC's fields
    const D3D12_RESOURCE_ALLOCATION_INFO r = allocation_info(d);
    if (r.SizeInBytes == UINT64_MAX) {
      size = UINT64_MAX;
      if (each) each[i] = {UINT64_MAX, 0, UINT64_MAX};
      break;
    }
    alignment = std::max<uint64_t>(alignment, r.Alignment);
    const uint64_t offset = align_up(size, r.Alignment);
    if (each) each[i] = {offset, r.Alignment, r.SizeInBytes};
    size = offset + r.SizeInBytes;
  }
  *out = {size, alignment};
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 24 && descs && count) {
    logf("d3d12x: GetResourceAllocationInfo2(dim %u, %llux%u x%u, %u mips, format %u, layout 0x%x, flags 0x%x, alignment %llu) = %llu bytes, alignment %llu",
         descs[0].Dimension, static_cast<unsigned long long>(descs[0].Width), descs[0].Height, descs[0].DepthOrArraySize,
         descs[0].MipLevels, descs[0].Format, static_cast<uint32_t>(descs[0].Layout), descs[0].Flags,
         static_cast<unsigned long long>(descs[0].Alignment), static_cast<unsigned long long>(size),
         static_cast<unsigned long long>(alignment));
  }
  return out;
}

}  // namespace

// RDNA 2's buffer descriptor: base address (48 bits), stride (14 bits), number of records, then
// the destination channel selects (x y z w), a 32-bit float format, resource level 1, and an
// out-of-bounds mode of 3 (raw: bounds by bytes) when the stride is 0, else 0 (by index).
void encode_buffer_descriptor(uint32_t out[4], uint64_t base, uint64_t bytes, uint32_t stride) {
  constexpr uint32_t kFormat32Float = 22;  // BUF_FMT_32_FLOAT
  out[0] = static_cast<uint32_t>(base);
  out[1] = static_cast<uint32_t>(base >> 32) & 0xFFFFu;
  out[1] |= (stride & 0x3FFFu) << 16;
  out[2] = static_cast<uint32_t>(stride ? bytes / stride : std::min<uint64_t>(bytes, 0xFFFFFFFFu));
  out[3] = 4u | (5u << 3) | (6u << 6) | (7u << 9) | (kFormat32Float << 12) | (1u << 24) | ((stride ? 0u : 3u) << 28);
}

// Raw (flag 1): bytes, 4 to an element. Structured (a stride, no format): elements of the stride.
// Typed (a format): elements of the format. Strided typed (flag 2, the console's
// D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED, the GDK's D3D12_BUFFER_SRV_FLAGS page): elements of
// the format `stride` bytes apart. With the stride its format's element that is a typed view.
// Another stride has no D3D12 form (a typed view steps by its element): it stays a view of the
// stride, which a typed read takes as 32 bits at element * stride in every channel (measured on
// this card, 2026-12-13): the console's X for a 32-bit format, not for others. Said for each new
// format and stride (the page says NumElements becomes an offset in bytes: FirstElement and
// NumElements are logged with the buffer's size to see which).
void write_buffer_view(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t width, uint32_t format, uint64_t first,
                       uint32_t elements, uint32_t stride, uint32_t flags) {
  const bool raw = (flags & 1u) != 0;
  const uint32_t format_bytes = format_size(static_cast<DXGI_FORMAT>(format)).bytes;
  if (!raw && (flags & 2u)) {
    static std::mutex seen_lock;
    static std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
    std::lock_guard g(seen_lock);
    if (seen.size() < 64 && seen.insert({kind, format, stride}).second) {
      logf("d3d12x: strided typed %s: format %u (element %u), stride %u, first %llu, elements %u, buffer of %llu bytes%s",
           kind == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? "UAV" : "SRV", format, format_bytes, stride, static_cast<unsigned long long>(first),
           elements, static_cast<unsigned long long>(width),
           stride && stride != format_bytes ? " (no D3D12 form: a view of the stride)" : "");
    }
    if (!stride || stride == format_bytes) stride = 0;  // a typed view
  }
  const uint64_t element = raw ? 4 : stride ? stride : std::max<uint32_t>(format_bytes, 1);
  const uint64_t count = elements ? elements : width / element;
  const uint64_t base = address + first * element, bytes = count * element;
  encode_buffer_descriptor(words, base, bytes, raw ? 0u : static_cast<uint32_t>(element));
  native_note_buffer(words, kind, base, bytes, !raw && !stride ? format : 0u, raw ? 0u : stride, raw);
}

void write_shader_view(uint64_t dest, const D3D12_RESOURCE_DESC* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view,
                       uint64_t address) {
  if (!dest) return;
  if (view.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
    write_record(dest, ViewKind::Structure, 0, view.RaytracingAccelerationStructure.Location);
    return;
  }
  if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
    uint32_t v[8] = {};
    write_buffer_view(v, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, address, resource ? resource->Width : 0, view.Format, view.Buffer.FirstElement,
                      view.Buffer.NumElements, view.Buffer.StructureByteStride, view.Buffer.Flags);
    std::memcpy(reinterpret_cast<void*>(dest), v, sizeof v);
    return;
  }
  // A texture: a real T# (the translated shaders find it in the binding table), with its host
  // texture made from the title's memory.
  if (!resource) {
    write_record(dest, ViewKind::Srv, view.Format, address);
    return;
  }
  uint32_t words[8] = {};
  bind_texture_view(*resource, view, address, words);
  std::memcpy(reinterpret_cast<void*>(dest), words, sizeof words);
}

bool read_view(uint64_t descriptor, ViewInfo& out) {
  if (!descriptor) return false;
  Record r{};
  __try {
    std::memcpy(&r, reinterpret_cast<const void*>(descriptor), sizeof r);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
  if (r.magic != kRecordMagic) return false;
  out.kind = static_cast<uint16_t>(r.kind);
  out.format = r.format;
  out.resource = r.resource;
  out.mip = out.first_slice = out.slices = 0;
  if (r.kind == ViewKind::Rtv || r.kind == ViewKind::Dsv) {
    Subresource s{};
    __try {
      std::memcpy(&s, reinterpret_cast<const void*>(descriptor + sizeof(Record)), sizeof s);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      s.magic = 0;
    }
    if (s.magic == kSubresourceMagic) {
      out.mip = s.mip;
      out.first_slice = s.first_slice;
      out.slices = s.slices;
    }
  }
  return true;
}

// The bytes and alignment one resource needs: buffers in 64 KiB units, textures by our layout
// model (layout.h), which the console's XG library answers with too.
D3D12_RESOURCE_ALLOCATION_INFO allocation_info(const D3D12_RESOURCE_DESC& d) {
  constexpr uint64_t k64K = 65536;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return {align_up(d.Width, k64K), k64K};
  TextureLayout layout;
  if (!texture_layout(d, layout)) return {UINT64_MAX, 0};
  return {layout.size, layout.alignment};
}

void add_view_methods(std::vector<Method>& out) {
  out.insert(out.end(), {
      {17, "CreateConstantBufferView", reinterpret_cast<void*>(&create_cbv)},
      {18, "CreateShaderResourceView", reinterpret_cast<void*>(&create_srv)},
      {19, "CreateUnorderedAccessView", reinterpret_cast<void*>(&create_uav)},
      {20, "CreateRenderTargetView", reinterpret_cast<void*>(&create_rtv)},
      {21, "CreateDepthStencilView", reinterpret_cast<void*>(&create_dsv)},
      {22, "CreateSampler", reinterpret_cast<void*>(&create_sampler)},
      {61, "CreateSamplerX", reinterpret_cast<void*>(&create_sampler_x)},
      {23, "CopyDescriptors", reinterpret_cast<void*>(&copy_descriptors)},
      {24, "CopyDescriptorsSimple", reinterpret_cast<void*>(&copy_descriptors_simple)},
      {25, "GetResourceAllocationInfo", reinterpret_cast<void*>(&get_resource_allocation_info)},
      {108, "GetResourceAllocationInfo2", reinterpret_cast<void*>(&get_resource_allocation_info2)},
  });
}

}  // namespace am::rt::d3d12x

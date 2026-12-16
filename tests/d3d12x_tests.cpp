// The console graphics objects, called through their vtables the way title code calls them.

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <vector>

#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/memory/title_memory.h"
#include "runtime/d3d12x/host.h"
#include "host/dxc_compile.h"
#include "runtime/d3d12x/pipeline_cache.h"
#include "shader/translate.h"
#include <wrl/client.h>
#include <cstdio>
#include "runtime/present/host_gpu.h"
#include "runtime/present/presenter.h"
#include "runtime/d3d12x/bindings_internal.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/object.h"
#include "runtime/d3d12x/root_signature.h"
#include "runtime/d3d12x/swizzle.h"
#include "shader/image_bindings.h"
#include "test.h"

using namespace am::rt::d3d12x;

namespace {

template <class Fn>
Fn slot(void* object, int index) {
  return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

void* make_device() {
  uint32_t params[20] = {0x20004};
  void* device = nullptr;
  create_device(nullptr, params, nullptr, &device);
  return device;
}

// Runs a test list holding the tables' upkeep (flush_page_table, flush_bindings) and waits,
// telling the bindings and the page table it was submitted, as the runtime's upkeep does.
void run_flushed(am::rt::present::HostGpu* gpu, ID3D12GraphicsCommandList* list) {
  ID3D12CommandList* lists[] = {list};
  const uint64_t done = gpu->submit(1, lists);
  bindings_submitted(done, list);
  page_table_submitted(done, list);
  gpu->wait(done);
}

const GUID kIDXGIDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};

}  // namespace

TEST_CASE(d3d12x_device_and_its_dxgi_view) {
  void* device = make_device();
  CHECK(device != nullptr);
  void* dxgi = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const GUID*, void**)>(device, 0)(device, &kIDXGIDevice, &dxgi) == S_OK);
  CHECK(dxgi != nullptr && dxgi != device);
  void* adapter = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, void**)>(dxgi, 7)(dxgi, &adapter) == S_OK && adapter);
  void* output = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT, void**)>(adapter, 7)(adapter, 0, &output) == S_OK && output);
  void* none = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT, void**)>(adapter, 7)(adapter, 1, &none) == DXGI_ERROR_NOT_FOUND);
  UINT count = 0;
  CHECK(slot<HRESULT(WINAPI*)(void*, DXGI_FORMAT, UINT, UINT*, void*)>(output, 8)(output, DXGI_FORMAT_R8G8B8A8_UNORM, 0, &count,
                                                                                 nullptr) == S_OK);
  CHECK(count == 1);
}

TEST_CASE(d3d12x_descriptor_sizes_and_heap_over_title_memory) {
  void* device = make_device();
  using IncrementFn = UINT(WINAPI*)(void*, UINT);
  CHECK(slot<IncrementFn>(device, 15)(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == 32);
  CHECK(slot<IncrementFn>(device, 15)(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) == 16);

  std::vector<uint8_t> memory(64 * 32);
  struct {
    uint32_t type, count, flags, node_mask;
    uint64_t address, size;
  } desc{0, 64, 1, 1, reinterpret_cast<uint64_t>(memory.data()), memory.size()};
  void* heap = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 14)(device, &desc, nullptr, &heap) == S_OK);
  CHECK(heap != nullptr);
  const uint64_t start = slot<uint64_t(WINAPI*)(void*)>(heap, 9)(heap);
  CHECK(start == reinterpret_cast<uint64_t>(memory.data()));
  CHECK(slot<uint64_t(WINAPI*)(void*)>(heap, 10)(heap) == start);

  // D3D12's 16-byte description followed by junk: the heap's memory is ours.
  struct {
    uint32_t type, count, flags, node_mask;
    uint64_t address, size;
  } junk{0, 64, 0, 1, reinterpret_cast<uint64_t>(memory.data()) + 8, uint64_t{1} << 33};
  void* own = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 14)(device, &junk, nullptr, &own) == S_OK);
  const uint64_t own_start = slot<uint64_t(WINAPI*)(void*)>(own, 9)(own);
  CHECK(own_start != 0 && own_start != junk.address);
  junk.address = 0xf00;
  junk.size = 0;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 14)(device, &junk, nullptr, &own) == S_OK);
  CHECK(slot<uint64_t(WINAPI*)(void*)>(own, 9)(own) != 0xf00);

  // A view leaves a record in its slot; copying descriptors copies the record.
  slot<void(WINAPI*)(void*, void*, const void*, uint64_t)>(device, 18)(device, nullptr, nullptr, start + 32);
  uint32_t magic = 0;
  std::memcpy(&magic, memory.data() + 32, 4);
  CHECK(magic == 0x56444D41);
  slot<void(WINAPI*)(void*, UINT, uint64_t, uint64_t, UINT)>(device, 24)(device, 1, start + 5 * 32, start + 32, 0);
  CHECK(std::memcmp(memory.data() + 5 * 32, memory.data() + 32, 32) == 0);

  // The title's inlined CreateConstantBufferView and CopyDescriptorsSimple test the device's byte
  // +0x18 and call slots 17 and 24 when it is set (docs/notes/descriptor-writes.md).
  CHECK(static_cast<const uint8_t*>(device)[0x18] != 0);
  // A CBV writes its whole slot: the V# over its range, and zeros where an earlier view's words
  // were (the native maker would read them as that view).
  std::memset(memory.data() + 7 * 32, 0xEE, 32);
  const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{0x123456700, 512};
  slot<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, uint64_t)>(device, 17)(device, &cbv, start + 7 * 32);
  uint32_t v[8] = {};
  std::memcpy(v, memory.data() + 7 * 32, 32);
  CHECK(v[0] == 0x23456700 && (v[1] & 0xFFFF) == 0x1 && v[2] == 512);
  CHECK(!(v[4] | v[5] | v[6] | v[7]));
}

TEST_CASE(d3d12x_resource_allocation_info) {
  void* device = make_device();
  using InfoFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
                                                          const D3D12_RESOURCE_DESC*);
  D3D12_RESOURCE_DESC buffer{};
  buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer.Width = 100;
  buffer.Height = 1;
  buffer.DepthOrArraySize = 1;
  buffer.MipLevels = 1;
  buffer.SampleDesc.Count = 1;
  D3D12_RESOURCE_ALLOCATION_INFO info{};
  slot<InfoFn>(device, 25)(&info, device, 1, 1, &buffer);  // the console order: return buffer first
  CHECK(info.SizeInBytes == 65536 && info.Alignment == 65536);

  D3D12_RESOURCE_DESC tiny{};
  tiny.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tiny.Alignment = 4096;
  tiny.Width = 64;
  tiny.Height = 64;
  tiny.DepthOrArraySize = 1;
  tiny.MipLevels = 1;
  tiny.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  tiny.SampleDesc.Count = 1;
  slot<InfoFn>(device, 25)(&info, device, 1, 1, &tiny);
  CHECK(info.Alignment == 4096 && info.SizeInBytes == 16384);
  tiny.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;  // render targets never get tiny alignment
  slot<InfoFn>(device, 25)(&info, device, 1, 1, &tiny);
  CHECK(info.Alignment == 65536);

  D3D12_RESOURCE_DESC bc{};
  bc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  bc.Width = 256;
  bc.Height = 256;
  bc.DepthOrArraySize = 1;
  bc.MipLevels = 1;
  bc.Format = DXGI_FORMAT_BC1_UNORM;  // 64 x 64 elements of 8 bytes: 4 KiB blocks of 32 x 16
  bc.SampleDesc.Count = 1;
  slot<InfoFn>(device, 25)(&info, device, 1, 1, &bc);
  CHECK(info.SizeInBytes == 32768 && info.Alignment == 4096);
}

TEST_CASE(d3d12x_view_format_codes_distinct) {
  // The depth and stencil views of one depth-stencil texture get T#s that differ (the binding
  // table keys images by T#); formats with a console code keep it.
  CHECK(view_format_code(DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) != view_format_code(DXGI_FORMAT_X32_TYPELESS_G8X24_UINT));
  CHECK(view_format_code(DXGI_FORMAT_R24_UNORM_X8_TYPELESS) != view_format_code(DXGI_FORMAT_X24_TYPELESS_G8_UINT));
  CHECK(view_format_code(DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) >= 256 && view_format_code(DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) < 512);
  CHECK(view_format_code(DXGI_FORMAT_R32_FLOAT) == image_format(DXGI_FORMAT_R32_FLOAT));
  CHECK(view_format_code(DXGI_FORMAT_BC7_UNORM) == 181);
}

TEST_CASE(d3d12x_channel_selects) {
  // A T#'s channel selects as a view's component mapping, and the title's mapping as selects.
  constexpr uint32_t X = 4, Y = 5, Z = 6, W = 7, kZero = 0, kOne = 1;
  const auto selects = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return a | b << 3 | c << 6 | d << 9; };
  const auto tsharp = [](uint32_t format_code, uint32_t sel) {
    std::array<uint32_t, 8> w{};
    w[1] = format_code << 20;
    w[3] = sel | 9u << 28;
    return w;
  };
  const uint32_t kDefault = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  // The default mapping writes the words it always did: XYZW, and ZYXW for B8G8R8A8 (the binding
  // table's keys stay the same).
  CHECK(tsharp_selects(DXGI_FORMAT_R8G8B8A8_UNORM, kDefault) == selects(X, Y, Z, W));
  CHECK(tsharp_selects(DXGI_FORMAT_B8G8R8A8_UNORM, kDefault) == selects(Z, Y, X, W));
  CHECK(tsharp_selects(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, kDefault) == selects(Z, Y, X, W));
  CHECK(tsharp_selects(DXGI_FORMAT_BC7_UNORM, kDefault) == selects(X, Y, Z, W));
  CHECK(tsharp_selects(DXGI_FORMAT_X24_TYPELESS_G8_UINT, kDefault) == selects(X, Y, Z, W));  // our own code: its components
  CHECK(tsharp_selects(DXGI_FORMAT_R16G16_FLOAT, 0) == selects(X, Y, Z, W));  // a zeroed description: the default
  // And back to the default through views of the same order.
  CHECK(tsharp_mapping(tsharp(56, selects(X, Y, Z, W)).data(), DXGI_FORMAT_R8G8B8A8_UNORM) == kDefault);
  CHECK(tsharp_mapping(tsharp(56, selects(Z, Y, X, W)).data(), DXGI_FORMAT_B8G8R8A8_UNORM) == kDefault);
  CHECK(tsharp_mapping(tsharp(256 + DXGI_FORMAT_X24_TYPELESS_G8_UINT, selects(X, Y, Z, W)).data(), DXGI_FORMAT_X24_TYPELESS_G8_UINT) ==
        kDefault);
  // A one-channel texture read as grey (BC4: X X X 1), and as alpha (8: 0 0 0 X).
  CHECK(tsharp_mapping(tsharp(175, selects(X, X, X, kOne)).data(), DXGI_FORMAT_BC4_UNORM) ==
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1));
  CHECK(tsharp_mapping(tsharp(1, selects(kZero, kZero, kZero, X)).data(), DXGI_FORMAT_R8_UNORM) ==
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(4, 4, 4, 0));
  // 8_8_8_8 with its channels swapped but alpha one, on a view the console format's order (R8G8B8A8).
  CHECK(tsharp_mapping(tsharp(56, selects(Z, Y, X, kOne)).data(), DXGI_FORMAT_R8G8B8A8_UNORM) ==
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 5));
  // The title viewing B8G8R8A8 memory in order (X Y Z W) through a B8G8R8A8 view: bytes 0-3 in
  // order, which are its components 2 1 0 3.
  CHECK(tsharp_mapping(tsharp(56, selects(X, Y, Z, W)).data(), DXGI_FORMAT_B8G8R8A8_UNORM) == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3));
  // The console's 8-bit stencil (channel X) read through a stencil view: its component 1.
  CHECK(tsharp_mapping(tsharp(5, selects(kZero, X, kZero, kOne)).data(), DXGI_FORMAT_X24_TYPELESS_G8_UINT) ==
        D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(4, 1, 4, 5));
  // The title's mapping through a B8G8R8A8 view: written in the console's channels, read back as given.
  const uint32_t splat = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, 3);
  CHECK(tsharp_selects(DXGI_FORMAT_B8G8R8A8_UNORM, splat) == selects(Z, Z, Z, W));
  CHECK(tsharp_mapping(tsharp(56, selects(Z, Z, Z, W)).data(), DXGI_FORMAT_B8G8R8A8_UNORM) == splat);
  const uint32_t forced = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 4, 5, 2);
  CHECK(tsharp_mapping(tsharp(56, tsharp_selects(DXGI_FORMAT_R8G8B8A8_UNORM, forced)).data(), DXGI_FORMAT_R8G8B8A8_UNORM) == forced);
}

TEST_CASE(d3d12x_texture_layouts) {
  // The game's back buffer: 64 KiB blocks of 128 x 128 texels, 30 x 17 of them.
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 3840;
  d.Height = 2160;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  TextureLayout t;
  CHECK(texture_layout(d, t));
  CHECK(t.swizzle_mode == 27 && t.block_width == 128 && t.block_height == 128);
  CHECK(t.size == 30ull * 17 * 65536 && t.alignment == 65536);

  // A named mode wins: 0x100 + 0 is linear, pitch in 256-byte units.
  d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);
  CHECK(texture_layout(d, t) && t.swizzle_mode == 0 && t.subresources[0].row_pitch == 15360);

  // Depth with stencil: two planes, the depth plane (32-bit, or 16 for the console's D16S8),
  // then the 8-bit stencil plane, each its own subresource in D3D12's order (plane last).
  {
    D3D12_RESOURCE_DESC z = d;
    z.Width = 2560;
    z.Height = 1440;
    z.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 + 24);  // 64 KiB Z blocks
    z.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    for (const uint32_t f : {19u, 118u}) {
      z.Format = static_cast<DXGI_FORMAT>(f);
      TextureLayout zt;
      CHECK(texture_layout(z, zt) && zt.planes == 2 && zt.subresources.size() == 2);
      const uint32_t depth_bytes = f == 19 ? 4 : 2;
      CHECK(zt.element_bytes == depth_bytes && zt.subresources[0].element_bytes == depth_bytes && zt.subresources[0].plane == 0);
      CHECK(zt.subresources[1].plane == 1 && zt.subresources[1].element_bytes == 1);
      CHECK(zt.subresources[1].offset >= uint64_t{2560} * 1440 * depth_bytes && zt.subresources[1].offset % 65536 == 0);
      CHECK(zt.size >= zt.subresources[1].offset + uint64_t{2560} * 1440 && zt.size % 65536 == 0);
      CHECK(zt.subresources[1].width_elements == 2560 && zt.subresources[1].rows == 1440);
    }
  }

  // Mips and layers: a 256 x 256 BC3 array of 2 with a full chain, 64 KiB blocks of 64 x 64
  // elements (16 bytes each). Mip 0 fills a block; mips 1-8 (32 elements and less) share the
  // mip tail, which comes first: each layer is the tail block, then mip 0.
  D3D12_RESOURCE_DESC a{};
  a.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  a.Width = 256;
  a.Height = 256;
  a.DepthOrArraySize = 2;
  a.MipLevels = 0;
  a.Format = DXGI_FORMAT_BC3_UNORM;
  a.SampleDesc.Count = 1;
  a.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 25);
  CHECK(texture_layout(a, t));
  CHECK(t.mips == 9 && t.layers == 2 && t.subresources.size() == 18);
  CHECK(t.first_tail_mip == 1 && t.subresources[0].offset == 65536 && t.subresources[9].offset == 3 * 65536);
  CHECK(t.subresources[1].in_tail && t.subresources[1].offset == 0 && t.subresources[10].offset == 2 * 65536);
  CHECK(t.subresources[0].width_elements == 64 && t.subresources[8].width_elements == 1);
  CHECK(t.size == 4 * 65536);
  // Inside the tail, the largest tail mip (slot 11) starts at byte 16 << 11 = 0x8000: address
  // bit 15, an x bit (odd bits from 9 are x, even ones from 8 are y, in 256-byte tiles of 4 x 4
  // elements), so element (32, 0); the smallest (mip 8, slot 4) at byte 0x400, element (0, 8).
  CHECK(t.subresources[1].tail_x == 32 && t.subresources[1].tail_y == 0);
  CHECK(t.subresources[8].tail_x == 0 && t.subresources[8].tail_y == 8);

  // The UI streamer's textures: 1024 x 1024 BC7, 9 mips, 64 KiB blocks (mode 10). Mips 3-8 are
  // in the tail: 64 + 64 + 256 + 1024 KiB, mip 0 last.
  D3D12_RESOURCE_DESC ui{};
  ui.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  ui.Width = 1024;
  ui.Height = 1024;
  ui.DepthOrArraySize = 1;
  ui.MipLevels = 9;
  ui.Format = DXGI_FORMAT_BC7_UNORM;
  ui.SampleDesc.Count = 1;
  ui.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 10);
  CHECK(texture_layout(ui, t));
  CHECK(t.first_tail_mip == 3 && t.size == 1408 * 1024);
  CHECK(t.subresources[2].offset == 65536 && t.subresources[1].offset == 2 * 65536 && t.subresources[0].offset == 6 * 65536);

  // A chain that stops before the tail: the inmates' cloth strips, 2048 x 128 BC7 of 6 mips in
  // 4 KiB blocks (16 x 16 elements). Mip 5 is 16 x 1 elements, wider than the tail's 8, so no mip
  // is in it; the mips still go smallest first from 0 (addrlib), mip 0 last, 0x5f000 in all: the
  // title places these strips 0x5f000 apart. (They were placed again largest first after the
  // chain's end, mip 0 at +0x5f000.)
  ui.Width = 2048;
  ui.Height = 128;
  ui.MipLevels = 6;
  ui.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 5);
  CHECK(texture_layout(ui, t));
  CHECK(t.first_tail_mip == 6 && t.size == 0x5f000 && !t.subresources[5].in_tail);
  CHECK(t.subresources[5].offset == 0 && t.subresources[4].offset == 0x1000 && t.subresources[1].offset == 0xf000 &&
        t.subresources[0].offset == 0x1f000 && t.subresources[0].size == 0x40000);
  // Its BC1 twin (8-byte elements, 32 x 16 blocks, a tail 16 wide): mip 5 is in the tail at 0,
  // mips 4-1 after it, mip 0 last (as the lab read the title's).
  ui.Format = DXGI_FORMAT_BC1_UNORM;
  CHECK(texture_layout(ui, t));
  CHECK(t.first_tail_mip == 5 && t.size == 0x30000 && t.subresources[0].offset == 0x10000 && t.subresources[4].offset == 0x1000 &&
        t.subresources[5].in_tail);

  // 3D textures in SW_4KB_S are thick (addrlib's SW_4K_S3): the world's 33^3 RGBA16F volume, 8x8x8
  // blocks of 8-byte elements, one mip: 40 x 40 x 40 elements, 125 blocks.
  D3D12_RESOURCE_DESC v{};
  v.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  v.Width = 33;
  v.Height = 33;
  v.DepthOrArraySize = 33;
  v.MipLevels = 1;
  v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  v.SampleDesc.Count = 1;
  v.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 5);
  CHECK(texture_layout(v, t));
  CHECK(t.thick && t.block_width == 8 && t.block_height == 8 && t.block_depth == 8 && t.mips == 1);
  CHECK(t.size == 125 * 4096 && t.subresources[0].offset == 0 && t.subresources[0].depth == 33 && t.subresources[0].padded_rows == 40);
  // 32^3 R8, 6 mips: 16x16x16 blocks; mips 2-5 (8 wide and less, no higher than 8) are in the tail
  // (5 at most), whose block comes first; then mip 1 (one block), then mip 0 (8 blocks).
  v.Width = v.Height = 32;
  v.DepthOrArraySize = 32;
  v.MipLevels = 6;
  v.Format = DXGI_FORMAT_R8_UNORM;
  CHECK(texture_layout(v, t));
  CHECK(t.thick && t.block_width == 16 && t.block_depth == 16 && t.mips == 2 && t.subresources.size() == 2);
  CHECK(t.subresources[1].offset == 4096 && t.subresources[0].offset == 8192 && t.subresources[0].size == 32768);

  // XG: a suggestion fills the Layout field; the computer copies linear rows into the layout.
  D3D12_RESOURCE_DESC small_tex{};
  small_tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  small_tex.Width = 40;
  small_tex.Height = 3;
  small_tex.DepthOrArraySize = 1;
  small_tex.MipLevels = 1;
  small_tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  small_tex.SampleDesc.Count = 1;
  UINT layout = 0;
  CHECK(xg_suggest_swizzle_mode(&small_tex, 0, &layout) == S_OK && layout == (0x100 | 21));
  small_tex.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
  void* computer = nullptr;
  CHECK(xg_create_texture_computer(&small_tex, &computer) == S_OK && computer);
  std::vector<uint8_t> linear(3 * 160), memory(8192, 0xEE);
  for (size_t i = 0; i < linear.size(); ++i) linear[i] = static_cast<uint8_t>(i);
  using CopyFn = HRESULT(WINAPI*)(void*, void*, UINT, UINT, const void*, UINT, UINT);
  CHECK(slot<CopyFn>(computer, 8)(computer, memory.data(), 0, 0, linear.data(), 160, 480) == S_OK);
  // 4 KiB blocks of 32 x 32 texels, two across: each texel where the mode's pattern puts it, the
  // rest of the blocks untouched.
  TextureLayout sl;
  CHECK(texture_layout(small_tex, sl) && sl.size == 8192);
  int misplaced = 0;
  size_t untouched = 0;
  std::vector<bool> written(memory.size());
  for (uint32_t y = 0; y < 3; ++y) {
    for (uint32_t x = 0; x < 40; ++x) {
      const uint64_t at = texture_element_offset(sl, 0, x, y, 0);
      for (uint32_t c = 0; c < 4; ++c) {
        misplaced += at + c >= memory.size() || memory[at + c] != linear[y * 160 + x * 4 + c];
        if (at + c < memory.size()) written[at + c] = true;
      }
    }
  }
  for (size_t i = 0; i < memory.size(); ++i) untouched += !written[i] && memory[i] == 0xEE;
  CHECK(misplaced == 0 && untouched == memory.size() - 480);
  CHECK(slot<ULONG(WINAPI*)(void*)>(computer, 1)(computer) == 0);
}

namespace {
// The block of a pattern, in elements: thin 2D blocks, or addrlib's thick 3D ones (layout.cpp).
void pattern_block(const am::rt::d3d12x::SwizzlePattern& p, uint32_t lg, bool thick, uint32_t& bw, uint32_t& bh, uint32_t& bd) {
  static constexpr uint32_t kMicro[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};
  const uint32_t n = p.block_log2 - lg;
  if (!thick) {
    bw = 1u << ((n + 1) / 2), bh = 1u << (n / 2), bd = 1;
    return;
  }
  const uint32_t kib = p.block_log2 - 10, even = kib / 3, rest = kib % 3;
  bw = kMicro[lg][0] << even, bh = kMicro[lg][1] << (even + rest / 2), bd = kMicro[lg][2] << (even + (rest ? 1 : 0));
}

// Each element of a texture's subresources at its own bytes, inside the texture.
int overlapping_elements(const am::rt::d3d12x::TextureLayout& l) {
  using namespace am::rt::d3d12x;
  std::vector<uint8_t> used(l.size, 0);
  int bad = 0;
  for (uint32_t k = 0; k < l.subresources.size(); ++k) {
    const SubresourceLayout& s = l.subresources[k];
    const uint32_t eb = s.element_bytes ? s.element_bytes : l.element_bytes;
    for (uint32_t z = 0; z < s.depth; ++z) {
      for (uint32_t y = 0; y < s.rows; ++y) {
        for (uint32_t x = 0; x < s.width_elements; ++x) {
          const uint64_t at = texture_element_offset(l, k, x, y, z);
          if (at % eb || at + eb > l.size || used[at]) {
            ++bad;
            continue;
          }
          used[at] = 1;
        }
      }
    }
  }
  return bad;
}
}  // namespace

TEST_CASE(d3d12x_swizzle_patterns) {
  using namespace am::rt;
  using namespace am::rt::d3d12x;
  // Every pattern puts a block's elements at distinct places inside it, element-aligned, on both
  // consoles, the XOR modes with coordinate bits above the block set (the block at 3, 5 and 1).
  int patterns = 0, bad = 0;
  for (const Console console : {Console::SeriesS, Console::SeriesX}) {
    for (uint32_t mode = 0; mode < 32; ++mode) {
      for (const bool three_d : {false, true}) {
        for (uint32_t lg = 0; lg < 5; ++lg) {
          const SwizzlePattern* p = swizzle_pattern(mode, lg, three_d, console);
          if (!p) continue;
          ++patterns;
          const bool thick = three_d && swizzle_is_thick(mode);
          uint32_t bw = 0, bh = 0, bd = 0;
          pattern_block(*p, lg, thick, bw, bh, bd);
          std::vector<uint8_t> seen(size_t{1} << (p->block_log2 - lg), 0);
          for (uint32_t z = 0; z < bd; ++z) {
            for (uint32_t y = 0; y < bh; ++y) {
              for (uint32_t x = 0; x < bw; ++x) {
                const uint32_t o = p->offset(3 * bw + x, 5 * bh + y, bd + z);
                if ((o & ((1u << lg) - 1)) || (o >> p->block_log2) || seen[o >> lg]++) ++bad;
              }
            }
          }
        }
      }
    }
  }
  CHECK(patterns == 2 * (14 + 8) * 5 && bad == 0);
  // The 4 KiB standard patterns (2D and thick 3D), as the hand-written tables before had them
  // ('-': a byte inside the element).
  static const char* k4kS[5] = {"x0x1x2x3y0y1y2y3y4x4y5x5", "--x0x1x2y0y1y2x3y3x4y4x5", "----x0x1y0y1y2x2y3x3y4x4",
                                "------x0y0y1x1x2y2x3y3x4", "--------y0y1x0x1y2x2y3x3"};
  static const char* k4kS3[5] = {"x0x1z0y0z1y1x2z2y2x3z3y3", "--x0z0y0z1y1x1z2y2x2z3y3", "----x0y0z0y1x1z1y2x2z2y3",
                                 "------x0z0y0x1z1y1x2z2y2", "--------z0y0x0z1y1x1z2y2"};
  int differ = 0;
  for (const bool thick : {false, true}) {
    for (uint32_t lg = 0; lg < 5; ++lg) {
      const char* want = (thick ? k4kS3 : k4kS)[lg];
      SwizzlePattern w;
      for (uint32_t b = 0; b < 12; ++b) {
        const char axis = want[2 * b];
        const uint32_t n = static_cast<uint32_t>(want[2 * b + 1] - '0');
        if (axis == 'x') w.x[n] |= 1u << b;
        if (axis == 'y') w.y[n] |= 1u << b;
        if (axis == 'z') w.z[n] |= 1u << b;
      }
      const SwizzlePattern* p = swizzle_pattern(5, lg, thick, Console::SeriesS);
      differ += !p || p->block_log2 != 12 || std::memcmp(p->x, w.x, sizeof w.x) || std::memcmp(p->y, w.y, sizeof w.y) || std::memcmp(p->z, w.z, sizeof w.z);
    }
  }
  CHECK(differ == 0);
  // addrlib's 64KB_R_X on a Series X for 4-byte elements (its RB+ row for 32 pipes and 8 packers,
  // as the reference's hand check lists it): address bits 8-15 are y4^x7^y7, z2^x4^y4, z1^y5^x6,
  // z0^x5^y6, x6^x8^y8, x3, y3, y6^x7.
  const SwizzlePattern* r = swizzle_pattern(27, 2, false, Console::SeriesX);
  CHECK(r && r->offset(1, 0, 0) == 4 && r->offset(0, 16, 0) == ((1u << 8) | (1u << 9)));
  CHECK(r && r->offset(128, 0, 0) == ((1u << 8) | (1u << 15)) && r->offset(0, 128, 0) == (1u << 8) && r->offset(0, 0, 1) == (1u << 11));
  // The console changes the XOR modes' patterns only.
  const SwizzlePattern *xs = swizzle_pattern(27, 2, false, Console::SeriesS), *ds = swizzle_pattern(10, 2, false, Console::SeriesS),
                       *dx = swizzle_pattern(10, 2, false, Console::SeriesX);
  int moved = 0;
  for (uint32_t y = 0; y < 256; ++y) {
    for (uint32_t x = 0; x < 256; ++x) moved += xs->offset(x, y, 0) != r->offset(x, y, 0);
  }
  CHECK(moved > 256 * 256 / 2);
  CHECK(std::memcmp(ds, dx, sizeof *ds) == 0);
  // Whole textures: each element at its own place inside, mips, tails and array slices included.
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 300;
  d.Height = 200;
  d.DepthOrArraySize = 2;
  d.MipLevels = 9;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  for (const uint32_t mode : {2u, 5u, 6u, 10u, 21u, 24u, 25u, 26u, 27u}) {
    d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | mode);
    TextureLayout l;
    CHECK(texture_layout(d, l));
    const int overlaps = overlapping_elements(l);
    if (overlaps) std::printf("  mode %u: %d elements overlap\n", mode, overlaps);
    CHECK(overlaps == 0);
  }
  d.Format = DXGI_FORMAT_BC7_UNORM;
  d.Width = d.Height = 1024;
  d.DepthOrArraySize = 1;
  d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 10);
  TextureLayout bc;
  CHECK(texture_layout(d, bc) && overlapping_elements(bc) == 0);
  // Thick 3D: 64 KiB S_X blocks of 2-byte elements (32 x 32 x 32), and the world's 4 KiB S volumes.
  D3D12_RESOURCE_DESC v{};
  v.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  v.Width = 40;
  v.Height = 36;
  v.DepthOrArraySize = 40;
  v.MipLevels = 1;
  v.Format = DXGI_FORMAT_R16_UNORM;
  v.SampleDesc.Count = 1;
  v.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 25);
  TextureLayout vl;
  CHECK(texture_layout(v, vl) && vl.thick && vl.block_width == 32 && vl.block_height == 32 && vl.block_depth == 32);
  CHECK(overlapping_elements(vl) == 0);
  v.Width = v.Height = v.DepthOrArraySize = 17;
  v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  v.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | 5);
  CHECK(texture_layout(v, vl) && vl.thick && overlapping_elements(vl) == 0);
}

// The upload program detiles as texture_element_offset does. A texture's bytes (a value per byte)
// are the raw copy of a staged upload; the program writes every subresource into a texture made as
// the runtime makes title textures (unordered access, castable to texel_write_format), which is
// read back and compared, for elements of 1, 2, 4, 8 and 16 bytes (BC1 and BC7 blocks).
TEST_CASE(d3d12x_upload_program_detiles_as_the_cpu) {
  using namespace am;
  using namespace am::rt::d3d12x;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu || !binding::upload_staged_pipeline() || !relaxed_format_casting(gpu->device.Get())) return;
  Microsoft::WRL::ComPtr<ID3D12Device10> d10;
  CHECK(SUCCEEDED(gpu->device.As(&d10)));
  if (!d10) return;
  int wrong = 0, checked = 0;
  for (const DXGI_FORMAT format : {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_BC1_UNORM,
                                   DXGI_FORMAT_BC7_UNORM}) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 300;
    d.Height = 200;
    d.DepthOrArraySize = 2;
    d.MipLevels = 9;
    d.Format = format;
    d.SampleDesc.Count = 1;
    std::vector<DXGI_FORMAT> casts;
    CHECK(binding::title_texture_writable(gpu->device.Get(), format, &casts));
    // The host texture, and where each subresource lies in its readback.
    D3D12_RESOURCE_DESC hd = d;
    const UINT subresources = d.MipLevels * d.DepthOrArraySize;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subresources);
    std::vector<UINT> host_rows(subresources);
    std::vector<UINT64> row_bytes(subresources);
    UINT64 back_size = 0;
    gpu->device->GetCopyableFootprints(&hd, 0, subresources, 0, fp.data(), host_rows.data(), row_bytes.data(), &back_size);
    hd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_DESC1 hd1{hd.Dimension, hd.Alignment, hd.Width, hd.Height, hd.DepthOrArraySize, hd.MipLevels, hd.Format,
                                   hd.SampleDesc, hd.Layout, hd.Flags, {}};
    D3D12_HEAP_PROPERTIES gpu_heap{}, back_heap{};
    gpu_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    back_heap.Type = D3D12_HEAP_TYPE_READBACK;
    Microsoft::WRL::ComPtr<ID3D12Resource> texture, back;
    CHECK(SUCCEEDED(d10->CreateCommittedResource3(&gpu_heap, D3D12_HEAP_FLAG_NONE, &hd1, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr,
                                                  static_cast<UINT32>(casts.size()), casts.empty() ? nullptr : casts.data(),
                                                  IID_PPV_ARGS(&texture))));
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = back_size;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&back_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&back))));
    D3D12_DESCRIPTOR_HEAP_DESC vd{};
    vd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    vd.NumDescriptors = subresources;
    vd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
    CHECK(SUCCEEDED(gpu->device->CreateDescriptorHeap(&vd, IID_PPV_ARGS(&views))));
    if (!texture || !back || !views) return;
    const UINT view_step = gpu->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (const uint32_t mode : {2u, 5u, 10u, 21u, 25u, 27u}) {
      d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100 | mode);
      TextureLayout l;
      if (!texture_layout(d, l)) {
        std::printf("  format %u mode %u: no layout\n", format, mode);
        ++wrong;
        continue;
      }
      D3D12_HEAP_PROPERTIES up_heap{};
      up_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
      bd.Width = l.size;
      Microsoft::WRL::ComPtr<ID3D12Resource> raw;
      CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&up_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                           IID_PPV_ARGS(&raw))));
      if (!raw) return;
      uint8_t* bytes = nullptr;
      CHECK(SUCCEEDED(raw->Map(0, nullptr, reinterpret_cast<void**>(&bytes))));
      if (!bytes) return;
      for (uint64_t i = 0; i < l.size; ++i) bytes[i] = static_cast<uint8_t>((i * 2654435761u) >> 13);
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
      gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
      gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
      list->ResourceBarrier(1, &b);
      ID3D12DescriptorHeap* heaps[] = {views.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(binding::upload_staged_root());
      list->SetComputeRootShaderResourceView(1, raw->GetGPUVirtualAddress());
      list->SetPipelineState(binding::upload_staged_pipeline());
      // Each subresource's constants as record_gpu_uploads sets them for a staged upload.
      std::vector<uint32_t> widths(subresources), rows(subresources);
      for (UINT k = 0; k < subresources && k < l.subresources.size(); ++k) {
        const SubresourceLayout& s = l.subresources[k];
        const uint32_t eb = s.element_bytes ? s.element_bytes : l.element_bytes;
        const uint32_t lg = static_cast<uint32_t>(std::countr_zero(eb));
        const uint32_t pattern = subresource_tiled(l, k) ? swizzle_pattern_index(l.swizzle_mode, lg) : UINT32_MAX;
        const uint32_t layer = l.layers > 1 ? (k / l.mips) % l.layers : 0;
        const uint32_t host_width = static_cast<uint32_t>(row_bytes[k] / eb);
        uint32_t m = 0, pitch = 0, corner = 0;
        if (s.in_tail) {
          m = pattern != UINT32_MAX ? 2 + pattern : 1;
          widths[k] = std::min<uint32_t>(s.width_elements, host_width);
          pitch = s.block_width ? s.block_width : l.block_width;
          corner = (s.tail_x & 0xFF) | ((s.tail_y & 0xFF) << 8) | (layer << 16);
        } else if (pattern != UINT32_MAX) {
          m = 2 + pattern;
          widths[k] = std::min<uint32_t>(s.width_elements, host_width);
          pitch = s.row_pitch / eb;
          corner = layer << 16;
        } else {
          widths[k] = static_cast<uint32_t>(std::min<uint64_t>(row_bytes[k], s.row_pitch) / eb);
          pitch = s.row_pitch;
        }
        rows[k] = std::min<uint32_t>(host_rows[k], s.rows);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = binding::texel_write_format(format);
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        ud.Texture2DArray = {k % d.MipLevels, k / d.MipLevels, 1, 0};
        D3D12_CPU_DESCRIPTOR_HANDLE slot = views->GetCPUDescriptorHandleForHeapStart();
        slot.ptr += SIZE_T{k} * view_step;
        gpu->device->CreateUnorderedAccessView(texture.Get(), nullptr, &ud, slot);
        const uint32_t user[12] = {static_cast<uint32_t>(s.offset), 0, k, 0, widths[k], rows[k], eb | (lg << 8) | (m << 16), pitch, corner,
                                   static_cast<uint32_t>(uint64_t{s.row_pitch} * s.padded_rows), 0, 0};
        list->SetComputeRoot32BitConstants(0, 12, user, 0);
        list->Dispatch((widths[k] + 7) / 8, (rows[k] + 7) / 8, 1);
      }
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      list->ResourceBarrier(1, &b);
      for (UINT k = 0; k < subresources; ++k) {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = texture.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = k;
        to.pResource = back.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = fp[k];
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      }
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
      list->ResourceBarrier(1, &b);
      list->Close();
      ID3D12CommandList* lists[] = {list.Get()};
      gpu->wait(gpu->submit(1, lists));
      const uint8_t* got = nullptr;
      CHECK(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&got)))));
      for (UINT k = 0; got && k < subresources && k < l.subresources.size(); ++k) {
        const SubresourceLayout& s = l.subresources[k];
        const uint32_t eb = s.element_bytes ? s.element_bytes : l.element_bytes;
        int here = 0;
        for (uint32_t y = 0; y < rows[k]; ++y) {
          for (uint32_t x = 0; x < widths[k]; ++x) {
            const uint64_t at = texture_element_offset(l, k, x, y, 0);
            here += std::memcmp(got + fp[k].Offset + uint64_t{y} * fp[k].Footprint.RowPitch + uint64_t{x} * eb, bytes + at, eb) != 0;
            ++checked;
          }
        }
        if (here) std::printf("  format %u mode %u subresource %u: %d of %ux%u elements differ\n", format, mode, k, here, widths[k], rows[k]);
        wrong += here;
      }
      back->Unmap(0, nullptr);
      raw->Unmap(0, nullptr);
    }
  }
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  CHECK(checked > 0 && wrong == 0);
}

TEST_CASE(d3d12x_queue_signals_fence_at_once) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void* queue = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 8)(device, &qd, nullptr, &queue) == S_OK);
  void* fence = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT64, UINT, const GUID*, void**)>(device, 36)(device, 0, 0, nullptr, &fence) == S_OK);
  CHECK(slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(queue, 16)(queue, fence, 5) == S_OK);  // the console's Signal
  CHECK(slot<UINT64(WINAPI*)(void*)>(fence, 8)(fence) == 5);
  const volatile uint64_t* word = slot<const volatile uint64_t*(WINAPI*)(void*)>(fence, 12)(fence);
  CHECK(word && *word == 5);  // the value in memory, as the game's wait loop reads it
  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT64, HANDLE)>(fence, 9)(fence, 7, event) == S_OK);
  CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);  // not reached yet
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT64)>(fence, 10)(fence, 7) == S_OK);
  CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
  CloseHandle(event);
  UINT64 frequency = 0;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT64*)>(queue, 18)(queue, &frequency) == S_OK && frequency > 0);
  CHECK(slot<ULONG(WINAPI*)(void*)>(fence, 2)(fence) == 0);  // released and freed
}

// A queue's Wait holds that queue's later work (here a Signal) until another queue signals the
// awaited value; the other queue goes on meanwhile.
TEST_CASE(d3d12x_queue_wait_holds_only_its_queue) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void *a = nullptr, *b = nullptr, *f = nullptr, *g = nullptr;
  using CreateQueueFn = HRESULT(WINAPI*)(void*, const void*, const GUID*, void**);
  using CreateFenceFn = HRESULT(WINAPI*)(void*, UINT64, UINT, const GUID*, void**);
  using FenceOpFn = HRESULT(WINAPI*)(void*, void*, UINT64);
  using ValueFn = UINT64(WINAPI*)(void*);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &a) == S_OK);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &b) == S_OK);
  CHECK(slot<CreateFenceFn>(device, 36)(device, 0, 0, nullptr, &f) == S_OK);
  CHECK(slot<CreateFenceFn>(device, 36)(device, 0, 0, nullptr, &g) == S_OK);
  CHECK(slot<FenceOpFn>(a, 17)(a, f, 1) == S_OK);  // A waits for F = 1
  CHECK(slot<FenceOpFn>(a, 16)(a, g, 1) == S_OK);  // then signals G = 1
  Sleep(20);
  CHECK(slot<ValueFn>(g, 8)(g) == 0);              // held behind the wait
  CHECK(slot<FenceOpFn>(b, 16)(b, f, 1) == S_OK);  // B signals F = 1
  CHECK(slot<ValueFn>(f, 8)(f) == 1);
  const ULONGLONG until = GetTickCount64() + 1000;
  while (slot<ValueFn>(g, 8)(g) != 1 && GetTickCount64() < until) Sleep(1);
  CHECK(slot<ValueFn>(g, 8)(g) == 1);              // A went on
}

// A list's memory-value wait (Wait32BitValueX) holds its queue, not the thread that submits it:
// the value comes from a list submitted after it on another queue, and the waiting list's own
// write lands once that one has run.
TEST_CASE(d3d12x_list_wait_met_by_a_later_list_of_another_queue) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void *a = nullptr, *b = nullptr;
  using CreateQueueFn = HRESULT(WINAPI*)(void*, const void*, const GUID*, void**);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &a) == S_OK);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &b) == S_OK);
  const uint32_t desc[4] = {0, 2, 1, 0};
  using CreateListFn = HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**);
  void *waiter = nullptr, *writer = nullptr;
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &waiter) == S_OK);
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &writer) == S_OK);
  alignas(8) static volatile uint32_t flag = 0, done = 0;
  using WaitFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  using WriteFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  slot<WaitFn>(waiter, 73)(waiter, reinterpret_cast<uint64_t>(&flag), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5, 0);
  slot<WriteFn>(waiter, 71)(waiter, reinterpret_cast<uint64_t>(&done), 7, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(waiter, 9)(waiter) == S_OK);
  slot<WriteFn>(writer, 71)(writer, reinterpret_cast<uint64_t>(&flag), 5, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(writer, 9)(writer) == S_OK);
  using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT);
  const ULONGLONG t0 = GetTickCount64();
  slot<ExecuteFn>(a, 35)(a, 1, &waiter, 0, 0);     // its wait not met: queue A holds it
  CHECK(GetTickCount64() - t0 < 500);              // the submitting thread goes on
  CHECK(done == 0);
  slot<ExecuteFn>(b, 35)(b, 1, &writer, 0, 0);
  const ULONGLONG until = GetTickCount64() + 1500;
  while (done != 7 && GetTickCount64() < until) Sleep(1);
  CHECK(flag == 5 && done == 7);
  CHECK(GetTickCount64() - t0 < 1500);             // met, not let go after 2 s
}

// A wait in the middle of a list holds only what follows it, as the console's command processor
// stands at the wait: the work before it runs, and another queue may be waiting for exactly that.
// Here list A writes X, waits for Y, writes Z; list B (another queue) waits for X, writes Y.
// Holding all of A deadlocks until a wait is let go; cut at its wait, Z lands at once.
TEST_CASE(d3d12x_list_wait_holds_only_the_work_after_it) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void *qa = nullptr, *qb = nullptr;
  using CreateQueueFn = HRESULT(WINAPI*)(void*, const void*, const GUID*, void**);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &qa) == S_OK);
  CHECK(slot<CreateQueueFn>(device, 8)(device, &qd, nullptr, &qb) == S_OK);
  const uint32_t desc[4] = {0, 2, 1, 0};
  using CreateListFn = HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**);
  void *a = nullptr, *b = nullptr;
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &a) == S_OK);
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &b) == S_OK);
  alignas(8) static volatile uint32_t x = 0, y = 0, z = 0;
  using WaitFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  using WriteFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  slot<WriteFn>(a, 71)(a, reinterpret_cast<uint64_t>(&x), 1, 0, 0);
  slot<WaitFn>(a, 73)(a, reinterpret_cast<uint64_t>(&y), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, 0);
  slot<WriteFn>(a, 71)(a, reinterpret_cast<uint64_t>(&z), 3, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(a, 9)(a) == S_OK);
  slot<WaitFn>(b, 73)(b, reinterpret_cast<uint64_t>(&x), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, 0);
  slot<WriteFn>(b, 71)(b, reinterpret_cast<uint64_t>(&y), 1, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(b, 9)(b) == S_OK);
  using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT);
  const ULONGLONG t0 = GetTickCount64();
  slot<ExecuteFn>(qa, 35)(qa, 1, &a, 0, 0);
  slot<ExecuteFn>(qb, 35)(qb, 1, &b, 0, 0);
  const ULONGLONG until = t0 + 1500;
  while (z != 3 && GetTickCount64() < until) Sleep(1);
  CHECK(x == 1 && y == 1 && z == 3);
  CHECK(GetTickCount64() - t0 < 1500);  // met, not let go after 2 s
}

// A list executed before its Close runs asynchronously, as on the console: its queue's later
// work (here a Signal) backs up behind it, and what it records after the execute is part of it.
// Close submits it all.
TEST_CASE(d3d12x_list_executed_before_close_holds_its_queue) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void *queue = nullptr, *fence = nullptr, *list = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 8)(device, &qd, nullptr, &queue) == S_OK);
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT64, UINT, const GUID*, void**)>(device, 36)(device, 0, 0, nullptr, &fence) == S_OK);
  const uint32_t desc[4] = {0, 6, 1, 0};  // automatic kickoffs off, as the game's
  using CreateListFn = HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**);
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &list) == S_OK);
  alignas(8) static volatile uint32_t before = 0, after = 0;
  using WriteFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT);
  using ValueFn = UINT64(WINAPI*)(void*);
  slot<WriteFn>(list, 71)(list, reinterpret_cast<uint64_t>(&before), 1, 0, 0);
  slot<ExecuteFn>(queue, 35)(queue, 1, &list, 0, 0);  // still open
  CHECK(slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(queue, 16)(queue, fence, 1) == S_OK);
  slot<WriteFn>(list, 71)(list, reinterpret_cast<uint64_t>(&after), 2, 0, 0);  // recorded after the execute
  Sleep(30);
  CHECK(before == 0 && after == 0 && slot<ValueFn>(fence, 8)(fence) == 0);  // nothing runs before the Close
  CHECK(slot<HRESULT(WINAPI*)(void*)>(list, 9)(list) == S_OK);
  const ULONGLONG until = GetTickCount64() + 1000;
  while (slot<ValueFn>(fence, 8)(fence) != 1 && GetTickCount64() < until) Sleep(1);
  CHECK(before == 1 && after == 2 && slot<ValueFn>(fence, 8)(fence) == 1);
}

// A list its queue holds (behind a memory-value wait) keeps the work it was executed with when
// the title resets it and records it again meanwhile, as an executed list does on the console.
TEST_CASE(d3d12x_held_list_keeps_its_work_through_reset) {
  void* device = make_device();
  D3D12_COMMAND_QUEUE_DESC qd{};
  void *queue = nullptr, *list = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 8)(device, &qd, nullptr, &queue) == S_OK);
  const uint32_t desc[4] = {0, 6, 1, 0};
  using CreateListFn = HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**);
  CHECK(slot<CreateListFn>(device, 73)(device, desc, nullptr, nullptr, nullptr, &list) == S_OK);
  alignas(8) static volatile uint32_t flag = 0, done = 0, later = 0;
  using WaitFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  using WriteFn = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);
  using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT);
  slot<WaitFn>(list, 73)(list, reinterpret_cast<uint64_t>(&flag), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5, 0);
  slot<WriteFn>(list, 71)(list, reinterpret_cast<uint64_t>(&done), 7, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(list, 9)(list) == S_OK);
  slot<ExecuteFn>(queue, 35)(queue, 1, &list, 0, 0);  // held: the flag is not 5 yet
  CHECK(slot<HRESULT(WINAPI*)(void*, void*, void*)>(list, 139)(list, nullptr, nullptr) == S_OK);  // ResetX
  slot<WriteFn>(list, 71)(list, reinterpret_cast<uint64_t>(&later), 3, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(list, 9)(list) == S_OK);  // closed, never executed
  flag = 5;
  const ULONGLONG until = GetTickCount64() + 1500;
  while (done != 7 && GetTickCount64() < until) Sleep(1);
  CHECK(done == 7 && later == 0);
}

// The lists' copies, done in title memory at submission: a buffer region, a whole buffer, and
// rows of a buffer footprint into a texture subresource (texels linear in it, layout.h).
TEST_CASE(d3d12x_copies_in_title_memory) {
  void* device = make_device();
  using CreateFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, UINT, const D3D12_RESOURCE_DESC*, UINT,
                                    const D3D12_CLEAR_VALUE*, void*, UINT, const DXGI_FORMAT*, const GUID*, void**);
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC bd{};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 65536;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_RESOURCE_DESC td{};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64;
  td.Height = 64;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  void *a = nullptr, *b = nullptr, *t = nullptr;
  CHECK(slot<CreateFn>(device, 127)(device, &heap, 0, &bd, 0, nullptr, nullptr, 0, nullptr, nullptr, &a) == S_OK);
  CHECK(slot<CreateFn>(device, 127)(device, &heap, 0, &bd, 0, nullptr, nullptr, 0, nullptr, nullptr, &b) == S_OK);
  CHECK(slot<CreateFn>(device, 127)(device, &heap, 0, &td, 0, nullptr, nullptr, 0, nullptr, nullptr, &t) == S_OK);
  if (!a || !b || !t) return;
  D3D12_RESOURCE_DESC desc{};
  uint64_t pa = 0, pb = 0, pt = 0;
  CHECK(resource_memory(a, &desc, &pa) && resource_memory(b, &desc, &pb) && resource_memory(t, &desc, &pt));
  auto* bytes_a = reinterpret_cast<uint8_t*>(pa);
  for (uint32_t k = 0; k < 65536; ++k) bytes_a[k] = static_cast<uint8_t>(k * 7 + 1);

  Recording r;
  Command region;
  region.op = kCopyBufferRegion;
  region.a[0] = reinterpret_cast<uint64_t>(b);
  region.a[1] = 100;
  region.a[2] = reinterpret_cast<uint64_t>(a);
  region.a[3] = 1000;
  region.a[4] = 50;
  r.commands.push_back(region);
  // 16 x 8 texels of a footprint (row pitch 256 bytes) to texel (4, 2) of the texture.
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  dst.pResource = static_cast<ID3D12Resource*>(t);
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dst.SubresourceIndex = 0;
  src.pResource = static_cast<ID3D12Resource*>(a);
  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  src.PlacedFootprint.Offset = 512;
  src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 8, 1, 256};
  Command tex;
  tex.op = kCopyTextureRegion;
  tex.a[0] = reinterpret_cast<uint64_t>(&dst);
  tex.a[1] = 4;
  tex.a[2] = 2;
  tex.a[4] = reinterpret_cast<uint64_t>(&src);
  tex.data_at = static_cast<uint32_t>(r.data.size());
  tex.data_size = 2 * sizeof(D3D12_TEXTURE_COPY_LOCATION);
  r.data.resize(r.data.size() + tex.data_size);
  std::memcpy(r.data.data() + tex.data_at, &dst, sizeof dst);
  std::memcpy(r.data.data() + tex.data_at + sizeof dst, &src, sizeof src);
  r.commands.push_back(tex);
  run_copies(r);

  const auto* bytes_b = reinterpret_cast<const uint8_t*>(pb);
  bool ok = true;
  for (uint32_t k = 0; k < 50; ++k) ok = ok && bytes_b[100 + k] == bytes_a[1000 + k];
  CHECK(ok && bytes_b[99] == 0 && bytes_b[150] == 0);
  TextureLayout l;
  CHECK(texture_layout(td, l));
  // The texture is in a swizzled mode (our suggestion for it: 4KB_S_X): each texel where the
  // mode's pattern puts it, its neighbours outside the region untouched.
  CHECK(subresource_tiled(l, 0));
  const auto* texels = reinterpret_cast<const uint8_t*>(pt);
  ok = true;
  for (uint32_t y = 0; y < 8; ++y) {
    for (uint32_t x = 0; x < 16; ++x) {
      ok = ok && std::memcmp(texels + texture_element_offset(l, 0, 4 + x, 2 + y, 0), bytes_a + 512 + y * 256 + x * 4, 4) == 0;
    }
  }
  const uint32_t zero = 0;
  CHECK(ok && std::memcmp(texels + texture_element_offset(l, 0, 4, 10, 0), &zero, 4) == 0 &&
        std::memcmp(texels + texture_element_offset(l, 0, 3, 2, 0), &zero, 4) == 0 &&
        std::memcmp(texels + texture_element_offset(l, 0, 20, 2, 0), &zero, 4) == 0);

  // A whole buffer.
  Recording whole;
  Command all;
  all.op = kCopyResource;
  all.a[0] = reinterpret_cast<uint64_t>(b);
  all.a[1] = reinterpret_cast<uint64_t>(a);
  whole.commands.push_back(all);
  run_copies(whole);
  CHECK(std::memcmp(bytes_b, bytes_a, 65536) == 0);
  for (void* x : {a, b, t}) slot<ULONG(WINAPI*)(void*)>(x, 2)(x);
}

TEST_CASE(d3d12x_committed_resource_memory) {
  void* device = make_device();
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = 3840;
  desc.Height = 2160;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  using CreateFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, UINT, const D3D12_RESOURCE_DESC*, UINT,
                                    const D3D12_CLEAR_VALUE*, void*, UINT, const DXGI_FORMAT*, const GUID*, void**);
  void* resource = nullptr;
  CHECK(slot<CreateFn>(device, 127)(device, &heap, D3D12_HEAP_FLAG_ALLOW_DISPLAY, &desc, 3, nullptr, nullptr, 0, nullptr,
                                     nullptr, &resource) == S_OK);
  CHECK(resource != nullptr);

  // Unified memory: the GPU address is where Map puts the CPU.
  const uint64_t gpu = slot<uint64_t(WINAPI*)(void*)>(resource, 11)(resource);
  void* cpu = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(resource, 8)(resource, 0, nullptr, &cpu) == S_OK);
  CHECK(gpu != 0 && reinterpret_cast<uint64_t>(cpu) == gpu && gpu % 65536 == 0);
  CHECK(static_cast<const uint8_t*>(cpu)[33177600 - 1] == 0);  // zeroed, and as large as it says

  D3D12_RESOURCE_DESC back{};
  slot<D3D12_RESOURCE_DESC*(WINAPI*)(D3D12_RESOURCE_DESC*, void*)>(resource, 10)(&back, resource);
  CHECK(back.Width == 3840 && back.Height == 2160 && back.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
  CHECK(slot<ULONG(WINAPI*)(void*)>(resource, 2)(resource) == 0);

  // The attributes the title's hooks dispatch on: the graphics runtime's allocator, large pages
  // for big resources, the alignment as a power of two.
  const uint64_t big = resource_attributes(33226752, 65536);
  CHECK(((big >> 16) & 0xFF) == 128 && ((big >> 14) & 3) == 2 && ((big >> 24) & 0x1F) == 16);
  const uint64_t medium = resource_attributes(65536, 65536);
  CHECK(((medium >> 14) & 3) == 1);
  CHECK(((resource_attributes(4096, 4096) >> 14) & 3) == 0);
}

// Root parameters land in user SGPRs in order, those the stage sees: vertex and pixel programs
// from s8, mesh programs from s16 (as the world's mesh programs read their table from s17 for
// the second one-dword parameter).
TEST_CASE(d3d12x_user_data_placement) {
  RootSignatureDesc d;
  RootParameter table;
  table.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  table.visibility = D3D12_SHADER_VISIBILITY_ALL;
  RootParameter cbv;
  cbv.type = D3D12_ROOT_PARAMETER_TYPE_CBV;
  cbv.visibility = D3D12_SHADER_VISIBILITY_ALL;
  RootParameter consts;
  consts.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  consts.visibility = D3D12_SHADER_VISIBILITY_ALL;
  consts.constants = 4;
  RootParameter pixel_only = consts;
  pixel_only.visibility = D3D12_SHADER_VISIBILITY_PIXEL;
  d.parameters = {table, table, table, cbv, consts, pixel_only};
  const uint64_t args[6] = {0x11111110, 0x22222220, 0x33333330, 0x0000000D44445550, 0, 0};
  std::vector<uint32_t> constants[6];
  constants[4] = {1, 2, 3, 4};
  constants[5] = {9, 9, 9, 9};
  uint32_t ms[32] = {}, ps[20] = {};
  user_data_sgprs(d, D3D12_SHADER_VISIBILITY_MESH, args, constants, ms, 32, kMeshUserDataFirst);
  CHECK(ms[15] == 0 && ms[16] == 0x11111110 && ms[17] == 0x22222220 && ms[18] == 0x33333330);
  CHECK(ms[19] == 0x44445550 && ms[20] == 0xD);
  CHECK(ms[21] == 1 && ms[24] == 4 && ms[25] == 0);
  user_data_sgprs(d, D3D12_SHADER_VISIBILITY_PIXEL, args, constants, ps, 20);
  CHECK(ps[7] == 0 && ps[8] == 0x11111110 && ps[11] == 0x44445550 && ps[12] == 0xD && ps[13] == 1 && ps[17] == 9);

  // Constants set past the declared count reach the SGPRs after them (the console writes them
  // there); the next parameter still starts after the declared ones.
  RootSignatureDesc e;
  RootParameter two = consts;
  two.constants = 2;
  e.parameters = {two, table};
  const uint64_t eargs[2] = {0, 0x55555550};
  std::vector<uint32_t> econst[2];
  econst[0] = {7, 8, 9, 10};
  uint32_t es[32] = {};
  user_data_sgprs(e, D3D12_SHADER_VISIBILITY_MESH, eargs, econst, es, 32, kMeshUserDataFirst);
  CHECK(es[16] == 7 && es[17] == 8 && es[18] == 0x55555550 && es[19] == 10);

  // Heaps indexed directly: their addresses after the parameters, the resource heap's first (the
  // world's G-buffer mesh programs: 3 tables s16-s18, a root view s19-s20, 2 constants s21-s22,
  // the resource heap s23, the sampler heap s24).
  RootSignatureDesc g;
  g.flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
  g.parameters = {table, table, table, cbv, two};
  const uint64_t gargs[5] = {0x35841900, 0x371ffe80, 0x371ffa00, 0x0000000D10B34000, 0};
  std::vector<uint32_t> gconst[5];
  gconst[4] = {0x18a8eecc, 0x03078950};
  const uint64_t heaps[2] = {0x380f0000, 0x390f0000};
  uint32_t gs[32] = {};
  user_data_sgprs(g, D3D12_SHADER_VISIBILITY_MESH, gargs, gconst, gs, 32, kMeshUserDataFirst, heaps);
  CHECK(gs[19] == 0x10B34000 && gs[20] == 0xD && gs[21] == 0x18a8eecc && gs[22] == 0x03078950);
  CHECK(gs[23] == 0x380f0000 && gs[24] == 0x390f0000 && gs[25] == 0);
  uint32_t none[32] = {};
  user_data_sgprs(g, D3D12_SHADER_VISIBILITY_MESH, gargs, gconst, none, 32, kMeshUserDataFirst);
  CHECK(none[23] == 0);  // without the list's heaps, nothing is placed
}

TEST_CASE(d3d12x_root_signature_round_trip) {
  // A 1.1 root signature: a table of two ranges, root constants, a root UAV, a static sampler,
  // and a console flag bit, which must pass through.
  D3D12_DESCRIPTOR_RANGE1 ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 1, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 3, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
  };
  D3D12_ROOT_PARAMETER1 params[3] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {2, ranges};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {5, 0, 12};
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[2].Descriptor = {7, 2, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
  D3D12_STATIC_SAMPLER_DESC sampler{};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.MaxLOD = 1000.0f;
  sampler.ShaderRegister = 9;
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
  desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  desc.Desc_1_1 = {3, params, 1, &sampler, static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x3000000)};

  void* blob = nullptr;
  void* error = reinterpret_cast<void*>(1);
  CHECK(serialize_versioned_root_signature(&desc, &blob, &error) == S_OK);
  CHECK(blob != nullptr && error == nullptr);
  const void* data = slot<void*(WINAPI*)(void*)>(blob, 3)(blob);
  const SIZE_T size = slot<SIZE_T(WINAPI*)(void*)>(blob, 4)(blob);
  // 24 header + 3 x 12 parameters + (8 + 2 x 24) table + 12 constants + 12 descriptor + 52 sampler
  CHECK(size == 24 + 36 + 56 + 12 + 12 + 52);

  RootSignatureDesc back;
  CHECK(parse_root_signature(data, size, back));
  CHECK(back.version == 2 && back.flags == 0x3000000);
  CHECK(back.parameters.size() == 3 && back.samplers.size() == 1);
  CHECK(back.parameters[0].ranges.size() == 2 && back.parameters[0].ranges[1].base_register == 3);
  CHECK(back.parameters[0].ranges[1].table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
  CHECK(back.parameters[0].ranges[0].flags == D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC);
  CHECK(back.parameters[1].constants == 12 && back.parameters[1].visibility == D3D12_SHADER_VISIBILITY_PIXEL);
  CHECK(back.parameters[2].shader_register == 7 && back.parameters[2].space == 2);
  CHECK(back.samplers[0].ShaderRegister == 9 && back.samplers[0].MaxLOD == 1000.0f);

  // The device takes the blob back.
  void* device = make_device();
  void* rs = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, const GUID*, void**)>(device, 16)(device, 1, data, size,
                                                                                               nullptr, &rs) == S_OK);
  CHECK(rs != nullptr);
  CHECK(slot<ULONG(WINAPI*)(void*)>(blob, 2)(blob) == 0);

  // A bad description fails with an error blob.
  desc.Version = static_cast<D3D_ROOT_SIGNATURE_VERSION>(9);
  CHECK(serialize_versioned_root_signature(&desc, &blob, &error) == E_INVALIDARG);
  CHECK(blob == nullptr && error != nullptr);
}

TEST_CASE(d3d12x_frame_events_pace_frames) {
  void* device = make_device();
  using IntervalFn = HRESULT(WINAPI*)(void*, void*, UINT, UINT, UINT);
  using WaitFn = HRESULT(WINAPI*)(void*, UINT, UINT, uint64_t, UINT, uint64_t*);
  CHECK(slot<IntervalFn>(device, 78)(device, nullptr, 10000, 1, 0) == S_OK);  // 10 ms frames
  uint64_t first = 0, second = 0, third = 0;
  CHECK(slot<WaitFn>(device, 80)(device, 0, 0, 0, 2, &first) == S_OK);
  LARGE_INTEGER f, a, b;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&a);
  CHECK(slot<WaitFn>(device, 80)(device, 0, 0, 0, 2, &second) == S_OK);
  // Another event type sees the frame that has begun, without waiting for the next.
  uint64_t other = 0;
  CHECK(slot<WaitFn>(device, 80)(device, 2, INFINITE, 0, 0, &other) == S_OK);
  CHECK(other == second);
  CHECK(slot<WaitFn>(device, 80)(device, 0, 0, 0, 2, &third) == S_OK);
  QueryPerformanceCounter(&b);
  const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
  CHECK(second == first + 1 && third == second + 1);  // tokens count frames
  CHECK(ms > 15.0 && ms < 40.0);                       // two frame starts, 10 ms apart
}

TEST_CASE(d3d12x_command_lists_record_commands) {
  void* device = make_device();
  const uint32_t desc[4] = {0, 2, 1, 0};
  void* list = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**)>(device, 73)(
            device, desc, nullptr, nullptr, nullptr, &list) == S_OK);
  CHECK(list != nullptr);
  // The console's slots: DrawInstanced 12, OMSetRenderTargets 50, ClearRenderTargetView 52,
  // Close 9, Reset 139.
  const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  slot<void(WINAPI*)(void*, uint64_t, const float*, UINT, const D3D12_RECT*)>(list, 52)(list, 0x1234, color, 0, nullptr);
  const uint64_t targets[2] = {0x100, 0x140};
  const uint64_t depth = 0x200;
  slot<void(WINAPI*)(void*, UINT, const uint64_t*, BOOL, const uint64_t*)>(list, 50)(list, 2, targets, FALSE, &depth);
  slot<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(list, 12)(list, 3, 1, 0, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(list, 9)(list) == S_OK);

  const Recording* r = recording_of(list);
  CHECK(r && r->closed && r->commands.size() == 3);
  if (r && r->commands.size() == 3) {
    const Command& clear = r->commands[0];
    CHECK(clear.op == kClearRenderTargetView && clear.a[0] == 0x1234 && clear.data_size == 16);
    float kept[4] = {};
    std::memcpy(kept, r->data.data() + clear.data_at, sizeof kept);
    CHECK(kept[2] == 0.75f);
    const Command& rts = r->commands[1];
    uint64_t handles[3] = {};
    CHECK(rts.op == kSetRenderTargets && rts.data_size == 24);
    std::memcpy(handles, r->data.data() + rts.data_at, sizeof handles);
    CHECK(handles[1] == 0x140 && handles[2] == 0x200);
    CHECK(r->commands[2].op == kDrawInstanced && r->commands[2].a[0] == 3);
  }
  CHECK(slot<HRESULT(WINAPI*)(void*, void*, void*)>(list, 139)(list, nullptr, nullptr) == S_OK);
  CHECK(recording_of(list)->commands.empty());
}

TEST_CASE(d3d12x_clear_runs_on_the_host_gpu_and_presents) {
  using namespace am::rt;
  void* device = make_device();
  // A 64 x 48 render target (slot 127) and a view of it in a render-target heap of ours.
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = 64;
  desc.Height = 48;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  using CreateFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, UINT, const D3D12_RESOURCE_DESC*, UINT,
                                    const D3D12_CLEAR_VALUE*, void*, UINT, const DXGI_FORMAT*, const GUID*, void**);
  void* target = nullptr;
  CHECK(slot<CreateFn>(device, 127)(device, &heap, 0, &desc, 2, nullptr, nullptr, 0, nullptr, nullptr, &target) == S_OK);
  struct {
    uint32_t type, count, flags, node_mask;
    uint64_t address, size;
  } heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, 0, 1, 0, 0};
  void* rtv_heap = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 14)(device, &heap_desc, nullptr, &rtv_heap) == S_OK);
  const uint64_t rtv = slot<uint64_t(WINAPI*)(void*)>(rtv_heap, 9)(rtv_heap);
  slot<void(WINAPI*)(void*, void*, const void*, uint64_t)>(device, 20)(device, target, nullptr, rtv);

  // The console list clears it; the console queue submits it.
  const uint32_t list_desc[4] = {0, 2, 1, 0};
  void* list = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**)>(device, 73)(
            device, list_desc, nullptr, nullptr, nullptr, &list) == S_OK);
  const float color[4] = {1.0f, 0.5f, 0.0f, 1.0f};
  slot<void(WINAPI*)(void*, uint64_t, const float*, UINT, const D3D12_RECT*)>(list, 52)(list, rtv, color, 0, nullptr);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(list, 9)(list) == S_OK);
  D3D12_COMMAND_QUEUE_DESC qd{};
  void* queue = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 8)(device, &qd, nullptr, &queue) == S_OK);
  slot<void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT)>(queue, 35)(queue, 1, &list, 0, 0);

  ID3D12Resource* host = host_texture(target, false);
  if (!present::host_gpu()) {
    CHECK(host == nullptr);  // no D3D12 here: nothing ran
    return;
  }
  CHECK(host != nullptr);
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"AmericasClearTest";
  RegisterClassW(&wc);
  HWND window = CreateWindowExW(0, wc.lpszClassName, L"clear test", WS_OVERLAPPEDWINDOW, 0, 0, 320, 200, nullptr, nullptr,
                                wc.hInstance, nullptr);
  present::Presenter presenter(window);
  present::Image image;
  image.gpu = host;
  image.width = 64;
  image.height = 48;
  image.format = DXGI_FORMAT_R8G8B8A8_UNORM;
  std::vector<uint8_t> shown;
  CHECK(presenter.present(image, &shown));
  CHECK(shown.size() == 64u * 48 * 4);
  bool all = shown.size() == 64u * 48 * 4;
  for (size_t i = 0; all && i < shown.size(); i += 4) {
    all = shown[i] == 255 && (shown[i + 1] == 127 || shown[i + 1] == 128) && shown[i + 2] == 0 && shown[i + 3] == 255;
  }
  CHECK(all);
  DestroyWindow(window);
}

// The runtime binding: a translated program reads title memory through the page table and
// writes back into it, zero copy. Its user SGPRs are root constants: s[0:1] the input's
// address, s[2:3] the output's.
TEST_CASE(d3d12x_translated_program_uses_title_memory_in_place) {
  using namespace am;
  const std::vector<uint32_t> code = {
      0xf4000100, 0xfa000004,  // s_load_dword s4, s[0:1], 0x4
      0xbf8cc07f,              // s_waitcnt lgkmcnt(0)
      0x7e020204,              // v_mov_b32 v1, s4
      0x7e040280,              // v_mov_b32 v2, 0
      0xdc308008, 0x03000002,  // global_load_dword v3, v2, s[0:1] offset:8
      0xbf8c3f70,              // s_waitcnt vmcnt(0)
      0x4a020701,              // v_add_nc_u32 v1, v1, v3
      0xdc708000, 0x00020102,  // global_store_dword v2, v1, s[2:3]
      0xbf810000,              // s_endpgm
  };
  shader::TranslateInput in;
  in.code = code;
  in.stage = shader::HwStage::Cs;
  in.vgprs = 4;
  in.cs_rsrc2 = 4u << 1;  // four user SGPRs
  in.cs_threads[0] = 64;
  const shader::Translation t = shader::translate(in, shader::Binding::Runtime);
  CHECK(t.ok);
  if (!t.ok) {
    std::printf("    not translated: %s\n", t.failure.c_str());
    return;
  }
  std::string why;
  if (!rt::present::host_gpu() || !host::dxc_available(&why)) return;
  const host::CompileResult c = host::compile_hlsl(t.hlsl, t.entry, t.profile);
  CHECK(c.ok);
  if (!c.ok) {
    std::printf("    DXC: %s\n", c.messages.substr(0, 2000).c_str());
    return;
  }
  // Title memory: a 64 KiB allocation of its own in the title's range (below 2^40), as the game's
  // graphics heaps are.
  auto* mem = static_cast<uint32_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  mem[1] = 40;
  mem[2] = 2;
  CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  ID3D12RootSignature* root = translated_root_signature();
  CHECK(root != nullptr);
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = root;
  pd.CS = {c.dxil.data(), c.dxil.size()};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  CHECK(SUCCEEDED(gpu->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))));
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&list));
  flush_page_table(list.Get());
  flush_bindings(list.Get());
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  list->SetComputeRootSignature(root);
  list->SetComputeRootUnorderedAccessView(1, bindings_table());  // the image binding table, u0
  const uint64_t in_at = reinterpret_cast<uint64_t>(mem), out_at = in_at + 0x100;
  uint32_t user[kUserDataConstants] = {static_cast<uint32_t>(in_at), static_cast<uint32_t>(in_at >> 32),
                                       static_cast<uint32_t>(out_at), static_cast<uint32_t>(out_at >> 32)};
  list->SetComputeRoot32BitConstants(0, kUserDataConstants, user, 0);
  list->Dispatch(1, 1, 1);
  list->Close();
  run_flushed(gpu, list.Get());
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  CHECK(mem[0x40] == 42);  // 40 + 2, written by the GPU into the title's own pages
  VirtualFree(mem, 0, MEM_RELEASE);
}

// A rect list's geometry shader (made as DXIL of ours from the stages' PSV0) between stages that
// declare their parameters as the game's source did, as lifted programs do (halves, integers, two
// float2s in one register, noperspective position): D3D12 makes the pipeline, its stages link.
// One taking float4s throughout (the translated programs' form) is refused for such stages (the
// debug layer's id 662).
TEST_CASE(d3d12x_rect_list_geometry_shader_links_typed_stages) {
  using namespace am;
  using Microsoft::WRL::ComPtr;
  std::string why;
  if (!rt::present::host_gpu() || !host::dxc_available(&why)) return;
  const std::string io = R"(
struct V {
  noperspective float4 pos : SV_Position;
  min16float4 c0 : COLOR0;
  nointerpolation uint c3 : COLOR3;
  nointerpolation uint t20 : TEXCOORD20;
  nointerpolation uint2 t16 : TEXCOORD16;
  float2 t1 : TEXCOORD1;
  float2 t2 : TEXCOORD2;
  min16float3 t3 : TEXCOORD3;
  float3 t10 : TEXCOORD10;
};
)";
  const host::CompileResult vs = host::compile_hlsl(io + R"(
V main(uint id : SV_VertexID) {
  V v;
  v.pos = float4(id & 1, id >> 1, 0, 1);
  v.c0 = min16float4(1, 0, 0, 1);
  v.c3 = id; v.t20 = id + 1; v.t16 = uint2(id, 2);
  v.t1 = float2(0.5, 0.25); v.t2 = float2(id, 1);
  v.t3 = min16float3(0, 1, 0); v.t10 = float3(1, 2, 3);
  return v;
}
)", "main", "vs_6_0");
  const host::CompileResult ps = host::compile_hlsl(io + R"(
float4 main(V v) : SV_Target {
  return float4(v.c0.x + v.t1.x + v.t2.y + v.t3.y + v.t10.z, v.c3 + v.t20 + v.t16.y, 0, 1);
}
)", "main", "ps_6_0");
  CHECK(vs.ok && ps.ok);
  if (!vs.ok || !ps.ok) {
    std::printf("    DXC: %s %s\n", vs.messages.substr(0, 600).c_str(), ps.messages.substr(0, 600).c_str());
    return;
  }
  bool failed = true;
  const std::vector<uint8_t> gs = rt::d3d12x::stage_geometry_shader(vs.dxil, ps.dxil, true, failed);
  CHECK(!failed && !gs.empty());
  if (gs.empty()) return;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  D3D12_ROOT_SIGNATURE_DESC rd{};
  ComPtr<ID3DBlob> blob, errors;
  CHECK(SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)));
  ComPtr<ID3D12RootSignature> root;
  CHECK(SUCCEEDED(gpu->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root.Get();
  d.VS = {vs.dxil.data(), vs.dxil.size()};
  d.PS = {ps.dxil.data(), ps.dxil.size()};
  d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  d.SampleMask = UINT_MAX;
  d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  d.RasterizerState.DepthClipEnable = TRUE;
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  d.NumRenderTargets = 1;
  d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.GS = {gs.data(), gs.size()};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(SUCCEEDED(gpu->device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))));
  // The float4 form, for contrast: D3D12 refuses it (when it checks linkage without its debug layer).
  const host::CompileResult wide = host::compile_hlsl(R"(
struct W {
  float4 f0 : SV_Position; float4 f1 : COLOR0; float4 f2 : COLOR3; float4 f3 : TEXCOORD20; float4 f4 : TEXCOORD16;
  float4 f5 : TEXCOORD1; float4 f6 : TEXCOORD2; float4 f7 : TEXCOORD3; float4 f8 : TEXCOORD10;
};
[maxvertexcount(3)] void main(triangle W v[3], inout TriangleStream<W> s) { s.Append(v[0]); s.Append(v[1]); s.Append(v[2]); }
)", "main", "gs_6_0");
  CHECK(wide.ok);
  if (!wide.ok) return;
  d.GS = {wide.dxil.data(), wide.dxil.size()};
  ComPtr<ID3D12PipelineState> refused;
  if (SUCCEEDED(gpu->device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&refused)))) {
    std::printf("    (this D3D12 made the float4 form too: it checks linkage only with its debug layer)\n");
  }
}

// What the driver's pipeline compiles cost the process: with AM_PIPELINE_MEMORY set to a folder
// of compiled programs (the translator's dxil folder, rt<N>), the largest compute programs there
// (AM_PIPELINE_MEMORY_COUNT, default 12) are made into pipelines one at a time, and the process
// commit and the GPU's memory are logged around each. Nothing runs on the GPU. Without the
// variable the test does nothing.
TEST_CASE(d3d12x_driver_pipeline_memory) {
  using namespace am;
  char dir[1024] = {}, count_text[32] = {};
  if (!GetEnvironmentVariableA("AM_PIPELINE_MEMORY", dir, sizeof dir)) return;
  const size_t count = GetEnvironmentVariableA("AM_PIPELINE_MEMORY_COUNT", count_text, sizeof count_text) ? std::stoul(count_text) : 12;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  // AM_PIPELINE_MEMORY_SPLIT=1: split programs' parts (their root signature).
  ID3D12RootSignature* root =
      GetEnvironmentVariableA("AM_PIPELINE_MEMORY_SPLIT", nullptr, 0) ? translated_split_root_signature() : translated_root_signature();
  CHECK(root != nullptr);
  if (!root) return;
  // The program kind of a DXIL container: its DXIL part's version word, kind in the high half.
  const auto kind_of = [](const std::vector<uint8_t>& b) -> int {
    if (b.size() < 32 || std::memcmp(b.data(), "DXBC", 4) != 0) return -1;
    uint32_t parts = 0;
    std::memcpy(&parts, b.data() + 28, 4);
    for (uint32_t k = 0; k < parts && 32 + 4 * k + 4 <= b.size(); ++k) {
      uint32_t at = 0;
      std::memcpy(&at, b.data() + 32 + 4 * k, 4);
      if (at + 12 > b.size()) return -1;
      if (std::memcmp(b.data() + at, "DXIL", 4) == 0) {
        uint32_t version = 0;
        std::memcpy(&version, b.data() + at + 8, 4);
        return static_cast<int>(version >> 16);
      }
    }
    return -1;
  };
  std::vector<std::pair<uintmax_t, std::filesystem::path>> files;
  std::error_code ec;
  // AM_PIPELINE_MEMORY_BELOW=<KiB>: only DXIL smaller than that (the sizes a game run makes).
  char below_text[32] = {};
  const uintmax_t below = GetEnvironmentVariableA("AM_PIPELINE_MEMORY_BELOW", below_text, sizeof below_text)
                              ? std::strtoull(below_text, nullptr, 10) * 1024
                              : UINTMAX_MAX;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    if (e.path().extension() == ".dxil" && e.file_size(ec) < below) files.emplace_back(e.file_size(ec), e.path());
  }
  std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  const auto commit = [] {
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
    return static_cast<double>(pm.PrivateUsage) / (1 << 20);
  };
  Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
  gpu->adapter.As(&a3);
  const auto video = [&](DXGI_MEMORY_SEGMENT_GROUP group) {
    DXGI_QUERY_VIDEO_MEMORY_INFO i{};
    if (a3) a3->QueryVideoMemoryInfo(0, group, &i);
    return static_cast<double>(i.CurrentUsage) / (1 << 20);
  };
  std::setvbuf(stdout, nullptr, _IONBF, 0);  // each line as it comes: a run may be ended by its memory
  std::printf("    start: commit %.0f MiB, GPU local %.0f MiB, shared %.0f MiB\n", commit(), video(DXGI_MEMORY_SEGMENT_GROUP_LOCAL),
              video(DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL));
  std::vector<Microsoft::WRL::ComPtr<ID3D12PipelineState>> made;
  for (const auto& [size, path] : files) {
    if (made.size() >= count) break;
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (kind_of(b) != 5) continue;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root;
    pd.CS = {b.data(), b.size()};
    const double before = commit(), local_before = video(DXGI_MEMORY_SEGMENT_GROUP_LOCAL);
    const auto t0 = std::chrono::steady_clock::now();
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = gpu->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("    %s: %.0f KiB of DXIL, 0x%08lx, %.0f ms, commit %+.1f MiB (now %.0f), GPU local %+.1f MiB\n",
                path.stem().string().substr(0, 16).c_str(), size / 1024.0, static_cast<unsigned long>(hr), ms, commit() - before, commit(),
                video(DXGI_MEMORY_SEGMENT_GROUP_LOCAL) - local_before);
    if (SUCCEEDED(hr)) made.push_back(pso);
  }
  std::printf("    %zu made: commit %.0f MiB, GPU local %.0f MiB\n", made.size(), commit(), video(DXGI_MEMORY_SEGMENT_GROUP_LOCAL));
  made.clear();
  std::printf("    released: commit %.0f MiB, GPU local %.0f MiB\n", commit(), video(DXGI_MEMORY_SEGMENT_GROUP_LOCAL));
}

// A graphics pipeline from two DXIL files (AM_PIPELINE_VS, AM_PIPELINE_PS) with the translated
// programs' root signature, its vertex inputs float4s named in AM_PIPELINE_LAYOUT (comma
// separated semantics, index 0), one R8G8B8A8 target: to reproduce a pipeline the driver's
// compiler fails on, outside a game run. Without the variables the test does nothing.
// ExecuteIndirect's arguments are in title memory, written by the GPU: the runtime copies them,
// and the count (at most the max count), on the GPU into a buffer the host's ExecuteIndirect reads.
TEST_CASE(d3d12x_indirect_arguments_copied_on_the_gpu) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  auto* mem = static_cast<uint32_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  for (uint32_t i = 0; i < 24; ++i) mem[16 + i] = 1000 + i;  // two 48-byte records at +64
  mem[100] = 7;                                               // a count past the max (2)
  CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = 4096;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  b.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Microsoft::WRL::ComPtr<ID3D12Resource> args, back;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&args))));
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  b.Flags = D3D12_RESOURCE_FLAG_NONE;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&back))));
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
  flush_page_table(list.Get());
  flush_bindings(list.Get());
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  const IndirectCopy copy{base + 64, 96, base + 400, 256, 2};
  CHECK(copy_indirect_arguments(list.Get(), bindings_table(), args.Get(), &copy, 1));
  D3D12_RESOURCE_BARRIER t{};
  t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  t.Transition.pResource = args.Get();
  t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  t.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  t.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  list->ResourceBarrier(1, &t);
  list->CopyBufferRegion(back.Get(), 0, args.Get(), 0, 4096);
  list->Close();
  run_flushed(gpu, list.Get());
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  uint32_t* out = nullptr;
  CHECK(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(&out))));
  if (out) {
    CHECK(out[64] == 1000 && out[64 + 23] == 1023);  // the records at byte 256
    CHECK(out[64 + 24] == 2);                       // then the count, held to the max
  }
  VirtualFree(mem, 0, MEM_RELEASE);
}

// Our DXIL container hash is the validator's: a container it signed, its hash cleared and signed
// by us, comes back the same (so a container compiled without the validator can be signed).
TEST_CASE(dxil_container_signed_as_the_validator_signs) {
  using namespace am;
  if (!host::dxc_available()) return;
  for (const char* src : {"[numthreads(8, 1, 1)] void main(uint3 i : SV_DispatchThreadID) {}",
                          "RWByteAddressBuffer b : register(u0);\n[numthreads(64, 1, 1)] void main(uint3 i : SV_DispatchThreadID) "
                          "{ b.Store(i.x * 4, i.x * 3 + 1); }"}) {
    const host::CompileResult r = host::compile_hlsl(src, "main", "cs_6_6");
    CHECK(r.ok);
    if (!r.ok) continue;
    std::vector<uint8_t> ours = r.dxil;
    std::fill(ours.begin() + 4, ours.begin() + 20, uint8_t{0});
    host::sign_dxil_container(ours);
    CHECK(ours == r.dxil);
  }
}

// Indirect records as the GPU takes them: one the title has not filled (all ones) runs empty, so a
// dispatch of billions of groups cannot keep the GPU until Windows resets it; real records stay.
TEST_CASE(d3d12x_indirect_records_the_title_left_unfilled_run_empty) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  auto* mem = static_cast<uint32_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
  const uint32_t dispatches[6] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 100, 2, 1};  // at +0
  const uint32_t meshes[6] = {70000, 1, 1, 5, 1, 1};                                     // at +256
  const uint32_t draws[8] = {48, 1, 0, 0, 0xFFFFFFFFu, 1, 0, 0};                         // at +512
  std::memcpy(mem, dispatches, sizeof dispatches);
  std::memcpy(mem + 64, meshes, sizeof meshes);
  std::memcpy(mem + 128, draws, sizeof draws);
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = 4096;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  b.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  Microsoft::WRL::ComPtr<ID3D12Resource> args, back;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&args))));
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  b.Flags = D3D12_RESOURCE_FLAG_NONE;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&back))));
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
  flush_page_table(list.Get());
  flush_bindings(list.Get());
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  // One batch, as a barrier segment's calls are copied: no barrier between the copies.
  const IndirectCopy copies[3] = {{base, 24, 0, 0, 2, 12, 3},               // dispatches
                                  {base + 256, 24, 0, 256, 2, 12, 4},       // mesh dispatches
                                  {base + 512, 32, 0, 512, 2, 16, 1}};      // draws
  CHECK(copy_indirect_arguments(list.Get(), bindings_table(), args.Get(), copies, 3));
  D3D12_RESOURCE_BARRIER to_copy{};
  to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  to_copy.Transition = {args.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &to_copy);
  list->CopyBufferRegion(back.Get(), 0, args.Get(), 0, 4096);
  list->Close();
  run_flushed(gpu, list.Get());
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  uint32_t* out = nullptr;
  CHECK(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(&out))));
  if (out) {
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);        // never filled: empty
    CHECK(out[3] == 100 && out[4] == 2 && out[5] == 1);      // a real dispatch as asked
    CHECK(out[6] == 2);                                      // the count
    CHECK(out[64] == 0 && out[65] == 0 && out[66] == 0);     // past D3D12's mesh limit: empty
    CHECK(out[67] == 5 && out[68] == 1 && out[69] == 1);
    CHECK(out[128] == 48 && out[129] == 1);                  // a real draw
    CHECK(out[132] == 0 && out[133] == 0);                   // never filled: empty
  }
  VirtualFree(mem, 0, MEM_RELEASE);
}

// Buffer copies and fills run on the GPU in the list's order (as the console's CP does them): an
// unaligned copy, a second copy that reads what the first wrote, an unaligned fill; the bytes
// around each stay as they were.
TEST_CASE(d3d12x_memory_copies_run_on_the_gpu_in_order) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  for (int i = 0; i < 65536; ++i) mem[i] = static_cast<uint8_t>(i * 7 + 1);
  std::vector<uint8_t> before(mem, mem + 65536);
  CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
  flush_page_table(list.Get());
  flush_bindings(list.Get());
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  CHECK(record_memory_copy(list.Get(), bindings_table(), base + 1001, base + 3, 37, false, 0));   // 37 bytes, both unaligned
  CHECK(record_memory_copy(list.Get(), bindings_table(), base + 4002, base + 1001, 37, false, 0));  // what the first wrote
  CHECK(record_memory_copy(list.Get(), bindings_table(), base + 8002, 0, 12, true, 0xAABBCCDDu));    // the pattern from +8002
  list->Close();
  run_flushed(gpu, list.Get());
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  std::vector<uint8_t> want = before;
  std::memmove(want.data() + 1001, before.data() + 3, 37);
  std::memmove(want.data() + 4002, before.data() + 3, 37);
  const uint8_t pattern[4] = {0xDD, 0xCC, 0xBB, 0xAA};
  for (int i = 0; i < 12; ++i) want[8002 + i] = pattern[i & 3];
  int wrong = 0;
  for (int i = 0; i < 65536; ++i) wrong += mem[i] != want[i];
  CHECK(wrong == 0);
  VirtualFree(mem, 0, MEM_RELEASE);
}

// The GPU's tables (the page table, the binding table) follow the order lists are submitted in,
// not recorded in. Two console lists fill title memory the GPU has not seen before, recorded in
// one order and submitted in the other: the one submitted first must already find the memory
// in the page table. (With the tables' upkeep inside the list that recorded first, the list
// submitted first ran without it and its fill went nowhere; at the world's start the same with
// the binding table put an older table back on the GPU, with views of textures freed since.)
TEST_CASE(d3d12x_tables_follow_the_submission_order) {
  using namespace am;
  void* device = make_device();
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  auto* mem = static_cast<uint32_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  using Create = HRESULT(WINAPI*)(void*, const uint32_t*, void*, void*, const GUID*, void**);
  using Fill = void(WINAPI*)(void*, uint64_t, uint64_t, uint64_t, uint64_t);  // FillMemoryWith32BitValueX
  const uint32_t list_desc[4] = {0, 2, 1, 0};
  void* first = nullptr;
  void* second = nullptr;
  CHECK(slot<Create>(device, 73)(device, list_desc, nullptr, nullptr, nullptr, &first) == S_OK);
  CHECK(slot<Create>(device, 73)(device, list_desc, nullptr, nullptr, nullptr, &second) == S_OK);
  slot<Fill>(first, 63)(first, base, 64, 0x11111111u, 0);  // recorded first: the memory's window opens here
  CHECK(slot<HRESULT(WINAPI*)(void*)>(first, 9)(first) == S_OK);
  slot<Fill>(second, 63)(second, base + 64, 64, 0x22222222u, 0);
  CHECK(slot<HRESULT(WINAPI*)(void*)>(second, 9)(second) == S_OK);
  D3D12_COMMAND_QUEUE_DESC qd{};
  void* queue = nullptr;
  CHECK(slot<HRESULT(WINAPI*)(void*, const void*, const GUID*, void**)>(device, 8)(device, &qd, nullptr, &queue) == S_OK);
  using Execute = void(WINAPI*)(void*, UINT, void* const*, uint64_t, UINT);
  slot<Execute>(queue, 35)(queue, 1, &second, 0, 0);  // submitted first
  slot<Execute>(queue, 35)(queue, 1, &first, 0, 0);
  gpu->wait_idle();
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  int wrong = 0;
  for (int i = 0; i < 16; ++i) wrong += mem[i] != 0x11111111u;
  for (int i = 16; i < 32; ++i) wrong += mem[i] != 0x22222222u;
  for (int i = 32; i < 64; ++i) wrong += mem[i] != 0u;
  CHECK(wrong == 0);
  VirtualFree(mem, 0, MEM_RELEASE);
}

// A cube or 3D view's T# keeps its own type, never the 2D one: the table binds 2D views only,
// and a 2D view read by a cube instruction (a TextureCube) faulted on the GPU past the texture's
// end. The cube's T# must not even equal the 2D view's of the same memory, which the table has.
TEST_CASE(d3d12x_cube_and_3d_views_keep_their_type) {
  using namespace am;
  auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 64;
  d.Height = 64;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.Format = d.Format;
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  uint32_t flat[8] = {}, cube[8] = {}, volume[8] = {};
  bind_texture_view(d, v, base, flat);
  CHECK((flat[3] >> 28) == 9u);
  D3D12_RESOURCE_DESC c = d;
  c.DepthOrArraySize = 6;
  D3D12_SHADER_RESOURCE_VIEW_DESC cv = v;
  cv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
  cv.TextureCube.MipLevels = 1;
  bind_texture_view(c, cv, base, cube);
  CHECK((cube[3] >> 28) != 9u);
  CHECK(!std::equal(cube, cube + 8, flat));
  D3D12_RESOURCE_DESC t = d;
  t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  t.DepthOrArraySize = 4;
  D3D12_SHADER_RESOURCE_VIEW_DESC tv = v;
  tv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
  tv.Texture3D.MipLevels = 1;
  bind_texture_view(t, tv, base, volume);
  CHECK((volume[3] >> 28) != 9u);
  VirtualFree(mem, 0, MEM_RELEASE);
}

// A view of a streamed texture's held levels: its T# names them as the console's does
// (MostDetailedMip and MipLevels as BASE_LEVEL and LAST_LEVEL, ResourceMinLODClamp as MIN_LOD),
// and the texture read back from it is the whole chain, viewed from those levels only. With the
// whole chain named, the host view read the larger levels from the next textures' bytes (the
// guard's face, run 1746).
TEST_CASE(d3d12x_views_keep_their_levels_and_clamp) {
  using namespace am;
  auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(1 << 21, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 1024;
  d.Height = 1024;
  d.DepthOrArraySize = 1;
  d.MipLevels = 9;  // 1024 to 4 (the chain's 11 levels end in the mip tail)
  d.Format = DXGI_FORMAT_BC1_UNORM_SRGB;
  d.SampleDesc.Count = 1;
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.Format = d.Format;
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.Texture2D.MipLevels = UINT_MAX;
  // The whole chain: the words as before (BASE_LEVEL 0, LAST_LEVEL 8, MIN_LOD 0).
  uint32_t whole[8] = {};
  bind_texture_view(d, v, base, whole);
  CHECK(((whole[3] >> 12) & 15) == 0u && ((whole[3] >> 16) & 15) == 8u && ((whole[1] >> 8) & 0xFFF) == 0u);
  CHECK(binding::tsharp_first_level(whole, 9) == 0u);
  // Clamped to level 3.5: MIN_LOD 3.5 in 4.8 fixed point; reads from level 3 on.
  v.Texture2D.ResourceMinLODClamp = 3.5f;
  uint32_t clamped[8] = {};
  bind_texture_view(d, v, base, clamped);
  CHECK(((clamped[1] >> 8) & 0xFFF) == 0x380u);
  const binding::TSharpLevels c = binding::tsharp_levels(clamped, 9);
  CHECK(c.base == 0u && c.count == 9u && c.min_lod == 3.5f);
  CHECK(binding::tsharp_first_level(clamped, 9) == 3u);
  CHECK(!std::equal(clamped, clamped + 8, whole));
  // From level 2, four levels: BASE_LEVEL 2, LAST_LEVEL 5.
  v.Texture2D.ResourceMinLODClamp = 0.0f;
  v.Texture2D.MostDetailedMip = 2;
  v.Texture2D.MipLevels = 4;
  uint32_t later[8] = {};
  bind_texture_view(d, v, base, later);
  const binding::TSharpLevels l = binding::tsharp_levels(later, 9);
  CHECK(l.base == 2u && l.count == 4u && l.min_lod == 0.0f);
  CHECK(binding::tsharp_first_level(later, 9) == 2u);
  // The texture from each T#: the same whole chain at the same place.
  for (const uint32_t* w : {whole, clamped, later}) {
    D3D12_RESOURCE_DESC got{};
    uint64_t at = 0;
    CHECK(binding::texture_from_descriptor(w, got, at));
    CHECK(at == base && got.Width == 1024 && got.Height == 1024 && got.MipLevels == 9 && got.Format == DXGI_FORMAT_BC1_UNORM_SRGB);
  }
  VirtualFree(mem, 0, MEM_RELEASE);
}
// Other T#s of one texture (its whole chain, a clamp, other levels: the same memory, description and
// format) view one copy (docs/notes/memory-plan.md section 10): one texture at the address, with a
// view of it for each other T#, each its own image; dropped, the copy takes their views with it.
TEST_CASE(d3d12x_tsharps_of_one_texture_share_its_copy) {
  using namespace am;
  using namespace am::rt::d3d12x;
  if (!rt::present::host_gpu()) return;
  auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(1 << 21, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  for (size_t k = 0; k < (1u << 21); ++k) mem[k] = static_cast<uint8_t>(k * 131u + 7u);
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  {  // Copies other tests left at this address (the title range's start is given out again) go first.
    binding::Bindings& b = binding::bindings();
    std::lock_guard g(b.lock);
    std::vector<std::pair<size_t, int>> left;
    for (auto [it, end] = b.by_address.equal_range(base); it != end; ++it) left.emplace_back(it->second, 0);
    std::sort(left.begin(), left.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    for (const auto& one : left) binding::drop_picked(&b, {one});
  }
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 1024;
  d.Height = 1024;
  d.DepthOrArraySize = 1;
  d.MipLevels = 9;
  d.Format = DXGI_FORMAT_BC1_UNORM;
  d.SampleDesc.Count = 1;
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.Format = d.Format;
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.Texture2D.MipLevels = UINT_MAX;
  uint32_t whole[8] = {}, clamped[8] = {}, later[8] = {}, srgb[8] = {};
  bind_texture_view(d, v, base, whole);
  v.Texture2D.ResourceMinLODClamp = 3.5f;
  bind_texture_view(d, v, base, clamped);
  v.Texture2D.ResourceMinLODClamp = 0.0f;
  v.Texture2D.MostDetailedMip = 2;
  v.Texture2D.MipLevels = 4;
  bind_texture_view(d, v, base, later);
  // The same bytes read as sRGB: a format the copy casts to (where the device casts formats).
  D3D12_RESOURCE_DESC ds = d;
  ds.Format = DXGI_FORMAT_BC1_UNORM_SRGB;
  v.Format = ds.Format;
  v.Texture2D.MostDetailedMip = 0;
  v.Texture2D.MipLevels = UINT_MAX;
  bind_texture_view(ds, v, base, srgb);
  uint32_t views[4][3] = {};
  CHECK(rt::d3d12x::bindings_image_views(whole, views[0], nullptr));
  CHECK(rt::d3d12x::bindings_image_views(clamped, views[1], nullptr));
  CHECK(rt::d3d12x::bindings_image_views(later, views[2], nullptr));
  const bool cast = rt::d3d12x::bindings_image_views(srgb, views[3], nullptr);
  CHECK(views[0][0] && views[1][0] && views[2][0]);
  CHECK(views[0][0] != views[1][0] && views[0][0] != views[2][0] && views[1][0] != views[2][0]);
  {
    binding::Bindings& b = binding::bindings();
    std::lock_guard g(b.lock);
    size_t at_base = 0, shared = 0;
    const binding::Texture* t = nullptr;
    for (auto [it, end] = b.by_address.equal_range(base); it != end; ++it) {
      ++at_base;
      t = &b.textures[it->second];
      shared += t->shared.size();
    }
    CHECK(at_base == 1u);
    CHECK(shared == 3u);  // clamped, later, and srgb (the copy is made castable to its family)
    if (t) {
      for (int k = 0; k < 3; ++k) CHECK(b.texture_of_view(views[k][0]) == t);
      CHECK(cast && views[3][0] && b.texture_of_view(views[3][0]) == t);
      // Dropped: its views and images go with it.
      const uint32_t k = b.by_view.at(views[0][0]);
      CHECK(binding::drop_picked(&b, {{k, 0}}) == 1u);
      for (int n = 0; n < 4; ++n) CHECK(b.texture_of_view(views[n][0]) == nullptr);
      CHECK(b.images.find(whole) == nullptr && b.images.find(clamped) == nullptr && b.images.find(later) == nullptr);
    }
  }
  VirtualFree(mem, 0, MEM_RELEASE);
}

// What shaders queue as misses (a T# or S# the table lacks) is read back and added even when the
// table changes at every upkeep, as it does while the game loads. (Read only when it had not
// changed, the misses were never read with one upkeep a submission: the UI's text went missing.)
TEST_CASE(d3d12x_misses_are_read_while_the_table_changes) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  std::string why;
  if (!gpu || !host::dxc_available(&why)) return;
  auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  // Each new 2D texture view changes the table.
  uint32_t next_texture = 0;
  const auto change_table = [&] {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 16;
    d.Height = 16;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = d.Format;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    uint32_t words[8] = {};
    bind_texture_view(d, v, reinterpret_cast<uint64_t>(mem) + 65536ull * next_texture++, words);
  };
  // Records the table's upkeep (and `then`) into a list of its own, runs it, and waits.
  const auto upkeep = [&](ID3D12PipelineState* pso, const std::function<void(ID3D12GraphicsCommandList*)>& then) {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso, IID_PPV_ARGS(&list));
    flush_bindings(list.Get());
    if (then) then(list.Get());
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    const uint64_t done = gpu->submit(1, lists);
    bindings_submitted(done, list.Get());
    gpu->wait(done);
  };
  const char* hlsl = R"(
RWByteAddressBuffer am_bindings : register(u0);
[numthreads(1, 1, 1)]
void main() {
  uint n;
  am_bindings.InterlockedAdd(24u, 1u, n);
  if (n >= am_bindings.Load(20u)) return;
  uint at = am_bindings.Load(16u) + n * 48u;
  am_bindings.Store4(at, uint4(2u, 0u, 0u, 0u));              // a sampler
  am_bindings.Store4(at + 16u, uint4(0x7A5u, 0u, 0u, 0u));    // its S#
  am_bindings.Store4(at + 32u, uint4(0u, 0u, 0u, 0u));
}
)";
  const host::CompileResult c = host::compile_hlsl(hlsl, "main", "cs_6_6");
  CHECK(c.ok);
  if (!c.ok) return;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = translated_root_signature();
  pd.CS = {c.dxil.data(), c.dxil.size()};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  CHECK(SUCCEEDED(gpu->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))));
  const size_t samplers = bindings_sampler_count();
  change_table();
  upkeep(pso.Get(), [&](ID3D12GraphicsCommandList* list) {  // the table, then a shader queues a miss
    list->SetComputeRootSignature(translated_root_signature());
    list->SetComputeRootUnorderedAccessView(1, bindings_table());
    list->Dispatch(1, 1, 1);
  });
  for (int k = 0; k < 3; ++k) {  // the table changes at every upkeep
    change_table();
    upkeep(nullptr, nullptr);
  }
  CHECK(bindings_sampler_count() == samplers + 1);
  VirtualFree(mem, 0, MEM_RELEASE);
}

// Not a test without AMERICAS_D3D12_GBV=all: what D3D12's GPU-based validation sees of a shader
// indexing the descriptor heap (SM 6.6) as translated programs do. On the development PC it
// reports an index past the heap's end (and skips the read: the device lives), and lets a 2D view
// read as a Texture2DArray pass. Its report is in the log.
TEST_CASE(d3d12x_gpu_validation_sees_a_view_of_another_kind) {
  using namespace am;
  if (rt::present::gbv_programs() != "all") return;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  std::string why;
  if (!gpu || !host::dxc_available(&why)) return;
  const char* hlsl = R"(
cbuffer am_args : register(b0) { uint4 am_user[5]; };
RWByteAddressBuffer am_out : register(u0);
[numthreads(1, 1, 1)]
void main() {
  Texture2DArray<float4> t = ResourceDescriptorHeap[am_user[0].x];
  am_out.Store(0, asuint(t.Load(int4(0, 0, 3, 0)).x));
  Texture2D<float4> past = ResourceDescriptorHeap[am_user[0].y];  // past the heap's end
  am_out.Store(4, asuint(past.Load(int3(0, 0, 0)).x));
}
)";
  const host::CompileResult c = host::compile_hlsl(hlsl, "main", "cs_6_6");
  CHECK(c.ok);
  if (!c.ok) return;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
  pd.pRootSignature = translated_root_signature();
  pd.CS = {c.dxil.data(), c.dxil.size()};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  CHECK(SUCCEEDED(gpu->device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))));
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC td{};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 16;
  td.Height = 16;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  Microsoft::WRL::ComPtr<ID3D12Resource> texture, out;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))));
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out))));
  D3D12_CPU_DESCRIPTOR_HANDLE at{};
  const uint32_t slot = allocate_view_slot(&at);
  CHECK(slot != 0);
  D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
  sv.Format = td.Format;
  sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sv.Texture2D.MipLevels = 1;
  gpu->device->CreateShaderResourceView(texture.Get(), &sv, at);
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&list));
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  list->SetComputeRootSignature(translated_root_signature());
  list->SetComputeRootUnorderedAccessView(1, out->GetGPUVirtualAddress());
  uint32_t user[kUserDataConstants] = {slot, 1u << 20};
  list->SetComputeRoot32BitConstants(0, kUserDataConstants, user, 0);
  list->Dispatch(1, 1, 1);
  list->Close();
  ID3D12CommandList* lists[] = {list.Get()};
  gpu->wait(gpu->submit(1, lists));
  gpu->wait(gpu->submit(0, nullptr));  // the debug layer reports what it found at a later queue call
  Sleep(500);
  gpu->wait(gpu->submit(0, nullptr));
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  std::printf("    GPU-based validation's report, if any, is in the log\n");
  release_view_slot(slot);
}

// A copy from a texture the GPU writes into title memory, as the console's GPU texture
// compression does it (128-bit texels, one a block, copied into the compressed texture's memory):
// a region of the texture's elements lands at the destination's rows, nothing around them.
TEST_CASE(d3d12x_texel_copy_from_a_gpu_texture_on_the_gpu) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  auto* mem = static_cast<uint32_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  CHECK(mem != nullptr);
  if (!mem) return;
  std::memset(mem, 0xEE, 65536);
  CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC td{};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 8;
  td.Height = 8;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;  // as host textures the GPU writes
  Microsoft::WRL::ComPtr<ID3D12Resource> texture, upload;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       IID_PPV_ARGS(&texture))));
  heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC bd{};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 256 * 8;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&upload))));
  uint32_t* up = nullptr;
  CHECK(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&up))));
  for (uint32_t y = 0; y < 8; ++y) {
    for (uint32_t x = 0; x < 8; ++x) {
      for (uint32_t k = 0; k < 4; ++k) up[y * 64 + x * 4 + k] = (y << 12) | (x << 8) | k;  // 256-byte rows
    }
  }
  upload->Unmap(0, nullptr);
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
  D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  src.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_UINT, 8, 8, 1, 256};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);  // the texture, as a dispatch would have written it
  flush_page_table(list.Get());
  flush_bindings(list.Get());
  ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
  list->SetDescriptorHeaps(2, heaps);
  const uint64_t base = reinterpret_cast<uint64_t>(mem);
  TexelCopy t;
  t.source = texture.Get();
  t.x = 2, t.y = 1, t.width = 3, t.rows = 2, t.depth = 1;
  t.element_bytes = 16;
  t.to = base + 1024 + 16;  // element (1, 0) of rows 512 bytes apart
  t.row_pitch = 512;
  t.slice_pitch = 4096;
  t.notify_at = base + 1024, t.notify_bytes = 4096;
  CHECK(record_texel_copy(list.Get(), bindings_table(), t));
  list->Close();
  run_flushed(gpu, list.Get());
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  int wrong = 0;
  for (uint32_t i = 0; i < 16384; ++i) {
    const uint64_t at = uint64_t{i} * 4;
    uint32_t want = 0xEEEEEEEEu;
    if (at >= 1024 && at < 1024 + 2 * 512) {
      const uint32_t row = static_cast<uint32_t>((at - 1024) / 512), col = static_cast<uint32_t>((at - 1024) % 512 / 16), k = (at % 16) / 4;
      if (col >= 1 && col <= 3) want = ((1 + row) << 12) | ((2 + col - 1) << 8) | k;
    }
    wrong += mem[i] != want;
  }
  CHECK(wrong == 0);
  VirtualFree(mem, 0, MEM_RELEASE);
}

// A console pipeline's depth-stencil state from its packet's registers, with values the game's
// pipelines carry: a reversed-Z test without writes, a depth-writing less-than, a stencil test
// (equal, both faces) that counts up where it passes, and depth and stencil off.
TEST_CASE(d3d12x_console_depth_stencil_from_registers) {
  using namespace am;
  D3D12_DEPTH_STENCIL_DESC d = console_depth_stencil(0x007007e2u, 0, 0x0100ff00u);
  CHECK(d.DepthEnable && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO && d.DepthFunc == D3D12_COMPARISON_FUNC_GREATER_EQUAL);
  CHECK(!d.StencilEnable);
  d = console_depth_stencil(0x00700796u, 0, 0x0100ff00u);
  CHECK(d.DepthEnable && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL && d.DepthFunc == D3D12_COMPARISON_FUNC_LESS);
  d = console_depth_stencil(0x002002f1u, 0x00080080u, 0x01ffff00u);
  CHECK(!d.DepthEnable && d.StencilEnable && d.StencilReadMask == 0xFF && d.StencilWriteMask == 0xFF);
  CHECK(d.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_EQUAL && d.BackFace.StencilFunc == D3D12_COMPARISON_FUNC_EQUAL);
  CHECK(d.FrontFace.StencilPassOp == D3D12_STENCIL_OP_INCR && d.BackFace.StencilPassOp == D3D12_STENCIL_OP_INCR);
  CHECK(d.FrontFace.StencilFailOp == D3D12_STENCIL_OP_KEEP && d.FrontFace.StencilDepthFailOp == D3D12_STENCIL_OP_KEEP);
  d = console_depth_stencil(0x007007f0u, 0, 0x0100ff00u);
  CHECK(!d.DepthEnable && !d.StencilEnable);
}

// DeserializeGraphicsPipelineStateX's description: the root signature, the register-state packet
// and the pipeline metadata (address, size each), then four words a stage in the order PS, VS,
// GS, ES, HS, LS (instructions, size, metadata, size). The pipeline takes its programs from the
// stage entries, in that order, whatever lies past the description.
TEST_CASE(d3d12x_deserialized_pipeline_takes_its_stages) {
  using namespace am;
  // A console program starts with two VOP3 v_nops with literals (the 24-byte marker).
  const auto program = [](uint32_t tag) {
    std::vector<uint32_t> w = {0xD5800000u, 0x11110000u | tag, 0x22220000u | tag, 0xD5800000u, 0x33330000u | tag, 0x44440000u | tag, 0xBF810000u, 0};
    return w;
  };
  std::vector<uint32_t> ps = program(1), vs = program(2);
  std::vector<uint8_t> packet(0x100, 0), metadata(0x40, 0);
  const uint32_t blend0 = 0x20010001u;
  std::memcpy(packet.data() + 0xD0, &blend0, 4);
  uint64_t desc[29 + 4] = {};
  desc[1] = reinterpret_cast<uint64_t>(packet.data());
  desc[2] = packet.size();
  desc[3] = reinterpret_cast<uint64_t>(metadata.data());
  desc[4] = metadata.size();
  desc[5] = reinterpret_cast<uint64_t>(ps.data());  // PS
  desc[6] = ps.size() * 4;
  desc[9] = reinterpret_cast<uint64_t>(vs.data());  // VS
  desc[10] = vs.size() * 4;
  // Past the description: words that look like another (address, size) pair.
  desc[29] = reinterpret_cast<uint64_t>(ps.data());
  desc[30] = ps.size() * 4;
  void* out = nullptr;
  CHECK(SUCCEEDED(rt::d3d12x::create_console_pipeline("DeserializeGraphicsPipelineStateX", false, desc, nullptr, &out)));
  const std::string text = rt::d3d12x::describe_pipeline(out);
  std::printf("    %s\n", text.c_str());
  // Two programs, the PS's then the VS's (their marker words 1 and 2).
  CHECK(text.find(" 1111000122220001 1111000222220002") != std::string::npos);
}

// A title's pipeline stream numbers its mesh program 24 (the console's: PC's 25) and its
// amplification program 23: a stream of a root signature, a mesh and a pixel program is a mesh
// pipeline of those two stages.
TEST_CASE(d3d12x_stream_takes_the_consoles_mesh_numbering) {
  using namespace am;
  const uint32_t code[4] = {1, 2, 3, 4};
  struct alignas(void*) Part {
    uint32_t type;
    D3D12_SHADER_BYTECODE value;
  };
  struct alignas(void*) Root {
    uint32_t type = 0;
    void* value = nullptr;
  };
  struct Stream {
    Root root;
    Part ms{24, {code, sizeof code}};
    Part ps{2, {code, sizeof code}};
  } s{};
  const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof s, &s};
  void* out = nullptr;
  CHECK(SUCCEEDED(rt::d3d12x::create_pipeline_from_stream(&desc, nullptr, &out)));
  const std::string text = rt::d3d12x::describe_pipeline(out);
  std::printf("    %s\n", text.c_str());
  CHECK(rt::d3d12x::pipeline_is_mesh(out));
  CHECK(text.find(" MS") != std::string::npos && text.find(" PS") != std::string::npos && text.find(" AS") == std::string::npos);
}

// Not a test: AM_PIPELINE_MS=<ms.dxil> [AM_PIPELINE_PS=<ps.dxil>] (programs a game run's log names
// for a mesh pipeline it could not make) makes the mesh pipeline as the runtime does, with one
// R8G8B8A8 target; with AMERICAS_D3D12_DEBUG=1 the debug layer says why D3D12 refuses it. Lifted
// programs (a <program>.rs beside each .dxil) take their own root signatures merged, as
// make_host_mesh_pipeline does (the title's slots left out: its root view types may differ).
TEST_CASE(d3d12x_mesh_pipeline_from_files) {
  using namespace am;
  char ms_path[1024] = {}, ps_path[1024] = {};
  if (!GetEnvironmentVariableA("AM_PIPELINE_MS", ms_path, sizeof ms_path)) return;
  GetEnvironmentVariableA("AM_PIPELINE_PS", ps_path, sizeof ps_path);  // none: a mesh program alone (a depth pass)
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  const auto read = [](const char* p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  const std::vector<uint8_t> ms = read(ms_path), ps = ps_path[0] ? read(ps_path) : std::vector<uint8_t>{};
  ID3D12RootSignature* root = translated_mesh_root_signature();
  {
    std::vector<rt::d3d12x::RootSignatureDesc> programs;
    for (const auto& [path, code] : {std::pair{std::string(ms_path), &ms}, std::pair{std::string(ps_path), &ps}}) {
      if (path.empty()) continue;
      const std::string rs_path = path.substr(0, path.size() - (path.ends_with(".dxil") ? 5 : 0)) + ".rs";
      const std::vector<uint8_t> blob = read(rs_path.c_str());
      rt::d3d12x::RootSignatureDesc d;
      if (blob.empty() || !rt::d3d12x::parse_root_signature(blob.data(), blob.size(), d)) break;
      rt::d3d12x::mark_ranges(d, *code, rs_path);
      programs.push_back(std::move(d));
    }
    if (programs.size() == (ps.empty() ? 1u : 2u)) {
      const rt::d3d12x::LiftedRoot* lifted = rt::d3d12x::lifted_root_signature_of(nullptr, programs);
      std::printf("    the programs' own root signatures merged: %s\n", lifted && lifted->root ? "made" : "refused");
      if (lifted && lifted->root) root = lifted->root;
    }
  }
  struct alignas(void*) Root { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* value; };
  struct alignas(void*) Ms { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS; D3D12_SHADER_BYTECODE value; };
  struct alignas(void*) Ps { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS; D3D12_SHADER_BYTECODE value; };
  struct alignas(void*) Raster { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER; D3D12_RASTERIZER_DESC value; };
  struct alignas(void*) Targets { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS; D3D12_RT_FORMAT_ARRAY value; };
  struct Stream {
    Root root;
    Ms ms;
    Ps ps;
    Raster raster;
    Targets targets;
  } s{};
  s.root.value = root;
  s.ms.value = {ms.data(), ms.size()};
  s.ps.value = ps.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{ps.data(), ps.size()};
  s.raster.value = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  s.targets.value.NumRenderTargets = 1;
  s.targets.value.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  Microsoft::WRL::ComPtr<ID3D12Device2> device;
  CHECK(SUCCEEDED(gpu->device.As(&device)));
  if (!device) return;
  const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof s, &s};
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  const HRESULT hr = device->CreatePipelineState(&desc, IID_PPV_ARGS(&pso));
  std::printf("    mesh pipeline from %s + %s: 0x%08lx\n", ms_path, ps_path, static_cast<unsigned long>(hr));
  CHECK(SUCCEEDED(hr));
}

// Blend states as the console takes them, made what D3D12 takes: dual-source factors (SRC1_*) on
// target 0 only, and with them one target. A pipeline with each is made.
TEST_CASE(d3d12x_blend_made_legal_for_dual_source) {
  D3D12_BLEND_DESC b{};
  b.IndependentBlendEnable = TRUE;
  for (D3D12_RENDER_TARGET_BLEND_DESC& t : b.RenderTarget) {
    t = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_ALPHA,
         D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  }
  const auto two = [](UINT& n, DXGI_FORMAT (&f)[8]) {
    n = 2;
    for (DXGI_FORMAT& x : f) x = DXGI_FORMAT_UNKNOWN;
    f[0] = f[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
  };
  UINT n_off, n_masked, n_both, n_other;
  DXGI_FORMAT f_off[8], f_masked[8], f_both[8], f_other[8];
  // Not blending, SRC1 left in its factors (as the game's): reset, nothing else changes.
  D3D12_BLEND_DESC off = b;
  two(n_off, f_off);
  legal_blend(off, n_off, f_off);
  CHECK(off.RenderTarget[1].DestBlend == D3D12_BLEND_ZERO && off.RenderTarget[1].RenderTargetWriteMask == D3D12_COLOR_WRITE_ENABLE_ALL && n_off == 2);
  // Dual source on target 0, target 1 bound but not written: target 1 leaves the pipeline.
  D3D12_BLEND_DESC masked = b;
  masked.RenderTarget[0].BlendEnable = TRUE;
  masked.RenderTarget[1].RenderTargetWriteMask = 0;
  two(n_masked, f_masked);
  legal_blend(masked, n_masked, f_masked);
  CHECK(masked.RenderTarget[0].DestBlend == D3D12_BLEND_SRC1_COLOR && n_masked == 1 && f_masked[1] == DXGI_FORMAT_UNKNOWN);
  // Dual source on target 0, target 1 written: both stay, target 0 blends with its source's factors.
  D3D12_BLEND_DESC both = b;
  both.RenderTarget[0].BlendEnable = TRUE;
  both.RenderTarget[1].BlendEnable = TRUE;
  two(n_both, f_both);
  legal_blend(both, n_both, f_both);
  CHECK(n_both == 2 && both.RenderTarget[0].DestBlend == D3D12_BLEND_SRC_COLOR && both.RenderTarget[1].DestBlend == D3D12_BLEND_SRC_COLOR);
  // SRC1 on target 1 alone: its own source's factor.
  D3D12_BLEND_DESC other = b;
  other.RenderTarget[1].BlendEnable = TRUE;
  two(n_other, f_other);
  legal_blend(other, n_other, f_other);
  CHECK(other.RenderTarget[1].BlendEnable && other.RenderTarget[1].DestBlend == D3D12_BLEND_SRC_COLOR &&
        other.RenderTarget[1].DestBlendAlpha == D3D12_BLEND_SRC_ALPHA && n_other == 2);
  // Dual source on target 0, one target, the same state for every target (not independent): the
  // others stop blending (D3D12 counts targets past the bound ones too).
  D3D12_BLEND_DESC single = b;
  single.IndependentBlendEnable = FALSE;
  single.RenderTarget[0].BlendEnable = TRUE;
  UINT n_single = 1;
  DXGI_FORMAT f_single[8] = {DXGI_FORMAT_R8G8B8A8_UNORM};
  legal_blend(single, n_single, f_single);
  CHECK(n_single == 1 && single.RenderTarget[0].BlendEnable && single.RenderTarget[0].DestBlend == D3D12_BLEND_SRC1_COLOR &&
        !single.RenderTarget[1].BlendEnable && !single.RenderTarget[7].BlendEnable);
  // The console's own depth format and its views become the host's.
  CHECK(host_format(118) == DXGI_FORMAT_D24_UNORM_S8_UINT && host_format(119) == DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
        host_format(120) == DXGI_FORMAT_X24_TYPELESS_G8_UINT && host_format(DXGI_FORMAT_R8G8B8A8_UNORM) == DXGI_FORMAT_R8G8B8A8_UNORM);
  CHECK(format_size(118).bytes == 2 && format_size(120).bytes == 1);
  // D3D12 takes the made states: pipelines with two targets from each.
  am::rt::present::HostGpu* gpu = am::rt::present::host_gpu();
  std::string why;
  if (!gpu || !am::host::dxc_available(&why) || !translated_graphics_root_signature()) return;
  const am::host::CompileResult vs = am::host::compile_hlsl("float4 main(float4 p : POSITION0) : SV_Position { return p; }", "main", "vs_6_6");
  const am::host::CompileResult ps = am::host::compile_hlsl(
      "struct O { float4 a : SV_Target0; float4 b : SV_Target1; };\nO main() { O o; o.a = 1; o.b = 0.5; return o; }", "main", "ps_6_6");
  CHECK(vs.ok && ps.ok);
  if (!vs.ok || !ps.ok) return;
  D3D12_INPUT_ELEMENT_DESC e{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
  const std::pair<const D3D12_BLEND_DESC*, UINT> made[] = {{&b, 2}, {&masked, 2}, {&both, 2}, {&other, 2}, {&single, 1}};
  for (const auto& [given, targets] : made) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.VS = {vs.dxil.data(), vs.dxil.size()};
    d.PS = {ps.dxil.data(), ps.dxil.size()};
    d.BlendState = *given;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.InputLayout = {&e, 1};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = targets;
    for (UINT k = 0; k < targets; ++k) d.RTVFormats[k] = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = make_host_graphics_pipeline(d, "a blend test");
    CHECK(pso != nullptr);
    if (pso) pso->Release();
  }
}

// A depth texture's shader views as the title gives them: its 8-bit views read its stencil (on
// plane 1), any other its depth in the one format the plane is read as; the console's 16-bit
// depth with stencil (118) is 24-bit here, and its views (119, 120, 16-bit) follow. A view the
// host would refuse (the stencil of depth without one) is none, and the device stays.
TEST_CASE(d3d12x_depth_texture_views_take_their_planes) {
  using namespace am;
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  uint32_t flags = 0;
  am::rt::present::HostGpu* gpu = am::rt::present::host_gpu();
  if (!gpu) return;
  ID3D12Device* device = gpu->device.Get();
  // Our own T# of the view (bind_texture_view's: the format's code, the default mapping's selects).
  uint32_t words[8] = {};
  const auto view = [&](uint32_t resource, uint32_t format) {
    v = {};
    v.Format = static_cast<DXGI_FORMAT>(format);
    words[1] = view_format_code(format) << 20;
    words[3] = tsharp_selects(format, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    return host_view_desc(device, static_cast<DXGI_FORMAT>(resource), words, v, 1, flags);
  };
  CHECK(view(118, DXGI_FORMAT_R8_UINT) && v.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT && v.Texture2D.PlaneSlice == 1 &&
        flags == shader::kImageUint);
  // The console's 8-bit stencil T# (channel X in .y) through the stencil view: its component 1.
  words[3] = 0 | 4u << 3 | 0 << 6 | 1u << 9;
  CHECK(host_view_desc(device, static_cast<DXGI_FORMAT>(118), words, v, 1, flags) && v.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT &&
        v.Shader4ComponentMapping == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(4, 1, 4, 5));
  CHECK(view(118, 120) && v.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT && v.Texture2D.PlaneSlice == 1);
  CHECK(view(118, 119) && v.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS && v.Texture2D.PlaneSlice == 0 && flags == shader::kImageFloat);
  CHECK(view(118, DXGI_FORMAT_R16_UNORM) && v.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
  CHECK(view(DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R8_UINT) && v.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT &&
        v.Texture2D.PlaneSlice == 1);
  CHECK(view(DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_UINT) && v.Format == DXGI_FORMAT_R32_FLOAT);
  CHECK(!view(DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R8_UINT));
  CHECK(view(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_UINT) && v.Format == DXGI_FORMAT_R32_UINT);  // not a depth texture
  // Made on a texture of the console's format, with its depth view: the device takes them.
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = 64;
  d.Height = 64;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = static_cast<DXGI_FORMAT>(am::rt::d3d12x::host_format(118));
  d.SampleDesc.Count = 1;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  Microsoft::WRL::ComPtr<ID3D12Resource> t;
  CHECK(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t))));
  if (!t) return;
  CHECK(host_dsv_format(t.Get(), DXGI_FORMAT_D16_UNORM) == DXGI_FORMAT_D24_UNORM_S8_UINT && host_dsv_format(t.Get(), 118) == DXGI_FORMAT_D24_UNORM_S8_UINT);
  CHECK(host_dsv(t.Get(), DXGI_FORMAT_D16_UNORM).ptr != 0);
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> h;
  CHECK(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h))));
  if (!h) return;
  const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE at = h->GetCPUDescriptorHandleForHeapStart();
  for (const uint32_t f : {static_cast<uint32_t>(DXGI_FORMAT_R8_UINT), 119u, 120u, static_cast<uint32_t>(DXGI_FORMAT_R16_UNORM)}) {
    CHECK(view(d.Format, f));
    device->CreateShaderResourceView(t.Get(), &v, at);
    at.ptr += step;
  }
  CHECK(device->GetDeviceRemovedReason() == S_OK);
}

TEST_CASE(d3d12x_graphics_pipeline_from_files) {
  using namespace am;
  char vs_path[1024] = {}, ps_path[1024] = {}, layout_text[512] = {};
  if (!GetEnvironmentVariableA("AM_PIPELINE_VS", vs_path, sizeof vs_path) || !GetEnvironmentVariableA("AM_PIPELINE_PS", ps_path, sizeof ps_path)) {
    return;
  }
  GetEnvironmentVariableA("AM_PIPELINE_LAYOUT", layout_text, sizeof layout_text);
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  const auto read = [](const char* p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  const std::vector<uint8_t> vs = read(vs_path), ps = read(ps_path);
  std::vector<std::string> names;
  for (std::string rest = layout_text; !rest.empty();) {
    const size_t comma = rest.find(',');
    names.push_back(rest.substr(0, comma));
    rest = comma == std::string::npos ? std::string() : rest.substr(comma + 1);
  }
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  for (size_t k = 0; k < names.size(); ++k) {
    elements.push_back({names[k].c_str(), 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(16 * k),
                        D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.pRootSignature = translated_graphics_root_signature();
  d.VS = {vs.data(), vs.size()};
  d.PS = {ps.data(), ps.size()};
  d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  d.SampleMask = UINT_MAX;
  d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  d.RasterizerState.DepthClipEnable = TRUE;
  d.InputLayout = {elements.data(), static_cast<UINT>(elements.size())};
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  d.NumRenderTargets = 1;
  d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  d.SampleDesc.Count = 1;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
  const HRESULT hr = gpu->device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
  std::printf("    pipeline from %s + %s: 0x%08lx\n", vs_path, ps_path, static_cast<unsigned long>(hr));
  CHECK(SUCCEEDED(hr));
}

// A lost device is replaced (reattach, host_gpu.h): the device is removed on purpose
// (ID3D12Device5::RemoveDevice, D3D12's way to test this), the back end forgets its host objects
// and makes them again on a new device, and the title's memory copies run on it as before (the
// memory copy test's work, again). Tests after this one run on the new device.
TEST_CASE(d3d12x_reattach_after_a_lost_device) {
  using namespace am;
  if (!rt::present::host_gpu()) return;
  const bool was_on = rt::present::gpu_reattach_on();
  rt::present::set_gpu_reattach(true);
  // Made on the first device (each is made again on the new one).
  CHECK(translated_root_signature() && translated_shader_heap() && sampler_heap() && bindings_table());
  std::string why;
  const bool dxc = host::dxc_available(&why);
  const host::CompileResult vs = dxc ? host::compile_hlsl("float4 main(float4 p : POSITION0) : SV_Position { return p; }", "main", "vs_6_6")
                                     : host::CompileResult{};
  const host::CompileResult ps = dxc ? host::compile_hlsl("float4 main() : SV_Target { return 1; }", "main", "ps_6_6") : host::CompileResult{};
  // Twice: the second loss is of a device made by a reattach (in run 1203-0203 the game's
  // pipelines made during the first reattach broke the second device).
  for (int round = 0; round < 2; ++round) {
    rt::present::HostGpu* gpu = rt::present::host_gpu();
    const uint32_t generation = rt::present::gpu_generation();
    Microsoft::WRL::ComPtr<ID3D12Device5> d5;
    CHECK(gpu && SUCCEEDED(gpu->device.As(&d5)));
    if (!d5) break;
    d5->RemoveDevice();
    CHECK(FAILED(gpu->device->GetDeviceRemovedReason()));
    gpu->submit(0, nullptr);  // a submission sees the loss and starts the reattach
    const auto start = std::chrono::steady_clock::now();
    while (rt::present::gpu_generation() == generation && std::chrono::steady_clock::now() - start < std::chrono::seconds(60)) Sleep(10);
    CHECK(rt::present::gpu_generation() == generation + 1);
    CHECK(!rt::present::gpu_lost());
    rt::present::HostGpu* fresh = rt::present::host_gpu();
    CHECK(fresh && fresh != gpu && fresh->device.Get() != gpu->device.Get());
    if (!fresh || fresh == gpu) break;
    CHECK(SUCCEEDED(fresh->device->GetDeviceRemovedReason()));
    // The back end's objects are on the new device.
    const auto on_fresh = [&](ID3D12DeviceChild* child) {
      Microsoft::WRL::ComPtr<ID3D12Device> owner;
      return child && SUCCEEDED(child->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == fresh->device.Get();
    };
    CHECK(on_fresh(translated_root_signature()));
    CHECK(on_fresh(translated_split_root_signature()));
    CHECK(on_fresh(translated_graphics_root_signature()));
    CHECK(on_fresh(translated_shader_heap()));
    CHECK(on_fresh(sampler_heap()));
    CHECK(bindings_table() != 0);
    // A graphics pipeline on the new device (the pipeline library opened again on it).
    if (vs.ok && ps.ok) {
      D3D12_INPUT_ELEMENT_DESC e{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
      D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
      d.VS = {vs.dxil.data(), vs.dxil.size()};
      d.PS = {ps.dxil.data(), ps.dxil.size()};
      d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      d.SampleMask = UINT_MAX;
      d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      d.InputLayout = {&e, 1};
      d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      d.NumRenderTargets = 1;
      d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.SampleDesc.Count = 1;
      ID3D12PipelineState* pso = make_host_graphics_pipeline(d, "a reattach test");
      CHECK(on_fresh(pso));
      if (pso) pso->Release();
    }
    // Title memory copies on the GPU, as d3d12x_memory_copies_run_on_the_gpu_in_order.
    auto* mem = static_cast<uint8_t*>(rt::mem::allocate_title_range(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    if (mem) {
      for (int i = 0; i < 65536; ++i) mem[i] = static_cast<uint8_t>(i * 5 + 3 + round);
      std::vector<uint8_t> before(mem, mem + 65536);
      CHECK(open_gpu_window(reinterpret_cast<uint64_t>(mem)));
      const uint64_t base = reinterpret_cast<uint64_t>(mem);
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
      fresh->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
      fresh->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
      flush_page_table(list.Get());
      flush_bindings(list.Get());
      ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
      list->SetDescriptorHeaps(2, heaps);
      CHECK(record_memory_copy(list.Get(), bindings_table(), base + 2001, base + 5, 41, false, 0));
      CHECK(record_memory_copy(list.Get(), bindings_table(), base + 9002, 0, 12, true, 0x11223344u));
      list->Close();
      run_flushed(fresh, list.Get());
      CHECK(SUCCEEDED(fresh->device->GetDeviceRemovedReason()));
      std::vector<uint8_t> want = before;
      std::memmove(want.data() + 2001, before.data() + 5, 41);
      const uint8_t pattern[4] = {0x44, 0x33, 0x22, 0x11};
      for (int i = 0; i < 12; ++i) want[9002 + i] = pattern[i & 3];
      int wrong = 0;
      for (int i = 0; i < 65536; ++i) wrong += mem[i] != want[i];
      CHECK(wrong == 0);
      VirtualFree(mem, 0, MEM_RELEASE);
    }
  }
  rt::present::set_gpu_reattach(was_on);
}

// What a texture's copy holds (docs/notes/video-memory.md): a 2D texture of three levels over
// reserved memory, only its smallest level committed. Held when made from level 1 (levels on
// demand: the larger ones are the title's to stream) and when whole; held no longer once that
// level goes too. (No page table in the tests: the commit answers.)
TEST_CASE(d3d12x_copy_held_by_its_levels) {
  constexpr uint64_t kLevel = 65536;
  auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 3 * kLevel, MEM_RESERVE, PAGE_READWRITE));
  CHECK(memory != nullptr);
  if (!memory) return;
  binding::Texture t;
  t.address = reinterpret_cast<uint64_t>(memory);
  t.size = 3 * kLevel;
  t.layout.mips = 3;
  t.layout.size = t.size;
  t.layout.subresources.resize(3);
  for (uint32_t m = 0; m < 3; ++m) {
    t.layout.subresources[m].offset = m * kLevel;
    t.layout.subresources[m].size = kLevel;
  }
  CHECK(!binding::copy_held(t));
  CHECK(VirtualAlloc(memory + 2 * kLevel, kLevel, MEM_COMMIT, PAGE_READWRITE) != nullptr);
  t.first_level = 1;
  CHECK(binding::copy_held(t));
  t.first_level = 0;
  CHECK(binding::copy_held(t));
  VirtualFree(memory + 2 * kLevel, kLevel, MEM_DECOMMIT);
  CHECK(!binding::copy_held(t));
  VirtualFree(memory, 0, MEM_RELEASE);
}

// The tile pool hands out tiles from several of its chunks, and a reserved texture mapped from them
// (map_more_levels: one UpdateTileMappings per heap) reads back what was copied into it: every tile
// mapped where the copy put it. The textures' limit is the least of the budget, the card's room and
// the commit room (docs/notes/memory-plan.md, "The plan (2026-12-11)").
TEST_CASE(d3d12x_pool_tiles_across_chunks) {
  using namespace am;
  rt::present::HostGpu* gpu = rt::present::host_gpu();
  if (!gpu) return;
  uint64_t size = 0, resident = 0;
  CHECK(rt::present::card_memory(size, resident));
  CHECK(size > 0 && resident > 0 && resident <= size);
  const binding::TextureRoom room = binding::texture_room();
  CHECK(room.limit > 0 && room.limit <= std::min({room.budget, room.card, room.commit}));
  CHECK(room.card <= room.used + size);
  // Fewer free tiles than the level's 16 (512x512 of 4 bytes: 4x4 tiles of 128x128), but some:
  // its mapping takes them and the rest from a chunk made for it.
  constexpr uint64_t kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
  const uint32_t free_tiles = static_cast<uint32_t>(binding::pool_free_bytes() / kTile);
  std::vector<binding::PoolRun> runs;
  Microsoft::WRL::ComPtr<IUnknown> filler;
  if (free_tiles >= 16) filler = binding::pool_take(gpu->device.Get(), free_tiles - 8, false, binding::PoolGrow::kYes, runs);
  if (free_tiles == 0) filler = binding::pool_take(gpu->device.Get(), 1020, false, binding::PoolGrow::kYes, runs);
  CHECK(free_tiles < 16 || filler);
  const uint32_t left = static_cast<uint32_t>(binding::pool_free_bytes() / kTile);
  CHECK(left > 0 && left < 16);
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = d.Height = 512;
  d.DepthOrArraySize = 1;
  d.MipLevels = 2;
  d.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  Microsoft::WRL::ComPtr<ID3D12Resource> texture;
  CHECK(SUCCEEDED(gpu->device->CreateReservedResource(&d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))));
  if (!texture) return;
  uint64_t bytes = 0;
  CHECK(binding::map_more_levels(gpu->device.Get(), texture.Get(), 0, 1, 0, bytes));
  CHECK(bytes == 16 * kTile);
  CHECK(binding::pool_free_bytes() / kTile != left);  // it took the free tiles there were
  // A value per texel through an upload buffer, copied back through a readback buffer.
  constexpr uint32_t kPitch = 512 * 4;
  D3D12_RESOURCE_DESC bd{};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = uint64_t{kPitch} * 512;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES up_heap{}, back_heap{};
  up_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  back_heap.Type = D3D12_HEAP_TYPE_READBACK;
  Microsoft::WRL::ComPtr<ID3D12Resource> upload, readback;
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&up_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&upload))));
  CHECK(SUCCEEDED(gpu->device->CreateCommittedResource(&back_heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&readback))));
  if (!upload || !readback) return;
  uint32_t* up = nullptr;
  CHECK(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&up))));
  for (uint32_t i = 0; i < 512 * 512; ++i) up[i] = i * 2654435761u;
  upload->Unmap(0, nullptr);
  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
  gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
  D3D12_TEXTURE_COPY_LOCATION tex{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  from.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UINT, 512, 512, 1, kPitch};
  list->CopyTextureRegion(&tex, 0, 0, 0, &from, nullptr);  // (COMMON promotes to COPY_DEST)
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {texture.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &barrier);
  D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  to.PlacedFootprint = from.PlacedFootprint;
  list->CopyTextureRegion(&to, 0, 0, 0, &tex, nullptr);
  list->Close();
  ID3D12CommandList* lists[] = {list.Get()};
  gpu->wait(gpu->submit(1, lists));
  CHECK(SUCCEEDED(gpu->device->GetDeviceRemovedReason()));
  uint32_t* back = nullptr;
  CHECK(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&back))));
  int wrong = 0;
  for (uint32_t i = 0; i < 512 * 512; ++i) wrong += back[i] != i * 2654435761u;
  readback->Unmap(0, nullptr);
  CHECK(wrong == 0);
}

// A shader container holding only a PSV0 part with `resources` (type, space, lo, hi, kind, flags).
static std::vector<uint8_t> psv0_container(const std::vector<std::array<uint32_t, 6>>& resources) {
  std::vector<uint32_t> psv;
  psv.push_back(24);                        // runtime info size
  psv.insert(psv.end(), 6, 0);              // runtime info
  psv.push_back(static_cast<uint32_t>(resources.size()));
  psv.push_back(24);                        // entry size
  for (const auto& r : resources) psv.insert(psv.end(), r.begin(), r.end());
  std::vector<uint8_t> blob(36, 0);
  std::memcpy(blob.data(), "DXBC", 4);
  const uint32_t part_size = static_cast<uint32_t>(psv.size() * 4), total = 36 + 8 + part_size;
  std::memcpy(blob.data() + 24, &total, 4);
  const uint32_t one = 1, offset = 36;
  std::memcpy(blob.data() + 28, &one, 4);
  std::memcpy(blob.data() + 32, &offset, 4);
  blob.insert(blob.end(), {'P', 'S', 'V', '0'});
  blob.insert(blob.end(), reinterpret_cast<const uint8_t*>(&part_size), reinterpret_cast<const uint8_t*>(&part_size) + 4);
  blob.insert(blob.end(), reinterpret_cast<const uint8_t*>(psv.data()), reinterpret_cast<const uint8_t*>(psv.data()) + part_size);
  return blob;
}

// A lifted program's structure registers, from its PSV0 (kind 16), get ranges of their own marked
// as structures; the rest of the table keeps its registers at their places. Its typed buffers
// (SRVTyped 3 / UAVTyped 6 of kind 10) are marked in their ranges, which stay whole.
TEST_CASE(d3d12x_mark_ranges_by_psv0) {
  const std::vector<uint8_t> blob = psv0_container({{4, 1, 5, 5, 16, 0},     // t5 space 1: a structure
                                                    {3, 1, 3, 3, 10, 0},     // t3 space 1: a typed buffer
                                                    {6, 1, 0, 0, 10, 0},     // u0 space 1: a typed RWBuffer
                                                    {3, 1, 9, 9, 2, 0}});    // t9 space 1: a texture (no range: no mark)
  RootSignatureDesc d;
  RootParameter p;
  p.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p.ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 3, 1, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});  // t3-t7 at 0
  p.ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 1, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});  // u0 at 5
  d.parameters.push_back(p);
  CHECK(mark_ranges(d, blob, "test"));
  const std::vector<RootRange>& r = d.parameters[0].ranges;
  CHECK(r.size() == 4);
  CHECK(r[0].base_register == 3 && r[0].count == 2 && r[0].table_offset == 0 && !r[0].structure);
  CHECK(r[0].typed == std::vector<uint32_t>{0});
  CHECK(range_make_type(r[0], 0) == kRangeTypedSrv && range_make_type(r[0], 1) == D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
  CHECK(r[1].base_register == 5 && r[1].count == 1 && r[1].table_offset == 2 && r[1].structure);
  CHECK(range_make_type(r[1], 0) == kRangeStructure);
  CHECK(r[2].base_register == 6 && r[2].count == 2 && r[2].table_offset == 3 && !r[2].structure && r[2].typed.empty());
  CHECK(r[3].type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && r[3].table_offset == 5);
  CHECK(range_make_type(r[3], 0) == kRangeTypedUav);
  CHECK(range_view_type(kRangeTypedUav) == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && range_view_type(kRangeTypedSrv) == D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
  CHECK(d.positions.empty());
}

// Two programs' typed marks on the same range merge into one range marked where either reads it
// typed; the host root signature of the marked merge is not the unmarked one's.
TEST_CASE(d3d12x_merge_typed_marks) {
  RootSignatureDesc a;
  RootParameter p;
  p.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p.ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0, 0});
  a.parameters.push_back(p);
  RootSignatureDesc b = a, plain = a;
  a.parameters[0].ranges[0].typed = {1};
  b.parameters[0].ranges[0].typed = {3};
  const LiftedRoot* both = lifted_root_signature_of(nullptr, {a, b});
  const LiftedRoot* none = lifted_root_signature_of(nullptr, {plain});
  CHECK(both && none && both != none);
  if (!both) return;
  CHECK(both->desc.parameters.size() == 1 && both->desc.parameters[0].ranges.size() == 1);
  CHECK((both->desc.parameters[0].ranges[0].typed == std::vector<uint32_t>{1, 3}));
}

// Hit-triangle positions: raw SRVs in space 2 no slot of the program's root signature holds are
// root SRVs of ours, t0 the arena, t(1 + n) the instance table of the n-th structure register;
// merged after every slot of the title's.
TEST_CASE(d3d12x_mark_ranges_positions) {
  const std::vector<uint8_t> blob = psv0_container({{4, 0, 356, 356, 16, 0},  // t356: the second structure
                                                    {4, 0, 355, 355, 16, 0},  // t355: the first
                                                    {4, 2, 0, 2, 11, 0},      // t0-t2 space 2: positions
                                                    {4, 2, 3, 3, 11, 0},      // t3 space 2: names no structure
                                                    {4, 2, 9, 9, 11, 0}});    // t9 space 2: the title's own root view
  RootSignatureDesc d;
  RootParameter table;
  table.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  table.ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 355, 0, 0, 0});
  d.parameters.push_back(table);
  RootParameter view;
  view.type = D3D12_ROOT_PARAMETER_TYPE_SRV;
  view.shader_register = 9;
  view.space = kPositionsSpace;
  d.parameters.push_back(view);
  CHECK(mark_ranges(d, blob, "test"));
  CHECK(d.positions.size() == 3);
  if (d.positions.size() != 3) return;
  CHECK(d.positions[0].shader_register == 0 && d.positions[0].positions == kPositionsArena);
  CHECK(d.positions[1].shader_register == 1 && d.positions[1].positions == kPositionsTable && d.positions[1].structure_register == 355);
  CHECK(d.positions[2].shader_register == 2 && d.positions[2].positions == kPositionsTable && d.positions[2].structure_register == 356);
  for (const RootParameter& q : d.positions) CHECK(q.type == D3D12_ROOT_PARAMETER_TYPE_SRV && q.space == kPositionsSpace);

  // Merged over a title root signature with a slot more than the program's: after all of them.
  RootSignatureDesc title = d;
  title.positions.clear();
  title.parameters[0].ranges[0].structure = false;
  title.parameters[0].ranges.resize(1);
  RootParameter constants;
  constants.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  constants.constants = 4;
  title.parameters.push_back(constants);
  const LiftedRoot* lifted = lifted_root_signature_of(&title, {d});
  CHECK(lifted != nullptr);
  if (!lifted) return;
  const std::vector<RootParameter>& m = lifted->desc.parameters;
  CHECK(m.size() == 6);
  if (m.size() != 6) return;
  CHECK(m[2].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !m[2].positions);
  CHECK(m[3].positions == kPositionsArena && m[4].structure_register == 355 && m[5].structure_register == 356);
  CHECK(lifted->root != nullptr);
}

// A T#'s texture over a GPU-written texture at the same address reads that texture when D3D12 can
// view it so: the same size and dimension, one sample, colour (a depth texture is read through its
// twin), and the same format or uncompressed texels of one width (a cast or a copy, D3D12's
// format casting rules); anything else stays a copy from title memory.
TEST_CASE(d3d12x_gpu_texture_serves_by_shape) {
  using am::rt::d3d12x::gpu_texture_serves;
  const auto tex = [](UINT64 w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_TEXTURE2D, UINT16 depth = 1) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = dim;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = depth;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    return d;
  };
  const D3D12_RESOURCE_DESC mask = tex(1280, 720, DXGI_FORMAT_R8_UNORM);
  CHECK(gpu_texture_serves(mask, tex(1280, 720, DXGI_FORMAT_R8_UNORM)));
  CHECK(gpu_texture_serves(mask, tex(1280, 720, DXGI_FORMAT_R8_UINT)));          // one byte a texel: a cast
  CHECK(!gpu_texture_serves(mask, tex(640, 360, DXGI_FORMAT_R8_UNORM)));         // another size
  CHECK(!gpu_texture_serves(mask, tex(1280, 720, DXGI_FORMAT_R32_FLOAT)));       // another texel width
  CHECK(!gpu_texture_serves(tex(1024, 1024, DXGI_FORMAT_BC7_UNORM), tex(1024, 1024, DXGI_FORMAT_R32G32B32A32_UINT)));  // blocks
  D3D12_RESOURCE_DESC depth = tex(1280, 720, DXGI_FORMAT_R32_TYPELESS);
  depth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  CHECK(!gpu_texture_serves(depth, tex(1280, 720, DXGI_FORMAT_R32_FLOAT)));      // depth: through its twin
  D3D12_RESOURCE_DESC msaa = mask;
  msaa.SampleDesc.Count = 4;
  CHECK(!gpu_texture_serves(msaa, mask));
  const D3D12_RESOURCE_DESC volume = tex(64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_DIMENSION_TEXTURE3D, 64);
  CHECK(gpu_texture_serves(volume, tex(64, 64, DXGI_FORMAT_R16G16B16A16_UINT, D3D12_RESOURCE_DIMENSION_TEXTURE3D, 64)));
  CHECK(!gpu_texture_serves(volume, tex(64, 64, DXGI_FORMAT_R16G16B16A16_UINT, D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32)));
  CHECK(!gpu_texture_serves(volume, tex(64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT)));  // another dimension
}

// am-probe --texel-uav: can the GPU write a texture's elements straight into the texture, block
// compressed ones included, through an unordered-access view in the unsigned format of the
// element's (or block's) size? The texture uploads' GPU path (src/runtime/d3d12x/
// texture_uploads.cpp, record_gpu_uploads) detiled the title's bytes into a staging buffer and
// copied that into the texture; it writes through such a view since this probe passed, and the
// staging buffer and the copy are gone (docs/notes/memory-plan.md section 6, cut 1). The
// format-list casting rules (DirectX-Specs, VulkanOn12 "Format List Casting") let a compressed
// resource list uncompressed formats of its unit size, a cast view of it with one level and one
// slice; they do not say whether such a resource may have ALLOW_UNORDERED_ACCESS, what the view's
// size is, or what the flag costs. This measures each, per format and shape: made placed and
// reserved, its size and tiles with the flag and without, the view's size, and every element the
// GPU wrote read back through a copy of the texture. With the debug layer present, its messages
// are counted.

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/text.h"

namespace am::probe {
namespace {

using Microsoft::WRL::ComPtr;

// Writes a pattern into every element of the view, and the view's size into D.
constexpr char kShader[] = R"(
cbuffer C : register(b0) { uint salt; uint mask; uint comps; uint slice3d; };
RWTexture2D<uint4> T : register(u0);
RWTexture3D<uint4> V : register(u2);
RWByteAddressBuffer D : register(u1);
uint pattern(uint x, uint y, uint z, uint c) {
  uint h = x * 0x9E3779B1u ^ y * 0x85EBCA77u ^ z * 0xC2B2AE3Du ^ c * 0x27D4EB2Fu ^ salt;
  h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
  return h & mask;
}
[numthreads(8, 8, 1)] void flat(uint3 id : SV_DispatchThreadID) {
  uint w, h;
  T.GetDimensions(w, h);
  if (all(id == 0)) D.Store3(0, uint3(w, h, 1));
  if (id.x >= w || id.y >= h) return;
  uint4 v;
  [unroll] for (uint c = 0; c < 4; ++c) v[c] = c < comps ? pattern(id.x, id.y, 0, c) : 0;
  T[id.xy] = v;
}
[numthreads(8, 8, 1)] void deep(uint3 id : SV_DispatchThreadID) {
  uint w, h, d;
  V.GetDimensions(w, h, d);
  if (all(id == 0)) D.Store3(0, uint3(w, h, d));
  if (id.x >= w || id.y >= h || id.z >= d) return;
  uint4 v;
  [unroll] for (uint c = 0; c < 4; ++c) v[c] = c < comps ? pattern(id.x, id.y, id.z, c) : 0;
  V[id] = v;
}
)";

uint32_t pattern(uint32_t x, uint32_t y, uint32_t z, uint32_t c, uint32_t salt, uint32_t mask) {
  uint32_t h = x * 0x9E3779B1u ^ y * 0x85EBCA77u ^ z * 0xC2B2AE3Du ^ c * 0x27D4EB2Fu ^ salt;
  h ^= h >> 15;
  h *= 0x2C1B3C6Du;
  h ^= h >> 12;
  return h & mask;
}

struct Gpu {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12Device10> d10;
  ComPtr<ID3D12Device12> d12;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  ComPtr<ID3D12InfoQueue> info;
  uint64_t value = 0;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  bool run() {  // closes, submits and waits for `list`, then opens it again
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), ++value);
    fence->SetEventOnCompletion(value, event);
    WaitForSingleObject(event, INFINITE);
    allocator->Reset();
    list->Reset(allocator.Get(), nullptr);
    return device->GetDeviceRemovedReason() == S_OK;
  }
  // The debug layer's messages since the last call: errors and warnings counted, the first shown.
  std::string messages() {
    if (!info) return "";
    const UINT64 n = info->GetNumStoredMessages();
    std::string out;
    int errors = 0, warnings = 0;
    for (UINT64 k = 0; k < n; ++k) {
      SIZE_T size = 0;
      info->GetMessage(k, nullptr, &size);
      std::vector<uint8_t> bytes(size);
      auto* m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
      if (FAILED(info->GetMessage(k, m, &size))) continue;
      if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
        if (!errors++) out += std::string(" [error: ") + m->pDescription + "]";
      } else if (m->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
        if (!warnings++) out += std::string(" [warning: ") + m->pDescription + "]";
      }
    }
    info->ClearStoredMessages();
    if (errors || warnings) out = " debug layer: " + std::to_string(errors) + " errors, " + std::to_string(warnings) + " warnings" + out;
    return out;
  }
};

ComPtr<ID3D12Resource> buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = type;
  const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
  ComPtr<ID3D12Resource> r;
  device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}

struct Case {
  const char* name;
  DXGI_FORMAT format, as, sibling;  // the texture's, the written view's, a shader view's of its family
  uint32_t unit, comps, bits;  // bytes an element (or block), the view's components and their bits
  uint32_t block;  // texels a block side
};

struct Shape {
  const char* name;
  D3D12_RESOURCE_DIMENSION dimension;
  uint32_t width, height, depth_or_array, mips;
  uint32_t mip, slice;  // the subresource written
};

D3D12_RESOURCE_DESC1 desc1(const Case& c, const Shape& s, bool uav, D3D12_TEXTURE_LAYOUT layout) {
  D3D12_RESOURCE_DESC1 d{};
  d.Dimension = s.dimension;
  d.Width = s.width;
  d.Height = s.height;
  d.DepthOrArraySize = static_cast<UINT16>(s.depth_or_array);
  d.MipLevels = static_cast<UINT16>(s.mips);
  d.Format = c.format;
  d.SampleDesc = {1, 0};
  d.Layout = layout;
  d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  return d;
}

D3D12_RESOURCE_DESC desc0(const D3D12_RESOURCE_DESC1& d) {
  return {d.Dimension, d.Alignment, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.Format, d.SampleDesc, d.Layout, d.Flags};
}

UINT tiles_of(ID3D12Device* device, ID3D12Resource* r) {
  UINT total = 0;
  device->GetResourceTiling(r, &total, nullptr, nullptr, nullptr, 0, nullptr);
  return total;
}

}  // namespace

int probe_texel_uav() {
  std::printf("Texture elements written by the GPU through a view of the element's size\n\n");
  ComPtr<ID3D12Debug> debug;
  const bool debugging = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
  if (debugging) debug->EnableDebugLayer();
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)))) {
    std::printf("  no adapter\n");
    return 1;
  }
  DXGI_ADAPTER_DESC1 ad{};
  adapter->GetDesc1(&ad);
  Gpu g;
  if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)))) {
    std::printf("  no Direct3D 12 device on %s\n", narrow(ad.Description).c_str());
    return 1;
  }
  g.device.As(&g.d10);
  g.device.As(&g.d12);
  if (debugging) g.device.As(&g.info);
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
  const bool relaxed = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof o12)) && o12.RelaxedFormatCastingSupported;
  std::printf("  adapter: %s\n  relaxed format casting %s; ID3D12Device10 %s, ID3D12Device12 %s; debug layer %s\n\n", narrow(ad.Description).c_str(),
              relaxed ? "yes" : "no", g.d10 ? "yes" : "no", g.d12 ? "yes" : "no", g.info ? "on" : "not installed");
  if (!relaxed || !g.d10) return 1;

  const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
      FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator))) ||
      FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator.Get(), nullptr, IID_PPV_ARGS(&g.list))) ||
      FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) {
    std::printf("  no queue, list or fence\n");
    return 1;
  }

  // The root signature: 4 constants, the texture's view (a table), the size buffer (a root UAV).
  D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 0, 1}};
  D3D12_ROOT_PARAMETER params[3] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants = {0, 0, 4};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable = {2, ranges};
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[2].Descriptor = {1, 0};
  const D3D12_ROOT_SIGNATURE_DESC rsd{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> rs_blob, error;
  ComPtr<ID3D12RootSignature> root;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &error)) ||
      FAILED(g.device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
    std::printf("  no root signature\n");
    return 1;
  }
  ComPtr<ID3D12PipelineState> pipelines[2];
  const char* entries[2] = {"flat", "deep"};
  for (int k = 0; k < 2; ++k) {
    ComPtr<ID3DBlob> cs;
    if (FAILED(D3DCompile(kShader, sizeof kShader - 1, "texel_uav", nullptr, nullptr, entries[k], "cs_5_1", 0, 0, &cs, &error))) {
      std::printf("  the shader did not compile: %s\n", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
      return 1;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipelines[k])))) {
      std::printf("  no pipeline\n");
      return 1;
    }
  }
  ComPtr<ID3D12DescriptorHeap> views;
  const D3D12_DESCRIPTOR_HEAP_DESC vd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  g.device->CreateDescriptorHeap(&vd, IID_PPV_ARGS(&views));
  const UINT view_step = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  ComPtr<ID3D12DescriptorHeap> cpu_views;
  const D3D12_DESCRIPTOR_HEAP_DESC cd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
  g.device->CreateDescriptorHeap(&cd, IID_PPV_ARGS(&cpu_views));
  ComPtr<ID3D12Resource> sizes = buffer(g.device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  constexpr uint64_t kReadback = 64ull << 20;
  ComPtr<ID3D12Resource> readback = buffer(g.device.Get(), D3D12_HEAP_TYPE_READBACK, kReadback, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  constexpr uint64_t kHeap = 64ull << 20;
  D3D12_HEAP_DESC hd{};
  hd.SizeInBytes = kHeap;
  hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
  ComPtr<ID3D12Heap> heap;
  if (!sizes || !readback || FAILED(g.device->CreateHeap(&hd, IID_PPV_ARGS(&heap)))) {
    std::printf("  no buffers or heap\n");
    return 1;
  }

  const Case cases[] = {
      {"BC1", DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_BC1_UNORM_SRGB, 8, 2, 32, 4},
      {"BC1 sRGB", DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_BC1_UNORM, 8, 2, 32, 4},
      {"BC2", DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_BC2_UNORM_SRGB, 16, 4, 32, 4},
      {"BC3", DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_BC3_UNORM_SRGB, 16, 4, 32, 4},
      {"BC4", DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_BC4_SNORM, 8, 2, 32, 4},
      {"BC5", DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_BC5_SNORM, 16, 4, 32, 4},
      {"BC6H", DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_BC6H_SF16, 16, 4, 32, 4},
      {"BC7 sRGB", DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_BC7_UNORM, 16, 4, 32, 4},
      {"RGBA8 sRGB", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 32, 1},
      {"BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4, 1, 32, 1},
      {"RGB9E5", DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, 1, 32, 1},
      {"RGBA16F", DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 2, 32, 1},
      {"RGBA32F", DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 4, 32, 1},
      {"R8", DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SNORM, 1, 1, 8, 1},
      {"RG8", DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R8G8_SNORM, 2, 1, 16, 1},
      {"R16F", DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_FLOAT, 2, 1, 16, 1},
  };
  const Shape shapes[] = {
      {"2D 1024x1024, 11 levels, level 0", D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 1024, 1, 11, 0, 0},
      {"2D 100x60, 7 levels, level 3", D3D12_RESOURCE_DIMENSION_TEXTURE2D, 100, 60, 1, 7, 3, 0},
      {"2D 256x256 x6, 9 levels, slice 4 level 1", D3D12_RESOURCE_DIMENSION_TEXTURE2D, 256, 256, 6, 9, 1, 4},
      {"3D 64x64x8, 7 levels, level 1", D3D12_RESOURCE_DIMENSION_TEXTURE3D, 64, 64, 8, 7, 1, 0},
  };

  int failures = 0;
  uint32_t salt = 1;
  for (const Case& c : cases) {
    for (const Shape& s : shapes) {
      ++salt;
      std::printf("  %-10s %-42s", c.name, s.name);
      g.messages();
      // Size and alignment: plain, and with the flag and the cast (GetResourceAllocationInfo3).
      const D3D12_RESOURCE_DESC1 plain = desc1(c, s, false, D3D12_TEXTURE_LAYOUT_UNKNOWN);
      const D3D12_RESOURCE_DESC1 uav = desc1(c, s, true, D3D12_TEXTURE_LAYOUT_UNKNOWN);
      const D3D12_RESOURCE_DESC p0 = desc0(plain);
      const D3D12_RESOURCE_ALLOCATION_INFO plain_info = g.device->GetResourceAllocationInfo(0, 1, &p0);
      D3D12_RESOURCE_ALLOCATION_INFO uav_info{};
      // The castable list: the written view's format, and the family's other one (a view's format
      // must be in an explicit list, the family's included: the debug layer refuses it otherwise).
      DXGI_FORMAT list[2] = {c.as, c.sibling};
      const UINT32 listed = c.sibling != c.format ? 2 : 1;
      const DXGI_FORMAT* const casts[] = {list};
      if (g.d12) uav_info = g.d12->GetResourceAllocationInfo3(0, 1, &uav, &listed, casts, nullptr);
      std::printf(" size %s -> %s;", format_bytes(plain_info.SizeInBytes).c_str(),
                  uav_info.SizeInBytes == UINT64_MAX ? "refused" : format_bytes(uav_info.SizeInBytes).c_str());
      // Reserved: made, and its tiles against the plain one's.
      const D3D12_RESOURCE_DESC rplain = desc0(desc1(c, s, false, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE));
      const D3D12_RESOURCE_DESC ruav = desc0(desc1(c, s, true, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE));
      ComPtr<ID3D12Resource> r0, r1;
      g.d10->CreateReservedResource2(&rplain, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&r0));
      const HRESULT rhr = g.d10->CreateReservedResource2(&ruav, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, listed, list, IID_PPV_ARGS(&r1));
      if (SUCCEEDED(rhr) && r0) {
        std::printf(" reserved %u -> %u tiles;", tiles_of(g.device.Get(), r0.Get()), tiles_of(g.device.Get(), r1.Get()));
      } else {
        std::printf(" reserved refused (0x%08lx);", static_cast<unsigned long>(rhr));
      }
      // Placed, written through the view, copied out and checked.
      ComPtr<ID3D12Resource> t;
      const HRESULT phr = uav_info.SizeInBytes <= kHeap
                              ? g.d10->CreatePlacedResource2(heap.Get(), 0, &uav, D3D12_BARRIER_LAYOUT_COMMON, nullptr, listed, list, IID_PPV_ARGS(&t))
                              : E_OUTOFMEMORY;
      if (FAILED(phr)) {
        std::printf(" placed refused (0x%08lx)%s\n", static_cast<unsigned long>(phr), g.messages().c_str());
        ++failures;
        continue;
      }
      const bool deep = s.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
      ud.Format = c.as;
      if (deep) {
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        ud.Texture3D = {s.mip, 0, UINT(-1)};
      } else if (s.depth_or_array > 1) {
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        ud.Texture2DArray = {s.mip, s.slice, 1, 0};
      } else {
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D = {s.mip, 0};
      }
      // The view the shader does not use is a null one of the other dimension.
      D3D12_CPU_DESCRIPTOR_HANDLE slot = views->GetCPUDescriptorHandleForHeapStart();
      D3D12_CPU_DESCRIPTOR_HANDLE other = {slot.ptr + view_step};
      if (deep) std::swap(slot, other);
      g.device->CreateUnorderedAccessView(t.Get(), nullptr, &ud, slot);
      D3D12_UNORDERED_ACCESS_VIEW_DESC nd{};
      nd.Format = c.as;
      nd.ViewDimension = deep ? D3D12_UAV_DIMENSION_TEXTURE2D : D3D12_UAV_DIMENSION_TEXTURE3D;
      if (!deep) nd.Texture3D = {0, 0, UINT(-1)};
      g.device->CreateUnorderedAccessView(nullptr, nullptr, &nd, other);
      // A shader view in its family's other format (as the title's sRGB/UNORM views are), made
      // into a descriptor heap the shader does not use.
      D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
      sv.Format = c.sibling;
      sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      if (deep) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D = {0, s.mips, 0.0f};
      } else if (s.depth_or_array > 1) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sv.Texture2DArray = {0, s.mips, 0, s.depth_or_array, 0, 0.0f};
      } else {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D = {0, s.mips, 0, 0.0f};
      }
      g.device->CreateShaderResourceView(t.Get(), &sv, cpu_views->GetCPUDescriptorHandleForHeapStart());
      const std::string made = g.messages();

      const UINT sub = s.mip + (deep ? 0 : s.slice) * s.mips;
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition = {t.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
      g.list->ResourceBarrier(1, &b);
      ID3D12DescriptorHeap* heaps[] = {views.Get()};
      g.list->SetDescriptorHeaps(1, heaps);
      g.list->SetComputeRootSignature(root.Get());
      const uint32_t mask = c.bits == 32 ? 0xFFFFFFFFu : (1u << c.bits) - 1;
      const uint32_t constants[4] = {salt, mask, c.comps, 0};
      g.list->SetComputeRoot32BitConstants(0, 4, constants, 0);
      g.list->SetComputeRootDescriptorTable(1, views->GetGPUDescriptorHandleForHeapStart());
      g.list->SetComputeRootUnorderedAccessView(2, sizes->GetGPUVirtualAddress());
      g.list->SetPipelineState(pipelines[deep ? 1 : 0].Get());
      const uint32_t w = std::max(1u, s.width >> s.mip), h = std::max(1u, s.height >> s.mip);
      const uint32_t d = deep ? std::max(1u, s.depth_or_array >> s.mip) : 1;
      g.list->Dispatch((w + 7) / 8, (h + 7) / 8, d);
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      D3D12_RESOURCE_BARRIER sb{};
      sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      sb.Transition = {sizes.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
      D3D12_RESOURCE_BARRIER both[2] = {b, sb};
      g.list->ResourceBarrier(2, both);
      // (The footprints from the plain description: with the flag the debug layer refuses a
      // compressed format, the castable list being unknown to GetCopyableFootprints.)
      const D3D12_RESOURCE_DESC td = p0;
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
      UINT rows = 0;
      UINT64 row_bytes = 0, total = 0;
      g.device->GetCopyableFootprints(&td, sub, 1, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &fp, &rows, &row_bytes, &total);
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.PlacedFootprint = fp;
      D3D12_TEXTURE_COPY_LOCATION src{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      src.SubresourceIndex = sub;
      g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      g.list->CopyBufferRegion(readback.Get(), 0, sizes.Get(), 0, 16);
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
      sb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      sb.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      D3D12_RESOURCE_BARRIER back[2] = {b, sb};
      g.list->ResourceBarrier(2, back);
      if (!g.run()) {
        std::printf(" the list was refused or the device lost (0x%08lx)%s\n", static_cast<unsigned long>(g.device->GetDeviceRemovedReason()),
                    (made + g.messages()).c_str());
        return 1;
      }
      const uint8_t* rb = nullptr;
      const D3D12_RANGE all{0, static_cast<SIZE_T>(fp.Offset + total)};
      readback->Map(0, &all, reinterpret_cast<void**>(const_cast<uint8_t**>(&rb)));
      uint32_t seen[3];
      std::memcpy(seen, rb, sizeof seen);
      // The elements: blocks for a compressed format (the footprint's rows are block rows).
      const uint32_t ew = (w + c.block - 1) / c.block, eh = (h + c.block - 1) / c.block;
      uint64_t wrong = 0, count = 0;
      for (uint32_t z = 0; z < d; ++z) {
        for (uint32_t y = 0; y < eh && y < rows; ++y) {
          const uint8_t* row = rb + fp.Offset + (uint64_t{z} * rows + y) * fp.Footprint.RowPitch;
          for (uint32_t x = 0; x < ew; ++x) {
            for (uint32_t k = 0; k < c.comps; ++k) {
              uint32_t got = 0;
              std::memcpy(&got, row + uint64_t{x} * c.unit + k * (c.bits / 8), c.bits / 8);
              wrong += got != pattern(x, y, z, k, salt, mask);
              ++count;
            }
          }
        }
      }
      readback->Unmap(0, nullptr);
      const bool sized = seen[0] == ew && seen[1] == eh && seen[2] == d;
      std::printf(" view %ux%ux%u (%s); written %s (%llu of %llu wrong)%s\n", seen[0], seen[1], seen[2], sized ? "elements" : "NOT the elements",
                  wrong ? "NO" : "yes", static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(count), (made + g.messages()).c_str());
      failures += wrong || !sized;
    }
  }
  std::printf("\n  %d failed\n", failures);
  return failures ? 1 : 0;
}

}  // namespace am::probe

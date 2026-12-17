#include "runtime/present/presenter.h"
#include "runtime/present/removal_watch.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "host/dxc_compile.h"
#include "runtime/bench.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::present {

using Microsoft::WRL::ComPtr;

namespace {

// AMERICAS_LOSE_GPU_EVERY=N (a test of reattach, host_gpu.h): the device is removed after every
// Nth frame shown (ID3D12Device5::RemoveDevice), as a GPU timeout would; the next submission or
// present sees the loss.
void lose_device_for_test(uint64_t frame, ID3D12Device* device) {
  static const uint64_t every = [] {
    char text[24] = {};
    return GetEnvironmentVariableA("AMERICAS_LOSE_GPU_EVERY", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 0ull;
  }();
  if (!every || frame % every || !device) return;
  ComPtr<ID3D12Device5> d5;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d5)))) return;
  logf("gpu: AMERICAS_LOSE_GPU_EVERY: the device is removed after frame %llu (a test of reattach)", static_cast<unsigned long long>(frame));
  d5->RemoveDevice();
}

}  // namespace

DXGI_FORMAT swap_chain_format(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

uint32_t swap_chain_pixel_bytes(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
    default: return 0;
  }
}

namespace {

constexpr UINT kBuffers = 2;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// The title's memory may be bad: a fault fails the frame, not the process.
bool copy_rows(uint8_t* to, uint64_t to_pitch, const uint8_t* from, uint64_t from_pitch, uint64_t row_bytes,
               uint32_t rows) {
  __try {
    if (to_pitch == from_pitch && row_bytes == to_pitch) {
      std::memcpy(to, from, to_pitch * rows);
    } else {
      for (uint32_t y = 0; y < rows; ++y) std::memcpy(to + y * to_pitch, from + y * from_pitch, row_bytes);
    }
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = from;
  b.Transition.StateAfter = to;
  return b;
}

ComPtr<ID3D12Resource> make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap_type, uint64_t size,
                                   D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = heap_type;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = size;
  d.Height = 1;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> r;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) {
    return nullptr;
  }
  return r;
}

// The planes put together (Presenter's several images): a quad per plane over its destination,
// sampling its source rectangle; premultiplied alpha blending is the pipeline's.
constexpr char kCompositeHlsl[] = R"(
struct Plane { float4 source; float4 dest; };  // source: texture coordinates; dest: parts of the display
ConstantBuffer<Plane> plane : register(b0);
Texture2D<float4> image : register(t0);
SamplerState filter : register(s0);
struct Corner { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Corner vs(uint id : SV_VertexID) {
  const float2 at = float2(id & 1, id >> 1);
  const float2 p = lerp(plane.dest.xy, plane.dest.zw, at);
  Corner c;
  c.position = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);
  c.uv = lerp(plane.source.xy, plane.source.zw, at);
  return c;
}
float4 ps(Corner c) : SV_Target { return image.Sample(filter, c.uv); }
)";

// A view format for a plane's texture: its own, or the UNORM member of a typeless family.
DXGI_FORMAT view_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
  }
}

bool whole_display(const Image& i) { return i.dest[0] <= 0.0f && i.dest[1] <= 0.0f && i.dest[2] >= 1.0f && i.dest[3] >= 1.0f; }

}  // namespace

struct Presenter::State {
  HWND window = nullptr;
  std::mutex lock;
  HostGpu* gpu = nullptr;
  bool failed = false;
  uint64_t frame = 0;

  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<IDXGISwapChain3> swap;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  uint32_t width = 0, height = 0;
  uint32_t color_space = ~0u;

  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> upload;
    uint8_t* mapped = nullptr;
    uint64_t upload_size = 0;
    uint64_t fence_value = 0;
  } slots[kBuffers];

  ComPtr<ID3D12Resource> readback;
  uint64_t readback_size = 0;
  uint32_t made_for = 0;  // the device generation its objects are on

  // Planes put together: the pipeline (for the swap chain's format), the back buffers' render
  // target views, each slot's planes' views, and the textures of planes from the title's memory.
  host::CompileResult vs, ps;  // compiled once, kept over reattaches
  bool compiled = false;
  ComPtr<ID3D12RootSignature> root;
  ComPtr<ID3D12PipelineState> pso;
  DXGI_FORMAT pso_format = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D12DescriptorHeap> rtv_heap, srv_heap;
  uint32_t srv_slots = 0;  // views per frame slot
  struct Staged {
    ComPtr<ID3D12Resource> texture;  // COPY_DEST between frames
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
  };
  std::vector<Staged> staged[kBuffers];

  bool start() {
    gpu = host_gpu();
    if (!gpu) return fail("no D3D12 device");
    made_for = gpu_generation();
    for (Slot& s : slots) {
      if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)))) {
        return fail("no command allocator");
      }
    }
    if (FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&list)))) {
      return fail("no command list");
    }
    list->Close();
    gpu->factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    return true;
  }

  // A reattach: everything here was made on the lost device (the swap chain on its queue). Let
  // go (the swap chain first: a window takes one at a time) and made again by start() and
  // ensure_swap_chain on the new one.
  void forget() {
    swap.Reset();
    list.Reset();
    for (Slot& s : slots) s = Slot{};
    readback.Reset();
    readback_size = 0;
    root.Reset();
    pso.Reset();
    pso_format = DXGI_FORMAT_UNKNOWN;
    rtv_heap.Reset();
    srv_heap.Reset();
    srv_slots = 0;
    for (auto& v : staged) v.clear();
    format = DXGI_FORMAT_UNKNOWN;
    width = height = 0;
    color_space = ~0u;
    gpu = nullptr;
    logf("present: on the new device from frame %llu", static_cast<unsigned long long>(frame));
  }

  bool fail(const char* why) {
    failed = true;
    logf("present: %s; frames are counted but not shown", why);
    return false;
  }

  bool ensure_swap_chain(DXGI_FORMAT f, uint32_t w, uint32_t h) {
    if (swap && f == format && w == width && h == height) return true;
    gpu->wait_idle();
    swap.Reset();
    rtv_heap.Reset();
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = w;
    d.Height = h;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = kBuffers;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> s1;
    const HRESULT hr = gpu->factory->CreateSwapChainForHwnd(gpu->queue.Get(), window, &d, nullptr, nullptr, &s1);
    if (FAILED(hr) || FAILED(s1.As(&swap))) {
      logf("present: no swap chain for %ux%u, format %u (0x%08lx)", w, h, f, static_cast<unsigned long>(hr));
      return false;
    }
    format = f;
    width = w;
    height = h;
    color_space = ~0u;
    logf("present: swap chain %ux%u, format %u", w, h, f);
    return true;
  }

  bool ensure_upload(Slot& s, uint64_t size) {
    if (s.upload && s.upload_size >= size) return true;
    s.upload = make_buffer(gpu->device.Get(), D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
    s.mapped = nullptr;
    s.upload_size = 0;
    void* p = nullptr;
    if (!s.upload || FAILED(s.upload->Map(0, nullptr, &p))) return false;
    s.mapped = static_cast<uint8_t*>(p);
    s.upload_size = size;
    return true;
  }

  // The compositing pipeline for the swap chain's format, its views for `planes` planes a slot.
  bool ensure_composite(uint32_t planes) {
    if (!compiled) {
      compiled = true;
      vs = host::compile_hlsl(kCompositeHlsl, "vs", "vs_6_0");
      ps = host::compile_hlsl(kCompositeHlsl, "ps", "ps_6_0");
      if (!vs.ok || !ps.ok) logf("present: the planes' shaders did not compile (%s%s); only the first plane is shown", vs.messages.c_str(), ps.messages.c_str());
    }
    if (!vs.ok || !ps.ok) return false;
    ID3D12Device* device = gpu->device.Get();
    if (!root) {
      D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
      D3D12_ROOT_PARAMETER params[2] = {};
      params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      params[0].Constants = {0, 0, 8};
      params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[1].DescriptorTable = {1, &range};
      D3D12_STATIC_SAMPLER_DESC sampler{};
      sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      sampler.MaxLOD = D3D12_FLOAT32_MAX;
      D3D12_ROOT_SIGNATURE_DESC rd{2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
      ComPtr<ID3DBlob> blob, error;
      if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
          FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
        logf("present: no root signature for the planes");
        return false;
      }
    }
    if (!pso || pso_format != format) {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
      d.pRootSignature = root.Get();
      d.VS = {vs.dxil.data(), vs.dxil.size()};
      d.PS = {ps.dxil.data(), ps.dxil.size()};
      D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
      b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
      b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      b.LogicOp = D3D12_LOGIC_OP_NOOP;
      b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      d.SampleMask = UINT_MAX;
      d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      d.RasterizerState.DepthClipEnable = TRUE;
      d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      d.NumRenderTargets = 1;
      d.RTVFormats[0] = format;
      d.SampleDesc.Count = 1;
      pso.Reset();
      if (FAILED(device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
        logf("present: no pipeline for the planes (format %u)", format);
        return false;
      }
      pso_format = format;
    }
    if (!rtv_heap) {
      D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBuffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)))) return false;
      const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      for (UINT k = 0; k < kBuffers; ++k) {
        ComPtr<ID3D12Resource> buffer;
        swap->GetBuffer(k, IID_PPV_ARGS(&buffer));
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += uint64_t{k} * step;
        device->CreateRenderTargetView(buffer.Get(), nullptr, h);
      }
    }
    if (!srv_heap || srv_slots < planes) {
      gpu->wait_idle();  // the slots' views may still be read
      D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kBuffers * planes, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
      srv_heap.Reset();
      if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_heap)))) return false;
      srv_slots = planes;
    }
    return true;
  }

  // A texture for a plane that is only in the title's memory (slot `k`, plane `i`).
  ID3D12Resource* staged_texture(UINT k, uint32_t i, DXGI_FORMAT f, uint32_t w, uint32_t h) {
    if (staged[k].size() <= i) staged[k].resize(i + 1);
    Staged& t = staged[k][i];
    if (t.texture && t.format == f && t.width == w && t.height == h) return t.texture.Get();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    t = Staged{};
    if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&t.texture)))) {
      return nullptr;
    }
    t.format = f;
    t.width = w;
    t.height = h;
    return t.texture.Get();
  }

  void set_color_space(uint32_t space) {
    if (space == color_space) return;
    color_space = space;
    UINT support = 0;
    const auto cs = static_cast<DXGI_COLOR_SPACE_TYPE>(space);
    if (SUCCEEDED(swap->CheckColorSpaceSupport(cs, &support)) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
      swap->SetColorSpace1(cs);
      logf("present: color space %u", space);
    } else {
      logf("present: color space %u not supported by this display; shown as is", space);
    }
  }
};

Presenter::Presenter(HWND window) : s_(new State) { s_->window = window; }

void Presenter::shown_size(uint32_t* width, uint32_t* height) const {
  if (width) *width = s_->width;
  if (height) *height = s_->height;
}

Presenter::~Presenter() {
  {
    std::lock_guard g(s_->lock);
    if (s_->gpu) s_->gpu->wait_idle();
  }
  delete s_;
}

bool Presenter::usable() const { return !s_->failed && host_gpu() != nullptr; }

bool Presenter::present(const Image& image, std::vector<uint8_t>* capture) {
  State& s = *s_;
  std::lock_guard g(s.lock);
  if (s.failed || !s.window) return false;
  GpuUse use;  // a reattach waits for the present under way; none starts while the device is lost
  if (!use.ok()) return false;
  if (s.gpu && s.made_for != gpu_generation()) s.forget();
  if (!s.gpu && !s.start()) return false;
  const DXGI_FORMAT f = swap_chain_format(image.format);
  const uint32_t pixel = swap_chain_pixel_bytes(f);
  if (!pixel || (!image.gpu && !image.memory) || !image.width || !image.height) return false;
  if (!s.ensure_swap_chain(f, image.width, image.height)) return false;

  const uint64_t row_bytes = uint64_t{image.width} * pixel;
  const uint64_t pitch = align_up(row_bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
  State::Slot& slot = s.slots[s.frame % kBuffers];
  s.gpu->wait(slot.fence_value);

  slot.allocator->Reset();
  s.list->Reset(slot.allocator.Get(), nullptr);
  ComPtr<ID3D12Resource> target;
  s.swap->GetBuffer(s.swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&target));
  D3D12_RESOURCE_BARRIER b[2] = {transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
  UINT barriers = 1;
  if (image.gpu) b[barriers++] = transition(image.gpu, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  s.list->ResourceBarrier(barriers, b);
  D3D12_TEXTURE_COPY_LOCATION dst{};
  dst.pResource = target.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  D3D12_TEXTURE_COPY_LOCATION footprint{};
  footprint.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  footprint.PlacedFootprint.Footprint = {f, image.width, image.height, 1, static_cast<UINT>(pitch)};
  if (image.gpu) {
    // GPU to GPU: the region of the title's render target.
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = image.gpu;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{image.left, image.top, 0, image.left + image.width, image.top + image.height, 1};
    s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
  } else {
    if (!s.ensure_upload(slot, pitch * image.height) ||
        !copy_rows(slot.mapped, pitch, image.memory, image.row_pitch, std::min<uint64_t>(row_bytes, image.row_pitch),
                   image.height)) {
      s.list->Close();
      return false;
    }
    footprint.pResource = slot.upload.Get();
    s.list->CopyTextureRegion(&dst, 0, 0, 0, &footprint, nullptr);
  }
  barriers = 0;
  if (capture) {
    if (!s.readback || s.readback_size < pitch * image.height) {
      s.readback = make_buffer(s.gpu->device.Get(), D3D12_HEAP_TYPE_READBACK, pitch * image.height,
                               D3D12_RESOURCE_STATE_COPY_DEST);
      s.readback_size = s.readback ? pitch * image.height : 0;
    }
    const D3D12_RESOURCE_BARRIER to_source = transition(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.list->ResourceBarrier(1, &to_source);
    if (s.readback) {
      D3D12_TEXTURE_COPY_LOCATION back = footprint;
      back.pResource = s.readback.Get();
      s.list->CopyTextureRegion(&back, 0, 0, 0, &dst, nullptr);
    }
    b[barriers++] = transition(target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
  } else {
    b[barriers++] = transition(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
  }
  if (image.gpu) b[barriers++] = transition(image.gpu, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  s.list->ResourceBarrier(barriers, b);
  if (FAILED(s.list->Close())) return false;
  HRESULT hr;
  {
    std::lock_guard q(s.gpu->submit_lock);
    ID3D12CommandList* lists[] = {s.list.Get()};
    s.gpu->queue->ExecuteCommandLists(1, lists);
    check_removed(s.gpu->device.Get(), "the presenter's ExecuteCommandLists", [&] { return describe_lists(1, lists); });
    s.set_color_space(image.color_space);
    hr = s.swap->Present(1, 0);
    check_removed(s.gpu->device.Get(), "Present", [&] {
      char t[24];
      std::snprintf(t, sizeof t, "returned 0x%08lx", static_cast<unsigned long>(hr));
      return std::string(t);
    });
  }
  slot.fence_value = s.gpu->signal();
  ++s.frame;
  bench::frame_presented();
  lose_device_for_test(s.frame, s.gpu->device.Get());
  if (FAILED(hr)) {
    logf("present: Present failed (0x%08lx)", static_cast<unsigned long>(hr));
    if (HostGpu* gpu = host_gpu(); gpu && FAILED(gpu->device->GetDeviceRemovedReason())) report_device_removed(gpu->device.Get());
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      if (gpu_reattach_on()) logf("present: the device was lost; frames are shown again once the new device is made");
      else s.fail("the device was lost");
    }
    return false;
  }
  if (capture && s.readback) {
    s.gpu->wait(slot.fence_value);
    void* p = nullptr;
    if (FAILED(s.readback->Map(0, nullptr, &p))) return false;
    capture->resize(row_bytes * image.height);
    for (uint32_t y = 0; y < image.height; ++y) {
      std::memcpy(capture->data() + y * row_bytes, static_cast<const uint8_t*>(p) + y * pitch, row_bytes);
    }
    D3D12_RANGE none{0, 0};
    s.readback->Unmap(0, &none);
  }
  return true;
}

bool Presenter::present(const Image* images, uint32_t count, std::vector<uint8_t>* capture) {
  if (!images || !count) return false;
  if (count == 1 && whole_display(images[0])) return present(images[0], capture);
  bool composite = false;
  {
    State& s = *s_;
    std::lock_guard g(s.lock);
    if (s.failed || !s.window) return false;
    GpuUse use;
    if (!use.ok()) return false;
    if (s.gpu && s.made_for != gpu_generation()) s.forget();
    if (!s.gpu && !s.start()) return false;
    // The display: the size at which the largest plane is shown 1:1, in the first plane's format.
    uint32_t out_width = 0, out_height = 0;
    DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
    for (uint32_t i = 0; i < count; ++i) {
      const Image& m = images[i];
      const float w = m.dest[2] - m.dest[0], h = m.dest[3] - m.dest[1];
      if (!m.width || !m.height || w <= 0.0f || h <= 0.0f || (!m.gpu && !m.memory)) continue;
      out_width = std::max(out_width, static_cast<uint32_t>(std::lround(m.width / w)));
      out_height = std::max(out_height, static_cast<uint32_t>(std::lround(m.height / h)));
      if (f == DXGI_FORMAT_UNKNOWN) f = swap_chain_format(m.format);
    }
    if (!out_width || !out_height || f == DXGI_FORMAT_UNKNOWN) return false;
    if (!s.ensure_swap_chain(f, out_width, out_height)) return false;
    composite = s.ensure_composite(count);
    if (composite) {
      ID3D12Device* device = s.gpu->device.Get();
      const UINT k = static_cast<UINT>(s.frame % kBuffers);
      State::Slot& slot = s.slots[k];
      s.gpu->wait(slot.fence_value);
      // Planes from the title's memory go through the slot's upload buffer.
      uint64_t upload = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const Image& m = images[i];
        const uint32_t pixel = swap_chain_pixel_bytes(swap_chain_format(m.format));
        if (!m.gpu && m.memory && pixel) {
          upload = align_up(upload, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) +
                   align_up(uint64_t{m.width} * pixel, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) * m.height;
        }
      }
      if (upload && !s.ensure_upload(slot, upload)) return false;
      slot.allocator->Reset();
      s.list->Reset(slot.allocator.Get(), nullptr);
      ComPtr<ID3D12Resource> target;
      const UINT back = s.swap->GetCurrentBackBufferIndex();
      s.swap->GetBuffer(back, IID_PPV_ARGS(&target));
      struct Use {
        ID3D12Resource* texture = nullptr;
        D3D12_RESOURCE_STATES between = D3D12_RESOURCE_STATE_COMMON;
        float source[4] = {};
        const Image* image = nullptr;
      };
      std::vector<Use> uses;
      std::vector<D3D12_RESOURCE_BARRIER> b = {transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
      const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      uint64_t at = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const Image& m = images[i];
        if (!m.width || !m.height || m.dest[2] <= m.dest[0] || m.dest[3] <= m.dest[1]) continue;
        Use u;
        u.image = &m;
        DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;
        if (m.gpu) {
          const D3D12_RESOURCE_DESC d = m.gpu->GetDesc();
          view = view_format(d.Format);
          u.texture = m.gpu;
          u.source[0] = static_cast<float>(m.left) / static_cast<float>(d.Width);
          u.source[1] = static_cast<float>(m.top) / static_cast<float>(d.Height);
          u.source[2] = static_cast<float>(m.left + m.width) / static_cast<float>(d.Width);
          u.source[3] = static_cast<float>(m.top + m.height) / static_cast<float>(d.Height);
        } else if (m.memory) {
          view = swap_chain_format(m.format);
          const uint32_t pixel = swap_chain_pixel_bytes(view);
          ID3D12Resource* t = pixel ? s.staged_texture(k, i, view, m.width, m.height) : nullptr;
          if (!t) continue;
          const uint64_t row = uint64_t{m.width} * pixel, pitch = align_up(row, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
          at = align_up(at, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
          if (!copy_rows(slot.mapped + at, pitch, m.memory, m.row_pitch, std::min<uint64_t>(row, m.row_pitch), m.height)) continue;
          D3D12_TEXTURE_COPY_LOCATION from{}, to{};
          from.pResource = slot.upload.Get();
          from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
          from.PlacedFootprint = {at, {view, m.width, m.height, 1, static_cast<UINT>(pitch)}};
          to.pResource = t;
          to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
          s.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          at += pitch * m.height;
          u.texture = t;
          u.between = D3D12_RESOURCE_STATE_COPY_DEST;
          u.source[2] = u.source[3] = 1.0f;
        }
        if (!u.texture || view == DXGI_FORMAT_UNKNOWN) continue;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = view;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = s.srv_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (uint64_t{k} * s.srv_slots + uses.size()) * srv_step;
        device->CreateShaderResourceView(u.texture, &v, h);
        b.push_back(transition(u.texture, u.between, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
        uses.push_back(u);
      }
      s.list->ResourceBarrier(static_cast<UINT>(b.size()), b.data());
      D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
      rtv.ptr += uint64_t{back} * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      const float black[4] = {0, 0, 0, 0};
      s.list->ClearRenderTargetView(rtv, black, 0, nullptr);
      s.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      ID3D12DescriptorHeap* heaps[] = {s.srv_heap.Get()};
      s.list->SetDescriptorHeaps(1, heaps);
      s.list->SetGraphicsRootSignature(s.root.Get());
      s.list->SetPipelineState(s.pso.Get());
      const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(s.width), static_cast<float>(s.height), 0, 1};
      const D3D12_RECT scissor{0, 0, static_cast<LONG>(s.width), static_cast<LONG>(s.height)};
      s.list->RSSetViewports(1, &viewport);
      s.list->RSSetScissorRects(1, &scissor);
      s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      for (size_t i = 0; i < uses.size(); ++i) {
        float constants[8];
        std::memcpy(constants, uses[i].source, sizeof uses[i].source);
        std::memcpy(constants + 4, uses[i].image->dest, sizeof uses[i].image->dest);
        s.list->SetGraphicsRoot32BitConstants(0, 8, constants, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE h = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += (uint64_t{k} * s.srv_slots + i) * srv_step;
        s.list->SetGraphicsRootDescriptorTable(1, h);
        s.list->DrawInstanced(4, 1, 0, 0);
      }
      b.clear();
      for (const Use& u : uses) b.push_back(transition(u.texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, u.between));
      const uint32_t pixel = swap_chain_pixel_bytes(f);
      const uint64_t row_bytes = uint64_t{s.width} * pixel, pitch = align_up(row_bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
      D3D12_TEXTURE_COPY_LOCATION shown{}, back_copy{};
      if (capture) {
        if (!s.readback || s.readback_size < pitch * s.height) {
          s.readback = make_buffer(device, D3D12_HEAP_TYPE_READBACK, pitch * s.height, D3D12_RESOURCE_STATE_COPY_DEST);
          s.readback_size = s.readback ? pitch * s.height : 0;
        }
        b.push_back(transition(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE));
        s.list->ResourceBarrier(static_cast<UINT>(b.size()), b.data());
        b.clear();
        if (s.readback) {
          shown.pResource = target.Get();
          shown.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
          back_copy.pResource = s.readback.Get();
          back_copy.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
          back_copy.PlacedFootprint = {0, {f, s.width, s.height, 1, static_cast<UINT>(pitch)}};
          s.list->CopyTextureRegion(&back_copy, 0, 0, 0, &shown, nullptr);
        }
        b.push_back(transition(target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT));
      } else {
        b.push_back(transition(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT));
      }
      s.list->ResourceBarrier(static_cast<UINT>(b.size()), b.data());
      if (FAILED(s.list->Close())) return false;
      HRESULT hr;
      {
        std::lock_guard q(s.gpu->submit_lock);
        ID3D12CommandList* lists[] = {s.list.Get()};
        s.gpu->queue->ExecuteCommandLists(1, lists);
        check_removed(device, "the presenter's ExecuteCommandLists (planes)", [&] { return describe_lists(1, lists); });
        s.set_color_space(images[0].color_space);
        hr = s.swap->Present(1, 0);
        check_removed(device, "Present", [&] {
          char t[24];
          std::snprintf(t, sizeof t, "returned 0x%08lx", static_cast<unsigned long>(hr));
          return std::string(t);
        });
      }
      slot.fence_value = s.gpu->signal();
      ++s.frame;
      bench::frame_presented();
      if (FAILED(hr)) {
        logf("present: Present failed (0x%08lx)", static_cast<unsigned long>(hr));
        if (HostGpu* gpu = host_gpu(); gpu && FAILED(gpu->device->GetDeviceRemovedReason())) report_device_removed(gpu->device.Get());
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
          if (gpu_reattach_on()) logf("present: the device was lost; frames are shown again once the new device is made");
          else s.fail("the device was lost");
        }
        return false;
      }
      if (capture && s.readback) {
        s.gpu->wait(slot.fence_value);
        void* p = nullptr;
        if (FAILED(s.readback->Map(0, nullptr, &p))) return false;
        capture->resize(row_bytes * s.height);
        for (uint32_t y = 0; y < s.height; ++y) {
          std::memcpy(capture->data() + y * row_bytes, static_cast<const uint8_t*>(p) + y * pitch, row_bytes);
        }
        D3D12_RANGE none{0, 0};
        s.readback->Unmap(0, &none);
      }
      return true;
    }
  }
  return present(images[0], capture);  // no compositing: the first plane alone
}

}  // namespace am::rt::present

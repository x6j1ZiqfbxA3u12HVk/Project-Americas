#include <algorithm>
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/host.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

constexpr D3D12_RESOURCE_FLAGS kGpuWritten =
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

// The depth format a typeless (or shader-view) format stands for.
DXGI_FORMAT depth_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_D16_UNORM;
    default: return f;
  }
}

// A typed format for render-target views of typeless resources: the family's UNORM / FLOAT.
DXGI_FORMAT typed_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    default: return f;
  }
}

// A descriptor heap handed out slot by slot; slots of dropped textures are reused.
class ViewHeap {
 public:
  explicit ViewHeap(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT size) : type_(type), size_(size) {}
  D3D12_CPU_DESCRIPTOR_HANDLE take(ID3D12Device* device) {
    if (!heap_) {
      D3D12_DESCRIPTOR_HEAP_DESC d{type_, size_, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap_)))) return {};
      start_ = heap_->GetCPUDescriptorHandleForHeapStart();
      stride_ = device->GetDescriptorHandleIncrementSize(type_);
    }
    UINT slot;
    if (!free_.empty()) {
      slot = free_.back();
      free_.pop_back();
    } else if (next_ < size_) {
      slot = next_++;
    } else {
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true)) logf("gpu: %u host views of one type in use; no more", size_);
      return {};
    }
    return {start_.ptr + SIZE_T{slot} * stride_};
  }
  void give_back(D3D12_CPU_DESCRIPTOR_HANDLE h) { free_.push_back(static_cast<UINT>((h.ptr - start_.ptr) / stride_)); }

 private:
  D3D12_DESCRIPTOR_HEAP_TYPE type_;
  UINT size_;
  ComPtr<ID3D12DescriptorHeap> heap_;
  D3D12_CPU_DESCRIPTOR_HANDLE start_{};
  UINT stride_ = 0, next_ = 0;
  std::vector<UINT> free_;
};

struct Host {
  std::mutex lock;
  std::unordered_map<const void*, ComPtr<ID3D12Resource>> textures;  // by console resource
  // Colour twins of depth textures (host_depth_twin), by console resource.
  std::unordered_map<const void*, ComPtr<ID3D12Resource>> twins;
  std::map<std::pair<ID3D12Resource*, uint32_t>, D3D12_CPU_DESCRIPTOR_HANDLE> rtvs, dsvs;
  ViewHeap rtv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4096};
  ViewHeap dsv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1024};
  // Textures of resources the title released, kept until the GPU work submitted before is done.
};

Host& host() {
  static Host* const h = new Host;
  return *h;
}

}  // namespace

ID3D12Resource* host_texture(const void* console_resource, bool create) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !console_resource) return nullptr;
  Host& h = host();
  std::lock_guard g(h.lock);
  if (auto it = h.textures.find(console_resource); it != h.textures.end()) return it->second.Get();
  if (!create) return nullptr;
  D3D12_RESOURCE_DESC d{};
  uint64_t address = 0;
  if (!resource_memory(console_resource, &d, &address)) return nullptr;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !(d.Flags & kGpuWritten)) return nullptr;
  if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
    // A depth texture shaders may also write: the views its memory had before it came.
    D3D12_RESOURCE_ALLOCATION_INFO info = allocation_info(d);
    char what[64];
    std::snprintf(what, sizeof what, "depth texture #%04llx", static_cast<unsigned long long>((reinterpret_cast<uint64_t>(console_resource) >> 4) & 0xFFFF));
    bindings_report_views_in(address, info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes, what);
  }
  if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {  // where its planes are in title memory
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 128) {
      logf("gpu: depth texture #%04llx: %llux%u x%u, format %u, flags 0x%x, at 0x%llx",
           static_cast<unsigned long long>((reinterpret_cast<uint64_t>(console_resource) >> 4) & 0xFFFF),
           static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize, d.Format, d.Flags, static_cast<unsigned long long>(address));
    }
  }
  // The console's own flag bits and layouts stay on the console side.
  d.Flags &= kGpuWritten | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) d.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  // Shaders write it in place (bindless: we do not know which dispatch writes what), so it may
  // be used in several states at once and leaves COMMON for any of them on its own.
  if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Alignment = 0;
  d.Format = static_cast<DXGI_FORMAT>(host_format(d.Format));  // the console's own formats: the host's nearest
  // Multisampled targets are single-sampled here for now: shaders sample them as plain 2D
  // textures (the console reads sample 0 that way), which D3D12 allows only without samples.
  d.SampleDesc = {1, 0};
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  ComPtr<ID3D12Resource> t;
  const HRESULT hr =
      gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t));
  if (t) t->SetName(widen("target " + std::to_string(d.Width) + "x" + std::to_string(d.Height)).c_str());
  if (t) count_host_memory(HostMemoryKind::Target, t.Get());
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: host texture %llux%u x%u, %u mips, format %u, flags 0x%x for %p%s", static_cast<unsigned long long>(d.Width),
         d.Height, d.DepthOrArraySize, d.MipLevels, d.Format, d.Flags, console_resource,
         FAILED(hr) ? (" failed: 0x" + std::to_string(static_cast<unsigned long>(hr))).c_str() : "");
  }
  h.textures[console_resource] = t;  // a failure is remembered too: not tried every frame
  return t.Get();
}

D3D12_CPU_DESCRIPTOR_HANDLE host_rtv(ID3D12Resource* texture, uint32_t format) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !texture) return {};
  Host& h = host();
  std::lock_guard g(h.lock);
  const auto key = std::make_pair(texture, format);
  if (auto it = h.rtvs.find(key); it != h.rtvs.end()) return it->second;
  const D3D12_CPU_DESCRIPTOR_HANDLE slot = h.rtv_heap.take(gpu->device.Get());
  if (!slot.ptr) return {};
  D3D12_RENDER_TARGET_VIEW_DESC v{};
  v.Format = typed_format(format ? static_cast<DXGI_FORMAT>(host_format(format)) : texture->GetDesc().Format);
  v.ViewDimension = texture->GetDesc().DepthOrArraySize > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D;
  if (v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) v.Texture2DArray.ArraySize = texture->GetDesc().DepthOrArraySize;
  gpu->device->CreateRenderTargetView(texture, &v, slot);
  h.rtvs[key] = slot;
  return slot;
}

// The format of a depth view of `texture`: a typed depth texture's own (D3D12 takes no other; the
// console's 16-bit depth with stencil is 24-bit here, which the title's views do not say), a
// typeless one's from the view's.
DXGI_FORMAT dsv_view_format(ID3D12Resource* texture, uint32_t format) {
  const DXGI_FORMAT own = texture->GetDesc().Format;
  switch (own) {
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return own;
    default: return depth_format(format ? static_cast<DXGI_FORMAT>(host_format(format)) : own);
  }
}

DXGI_FORMAT host_dsv_format(ID3D12Resource* texture, uint32_t format) {
  if (!texture) return DXGI_FORMAT_UNKNOWN;
  return dsv_view_format(texture, format);
}

DXGI_FORMAT host_rtv_format(ID3D12Resource* texture, uint32_t format) {
  if (!texture) return DXGI_FORMAT_UNKNOWN;
  return typed_format(format ? static_cast<DXGI_FORMAT>(host_format(format)) : texture->GetDesc().Format);
}

D3D12_CPU_DESCRIPTOR_HANDLE host_dsv(ID3D12Resource* texture, uint32_t format) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !texture) return {};
  Host& h = host();
  std::lock_guard g(h.lock);
  const auto key = std::make_pair(texture, format);
  if (auto it = h.dsvs.find(key); it != h.dsvs.end()) return it->second;
  const D3D12_CPU_DESCRIPTOR_HANDLE slot = h.dsv_heap.take(gpu->device.Get());
  if (!slot.ptr) return {};
  D3D12_DEPTH_STENCIL_VIEW_DESC v{};
  v.Format = dsv_view_format(texture, format);
  v.ViewDimension = texture->GetDesc().DepthOrArraySize > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY : D3D12_DSV_DIMENSION_TEXTURE2D;
  if (v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) v.Texture2DArray.ArraySize = texture->GetDesc().DepthOrArraySize;
  gpu->device->CreateDepthStencilView(texture, &v, slot);
  h.dsvs[key] = slot;
  return slot;
}

// The colour twin of a depth texture: what shaders write the depth plane through (a host
// depth texture takes no unordered access). The console's depth plane is memory a compute pass
// may write, e.g. the lighting's material classes, 16-bit codes in its D16S8 plane that the
// light passes then test "equal" against. Same size, slices and mips; 16-bit depth formats get
// R16, 32-bit ones R32 (typeless: views pick unorm, uint or float). The plane pass
// (list.cpp) draws it into the depth plane before the depth texture is used as a target.
ID3D12Resource* host_depth_twin(const void* console_resource, bool create) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !console_resource) return nullptr;
  ID3D12Resource* depth = host_texture(console_resource, create);
  if (!depth) return nullptr;
  Host& h = host();
  std::lock_guard g(h.lock);
  if (auto it = h.twins.find(console_resource); it != h.twins.end()) return it->second.Get();
  if (!create) return nullptr;
  D3D12_RESOURCE_DESC d = depth->GetDesc();
  if (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return nullptr;
  switch (d.Format) {
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS: d.Format = DXGI_FORMAT_R16_TYPELESS; break;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:  // the console's 16-bit depth with stencil (118) here
    case DXGI_FORMAT_R24G8_TYPELESS: d.Format = DXGI_FORMAT_R16_TYPELESS; break;
    default: d.Format = DXGI_FORMAT_R32_TYPELESS; break;
  }
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Alignment = 0;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  ComPtr<ID3D12Resource> t;
  const HRESULT hr = gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t));
  if (t) t->SetName(widen("depth twin " + std::to_string(d.Width) + "x" + std::to_string(d.Height)).c_str());
  if (t) count_host_memory(HostMemoryKind::Target, t.Get());
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: depth twin #%04llx: %llux%u x%u, format %u%s", static_cast<unsigned long long>((reinterpret_cast<uint64_t>(console_resource) >> 4) & 0xFFFF),
         static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize, d.Format, FAILED(hr) ? " (not made)" : "");
  }
  h.twins[console_resource] = t;
  return t.Get();
}

const void* host_depth_covering(uint64_t address, uint64_t* base) {
  Host& h = host();
  std::lock_guard g(h.lock);
  for (const auto& [console, texture] : h.textures) {
    uint64_t at = 0;
    D3D12_RESOURCE_DESC d{};
    if (!texture || !resource_memory(console, &d, &at) || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) continue;
    // At most 8 bytes a texel over every plane (32-bit depth with stencil), padding aside.
    const uint64_t bound = d.Width * d.Height * std::max<uint64_t>(d.DepthOrArraySize, 1) * 8 + (1ull << 20);
    if (address >= at && address < at + bound) {
      if (base) *base = at;
      return console;
    }
  }
  return nullptr;
}

ID3D12Resource* host_texture_at(uint64_t address, D3D12_RESOURCE_DESC* desc) {
  Host& h = host();
  std::lock_guard g(h.lock);
  for (const auto& [console, texture] : h.textures) {
    uint64_t at = 0;
    D3D12_RESOURCE_DESC d{};
    if (texture && resource_memory(console, &d, &at) && at == address) {
      if (desc) *desc = d;
      return texture.Get();
    }
  }
  return nullptr;
}

void forget_host_texture(const void* console_resource) {
  Host& h = host();
  ComPtr<ID3D12Resource> gone, twin;
  {
  std::lock_guard g(h.lock);
  auto it = h.textures.find(console_resource);
  if (it == h.textures.end()) return;
  ID3D12Resource* t = it->second.Get();
  for (auto v = h.rtvs.begin(); v != h.rtvs.end();) {
    if (v->first.first == t) {
      h.rtv_heap.give_back(v->second);
      v = h.rtvs.erase(v);
    } else {
      ++v;
    }
  }
  for (auto v = h.dsvs.begin(); v != h.dsvs.end();) {
    if (v->first.first == t) {
      h.dsv_heap.give_back(v->second);
      v = h.dsvs.erase(v);
    } else {
      ++v;
    }
  }
  gone = std::move(it->second);
  h.textures.erase(it);
  if (auto tw = h.twins.find(console_resource); tw != h.twins.end()) {
    twin = std::move(tw->second);
    h.twins.erase(tw);
  }
  }
  if (twin && present::host_gpu()) bindings_forget_host(std::move(twin));
  // Work recorded so far may still use it, held queues' lists submitted later too: the bindings
  // release it (and drop the images viewing it) once none can (outside our lock: theirs first).
  if (present::host_gpu()) bindings_forget_host(std::move(gone));
}

}  // namespace am::rt::d3d12x

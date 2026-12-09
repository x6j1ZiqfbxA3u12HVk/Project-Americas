#include "runtime/present/removal_watch.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "runtime/log.h"

namespace am::rt::present {

namespace {

std::atomic<const char*> g_last_whole{nullptr};
std::atomic<DWORD> g_last_whole_thread{0};

std::string printf_text(const char* format, ...) {
  char text[512];
  va_list a;
  va_start(a, format);
  std::vsnprintf(text, sizeof text, format, a);
  va_end(a);
  return text;
}

// A view description's union as dwords (it is at most 8 of them in every view kind used here).
template <class Desc>
std::string union_words(const Desc& d, size_t union_at) {
  uint32_t w[8] = {};
  std::memcpy(w, reinterpret_cast<const uint8_t*>(&d) + union_at, std::min(sizeof w, sizeof d - union_at));
  std::string s;
  for (uint32_t x : w) s += printf_text(" %u", x);
  return s;
}

}  // namespace

bool find_removal_on() {
  static const bool on = GetEnvironmentVariableA("AMERICAS_FIND_REMOVAL", nullptr, 0) != 0;
  return on;
}

void note_whole(const char* call) {
  g_last_whole.store(call, std::memory_order_relaxed);
  g_last_whole_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void note_removed_by(ID3D12Device* device, const char* call, const std::string& args) {
  static std::mutex lock;
  static std::vector<ID3D12Device*> told;
  {
    std::lock_guard g(lock);
    if (std::find(told.begin(), told.end(), device) != told.end()) return;
    told.push_back(device);
  }
  const char* whole = g_last_whole.load(std::memory_order_relaxed);
  logf("gpu: the device was found removed (0x%08lx) after %s on thread %lu: %s; the last call that found it whole: %s on thread %lu",
       static_cast<unsigned long>(device->GetDeviceRemovedReason()), call, GetCurrentThreadId(), args.c_str(), whole ? whole : "none",
       g_last_whole_thread.load(std::memory_order_relaxed));
}

std::string describe_resource(ID3D12Resource* r) {
  if (!r) return "no resource";
  const D3D12_RESOURCE_DESC d = r->GetDesc();
  return printf_text("resource %p (dimension %u, %llux%ux%u, mips %u, format %u, samples %u, layout %u, flags 0x%x, alignment %llu, va 0x%llx)",
                     static_cast<void*>(r), d.Dimension, static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize,
                     d.MipLevels, d.Format, d.SampleDesc.Count, d.Layout, d.Flags, static_cast<unsigned long long>(d.Alignment),
                     d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? static_cast<unsigned long long>(r->GetGPUVirtualAddress()) : 0ull);
}

std::string describe_srv(ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v) {
  std::string s = "SRV of " + describe_resource(r);
  if (!v) return s + ", no description";
  return s + printf_text(": format %u, dimension %u, mapping 0x%x, union", v->Format, v->ViewDimension, v->Shader4ComponentMapping) +
         union_words(*v, offsetof(D3D12_SHADER_RESOURCE_VIEW_DESC, Buffer));
}

std::string describe_uav(ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v) {
  std::string s = "UAV of " + describe_resource(r) + (counter ? ", counter " + describe_resource(counter) : std::string());
  if (!v) return s + ", no description";
  return s + printf_text(": format %u, dimension %u, union", v->Format, v->ViewDimension) +
         union_words(*v, offsetof(D3D12_UNORDERED_ACCESS_VIEW_DESC, Buffer));
}

std::string describe_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC* v) {
  if (!v) return "CBV, no description";
  return printf_text("CBV at 0x%llx, %u bytes", static_cast<unsigned long long>(v->BufferLocation), v->SizeInBytes);
}

std::string describe_sampler(const D3D12_SAMPLER_DESC& s) {
  return printf_text("sampler: filter 0x%x, address %u %u %u, bias %g, anisotropy %u, comparison %u, border %g %g %g %g, lod %g..%g", s.Filter,
                     s.AddressU, s.AddressV, s.AddressW, s.MipLODBias, s.MaxAnisotropy, s.ComparisonFunc, s.BorderColor[0],
                     s.BorderColor[1], s.BorderColor[2], s.BorderColor[3], s.MinLOD, s.MaxLOD);
}

std::string describe_rtv(ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* v) {
  std::string s = "RTV of " + describe_resource(r);
  if (!v) return s + ", no description";
  return s + printf_text(": format %u, dimension %u, union", v->Format, v->ViewDimension) +
         union_words(*v, offsetof(D3D12_RENDER_TARGET_VIEW_DESC, Buffer));
}

std::string describe_dsv(ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* v) {
  std::string s = "DSV of " + describe_resource(r);
  if (!v) return s + ", no description";
  return s + printf_text(": format %u, dimension %u, flags 0x%x, union", v->Format, v->ViewDimension, v->Flags) +
         union_words(*v, offsetof(D3D12_DEPTH_STENCIL_VIEW_DESC, Texture1D));
}

std::string describe_copy(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, D3D12_DESCRIPTOR_HEAP_TYPE type) {
  return printf_text("%u descriptors of type %u from 0x%llx to 0x%llx", n, type, static_cast<unsigned long long>(from.ptr),
                     static_cast<unsigned long long>(to.ptr));
}

std::string describe_tiles(ID3D12Resource* r, UINT regions, const D3D12_TILED_RESOURCE_COORDINATE* coords,
                           const D3D12_TILE_REGION_SIZE* sizes, ID3D12Heap* heap, UINT ranges, const D3D12_TILE_RANGE_FLAGS* flags,
                           const UINT* starts, const UINT* counts) {
  std::string s = "tiles of " + describe_resource(r);
  if (heap) {
    const D3D12_HEAP_DESC h = heap->GetDesc();
    s += printf_text(", heap %p of %llu bytes (type %u, flags 0x%x)", static_cast<void*>(heap), static_cast<unsigned long long>(h.SizeInBytes),
                     h.Properties.Type, h.Flags);
  } else {
    s += ", no heap";
  }
  s += printf_text("; %u regions:", regions);
  for (UINT k = 0; k < regions && k < 6; ++k) {
    s += printf_text(" (%u %u %u sub %u", coords[k].X, coords[k].Y, coords[k].Z, coords[k].Subresource);
    if (sizes) s += printf_text(" n %u box %d %ux%ux%u", sizes[k].NumTiles, sizes[k].UseBox, sizes[k].Width, sizes[k].Height, sizes[k].Depth);
    s += ")";
  }
  if (regions > 6) s += " ...";
  s += printf_text("; %u ranges:", ranges);
  for (UINT k = 0; k < ranges && k < 6; ++k) {
    s += printf_text(" (flags %u start %u n %u)", flags ? flags[k] : 0u, starts ? starts[k] : 0u, counts ? counts[k] : 0u);
  }
  if (ranges > 6) s += " ...";
  return s;
}

std::string describe_lists(UINT count, ID3D12CommandList* const* lists) {
  std::string s = printf_text("%u lists:", count);
  for (UINT k = 0; k < count && k < 8; ++k) {
    wchar_t name[128] = {};
    UINT size = sizeof name - sizeof(wchar_t);
    std::string n;
    if (lists[k] && SUCCEEDED(lists[k]->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name))) {
      for (const wchar_t* c = name; *c; ++c) n += static_cast<char>(*c < 128 ? *c : '?');
    }
    s += printf_text(" %p", static_cast<void*>(lists[k])) + (n.empty() ? std::string() : " \"" + n + "\"");
  }
  return s;
}

}  // namespace am::rt::present

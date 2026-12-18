#include <algorithm>
#include <windows.h>
#include <d3d12.h>
#include <psapi.h>
#include <wrl/client.h>

#include <atomic>
#include <map>
#include <tuple>
#include <set>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/present/removal_watch.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

constexpr D3D12_RESOURCE_FLAGS kGpuWritten =
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

// Marks a host texture made castable to the other formats of its texel size.
constexpr GUID kCastable = {0x6c1f3a52, 0x8e0b, 0x4d6e, {0x9a, 0x41, 0x2f, 0x7b, 0x50, 0xc3, 0x1d, 0x88}};

// The colour formats of one texel size a texture may be viewed as (relaxed format casting): the
// console views memory the GPU writes in any format of the same texel size (the lighting's
// compute writes R32_UINT that later passes read as R9G9B9E5).
std::vector<DXGI_FORMAT> castable_formats(DXGI_FORMAT own) {
  static const DXGI_FORMAT k1[] = {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SINT, DXGI_FORMAT_A8_UNORM};
  static const DXGI_FORMAT k2[] = {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_SNORM,
                                   DXGI_FORMAT_R16_SINT,  DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SNORM,
                                   DXGI_FORMAT_R8G8_SINT, DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM};
  static const DXGI_FORMAT k4[] = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT, DXGI_FORMAT_R11G11B10_FLOAT,
                                   DXGI_FORMAT_R8G8B8A8_UNORM,    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UINT,
                                   DXGI_FORMAT_R8G8B8A8_SNORM,    DXGI_FORMAT_R8G8B8A8_SINT,   DXGI_FORMAT_R16G16_FLOAT,
                                   DXGI_FORMAT_R16G16_UNORM,      DXGI_FORMAT_R16G16_UINT,     DXGI_FORMAT_R16G16_SNORM,
                                   DXGI_FORMAT_R16G16_SINT,       DXGI_FORMAT_R32_FLOAT,       DXGI_FORMAT_R32_UINT,
                                   DXGI_FORMAT_R32_SINT,          DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_B8G8R8A8_UNORM,
                                   DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB};
  static const DXGI_FORMAT k8[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UINT,
                                   DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SINT,  DXGI_FORMAT_R32G32_FLOAT,
                                   DXGI_FORMAT_R32G32_UINT,        DXGI_FORMAT_R32G32_SINT};
  static const DXGI_FORMAT k16[] = {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT};
  const FormatSize s = format_size(own);
  std::vector<DXGI_FORMAT> out;
  if (s.block != 1) return out;
  auto take = [&](const DXGI_FORMAT* list, size_t n) {
    for (size_t k = 0; k < n; ++k) {
      if (list[k] != own) out.push_back(list[k]);
    }
  };
  switch (s.bytes) {
    case 1: take(k1, std::size(k1)); break;
    case 2: take(k2, std::size(k2)); break;
    case 4: take(k4, std::size(k4)); break;
    case 8: take(k8, std::size(k8)); break;
    case 16: take(k16, std::size(k16)); break;
    default: break;
  }
  return out;
}

// A colour texture the GPU writes, made castable (castable_formats) when the device casts
// formats relaxedly; null when it cannot be (the caller makes it as before).
ComPtr<ID3D12Resource> create_castable(ID3D12Device* device, const D3D12_HEAP_PROPERTIES& heap, const D3D12_RESOURCE_DESC& d) {
  const bool relaxed = relaxed_format_casting(device);
  // 2D (arrays too) and 3D: the lighting's 80x45x64 R32_UINT volume, read as R9G9B9E5, was made
  // from title memory while it was 2D-only, and missed what the GPU wrote (run 1203-0957).
  if (!relaxed || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || d.SampleDesc.Count > 1 ||
      (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
    return nullptr;
  }
  const std::vector<DXGI_FORMAT> casts = castable_formats(d.Format);
  if (casts.empty()) return nullptr;
  ComPtr<ID3D12Device10> d10;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d10)))) return nullptr;
  D3D12_RESOURCE_DESC1 d1{};
  d1.Dimension = d.Dimension;
  d1.Alignment = d.Alignment;
  d1.Width = d.Width;
  d1.Height = d.Height;
  d1.DepthOrArraySize = d.DepthOrArraySize;
  d1.MipLevels = d.MipLevels;
  d1.Format = d.Format;
  d1.SampleDesc = d.SampleDesc;
  d1.Layout = d.Layout;
  d1.Flags = d.Flags;
  ComPtr<ID3D12Resource> t;
  const HRESULT hr = d10->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &d1, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr,
                                                   static_cast<UINT32>(casts.size()), casts.data(), IID_PPV_ARGS(&t));
  if (FAILED(hr)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a castable texture %llux%u format %u not made (0x%08lx): made as before", static_cast<unsigned long long>(d.Width), d.Height,
           d.Format, static_cast<unsigned long>(hr));
    }
    return nullptr;
  }
  const uint8_t yes = 1;
  t->SetPrivateData(kCastable, sizeof yes, &yes);
  return t;
}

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
  void reset() {  // a reattach: made again on the new device at the next take
    heap_.Reset();
    start_ = {};
    stride_ = next_ = 0;
    free_.clear();
  }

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
  // Those of them that are depth textures (host_depth_covering walks these, not every texture).
  std::unordered_set<const void*> depths;
  // Their title addresses, both ways (host_texture_at looks up an address: run 26 walked every
  // texture for each view the title made while it loaded).
  std::unordered_map<const void*, uint64_t> address_of;
  std::multimap<uint64_t, const void*> at_address;
  void index(const void* console, uint64_t address) {
    unindex(console);
    address_of[console] = address;
    at_address.emplace(address, console);
  }
  void unindex(const void* console) {
    const auto a = address_of.find(console);
    if (a == address_of.end()) return;
    for (auto [it, end] = at_address.equal_range(a->second); it != end; ++it) {
      if (it->second == console) {
        at_address.erase(it);
        break;
      }
    }
    address_of.erase(a);
  }
  // Colour twins of depth textures (host_depth_twin), by console resource.
  std::unordered_map<const void*, ComPtr<ID3D12Resource>> twins;
  // By texture, format, mip, first slice and slice count.
  std::map<std::tuple<ID3D12Resource*, uint32_t, uint32_t, uint32_t, uint32_t>, D3D12_CPU_DESCRIPTOR_HANDLE> rtvs, dsvs;
  ViewHeap rtv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4096};
  ViewHeap dsv_heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1024};
  // Textures of resources the title released, kept until the GPU work submitted before is done.
};

void forget_host_targets();

Host& host() {
  static Host* const h = [] {
    present::on_gpu_reattach(15, &forget_host_targets);
    return new Host;
  }();
  return *h;
}

// A reattach (no GpuUse scope open): every target and twin was made on the lost device, and
// their views too. All are let go; each is made again at its next use (the title draws its
// targets again each frame), as at the start.
void forget_host_targets() {
  Host& h = host();
  std::lock_guard g(h.lock);
  copy_back_forget_all();
  h.textures.clear();
  h.depths.clear();
  h.address_of.clear();
  h.at_address.clear();
  h.twins.clear();
  h.rtvs.clear();
  h.dsvs.clear();
  h.rtv_heap.reset();
  h.dsv_heap.reset();
}

}  // namespace

// In a GpuUse scope from before the device is fetched: one fetched before a reattach completed
// would make the texture on the lost device after its forget (and the new device's lists then
// use it: an invalid call). While a reattach is under way, none is found or made.
ID3D12Resource* host_texture(const void* console_resource, bool create) {
  present::GpuUse use;
  if (!use.ok()) return nullptr;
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
  const bool depth = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
  const D3D12_RESOURCE_DESC raw = d;  // as the title made it (the aliasing line below)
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
  // A 1D texture as a 2D one of one row: shaders read and write it through 2D T#s and views (the
  // table's views are 2D), and D3D12 takes no 2D view of a 1D texture (the lighting's 4096x1
  // table, which a read then made from title memory).
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Height = 1;
  }
  d.Format = static_cast<DXGI_FORMAT>(host_format(d.Format));  // the console's own formats: the host's nearest
  // Multisampled targets are single-sampled here for now: shaders sample them as plain 2D
  // textures (the console reads sample 0 that way), which D3D12 allows only without samples.
  d.SampleDesc = {1, 0};
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  ComPtr<ID3D12Resource> t = create_castable(gpu->device.Get(), heap, d);
  const HRESULT hr =
      t ? S_OK : gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t));
  if (t) t->SetName(widen("target " + std::to_string(d.Width) + "x" + std::to_string(d.Height)).c_str());
  if (t) ledger_track(MemoryKind::Target, t.Get(), 0, address, "a render target");
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("gpu: host texture %llux%u x%u, %u mips, format %u, flags 0x%x for %p%s", static_cast<unsigned long long>(d.Width),
         d.Height, d.DepthOrArraySize, d.MipLevels, d.Format, d.Flags, console_resource,
         FAILED(hr) ? (" failed: 0x" + std::to_string(static_cast<unsigned long>(hr))).c_str() : "");
  }
  h.textures[console_resource] = t;  // a failure is remembered too: not tried every frame
  if (t) copy_back_note(console_resource, t.Get(), raw, address);  // read by the title's CPU when linear (copy_back.h)
  if (depth) h.depths.insert(console_resource);
  h.index(console_resource, address);
  {
    // (diagnosis) Another console resource with a host texture of its own at the same memory:
    // the title aliases them (placed resources), and here they are two textures.
    static std::set<std::string> told;  // each pair of kinds once (under h.lock)
    if (told.size() < 64) {
      for (const auto& [other, texture] : h.textures) {
        D3D12_RESOURCE_DESC od{};
        uint64_t at = 0;
        if (other == console_resource || !texture || !resource_memory(other, &od, &at) || at != address) continue;
        const auto shape_text = [](const D3D12_RESOURCE_DESC& x) {
          char t[128];
          std::snprintf(t, sizeof t, "%llux%u x%u, %u mips, %u samples, format %u, flags 0x%x", static_cast<unsigned long long>(x.Width), x.Height,
                        x.DepthOrArraySize, x.MipLevels, x.SampleDesc.Count, x.Format, x.Flags);
          return std::string(t);
        };
        const std::string a = shape_text(raw), b = shape_text(od);
        if (!told.insert(a + "/" + b).second || told.size() > 64) continue;
        logf("gpu: aliased host textures at 0x%llx: #%04llx %s and #%04llx %s", static_cast<unsigned long long>(address),
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(console_resource) >> 4) & 0xFFFF), a.c_str(),
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(other) >> 4) & 0xFFFF), b.c_str());
      }
    }
  }
  return t.Get();
}

namespace {
std::string target_cover_now();
}  // namespace

// Worked out at most once a minute, the last answer given between (with its age): a census of the
// targets' title memory region by region (VirtualQuery, QueryWorkingSetEx over ~2 GiB in a process
// of 100,000 views) took ~1.4 s of kernel time, and the memory line went out 36 times in a run
// (run 1218-0532: 14.4 s of the flight's kernel time).
std::string host_target_cover() {
  static std::mutex lock;
  static std::string last;
  static ULONGLONG at = 0;
  std::lock_guard g(lock);
  const ULONGLONG now = GetTickCount64();
  if (last.empty() || now - at >= 60000) {
    last = target_cover_now();
    at = now;
    return last;
  }
  return last + " (" + std::to_string((now - at) / 1000) + " s ago)";
}

namespace {

std::string target_cover_now() {
  std::vector<std::pair<uint64_t, uint64_t>> ranges;  // title memory [start, end) of each live target
  {
    Host& h = host();
    std::lock_guard g(h.lock);
    ranges.reserve(h.textures.size());
    for (const auto& [console_resource, texture] : h.textures) {
      D3D12_RESOURCE_DESC d{};
      uint64_t at = 0;
      if (!texture || !resource_memory(console_resource, &d, &at)) continue;
      const D3D12_RESOURCE_ALLOCATION_INFO info = allocation_info(d);
      if (info.SizeInBytes == UINT64_MAX || !info.SizeInBytes) continue;
      ranges.emplace_back(at, at + info.SizeInBytes);
    }
  }
  std::sort(ranges.begin(), ranges.end());
  uint64_t summed = 0, covered = 0, end = 0;
  // What the CPU has under them (memory-plan step 5: only private memory can be MEM_RESET; views
  // of the physical-page sections cannot): committed private, committed views, nothing committed.
  uint64_t kinds[3] = {};
  // And how much of the committed part is in the PC's memory (in the process's working set), by
  // kind: one 4 KiB page sampled per 64 KiB (the console's page; QueryWorkingSetEx). The GPU
  // draws into the targets in video memory; their title memory is the console's copy, which only
  // what touches it brings into RAM.
  constexpr uint64_t kSample = 64 * 1024;
  std::vector<PSAPI_WORKING_SET_EX_INFORMATION> samples;
  std::vector<uint8_t> sample_kind;
  const auto census = [&](uint64_t a, uint64_t b) {
    MEMORY_BASIC_INFORMATION m{};
    for (uint64_t p = a; p < b && VirtualQuery(reinterpret_cast<const void*>(p), &m, sizeof m) == sizeof m;) {
      const uint64_t region_end = std::min(b, reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize);
      if (region_end <= p) break;
      const uint8_t kind = m.State != MEM_COMMIT ? 2 : m.Type == MEM_PRIVATE ? 0 : 1;
      kinds[kind] += region_end - p;
      if (kind < 2) {
        for (uint64_t at = (p + kSample - 1) / kSample * kSample; at < region_end; at += kSample) {
          PSAPI_WORKING_SET_EX_INFORMATION w{};
          w.VirtualAddress = reinterpret_cast<void*>(at);
          samples.push_back(w);
          sample_kind.push_back(kind);
        }
      }
      p = region_end;
    }
  };
  for (const auto& [a, b] : ranges) {
    summed += b - a;
    if (b <= end) continue;
    census(std::max(a, end), b);
    covered += b - std::max(a, end);
    end = b;
  }
  uint64_t resident[2] = {}, locked[2] = {}, opened[2] = {};  // opened: in RAM and under a window (gpu_memory.cpp)
  const std::vector<std::pair<uint64_t, uint64_t>> windows = opened_title_ranges();
  const auto under_window = [&windows](uint64_t at) {
    auto it = std::upper_bound(windows.begin(), windows.end(), std::make_pair(at, UINT64_MAX));
    return it != windows.begin() && at < std::prev(it)->second;
  };
  if (!samples.empty() &&
      QueryWorkingSetEx(GetCurrentProcess(), samples.data(), static_cast<DWORD>(samples.size() * sizeof(samples[0])))) {
    for (size_t k = 0; k < samples.size(); ++k) {
      if (!samples[k].VirtualAttributes.Valid) continue;
      resident[sample_kind[k]] += kSample;
      if (samples[k].VirtualAttributes.Locked) locked[sample_kind[k]] += kSample;
      if (under_window(reinterpret_cast<uint64_t>(samples[k].VirtualAddress))) opened[sample_kind[k]] += kSample;
    }
  }
  return "targets stand for " + format_bytes(summed) + " of title memory, which covers " + format_bytes(covered) + " (CPU side: private " +
         format_bytes(kinds[0]) + " (in RAM about " + format_bytes(resident[0]) + ", of it under windows " + format_bytes(opened[0]) + ", locked " +
         format_bytes(locked[0]) + "), views of sections " + format_bytes(kinds[1]) + " (in RAM about " + format_bytes(resident[1]) +
         ", locked " + format_bytes(locked[1]) + "), not committed " +
         format_bytes(kinds[2]) + ")";
}

}  // namespace

namespace {
// The subresource a target view draws into, within `d`: its mip, first slice and slice count
// (slices of a 3D texture's level are its depth there).
struct TargetRange {
  uint32_t mip, first, count;
};
TargetRange target_range(const D3D12_RESOURCE_DESC& d, uint32_t mip, uint32_t first_slice, uint32_t slices) {
  TargetRange r{};
  r.mip = std::min<uint32_t>(mip, std::max<uint32_t>(d.MipLevels, 1) - 1);
  const uint32_t total = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max<uint32_t>(d.DepthOrArraySize >> r.mip, 1)
                                                                            : std::max<uint32_t>(d.DepthOrArraySize, 1);
  r.first = std::min(first_slice, total - 1);
  r.count = slices ? std::min(slices, total - r.first) : total - r.first;
  return r;
}
}  // namespace

D3D12_CPU_DESCRIPTOR_HANDLE host_rtv(ID3D12Resource* texture, uint32_t format, uint32_t mip, uint32_t first_slice, uint32_t slices) {
  present::GpuUse use;  // as host_texture
  if (!use.ok()) return {};
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !texture) return {};
  const D3D12_RESOURCE_DESC td = texture->GetDesc();
  const TargetRange range = target_range(td, mip, first_slice, slices);
  Host& h = host();
  std::lock_guard g(h.lock);
  const auto key = std::make_tuple(texture, format, range.mip, range.first, range.count);
  if (auto it = h.rtvs.find(key); it != h.rtvs.end()) return it->second;
  const D3D12_CPU_DESCRIPTOR_HANDLE slot = h.rtv_heap.take(gpu->device.Get());
  if (!slot.ptr) return {};
  D3D12_RENDER_TARGET_VIEW_DESC v{};
  v.Format = typed_format(format ? static_cast<DXGI_FORMAT>(host_format(format)) : td.Format);
  if (td.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
    v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
    v.Texture3D = {range.mip, range.first, range.count};
  } else if (td.DepthOrArraySize > 1) {
    v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {range.mip, range.first, range.count, 0};
  } else {
    v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    v.Texture2D = {range.mip, 0};
  }
  gpu->device->CreateRenderTargetView(texture, &v, slot);
  present::check_removed(gpu->device, "CreateRenderTargetView", [&] { return present::describe_rtv(texture, &v); });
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

D3D12_CPU_DESCRIPTOR_HANDLE host_dsv(ID3D12Resource* texture, uint32_t format, uint32_t mip, uint32_t first_slice, uint32_t slices) {
  present::GpuUse use;  // as host_texture
  if (!use.ok()) return {};
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !texture) return {};
  const D3D12_RESOURCE_DESC td = texture->GetDesc();
  const TargetRange range = target_range(td, mip, first_slice, slices);
  Host& h = host();
  std::lock_guard g(h.lock);
  const auto key = std::make_tuple(texture, format, range.mip, range.first, range.count);
  if (auto it = h.dsvs.find(key); it != h.dsvs.end()) return it->second;
  const D3D12_CPU_DESCRIPTOR_HANDLE slot = h.dsv_heap.take(gpu->device.Get());
  if (!slot.ptr) return {};
  D3D12_DEPTH_STENCIL_VIEW_DESC v{};
  v.Format = dsv_view_format(texture, format);
  if (td.DepthOrArraySize > 1) {
    v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {range.mip, range.first, range.count};
  } else {
    v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    v.Texture2D = {range.mip};
  }
  gpu->device->CreateDepthStencilView(texture, &v, slot);
  present::check_removed(gpu->device, "CreateDepthStencilView", [&] { return present::describe_dsv(texture, &v); });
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
  present::GpuUse use;  // as host_texture
  if (!use.ok()) return nullptr;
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
  if (t) ledger_track(MemoryKind::Target, t.Get(), 0, 0, "a depth target's twin");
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
  for (const void* console : h.depths) {
    const auto t = h.textures.find(console);
    uint64_t at = 0;
    D3D12_RESOURCE_DESC d{};
    if (t == h.textures.end() || !t->second || !resource_memory(console, &d, &at) || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) continue;
    // At most 8 bytes a texel over every plane (32-bit depth with stencil), padding aside.
    const uint64_t bound = d.Width * d.Height * std::max<uint64_t>(d.DepthOrArraySize, 1) * 8 + (1ull << 20);
    if (address >= at && address < at + bound) {
      if (base) *base = at;
      return console;
    }
  }
  return nullptr;
}

ID3D12Resource* host_texture_like(uint64_t width, uint32_t height, uint32_t format) {
  Host& h = host();
  std::lock_guard g(h.lock);
  for (const auto& [console, texture] : h.textures) {
    D3D12_RESOURCE_DESC d{};
    if (texture && resource_memory(console, &d, nullptr) && d.Width == width && d.Height == height && static_cast<uint32_t>(d.Format) == format) {
      return texture.Get();
    }
  }
  return nullptr;
}

bool relaxed_format_casting(ID3D12Device* device) {
  static const bool relaxed = [device] {
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
    const bool on = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof o12)) && o12.RelaxedFormatCastingSupported;
    ComPtr<ID3D12Device10> d10;
    const bool has10 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d10)));
    logf("gpu: relaxed format casting %s, ID3D12Device10 %s", on ? "supported" : "not supported", has10 ? "present" : "absent");
    return on && has10;
  }();
  return relaxed;
}

bool host_texture_castable(ID3D12Resource* texture, uint32_t format) {
  if (!texture) return false;
  uint8_t flag = 0;
  UINT size = sizeof flag;
  if (FAILED(texture->GetPrivateData(kCastable, &size, &flag)) || !flag) return false;
  const DXGI_FORMAT own = texture->GetDesc().Format;
  if (static_cast<uint32_t>(own) == format) return true;
  for (const DXGI_FORMAT f : castable_formats(own)) {
    if (static_cast<uint32_t>(f) == format) return true;
  }
  return false;
}

bool gpu_texture_serves(const D3D12_RESOURCE_DESC& gpu, const D3D12_RESOURCE_DESC& t) {
  if (gpu.Width != t.Width || gpu.Height != t.Height || gpu.SampleDesc.Count > 1 || (gpu.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
      gpu.Dimension != t.Dimension) {
    return false;
  }
  if (gpu.Format == t.Format) return true;
  if (gpu.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && gpu.DepthOrArraySize != t.DepthOrArraySize) return false;
  const FormatSize a = format_size(gpu.Format), c = format_size(t.Format);
  return a.bytes && a.bytes == c.bytes && a.block == 1 && c.block == 1;
}

ID3D12Resource* host_texture_at(uint64_t address, D3D12_RESOURCE_DESC* desc, const D3D12_RESOURCE_DESC* like) {
  Host& h = host();
  std::lock_guard g(h.lock);
  // The rank of a texture there for `like`: 2 shaped as it, 1 its size, 0 another; the latest made
  // of the best (the multimap keeps each address's entries in the order made).
  ID3D12Resource* best = nullptr;
  const void* best_console = nullptr;
  D3D12_RESOURCE_DESC best_desc{};
  int best_rank = -1;
  for (auto [it, end] = h.at_address.equal_range(address); it != end; ++it) {
    const auto t = h.textures.find(it->second);
    uint64_t at = 0;
    D3D12_RESOURCE_DESC d{};
    if (t == h.textures.end() || !t->second || !resource_memory(it->second, &d, &at) || at != address) continue;
    int rank = 0;
    if (like) {
      const D3D12_RESOURCE_DESC hd = t->second->GetDesc();
      rank = gpu_texture_serves(hd, *like) ? 2 : hd.Width == like->Width && hd.Height == like->Height ? 1 : 0;
    }
    if (best && best != t->second.Get() && rank == best_rank) {
      // (diagnosis) Two textures of ours for one title address, equally fit: the read takes the
      // latest made, and whatever writes through the other is never seen by it.
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
        logf("gpu: a read at 0x%llx finds two host textures equally fit: #%04llx (console #%04llx, %llux%u format %u) and #%04llx (console #%04llx, "
             "%llux%u format %u); the latter taken",
             static_cast<unsigned long long>(address), static_cast<unsigned long long>((reinterpret_cast<uint64_t>(best) >> 4) & 0xFFFF),
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(best_console) >> 4) & 0xFFFF), static_cast<unsigned long long>(best_desc.Width),
             best_desc.Height, best_desc.Format, static_cast<unsigned long long>((reinterpret_cast<uint64_t>(t->second.Get()) >> 4) & 0xFFFF),
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(it->second) >> 4) & 0xFFFF), static_cast<unsigned long long>(d.Width), d.Height, d.Format);
      }
    }
    if (rank >= best_rank) {
      best = t->second.Get();
      best_desc = d;
      best_rank = rank;
      best_console = it->second;
    }
  }
  if (best && desc) *desc = best_desc;
  return best;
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
    if (std::get<0>(v->first) == t) {
      h.rtv_heap.give_back(v->second);
      v = h.rtvs.erase(v);
    } else {
      ++v;
    }
  }
  for (auto v = h.dsvs.begin(); v != h.dsvs.end();) {
    if (std::get<0>(v->first) == t) {
      h.dsv_heap.give_back(v->second);
      v = h.dsvs.erase(v);
    } else {
      ++v;
    }
  }
  gone = std::move(it->second);
  copy_back_forget(gone.Get());
  h.textures.erase(it);
  h.depths.erase(console_resource);
  h.unindex(console_resource);
  if (auto tw = h.twins.find(console_resource); tw != h.twins.end()) {
    twin = std::move(tw->second);
    h.twins.erase(tw);
  }
  }
  if (twin && present::host_gpu()) {
    std::vector<uint32_t> own;
    if (const uint32_t plane_view = plane_pass_forget(twin.Get())) own.push_back(plane_view);
    texel_views_forget(twin.Get(), own);
    bindings_forget_host(std::move(twin), std::move(own));
  }
  // Work recorded so far may still use it, held queues' lists submitted later too: the bindings
  // release it (and drop the images viewing it) once none can (outside our lock: theirs first).
  if (present::host_gpu()) {
    std::vector<uint32_t> own;
    texel_views_forget(gone.Get(), own);
    bindings_forget_host(std::move(gone), std::move(own));
  }
}

}  // namespace am::rt::d3d12x

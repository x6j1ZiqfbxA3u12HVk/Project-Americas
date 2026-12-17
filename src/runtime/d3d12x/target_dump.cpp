// AMERICAS_DUMP_TARGETS=1 (diagnosis): the render targets of the world frame the frame summary
// describes in full (list.cpp, traced_summary) are read back once that frame is presented and
// saved as logs\target-<n>-<width>x<height>-f<format>.bmp, each with its channels' means and
// how many of its pixels are not black: where a frame's image is lost (geometry that never
// reaches the G-buffer, lighting or a composite that writes nothing) shows as the first target
// that stays black.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <atomic>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

struct Target {
  ComPtr<ID3D12Resource> resource;
  DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;  // the format the title draws it as
  std::string label;
};

std::mutex g_lock;
std::vector<Target> g_targets;

std::atomic<bool> g_forced{false};  // the frame lab's "dump" (force_target_dumps)
std::string g_forced_dir;           // and where its pictures go
// The lab's "region x0 y0 x1 y1": statistics of that rectangle too (fractions of each target's
// width and height, so one rectangle names the same place on targets of any size); x1 <= x0: off.
float g_region[4] = {0, 0, 0, 0};
std::string g_only;                 // the lab's "stats <text>": only targets whose label holds it
bool g_pictures = true;             // pictures saved too (not for "stats")

bool dump_wanted() {
  static const bool on = GetEnvironmentVariableA("AMERICAS_DUMP_TARGETS", nullptr, 0) != 0;
  return on || g_forced.load(std::memory_order_relaxed);
}

float half_to_float(uint16_t h) {
  const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
  float v;
  if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
  else if (e == 31) v = m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();  // counted apart
  else v = std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
  return s ? -v : v;
}

// The bytes of a texel of the formats texel() reads (0: others). A view's format is read so only
// when its texel is as large as the resource's (the footprint's row over its width), so no read
// leaves the copy.
uint32_t decoded_bytes(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_D16_UNORM: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
      return 4;
    // The depth plane of a 32-bit depth with stencil: subresource 0 holds the depth alone.
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
  }
}

// A texel as up to four floats (0-1 for normalized formats), by the view's format; false for
// formats this does not read (their first bytes are shown as they are).
bool texel(DXGI_FORMAT f, const uint8_t* p, float out[4], uint32_t& channels) {
  switch (f) {
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_D16_UNORM: {
      uint16_t v;
      std::memcpy(&v, p, 2);
      out[0] = v / 65535.0f, out[1] = out[2] = out[3] = 0;
      channels = 1;
      return true;
    }
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      for (int k = 0; k < 4; ++k) out[k] = p[k] / 255.0f;
      channels = 4;
      return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f, out[3] = p[3] / 255.0f;
      channels = 4;
      return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: {
      uint16_t h[4];
      std::memcpy(h, p, 8);
      for (int k = 0; k < 4; ++k) out[k] = half_to_float(h[k]);
      channels = 4;
      return true;
    }
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
      std::memcpy(out, p, 16);
      channels = 4;
      return true;
    case DXGI_FORMAT_R32G32_FLOAT:
      std::memcpy(out, p, 8);
      out[2] = out[3] = 0;
      channels = 2;
      return true;
    case DXGI_FORMAT_R16G16_FLOAT: {
      uint16_t h[2];
      std::memcpy(h, p, 4);
      out[0] = half_to_float(h[0]), out[1] = half_to_float(h[1]), out[2] = out[3] = 0;
      channels = 2;
      return true;
    }
    case DXGI_FORMAT_R10G10B10A2_UNORM: {
      uint32_t v;
      std::memcpy(&v, p, 4);
      out[0] = (v & 1023) / 1023.0f, out[1] = ((v >> 10) & 1023) / 1023.0f, out[2] = ((v >> 20) & 1023) / 1023.0f, out[3] = (v >> 30) / 3.0f;
      channels = 4;
      return true;
    }
    case DXGI_FORMAT_R11G11B10_FLOAT: {
      uint32_t v;
      std::memcpy(&v, p, 4);
      const auto packed_float = [](uint32_t bits, int mant) {  // 5-bit exponent, no sign
        const uint32_t e = bits >> mant, m = bits & ((1u << mant) - 1);
        if (e == 0) return std::ldexp(static_cast<float>(m), -14 - mant);
        return std::ldexp(static_cast<float>(m | (1u << mant)), static_cast<int>(e) - 15 - mant);
      };
      out[0] = packed_float(v & 2047, 6), out[1] = packed_float((v >> 11) & 2047, 6), out[2] = packed_float(v >> 22, 5), out[3] = 1;
      channels = 3;
      return true;
    }
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      std::memcpy(out, p, 4);
      out[1] = out[2] = out[3] = 0;
      channels = 1;
      return true;
    case DXGI_FORMAT_R8_UNORM:
      out[0] = p[0] / 255.0f, out[1] = out[2] = out[3] = 0;
      channels = 1;
      return true;
    case DXGI_FORMAT_R8G8_UNORM:
      out[0] = p[0] / 255.0f, out[1] = p[1] / 255.0f, out[2] = out[3] = 0;
      channels = 2;
      return true;
    case DXGI_FORMAT_R16_FLOAT: {
      uint16_t h;
      std::memcpy(&h, p, 2);
      out[0] = half_to_float(h), out[1] = out[2] = out[3] = 0;
      channels = 1;
      return true;
    }
    default: return false;
  }
}

void save(const std::filesystem::path& file, const std::vector<uint8_t>& rgb, uint32_t w, uint32_t h) {
  const uint32_t row = (w * 3 + 3) & ~3u, image = row * h;
  uint8_t header[54] = {'B', 'M'};
  const auto put = [&](size_t at, uint32_t v) { std::memcpy(header + at, &v, 4); };
  put(2, 54 + image), put(10, 54), put(14, 40), put(18, w), put(22, h), put(34, image);
  header[26] = 1, header[28] = 24;
  std::vector<uint8_t> out(image, 0);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const uint8_t* from = rgb.data() + (uint64_t{h - 1 - y} * w + x) * 3;
      uint8_t* to = out.data() + uint64_t{y} * row + x * 3;
      to[0] = from[2], to[1] = from[1], to[2] = from[0];
    }
  }
  std::ofstream f(file, std::ios::binary);
  f.write(reinterpret_cast<const char*>(header), sizeof header);
  f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
}

}  // namespace

void set_target_region(float x0, float y0, float x1, float y1) {
  g_region[0] = x0, g_region[1] = y0, g_region[2] = x1, g_region[3] = y1;
}

void force_target_dumps(bool on, const std::string& dir, const std::string& only, bool pictures) {
  g_forced_dir = on ? dir : std::string();
  g_only = on ? only : std::string();
  g_pictures = !on || only.empty() || pictures;
  g_forced = on;
}

std::atomic<uint64_t> g_unmade{0};  // targets noted with no host texture since the last dump

void note_frame_target(ID3D12Resource* resource, DXGI_FORMAT view, const std::string& label) {
  if (!dump_wanted()) return;
  if (!resource) {
    g_unmade.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  std::lock_guard g(g_lock);
  for (const Target& t : g_targets) {
    if (t.resource.Get() == resource) return;
  }
  g_targets.push_back({resource, view, label});  // every one the frame binds (read back one at a time)
}

bool label_matches(const std::string& label, const std::string& only);

std::vector<std::tuple<ID3D12Resource*, DXGI_FORMAT, std::string>> noted_targets(const std::string& only) {
  std::vector<std::tuple<ID3D12Resource*, DXGI_FORMAT, std::string>> out;
  std::lock_guard g(g_lock);
  for (const Target& t : g_targets) {
    if (label_matches(t.label, only)) out.emplace_back(t.resource.Get(), t.view, t.label);
  }
  return out;
}

std::vector<Target> g_uavs;  // small UAV textures: read back with every dump

void note_uav_texture(ID3D12Resource* resource, DXGI_FORMAT format, const std::string& label) {
  if (!dump_wanted() || !resource) return;
  std::lock_guard g(g_lock);
  for (const Target& t : g_uavs) {
    if (t.resource.Get() == resource) return;
  }
  g_uavs.push_back({resource, format, label});
}

std::vector<Target> g_last;  // the last dump's targets (clear_dumped_targets)

bool label_matches(const std::string& label, const std::string& only) {
  if (only.empty()) return true;
  for (size_t at = 0; at <= only.size();) {
    const size_t end = std::min(only.find(',', at), only.size());
    const std::string part = only.substr(at, end - at);
    if (!part.empty() && label.find(part) != std::string::npos) return true;
    at = end + 1;
  }
  return false;
}

size_t clear_dumped_targets(const std::string& only) {
  present::HostGpu* gpu = present::host_gpu();
  std::vector<Target> targets;
  {
    std::lock_guard g(g_lock);
    targets = g_last;
  }
  if (!gpu || targets.empty()) return 0;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
    return 0;
  }
  // Their first subresource (the one a dump reads), each copied from one zeroed buffer by its
  // footprint: no full-size copy of every target beside it (run 180: near the video memory
  // budget, the copies were not made and the list of the one that was hung the GPU).
  struct Zeroing {
    ID3D12Resource* target;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  };
  std::vector<Zeroing> zeroing;
  UINT64 largest = 0;
  for (const Target& t : targets) {
    if (!label_matches(t.label, only)) continue;
    const D3D12_RESOURCE_DESC d = t.resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1) continue;
    Zeroing z{t.resource.Get(), {}};
    UINT64 total = 0;
    gpu->device->GetCopyableFootprints(&d, 0, 1, 0, &z.footprint, nullptr, nullptr, &total);
    if (total == UINT64_MAX || total == 0) continue;
    largest = std::max(largest, total);
    zeroing.push_back(z);
  }
  if (zeroing.empty()) return 0;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = largest;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> zero;  // zeroed by D3D12 (no CREATE_NOT_ZEROED)
  if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&zero)))) {
    logf("targets: no zeroed buffer of %llu bytes; the targets are not zeroed", static_cast<unsigned long long>(largest));
    return 0;
  }
  for (const Zeroing& z : zeroing) {
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = z.target;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    from.pResource = zero.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = z.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);  // both from COMMON (the lists leave targets so), promoted
  }
  if (FAILED(list->Close())) return 0;
  ID3D12CommandList* lists[] = {list.Get()};
  wait_tile_calls();  // the page table's mappings on the queue first
  gpu->wait(gpu->submit(1, lists));
  return zeroing.size();
}

void dump_frame_targets() {
  if (!dump_wanted()) return;
  std::vector<Target> targets;
  {
    std::lock_guard g(g_lock);
    targets.swap(g_targets);
    targets.insert(targets.end(), g_uavs.begin(), g_uavs.end());
    g_last = targets;
  }
  present::HostGpu* gpu = present::host_gpu();
  TitleProcess* proc = process();
  const uint64_t unmade = g_unmade.exchange(0, std::memory_order_relaxed);
  if (!gpu || !proc || targets.empty()) {
    logf("targets: none read back (%s; %llu targets named had no host texture)",
         !gpu ? "no GPU" : !proc ? "no title process" : "none noted", static_cast<unsigned long long>(unmade));
    return;
  }
  ComPtr<ID3D12CommandAllocator> allocator;
  if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))) {
    logf("targets: none read back (no command allocator)");
    return;
  }
  logf("targets: reading back the %zu render targets of the world frame", targets.size());
  int n = 0;
  for (const Target& t : targets) {
    ++n;
    if (!g_only.empty()) {  // comma-separated texts: a target whose label holds any of them
      bool match = false;
      for (size_t at = 0; at <= g_only.size() && !match;) {
        const size_t end = std::min(g_only.find(',', at), g_only.size());
        const std::string part = g_only.substr(at, end - at);
        match = !part.empty() && t.label.find(part) != std::string::npos;
        at = end + 1;
      }
      if (!match) continue;
    }
    const D3D12_RESOURCE_DESC d = t.resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count > 1) continue;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    gpu->device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = total;
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> back;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back))) ||
        FAILED(allocator->Reset()) ||
        FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
      continue;
    }
    D3D12_TEXTURE_COPY_LOCATION src{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = fp;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);  // from COMMON (the lists leave targets so), promoted
    if (FAILED(list->Close())) continue;
    ID3D12CommandList* lists[] = {list.Get()};
    wait_tile_calls();  // the page table's mappings on the queue first
    if (!gpu->wait_for(gpu->submit(1, lists), 5000)) {
      // Kept until the GPU is done with them, whenever that is.
      static std::vector<ComPtr<ID3D12Resource>> kept_back;
      static std::vector<ComPtr<ID3D12GraphicsCommandList>> kept_lists;
      kept_back.push_back(back);
      kept_lists.push_back(list);
      logf("targets: the GPU has not reached the readback in 5 s: the rest are not read");
      allocator.Detach();  // still in use by the GPU: not released
      return;
    }
    const uint8_t* p = nullptr;
    if (FAILED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) continue;
    const uint32_t w = static_cast<uint32_t>(d.Width), h = d.Height;
    // A texel's bytes as the copy holds them (the resource's format, its first plane), and the
    // view's format read only where its texel is that large.
    if (!w || rows != h || row_bytes % w) {
      logf("targets: %s: %ux%u f%d copied as %u rows of %llu bytes: not read", t.label.c_str(), w, h, static_cast<int>(d.Format), rows,
           static_cast<unsigned long long>(row_bytes));
      back->Unmap(0, nullptr);
      continue;
    }
    const uint32_t eb = static_cast<uint32_t>(row_bytes / w);
    const DXGI_FORMAT f = decoded_bytes(t.view) == eb ? t.view : decoded_bytes(d.Format) == eb ? d.Format : DXGI_FORMAT_UNKNOWN;
    std::vector<uint8_t> rgb(uint64_t{w} * h * 3);
    double sum[4] = {}, peak[4] = {};
    uint64_t lit = 0, nans = 0, infs = 0, negatives = 0;
    uint32_t channels = 4;
    const bool region = g_region[2] > g_region[0] && g_region[3] > g_region[1];
    const uint32_t rx0 = static_cast<uint32_t>(g_region[0] * w), ry0 = static_cast<uint32_t>(g_region[1] * h);
    const uint32_t rx1 = static_cast<uint32_t>(g_region[2] * w), ry1 = static_cast<uint32_t>(g_region[3] * h);
    double region_sum[4] = {}, region_lit = 0, region_pixels = 0, region_nans = 0;
    for (uint32_t y = 0; y < h; ++y) {
      const uint8_t* row = p + fp.Offset + uint64_t{y} * fp.Footprint.RowPitch;
      for (uint32_t x = 0; x < w; ++x) {
        float v[4] = {};
        const uint8_t* at = row + uint64_t{x} * eb;
        const bool in_region = region && x >= rx0 && x < rx1 && y >= ry0 && y < ry1;
        if (!texel(f, at, v, channels)) {
          for (uint32_t k = 0; k < 4 && k < eb; ++k) v[k] = at[k] / 255.0f;
          channels = std::min<uint32_t>(eb, 4);
        }
        // NaNs, infinities and negative colours are counted (texels with any in their colour
        // channels) and left out of the means and peaks: they poison blurs and the exposure.
        bool nan = false, inf = false, negative = false;
        for (uint32_t k = 0; k < channels && k < 3; ++k) {
          nan = nan || std::isnan(v[k]);
          inf = inf || std::isinf(v[k]);
          negative = negative || v[k] < 0.0f;
        }
        nans += nan, infs += inf, negatives += negative;
        for (float& c : v) {
          if (!std::isfinite(c)) c = 0.0f;
        }
        bool any = false;
        for (uint32_t k = 0; k < channels && k < 3; ++k) any = any || v[k] != 0.0f;
        lit += any;
        if (in_region) {
          region_pixels += 1, region_lit += any, region_nans += nan;
          for (int k = 0; k < 4; ++k) region_sum[k] += v[k];
        }
        for (int k = 0; k < 4; ++k) {
          sum[k] += v[k];
          peak[k] = std::max<double>(peak[k], v[k]);
        }
        uint8_t* o = rgb.data() + (uint64_t{y} * w + x) * 3;
        for (int k = 0; k < 3; ++k) {
          const float c = channels == 1 ? v[0] : (k < static_cast<int>(channels) ? v[k] : 0.0f);
          o[k] = static_cast<uint8_t>(std::clamp(c / (1.0f + std::max(c, 0.0f) * (f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1.0f : 0.0f)), 0.0f, 1.0f) * 255.0f);
        }
      }
    }
    // A dim float target (light, HDR: all under 0.25) is shown scaled to its own peak, square
    // rooted, so where its light lands can be seen (c / (1 + c) leaves values like 0.0002 black).
    const bool float_format = f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT ||
                              f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16_FLOAT ||
                              f == DXGI_FORMAT_R32_FLOAT;
    const double peak_rgb = std::max({peak[0], channels > 1 ? peak[1] : 0.0, channels > 2 ? peak[2] : 0.0});
    if (float_format && peak_rgb > 0 && peak_rgb < 0.25) {
      for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = p + fp.Offset + uint64_t{y} * fp.Footprint.RowPitch;
        for (uint32_t x = 0; x < w; ++x) {
          float v[4] = {};
          uint32_t ch = 4;
          texel(f, row + uint64_t{x} * eb, v, ch);
          uint8_t* o = rgb.data() + (uint64_t{y} * w + x) * 3;
          for (int k = 0; k < 3; ++k) {
            float c = ch == 1 ? v[0] : (k < static_cast<int>(ch) ? v[k] : 0.0f);
            if (!std::isfinite(c)) c = 0.0f;
            o[k] = static_cast<uint8_t>(std::sqrt(std::clamp(c / static_cast<float>(peak_rgb), 0.0f, 1.0f)) * 255.0f);
          }
        }
      }
      logf("targets: %s: dim, its image is scaled to its peak %.6f (square root)", t.label.c_str(), peak_rgb);
    }
    if ((t.label.rfind("UAV ", 0) == 0 || t.label.rfind("texture 0x", 0) == 0) && uint64_t{w} * h <= 512) {
      // A small texture shaders write (or the lab's `texture`): its raw values, a row a line (hex,
      // 4 bytes at a time, or bytes for elements under 4 bytes): bit masks read as they are.
      for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = p + fp.Offset + uint64_t{y} * fp.Footprint.RowPitch;
        std::string text;
        char one[16];
        for (uint32_t x = 0; x < w; ++x) {
          const uint8_t* at = row + uint64_t{x} * eb;
          if (eb >= 4) {
            for (uint32_t k = 0; k < eb; k += 4) {
              uint32_t word = 0;
              std::memcpy(&word, at + k, 4);
              std::snprintf(one, sizeof one, k ? ".%x" : " %x", word);
              text += one;
            }
          } else {
            for (uint32_t k = 0; k < eb; ++k) {
              std::snprintf(one, sizeof one, k ? ".%x" : " %x", at[k]);
              text += one;
            }
          }
        }
        logf("targets: %s row %u:%s", t.label.c_str(), y, text.c_str());
      }
    }
    if (uint64_t{w} * h <= 16) {
      // A tiny target (the exposure's 1x1 ones): its texels as values.
      std::string text;
      for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
          float v[4] = {};
          uint32_t ch = 4;
          if (!texel(f, p + fp.Offset + uint64_t{y} * fp.Footprint.RowPitch + uint64_t{x} * eb, v, ch)) continue;
          char one[96];
          std::snprintf(one, sizeof one, " (%g %g %g %g)", v[0], v[1], v[2], v[3]);
          text += one;
        }
      }
      logf("targets: %s values:%s", t.label.c_str(), text.c_str());
    }
    back->Unmap(0, nullptr);
    const double pixels = static_cast<double>(w) * h;
    char name[96];
    std::snprintf(name, sizeof name, "target-%02d-%ux%u-f%u.bmp", n, w, h, static_cast<unsigned>(t.view ? t.view : d.Format));
    const std::filesystem::path dir = g_forced_dir.empty() ? proc->logs_dir() : std::filesystem::path(g_forced_dir);
    if (g_pictures) save(dir / name, rgb, w, h);
    logf("targets: %s (%s): %.1f%% of pixels not black; means %.4f %.4f %.4f %.4f, peaks %.3f %.3f %.3f %.3f; NaN %llu, infinite %llu, "
         "negative %llu",
         name, t.label.c_str(), 100.0 * lit / pixels, sum[0] / pixels, sum[1] / pixels, sum[2] / pixels, sum[3] / pixels, peak[0], peak[1],
         peak[2], peak[3], static_cast<unsigned long long>(nans), static_cast<unsigned long long>(infs),
         static_cast<unsigned long long>(negatives));
    if (region && region_pixels > 0) {
      logf("targets: %s region %u,%u-%u,%u: %.1f%% not black; means %.4f %.4f %.4f %.4f; NaN %.0f", name, rx0, ry0, rx1, ry1,
           100.0 * region_lit / region_pixels, region_sum[0] / region_pixels, region_sum[1] / region_pixels, region_sum[2] / region_pixels,
           region_sum[3] / region_pixels, region_nans);
    }
  }
}

}  // namespace am::rt::d3d12x

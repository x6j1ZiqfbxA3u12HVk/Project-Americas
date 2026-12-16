// Textures the GPU writes and the title's CPU reads: copied back into their title memory behind the
// submissions that may write them (copy_back.h, docs/notes/gpu-written-textures.md).

#include "runtime/d3d12x/copy_back.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "core/text.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

// One subresource's copy: where it lands and its footprint there.
struct Sub {
  uint32_t index = 0;  // the host texture's subresource
  uint64_t address = 0, bytes = 0;  // its title memory
  D3D12_SUBRESOURCE_FOOTPRINT footprint{};
};

struct Kept {
  ComPtr<ID3D12Resource> texture;
  const void* console_resource = nullptr;
  bool cpu_reads = false;  // the title's CPU was given its address (copy_back_cpu_reads): copied
  bool lazy = false;  // memory in the lazy pool (tell)
  uint64_t address = 0, size = 0;
  bool shaders_write = false;
  bool planned = false;  // `subs` made (at the first copy: the device answers the footprints)
  bool told = false;     // the census line said
  D3D12_RESOURCE_DESC console{};
  std::vector<Sub> subs;
};

// Why a subresource is not copied.
enum Skip { kSkipRow, kSkipPlace, kSkipMemory, kSkipShape, kSkips };
constexpr const char* kSkipNames[kSkips] = {"a row of another size on the host", "not at a 512-byte place",
                                            "memory the GPU reaches through no buffer", "a shape not copied (depth, samples, levels)"};

struct State {
  std::mutex lock;
  std::unordered_map<ID3D12Resource*, Kept> kept;
  std::atomic<uint32_t> count{0};
  std::atomic<uint64_t> submissions{0}, copies{0}, bytes{0}, made{0};
  std::atomic<uint64_t> skipped[kSkips] = {};
  std::atomic<uint64_t> read_maps_linear{0}, read_maps_other{0};
  // Where the kept textures' memory lies (counted at each one's first copy): the committed pool's
  // pages or an allocation's window (RAM: the CPU sees the copy), lazy-pool pages (the copy lands
  // in their card copies, which the CPU does not see).
  std::atomic<uint64_t> in_ram{0}, in_lazy{0};
  // The console resources whose CPU address the title took (tex_cpu_address_of_q, a read Map), host
  // texture or not yet: the title takes a water target's address when it makes it, before its
  // first use makes the host texture.
  std::unordered_set<const void*> cpu_read;
  std::atomic<uint64_t> marks{0};
  // Every texture UAV view's texture by view number (copy_back_uav_view): a bind's UAV slots name
  // their view, not their texture.
  std::shared_mutex views_lock;
  std::unordered_map<uint32_t, ID3D12Resource*> uav_views;
  std::unordered_map<ID3D12Resource*, std::vector<uint32_t>> texture_views;  // uav_views the other way
  std::atomic<uint64_t> binds[kBindKinds] = {}, submissions_full{0};
  // Behind submissions with an untold bind: the kept textures copied because a live UAV slot holds
  // one of their views, and those left (none does).
  std::atomic<uint64_t> unknown_copied{0}, unknown_left{0};
};

State& state() {
  static State* const s = new State;
  return *s;
}

std::string shape(const D3D12_RESOURCE_DESC& d) {
  char t[128];
  std::snprintf(t, sizeof t, "%llux%u x%u, %u levels, format %u, flags 0x%x", static_cast<unsigned long long>(d.Width), d.Height,
                d.DepthOrArraySize, d.MipLevels, d.Format, d.Flags);
  return t;
}

// The copies of a kept texture: each subresource of the console's linear layout whose rows the host
// texture's footprint matches, landing at its place in title memory.
void plan(Kept& k, ID3D12Device* device) {
  k.planned = true;
  TextureLayout l;
  const D3D12_RESOURCE_DESC host = k.texture->GetDesc();
  State& s = state();
  if (!texture_layout(k.console, l) || l.planes != 1 || l.samples != 1 || l.thick || host.MipLevels != l.mips ||
      host.SampleDesc.Count != 1) {
    s.skipped[kSkipShape].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  k.size = l.size;
  for (uint32_t i = 0; i < l.subresources.size(); ++i) {
    const SubresourceLayout& c = l.subresources[i];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    device->GetCopyableFootprints(&host, i, 1, 0, &fp, &rows, &row_bytes, &total);
    if (total == UINT64_MAX || row_bytes != uint64_t{c.width_elements} * l.element_bytes || rows != c.rows || c.padded_rows != c.rows ||
        c.row_pitch < row_bytes || c.row_pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) {
      s.skipped[kSkipRow].fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    Sub sub;
    sub.index = i;
    sub.address = k.address + c.offset;
    sub.bytes = c.size;
    sub.footprint = fp.Footprint;
    sub.footprint.RowPitch = c.row_pitch;
    k.subs.push_back(sub);
  }
}

// The census line of a kept texture, at its first copy: what it is and where its memory lies.
void tell(Kept& k) {
  k.told = true;
  State& s = state();
  const uint64_t pages = k.size ? (k.size + 0xFFFF) / 0x10000 : 0;
  uint64_t lazy = 0, pool = 0, own = 0;
  if (pages && pages <= 4096) {
    std::vector<int64_t> codes(pages);
    mem::title_memory().gpu_pages_at(k.address & ~uint64_t{0xFFFF}, pages, codes.data());
    for (const int64_t c : codes) (c <= -2 ? lazy : c >= 0 ? pool : own)++;
  }
  (lazy ? s.in_lazy : s.in_ram).fetch_add(1, std::memory_order_relaxed);
  k.lazy = lazy != 0;
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
    logf("gpu: copied back: %s at 0x%s, %s in %zu subresources; its %llu pages: the committed pool's %llu, an allocation's own %llu, "
         "the lazy pool's %llu%s",
         shape(k.console).c_str(), hex(k.address).c_str(), format_bytes(k.size).c_str(), k.subs.size(), static_cast<unsigned long long>(pages),
         static_cast<unsigned long long>(pool), static_cast<unsigned long long>(own), static_cast<unsigned long long>(lazy),
         lazy ? " (the copy lands in their card copies: the CPU does not see it)" : "");
  }
}

}  // namespace

void copy_back_note(const void* console_resource, ID3D12Resource* texture, const D3D12_RESOURCE_DESC& console, uint64_t address) {
  if (!texture || !address || console.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || swizzle_mode_of(console) != 0) return;
  State& s = state();
  std::lock_guard g(s.lock);
  Kept& k = s.kept[texture];
  k = Kept{};
  k.texture = texture;
  k.console_resource = console_resource;
  k.cpu_reads = s.cpu_read.count(console_resource) != 0;
  k.address = address;
  k.console = console;
  k.shaders_write = (console.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
  s.count.store(static_cast<uint32_t>(s.kept.size()), std::memory_order_release);
  s.made.fetch_add(1, std::memory_order_relaxed);
}

void copy_back_forget(ID3D12Resource* texture) {
  State& s = state();
  if (!s.count.load(std::memory_order_acquire)) return;
  std::lock_guard g(s.lock);
  s.kept.erase(texture);
  s.count.store(static_cast<uint32_t>(s.kept.size()), std::memory_order_release);
}

void copy_back_forget_all() {
  State& s = state();
  {
    std::lock_guard g(s.lock);
    s.kept.clear();
    s.count.store(0, std::memory_order_release);
  }
  std::unique_lock g(s.views_lock);  // a reattach makes every view again
  s.uav_views.clear();
  s.texture_views.clear();
}

bool copy_back_any() { return state().count.load(std::memory_order_acquire) != 0; }

bool copy_back_record(const std::vector<const CopyBackWrites*>& written, CopyBackWork& work) {
  State& s = state();
  if (!s.count.load(std::memory_order_acquire)) return false;
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return false;
  // The kept textures to copy, and what the copies need alive until the GPU is past them.
  struct Copy {
    ComPtr<ID3D12Resource> texture;
    std::vector<Sub> subs;
  };
  std::vector<Copy> copies;
  bool unknown = false;
  std::vector<ID3D12Resource*> maybe;  // kept textures an untold bind may have written
  const auto take = [&](Kept& k) {  // (under s.lock)
    if (!k.planned) plan(k, gpu->device.Get());
    if (!k.told) tell(k);
    if (k.subs.empty() || !k.cpu_reads) return;
    for (const Copy& c : copies) {
      if (c.texture.Get() == k.texture.Get()) return;
    }
    copies.push_back({k.texture, k.subs});
  };
  {
    std::lock_guard g(s.lock);
    for (const CopyBackWrites* w : written) {
      if (!w) continue;
      unknown = unknown || w->unknown;
      for (ID3D12Resource* t : w->textures) {
        if (auto it = s.kept.find(t); it != s.kept.end()) take(it->second);
      }
    }
    if (unknown) {
      for (auto& [t, k] : s.kept) {
        if (k.shaders_write && k.cpu_reads && std::none_of(copies.begin(), copies.end(), [&](const Copy& c) { return c.texture.Get() == t; }))
          maybe.push_back(t);
      }
    }
  }
  // An untold bind's slots may hold any texture's UAV view, but a shader writes a texture only
  // through a slot made as a UAV from its view (a directly indexed texture slot is made as an SRV
  // unless a table made it a UAV: native_views.cpp scan_type), and the slots are made before this
  // (native_make_written). So of the kept textures shaders may write, those with such a slot now are
  // copied. (The native lock is taken with none of ours held: binds take ours under it.)
  if (unknown) {
    s.submissions_full.fetch_add(1, std::memory_order_relaxed);
    std::vector<std::pair<ID3D12Resource*, std::vector<uint32_t>>> views;
    {
      std::shared_lock g(s.views_lock);
      for (ID3D12Resource* t : maybe) {
        if (const auto it = s.texture_views.find(t); it != s.texture_views.end()) views.emplace_back(t, it->second);
      }
    }
    std::vector<ID3D12Resource*> held;
    for (const auto& [t, vs] : views) {
      if (std::any_of(vs.begin(), vs.end(), native_view_in_uav_slot)) held.push_back(t);
    }
    s.unknown_copied.fetch_add(held.size(), std::memory_order_relaxed);
    s.unknown_left.fetch_add(maybe.size() - held.size(), std::memory_order_relaxed);
    if (!held.empty()) {
      std::lock_guard g(s.lock);
      for (ID3D12Resource* t : held) {
        if (auto it = s.kept.find(t); it != s.kept.end()) take(it->second);
      }
    }
  }
  if (copies.empty()) return false;
  work.lease = take_host_allocator(gpu);
  if (!work.lease) return false;
  work.generation = gpu->generation;
  ID3D12CommandAllocator* a = work.lease->allocator.Get();
  work.list = take_host_list(gpu->generation);
  if (!work.list) {
    if (FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&work.list)))) {
      work.lease.drop();
      return false;
    }
  } else if (FAILED(work.list->Reset(a, nullptr))) {
    work.lease.drop();
    work.list.Reset();
    return false;
  }
  if (present::dred_enabled()) work.list->SetName(L"copy back: GPU-written textures into title memory");
  auto keep = std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();
  std::vector<D3D12_RESOURCE_BARRIER> to, back;
  for (const Copy& c : copies) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {c.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    to.push_back(b);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    back.push_back(b);
    keep->push_back(c.texture);
  }
  // The title's lists left every texture in COMMON (list.cpp states_to_common at their close).
  work.list->ResourceBarrier(static_cast<UINT>(to.size()), to.data());
  const int64_t gpu_timed = timing_begin(work.list.Get(), [] { return std::string("ours: copy-back of GPU-written textures"); });
  uint64_t done = 0, bytes = 0;
  for (const Copy& c : copies) {
    for (const Sub& sub : c.subs) {
      ID3D12Resource* buffer = nullptr;
      uint64_t offset = 0;
      if (!host_buffer_at(sub.address, sub.bytes, &buffer, &offset) || !buffer) {
        s.skipped[kSkipMemory].fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) {
        s.skipped[kSkipPlace].fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      keep->push_back(buffer);
      D3D12_TEXTURE_COPY_LOCATION from{}, into{};
      from.pResource = c.texture.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      from.SubresourceIndex = sub.index;
      into.pResource = buffer;
      into.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      into.PlacedFootprint.Offset = offset;
      into.PlacedFootprint.Footprint = sub.footprint;
      work.list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
      // Title memory changed, as by a texel copy: textures made from it are made again once this has
      // run; lazy-pool pages note the GPU's write.
      notify_title_write(sub.address, sub.bytes, true);
      lazy_pool_gpu_wrote(sub.address, sub.bytes);
      ++done;
      bytes += sub.bytes;
    }
  }
  timing_end(work.list.Get(), gpu_timed);
  work.list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
  if (FAILED(work.list->Close())) {
    work.lease.drop();
    give_host_list(std::move(work.list), work.generation);
    return false;
  }
  work.lease->keep.push_back(std::move(keep));  // alive until the allocator's reset, past these copies
  work.lease.closed();
  s.submissions.fetch_add(1, std::memory_order_relaxed);
  s.copies.fetch_add(done, std::memory_order_relaxed);
  s.bytes.fetch_add(bytes, std::memory_order_relaxed);
  return true;
}

void copy_back_submitted(CopyBackWork& work, uint64_t done) {
  if (!work.list) return;
  if (done) work.lease.submitted(done);
  else work.lease.drop();
  give_host_list(std::move(work.list), work.generation);
}

void copy_back_uav_view(uint32_t view, ID3D12Resource* texture) {
  if (!view || !texture) return;
  State& s = state();
  std::unique_lock g(s.views_lock);
  ID3D12Resource*& held = s.uav_views[view];
  if (held == texture) return;
  if (held) std::erase(s.texture_views[held], view);
  held = texture;
  s.texture_views[texture].push_back(view);
}

void copy_back_view_released(uint32_t view) {
  State& s = state();
  std::unique_lock g(s.views_lock);
  const auto it = s.uav_views.find(view);
  if (it == s.uav_views.end()) return;
  if (const auto t = s.texture_views.find(it->second); t != s.texture_views.end()) {
    std::erase(t->second, view);
    if (t->second.empty()) s.texture_views.erase(t);
  }
  s.uav_views.erase(it);
}

ID3D12Resource* copy_back_view_texture(uint32_t view) {
  State& s = state();
  std::shared_lock g(s.views_lock);
  const auto it = s.uav_views.find(view);
  return it == s.uav_views.end() ? nullptr : it->second;
}

void copy_back_count_bind(CopyBackBind why) { state().binds[why].fetch_add(1, std::memory_order_relaxed); }

void copy_back_cpu_reads(const void* console_resource) {
  if (!console_resource) return;
  State& s = state();
  s.marks.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard g(s.lock);
  if (!s.cpu_read.insert(console_resource).second) return;
  for (auto& [t, k] : s.kept) {
    if (k.console_resource == console_resource) k.cpu_reads = true;
  }
}

void copy_back_forget_resource(const void* console_resource) {
  State& s = state();
  std::lock_guard g(s.lock);
  s.cpu_read.erase(console_resource);
}

void copy_back_read_map(const void* console_resource, const D3D12_RESOURCE_DESC& console, uint64_t address) {
  State& s = state();
  if (swizzle_mode_of(console) == 0) {
    s.read_maps_linear.fetch_add(1, std::memory_order_relaxed);
    copy_back_cpu_reads(console_resource);
    return;
  }
  s.read_maps_other.fetch_add(1, std::memory_order_relaxed);
  static std::mutex told_lock;
  static std::set<std::string> told;
  const std::string what = shape(console) + ", mode " + std::to_string(swizzle_mode_of(console));
  std::lock_guard g(told_lock);
  if (told.size() < 32 && told.insert(what).second) {
    logf("gpu: the title Maps a GPU-written texture to read it in a swizzled layout (no copy fills it): %s at 0x%s", what.c_str(),
         hex(address).c_str());
  }
}

std::string copy_back_report() {
  State& s = state();
  char t[512];
  std::snprintf(t, sizeof t,
                "copied back: %u textures kept (%llu made; at their first copy, memory in RAM %llu, in the lazy pool %llu), %llu copies "
                "(%s) behind %llu submissions",
                s.count.load(), static_cast<unsigned long long>(s.made.load()), static_cast<unsigned long long>(s.in_ram.load()),
                static_cast<unsigned long long>(s.in_lazy.load()), static_cast<unsigned long long>(s.copies.load()),
                format_bytes(s.bytes.load()).c_str(), static_cast<unsigned long long>(s.submissions.load()));
  std::string out = t;
  {
    uint32_t read = 0;
    size_t asked = 0;
    std::lock_guard g(s.lock);
    for (const auto& [tex, k] : s.kept) read += k.cpu_reads;
    asked = s.cpu_read.size();
    std::snprintf(t, sizeof t, " (the CPU reads %u of them: the title took their CPU addresses; resources alive whose address it took %zu, "
                  "asked %llu times)", read, asked, static_cast<unsigned long long>(s.marks.load()));
    out += t;
  }
  out += "; not copied:";
  for (int k = 0; k < kSkips; ++k) out += std::string(k ? ", " : " ") + kSkipNames[k] + " " + std::to_string(s.skipped[k].load());
  std::snprintf(t, sizeof t, "; the title's read Maps of GPU-written textures: linear %llu, swizzled %llu",
                static_cast<unsigned long long>(s.read_maps_linear.load()), static_cast<unsigned long long>(s.read_maps_other.load()));
  out += t;
  const uint64_t untold = s.binds[kBindHeapIndexed] + s.binds[kBindUnbounded] + s.binds[kBindNotMade] + s.binds[kBindDeferred];
  std::snprintf(t, sizeof t, "; binds' UAV slots told %llu, not told %llu (a heap indexed directly %llu, an unbounded UAV range %llu, a slot not made as a UAV %llu, "
                "a slot left to the scan %llu; submissions with one: %llu; their textures shaders may write copied as a live UAV slot holds a view of them %llu, "
                "left %llu)",
                static_cast<unsigned long long>(s.binds[kBindTold].load()), static_cast<unsigned long long>(untold),
                static_cast<unsigned long long>(s.binds[kBindHeapIndexed].load()), static_cast<unsigned long long>(s.binds[kBindUnbounded].load()),
                static_cast<unsigned long long>(s.binds[kBindNotMade].load()), static_cast<unsigned long long>(s.binds[kBindDeferred].load()),
                static_cast<unsigned long long>(s.submissions_full.load()), static_cast<unsigned long long>(s.unknown_copied.load()),
                static_cast<unsigned long long>(s.unknown_left.load()));
  return out + t;
}

}  // namespace am::rt::d3d12x

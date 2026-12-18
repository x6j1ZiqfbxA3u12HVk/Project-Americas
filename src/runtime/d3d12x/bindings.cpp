#include "runtime/d3d12x/bindings_internal.h"
#include "runtime/d3d12x/cpu_timing.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/memory/title_memory.h"
#include "runtime/present/removal_watch.h"

#include <bit>
#include <chrono>
#include <fstream>

namespace am::rt::d3d12x {

namespace binding {

// RDNA 2's sampler descriptor to D3D12's.
D3D12_SAMPLER_DESC sampler_from(const uint32_t w[4], bool& compare) {
  static const D3D12_TEXTURE_ADDRESS_MODE kModes[8] = {
      D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
  D3D12_SAMPLER_DESC d{};
  d.AddressU = kModes[w[0] & 7];
  d.AddressV = kModes[(w[0] >> 3) & 7];
  d.AddressW = kModes[(w[0] >> 6) & 7];
  const uint32_t aniso = (w[0] >> 9) & 7, func = (w[0] >> 12) & 7;
  compare = func != 0;
  const uint32_t mag = (w[2] >> 20) & 3, min = (w[2] >> 22) & 3, mip = (w[2] >> 26) & 3;
  const bool anisotropic = mag >= 2 || min >= 2;
  if (anisotropic && aniso) {
    d.Filter = compare ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
    d.MaxAnisotropy = 1u << std::min<uint32_t>(aniso, 4);
  } else {
    const bool lin_mag = (mag & 1) != 0, lin_min = (min & 1) != 0, lin_mip = mip == 2;
    const int f = (lin_min ? 0x10 : 0) | (lin_mag ? 0x4 : 0) | (lin_mip ? 0x1 : 0);
    d.Filter = static_cast<D3D12_FILTER>(f | (compare ? 0x80 : 0));
    d.MaxAnisotropy = 1;
  }
  d.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(func + 1);  // the same order, D3D12's from 1
  d.MinLOD = static_cast<float>(w[1] & 0xFFF) / 256.0f;
  d.MaxLOD = static_cast<float>((w[1] >> 12) & 0xFFF) / 256.0f;
  if (mip == 0) d.MaxLOD = d.MinLOD;  // no mipmapping: the base level
  const int32_t bias = static_cast<int32_t>((w[2] & 0x3FFF) << 18) >> 18;  // s6.8 in 14 bits
  d.MipLODBias = static_cast<float>(bias) / 256.0f;
  const uint32_t border = w[3] >> 30;
  const float black_opaque[4] = {0, 0, 0, 1}, black[4] = {0, 0, 0, 0}, white[4] = {1, 1, 1, 1};
  std::memcpy(d.BorderColor, border == 0 ? black_opaque : border == 2 ? white : black, sizeof d.BorderColor);
  return d;
}

uint64_t Bindings::version_without() const { return table_version ? table_version + 1 : 0; }

void Bindings::note_gone(uint64_t address, uint8_t cause) {
  ++drops_by[cause];
  if (!address) return;
  const uint64_t now = GetTickCount64();
  if (gone_at.size() > 65536) std::erase_if(gone_at, [now](const auto& g) { return now - g.second.tick >= kProtectMs; });
  gone_at[address] = {now, cause};
}

void Bindings::note_made(uint64_t address) {
  const auto it = gone_at.find(address);
  if (it == gone_at.end()) return;
  if (GetTickCount64() - it->second.tick < kProtectMs) ++refaults_by[it->second.cause];
  gone_at.erase(it);
}

namespace {

// The 64 KiB blocks [first, last] a texture's memory touches (one for a texture of no bytes).
std::pair<uint64_t, uint64_t> blocks_of(const Texture& t, uint32_t shift) {
  return {t.address >> shift, (t.address + std::max<uint64_t>(t.size, 1) - 1) >> shift};
}

}  // namespace

void Bindings::push_texture(Texture&& t) {
  const uint32_t k = static_cast<uint32_t>(textures.size());
  by_address.emplace(t.address, k);
  by_view[t.view] = k;
  for (const Texture::SharedView& v : t.shared) by_view[v.view] = k;
  const auto [first, last] = blocks_of(t, kBlockShift);
  for (uint64_t b = first; b <= last; ++b) by_block[b].push_back({t.address, t.address + t.size, k});
  t.index = k;
  t.listed = false;
  t.dirty_list = &dirty_textures;
  if (t.dirty) t.list_dirty();
  textures.push_back(std::move(t));
}

void Bindings::erase_texture(size_t k) {
  const auto unindex = [this](size_t at) {
    const Texture& t = textures[at];
    for (auto [it, end] = by_address.equal_range(t.address); it != end; ++it) {
      if (it->second == at) {
        by_address.erase(it);
        break;
      }
    }
    if (const auto v = by_view.find(t.view); v != by_view.end() && v->second == at) by_view.erase(v);
    for (const Texture::SharedView& sv : t.shared) {
      if (const auto v = by_view.find(sv.view); v != by_view.end() && v->second == at) by_view.erase(v);
    }
    const auto [first, last] = blocks_of(t, kBlockShift);
    for (uint64_t b = first; b <= last; ++b) {
      const auto it = by_block.find(b);
      if (it == by_block.end()) continue;
      std::vector<BlockEntry>& entries = it->second;
      for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].index != at) continue;
        entries[i] = entries.back();
        entries.pop_back();
        break;
      }
      if (entries.empty()) by_block.erase(it);
    }
  };
  unindex(k);
  const size_t last = textures.size() - 1;
  if (k != last) {
    const Texture& moved = textures[last];
    for (auto [it, end] = by_address.equal_range(moved.address); it != end; ++it) {
      if (it->second == last) {
        it->second = static_cast<uint32_t>(k);
        break;
      }
    }
    if (const auto v = by_view.find(moved.view); v != by_view.end() && v->second == last) v->second = static_cast<uint32_t>(k);
    for (const Texture::SharedView& sv : moved.shared) {
      if (const auto v = by_view.find(sv.view); v != by_view.end() && v->second == last) v->second = static_cast<uint32_t>(k);
    }
    const auto [first, last_block] = blocks_of(moved, kBlockShift);
    for (uint64_t b = first; b <= last_block; ++b) {
      const auto it = by_block.find(b);
      if (it == by_block.end()) continue;
      for (BlockEntry& e : it->second) {
        if (e.index == last) {
          e.index = static_cast<uint32_t>(k);
          break;
        }
      }
    }
    textures[k] = std::move(textures[last]);
    textures[k].index = static_cast<uint32_t>(k);
    if (textures[k].listed) dirty_textures.push_back(static_cast<uint32_t>(k));  // (its entry at `last` goes stale)
  }
  textures.pop_back();
}

void Bindings::clear_textures() {
  textures.clear();
  dirty_textures.clear();
  by_address.clear();
  by_view.clear();
  by_block.clear();
}

void Bindings::erase_image_of(const Texture& t) {
  if (const shader::ImageBinding* it = images.find(t.words); it && it->srv == t.view) {
    images.erase(it);
  } else {
    const uint32_t view = t.view;
    images.erase_if([view](const shader::ImageBinding& i) { return i.srv == view; });
  }
  for (const Texture::SharedView& v : t.shared) {
    if (const shader::ImageBinding* it = images.find(v.words); it && it->srv == v.view) images.erase(it);
  }
}

uint32_t named_slots(const Texture& t) {
  uint32_t n = native_view_refs(t.view);
  for (const Texture::SharedView& v : t.shared) n += native_view_refs(v.view);
  return n;
}

uint32_t first_read_level(const Texture& t) {
  const uint32_t mips = std::max<uint32_t>(t.desc.MipLevels, 1);
  uint32_t first = tsharp_first_level(t.words, mips);
  for (const Texture::SharedView& v : t.shared) first = std::min(first, tsharp_first_level(v.words, mips));
  return first;
}

std::string Bindings::drop_line() const {
  std::string text;
  for (int k = 0; k < kDropCauses; ++k) {
    if (!drops_by[k] && !(k == kDropReleased && released_kept_count)) continue;
    text += (text.empty() ? "" : ", ") + std::string(kDropNames[k]) + " " + std::to_string(drops_by[k]);
    if (k == kDropReleased) {
      text += " (" + format_bytes(released_bytes) + "; kept " + std::to_string(released_kept_count) + ", named again " +
              std::to_string(released_renamed) + ", dropped unnamed after " + std::to_string(kReleasedKeepMs / 1000) + " s " +
              std::to_string(released_expired) + ")";
    }
    if (k <= kDropReleased) text += " (" + std::to_string(refaults_by[k]) + " made again within " + std::to_string(kProtectMs / 1000) + " s)";
  }
  return text.empty() ? "none" : text;
}

bool Bindings::start() {
  started = true;
  if (!make_device_objects()) return false;
  usable = true;
  present::on_gpu_reattach(10, &forget_bindings);
  return true;
}

bool Bindings::make_device_objects() {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return false;
  device = gpu->device;
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&samplers)))) return false;
  sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  return true;
}

void Bindings::forget() {
  samplers.Reset();
  sampler_slots.clear();
  next_sampler = 0;
  sampler_bindings.clear();
  images.clear();
  clear_textures();
  target_copies.clear();
  host_views.clear();
  table.Reset();
  upload.Reset();
  readback.Reset();
  header_upload.Reset();
  outgrown.clear();
  outgrown_emptied = 0;
  zeros.Reset();
  table_bytes = 0;
  misses_at = misses_capacity = 0;
  readback_state = Readback::idle;
  readback_fence = 0;
  readback_list = nullptr;
  fb_ring.Reset();
  fb_ring_cpu = nullptr;
  fb_readback.Reset();
  fb_guarded.clear();  // the new buffer starts at zero
  fb_state = Readback::idle;
  fb_list = nullptr;
  fb_fence = 0;
  retired.clear();
  upload_pool.clear();
  upload_pool_bytes = 0;
  upload_ring = {};
  version_uploads.clear();
  version_done = table_version;
  evicted.clear();
  let_go.clear();  // the lost device's objects
  gone_at.clear();
  upload_lists.clear();
  held_gpu_writes.clear();
  table_dirty = true;
  recording = nullptr;
  device.Reset();
  g_table_address.store(0, std::memory_order_release);
  usable = false;
  lost = true;
  ++generation;
}

void Bindings::renew() {
  lost = false;
  usable = make_device_objects();
  logf("bindings: %s on the new device (textures come back as shaders ask for them)", usable ? "made again" : "NOT made again");
}

ComPtr<ID3D12Resource> Bindings::buffer(uint64_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                              bool fresh) {
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = type;
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                         D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
  ComPtr<ID3D12Resource> r;
  const HRESULT made = device->CreateCommittedResource(&hp, fresh ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : D3D12_HEAP_FLAG_NONE, &bd,
                                                       state, nullptr, IID_PPV_ARGS(&r));
  if (r) {
    ledger_track(type == D3D12_HEAP_TYPE_UPLOAD ? MemoryKind::Upload : type == D3D12_HEAP_TYPE_READBACK ? MemoryKind::Readback : MemoryKind::Buffer,
                 r.Get(), 0, 0, "bindings");
  }
  if (!r) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: no %s buffer of %s for the bindings (0x%08lx; the device's removed reason 0x%08lx)",
           type == D3D12_HEAP_TYPE_UPLOAD ? "upload" : "GPU", format_bytes(size).c_str(), static_cast<unsigned long>(made),
           static_cast<unsigned long>(device->GetDeviceRemovedReason()));
    }
  }
  if (r) r->SetName(type == D3D12_HEAP_TYPE_UPLOAD ? L"bindings upload" : type == D3D12_HEAP_TYPE_READBACK ? L"bindings readback" : L"bindings table");
  return r;
}

void Bindings::add_sampler(const uint32_t w[4]) {
  for (const auto& s : sampler_bindings) {
    if (std::equal(s.words, s.words + 4, w)) return;
  }
  bool compare = false;
  const D3D12_SAMPLER_DESC d = sampler_from(w, compare);
  // S#s whose host samplers are the same share one heap slot (the title's S# words differ in
  // fields the host does not take; one slot each filled the 2,048-slot heap, and every sample
  // through an S# not added after that read zeros: the final upscale's input among them).
  uint32_t index = UINT32_MAX;
  for (const auto& [desc, slot] : sampler_slots) {
    if (std::memcmp(&desc, &d, sizeof d) == 0) {
      index = slot;
      break;
    }
  }
  if (index == UINT32_MAX) {
    if (next_sampler >= 2048) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu: the sampler heap is full (2,048 distinct samplers): an S# not added");
      return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = samplers->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{next_sampler} * sampler_step;
    device->CreateSampler(&d, h);
    present::check_removed(device, "CreateSampler", [&] { return present::describe_sampler(d); });
    index = next_sampler++;
    sampler_slots.emplace_back(d, index);
  }
  shader::SamplerBinding b;
  std::copy(w, w + 4, b.words);
  b.index = index;
  b.flags = compare ? shader::kSamplerCompare : 0u;
  sampler_bindings.push_back(b);
  table_dirty = true;
}

void Bindings::report_not_made() {
  const uint64_t now = GetTickCount64();
  if (not_made.empty() || now - not_made_logged_at < 5000 || not_made_lines >= 40) return;
  not_made_logged_at = now;
  ++not_made_lines;
  static const char* const kTypes[16] = {"buffer", "?1", "?2", "?3", "?4", "?5", "?6", "?7",
                                         "1D", "2D", "3D", "cube", "1D array", "2D array", "2D MSAA", "2D MSAA array"};
  std::map<std::string, std::pair<uint64_t, uint64_t>> kinds;  // kind -> (distinct T#s, times missed)
  for (const auto& [w, n] : not_made) {
    const uint32_t type = w[3] >> 28, base = (w[3] >> 12) & 15;
    const uint32_t slices = (w[4] & 0x1FFF) + 1;
    const std::string kind = std::string(kTypes[type]) + (base ? ", from mip " + std::to_string(base) : "") +
                             (type != 10 && slices > 1 ? ", " + std::to_string(slices) + " slices" : "");
    auto& k = kinds[kind];
    ++k.first;
    k.second += n;
  }
  std::string text;
  for (const auto& [kind, c] : kinds) text += " [" + kind + ": " + std::to_string(c.first) + " T#s, missed " + std::to_string(c.second) + "x]";
  logf("gpu: textures shaders read but we never made (they read zeros), %zu T#s:%s", not_made.size(), text.c_str());
  // The most missed, decoded.
  std::vector<std::pair<uint64_t, const std::array<uint32_t, 8>*>> most;
  for (const auto& [w, n] : not_made) most.push_back({n, &w});
  std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t k = 0; k < most.size() && k < (not_made_lines <= 2 ? 24u : 8u); ++k) {
    const auto& w = *most[k].second;
    const uint64_t address = (uint64_t{w[0]} | (uint64_t{w[1] & 0xFF} << 32)) << 8;
    logf("gpu:   not made: %s %ux%u x%u, format %u, mips %u-%u, mode %u, at 0x%llx: missed %llux (T# %08x %08x %08x %08x %08x %08x %08x %08x)",
         kTypes[w[3] >> 28], ((((w[2] & 0x3FFF) << 2) | (w[1] >> 30)) + 1), ((w[2] >> 14) & 0xFFFF) + 1, (w[4] & 0x1FFF) + 1,
         (w[1] >> 20) & 0x1FF, (w[3] >> 12) & 15, (w[3] >> 16) & 15, (w[3] >> 20) & 31, static_cast<unsigned long long>(address),
         static_cast<unsigned long long>(most[k].first), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  }
}

void Bindings::take_misses() {
  if (readback_state != Readback::in_flight || !present::host_gpu()->done(readback_fence)) return;
  readback_state = Readback::idle;
  const uint8_t* p = nullptr;
  if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) return;
  uint32_t written = 0;
  std::memcpy(&written, p + 24, 4);
  written = std::min(written, misses_capacity);
  static std::atomic<int> unknown_images{0};
  for (uint32_t k = 0; k < written; ++k) {
    uint32_t r[12];
    std::memcpy(r, p + 32 + size_t{k} * 48, sizeof r);
    // An all-zero T# is the console's null texture (reads give zero, as ours do): not a miss.
    const bool null_image = r[0] == 1 && !(r[4] | r[5] | r[6] | r[7] | r[8] | r[9] | r[10] | r[11]);
    if (r[0] == 2) add_sampler(r + 4);
    else if (null_image) {
    } else if (r[0] == 1 && add_from_descriptor(r + 4)) {
    } else if (r[0] == 1) {
      if (unknown_images.fetch_add(1) < 8) {
        logf("gpu: a shader used a texture we did not make (T# %08x %08x %08x %08x %08x %08x %08x %08x)", r[4], r[5], r[6], r[7],
             r[8], r[9], r[10], r[11]);
      }
      std::array<uint32_t, 8> key;
      std::copy(r + 4, r + 12, key.begin());
      ++not_made[key];
    }
  }
  report_not_made();
  D3D12_RANGE none{0, 0};
  readback->Unmap(0, &none);
}

// Buffer bytes handed to the release thread and not yet released (the memory line).
std::atomic<int64_t> g_release_queued_bytes{0};

void Bindings::release_later(std::vector<ComPtr<ID3D12Resource>>&& dead) {
  if (dead.empty()) return;
  static std::mutex lock;
  static std::condition_variable wake;
  static std::vector<ComPtr<ID3D12Resource>> queue;
  static std::once_flag started;
  std::call_once(started, [] {
    std::thread([] {
      // Normal priority: below it, with every core busy at the world's entry, its releases waited
      // (run 55: 2.1 GiB) while the video memory was past its budget.
      for (;;) {
        std::vector<ComPtr<ID3D12Resource>> now;
        {
          std::unique_lock g(lock);
          wake.wait(g, [] { return !queue.empty(); });
          now.swap(queue);
        }
        uint64_t bytes = 0;
        for (const auto& r : now) bytes += r ? r->GetDesc().Width * (r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : 0) : 0;
        now.clear();  // the releases, off the submitting thread
        g_release_queued_bytes -= static_cast<int64_t>(bytes);
      }
    }).detach();
  });
  {
    std::lock_guard g(lock);
    for (auto& r : dead) {
      if (r && r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) g_release_queued_bytes += static_cast<int64_t>(r->GetDesc().Width);
      queue.push_back(std::move(r));
    }
  }
  wake.notify_one();
}

namespace {
std::mutex g_later_lock;
std::vector<std::pair<uint64_t, std::shared_ptr<void>>> g_later_new;  // drop epoch, the object (reclaim takes them)
std::atomic<uint64_t> g_later_count{0};
}  // namespace

void Bindings::reclaim() {
  present::HostGpu* gpu = present::host_gpu();
  uint64_t c0 = cpu_timing_start();
  std::vector<ComPtr<ID3D12Resource>> dead;
  std::vector<uint32_t> free_views;  // given back together below: one hold of the memory's lock
  std::erase_if(retired, [this, gpu, &dead, &free_views](Retired& r) {
    if (r.fence == kPending || !gpu->done(r.fence)) return false;
    free_views.insert(free_views.end(), r.views.begin(), r.views.end());  // (no native heap copies helper slots)
    if (r.ring) {
      r.resource.Reset();  // placed: no memory of its own
      ring_done(*r.ring, r.ring_heap.Get(), r.ring_end);
      return true;
    }
    recycle(r.resource);
    if (r.resource) dead.push_back(std::move(r.resource));  // not kept for reuse: released on its own thread
    return true;
  });
  release_unused_view_slots(free_views.data(), free_views.size());
  std::erase_if(version_uploads, [this, gpu](const VersionUpload& v) {
    if (v.fence == kPending || !gpu->done(v.fence)) return false;
    version_done = std::max(version_done, v.version);
    return true;
  });
  cpu_timing_stop(kCpuReclaimRetired, c0);
  c0 = cpu_timing_start();
  const uint64_t oldest_held = oldest_held_list_epoch();
  uint64_t signalled = 0;
  // Native heaps: the views of every drop not yet seen are given to the native heaps first,
  // then one mark for all of them, so a drop of several entries (a target's views, a depth
  // texture and its twin: the resource in one, views in others) has its resource kept until the
  // copies of all its views are null. Asked one by one, a pass could take some views between
  // them and the resource go before the rest of its views' copies.
  {
    bool fresh = false;
    for (Evicted& e : evicted) {
      if (e.native_epoch != UINT64_MAX) continue;
      if (e.view) native_view_slot_released(e.view);
      fresh = true;
    }
    if (fresh) {
      const uint64_t mark = native_release_mark();
      for (Evicted& e : evicted) {
        if (e.native_epoch == UINT64_MAX) e.native_epoch = mark;
      }
    }
  }
  // One pass, in order (erased one by one, each a move of the rest: thousands drop at the world's
  // load and in a dense flight).
  std::erase_if(evicted, [&](Evicted& e) {
    // The title's textures (their view made again, or dropped) are reached only through the binding
    // table: once the GPU has run a table version without one, no work it runs later finds it
    // (upkeeps run in submission order, so tables only move forward), and the fence covers the
    // work in flight. Render targets and their copies are also named by lists directly (copies):
    // those wait 3 frames and for held lists recorded before the drop as well. (Waiting 3 frames
    // for every texture held ~12,000 dropped ones at the world load, frames seconds apart there,
    // and ran the process into its memory cap.)
    const bool by_table_only = e.why == 1 || e.why == 2;
    // No frame wait for those: at the world load frames are seconds apart, and a 2-frame wait
    // (tried 2026-12-02) kept ~600 MiB "on its way out" while the budget refused new textures
    // (it counts what is leaving) and video memory spilled into shared memory until the run's
    // commit cap (run 1202-2243). The lost devices it was meant for were 868f80d5 running past
    // the GPU timeout (5 s a call), not releases. Never a wait for held lists without bound
    // either (run 1202-2046: 3.7 GiB never freed, the driver hung).
    const bool unnamed = by_table_only || (frames >= e.frame + 3 && oldest_held > e.epoch);
    // Native heaps: lifted programs reach a texture through host heap slots copied
    // from its view, not the binding table, and those stayed until the release: lists recorded
    // after the drop still copied its view, ran after the fence and read freed memory (run 16:
    // the device hung, a page fault owned by no allocation, in an instanced draw). So its copies
    // are made null as soon as it is dropped, and the fence is signalled only once the heaps have
    // them null (a later release epoch): work submitted after it reads null views.
    const bool copies_null = e.native_epoch == UINT64_MAX || native_release_epoch() > e.native_epoch;
    if (!e.fence && version_done >= e.version && unnamed && copies_null) {
      if (!signalled) signalled = gpu->signal();  // one fence for all that go now
      e.fence = signalled;
    }
    if (!e.fence || !gpu->done(e.fence)) return false;
    if (e.view) release_view_slot(e.view);
    if (e.resource) dead.push_back(std::move(e.resource));
    return true;
  });
  cpu_timing_stop(kCpuReclaimEvicted, c0);
  c0 = cpu_timing_start();
  // Objects let go by their owners: the same wait for held lists, then the GPU.
  {
    std::vector<std::pair<uint64_t, std::shared_ptr<void>>> fresh;
    {
      std::lock_guard g(g_later_lock);
      fresh.swap(g_later_new);
    }
    for (auto& [epoch, keep] : fresh) let_go.push_back({epoch, 0, std::move(keep)});
  }
  std::erase_if(let_go, [&](Later& l) {
    if (!l.fence && oldest_held > l.epoch) {
      if (!signalled) signalled = gpu->signal();
      l.fence = signalled;
    }
    return l.fence && gpu->done(l.fence);
  });
  cpu_timing_stop(kCpuReclaimLetGo, c0);
  c0 = cpu_timing_start();
  trim_pools_under_pressure(dead);
  cpu_timing_stop(kCpuReclaimTrim, c0);
  static size_t told = 64;
  if (retired.size() >= told) {
    uint64_t bytes = 0, pending = 0;
    for (const Retired& r : retired) {
      bytes += r.resource ? r.resource->GetDesc().Width : 0;
      pending += r.fence == kPending;
    }
    logf("bindings: %zu buffers waiting for the GPU (%llu MiB, %llu not yet submitted)", retired.size(),
         static_cast<unsigned long long>(bytes >> 20), static_cast<unsigned long long>(pending));
    told *= 2;
  }
  release_later(std::move(dead));
}

ID3D12GraphicsCommandList* Bindings::begin_upkeep() {
  if (!usable) return nullptr;
  present::HostGpu* gpu = present::host_gpu();
  UploadList* u = nullptr;
  for (UploadList& c : upload_lists) {
    if (c.fence != kPending && gpu->done(c.fence)) {
      u = &c;
      break;
    }
  }
  if (u) {
    if (FAILED(u->allocator->Reset()) || FAILED(u->list->Reset(u->allocator.Get(), nullptr))) return nullptr;
  } else {
    UploadList c;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c.allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.allocator.Get(), nullptr, IID_PPV_ARGS(&c.list)))) {
      return nullptr;
    }
    c.list->SetName(L"upkeep: page table, texture uploads, bindings");
    upload_lists.push_back(std::move(c));
    u = &upload_lists.back();
  }
  u->fence = kPending;
  return u->list.Get();
}

ID3D12CommandList* Bindings::end_upkeep(ID3D12GraphicsCommandList* list) {
  UploadList* u = nullptr;
  for (UploadList& c : upload_lists) {
    if (c.list.Get() == list) u = &c;
  }
  if (!u) return nullptr;
  const bool traced = frame_traced();
  const bool timed = cpu_timing_start() != 0;  // AMERICAS_CPU_TIMING: the phases below
  LARGE_INTEGER t[5] = {};
  if (traced || timed) QueryPerformanceCounter(&t[0]);
  reclaim();
  if (traced || timed) QueryPerformanceCounter(&t[1]);
  apply_title_writes();
  if (traced || timed) QueryPerformanceCounter(&t[2]);
  take_cpu_writes();
  if (traced || timed) QueryPerformanceCounter(&t[3]);
  recording = list;
  const int64_t gpu_timed = timing_begin(list, [] { return std::string("ours: upkeep uploads and readbacks"); });
  // Levels on demand: a texture about to be uploaded whose title memory now holds a larger level
  // than its copy has memory for (the title streams a texture's levels in, the smallest first)
  // gets their memory in place (map_more_levels: a heap of its own and a tile mapping, on every
  // core) and a view from its new first level; its old view goes as a dropped texture's does (its
  // host copies made null, then made again from the new view, the slot released after the GPU).
  // Dropped and made again whole instead, ~290 textures a world frame were made and uploaded anew
  // (run 54). Before the uploads, which keep pointers into `textures`.
  LARGE_INTEGER g0{}, g1{};
  if (timed) QueryPerformanceCounter(&g0);
  // The textures to upload, found in one walk for the levels' growth and the uploads below (each
  // walked all ~64,000 world textures, 3-4 walks a submission with the live pick's; run 106).
  std::vector<uint32_t> dirty;
  const auto find_dirty = [&] {
    const uint64_t walked = cpu_timing_start();
    // From the list of marked ones (Texture::list_dirty), in index order as the walk over all of
    // them gave; the ones clean again leave it.
    dirty.clear();
    std::sort(dirty_textures.begin(), dirty_textures.end());
    dirty_textures.erase(std::unique(dirty_textures.begin(), dirty_textures.end()), dirty_textures.end());
    size_t kept = 0;
    for (const uint32_t k : dirty_textures) {
      if (k >= textures.size()) continue;
      Texture& t = textures[k];
      if (!t.listed || t.index != k) continue;  // a stale entry (an erase moved another texture here)
      if (!t.dirty) {
        t.listed = false;
        continue;
      }
      // Changed since its upload, but named by no slot of the title's heaps: it waits, dirty, off
      // the list (below, "named by no slot"); a slot naming it again lists it again
      // (native_views_named_again, taken before this walk). Left on the list, every such texture
      // was walked at every submission (run 1218-0039: 4.2 ms a submission).
      if (t.uploaded && t.resource && named_slots(t) == 0) {
        if (!t.unnamed) {
          t.unnamed = true;
          ++unnamed_waits;
          unnamed_bytes += t.size;
        }
        t.listed = false;
        continue;
      }
      dirty_textures[kept++] = k;
      if (t.resource) dirty.push_back(k);
    }
    dirty_textures.resize(kept);
    cpu_timing_stop(kCpuDirtyWalk, walked);
  };
  {
    // Textures a slot names again, waiting changed off the list (find_dirty): listed again.
    named_again.clear();
    native_views_named_again(named_again);
    for (const uint32_t view : named_again) {
      const auto it = by_view.find(view);
      if (it == by_view.end()) continue;
      Texture& named = textures[it->second];
      if (named.dirty) named.list_dirty();
    }
  }
  find_dirty();
  if (levels_on_demand()) {
    struct Grow {
      size_t k;
      uint32_t from;
      ID3D12Resource* resource;
      uint64_t address;
      uint32_t first_now;
      D3D12_SHADER_RESOURCE_VIEW_DESC view_desc;
      uint32_t view;
      uint64_t bytes;
      bool ok;
      std::vector<const void*> heaps;  // the pool chunks the new levels' tiles lie in
    };
    std::vector<Grow> grows;
    const uint64_t held_timed = cpu_timing_start();
    for (const uint32_t k : dirty) {
      const Texture& tex = textures[k];
      if (!tex.first_level) continue;
      // Named by no slot: it grows when one names it again (its upload waits for that, below).
      if (tex.uploaded && named_slots(tex) == 0) continue;
      // (Not before the first level its T#'s view reads: those are the next texture's memory.)
      const uint32_t held = std::max(first_held_level(tex.address, tex.layout, next_texture_after(tex.address)), first_read_level(tex));
      if (held < tex.first_level) grows.push_back({k, held, tex.resource.Get(), tex.address, tex.first_level, tex.view_desc, 0, 0, false, {}});
    }
    cpu_timing_stop(kCpuLevelsHeld, held_timed);
    ID3D12Device* const d = device.Get();
    run_on_upload_workers(grows.size(), [&grows, d](size_t n) {
      Grow& g = grows[n];
      D3D12_CPU_DESCRIPTOR_HANDLE slot{};
      if (!(g.view = allocate_view_slot(&slot))) return;
      if (!map_more_levels(d, g.resource, g.from, g.first_now, g.address, g.bytes, &g.heaps)) {
        release_unused_view_slot(g.view);
        g.view = 0;
        return;
      }
      write_title_view(d, g.resource, g.view_desc, g.from, g.view, slot);
      g.ok = true;
    });
    size_t grown = 0;
    std::vector<uint32_t> refused;  // by view (indices move as textures are erased below)
    for (const Grow& g : grows) {
      Texture& tex = textures[g.k];
      if (!g.ok) {
        refused.push_back(tex.view);
        continue;
      }
      uint32_t flags = 0;
      if (const shader::ImageBinding* it = images.find(tex.words); it && it->srv == tex.view) flags = it->flags;
      erase_image_of(tex);
      evicted.push_back({frames, 0, g_drop_epoch.load(), nullptr, tex.view, version_without(), tex.address, 1, 0});
      ++g_drop_epoch;
      if (const auto v = by_view.find(tex.view); v != by_view.end() && v->second == g.k) by_view.erase(v);
      by_view[g.view] = static_cast<uint32_t>(g.k);
      tex.view = g.view;
      shader::ImageBinding ib;
      std::copy(tex.words, tex.words + 8, ib.words);
      ib.srv = ib.alt = g.view;
      ib.flags = flags;
      images.push_back(ib);
      // Its other T#s' views (Texture::shared), made again from the new first level as the first
      // one was; one that gets no slot goes (its T# is made again when a shader asks).
      for (size_t v = 0; v < tex.shared.size();) {
        Texture::SharedView& sv = tex.shared[v];
        evicted.push_back({frames, 0, g_drop_epoch.load(), nullptr, sv.view, version_without(), tex.address, 1, 0});
        if (const auto at = by_view.find(sv.view); at != by_view.end() && at->second == g.k) by_view.erase(at);
        D3D12_CPU_DESCRIPTOR_HANDLE slot{};
        const uint32_t now = allocate_view_slot(&slot);
        if (!now) {
          tex.shared.erase(tex.shared.begin() + static_cast<std::ptrdiff_t>(v));
          continue;
        }
        write_title_view(d, g.resource, sv.view_desc, g.from, now, slot);
        sv.view = now;
        by_view[now] = static_cast<uint32_t>(g.k);
        shader::ImageBinding sib;
        std::copy(sv.words, sv.words + 8, sib.words);
        sib.srv = sib.alt = now;
        sib.flags = sv.flags;
        images.push_back(sib);
        ++v;
      }
      tex.first_level = g.from;
      tex.host_bytes += g.bytes;
      for (const void* h : g.heaps) {
        if (std::find(tex.heaps.begin(), tex.heaps.end(), h) == tex.heaps.end()) tex.heaps.push_back(h);
      }
      // Its new levels' memory holds nothing yet: those levels are uploaded. The levels it held
      // keep their bytes (the memory given in place; the title keeps a level's memory as it is
      // until it releases it, which drops the copy). Uploaded whole, ~1-2 GiB every 5 s went up
      // again (issue #2).
      const bool was_dirty = tex.dirty;
      if (!tex.uploaded || !tex.layout.mips || tex.layout.subresources.size() < tex.layout.mips) {
        tex.mark_whole();
      } else {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (size_t sub = 0; sub < tex.layout.subresources.size(); ++sub) {
          const uint32_t level = static_cast<uint32_t>(sub % tex.layout.mips);
          if (level < g.from || level >= g.first_now) continue;
          const SubresourceLayout& r = tex.layout.subresources[sub];
          lo = std::min(lo, r.offset);
          hi = std::max(hi, r.offset + (r.in_tail ? tex.layout.block_bytes : std::max<uint64_t>(r.size, 1)));
        }
        if (lo < hi) tex.mark_range(tex.address + lo, tex.address + hi);
        else tex.mark_whole();
      }
      if (!was_dirty) tex.why = kWhyLevels;
      tex.uploaded = false;  // (their tiles: what the pool's last texture left; the new view shows them)
      table_dirty = true;
      ++grown;
    }
    levels_grown += grown;
    // Those the device refused memory for: dropped (as an overlapped one: only the table names
    // it); the shaders ask for it again and it is made from the new first held level.
    size_t remade = 0;
    for (const uint32_t view : refused) {
      const auto it = by_view.find(view);
      if (it == by_view.end()) continue;
      const size_t k = it->second;
      Texture& tex = textures[k];
      erase_image_of(tex);
      note_gone(tex.address, kDropLevels);
      evicted.push_back({frames, 0, g_drop_epoch.load(), std::move(tex.resource), tex.view, version_without(), tex.address, 1, tex.host_bytes});
      for (const Texture::SharedView& sv : tex.shared) {
        evicted.push_back({frames, 0, g_drop_epoch.load(), nullptr, sv.view, version_without(), tex.address, 1, 0});
      }
      ++g_drop_epoch;
      ++evictions;
      ++remade;
      erase_texture(k);
      table_dirty = true;
    }
    levels_remade += remade;
    if (remade) find_dirty();  // (erase_texture moves the last texture to the erased one's index)
    static int told = 0;
    if ((grown || remade) && told++ < 16) {
      logf("bindings: levels on demand: %zu textures hold larger levels now: %zu given them in place, %zu made again (%llu and %llu so far)",
           grown + remade, grown, remade, static_cast<unsigned long long>(levels_grown), static_cast<unsigned long long>(levels_remade));
    }
  }
  if (timed) QueryPerformanceCounter(&g1);
  uint64_t in_flight = 0;
  for (const Retired& r : retired) in_flight += r.bytes;
  size_t deferred = 0;
  // Uploads read on the GPU (gpu_uploads_on: through the page table) hold no memory of ours: they
  // all go. Those the CPU reads go into upload memory in RAM, the upkeep's buffer and the ones still
  // waiting for the GPU: they go while Windows reports room for them (upload_room: RAM, commit and
  // DXGI's shared budget); past it the rest stay dirty for a later submission. Unbounded, that
  // memory reached gigabytes while the GPU was busy, and the process's commit with it. (Fixed
  // allowances before: 256 MiB an upkeep on the GPU, 64 MiB on the CPU, 512 MiB in flight.)
  uint64_t this_upkeep = 0, cpu_end = 0;
  bool any_gpu = false;
  size_t uploaded = 0;
  std::vector<Upload> uploads;
  const bool on_gpu = gpu_uploads_on() && table;
  uint64_t this_upkeep_cpu = 0;
  // Memory the GPU does not see as the CPU does: copied as it lies by the CPU (into the upkeep's
  // upload buffer), detiled on the GPU (Upload::staged). Thick 3D textures are detiled on the CPU,
  // and so is a texture the upload program cannot write (title_texture_writable).
  const bool staged_ok = on_gpu && upload_staged_pipeline() != nullptr;
  for (const uint32_t k : dirty) {
    Texture& tex = textures[k];
    if (!tex.dirty || !tex.resource) continue;
    // A first upload is not left for later: this submission's draws read the texture, and until
    // its upload its tiles hold what the pool's last texture there left (before the pool, zeros:
    // run 57 left first uploads for later 609 times, most at the world's entry, where it hung).
    // The allowances hold back uploads of textures that have their title's contents already.
    const bool first = !tex.uploaded;
    // Changed since its upload, but named by no slot of the title's heaps (native_view_refs): no
    // program reads it, so it waits, dirty, until a slot names it again. That slot is made at the
    // title's bind or by this submission's scan, both before this upkeep (list.cpp submit_pieces:
    // the scan, then the upkeep), so the texture is uploaded before any list that reads it runs.
    // Copies of T#s the title no longer binds lie in memory its streaming threads write: run
    // play-face-hunt-dred held 26,052 such textures (2.3 GiB) of 54,481, and uploaded 4.6 GiB in
    // 5 s at 0.6 frames a second, the submissions waiting for the upkeep. First uploads are made
    // still (their slot is made with them).
    if (!first && named_slots(tex) == 0) {
      if (!tex.unnamed) {
        tex.unnamed = true;
        ++unnamed_waits;
        unnamed_bytes += tex.size;
      }
      continue;
    }
    // The GPU path reads title memory through the page table; the CPU reads 3D textures (thick
    // layouts) and memory the GPU does not see as the CPU does (lazy-pool copies, not mapped).
    // Judged over the bytes the upload reads: with levels on demand, the held levels' (the larger
    // ones are the title's to stream, often unmapped). Judged over the whole texture, an unmapped
    // larger level sent every such copy to the staged path, which reads card pages as zeros: 10,819
    // textures by run 282's frame 2509, 1.8 GiB of card pages read so (picture audit 17).
    const auto [held_from, held_to] = copied_range(tex);
    const uint64_t held_bytes = held_to - held_from;
    const bool writable = on_gpu && !tex.layout.thick && (tex.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    bool sees = writable && gpu_sees(held_from, held_bytes);
    // Lazy-pool memory: on the GPU too, its pages' copies brought up to date first (memory-plan
    // step 3; the copies are recorded below, ahead of the uploads).
    LARGE_INTEGER l0{}, l1{};
    if (timed) QueryPerformanceCounter(&l0);
    uint64_t tiles_wanted = 0;
    const bool lazy_now =
        writable && !sees && gpu_maps(held_from, held_bytes) && lazy_copies_for_upload(held_from, held_bytes, &tiles_wanted);
    if (timed) {
      QueryPerformanceCounter(&l1);
      lazy_ticks += static_cast<uint64_t>(l1.QuadPart - l0.QuadPart);
    }
    if (lazy_now) sees = true;
    // Over pages whose bytes are on the GPU alone (card pages, or pages our GPU copies wrote) and
    // lazy-pool pages without a tile (picture audit 17, run 280: Lucia's face): the staged path
    // would read the first as zeros or stale, and nothing else gives the untiled pages tiles, so
    // the texture stayed so. Those pages get theirs at the next flush; the
    // texture waits for them with its old copy, or, new, is made now from its other pages and
    // again then.
    if (tiles_wanted) {
      g_tile_waits.fetch_add(1, std::memory_order_relaxed);
      g_tile_wait_pages.fetch_add(tiles_wanted, std::memory_order_relaxed);
      if (!first) {
        ++deferred;
        continue;
      }
    }
    // Read on the CPU (no GPU path, a thick 3D texture, or memory the GPU does not see): room for
    // its bytes beside this upkeep's and those in flight (the upkeep's buffer is a power of two).
    const bool cpu_read = !on_gpu || !sees;
    const bool room = !cpu_read || upload_room(std::bit_ceil(this_upkeep_cpu + tex.size));
    if (!first && !room) {
      ++deferred;
      continue;
    }
    const bool staged = staged_ok && writable && !sees;
    Upload& up = uploads.emplace_back();
    const uint64_t cpu_before = cpu_end;
    if (!begin_upload(tex, up, sees || staged, &cpu_end, staged)) {
      uploads.pop_back();
      tex.mark_whole();  // (no upload buffer): tried again at the next upkeep
      continue;
    }
    up.first = first;
    tex.uploaded = true;
    tex.unnamed = false;
    if (tiles_wanted) tex.mark_whole();  // again once its pages have their tiles (above)
    first_uploads_past += first && !room;
    const int path = up.staged ? (gpu_maps(held_from, held_bytes) ? kPathLazyCopy : kPathUnmapped)
                     : up.gpu  ? (lazy_now ? kPathGpuLazy : kPathGpu)
                     : !on_gpu ? kPathCpuOnly
                               : kPathThick;
    path_uploads[path] += 1;
    path_bytes[path] += tex.size;
    this_upkeep += tex.size;
    if (!up.gpu || up.staged) this_upkeep_cpu += tex.size;
    in_flight += cpu_end - cpu_before;
    any_gpu = any_gpu || (up.gpu && !up.which.empty());
    ++uploaded;
    why_uploads[tex.why] += 1;
    why_bytes[tex.why] += tex.size;
    ++tex.uploads_lately;
  }
  log_upload_reasons();
  LARGE_INTEGER l0{}, l1{};
  if (timed) QueryPerformanceCounter(&l0);
  record_lazy_for_uploads(list);  // the lazy-pool pages GPU-path uploads read, before them
  if (timed) {
    QueryPerformanceCounter(&l1);
    lazy_ticks += static_cast<uint64_t>(l1.QuadPart - l0.QuadPart);
  }
  LARGE_INTEGER chosen{}, filled{};
  if (timed) QueryPerformanceCounter(&chosen);
  // The upkeep's one upload buffer for the uploads read on the CPU, mapped once.
  ComPtr<ID3D12Resource> shared;
  ComPtr<ID3D12Heap> shared_heap;
  uint64_t shared_end = 0;
  if (cpu_end) {
    uint8_t* mapped = nullptr;
    shared = ring_buffer(upload_ring, cpu_end, shared_heap, shared_end);
    if (!shared || FAILED(shared->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) {
      shared.Reset();
      for (Upload& each : uploads) {
        if (!each.shared) continue;
        each.t->mark_whole();  // tried again at the next upkeep
        if (each.first) each.t->uploaded = false;
      }
      std::erase_if(uploads, [](const Upload& each) { return each.shared; });
    } else {
      for (Upload& each : uploads) {
        if (!each.shared) continue;
        each.up = shared;
        each.p = mapped;
      }
    }
  }
  LARGE_INTEGER u0{}, u1{};
  if (traced) QueryPerformanceCounter(&u0);
  fill_uploads(uploads);
  if (traced) QueryPerformanceCounter(&u1);
  if (timed) QueryPerformanceCounter(&filled);
  if (any_gpu && !record_gpu_uploads(list, uploads, shared.Get())) {
    for (Upload& each : uploads) {
      if (!each.gpu) continue;
      each.t->mark_whole();  // tried again at the next upkeep
      if (each.first) each.t->uploaded = false;
    }
  }
  for (Upload& each : uploads) end_upload(list, each);
  if (shared) {
    shared->Unmap(0, nullptr);
    const uint64_t bytes = shared->GetDesc().Width;
    retired.push_back({kPending, recording, std::move(shared), bytes, &upload_ring, std::move(shared_heap), shared_end});
  }
  if (traced || timed) QueryPerformanceCounter(&t[4]);
  if (deferred) {
    ++uploads_deferred;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("bindings: %zu texture uploads wait for the GPU (%s of uploads in flight)", deferred, format_bytes(in_flight).c_str());
    }
  }
  if (timed) {
    for (size_t k = 0; k < 4; ++k) cpu_timing_span(static_cast<CpuPart>(kCpuReclaim + k), static_cast<uint64_t>(t[k + 1].QuadPart - t[k].QuadPart));
    // The uploads' phases: choosing them (and dropping textures that hold larger levels),
    // the CPU's reads (on every core), the GPU's commands.
    cpu_timing_span(kCpuUploadChoose, static_cast<uint64_t>(chosen.QuadPart - t[3].QuadPart));
    cpu_timing_span(kCpuUploadReads, static_cast<uint64_t>(filled.QuadPart - chosen.QuadPart));
    cpu_timing_span(kCpuUploadCommands, static_cast<uint64_t>(t[4].QuadPart - filled.QuadPart));
    // Inside the choice: levels grown, the lazy pool's copies.
    cpu_timing_span(kCpuLevelsGrown, static_cast<uint64_t>(g1.QuadPart - g0.QuadPart));
    cpu_timing_span(kCpuLazyCopies, lazy_ticks);
  }
  lazy_ticks = 0;
  if (traced) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const auto ms = [&](int a, int b) { return 1000.0 * static_cast<double>(t[b].QuadPart - t[a].QuadPart) / static_cast<double>(f.QuadPart); };
    const auto span = [&](const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
      return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
    };
    trace_frame_event("upkeep: reclaim %.3f ms, title writes %.3f, CPU writes %.3f, uploads %.3f (%zu, %s; %zu wait; "
                      "begin %.3f, fill %.3f, record %.3f)",
                      ms(0, 1), ms(1, 2), ms(2, 3), ms(3, 4), uploaded, format_bytes(this_upkeep).c_str(), deferred,
                      span(t[3], u0), span(u0, u1), span(u1, t[4]));
  }
  timing_end(list, gpu_timed);
  if (FAILED(list->Close())) {
    u->fence = 0;  // reusable; what was recorded into it is redone at the next upkeep
    table_dirty = true;
    if (readback_state == Readback::recorded && readback_list == list) readback_state = Readback::idle;
    if (fb_state == Readback::recorded && fb_list == list) fb_state = Readback::idle;
    return nullptr;
  }
  return list;
}

bool Bindings::ensure_table(uint64_t bytes) {
  if (table && table_bytes >= bytes) return true;
  const uint64_t size = std::max({bytes, table_bytes * 2, kFirstTableBytes});
  ComPtr<ID3D12Resource> grown = buffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  if (!grown) return false;  // the old table stays (and stays dirty): tried again at the next flush
  if (table) {
    outgrown.push_back(table);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("bindings: the table grows to %s at GPU 0x%llx", format_bytes(size).c_str(),
           static_cast<unsigned long long>(grown->GetGPUVirtualAddress()));
    }
  }
  table = std::move(grown);  // committed: zeroed, every lookup misses until the first upload
  table_bytes = size;
  g_table_address.store(table->GetGPUVirtualAddress(), std::memory_order_release);
  return true;
}

void Bindings::flush(ID3D12GraphicsCommandList* list) {
  if (!usable) return;
  // Freed once the GPU has run the lists that read them.
  reclaim();
  recording = list;
  take_misses();
  feedback_take();
  if (table && misses_capacity && readback_state == Readback::idle) read_misses(list, !table_dirty);
  feedback_flush(list);
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  if (table_dirty) {
    std::vector<uint32_t> words = shader::build_bindings(images.items(), sampler_bindings, 256);
    if (words.empty()) return;
    const uint64_t bytes = words.size() * 4;
    if (!ensure_table(bytes)) return;
    ComPtr<ID3D12Resource> up = upload_buffer(bytes);
    void* p = nullptr;
    if (!up || FAILED(up->Map(0, nullptr, &p))) return;
    std::memcpy(p, words.data(), bytes);
    up->Unmap(0, nullptr);
    // Outgrown tables lose their header (32 bytes): lists bound to them find nothing.
    constexpr uint64_t kHeaderBytes = 32;
    if (outgrown_emptied < outgrown.size() && !zeros) {
      zeros = buffer(kHeaderBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
      void* z = nullptr;
      if (zeros && SUCCEEDED(zeros->Map(0, nullptr, &z))) {
        std::memset(z, 0, kHeaderBytes);
        zeros->Unmap(0, nullptr);
      } else {
        zeros.Reset();
      }
    }
    for (; zeros && outgrown_emptied < outgrown.size(); ++outgrown_emptied) {
      ID3D12Resource* old = outgrown[outgrown_emptied].Get();
      b.Transition = {old, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
      list->ResourceBarrier(1, &b);
      list->CopyBufferRegion(old, 0, zeros.Get(), 0, kHeaderBytes);
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      list->ResourceBarrier(1, &b);
    }
    misses_at = words[4];
    misses_capacity = words[5];
    b.Transition = {table.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(table.Get(), 0, up.Get(), 0, bytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    const uint64_t up_bytes = up->GetDesc().Width;
    retired.push_back({kPending, recording, std::move(up), up_bytes});
    version_uploads.push_back({++table_version, kPending, recording});
    table_dirty = false;
  }
}

void Bindings::read_misses(ID3D12GraphicsCommandList* list, bool reset) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  const uint64_t miss_bytes = uint64_t{misses_capacity} * 48;
  if (!readback) readback = buffer(32 + miss_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  if (!readback) return;
  if (!header_upload) {
    header_upload = buffer(4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    void* p = nullptr;
    if (!header_upload || FAILED(header_upload->Map(0, nullptr, &p))) {
      header_upload.Reset();
      return;
    }
    std::memset(p, 0, 4);
    header_upload->Unmap(0, nullptr);
  }
  b.Transition = {table.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &b);
  list->CopyBufferRegion(readback.Get(), 0, table.Get(), 0, 32);
  list->CopyBufferRegion(readback.Get(), 32, table.Get(), misses_at, miss_bytes);
  if (reset) {
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(table.Get(), 24, header_upload.Get(), 0, 4);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  } else {
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
  }
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
  list->ResourceBarrier(1, &b);
  readback_state = Readback::recorded;
  readback_list = list;
}

Bindings& bindings() {
  static Bindings* const b = new Bindings;
  return *b;
}

Bindings* ready() {
  Bindings& b = bindings();
  if (!b.started) b.start();
  else if (b.lost && !present::gpu_lost()) b.renew();
  return b.usable ? &b : nullptr;
}

void forget_bindings() {
  std::lock_guard g(bindings().lock);
  bindings().forget();
}

}  // namespace binding

using namespace binding;

void bindings_release_after_lists(std::shared_ptr<void> keep) {
  if (!keep) return;
  const uint64_t epoch = g_drop_epoch.fetch_add(1);  // lists begun from now on do not hold it
  g_later_count.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard g(g_later_lock);
  g_later_new.emplace_back(epoch, std::move(keep));
}


// The frame lab's `free <GiB>`: the least recently used textures dropped until that much of their
// video memory is freed (drop_least_used: never one the frame uses), for experiments that need
// room in video memory (`vram`). Freed once the GPU is past them: replay once before `vram`.
std::string lab_free_textures(uint64_t bytes) {
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  if (!b) return "no bindings";
  uint64_t before = 0;
  for (const Texture& t : b->textures) before += t.host_bytes ? t.host_bytes : t.size;
  const size_t dropped = drop_least_used(b, bytes);
  uint64_t after = 0;
  for (const Texture& t : b->textures) after += t.host_bytes ? t.host_bytes : t.size;
  return std::to_string(dropped) + " textures dropped, " + format_bytes(before - after) + " of video memory (" + format_bytes(after) +
         " in " + std::to_string(b->textures.size()) + " textures left)";
}

// The lab's `save-texture`: the host copies of the title texture at `address` (one a T# made
// there), each level a copy has (from its first made level) read back as the GPU samples it: its
// rows of blocks or texels without the footprint's padding, in <dir>\texture-<address>-<k>-m<level>.bin.
// Beside the title's own bytes (peek, peek-gpu), a copy that differs from them shows where.
std::string lab_save_texture(uint64_t address, const std::string& dir) {
  struct Copy {
    ComPtr<ID3D12Resource> resource;
    uint32_t first = 0;
    std::array<uint32_t, 8> words{};
    std::string state;  // what levels on demand and the upkeep see of it now
  };
  std::vector<Copy> copies;
  {
    std::lock_guard g(bindings().lock);
    Bindings* b = ready();
    if (!b) return "no bindings";
    for (auto [it, end] = b->by_address.equal_range(address); it != end; ++it) {
      const Texture& t = b->textures[it->second];
      if (!t.resource) continue;
      Copy c{t.resource, t.first_level, {}, {}};
      std::copy(t.words, t.words + 8, c.words.begin());
      // The held levels as they would be judged now (first_held_level): each level's memory
      // mapped (m) or committed (c), and past the next copy's start (x), at its offset.
      const uint64_t next = b->next_texture_after(t.address);
      std::string levels;
      for (uint32_t m = 0; m < t.layout.mips && m < t.layout.subresources.size(); ++m) {
        const SubresourceLayout& s = t.layout.subresources[m];
        const uint64_t at = t.address + s.offset, size = s.in_tail ? t.layout.block_bytes : s.size;
        levels += " " + std::to_string(m) + ":" + (gpu_maps(at, size) ? "m" : "-") + (title_committed(at, size) ? "c" : "-") +
                  (at + size <= next ? "" : "x") + "@+0x" + hex(s.offset);
      }
      c.state = "held now from level " + std::to_string(first_held_level(t.address, t.layout, next)) + " (the next copy " +
                (next == UINT64_MAX ? std::string("none") : "at +0x" + hex(next - t.address)) + "; levels" + levels + "), named by " +
                std::to_string(named_slots(t)) + " slots, " + (t.dirty ? "dirty" : "clean") + (t.uploaded ? ", uploaded" : ", not uploaded") +
                ", last marked by " + kWhyNames[t.why];
      copies.push_back(std::move(c));
    }
  }
  if (copies.empty()) return "no copy of a title texture there";
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return "no GPU";
  std::string out;
  for (size_t k = 0; k < copies.size(); ++k) {
    const Copy& c = copies[k];
    // (Its footprints without its unordered access, as begin_upload's: with it, a compressed
    // format's are refused.)
    D3D12_RESOURCE_DESC d = c.resource->GetDesc();
    d.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const UINT levels = std::max<UINT>(d.MipLevels, 1);
    const UINT first = std::min<UINT>(c.first, levels - 1), n = levels - first;  // slice 0, plane 0
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(n);
    std::vector<UINT> rows(n);
    std::vector<UINT64> row_bytes(n);
    UINT64 total = 0;
    gpu->device->GetCopyableFootprints(&d, first, n, 0, fp.data(), rows.data(), row_bytes.data(), &total);
    if (!total || total == UINT64_MAX) return out + "copy " + std::to_string(k) + ": no footprints of its levels";
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back))) ||
        FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
      return out + "copy " + std::to_string(k) + ": no readback";
    }
    for (UINT m = 0; m < n; ++m) {  // from COMMON (where the uploads leave textures), promoted
      D3D12_TEXTURE_COPY_LOCATION src{c.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      src.SubresourceIndex = first + m;
      D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.PlacedFootprint = fp[m];
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (FAILED(list->Close())) return out + "copy " + std::to_string(k) + ": the list did not close";
    ID3D12CommandList* lists[] = {list.Get()};
    if (!gpu->wait_for(gpu->submit(1, lists), 5000)) {
      static std::vector<ComPtr<IUnknown>> kept;  // still the GPU's: kept for good
      kept.push_back(back);
      kept.push_back(list);
      kept.push_back(allocator);
      return out + "copy " + std::to_string(k) + ": the GPU has not reached the readback in 5 s";
    }
    const uint8_t* p = nullptr;
    if (FAILED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) return out + "copy " + std::to_string(k) + ": no map";
    for (UINT m = 0; m < n; ++m) {
      std::vector<uint8_t> packed(static_cast<size_t>(row_bytes[m]) * rows[m]);
      for (UINT y = 0; y < rows[m]; ++y) {
        std::memcpy(packed.data() + uint64_t{y} * row_bytes[m], p + fp[m].Offset + uint64_t{y} * fp[m].Footprint.RowPitch, static_cast<size_t>(row_bytes[m]));
      }
      std::ofstream(dir + "\\texture-" + hex(address) + "-" + std::to_string(k) + "-m" + std::to_string(first + m) + ".bin", std::ios::binary)
          .write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
    }
    back->Unmap(0, nullptr);
    const TSharpLevels l = tsharp_levels(c.words.data(), levels);
    char line[320];
    std::snprintf(line, sizeof line, "%scopy %zu: %llux%u format %d, levels %u-%u made (its T# names %u-%u, clamp %.2f; words %08x %08x %08x %08x); ",
                  out.empty() ? "" : "; ", k, static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), first, levels - 1, l.base,
                  l.base + l.count - 1, l.min_lod, c.words[0], c.words[1], c.words[2], c.words[3]);
    out += line + c.state;
  }
  return out;
}

void flush_bindings(ID3D12GraphicsCommandList* list) {
  std::lock_guard g(bindings().lock);
  if (Bindings* b = ready()) b->flush(list);
}

ID3D12CommandList* upkeep_for_submission() {
  const bool traced = frame_traced();
  LARGE_INTEGER b0{}, t0{}, tp{}, t1{};
  if (traced) QueryPerformanceCounter(&b0);
  ID3D12GraphicsCommandList* list = nullptr;
  {
    std::lock_guard g(bindings().lock);
    Bindings* b = ready();
    if (!b || !(list = b->begin_upkeep())) return nullptr;
  }
  if (traced) QueryPerformanceCounter(&t0);
  uint64_t c0 = cpu_timing_start();
  {
    const GpuTimed timed(list, "ours: page table and lazy-pool copies");
    flush_page_table(list);  // the GPU memory's lock, not ours (ours comes first where both are held)
  }
  cpu_timing_stop(kCpuPageTable, c0);
  if (traced) QueryPerformanceCounter(&tp);
  c0 = cpu_timing_start();
  const ShadowPass shadows = native_record_shadows(list);  // after the lazy pages' copies: what the mirror shows is current
  cpu_timing_stop(kCpuShadows, c0);
  if (traced) {
    QueryPerformanceCounter(&t1);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const auto ms = [&](const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
      return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
    };
    trace_frame_event("upkeep: page table and buffer views %.3f ms (begun after %.3f ms: the bindings' lock and begin_upkeep; page table %.3f, "
                      "buffer views' shadows %.3f: the locks waited %.3f, %u looked at, %.1f KiB summed, %u copied, %.1f KiB; idle ones looked at %u)",
                      ms(t0, t1), ms(b0, t0), ms(t0, tp), ms(tp, t1), 1000.0 * static_cast<double>(shadows.lock_wait_ticks) / static_cast<double>(f.QuadPart), shadows.looked, static_cast<double>(shadows.summed_bytes) / 1024.0, shadows.copied,
                      static_cast<double>(shadows.copied_bytes) / 1024.0, shadows.idle);
  }
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  if (!b) return nullptr;
  c0 = cpu_timing_start();
  ID3D12CommandList* made = b->end_upkeep(list);
  cpu_timing_stop(kCpuEndUpkeep, c0);
  return made;
}

void bindings_submitted(uint64_t fence_value, const void* list) {
  std::lock_guard g(bindings().lock);
  Bindings& b = bindings();
  for (auto& u : b.upload_lists) {
    if (u.fence == Bindings::kPending && u.list.Get() == list) u.fence = fence_value;
  }
  for (auto& r : b.retired) {
    if (r.fence == Bindings::kPending && r.list == list) r.fence = fence_value;
  }
  for (auto& v : b.version_uploads) {
    if (v.fence == Bindings::kPending && v.list == list) v.fence = fence_value;
  }
  if (b.readback_state == Bindings::Readback::recorded && b.readback_list == list) {
    b.readback_state = Bindings::Readback::in_flight;
    b.readback_fence = fence_value;
  }
  if (b.fb_state == Bindings::Readback::recorded && b.fb_list == list) {
    b.fb_state = Bindings::Readback::in_flight;
    b.fb_fence = fence_value;
  }
}

// The table's address, kept apart from the lock: every draw and dispatch a list records asks for
// it, and the upkeep holds the lock while it uploads textures (the recording threads waited for it
// most of a world frame). The table only changes when it grows (ensure_table), rarely.
std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> g_table_address{0};

D3D12_GPU_VIRTUAL_ADDRESS bindings_table() {
  if (const D3D12_GPU_VIRTUAL_ADDRESS at = g_table_address.load(std::memory_order_acquire)) return at;
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  return b && b->ensure_table(0) ? b->table->GetGPUVirtualAddress() : 0;
}

size_t bindings_sampler_count() {
  std::lock_guard g(bindings().lock);
  return bindings().sampler_bindings.size();
}

ID3D12DescriptorHeap* sampler_heap() {
  // Made once per device (a reattach makes another: Bindings::renew).
  static std::atomic<ID3D12DescriptorHeap*> made{nullptr};
  static std::atomic<uint32_t> made_for{0};  // its device generation + 1
  const uint32_t now = present::gpu_generation() + 1;
  if (made_for.load(std::memory_order_acquire) == now) {
    if (ID3D12DescriptorHeap* h = made.load(std::memory_order_acquire)) return h;
  }
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  ID3D12DescriptorHeap* h = b ? b->samplers.Get() : nullptr;
  if (h) {
    made.store(h, std::memory_order_release);
    made_for.store(now, std::memory_order_release);
  }
  return h;
}

uint64_t bindings_drop_epoch() { return g_drop_epoch.load(); }

void bindings_forget_host(Microsoft::WRL::ComPtr<ID3D12Resource> host, std::vector<uint32_t> own_views) {
  if (!host) return;
  std::lock_guard g(bindings().lock);
  Bindings& b = bindings();
  ID3D12Resource* t = host.Get();
  std::vector<uint32_t> slots;
  b.images.erase_if([&](const shader::ImageBinding& i) {
    auto it = b.host_views.find(i.srv);
    if (it == b.host_views.end() || it->second != t) return false;
    slots.push_back(i.srv);
    if (i.alt && i.alt != i.srv) slots.push_back(i.alt);  // a cube's view of its faces
    if ((i.flags & shader::kImageHasUav) && i.uav) slots.push_back(i.uav);
    b.host_views.erase(it);
    return true;
  });
  // Its copies in other formats go with it (they were kept for good, the target too).
  std::vector<std::pair<ComPtr<ID3D12Resource>, uint32_t>> copies;
  std::erase_if(b.target_copies, [&](Bindings::TargetCopy& c) {
    if (c.target.Get() != t) return false;
    const uint32_t view = c.view;
    b.images.erase_if([view](const shader::ImageBinding& i) { return i.srv == view; });
    copies.emplace_back(std::move(c.copy), view);
    return true;
  });
  // The texture and its views go together, once no work recorded before now can read them.
  const uint64_t epoch = g_drop_epoch.load();
  if (!copies.empty()) {
    for (auto& [copy, view] : copies) {
      b.note_gone(0, Bindings::kDropTargetCopy);
      b.evicted.push_back({b.frames, 0, epoch, std::move(copy), view, b.version_without(), 0, 4});
    }
    b.table_dirty = true;
  }
  const uint64_t version = slots.empty() ? 0 : b.version_without();  // in the table: until a table without it has run
  b.note_gone(0, Bindings::kDropConsole);
  b.evicted.push_back({b.frames, 0, epoch, std::move(host), slots.empty() ? 0u : slots[0], version, 0, 3});
  for (size_t k = 1; k < slots.size(); ++k) b.evicted.push_back({b.frames, 0, epoch, nullptr, slots[k], version, 0, 3});
  for (const uint32_t v : own_views) b.evicted.push_back({b.frames, 0, epoch, nullptr, v, 0, 0, 3});  // in no table
  ++g_drop_epoch;
  if (!slots.empty()) b.table_dirty = true;
}

namespace {
// Memory the title gave away since the last frame's end (bindings_title_memory_gone): a lock of its
// own, as the view listener runs under the title memory's lock.
std::mutex g_gone_lock;
std::vector<std::pair<uint64_t, uint64_t>> g_gone;
}  // namespace

void bindings_title_memory_gone(uint64_t address, uint64_t bytes) {
  std::lock_guard q(g_gone_lock);
  g_gone.emplace_back(address, bytes);
}

void bindings_title_memory_released(uint64_t address, uint64_t bytes) {
  if (!bytes) return;
  const uint64_t event = g_texture_events.fetch_add(1, std::memory_order_relaxed) + 1;
  std::lock_guard q(g_released_lock);
  g_released.push_back({address, address + bytes, event});
}

void bindings_frame_ended() {
  std::vector<std::pair<uint64_t, uint64_t>> gone;
  {
    std::lock_guard q(g_gone_lock);
    gone.swap(g_gone);
  }
  Bindings& b = bindings();
  std::lock_guard g(b.lock);
  ++b.frames;
  if (!b.usable) return;
  for (const auto& [at, bytes] : gone) {
    b.each_texture_over(at, at + bytes, [&](size_t k) { b.gone_views.insert(b.textures[k].view); });
  }
  drop_given_away(&b);
  drop_released(&b);
  expire_released(&b);
  look_at_room(&b);
}

namespace {

// What levels on demand leaves out: the copies made from a held level and the video memory their
// levels above it would take (each texture's own fields). The census of every texture's held
// levels that this line carried before (memory-plan step 2's research: a memory query a level of
// 50,000 textures, under this lock, at every memory line) is gone with the research done.
std::string levels_line(const std::vector<Texture>& textures) {
  uint64_t on_demand = 0, saved = 0;
  for (const Texture& t : textures) {
    if (!t.first_level) continue;
    ++on_demand;
    saved += t.full_bytes > t.host_bytes ? t.full_bytes - t.host_bytes : 0;
  }
  return "levels on demand: " + std::to_string(on_demand) + " textures made from a held level (" + format_bytes(saved) + " not made)";
}

}  // namespace

// The title bytes a texture's copy holds, [from, to): with levels on demand, those of its levels from
// the first held one on (the levels it has no copy of may hold other resources: run 249's census,
// 56 textures inside the place of a 1024x1024 texture's missing levels); else all of it.
std::pair<uint64_t, uint64_t> binding::copied_range(const Texture& t) {
  const TextureLayout& l = t.layout;
  if (!t.first_level || !l.mips || l.subresources.size() < l.mips) return {t.address, t.address + t.size};
  uint64_t lo = UINT64_MAX, hi = 0;
  for (size_t sub = 0; sub < l.subresources.size(); ++sub) {
    if (sub % l.mips < t.first_level) continue;
    const SubresourceLayout& r = l.subresources[sub];
    lo = std::min(lo, r.offset);
    hi = std::max(hi, r.offset + (r.in_tail ? l.block_bytes : r.size));
  }
  if (lo >= hi) return {t.address, t.address + t.size};
  return {t.address + lo, t.address + hi};
}

namespace {

// What the textures' video memory is (2026-12-09: 9.4 GiB of textures in run 81, more than a Series S
// gives the whole game): their host bytes by format (the largest five), and how much of the title
// memory they copy more than one texture describes, with those textures' host bytes (the same
// memory made again as another texture: other T#s of it, or the title's later use of it).
std::string texture_memory_line(const std::vector<Texture>& textures, uint64_t frames) {
  std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> by_format;
  // By the console's swizzle mode (layout.h): the uploads detile only SW_4KB_S (5) and keep the
  // others linear, and the XOR modes' addresses (16 on) depend on the console's pipes
  // (docs/notes/series-s-picture.md).
  std::map<uint32_t, std::pair<uint64_t, uint32_t>> by_mode;
  std::vector<const Texture*> order;
  order.reserve(textures.size());
  uint64_t host = 0;
  for (const Texture& t : textures) {
    host += t.host_bytes;
    auto& f = by_format[static_cast<uint32_t>(t.desc.Format)];
    f.first += t.host_bytes;
    ++f.second;
    auto& m = by_mode[t.layout.swizzle_mode];
    m.first += t.host_bytes;
    ++m.second;
    if (t.size) order.push_back(&t);
  }
  std::sort(order.begin(), order.end(), [](const Texture* a, const Texture* b) { return a->address < b->address; });
  // Each texture's state (docs/notes/video-memory.md): the title holds nothing of its copy any more
  // (copy_held), it holds it but names the texture in no descriptor heap (native_view_refs: the
  // game's own record of what it binds), or names it.
  enum { kNotHeld, kNotNamed, kNamed, kStates };
  static constexpr const char* kStateNames[kStates] = {"the title holds nothing of their copy", "held, named in no title heap", "named"};
  uint64_t state_host[kStates] = {}, state_count[kStates] = {};
  const auto census_start = std::chrono::steady_clock::now();
  std::vector<uint8_t> state(order.size());  // by place in `order`
  for (size_t k = 0; k < order.size(); ++k) {
    const Texture* t = order[k];
    state[k] = static_cast<uint8_t>(!copy_held(*t) ? kNotHeld : named_slots(*t) == 0 ? kNotNamed : kNamed);
    state_host[state[k]] += t->host_bytes;
    ++state_count[state[k]];
  }
  uint64_t covered = 0, described = 0, shared_host = 0, reach = 0;
  size_t shared = 0;
  // Of those over another's memory, the ones whose copy holds bytes the other's copy holds too
  // (copied_range): the second copies proper, and the title bytes copied twice.
  uint64_t twice_count = 0, twice_host = 0, twice_bytes = 0;
  // Of the pairs (one over another's memory, that other): which of the two was used (made, named
  // again or written: last_use) in the last kRecent frames. A copy of the pair idle that long is
  // a second copy nothing asked for lately (the one-copy work, memory-plan.md).
  constexpr uint64_t kRecent = 600;
  const auto recent = [frames](const Texture* x) { return x->last_use + kRecent > frames; };
  enum { kBothUsed, kThisUsed, kOwnerUsed, kNeither, kPairs };
  static constexpr const char* kPairNames[kPairs] = {"both used", "only the one over it used", "only the one it lies over used", "neither used"};
  uint64_t pair_host[kPairs] = {}, pair_count[kPairs] = {};
  // Those over another's memory, by how they lie against the texture reaching furthest before
  // them: its very range in its format, its range in another format, inside it, partly over it.
  // Of each kind: how many are named, and how many lie over one that is.
  enum { kSameFormat, kOtherFormat, kInside, kPartly, kHow };
  static constexpr const char* kHowNames[kHow] = {"the same range and format", "the same range in another format", "inside a larger one",
                                                  "partly over one"};
  uint64_t how_host[kHow] = {}, how_count[kHow] = {}, how_named[kHow] = {}, how_over_named[kHow] = {};
  // Of those inside a larger one, where (picture-audit.md, 3): at the start of one of its levels or
  // array slices with that subresource's size, texel bytes and swizzle mode (a view of the larger
  // one would show the same bytes); at such a start, unlike it; or elsewhere.
  enum { kAtLike, kAtUnlike, kElsewhere, kWheres };
  static constexpr const char* kWhereNames[kWheres] = {"at a level or slice of it, like it", "at one, unlike it", "elsewhere"};
  uint64_t where_host[kWheres] = {}, where_count[kWheres] = {};
  // The larger ones the most is inside of, by their place in `order`: how many, their copies' bytes.
  std::unordered_map<size_t, std::pair<uint64_t, uint64_t>> inside_of;
  const Texture* owner = nullptr;
  size_t owner_at = 0;
  for (size_t k = 0; k < order.size(); ++k) {
    const Texture* t = order[k];
    const uint64_t end = t->address + t->size;
    described += t->size;
    if (t->address < reach && owner) {
      ++shared;
      shared_host += t->host_bytes;
      {
        const auto [a_lo, a_hi] = copied_range(*t);
        const auto [o_lo, o_hi] = copied_range(*owner);
        const uint64_t lo = std::max(a_lo, o_lo), hi = std::min(a_hi, o_hi);
        if (lo < hi) {
          ++twice_count;
          twice_host += t->host_bytes;
          twice_bytes += hi - lo;
        }
      }
      const int how = t->address == owner->address && t->size == owner->size ? (t->desc.Format == owner->desc.Format ? kSameFormat : kOtherFormat)
                      : end <= reach                                          ? kInside
                                                                              : kPartly;
      how_host[how] += t->host_bytes;
      ++how_count[how];
      {
        const bool a = recent(t), o = recent(owner);
        const int pair = a && o ? kBothUsed : a ? kThisUsed : o ? kOwnerUsed : kNeither;
        // The idle one's bytes (both used: the smaller; neither: this one's).
        pair_host[pair] += pair == kOwnerUsed ? owner->host_bytes : pair == kBothUsed ? std::min(t->host_bytes, owner->host_bytes) : t->host_bytes;
        ++pair_count[pair];
      }
      if (how == kInside) {
        const uint64_t at = t->address - owner->address;
        int where = kElsewhere;
        const uint32_t mips = std::max<uint32_t>(owner->layout.mips, 1);
        for (size_t sub = 0; sub < owner->layout.subresources.size(); ++sub) {
          const SubresourceLayout& sl = owner->layout.subresources[sub];
          if (sl.in_tail || sl.offset != at) continue;
          const uint32_t mip = static_cast<uint32_t>(sub % mips);
          const bool like = t->desc.Width == std::max<uint64_t>(owner->desc.Width >> mip, 1) &&
                            t->desc.Height == std::max<uint32_t>(owner->desc.Height >> mip, 1) &&
                            format_size(t->desc.Format).bytes == format_size(owner->desc.Format).bytes &&
                            t->layout.swizzle_mode == owner->layout.swizzle_mode;
          where = like ? kAtLike : kAtUnlike;
          break;
        }
        where_host[where] += t->host_bytes;
        ++where_count[where];
        auto& o = inside_of[owner_at];
        ++o.first;
        o.second += t->host_bytes;
      }
      how_named[how] += state[k] == kNamed;
      how_over_named[how] += state[owner_at] == kNamed;
    }
    if (end > reach) {
      covered += end - std::max(t->address, reach);
      reach = end;
      owner = t;
      owner_at = k;
    }
  }
  std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> top(by_format.begin(), by_format.end());
  std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
  std::string text = "texture memory: " + format_bytes(host) + " on the card for " + format_bytes(covered) + " of title memory (" +
                     format_bytes(described - covered) + " of it described again by " + std::to_string(shared) + " textures, " +
                     format_bytes(shared_host) + " on the card; of them over bytes the other's copy holds too " + std::to_string(twice_count) +
                     " (" + format_bytes(twice_host) + " on the card, " + format_bytes(twice_bytes) + " of title memory copied twice):";
  for (int k = 0; k < kHow; ++k) {
    text += std::string(k ? "," : "") + " " + kHowNames[k] + " " + std::to_string(how_count[k]) + " (" + format_bytes(how_host[k]) + "; named " +
            std::to_string(how_named[k]) + ", over a named one " + std::to_string(how_over_named[k]) + ")";
  }
  text += "; of those, used in the last " + std::to_string(kRecent) + " frames (bytes: the copy idle):";
  for (int k = 0; k < kPairs; ++k) {
    text += std::string(k ? "," : "") + " " + kPairNames[k] + " " + std::to_string(pair_count[k]) + " (" + format_bytes(pair_host[k]) + ")";
  }
  text += "; inside a larger one, where:";
  for (int k = 0; k < kWheres; ++k) {
    text += std::string(k ? "," : "") + " " + kWhereNames[k] + " " + std::to_string(where_count[k]) + " (" + format_bytes(where_host[k]) + ")";
  }
  {
    // The four larger ones with the most inside them: what they are.
    std::vector<std::pair<size_t, std::pair<uint64_t, uint64_t>>> most(inside_of.begin(), inside_of.end());
    std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
    text += "; holding the most inside them:";
    for (size_t k = 0; k < std::min<size_t>(most.size(), 4); ++k) {
      const Texture* o = order[most[k].first];
      text += std::string(k ? ";" : "") + " " + std::to_string(o->desc.Width) + "x" + std::to_string(o->desc.Height) + "x" +
              std::to_string(o->desc.DepthOrArraySize) + " format " + std::to_string(o->desc.Format) + " levels " + std::to_string(o->layout.mips) +
              " mode " + std::to_string(o->layout.swizzle_mode) + " at 0x" + hex(o->address) + " (" + format_bytes(o->size) + " of title memory, " +
              format_bytes(o->host_bytes) + " copy, " + kStateNames[state[most[k].first]] + "): " + std::to_string(most[k].second.first) + " inside (" +
              format_bytes(most[k].second.second) + ")";
    }
  }
  text += "); by state:";
  for (int k = 0; k < kStates; ++k) {
    text += std::string(k ? "," : "") + " " + kStateNames[k] + " " + std::to_string(state_count[k]) + " (" + format_bytes(state_host[k]) + ")";
  }
  {
    // The bytes of whole, current copies (uploaded, nothing changed since), merged: the one-copy
    // census (TitleMemory::staging_census).
    // Also every texture's copied bytes, whatever its state, and the whole title range of each:
    // which test leaves the most out.
    std::vector<std::pair<uint64_t, uint64_t>> copied, any, full;
    uint64_t not_uploaded = 0, dirty = 0;
    for (const Texture* t : order) {
      if (!t->resource) continue;
      any.push_back(copied_range(*t));
      full.emplace_back(t->address, t->address + t->size);
      if (!t->uploaded) ++not_uploaded;
      else if (t->dirty) ++dirty;
      else copied.push_back(copied_range(*t));
    }
    const auto merged = [](std::vector<std::pair<uint64_t, uint64_t>>& v) {
      std::sort(v.begin(), v.end());
      std::vector<std::pair<uint64_t, uint64_t>> out;
      for (const auto& [lo, hi] : v) {
        if (!out.empty() && lo <= out.back().second) out.back().second = std::max(out.back().second, hi);
        else out.emplace_back(lo, hi);
      }
      return out;
    };
    const auto whole = merged(copied), any_copy = merged(any), all = merged(full);
    uint64_t whole_bytes = 0, all_bytes = 0;
    for (const auto& [lo, hi] : whole) whole_bytes += hi - lo;
    for (const auto& [lo, hi] : all) all_bytes += hi - lo;
    // Where those bytes lie on the CPU's side: committed private memory (the title's allocations,
    // which can be decommitted a page at a time), committed mapped views (the physical pages'
    // sections), or nothing committed.
    const auto kinds = [](const std::vector<std::pair<uint64_t, uint64_t>>& v, uint64_t out[3]) {
      out[0] = out[1] = out[2] = 0;
      for (const auto& [lo, hi] : v) {
        for (uint64_t at = lo; at < hi;) {
          MEMORY_BASIC_INFORMATION mbi{};
          if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof mbi)) {
            out[2] += hi - at;
            break;
          }
          const uint64_t end = std::min(hi, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
          out[mbi.State != MEM_COMMIT ? 2 : mbi.Type == MEM_PRIVATE ? 0 : 1] += end - at;
          at = end;
        }
      }
    };
    uint64_t whole_kinds[3], all_kinds[3];
    kinds(whole, whole_kinds);
    kinds(all, all_kinds);
    std::vector<uint64_t> pages, pages_any, pages_all;
    if (lazy_pages_under(whole, pages) && lazy_pages_under(any_copy, pages_any) && lazy_pages_under(all, pages_all)) {
      if (const std::string pc = mem::title_memory().staging_census(pages, pages_any, pages_all); !pc.empty()) {
        text += "; " + pc + " (textures not uploaded yet " + std::to_string(not_uploaded) + ", changed since " + std::to_string(dirty) +
                "; title bytes under whole, current copies " + format_bytes(whole_bytes) + " (private " + format_bytes(whole_kinds[0]) + ", mapped " +
                format_bytes(whole_kinds[1]) + ", not committed " + format_bytes(whole_kinds[2]) + "), under any texture " + format_bytes(all_bytes) +
                " (private " + format_bytes(all_kinds[0]) + ", mapped " + format_bytes(all_kinds[1]) + ", not committed " + format_bytes(all_kinds[2]) + "))";
      }
    }
  }
  text += " (" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - census_start).count()) +
          " ms, under the bindings' lock)";
  text += "; by format:";
  for (size_t k = 0; k < top.size() && k < 5; ++k) {
    text += " " + std::to_string(top[k].first) + " " + format_bytes(top[k].second.first) + " (" + std::to_string(top[k].second.second) + ")";
  }
  text += "; by swizzle mode:";
  for (const auto& [mode, m] : by_mode) text += " " + std::to_string(mode) + " " + format_bytes(m.first) + " (" + std::to_string(m.second) + ")";
  return text;
}

}  // namespace

std::string host_memory_counts() {
  std::string text;
  {
    std::lock_guard g(bindings().lock);
    uint64_t in_flight = 0;
    for (const auto& r : bindings().retired) in_flight += r.bytes;
    size_t shared = 0;
    for (const Texture& t : bindings().textures) shared += t.shared.size();
    text = "textures alive " + std::to_string(bindings().textures.size()) + " (other T#s viewing their copies " + std::to_string(shared) +
           ", made " + std::to_string(bindings().shared_views_made) + ")" + ", dropped " + std::to_string(bindings().evictions) +
           " (for the budget " + std::to_string(bindings().budget_drops) + ", of them still named in a title heap " +
           std::to_string(bindings().budget_drops_named) + ", not made for it " + std::to_string(bindings().budget_refusals) + ")" +
           " (by cause: " + bindings().drop_line() + ")" + " (" + std::to_string(bindings().evicted.size()) + " not yet released)" +
           ", T#s over memory the title holds none of, not made: " + std::to_string(bindings().nothing_held) + " asks (" +
           format_bytes(bindings().nothing_held_bytes) + ")" +
           ", upload reads on the CPU over pages with no RAM page (zeros) " + format_bytes(g_read_no_ram_bytes.load()) +
           " (of them card pages " + format_bytes(g_read_card_bytes.load()) + ")" +
           ", uploads over pages on the GPU alone (card pages, GPU-written) that waited for tiles under their other lazy-pool pages " +
           std::to_string(g_tile_waits.load()) +
           " (" + std::to_string(g_tile_wait_pages.load()) + " pages asked)" +
           ", uploads in flight " + format_bytes(in_flight) +
           " (deferred " + std::to_string(bindings().uploads_deferred) + " times; first uploads past the allowances " + std::to_string(bindings().first_uploads_past) + "), " + pool_line() + " (the safety net: " + std::to_string(bindings().chunks_drained) + " chunks set draining, " + std::to_string(bindings().moved_textures) + " textures in use moved out of them, " + format_bytes(bindings().moved_bytes) + "; " + pool_compaction_census(&bindings()) + "), " + texture_room_line() + ", buffers waiting for the release thread " +
           format_bytes(static_cast<uint64_t>(std::max<int64_t>(g_release_queued_bytes.load(), 0))) +
           ", objects let go waiting for held lists and the GPU " + std::to_string(bindings().let_go.size()) + " (" +
           std::to_string(g_later_count.load(std::memory_order_relaxed)) + " so far)" +
           ", watched writes tried again " + std::to_string(mem::retried_watched_writes()) + "; ";
    text += levels_line(bindings().textures) + "; " + texture_memory_line(bindings().textures, bindings().frames) + "; ";
  }
  text += ledger_line() + "; " + host_target_cover();
  if (const std::string more = gpu_memory_counts(); !more.empty()) text += "; " + more;
  return text;
}

}  // namespace am::rt::d3d12x

#include "runtime/d3d12x/gpu_memory.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"
#include "shader/feedback.h"
#include "shader/translate.h"
#include "runtime/memory/title_memory.h"
#include "runtime/memory/write_watch.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {
namespace {

std::atomic<uint64_t> g_storage_pages_reported{0};  // pages storage_pages_written reported to the textures

using Microsoft::WRL::ComPtr;

constexpr uint64_t kPage = 64 * 1024;
constexpr uint64_t kAddressBits = 40;
constexpr uint64_t kTableEntries = (uint64_t{1} << kAddressBits) / kPage;  // 16 Mi entries, 64 MiB
constexpr uint32_t kHeapSize = 65536;  // windows from index 1 up, texture views from the top down
static_assert(shader::kNullMemoryView == kHeapSize - 1, "the null view is the heap's top slot");

struct Window {
  uint64_t base = 0, size = 0;
  bool part = false;  // a part of a title allocation (AMERICAS_WINDOW_PARTS), not all of it
  ComPtr<ID3D12Heap> heap;
  ComPtr<ID3D12Resource> buffer;
};

void forget_memory();  // at a reattach (GpuMemory::forget)

struct GpuMemory {
  std::mutex lock;
  bool started = false, usable = false;
  ComPtr<ID3D12Device3> device;
  ComPtr<ID3D12DescriptorHeap> heap;
  // The texture views' CPU-only twins (native heaps copy views from them), with native heaps on.
  ComPtr<ID3D12DescriptorHeap> twins;
  ComPtr<ID3D12RootSignature> root, graphics_root, mesh_root, split_root;
  ComPtr<ID3D12Resource> table;   // default heap, R32 entries
  // The translated programs' feedback buffer (shader/feedback.h): a raw UAV at kFeedbackView.
  ComPtr<ID3D12Resource> feedback;
  // Uploads of entries the GPU may still copy from, each with the fence value after the lists
  // that copy them (kPending until those are submitted).
  static constexpr uint64_t kPending = UINT64_MAX;
  struct Upload {
    uint64_t fence;
    const void* list;  // the list that copies from it
    ComPtr<ID3D12Resource> resource;
  };
  std::vector<Upload> uploads;
  std::vector<Window> windows;
  // Ranges of entries changed since the last flush, and their values. Its own lock: the title
  // memory's view listener adds to it while holding the title memory's lock.
  std::mutex pending_lock;
  std::vector<std::pair<uint64_t, std::vector<uint32_t>>> pending;
  // The page table as the CPU knows it (under pending_lock), 1024 entries a chunk: which pages
  // the GPU sees (gpu_sees).
  std::unordered_map<uint64_t, std::unique_ptr<uint32_t[]>> known;
  void add_pending(uint64_t first, std::vector<uint32_t> entries) {
    for (uint64_t k = 0; k < entries.size(); ++k) {
      const uint64_t page = first + k;
      auto it = known.find(page >> 10);
      if (it == known.end()) {
        if (!entries[k]) continue;  // no chunk is made for pages that stay unmapped
        it = known.emplace(page >> 10, std::make_unique<uint32_t[]>(1024)).first;  // zeroed
      }
      uint32_t& entry = it->second[page & 1023];
      if (entry == entries[k]) continue;
      count_lazy_entry(entry, -1);
      count_lazy_entry(entries[k], +1);
      name_pool_page(entry, page, false);
      name_pool_page(entries[k], page, true);
      entry = entries[k];
    }
    pending.emplace_back(first, std::move(entries));
  }
  // Which pages of the GPU's address space show each pool page (by its entry value: the pool's
  // window or a lazy-pool chunk's), under pending_lock: a storage request that writes pool pages
  // (a page destination) names the pages, not the addresses the textures over them are at
  // (storage_pages_written).
  std::unordered_map<uint32_t, std::vector<uint64_t>> pool_page_names;
  void name_pool_page(uint32_t entry, uint64_t page, bool add) {
    if (!entry) return;
    const uint32_t window = entry >> 16;
    if (window != pool_window && !lazy_ids[window & 0xFFFF].load(std::memory_order_relaxed)) return;
    if (add) {
      pool_page_names[entry].push_back(page);
      return;
    }
    const auto it = pool_page_names.find(entry);
    if (it == pool_page_names.end()) return;
    std::erase(it->second, page);
    if (it->second.empty()) pool_page_names.erase(it);
  }
  // How many page-table entries name each lazy-pool page (by its entry value), under
  // pending_lock: a page gets video memory when the first names it and gives it back when the
  // last stops (update_tiles). `tile_changes`: the pages whose count went to or from 0.
  std::unordered_map<uint32_t, uint32_t> lazy_refs;
  std::vector<uint32_t> tile_changes;
  void count_lazy_entry(uint32_t entry, int change) {
    if (!entry || !lazy_ids[(entry >> 16) & 0xFFFF].load(std::memory_order_relaxed)) return;
    uint32_t& refs = lazy_refs[entry];
    if (change < 0 && refs == 0) return;
    if ((change > 0 && refs++ == 0) || (change < 0 && --refs == 0)) tile_changes.push_back(entry);
  }
  // The pool's views on the CPU side (first page -> pages, first pool page), for host addresses.
  std::map<uint64_t, std::pair<uint64_t, uint64_t>> pool_views;
  // The GPU's own mappings as the CPU reads them (first page -> run); their own lock.
  struct GpuRun {
    uint64_t pages, source, step;  // source 0: the GPU sees nothing there
    uint64_t view;  // where the title's CPU writes those bytes (its view of the pages; 0: none)
  };
  std::mutex gpu_runs_lock;
  std::map<uint64_t, GpuRun> gpu_runs;
  std::atomic<uint64_t> pool_mirror{0};  // the CPU address of the pool window's mirror view
  UINT step = 0;
  uint32_t next_view = shader::kFeedbackView;  // the lowest index handed out to a texture view so far (the feedback and null views above)
  std::vector<uint32_t> free_views;  // given back (release_view_slot), handed out first
  std::vector<uint32_t> live = std::vector<uint32_t>(kHeapSize / 32, 0u);  // slots in use (view_slot_bits)
  uint64_t live_generation = 0;
  void set_live(uint32_t n, bool on) {
    if (on) live[n >> 5] |= 1u << (n & 31);
    else live[n >> 5] &= ~(1u << (n & 31));
    ++live_generation;
  }
  uint32_t pool_window = 0;  // the committed physical page pool's window, once opened
  // The lazy pool (title memory's pages [0, lazy_pages)): the game streams its meshes and
  // textures into it (its 6.1 GiB allocation). Windows over it pinned in system memory took the
  // GPU's shared budget (7.3 GiB here) past its end, and the run out of memory. So the chunks
  // (kLazyChunkPages each) the GPU maps get a copy instead: a reserved buffer per chunk, with
  // memory (a 64 KiB tile, the console's page size) only behind the pages the page table names
  // (update_tiles). Whole chunks in video memory held 5.9 GiB with 2.3-2.5 GiB of it mapped
  // (run 1201-0448), and the textures they crowded out were dropped (the black world). A page's
  // copy is kept up to date from the CPU's side: all of it when it gets its tile, then what is
  // written since (storage requests' page writes, the copies and loads we make into views of
  // them: lazy_pages_written), up to kLazyUploadBytes at each page-table flush, before the
  // submission's work. Writes the GPU makes stay in the copy.
  static constexpr uint64_t kLazyChunkPages = 1024;  // 64 MiB
  static constexpr uint64_t kLazyUploadBytes = uint64_t{96} << 20;
  HANDLE lazy_section = nullptr;
  uint64_t lazy_pages = 0;
  struct LazyChunk {
    uint32_t window = UINT32_MAX;  // UINT32_MAX: refused
    uint64_t retry_at = 0;         // refused for want of room: asked again from this tick on
    ComPtr<ID3D12Resource> vram;
    const uint8_t* mirror = nullptr;  // the chunk's pages as the CPU sees them (a read-only view)
    uint64_t pages = 0;
    std::vector<uint8_t> dirty;
    uint64_t dirty_count = 0;
    std::vector<int32_t> tile;  // per page: its tile in the tile heaps (heap * kTilesPerHeap + n), -1: none
  };
  std::unordered_map<uint64_t, LazyChunk> lazy_chunks;
  std::unordered_map<uint32_t, uint64_t> lazy_by_window;  // window -> chunk
  // The tiles behind the lazy copies: heaps of kTilesPerHeap tiles, in video memory while the
  // card has room (lazy_room), else in system memory the GPU reads over the bus. Tiles are mapped
  // and unmapped on the host queue (UpdateTileMappings), in order with the submissions: the
  // console's queues all submit to that one queue.
  static constexpr uint32_t kTilesPerHeap = 1024;  // 64 MiB
  struct TileHeap {
    ComPtr<ID3D12Heap> heap;
    bool system = false;
  };
  std::vector<TileHeap> tile_heaps;
  std::vector<int32_t> free_tiles;
  uint64_t tiles_used[2] = {};  // video, system
  std::vector<uint32_t> unmap_next;  // pages no entry named at the last flush: unmapped at this one
  // Windows that are lazy-pool copies (by window number; read without the lock by gpu_sees): a
  // copy holds what was last uploaded, which the game's own CPU writes may have changed since.
  std::array<std::atomic<uint8_t>, 65536> lazy_ids{};
  std::vector<uint64_t> dirty_chunks;  // chunks with pages to upload, in the order they got them
  uint64_t lazy_uploaded = 0;
  // Room for another copy: the card's memory as DXGI reports it, all of it but a reserve of
  // kLazyReserve (Windows' own use, a target or two made next); nothing else limits the copies.
  // AMERICAS_LAZY_COPY_MB sets a ceiling of their own if one is ever wanted (unset: none).
  static constexpr uint64_t kLazyReserve = uint64_t{512} << 20;
  uint64_t lazy_bytes = 0;
  // Room in the GPU's shared (system) memory for a copy the card's own memory has no room for:
  // DXGI's shared budget, less the same reserve. A chunk the GPU maps must read what the title
  // wrote: refused, it read zeros, and a shader looping until a count it read (the world's
  // shadow cascades) never ended: the GPU timed out at the world's start in every run.
  uint64_t lazy_system_bytes = 0;
  bool lazy_system_room(uint64_t bytes) {
    present::HostGpu* gpu = present::host_gpu();
    ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO shared{};
    if (!gpu || !gpu->adapter || FAILED(gpu->adapter.As(&a3)) ||
        FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)) || !shared.Budget) {
      return false;
    }
    return shared.CurrentUsage + kLazyReserve + bytes <= shared.Budget;
  }
  bool lazy_room(uint64_t bytes, uint64_t* free_bytes) {
    static const uint64_t ceiling = [] {
      char text[24] = {};
      return GetEnvironmentVariableA("AMERICAS_LAZY_COPY_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) << 20 : 0ull;
    }();
    if (ceiling && lazy_bytes + bytes > ceiling) {
      *free_bytes = ceiling - std::min(ceiling, lazy_bytes);
      return false;
    }
    present::HostGpu* gpu = present::host_gpu();
    ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (!gpu || !gpu->adapter || FAILED(gpu->adapter.As(&a3)) || FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
        !local.Budget) {
      *free_bytes = 0;
      return true;  // no answer: as before the budget existed
    }
    const uint64_t used = local.CurrentUsage + kLazyReserve;
    *free_bytes = local.Budget > used ? local.Budget - used : 0;
    return bytes <= *free_bytes;
  }
  // A page to upload: 1 written by the CPU since its upload, 2 just given a tile (take_lazy).
  void mark_lazy(LazyChunk& c, uint64_t chunk, uint64_t page, bool fresh = false) {
    if (page >= c.pages || c.dirty[page] >= (fresh ? 2 : 1)) return;
    if (!c.dirty[page] && c.dirty_count++ == 0) dirty_chunks.push_back(chunk);
    c.dirty[page] = fresh ? 2 : 1;
  }
  uint32_t lazy_window(uint64_t chunk) {
    if (auto it = lazy_chunks.find(chunk); it != lazy_chunks.end()) {
      if (it->second.window != UINT32_MAX || !it->second.retry_at || GetTickCount64() < it->second.retry_at) return it->second.window;
      lazy_chunks.erase(it);  // refused for want of room a while ago: there may be room now
    }
    LazyChunk& c = lazy_chunks[chunk];
    const uint64_t first = chunk * kLazyChunkPages;
    if (!lazy_section || first >= lazy_pages || windows.size() + 2 >= next_view) return c.window;
    c.pages = std::min(kLazyChunkPages, lazy_pages - first);
    const uint64_t bytes = c.pages * kPage, offset = first * kPage;
    c.mirror = static_cast<const uint8_t*>(
        MapViewOfFile(lazy_section, FILE_MAP_READ, static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset), bytes));
    // A reserved buffer: no memory until update_tiles maps tiles under the pages entries name.
    // Unmapped tiles read zeros and drop writes (tiled resources tier 2 and up).
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    // Title threads map pages while a reattach is under way (forget let the device go): the chunk
    // gets its window number now, its copy is made by rebuild on the new device (run 1203-0218:
    // a null device read here).
    const bool later = lost || !device;
    if (!c.mirror || (!later && FAILED(device->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.vram))))) {
      if (c.mirror) UnmapViewOfFile(const_cast<uint8_t*>(c.mirror));
      c.mirror = nullptr;
      c.retry_at = GetTickCount64() + 1000;  // asked again (refused on a device lost meanwhile: the new one makes it)
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu memory: no video memory copy of lazy pool chunk %llu", static_cast<unsigned long long>(chunk));
      return c.window;
    }
    if (c.vram) c.vram->SetName(widen("lazy pool chunk " + std::to_string(chunk)).c_str());
    Window w;
    w.base = reinterpret_cast<uint64_t>(c.mirror);  // not a title address
    w.size = bytes;
    w.buffer = c.vram;
    if (later) {  // rebuild writes its view and marks it live, with every other window
      c.window = static_cast<uint32_t>(windows.size());
      windows.push_back(std::move(w));
    } else {
      c.window = add_window(std::move(w));
    }
    lazy_ids[c.window & 0xFFFF].store(1, std::memory_order_relaxed);
    lazy_by_window[c.window] = chunk;
    c.dirty.assign(c.pages, 0);
    c.tile.assign(c.pages, -1);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 256) {
      logf("gpu memory: window %u over lazy pool chunk %llu (%llu chunks): GPU 0x%llx, view 0x%llx", c.window,
           static_cast<unsigned long long>(chunk), static_cast<unsigned long long>(lazy_chunks.size()),
           static_cast<unsigned long long>(c.vram ? c.vram->GetGPUVirtualAddress() : 0), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(c.mirror)));
    }
    return c.window;
  }
  // Lazy pool pages the CPU's side wrote: uploaded again where the GPU has a copy. Under lock.
  void lazy_written(uint64_t index) {
    const auto it = lazy_chunks.find(index / kLazyChunkPages);
    if (it == lazy_chunks.end() || it->second.window == UINT32_MAX) return;
    mark_lazy(it->second, it->first, index % kLazyChunkPages);
  }
  // Up to kLazyUploadBytes of dirty pages into their copies, in `list` (the upkeep's, ahead of the
  // submission's work). Under lock.
  // The dirty lazy-pool pages to upload now (at most kLazyUploadBytes), their marks cleared. Taken
  // under the lock; the copying is done by record_lazy_copies with the lock released: reading a
  // page the title never touched faults, and the fault handler takes title memory's lock, which a
  // title thread mapping pages holds while it waits for ours (the hang of edbfc91's first runs).
  struct LazyCopy {
    ComPtr<ID3D12Resource> vram;  // the chunk's copy
    const uint8_t* from;          // the page in the chunk's read-only view
    uint64_t to;                  // its offset in the copy
    uint64_t index = 0;           // its page in the pool (title memory's page index)
  };
  // After a reattach: every lazy page with a tile, uploaded again by the next page-table flush
  // before any title work (upload_after_rebuild), in batches that fit the shared budget.
  std::vector<LazyCopy> rebuild_plan;
  // Another heap of tiles: in video memory while the card has room, else in system memory.
  bool grow_tiles() {
    const uint64_t bytes = uint64_t{kTilesPerHeap} * kPage;
    uint64_t free_bytes = 0;
    const bool in_video = lazy_room(bytes, &free_bytes);
    const bool in_system = !in_video && lazy_system_room(bytes);
    if (!in_video && !in_system) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        logf("gpu memory: no room for more lazy-pool tiles: the card has %s free, its shared memory none either (%s of tiles)",
             format_bytes(free_bytes).c_str(), format_bytes(lazy_bytes + lazy_system_bytes).c_str());
      }
      return false;
    }
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = bytes;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (in_system) {
      hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
      hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
      hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    }
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    TileHeap h;
    h.system = in_system;
    if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&h.heap)))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu memory: a heap of lazy-pool tiles in %s memory not made", in_system ? "system" : "video");
      return false;
    }
    h.heap->SetName(in_system ? L"lazy pool tiles (system memory)" : L"lazy pool tiles");
    ledger_track(MemoryKind::LazyTiles, h.heap.Get(), 0, 0, "tiles under the lazy pool");
    (in_system ? lazy_system_bytes : lazy_bytes) += bytes;
    const int32_t base = static_cast<int32_t>(tile_heaps.size() * kTilesPerHeap);
    tile_heaps.push_back(std::move(h));
    for (int32_t k = kTilesPerHeap - 1; k >= 0; --k) free_tiles.push_back(base + k);
    return true;
  }
  // Tiles under the lazy pages page-table entries name now, and none under those no entry has
  // named since the last flush (a flush later than the entries stopped: the table without them
  // has run by then), on the host queue ahead of this submission. Under lock.
  void update_tiles() {
    std::vector<uint32_t> map, unmap;
    {
      std::lock_guard p(pending_lock);
      if (tile_changes.empty() && unmap_next.empty()) return;
      for (const uint32_t e : unmap_next) {
        const auto it = lazy_refs.find(e);
        if (it == lazy_refs.end() || it->second == 0) unmap.push_back(e);
      }
      unmap_next.clear();
      for (const uint32_t e : tile_changes) {
        const auto it = lazy_refs.find(e);
        if (it != lazy_refs.end() && it->second) {
          map.push_back(e);
        } else {
          unmap_next.push_back(e);
          if (it != lazy_refs.end()) lazy_refs.erase(it);
        }
      }
      tile_changes.clear();
    }
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return;
    // One call per buffer and heap (mapping) or per buffer (unmapping).
    struct Group {
      std::vector<D3D12_TILED_RESOURCE_COORDINATE> at;
      std::vector<UINT> offsets;
    };
    std::map<std::pair<ID3D12Resource*, int32_t>, Group> maps;
    std::map<ID3D12Resource*, Group> unmaps;
    for (const uint32_t e : unmap) {
      const auto w = lazy_by_window.find(e >> 16);
      if (w == lazy_by_window.end()) continue;
      LazyChunk& c = lazy_chunks[w->second];
      const uint32_t page = e & 0xFFFF;
      if (page >= c.pages || c.tile[page] < 0) continue;
      unmaps[c.vram.Get()].at.push_back({page, 0, 0, 0});
      --tiles_used[tile_heaps[c.tile[page] / kTilesPerHeap].system];
      free_tiles.push_back(c.tile[page]);  // a later mapping of it comes after this unmapping on the queue
      c.tile[page] = -1;
    }
    bool full = false;
    std::vector<uint32_t> left;
    for (const uint32_t e : map) {
      const auto w = lazy_by_window.find(e >> 16);
      if (w == lazy_by_window.end()) continue;
      LazyChunk& c = lazy_chunks[w->second];
      const uint32_t page = e & 0xFFFF;
      if (page >= c.pages || c.tile[page] >= 0) continue;
      if (free_tiles.empty() && (full || !grow_tiles())) {
        full = true;
        left.push_back(e);  // tried again at the next flush: there may be room then
        continue;
      }
      const int32_t t = free_tiles.back();
      free_tiles.pop_back();
      c.tile[page] = t;
      ++tiles_used[tile_heaps[t / kTilesPerHeap].system];
      Group& g = maps[{c.vram.Get(), t / static_cast<int32_t>(kTilesPerHeap)}];
      g.at.push_back({page, 0, 0, 0});
      g.offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
      mark_lazy(c, w->second, page, true);  // its bytes, before work that reads it
    }
    if (!left.empty()) {
      std::lock_guard p(pending_lock);
      tile_changes.insert(tile_changes.end(), left.begin(), left.end());
    }
    for (auto& [resource, g] : unmaps) {
      const D3D12_TILE_RANGE_FLAGS null_range = D3D12_TILE_RANGE_FLAG_NULL;
      const UINT count = static_cast<UINT>(g.at.size());
      gpu->queue->UpdateTileMappings(resource, count, g.at.data(), nullptr, nullptr, 1, &null_range, nullptr, &count,
                                     D3D12_TILE_MAPPING_FLAG_NONE);
    }
    for (auto& [key, g] : maps) {
      const std::vector<UINT> ones(g.at.size(), 1u);
      gpu->queue->UpdateTileMappings(key.first, static_cast<UINT>(g.at.size()), g.at.data(), nullptr, tile_heaps[key.second].heap.Get(),
                                     static_cast<UINT>(g.offsets.size()), nullptr, g.offsets.data(), ones.data(),
                                     D3D12_TILE_MAPPING_FLAG_NONE);
    }
  }
  std::vector<LazyCopy> take_lazy() {
    std::vector<LazyCopy> plan;
    uint64_t bytes = 0;
    const auto take = [&](LazyChunk& c, uint64_t chunk, uint64_t k) {
      c.dirty[k] = 0;
      --c.dirty_count;
      if (c.tile[k] < 0) return;  // no memory behind it: uploaded when it gets a tile
      plan.push_back({c.vram, c.mirror + k * kPage, k * kPage, chunk * kLazyChunkPages + k});
      bytes += kPage;
    };
    // Every page that just got a tile, whatever their bytes: work in this submission may read
    // them, and a tile taken over from another page still holds that page's bytes. Capped like
    // the rest, they were read before their upload: once the world's draws ran from its first
    // frame (pipelines from the library at once), garbage meshlet data faulted the GPU (runs
    // 1202-0201 and 0206).
    for (const uint64_t chunk : dirty_chunks) {
      LazyChunk& c = lazy_chunks[chunk];
      for (uint64_t k = 0; k < c.pages; ++k) {
        if (c.dirty[k] == 2) take(c, chunk, k);
      }
    }
    // Then pages the CPU wrote since their upload (their copy holds the page's older bytes), up to
    // kLazyUploadBytes more: time per submission.
    const uint64_t fresh = bytes;
    for (size_t at = 0; at < dirty_chunks.size() && bytes - fresh + kPage <= kLazyUploadBytes; ++at) {
      LazyChunk& c = lazy_chunks[dirty_chunks[at]];
      for (uint64_t k = 0; k < c.pages && bytes - fresh + kPage <= kLazyUploadBytes; ++k) {
        if (c.dirty[k] == 1) take(c, dirty_chunks[at], k);
      }
    }
    std::erase_if(dirty_chunks, [this](uint64_t chunk) { return lazy_chunks[chunk].dirty_count == 0; });
    lazy_uploaded += bytes;
    return plan;
  }
  // Texture uploads on the GPU path over lazy-pool memory (memory-plan step 3): the GPU reads the
  // pages through their copies, so the copies of a texture's pages the CPU wrote since their last
  // copy are brought up to date in the same upkeep, ahead of the upload (record_lazy_for_uploads).
  // Before, such textures were read and detiled on the CPU, and their pages copied again at the
  // next upkeep anyway: the bytes went through the CPU twice.
  std::vector<LazyCopy> upload_plan;
  uint64_t upload_plan_pages = 0;  // in all (the memory line)
  // The page-table entries of a texture's pages (GPU addresses: the GPU's own mapping may place
  // pages where no view of the title's is): whether the GPU sees all of them as the CPU does once
  // the planned copies are made (pages of other windows are title memory itself); if so, the
  // stale lazy-pool pages among them are planned (with `all`, every one: a change only a checksum
  // found was not seen by the pages' watches). Under lock.
  bool take_lazy_for_upload(const uint32_t* entries, uint64_t count, bool all) {
    for (uint64_t k = 0; k < count; ++k) {
      if (!entries[k]) return false;
      const auto it = lazy_by_window.find(entries[k] >> 16);
      if (it == lazy_by_window.end()) continue;
      const auto c = lazy_chunks.find(it->second);
      const uint64_t page = entries[k] & 0xFFFF;
      if (c == lazy_chunks.end() || !c->second.vram || page >= c->second.pages || c->second.tile[page] < 0) return false;  // no memory behind it yet
    }
    for (uint64_t k = 0; k < count; ++k) {
      const auto it = lazy_by_window.find(entries[k] >> 16);
      if (it == lazy_by_window.end()) continue;
      const uint64_t chunk = it->second, page = entries[k] & 0xFFFF;
      LazyChunk& c = lazy_chunks[chunk];
      if (!c.dirty[page] && !all) continue;
      if (c.dirty[page]) {
        c.dirty[page] = 0;
        if (--c.dirty_count == 0) std::erase(dirty_chunks, chunk);
      }
      upload_plan.push_back({c.vram, c.mirror + page * kPage, page * kPage, chunk * kLazyChunkPages + page});
      ++upload_plan_pages;
    }
    return true;
  }
  static bool copy_guarded(void* to, const void* from, size_t size) {
    __try {
      std::memcpy(to, from, size);
      return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
    }
  }
  // A page-table entry for a pool page code (TitleMemory::pool_page_code); 0 for none. Under lock.
  uint32_t pool_entry(int64_t code) {
    if (code >= 0) return pool_window && pool_window != UINT32_MAX ? (pool_window << 16) | static_cast<uint32_t>(code) : 0u;
    if (code == -1) return 0u;
    const uint64_t index = static_cast<uint64_t>(-2 - code);
    const uint32_t w = lazy_window(index / kLazyChunkPages);
    return w == UINT32_MAX ? 0u : (w << 16) | static_cast<uint32_t>(index % kLazyChunkPages);
  }

  bool start() {
    started = true;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu || FAILED(gpu->device.As(&device))) return false;
    if (!make_device_objects()) return false;
    windows.emplace_back();  // window numbers start at 1: entry 0 means none
    usable = true;
    present::on_gpu_reattach(100, &forget_memory);  // after the views' owners have forgotten theirs
    return true;
  }

  // The shader heap (the page table's view, null views in every other slot), the page table and
  // the root signatures, on `device`.
  bool make_device_objects() {
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return fail("no shader-visible heap");
    step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (native_heaps_on()) {
      D3D12_DESCRIPTOR_HEAP_DESC td{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSize, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(device->CreateDescriptorHeap(&td, IID_PPV_ARGS(&twins)))) return fail("no heap of view twins");
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kTableEntries * 4, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&table)))) {
      return fail("no page table");
    }
    table->SetName(L"page table");
    ledger_track(MemoryKind::Scratch, table.Get(), 0, 0, "the page table");
    {
      // Committed, it reads zeros; every entry becomes the null view's (shader::kUnmappedEntry)
      // with the first flush, ahead of any other change.
      std::lock_guard p(pending_lock);
      pending.insert(pending.begin(), {0, std::vector<uint32_t>(kTableEntries, 0u)});
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_TYPELESS;
    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Buffer.NumElements = static_cast<UINT>(kTableEntries);
    sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateShaderResourceView(table.Get(), &sv, heap->GetCPUDescriptorHandleForHeapStart());
    // The null view (shader::kNullMemoryView, the heap's top slot): a raw UAV over no resource, which
    // reads zeros and drops writes. Translated programs reach title memory without a GPU window
    // through it instead of branching around the access.
    {
      D3D12_UNORDERED_ACCESS_VIEW_DESC nv{};
      nv.Format = DXGI_FORMAT_R32_TYPELESS;
      nv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      nv.Buffer.NumElements = 1;
      nv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
      // Every slot starts as the null view, not only the top one: a shader-visible heap's slots
      // hold whatever the memory held until written, and a translated program that reaches a
      // slot no window or texture view was written to (between the windows, which grow from 1 up,
      // and the texture views, from the top down) read a descriptor of garbage: its loads went
      // to addresses no resource ever had (the world-start GPU page faults).
      D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
      for (uint32_t k = 1; k < kHeapSize; ++k) {
        D3D12_CPU_DESCRIPTOR_HANDLE slot = at;
        slot.ptr += SIZE_T{k} * step;
        device->CreateUnorderedAccessView(nullptr, nullptr, &nv, slot);
      }
    }
    set_live(0, true);
    set_live(shader::kNullMemoryView, true);
    // The feedback buffer (shader/feedback.h): what translated programs report (textures they look
    // up, loop guards reached) and what they read (the frame, the loop limit). Committed: zeroed.
    // Without it its slot stays a null view: reports are dropped, reads give 0 (the default limit).
    const auto raw_buffer = [&](ComPtr<ID3D12Resource>& b, uint32_t view, uint64_t bytes, const wchar_t* name, const char* what) {
      D3D12_HEAP_PROPERTIES fp{};
      fp.Type = D3D12_HEAP_TYPE_DEFAULT;
      D3D12_RESOURCE_DESC fd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      b.Reset();
      if (SUCCEEDED(device->CreateCommittedResource(&fp, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b)))) {
        b->SetName(name);
        ledger_track(MemoryKind::Scratch, b.Get(), 0, 0, what);
        D3D12_UNORDERED_ACCESS_VIEW_DESC fv{};
        fv.Format = DXGI_FORMAT_R32_TYPELESS;
        fv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        fv.Buffer.NumElements = static_cast<UINT>(bytes / 4);
        fv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        D3D12_CPU_DESCRIPTOR_HANDLE slot = heap->GetCPUDescriptorHandleForHeapStart();
        slot.ptr += SIZE_T{view} * step;
        device->CreateUnorderedAccessView(b.Get(), nullptr, &fv, slot);
      } else {
        logf("gpu memory: no %s: translated programs' reports to it are dropped", what);
      }
      set_live(view, true);
    };
    raw_buffer(feedback, shader::kFeedbackView, shader::kFeedbackBytes, L"feedback buffer", "the translated programs' feedback buffer");

    D3D12_ROOT_PARAMETER1 params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, kUserDataConstants};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;  // the binding table, u0
    params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1 = {2, params, 0, nullptr,
                   D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED |
                       D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
      return fail("no root signature for translated programs");
    }
    // Split programs (translate.h, split mode): the compute parameters, then the threads' records
    // (u3) and four constants (b1: groups in x and y, the round).
    D3D12_ROOT_PARAMETER1 split[4]{};
    split[0] = params[0];
    split[1] = params[1];
    split[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    split[2].Descriptor = {3, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    split[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    split[3].Constants = {1, 0, 4};
    rd.Desc_1_1 = {4, split, 0, nullptr, rd.Desc_1_1.Flags};
    blob.Reset();
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&split_root)))) {
      logf("gpu memory: no root signature for split programs");
    }
    D3D12_ROOT_PARAMETER1 stages[3]{};
    stages[0].ParameterType = stages[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    stages[0].Constants = stages[1].Constants = {0, 0, kUserDataConstants};
    stages[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    stages[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    stages[2] = params[1];  // the binding table, u0, every stage
    rd.Desc_1_1 = {3, stages, 0, nullptr, rd.Desc_1_1.Flags};
    blob.Reset();
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&graphics_root)))) {
      return fail("no graphics root signature for translated programs");
    }
    // Mesh pipelines: the mesh stage's user data (up to 32 SGPRs: s0-s19 at b0, s20-s31 at b1),
    // the pixel stage's at b0, the binding table.
    D3D12_ROOT_PARAMETER1 mesh[4]{};
    mesh[0].ParameterType = mesh[1].ParameterType = mesh[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    mesh[0].Constants = {0, 0, kUserDataConstants};
    mesh[1].Constants = {1, 0, kMeshUserDataConstants - kUserDataConstants};
    mesh[2].Constants = {0, 0, kUserDataConstants};
    mesh[0].ShaderVisibility = mesh[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_MESH;
    mesh[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    mesh[3] = params[1];  // the binding table, u0, every stage
    rd.Desc_1_1 = {4, mesh, 0, nullptr,
                   D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    blob.Reset();
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mesh_root)))) {
      logf("gpu memory: no mesh root signature (mesh pipelines are not made)");
    }
    return true;
  }

  // A reattach (host_gpu.h): the lost device's objects are let go; what the CPU knows is kept
  // (the page table's entries, each window's place and number, the lazy chunks and which tile
  // each page had) and made again on the new device at the next use (rebuild). Texture views'
  // slots are all free again: their owners forgot them first (on_gpu_reattach's order).
  bool lost = false;
  void forget() {
    if (!usable) return;
    heap.Reset();
    twins.Reset();
    root.Reset();
    graphics_root.Reset();
    mesh_root.Reset();
    split_root.Reset();
    table.Reset();
    uploads.clear();
    rebuild_plan.clear();  // for the lost device's copies
    for (Window& w : windows) {
      w.buffer.Reset();
      w.heap.Reset();
    }
    for (auto& [chunk, c] : lazy_chunks) c.vram.Reset();
    for (TileHeap& t : tile_heaps) t.heap.Reset();
    device.Reset();
    lost = true;
  }

  // The window's raw view at its slot (a null view for a window not made again).
  void write_window_view(uint32_t n, const Window& w) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_TYPELESS;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = w.buffer ? static_cast<UINT>(w.size / 4) : 1u;
    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{n} * step;
    device->CreateUnorderedAccessView(w.buffer.Get(), nullptr, &uv, h);
  }

  // After forget, on the new device: everything as it was, at the same numbers (the page table's
  // entries name windows; lazy pages name tiles): title allocations and the pool opened again,
  // the lazy chunks' reserved copies made again with their tiles mapped and every mapped page
  // uploaded again, the page table uploaded again whole. Under lock.
  bool rebuild() {
    lost = false;
    usable = false;
    const uint64_t t0 = GetTickCount64();
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu || FAILED(gpu->device.As(&device))) return false;
    std::fill(live.begin(), live.end(), 0u);
    ++live_generation;
    next_view = shader::kFeedbackView;
    free_views.clear();
    if (!make_device_objects()) return false;
    for (TileHeap& t : tile_heaps) {
      D3D12_HEAP_DESC hd{};
      hd.SizeInBytes = uint64_t{kTilesPerHeap} * kPage;
      hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
      if (t.system) {
        hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
        hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      }
      hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
      if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&t.heap)))) logf("gpu memory: rebuild: a heap of lazy-pool tiles not made again");
      else ledger_track(MemoryKind::LazyTiles, t.heap.Get(), 0, 0, "tiles under the lazy pool (made again)");
    }
    uint32_t made = 0, refused = 0;
    uint64_t pages_again = 0;
    for (uint32_t n = 1; n < windows.size(); ++n) {
      Window& w = windows[n];
      const auto lazy = lazy_by_window.find(n);
      if (lazy != lazy_by_window.end()) {
        LazyChunk& c = lazy_chunks[lazy->second];
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, w.size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        if (SUCCEEDED(device->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.vram)))) {
          c.vram->SetName(widen("lazy pool chunk " + std::to_string(lazy->second)).c_str());
          w.buffer = c.vram;
          std::map<int32_t, std::pair<std::vector<D3D12_TILED_RESOURCE_COORDINATE>, std::vector<UINT>>> by_heap;
          for (uint64_t k = 0; k < c.pages; ++k) {
            const int32_t t = c.tile[k];
            if (t < 0 || !tile_heaps[t / kTilesPerHeap].heap) {
              if (t >= 0) {  // its heap was not made again: no tile
                --tiles_used[tile_heaps[t / kTilesPerHeap].system];
                c.tile[k] = -1;
              }
              continue;
            }
            auto& [at, offsets] = by_heap[t / static_cast<int32_t>(kTilesPerHeap)];
            at.push_back({static_cast<UINT>(k), 0, 0, 0});
            offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
            // Its bytes again, before work that reads it: in the rebuild's own batches
            // (upload_after_rebuild). Marked fresh, every page went in the first submission at
            // once (3.6 GiB of upload buffers): shared memory hit its budget, uploads failed
            // E_OUTOFMEMORY and the new device hung (run 1203-0336).
            rebuild_plan.push_back({c.vram, c.mirror + k * kPage, k * kPage, lazy->second * kLazyChunkPages + k});
            ++pages_again;
          }
          for (auto& [h, g] : by_heap) {
            const std::vector<UINT> ones(g.first.size(), 1u);
            gpu->queue->UpdateTileMappings(c.vram.Get(), static_cast<UINT>(g.first.size()), g.first.data(), nullptr,
                                           tile_heaps[h].heap.Get(), static_cast<UINT>(g.second.size()), nullptr, g.second.data(),
                                           ones.data(), D3D12_TILE_MAPPING_FLAG_NONE);
          }
        }
      } else if (w.size) {
        // A title allocation (or the pool's mirror view): opened in place again.
        if (n != pool_window) mem::release_for_host_write(reinterpret_cast<const void*>(w.base), w.size);
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, w.size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        if (FAILED(open_heap(w.base, w.size, !w.part, w.heap)) ||
            FAILED(device->CreatePlacedResource(w.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&w.buffer)))) {
          w.heap.Reset();
          w.buffer.Reset();
        } else {
          w.buffer->SetName(widen("window over 0x" + hex(w.base) + " (" + format_bytes(w.size) + ")").c_str());
          ledger_track(MemoryKind::Window, w.heap.Get(), w.size, n == pool_window ? 0 : w.base, "title memory opened again");
        }
      }
      (w.buffer ? made : refused) += 1;
      write_window_view(n, w);
      set_live(n, true);
    }
    {
      std::lock_guard p(pending_lock);
      pending.clear();
      pending.emplace_back(0, std::vector<uint32_t>(kTableEntries, 0u));  // every page without a window first (flush)
      for (const auto& [chunk, entries] : known) pending.emplace_back(chunk << 10, std::vector<uint32_t>(entries.get(), entries.get() + 1024));
    }
    usable = true;
    logf("gpu memory: rebuilt on the new device in %llu ms: %u windows made again (%u not), %llu lazy pages to upload again, "
         "%zu page-table chunks",
         static_cast<unsigned long long>(GetTickCount64() - t0), made, refused, static_cast<unsigned long long>(pages_again), known.size());
    return true;
  }

  bool fail(const char* why) {
    logf("gpu memory: %s", why);
    return false;
  }

  // The title allocation around `address`: its base and size (one host allocation).
  static bool allocation(uint64_t address, uint64_t& base, uint64_t& size) {
    MEMORY_BASIC_INFORMATION m;
    if (VirtualQuery(reinterpret_cast<void*>(address), &m, sizeof m) != sizeof m || m.State != MEM_COMMIT ||
        m.Type != MEM_PRIVATE) {
      return false;
    }
    base = reinterpret_cast<uint64_t>(m.AllocationBase);
    uint64_t p = base;
    while (VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof m) == sizeof m && reinterpret_cast<uint64_t>(m.AllocationBase) == base &&
           m.State != MEM_FREE) {
      p = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize;
    }
    size = p - base;
    return size != 0;
  }

  // AMERICAS_WINDOW_PARTS=1 (prototype): a window over only the 64 MiB parts of a title
  // allocation that hold what the GPU is given ([address, address + len)), opened with
  // OpenExistingHeapFromAddress1 (ID3D12Device13), not the whole allocation: opening locks every
  // page of what is opened into the PC's memory, also pages the title never touched (VMMap, run
  // 1203-0402: the 2.15 GB and 1.14 GB allocations 100% locked, 3.3 GB of the 15.9 GB RAM;
  // jaxe's inplace.rs measured the same). Pages outside the parts opened read as nothing.
  static bool window_parts() {
    static const bool on = [] {
      char v[8] = {};
      return GetEnvironmentVariableA("AMERICAS_WINDOW_PARTS", v, sizeof v) && v[0] == '1';
    }();
    return on;
  }
  static constexpr uint64_t kWindowPart = 64ull << 20;

  // A heap over title memory [base, base + size): the whole allocation from its base, or with
  // Device13 any committed part of one.
  HRESULT open_heap(uint64_t base, uint64_t size, bool whole, ComPtr<ID3D12Heap>& out) {
    if (whole) return device->OpenExistingHeapFromAddress(reinterpret_cast<void*>(base), IID_PPV_ARGS(&out));
    ComPtr<ID3D12Device13> d13;
    if (FAILED(device.As(&d13))) return E_NOINTERFACE;
    return d13->OpenExistingHeapFromAddress1(reinterpret_cast<void*>(base), size, IID_PPV_ARGS(&out));
  }

  bool open(uint64_t address, uint64_t len = 1) {
    if (!len) len = 1;
    for (size_t n = 1; n < windows.size(); ++n) {
      if (n != pool_window && address - windows[n].base < windows[n].size && address + len - windows[n].base <= windows[n].size) {
        return true;
      }
    }
    uint64_t base = 0, size = 0;
    if ((address >> kAddressBits) || !allocation(address, base, size)) return false;
    bool whole = true;
    if (window_parts() && size > kWindowPart) {
      static std::atomic<int> no_parts{-1};  // whether the device opens parts: -1 not asked
      if (no_parts.load() < 0) {
        ComPtr<ID3D12Device13> d13;
        no_parts = FAILED(device.As(&d13)) ? 1 : 0;
        logf("gpu memory: windows by part (AMERICAS_WINDOW_PARTS): %s", no_parts ? "the device has no OpenExistingHeapFromAddress1: whole allocations" : "on");
      }
      if (!no_parts) {
        const uint64_t lo = base + (address - base) / kWindowPart * kWindowPart;
        const uint64_t hi = std::min(base + size, base + ((address + len - 1 - base) / kWindowPart + 1) * kWindowPart);
        base = lo;
        size = hi - lo;
        whole = false;
      }
    }
    if (base % kPage || (base + size) >> kAddressBits || size > (uint64_t{0xFFFF} + 1) * kPage) return false;
    if (windows.size() + 1 >= next_view) return fail("no room for more windows");
    Window w;
    w.base = base;
    w.size = size;
    w.part = !whole;
    // D3D12 opens only an allocation whose pages are all read-write: one read-only page (the
    // texture write watch leaves watched pages so) and it refuses the whole allocation (the
    // title's 2.1 GiB allocation, full of textures, was refused so). Watched ranges in it are
    // released first: reported written, their textures are uploaded again.
    mem::release_for_host_write(reinterpret_cast<const void*>(base), size);
    if (FAILED(open_heap(base, size, whole, w.heap))) {
      uint64_t committed = 0;
      MEMORY_BASIC_INFORMATION m;
      for (uint64_t p = base; p < base + size && VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof m) == sizeof m;
           p = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize) {
        if (m.State == MEM_COMMIT) committed += m.RegionSize;
      }
      static std::atomic<int> told_open{0};
      if (told_open.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("gpu memory: cannot open the allocation at 0x%s (%s, %s of it committed) for the GPU", hex(base).c_str(),
             format_bytes(size).c_str(), format_bytes(committed).c_str());
      }
      return false;
    }
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(device->CreatePlacedResource(w.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&w.buffer)))) {
      return fail("no buffer over an opened allocation");
    }
    w.buffer->SetName(widen("window over 0x" + hex(base) + " (" + format_bytes(size) + ")").c_str());
    ledger_track(MemoryKind::Window, w.heap.Get(), size, base, whole ? "a title allocation opened" : "a part of a title allocation opened");
    const uint64_t gpu_at = w.buffer->GetGPUVirtualAddress();  // for a page fault's address
    const uint32_t n = add_window(std::move(w));
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
      logf("gpu memory: window %u over %s at 0x%s (%s), at GPU 0x%s", n, whole ? "the allocation" : "a part of the allocation", hex(base).c_str(),
           format_bytes(size).c_str(), hex(gpu_at).c_str());
    }
    std::vector<uint32_t> entries(size / kPage);
    for (uint32_t k = 0; k < entries.size(); ++k) entries[k] = (n << 16) | k;
    std::lock_guard p(pending_lock);
    add_pending(base / kPage, std::move(entries));
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 32) logf("gpu memory: window %u over 0x%s, %s", n, hex(base).c_str(), format_bytes(size).c_str());
    return true;
  }

  // A window's raw view at its index; returns the index.
  uint32_t add_window(Window w) {
    const uint32_t n = static_cast<uint32_t>(windows.size());
    write_window_view(n, w);
    windows.push_back(std::move(w));
    set_live(n, true);
    return n;
  }

  // The committed physical page pool as one window; console views of its pages reach the page
  // table through the title memory's listener.
  void open_pool(HANDLE section, uint64_t pages) {
    if (pool_window || !section || !pages || pages > 0x10000) return;
    Window w;
    w.size = pages * kPage;
    // A mirror view of the whole section, opened by address: it sees what every view of the
    // pool's pages holds. (Opening the section itself would lose its commit charge for good on
    // some drivers; see pool_window_wanted.)
    void* mirror = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, w.size);
    if (!mirror || FAILED(device->OpenExistingHeapFromAddress(mirror, IID_PPV_ARGS(&w.heap)))) {
      if (mirror) UnmapViewOfFile(mirror);
      fail("cannot open the physical page pool for the GPU");
      pool_window = UINT32_MAX;
      return;
    }
    w.base = reinterpret_cast<uint64_t>(mirror);  // not a title address
    pool_mirror = w.base;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, w.size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(device->CreatePlacedResource(w.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&w.buffer)))) {
      fail("no buffer over the physical page pool");
      pool_window = UINT32_MAX;
      return;
    }
    w.buffer->SetName(L"window over the physical page pool");
    ledger_track(MemoryKind::Window, w.heap.Get(), w.size, 0, "the physical page pool opened");
    const uint64_t gpu_at = w.buffer->GetGPUVirtualAddress();  // for a page fault's address
    pool_window = add_window(std::move(w));
    logf("gpu memory: window %u over the physical page pool, %s, at GPU 0x%s", pool_window, format_bytes(pages * kPage).c_str(),
         hex(gpu_at).c_str());
  }

  // A heap index for a texture view, from the top down; 0 when the heap is full.
  uint32_t allocate_view(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
    uint32_t n = 0;
    if (!free_views.empty()) {
      n = free_views.back();
      free_views.pop_back();
    } else {
      if (next_view <= windows.size() + 1) return 0;
      n = --next_view;
    }
    if (handle) {
      *handle = heap->GetCPUDescriptorHandleForHeapStart();
      handle->ptr += SIZE_T{n} * step;
    }
    set_live(n, true);
    return n;
  }

  // A slot given back: a null view in it until it is handed out again (no submitted work reads
  // it by then; one that still did would read zeros, not the memory of the texture it viewed).
  void release_view(uint32_t n) {
    if (!n || n >= kHeapSize || n >= shader::kFeedbackView || n < windows.size()) return;
    if (!(live[n >> 5] & (1u << (n & 31)))) return;  // not handed out (on this device: a reattach freed every view)
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{n} * step;
    device->CreateShaderResourceView(nullptr, &v, h);
    set_live(n, false);
    free_views.push_back(n);
  }

  void flush(ID3D12GraphicsCommandList* list) {
    std::lock_guard drain(pending_lock);
    if (present::HostGpu* gpu = present::host_gpu()) {
      std::erase_if(uploads, [gpu](const Upload& u) { return u.fence != kPending && gpu->done(u.fence); });
    }
    if (pending.empty()) return;
    size_t bytes = 0;
    for (const auto& [first, entries] : pending) bytes += entries.size() * 4;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> upload;
    // Every byte is written below: not zeroed (CREATE_NOT_ZEROED).
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&upload)))) {
      return;
    }
    upload->SetName(L"page table entries");
    ledger_track(MemoryKind::Upload, upload.Get(), 0, 0, "page table entries");
    uint8_t* p = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {table.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    size_t at = 0;
    for (const auto& [first, entries] : pending) {
      // A page without a window: the null view's entry on the GPU (shader::kUnmappedEntry).
      uint32_t* out = reinterpret_cast<uint32_t*>(p + at);
      for (size_t k = 0; k < entries.size(); ++k) out[k] = entries[k] ? entries[k] : shader::kUnmappedEntry;
      list->CopyBufferRegion(table.Get(), first * 4, upload.Get(), at, entries.size() * 4);
      at += entries.size() * 4;
    }
    upload->Unmap(0, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    pending.clear();
    uploads.push_back({kPending, list, std::move(upload)});
  }
};

GpuMemory& memory() {
  static GpuMemory* const m = new GpuMemory;
  return *m;
}

GpuMemory* ready() {
  GpuMemory& m = memory();
  if (!m.started) m.start();
  if (m.lost && !present::gpu_lost()) m.rebuild();
  return m.usable && !m.lost ? &m : nullptr;
}

void forget_memory() {
  GpuMemory& m = memory();
  std::lock_guard g(m.lock);
  m.forget();
}

// The title memory's listener: views of physical pages mapped or unmapped.
void on_view(uint64_t address, uint64_t pages, int64_t pool_page) {
  GpuMemory& m = memory();
  if (!m.pool_window || m.pool_window == UINT32_MAX || (address >> kAddressBits)) return;
  std::vector<uint32_t> entries(pages, 0u);
  if (pool_page >= 0) {
    // The committed pool's views only: the title maps views of its whole 6.1 GiB allocation (the
    // lazy pool) at its start, and windows over all of it (96 chunks) filled the GPU's shared
    // memory budget and paged the run to a crawl. Lazy pages get windows where the title maps
    // them for the GPU itself (map_gpu_pages).
    std::lock_guard g(m.lock);
    for (uint64_t k = 0; k < pages; ++k) entries[k] = m.pool_entry(pool_page + static_cast<int64_t>(k));
  }
  std::lock_guard p(m.pending_lock);
  const uint64_t first = address / kPage;
  m.pool_views.erase(m.pool_views.lower_bound(first), m.pool_views.lower_bound(first + pages));
  if (pool_page >= 0) m.pool_views[first] = {pages, static_cast<uint64_t>(pool_page)};  // (the committed pool's: host addresses)
  m.add_pending(first, std::move(entries));
}

// Opens the pool once it exists (the title makes it when it first asks for pages). The section
// is asked for before the GPU memory's lock is taken: the title memory's lock comes first.
// The pool window. OpenExistingHeapFromFileMapping on the pool's section lost the section's
// whole commit charge for good on the development PC's AMD driver (a gigabyte a run, even with
// everything released before exit, until the system ran out of commit and the device was
// lost), so open_pool opens a mirror view by address instead, which loses nothing.
// AMERICAS_NO_GPU_POOL_WINDOW=1 leaves the pool without a window (shaders read zeros there).
bool pool_window_wanted() {
  static const bool wanted = GetEnvironmentVariableA("AMERICAS_NO_GPU_POOL_WINDOW", nullptr, 0) == 0;
  return wanted;
}

void open_pool_if_ready() {
  GpuMemory& m = memory();
  if (m.pool_window) return;
  if (!pool_window_wanted()) {
    std::lock_guard g(m.lock);
    if (!m.pool_window) {
      m.pool_window = UINT32_MAX;
      logf("gpu memory: no window over the physical page pool (AMERICAS_NO_GPU_POOL_WINDOW)");
    }
    return;
  }
  mem::TitleMemory& tm = mem::title_memory();
  HANDLE section = tm.gpu_pool_section();
  const uint64_t pages = tm.gpu_pool_pages();
  uint64_t lazy_pages = 0;
  HANDLE lazy = tm.lazy_pool_section(&lazy_pages);
  if (!section) return;
  {
    std::lock_guard g(m.lock);
    GpuMemory* r = ready();
    if (!r || r->pool_window) return;
    r->lazy_section = lazy;
    r->lazy_pages = lazy_pages;
    r->open_pool(section, pages);
    if (!r->pool_window || r->pool_window == UINT32_MAX) return;
  }
  tm.set_view_listener(&on_view);  // tells the views there are now, then every change
  tm.set_pages_written(&storage_pages_written);
}

}  // namespace

bool open_gpu_window(uint64_t address) {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m && m->open(address);
}

ID3D12DescriptorHeap* translated_shader_heap() {
  // Made once per device (a reattach makes it again): kept with its generation.
  static std::atomic<ID3D12DescriptorHeap*> made{nullptr};
  static std::atomic<uint32_t> made_for{UINT32_MAX};
  const uint32_t generation = present::gpu_generation();
  if (made_for.load(std::memory_order_acquire) == generation) {
    if (ID3D12DescriptorHeap* h = made.load(std::memory_order_acquire)) return h;
  }
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  ID3D12DescriptorHeap* h = m ? m->heap.Get() : nullptr;
  if (h) {
    made.store(h, std::memory_order_release);
    made_for.store(generation, std::memory_order_release);
  }
  return h;
}

ID3D12Resource* feedback_buffer() {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->feedback.Get() : nullptr;
}

ID3D12RootSignature* translated_root_signature() {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->root.Get() : nullptr;
}

ID3D12RootSignature* translated_graphics_root_signature() {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->graphics_root.Get() : nullptr;
}

ID3D12RootSignature* translated_split_root_signature() {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->split_root.Get() : nullptr;
}

ID3D12RootSignature* translated_mesh_root_signature() {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->mesh_root.Get() : nullptr;
}

D3D12_GPU_VIRTUAL_ADDRESS host_gpu_address(uint64_t address, uint64_t size) {
  if (!size || (address >> kAddressBits)) return 0;
  open_pool_if_ready();
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  if (!m) return 0;
  if (m->open(address, size)) {
    for (size_t n = 1; n < m->windows.size(); ++n) {
      const Window& w = m->windows[n];
      if (n != m->pool_window && address - w.base < w.size && address + size - w.base <= w.size) {
        return w.buffer->GetGPUVirtualAddress() + (address - w.base);
      }
    }
  }
  if (!m->pool_window || m->pool_window == UINT32_MAX) return 0;
  std::lock_guard p(m->pending_lock);
  const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
  auto it = m->pool_views.upper_bound(page);
  if (it == m->pool_views.begin()) return 0;
  --it;
  const auto& [first, view] = *it;
  if (page - first >= view.first || last - first >= view.first) return 0;  // not all in one view
  return m->windows[m->pool_window].buffer->GetGPUVirtualAddress() + (view.second + (page - first)) * kPage + address % kPage;
}

bool host_buffer_at(uint64_t address, uint64_t size, ID3D12Resource** resource, uint64_t* offset) {
  *resource = nullptr;
  *offset = 0;
  if (!size || (address >> kAddressBits)) return false;
  open_pool_if_ready();
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  if (!m) return false;
  if (m->open(address, size)) {
    for (size_t n = 1; n < m->windows.size(); ++n) {
      const Window& w = m->windows[n];
      if (n != m->pool_window && address - w.base < w.size && address + size - w.base <= w.size) {
        *resource = w.buffer.Get();
        *offset = address - w.base;
        return true;
      }
    }
  }
  if (!m->pool_window || m->pool_window == UINT32_MAX) return false;
  std::lock_guard p(m->pending_lock);
  const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
  auto it = m->pool_views.upper_bound(page);
  if (it == m->pool_views.begin()) return false;
  --it;
  const auto& [first, view] = *it;
  if (page - first >= view.first || last - first >= view.first) return false;  // not all in one view
  *resource = m->windows[m->pool_window].buffer.Get();
  *offset = (view.second + (page - first)) * kPage + address % kPage;
  return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE view_slot_twin(uint32_t index) {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  if (!m || !m->twins || !index || index >= kHeapSize) return {};
  D3D12_CPU_DESCRIPTOR_HANDLE h = m->twins->GetCPUDescriptorHandleForHeapStart();
  h.ptr += SIZE_T{index} * m->step;
  return h;
}

void twin_srv(uint32_t index, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view) {
  if (!native_heaps_on()) return;
  const D3D12_CPU_DESCRIPTOR_HANDLE h = view_slot_twin(index);
  if (!h.ptr) return;
  std::lock_guard g(memory().lock);
  if (GpuMemory* m = ready()) m->device->CreateShaderResourceView(resource, view, h);
}

void twin_uav(uint32_t index, ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* view) {
  if (!native_heaps_on()) return;
  const D3D12_CPU_DESCRIPTOR_HANDLE h = view_slot_twin(index);
  if (!h.ptr) return;
  std::lock_guard g(memory().lock);
  if (GpuMemory* m = ready()) m->device->CreateUnorderedAccessView(resource, nullptr, view, h);
}

uint32_t allocate_view_slot(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  return m ? m->allocate_view(handle) : 0;
}

void release_view_slot(uint32_t index) {
  if (!index) return;
  native_view_slot_released(index);  // host slots copied from its view: made null at their next use
  std::lock_guard g(memory().lock);
  if (GpuMemory* m = ready()) m->release_view(index);
}

void view_slot_bits(std::vector<uint32_t>& bits, uint64_t* generation) {
  std::lock_guard g(memory().lock);
  GpuMemory* m = ready();
  if (!m) {
    bits.clear();
    return;
  }
  bits = m->live;
  if (generation) *generation = m->live_generation;
}

namespace {

// Drops the runs' pages in [first, first + count), cutting the runs that reach into it.
void cut_gpu_runs(std::map<uint64_t, GpuMemory::GpuRun>& runs, uint64_t first, uint64_t count) {
  const uint64_t end = first + count;
  const auto rest = [](const GpuMemory::GpuRun& r, uint64_t skip) {
    return GpuMemory::GpuRun{r.pages - skip, r.source ? r.source + skip * r.step : 0, r.step, r.view ? r.view + skip * r.step : 0};
  };
  auto it = runs.lower_bound(first);
  if (it != runs.begin()) {
    auto before = std::prev(it);
    const GpuMemory::GpuRun r = before->second;
    const uint64_t r_end = before->first + r.pages;
    if (r_end > first) {
      before->second.pages = first - before->first;
      if (r_end > end) runs[end] = rest(r, end - before->first);
    }
  }
  for (it = runs.lower_bound(first); it != runs.end() && it->first < end;) {
    const GpuMemory::GpuRun r = it->second;
    const uint64_t at = it->first;
    it = runs.erase(it);
    if (at + r.pages > end) {
      runs[end] = rest(r, end - at);
      break;
    }
  }
}

// The CPU side of a GPU mapping: each page's bytes (the committed pool's mirror for its pages,
// else the source view), as runs.
void record_gpu_runs(GpuMemory& m, uint64_t address, const int64_t* pages, uint64_t count, uint64_t source, uint64_t source_step) {
  const uint64_t mirror = m.pool_mirror.load();
  std::vector<uint64_t> at(count), view(count);
  for (uint64_t k = 0; k < count; ++k) {
    view[k] = source ? source + k * source_step : 0;
    at[k] = mirror && pages[k] >= 0 ? mirror + static_cast<uint64_t>(pages[k]) * kPage : view[k];
  }
  std::lock_guard g(m.gpu_runs_lock);
  const uint64_t first = address / kPage;
  cut_gpu_runs(m.gpu_runs, first, count);
  for (uint64_t k = 0; k < count;) {
    uint64_t step = 0;
    if (k + 1 < count) step = !at[k] ? 0 : at[k + 1] == at[k] + kPage ? kPage : 0;
    uint64_t j = k + 1;
    while (j < count && at[j] == (at[k] ? at[k] + (j - k) * step : 0) && view[j] == (view[k] ? view[k] + (j - k) * step : 0)) ++j;
    m.gpu_runs[first + k] = {j - k, at[k], step, view[k]};
    k = j;
  }
}

}  // namespace

const void* gpu_bytes_at(uint64_t address, uint64_t* bytes) {
  GpuMemory& m = memory();
  const uint64_t page = address / kPage, offset = address % kPage;
  std::lock_guard g(m.gpu_runs_lock);
  auto next = m.gpu_runs.upper_bound(page);
  if (next != m.gpu_runs.begin()) {
    const auto& [first, run] = *std::prev(next);
    if (page - first < run.pages) {
      const uint64_t k = page - first;
      *bytes = (run.step ? run.pages - k : 1) * kPage - offset;
      return run.source ? reinterpret_cast<const void*>(run.source + k * run.step + offset) : nullptr;
    }
  }
  *bytes = next == m.gpu_runs.end() ? UINT64_MAX - address : next->first * kPage - address;
  return reinterpret_cast<const void*>(address);
}

bool gpu_write_ranges(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>& out) {
  GpuMemory& m = memory();
  std::lock_guard g(m.gpu_runs_lock);
  for (uint64_t at = address, end = address + size; at < end;) {
    const uint64_t page = at / kPage, offset = at % kPage;
    uint64_t from = at, bytes = 0;
    auto next = m.gpu_runs.upper_bound(page);
    bool in_run = false;
    if (next != m.gpu_runs.begin()) {
      const auto& [first, run] = *std::prev(next);
      if (page - first < run.pages) {
        const uint64_t k = page - first;
        if (!run.view) return false;
        in_run = true;
        from = run.view + k * run.step + offset;
        bytes = (run.step ? run.pages - k : 1) * kPage - offset;
      }
    }
    if (!in_run) bytes = next == m.gpu_runs.end() ? end - at : next->first * kPage - at;
    const uint64_t n = std::min(bytes, end - at);
    if (!out.empty() && out.back().second == from) {
      out.back().second += n;
    } else {
      out.emplace_back(from, from + n);
    }
    at += n;
  }
  return true;
}

void map_gpu_pages(uint64_t address, const int64_t* pages, uint64_t count, uint64_t source, uint64_t source_step) {
  open_pool_if_ready();
  GpuMemory& m = memory();
  if (!(address >> kAddressBits) && address % kPage == 0) record_gpu_runs(m, address, pages, count, source, source_step);
  if (!m.pool_window || m.pool_window == UINT32_MAX || (address >> kAddressBits) || address % kPage) return;
  std::vector<uint32_t> entries(count, 0u);
  {
    std::lock_guard g(m.lock);
    for (uint64_t k = 0; k < count; ++k) entries[k] = m.pool_entry(pages[k]);
  }
  std::lock_guard p(m.pending_lock);
  m.add_pending(address / kPage, std::move(entries));
}

void storage_pages_written(const int64_t* codes, uint64_t count) {
  lazy_pool_pages_written(codes, count);
  // The GPU addresses that show these pages: textures there are uploaded again. Before, only
  // requests into addresses were reported: a texture over pages a page destination filled after
  // it was made (the title streams most textures so) kept what was there when it was made,
  // unless a checksum noticed (watched textures are not checksummed: the write watch sees only
  // writes through the title's views, not ours into the pages).
  // AMERICAS_STORAGE_PAGE_TEXTURES=0: not reported (as before 2026-12-03).
  static const bool report = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_STORAGE_PAGE_TEXTURES", text, sizeof text) && text[0] == '0');
  }();
  if (!report) return;
  GpuMemory& m = memory();
  std::vector<uint64_t> pages;
  {
    std::lock_guard g(m.lock);
    std::lock_guard p(m.pending_lock);
    if (m.pool_page_names.empty()) return;
    for (uint64_t k = 0; k < count; ++k) {
      uint32_t entry = 0;
      if (codes[k] >= 0) {
        if (m.pool_window && m.pool_window != UINT32_MAX && codes[k] <= 0xFFFF) entry = (m.pool_window << 16) | static_cast<uint32_t>(codes[k]);
      } else if (codes[k] <= -2) {
        const uint64_t index = static_cast<uint64_t>(-2 - codes[k]);
        const auto c = m.lazy_chunks.find(index / GpuMemory::kLazyChunkPages);
        if (c != m.lazy_chunks.end() && c->second.window != UINT32_MAX) {
          entry = (c->second.window << 16) | static_cast<uint32_t>(index % GpuMemory::kLazyChunkPages);
        }
      }
      if (const auto it = m.pool_page_names.find(entry); entry && it != m.pool_page_names.end()) {
        pages.insert(pages.end(), it->second.begin(), it->second.end());
      }
    }
  }
  if (pages.empty()) return;
  std::sort(pages.begin(), pages.end());
  pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
  g_storage_pages_reported.fetch_add(pages.size(), std::memory_order_relaxed);
  for (size_t k = 0; k < pages.size();) {
    size_t run = 1;
    while (k + run < pages.size() && pages[k + run] == pages[k] + run) ++run;
    notify_storage_write(pages[k] * kPage, run * kPage);
    k += run;
  }
}

void lazy_pool_pages_written(const int64_t* codes, uint64_t count) {
  GpuMemory& m = memory();
  std::lock_guard g(m.lock);
  if (m.lazy_chunks.empty()) return;
  for (uint64_t k = 0; k < count; ++k) {
    if (codes[k] <= -2) m.lazy_written(static_cast<uint64_t>(-2 - codes[k]));
  }
}

namespace {
std::atomic<uint64_t> g_watched_output{0};
const char* g_watched_what = "";
bool page_table_maps(uint64_t address, uint64_t size, bool lazy_too);
void read_guarded(const void* from, void* to, size_t size) {
  __try {
    std::memcpy(to, from, size);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(to, 0, size);
  }
}
}  // namespace

void watch_gpu_output(uint64_t address, const char* what) {
  g_watched_what = what;
  g_watched_output.store(address, std::memory_order_relaxed);
}

void lazy_pool_range_written(uint64_t address, uint64_t size) {
  if (!size || (address >> kAddressBits)) return;
  if (const uint64_t watched = g_watched_output.load(std::memory_order_relaxed);
      watched && watched / kPage >= address / kPage && watched / kPage <= (address + size - 1) / kPage) {
    static std::atomic<int> told{0};
    const bool lazy = page_table_maps(watched, 16, true) && !page_table_maps(watched, 16, false);
    if (told.fetch_add(1, std::memory_order_relaxed) < 24) {
      float cpu[4] = {};
      read_guarded(reinterpret_cast<const void*>(watched), cpu, sizeof cpu);
      logf("gpu memory: the CPU wrote 0x%llx+%llu, in the page of %s at 0x%llx (%s): its page is copied again from CPU memory, which "
           "holds %g %g %g %g there",
           static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), g_watched_what, static_cast<unsigned long long>(watched),
           lazy ? "a lazy-pool copy: the GPU's value is replaced" : "not a lazy-pool copy", cpu[0], cpu[1], cpu[2], cpu[3]);
    }
  }
  {
    GpuMemory& m = memory();
    std::lock_guard g(m.lock);
    if (m.lazy_chunks.empty()) return;
  }
  const uint64_t first = address / kPage, last = (address + size - 1) / kPage;
  if (last - first > 4096) return;  // not a view of the pool (64 KiB pages: 256 MiB)
  std::vector<int64_t> codes(last - first + 1);
  mem::title_memory().gpu_pages_at(first * kPage, codes.size(), codes.data());
  lazy_pool_pages_written(codes.data(), codes.size());
}

namespace {

// Whether the page table maps [address, address + size); with `lazy_too` false, pages mapped to a
// lazy-pool copy count as not mapped.
bool page_table_maps(uint64_t address, uint64_t size, bool lazy_too) {
  if (!size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return false;
  GpuMemory& m = memory();
  std::lock_guard p(m.pending_lock);
  for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last; ++page) {
    auto it = m.known.find(page >> 10);
    if (it == m.known.end() || !it->second || !it->second[page & 1023]) return false;
    if (!lazy_too && m.lazy_ids[(it->second[page & 1023] >> 16) & 0xFFFF].load(std::memory_order_relaxed)) return false;
  }
  return true;
}

}  // namespace

// A lazy-pool copy is not the current view for those who read title memory through the page table
// to copy it elsewhere on the CPU's behalf (texture uploads): the game's CPU may have written it
// since (the loading video's planes came out green so); they read title memory itself instead.
bool gpu_sees(uint64_t address, uint64_t size) { return page_table_maps(address, size, false); }

// The GPU's own work (copies of title memory recorded in lists) reads and writes the copy, which
// holds what earlier GPU work wrote there and title memory does not: a copy made on the CPU from
// title memory instead put stale bytes over the GPU's results.
bool gpu_maps(uint64_t address, uint64_t size) { return page_table_maps(address, size, true); }

void page_table_submitted(uint64_t fence_value, const void* list) {
  std::lock_guard g(memory().lock);
  for (auto& u : memory().uploads) {
    if (u.fence == GpuMemory::kPending && u.list == list) u.fence = fence_value;
  }
}

namespace {

// Every view of the plan's pages watched (read-only until written): a title write after the copy
// marks its page to be copied again (record_lazy_copies says why). AMERICAS_LAZY_WATCH=0: off.
void watch_lazy_views(const std::vector<GpuMemory::LazyCopy>& plan) {
  static const bool watch_lazy = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_LAZY_WATCH", text, sizeof text) && text[0] == '0');
  }();
  if (!watch_lazy || plan.empty()) return;
  std::vector<uint64_t> indices;
  indices.reserve(plan.size());
  for (const GpuMemory::LazyCopy& c : plan) indices.push_back(c.index);
  std::sort(indices.begin(), indices.end());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  std::vector<std::pair<uint64_t, uint64_t>> views;
  mem::title_memory().views_of_pages(indices, views);
  for (const auto& [first, end] : views) mem::watch_view_writes(first, end - first);
}

// After a reattach, the lazy pages' bytes into the new device's copies before the upkeep's list
// (and the title's work after it) runs: in batches through one upload buffer, each submitted and
// waited for before the next, a batch as large as DXGI's shared budget has room for (less the
// lazy pool's reserve), at least a chunk. With the GPU memory's lock not held (copying a page
// the title never touched faults into title memory's handler: record_lazy_copies).
void upload_after_rebuild(const std::vector<GpuMemory::LazyCopy>& plan) {
  present::HostGpu* gpu = present::host_gpu();
  if (plan.empty() || !gpu) return;
  const uint64_t t0 = GetTickCount64();
  watch_lazy_views(plan);
  uint64_t room = GpuMemory::kLazyChunkPages * kPage;
  ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO shared{};
  if (SUCCEEDED(gpu->adapter.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)) &&
      shared.Budget > shared.CurrentUsage + GpuMemory::kLazyReserve) {
    room = std::max(room, shared.Budget - shared.CurrentUsage - GpuMemory::kLazyReserve);
  }
  const size_t per = static_cast<size_t>(std::min<uint64_t>(plan.size(), room / kPage));
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, per * kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                         D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> upload;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  uint8_t* p = nullptr;
  if (FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&upload))) ||
      FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&p))) ||
      FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
    logf("gpu memory: after the rebuild, no upload buffer of %s or list for the lazy pages (they read zeros until the title writes them)",
         format_bytes(per * kPage).c_str());
    return;
  }
  ledger_track(MemoryKind::Upload, upload.Get(), 0, 0, "lazy pool pages after a rebuild");
  upload->SetName(L"lazy pool pages after a reattach");
  size_t batches = 0;
  for (size_t at = 0; at < plan.size(); at += per) {
    const size_t n = std::min(per, plan.size() - at);
    constexpr size_t kBatch = 16;
    run_on_upload_workers((n + kBatch - 1) / kBatch, [&](size_t b) {
      for (size_t k = b * kBatch; k < std::min(n, (b + 1) * kBatch); ++k) {
        if (!GpuMemory::copy_guarded(p + k * kPage, plan[at + k].from, kPage)) std::memset(p + k * kPage, 0, kPage);
      }
    });
    if (batches) {
      allocator->Reset();
      list->Reset(allocator.Get(), nullptr);
    }
    ID3D12Resource* open = nullptr;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    for (size_t k = 0; k < n; ++k) {
      const GpuMemory::LazyCopy& c = plan[at + k];
      if (c.vram.Get() != open) {
        if (open) {
          b.Transition = {open, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
          list->ResourceBarrier(1, &b);
        }
        open = c.vram.Get();
        b.Transition = {open, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        list->ResourceBarrier(1, &b);
      }
      list->CopyBufferRegion(open, c.to, upload.Get(), k * kPage, kPage);
    }
    if (open) {
      b.Transition = {open, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
      list->ResourceBarrier(1, &b);
    }
    if (FAILED(list->Close())) break;
    ID3D12CommandList* lists[] = {list.Get()};
    gpu->wait(gpu->submit(1, lists));  // the buffer is written again for the next batch
    ++batches;
  }
  upload->Unmap(0, nullptr);
  logf("gpu memory: after the rebuild, %zu lazy pages (%s) uploaded again in %zu batches of up to %s in %llu ms", plan.size(),
       format_bytes(plan.size() * kPage).c_str(), batches, format_bytes(per * kPage).c_str(),
       static_cast<unsigned long long>(GetTickCount64() - t0));
}

// Lazy-pool pages into their video memory copies, in `list` (the upkeep's, which only the
// submitting thread records into), with the GPU memory's lock not held (GpuMemory::take_lazy).
void record_lazy_copies(ID3D12GraphicsCommandList* list, const std::vector<GpuMemory::LazyCopy>& plan) {
  present::HostGpu* gpu = present::host_gpu();
  if (plan.empty() || !gpu) return;
  // In upload buffers of a chunk's size at most (the world's first frames take gigabytes at once).
  if (plan.size() > GpuMemory::kLazyChunkPages) {
    for (size_t at = 0; at < plan.size(); at += GpuMemory::kLazyChunkPages) {
      const size_t end = std::min(plan.size(), at + static_cast<size_t>(GpuMemory::kLazyChunkPages));
      record_lazy_copies(list, std::vector<GpuMemory::LazyCopy>(plan.begin() + static_cast<std::ptrdiff_t>(at),
                                                                plan.begin() + static_cast<std::ptrdiff_t>(end)));
    }
    return;
  }
  const uint64_t bytes = plan.size() * kPage;
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                         D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> upload;
  uint8_t* p = nullptr;
  // Every page is copied in below: not zeroed (CREATE_NOT_ZEROED).
  if (FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&upload))) ||
      FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&p)))) {
    return;
  }
  upload->SetName(L"lazy pool pages");
  ledger_track(MemoryKind::Upload, upload.Get(), 0, 0, "lazy pool pages");
  ID3D12Resource* open = nullptr;  // the copy in COPY_DEST now
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  // The pages' bytes on every upload worker (a world start's first upkeep copied hundreds of MiB
  // here on one thread: 500 ms, run 1202-0315); pages the title has not touched are not committed
  // in the section and read as zeros.
  // Before the bytes are read: every view of these pages is watched (read-only until written), so
  // a write of the title's after this copy marks the page to be copied again (check_live hands
  // the written ranges to lazy_pool_range_written). Without it only storage writes and our own
  // copies reached the copy: what the title's CPU wrote into the lazy pool itself (characters'
  // hair and clothes, rewritten each frame) stayed as first copied, and those meshes stretched
  // into spikes (the reference's lesson: VIctory-Belobug-AMD watch.rs, "parts of moving vehicles
  // left behind and stretched": guard every view of a page). AMERICAS_LAZY_WATCH=0 turns it off.
  watch_lazy_views(plan);
  constexpr size_t kBatch = 16;
  run_on_upload_workers((plan.size() + kBatch - 1) / kBatch, [&](size_t b) {
    for (size_t k = b * kBatch; k < std::min(plan.size(), (b + 1) * kBatch); ++k) {
      if (!GpuMemory::copy_guarded(p + k * kPage, plan[k].from, kPage)) std::memset(p + k * kPage, 0, kPage);
    }
  });
  for (size_t k = 0; k < plan.size(); ++k) {
    const GpuMemory::LazyCopy& c = plan[k];
    if (c.vram.Get() != open) {
      if (open) {
        b.Transition = {open, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
        list->ResourceBarrier(1, &b);
      }
      open = c.vram.Get();
      b.Transition = {open, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
      list->ResourceBarrier(1, &b);
    }
    list->CopyBufferRegion(open, c.to, upload.Get(), k * kPage, kPage);
  }
  if (open) {
    b.Transition = {open, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
    list->ResourceBarrier(1, &b);
  }
  upload->Unmap(0, nullptr);
  std::lock_guard g(memory().lock);
  if (GpuMemory* m = ready()) {
    std::lock_guard p2(m->pending_lock);
    m->uploads.push_back({GpuMemory::kPending, list, std::move(upload)});
  }
}

}  // namespace

void flush_page_table(ID3D12GraphicsCommandList* list) {
  open_pool_if_ready();
  std::vector<GpuMemory::LazyCopy> plan, again;
  {
    std::lock_guard g(memory().lock);
    if (GpuMemory* m = ready()) {
      again.swap(m->rebuild_plan);
      m->update_tiles();
      plan = m->take_lazy();
      m->flush(list);
    }
  }
  upload_after_rebuild(again);  // submitted and done before `list`
  record_lazy_copies(list, plan);
}

bool lazy_copies_for_upload(uint64_t address, uint64_t size, bool all_pages) {
  static const bool on = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_LAZY_GPU_UPLOADS", text, sizeof text) && text[0] == '0');
  }();
  if (!on || !size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return false;
  const uint64_t first = address / kPage, last = (address + size - 1) / kPage;
  if (last - first >= GpuMemory::kLazyChunkPages) return false;
  GpuMemory& m = memory();
  std::vector<uint32_t> entries(last - first + 1);
  {
    std::lock_guard p(m.pending_lock);
    for (uint64_t page = first; page <= last; ++page) {
      auto it = m.known.find(page >> 10);
      entries[page - first] = it == m.known.end() || !it->second ? 0u : it->second[page & 1023];
    }
  }
  std::lock_guard g(m.lock);
  return ready() && !m.lazy_chunks.empty() && m.take_lazy_for_upload(entries.data(), entries.size(), all_pages);
}

void record_lazy_for_uploads(ID3D12GraphicsCommandList* list) {
  std::vector<GpuMemory::LazyCopy> plan;
  {
    std::lock_guard g(memory().lock);
    if (GpuMemory* m = ready()) plan.swap(m->upload_plan);
  }
  record_lazy_copies(list, plan);
}

// What GPU memory of ours is alive, for the memory line: the lazy-pool copies' tiles (in use,
// in video and in system memory, of the heaps made), the windows over title memory, the page
// table.
std::string gpu_memory_counts() {
  GpuMemory& m = memory();
  std::lock_guard g(m.lock);
  if (!m.usable) return std::string();
  uint64_t windows = 0, window_bytes = 0;
  for (uint32_t n = 0; n < m.windows.size(); ++n) {
    if (m.lazy_by_window.count(n) || !m.windows[n].buffer) continue;
    ++windows;
    window_bytes += m.windows[n].size;
  }
  return "lazy-pool copies: " + std::to_string(m.lazy_chunks.size()) + " chunks, tiles in use " + format_bytes(m.tiles_used[0] * kPage) +
         " in video memory (of " + format_bytes(m.lazy_bytes) + "), " + format_bytes(m.tiles_used[1] * kPage) + " in system memory (of " +
         format_bytes(m.lazy_system_bytes) + "); other windows " + std::to_string(windows) + " (" + format_bytes(window_bytes) +
         "); page table " + format_bytes(kTableEntries * 4) + "; lazy pages copied for GPU-path uploads " +
         format_bytes(m.upload_plan_pages * kPage) + "; storage-written pages reported to the textures " +
         std::to_string(g_storage_pages_reported.load(std::memory_order_relaxed)) + " (mapped " +
         std::to_string(m.pool_page_names.size()) + " pool pages)";
}

// Frame lab (replay.cpp "vram <which>"): an experiment, not the game's path. The windows over
// title memory (system memory the GPU reads over the bus) copied whole into video memory and
// their views pointed at the copies, so a replay times the frame as if that memory lived on the
// card (the title stands still in the lab: no CPU write is missed). `which`: "all", "pool" (the
// physical page pool), "big" (windows of 64 MiB and more), a window number, or "off" (the views
// back over title memory; what replays wrote into the copies is dropped). Under the lab only.
std::string lab_windows_in_vram(const std::string& asked) {
  const bool force = !asked.empty() && asked.back() == '!';
  const std::string which = force ? asked.substr(0, asked.size() - 1) : asked;
  GpuMemory& m = memory();
  std::lock_guard g(m.lock);
  present::HostGpu* gpu = present::host_gpu();
  if (!m.usable || !gpu) return "no GPU memory";
  static std::map<uint32_t, ComPtr<ID3D12Resource>> saved;  // window -> its buffer over title memory
  gpu->wait_idle();
  if (which == "off") {
    for (auto& [n, buffer] : saved) {
      m.windows[n].buffer = buffer;
      m.write_window_view(n, m.windows[n]);
    }
    const size_t back = saved.size();
    saved.clear();
    return std::to_string(back) + " windows over title memory again";
  }
  ComPtr<IDXGIAdapter3> a3;
  gpu->adapter.As(&a3);
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
    return "no list";
  }
  const uint32_t number = std::strtoul(which.c_str(), nullptr, 10);
  uint64_t copied = 0, left_bytes = 0;
  size_t made = 0, left = 0;
  std::vector<std::pair<uint32_t, ComPtr<ID3D12Resource>>> copies;
  for (uint32_t n = 1; n < m.windows.size(); ++n) {
    Window& w = m.windows[n];
    if (m.lazy_by_window.count(n) || !w.buffer || saved.count(n)) continue;
    const bool pick = which == "all" || (which == "pool" && n == m.pool_window) || (which == "big" && w.size >= (64ull << 20)) ||
                      (number && n == number);
    if (!pick) continue;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (!force && a3 && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) && local.Budget &&
        local.CurrentUsage + w.size > local.Budget) {
      ++left;
      left_bytes += w.size;
      continue;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, w.size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> copy;
    if (FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&copy)))) {
      ++left;
      left_bytes += w.size;
      continue;
    }
    copy->SetName(widen("lab: window " + std::to_string(n) + " in video memory").c_str());
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {copy.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(copy.Get(), 0, w.buffer.Get(), 0, w.size);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    copies.emplace_back(n, std::move(copy));
    copied += w.size;
    ++made;
  }
  if (FAILED(list->Close())) return "the list did not close";
  ID3D12CommandList* lists[] = {list.Get()};
  const uint64_t t0 = GetTickCount64();
  gpu->wait(gpu->submit(1, lists));
  for (auto& [n, copy] : copies) {
    saved[n] = m.windows[n].buffer;
    m.windows[n].buffer = std::move(copy);
    m.write_window_view(n, m.windows[n]);
  }
  return std::to_string(made) + " windows (" + format_bytes(copied) + ") copied into video memory in " + std::to_string(GetTickCount64() - t0) +
         " ms; " + std::to_string(left) + " (" + format_bytes(left_bytes) + ") left in system memory (no room)";
}

}  // namespace am::rt::d3d12x

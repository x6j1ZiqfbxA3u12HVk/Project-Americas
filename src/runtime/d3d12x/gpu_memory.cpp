#include "runtime/d3d12x/gpu_memory.h"

#include <dxgi1_4.h>
#include <smmintrin.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>
#include <memory>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/d3d12x/ray_tracing.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"
#include "shader/feedback.h"
#include "shader/translate.h"
#include "runtime/memory/title_memory.h"
#include "runtime/d3d12x/cpu_timing.h"
#include "runtime/memory/write_watch.h"
#include "runtime/present/host_gpu.h"
#include "runtime/present/removal_watch.h"

namespace am::rt::d3d12x {
namespace {

std::atomic<uint64_t> g_storage_pages_reported{0};  // pages storage_pages_written reported to the textures
std::atomic<uint64_t> g_lazy_gpu_overwritten{0};    // lazy pages uploaded from the CPU's side after the GPU wrote them

// (AMERICAS_CPU_TIMING) Where buffer_at found the memory, for host_buffer_at's timing by path.
enum FoundBy { kFoundNone, kFoundTitleWindow, kFoundOpened, kFoundPool, kFoundMirror, kFoundTable, kFoundKinds };
constexpr const char* kFoundNames[kFoundKinds] = {"none", "a title window open", "a title window opened now", "the pool's window",
                                                  "the mirror", "the page table"};
thread_local FoundBy t_found_by = kFoundNone;
// With kFoundPool: the run of pool views the answer came from (pages first.. first + count, onto
// the pool's pages from `pool` on), for host_buffer_at's thread cache.
struct PoolRun {
  uint64_t first = 0, count = 0, pool = 0;
};
thread_local PoolRun t_pool_run;
// Lookups with no page-table entry answered by title memory's reservations (buffer_at_shared), and
// those that asked Windows (VirtualQuery).
std::atomic<uint64_t> g_lookups_reserved{0}, g_lookups_queried{0};
uint64_t lookup_ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<uint64_t>(t.QuadPart);
}
// Ranges Windows answered as not committed private memory (free, reserved, mapped or image), each
// thread's own, kept while one submission is made (host_lookups_new_submission) and the title
// commits no private memory (TitleMemory::private_commits): the scan of one submission asks the
// same unmapped ranges again and again (run trace-upkeep-parts: 2.36 million queries, 12.5 us a
// failed lookup, on the submitting thread under the order lock). An answer is as true as a query
// made at that moment: memory committed in between by the host's own heap is as unseen by one
// query made a moment earlier.
std::atomic<uint64_t> g_lookup_submission{1}, g_lookups_remembered{0}, g_lookups_past_end{0};
struct NotPrivate {
  uint64_t submission = 0, commits = 0;
  std::map<uint64_t, uint64_t> ranges;  // start -> end
  // Forgotten at a new submission or a commit of the title's (above).
  void refresh(uint64_t now_submission, uint64_t now_commits) {
    if (submission == now_submission && commits == now_commits) return;
    ranges.clear();
    submission = now_submission;
    commits = now_commits;
  }
};
thread_local NotPrivate t_not_private;
// (AMERICAS_CPU_TIMING) The memory's lock held alone, by place (AM_MEMORY_ALONE): how often, how
// long it was waited for and held, the longest hold. Every lookup and every root signature's read
// waits behind such a hold (run allocation-span: lookups waited 43 s in all).
struct HoldSite {
  const char* function;
  int line;
  std::atomic<uint64_t> count{0}, waited{0}, held{0}, longest{0};
  HoldSite* next = nullptr;
  HoldSite(const char* f, int l);
};
std::atomic<HoldSite*> g_hold_sites{nullptr};
HoldSite::HoldSite(const char* f, int l) : function(f), line(l) {
  next = g_hold_sites.load(std::memory_order_relaxed);
  while (!g_hold_sites.compare_exchange_weak(next, this, std::memory_order_release, std::memory_order_relaxed)) {
  }
}
// One on at every exclusive hold of the GPU memory's lock (AloneHold, taken or taken again): the
// windows change only so, and a lookup's answer remembered under one value (host_buffer_at's
// thread cache) holds while it is the same.
std::atomic<uint64_t> g_alone_epoch{0};
std::atomic<uint64_t> g_pool_view_changes{0};  // (on_view's changes of the pool's views: they too move it on)

struct AloneHold {
  HoldSite& site;
  uint64_t t0, t1 = 0, waited = 0, held_before = 0;
  std::unique_lock<std::shared_mutex> g;
  AloneHold(std::shared_mutex& m, HoldSite& s) : site(s), t0(cpu_timing_start()), g(m) {
    g_alone_epoch.fetch_add(1, std::memory_order_acq_rel);
    if (t0) t1 = lookup_ticks(), waited = t1 - t0;
  }
  // Let go meanwhile (buffer_at_planned: a window made outside it), and taken again.
  void unlock() {
    if (t0) held_before += lookup_ticks() - t1;
    g.unlock();
  }
  void lock() {
    const uint64_t w = t0 ? lookup_ticks() : 0;
    g.lock();
    g_alone_epoch.fetch_add(1, std::memory_order_acq_rel);
    if (t0) t1 = lookup_ticks(), waited += t1 - w;
  }
  ~AloneHold() {
    if (!t0 || !g.owns_lock()) return;
    const uint64_t held = held_before + lookup_ticks() - t1;
    g.unlock();
    site.count.fetch_add(1, std::memory_order_relaxed);
    site.waited.fetch_add(waited, std::memory_order_relaxed);
    site.held.fetch_add(held, std::memory_order_relaxed);
    for (uint64_t was = site.longest.load(std::memory_order_relaxed);
         held > was && !site.longest.compare_exchange_weak(was, held, std::memory_order_relaxed);) {
    }
  }
};
#define AM_MEMORY_ALONE(var, mutex)                       \
  static HoldSite var##_site{__func__, __LINE__};         \
  AloneHold var { mutex, var##_site }
// Tile mappings on the host queue, in the order they were planned under the GPU memory's lock:
// taken before that lock is let go and held while the calls are made (GpuMemory::tile_calls).
// After the memory's lock where both are held; never the memory's lock while holding it.
std::mutex g_tile_queue;
// (AMERICAS_CPU_TIMING) allocation(): its spans known by base (two queries) or walked again, and
// the regions walked.
std::atomic<uint64_t> g_spans{0}, g_span_ticks{0};  // allocation_span's queries
std::atomic<uint64_t> g_alloc_known{0}, g_alloc_known_ticks{0}, g_alloc_walked{0}, g_alloc_walk_ticks{0}, g_alloc_regions{0};
// (AMERICAS_CPU_TIMING) Lookups that found nothing, by the path that answered: the shared one (and
// its wait for pending_lock within), the exclusive one (open found the range refused lately, or
// not).
std::atomic<uint64_t> g_none_shared{0}, g_none_shared_ticks{0}, g_pending_wait_ticks{0};
std::atomic<uint64_t> g_none_refused{0}, g_none_refused_ticks{0}, g_none_other{0}, g_none_other_ticks{0};
thread_local bool t_refused_lately = false;
// (AMERICAS_CPU_TIMING) Why open gave no window, for the exclusive lookups that found nothing.
enum OpenFail { kOpenNoFail, kOpenNotAllocation, kOpenPastEnd, kOpenBadSpan, kOpenNoRoom, kOpenRefusedBase, kOpenRefusedNow, kOpenFails };
constexpr const char* kOpenFailNames[kOpenFails] = {"other", "not an allocation", "not private or past its allocation's end", "a span D3D12 takes not",
                                                    "no room", "its range refused lately", "refused now"};
thread_local OpenFail t_open_fail = kOpenNoFail;
std::atomic<uint64_t> g_open_fail_count[kOpenFails] = {}, g_open_fail_ticks[kOpenFails] = {};
std::atomic<uint64_t> g_lookup_wait{0}, g_lookup_ticks[kFoundKinds] = {}, g_lookup_count[kFoundKinds] = {};
std::atomic<uint64_t> g_lookup_exclusive{0};
std::atomic<uint64_t> g_lazy_copied_pages{0};  // lazy-pool pages copied to their tiles from the CPU's side (record_lazy_copies)  // lookups the shared path could not answer (buffer_at_shared's kAsk)

using Microsoft::WRL::ComPtr;

constexpr uint64_t kPage = 64 * 1024;
constexpr uint64_t kAddressBits = 40;
constexpr uint64_t kTableEntries = (uint64_t{1} << kAddressBits) / kPage;  // 16 Mi entries, 64 MiB
constexpr uint32_t kHeapSize = kViewSlots;  // windows from index 1 up, texture views from the top down
static_assert(shader::kNullMemoryView == kHeapSize - 1, "the null view is the heap's top slot");

struct Window {
  uint64_t base = 0, size = 0;
  bool part = false;  // a part of a title allocation (AMERICAS_WINDOW_PARTS), not all of it
  uint64_t allocation_end = 0;  // the end of the title allocation it is over (title windows)
  ComPtr<ID3D12Heap> heap;
  ComPtr<ID3D12Resource> buffer;
  // Buffers placed on `heap` at 64 KiB boundaries in it (aligned_buffer_at), by offset and size:
  // structured views whose first element the window's own buffer cannot start them at.
  std::map<std::pair<uint64_t, uint64_t>, ComPtr<ID3D12Resource>> aligned;
};

void forget_memory();  // at a reattach (GpuMemory::forget)

// A title window host_buffer_at wants opened, its heap and buffer made outside the memory's lock
// (open_planned): OpenExistingHeapFromAddress and CreatePlacedResource took 8.5 ms a window under it
// alone (run 1216-1338: 307 windows, 2.6 s, the longest hold 214 ms), every lookup waiting. Decided
// under the lock (open's checks), made with open_lock held (one maker at a time: a second asker of
// the same range finds it opened), published under the lock again if the device is the same.
struct OpenPlan {
  bool wanted = false;
  uint64_t address = 0, len = 0, part = 0, base = 0, size = 0, allocation_base = 0, allocation_end = 0, when = 0, epoch = 0;
  bool whole = true, reach = false, refused = false;
  Microsoft::WRL::ComPtr<ID3D12Device3> device;
  Window w;
};
thread_local OpenPlan* t_open_plan = nullptr;  // set: open plans a new window instead of making it

struct GpuMemory {
  // Exclusive for every change; shared for the host lookups that change nothing (host_buffer_at
  // and its kin: buffer_at_shared). Run 288: 89 million lookups behind one mutex waited 215.6 s in
  // all, the descriptor scans' stripes and the title's five recording threads queued on each other.
  std::shared_mutex lock;
  bool started = false, usable = false;
  // started && usable && !lost, readable without the lock: set (release) after the device objects
  // are made, cleared before they go. The device objects' getters (read_ready) read it alone.
  std::atomic<bool> ready_now{false};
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
    bool entries = false;  // the page table's entries' (flush): used again by a later flush once done
    bool lazy = false;     // lazy-pool pages' (record_lazy_copies): used again once done
  };
  std::vector<Upload> uploads;  // (pending_lock)
  // Lazy-pool pages' uploads the GPU is done with, each with the tick it was done (pending_lock):
  // the next copies take one that fits; one unused for kSpareIdleMs is let go (the bindings' pools'
  // rule, kPoolIdleMs). Made anew for each upkeep's copies before (run trace-frames: 1.9 ms each).
  struct SpareLazy {
    ComPtr<ID3D12Resource> resource;
    uint64_t since;
  };
  std::vector<SpareLazy> spare_lazy;
  // The page table entries' uploads likewise (flush): only the smallest that fit was kept before,
  // the others let go, and most flushes made a new one (run 1218-0345: the entries' upload 4.4 ms
  // a submission). Made at sizes of powers of two, so one fits the next flushes.
  std::vector<SpareLazy> spare_uploads;
  static constexpr uint64_t kSpareIdleMs = 1000;
  // One flush at a time, from taking the entries to recording their upload: submissions' upkeeps
  // run on more than one thread, and two flushes recording at once could land an older entry's
  // upload after a newer one's (run 1216-0557 hung in a draw reading a page through the table once
  // they could). Lookups never take it. Before pending_lock where both are held.
  std::mutex flush_lock;
  std::vector<Window> windows;
  // Ranges of entries changed since the last flush, and their values. Its own lock: the title
  // memory's view listener adds to it while holding the title memory's lock.
  std::shared_mutex pending_lock;  // shared only by buffer_at_shared and host_unreachable_cause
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
      if (!va_wanted.empty() && va_wanted.count(page)) va_changes.push_back(page);  // the mirror shows its new page
      // A root view's run grows as the title maps pages right after it (in its segment), with the
      // pages already mapped after those.
      if (entry && !va_root.empty()) {
        const uint64_t s0 = va_segment_of(page);
        for (const uint64_t seg : {s0, s0 - 1}) {
          if (seg > s0 || page == seg * kVaStridePages || !va_root.count(va_key(page - 1, seg)) || !va_root.insert(va_key(page, seg)).second) {
            continue;
          }
          want_va(page);
          const uint64_t end = mapped_run_end(page, va_segment_end(seg));
          for (uint64_t q = page + 1; q <= end && va_root.insert(va_key(q, seg)).second; ++q) want_va(q);
        }
      }
    }
    pending.emplace_back(first, std::move(entries));
  }
  uint32_t known_entry(uint64_t page) const {  // under pending_lock
    const auto it = known.find(page >> 10);
    return it == known.end() || !it->second ? 0u : it->second[page & 1023];
  }
  // The title's GPU addresses mirrored (lifted programs' buffers in lazy-pool memory): reserved
  // buffers over the title's GPU address space, offset = the title's GPU address, whose pages views
  // read are mapped onto the tiles of the lazy-pool copies that hold them (want_va, remap_va). The
  // copies are laid out by pool page; a buffer the title placed at consecutive GPU addresses lies
  // on pool pages in any order, so a view into a copy saw the wrong bytes past its first page: run
  // 12's mesh draws (root SRV r3, list 4525) read so and hung the GPU, as run 11's did. The
  // reference does the same by address: a title GPU address inside a buffer is the same offset in
  // its host copy (lobomfz--victory-xmem, victory-gpu shadow.rs). No memory of its own: the tiles
  // are the copies'; written once (record_lazy_copies), seen through both.
  // In segments of kVaSegment bytes of the title's GPU address space, each a reserved buffer made
  // when a view first lands in it: one buffer over all of it (1 TiB, the device's limit being 47
  // bits a resource) was made, and the device was removed at once (run 13: DXGI_ERROR_INVALID_CALL,
  // no work in flight). 4 GiB segments lost it the same way (run 15, DXGI_ERROR_INVALID_CALL with
  // no work in flight, 4 made); 1 GiB ones did not (run 14, 9 made).
  // The segments overlap by half: segment s covers [s * kVaStride, s * kVaStride + kVaSegment), and
  // a view takes the one that starts last at or below it, so at least kVaStride of the title's
  // addresses after its start are in its buffer. A root view reads on past its address as far as
  // its buffer goes, which nothing says, and the console's memory goes on there; with segments end
  // to end, a mesh program's root view in 0x700000000-0x740000000 read on past its segment's end
  // into the device's unmapped addresses (run 96: a page fault at the segment's buffer's end, the
  // title's 0x740000000 being another buffer elsewhere). A page is shown in each segment views have
  // landed in that covers it (va_used): two at most.
  static constexpr uint64_t kVaSegment = uint64_t{1} << 30;
  static constexpr uint64_t kVaStride = kVaSegment / 2;
  static constexpr uint64_t kVaSegmentPages = kVaSegment / kPage;
  static constexpr uint64_t kVaStridePages = kVaStride / kPage;
  // The segment a view starting on `page` takes; the page after segment `seg`'s end; a mirror
  // page's key in va_tile and va_root (a page is in segments s and s - 1, told apart by parity).
  static uint64_t va_segment_of(uint64_t page) { return page / kVaStridePages; }
  static uint64_t va_segment_end(uint64_t seg) { return seg * kVaStridePages + kVaSegmentPages; }
  static uint64_t va_key(uint64_t page, uint64_t seg) { return page << 1 | (seg & 1); }
  std::unordered_map<uint64_t, ComPtr<ID3D12Resource>> va_segments;  // by segment number (lock)
  std::unordered_set<uint64_t> va_used;  // the segments views have landed in (pending_lock); kept over a reattach
  bool va_refused = false;  // the device makes no reserved buffer of a segment's size
  std::unordered_set<uint64_t> va_wanted;          // GPU pages views read through the mirror (pending_lock)
  std::unordered_set<uint64_t> va_root;            // of them, those of root views' runs, by va_key (pending_lock)
  std::vector<uint64_t> va_changes;                // of them, those whose entry or tile changed since (pending_lock)
  // The last page p in [page, stop) with every page of [page, p] mapped (page itself is). Under
  // pending_lock.
  uint64_t mapped_run_end(uint64_t page, uint64_t stop) const {
    uint64_t p = page;
    while (p + 1 < stop) {
      const auto it = known.find((p + 1) >> 10);
      if (it == known.end() || !it->second) break;
      const uint32_t* a = it->second.get();
      uint64_t q = p + 1;
      const uint64_t chunk_end = std::min(stop, ((q >> 10) + 1) << 10);
      while (q < chunk_end && a[q & 1023]) ++q;
      p = q - 1;
      if (q < chunk_end) break;
    }
    return p;
  }
  std::unordered_map<uint64_t, int32_t> va_tile;   // the tile each mirror page shows now, by va_key (lock)
  // Segment `seg`'s buffer, made if need be; null when it cannot be. Under lock.
  ID3D12Resource* va_segment(uint64_t seg) {
    if (const auto it = va_segments.find(seg); it != va_segments.end()) return it->second.Get();
    if (va_refused || lost || !device || seg * kVaStride + kVaSegment > (uint64_t{1} << kAddressBits)) return nullptr;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kVaSegment, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> b;
    if (FAILED(device->CreateReservedResource(&bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b)))) {
      va_refused = true;
      logf("gpu memory: no reserved buffer of %s for the title's GPU addresses: buffers in lazy-pool memory are viewed in their copies "
           "by pool page", format_bytes(kVaSegment).c_str());
      return nullptr;
    }
    b->SetName(widen("title GPU addresses 0x" + hex(seg * kVaStride) + " (mirror of lazy-pool pages)").c_str());
    ledger_name_addresses(MemoryKind::LazyTiles, b.Get(), seg * kVaStride, "the title's GPU addresses (a mirror of lazy-pool pages)");
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
      logf("gpu memory: the title's GPU addresses 0x%s-0x%s mirrored in a reserved buffer, at GPU 0x%s (%zu segments)", hex(seg * kVaStride).c_str(),
           hex(seg * kVaStride + kVaSegment).c_str(), hex(b->GetGPUVirtualAddress()).c_str(), va_segments.size() + 1);
    }
    return va_segments.emplace(seg, std::move(b)).first->second.Get();
  }
  // A view reads GPU page `page` through the mirror: its lazy page gets a tile, and the mirror's
  // page shows it from the next flush on. Under lock and pending_lock.
  void want_va(uint64_t page) {
    if (!va_wanted.insert(page).second) return;
    va_changes.push_back(page);
    const uint32_t e = known_entry(page);
    if (e && lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) want_lazy(e);
  }
  uint64_t va_mapped = 0;  // mirror pages showing a tile (the memory line)
  // Tile mappings planned under lock and made on the host queue once it is let go
  // (flush_page_table: in plan order, under g_tile_queue). UpdateTileMappings is a queue call
  // that can take milliseconds, and every recording thread's buffer lookups waited for the lock it
  // was made under (run 1217-1947: flush_page_table held the lock alone 13.4 s, the lookups waited
  // 34.2 s). A lookup asks which buffer covers an address, never which tile is under it. `heap`
  // null: the pages mapped to nothing; else each page onto the heap's tile in `offsets`.
  // `nulls`: pages of the same resource mapped to nothing first, in the same call (a flush's
  // unmapping of a resource folded into its first mapping: flush_page_table).
  struct TileCall {
    ComPtr<ID3D12Resource> resource;
    ComPtr<ID3D12Heap> heap;
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> at;
    std::vector<UINT> offsets;
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> nulls;
    const char* what = nullptr;
  };
  std::vector<TileCall> tile_calls;
  // The tile calls made (flush_page_table): calls, regions (runs) and tiles, by kind (0 the
  // address space's pages, 1 the lazy chunks' pages), mapped and to null.
  std::atomic<uint64_t> tile_call_count[2][2] = {}, tile_call_regions[2][2] = {}, tile_call_tiles[2][2] = {};
  // The mirror's pages in `pages` onto the tiles their entries' lazy pages have now (none: null),
  // planned in tile_calls. Under lock.
  void remap_va(std::vector<uint64_t>& pages) {
    if (pages.empty()) return;
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    std::map<std::pair<uint64_t, int32_t>, TileCall> maps;  // by segment and tile heap
    std::map<uint64_t, TileCall> nulls;                     // by segment
    {
      std::lock_guard p(pending_lock);
      for (const uint64_t page : pages) {
        int32_t t = -1;
        const uint32_t e = known_entry(page);
        if (const auto w = e ? lazy_by_window.find(e >> 16) : lazy_by_window.end(); w != lazy_by_window.end()) {
          const auto c = lazy_chunks.find(w->second);
          if (c != lazy_chunks.end() && c->second.vram && (e & 0xFFFF) < c->second.pages) t = c->second.tile[e & 0xFFFF];
          if (t >= 0 && !tile_heaps[t / kTilesPerHeap].heap) t = -1;
        }
        // In each segment views landed in that covers the page (s0, and s0 - 1 unless s0 is 0).
        const uint64_t s0 = va_segment_of(page);
        for (const uint64_t seg : {s0, s0 - 1}) {
          if (seg > s0 || !va_used.count(seg) || !va_segment(seg)) continue;
          const uint64_t key = va_key(page, seg);
          const auto now = va_tile.find(key);
          if ((now == va_tile.end() ? -1 : now->second) == t) continue;
          const D3D12_TILED_RESOURCE_COORDINATE at{static_cast<UINT>(page - seg * kVaStridePages), 0, 0, 0};
          if (t < 0) {
            nulls[seg].at.push_back(at);
            if (now != va_tile.end()) {
              va_tile.erase(now);
              --va_mapped;
            }
          } else {
            TileCall& g = maps[{seg, t / static_cast<int32_t>(kTilesPerHeap)}];
            g.at.push_back(at);
            g.offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
            if (now == va_tile.end()) ++va_mapped;
            va_tile[key] = t;
          }
        }
      }
    }
    for (auto& [seg, g] : nulls) {
      g.resource = va_segments[seg];
      g.what = "UpdateTileMappings (address space pages to null)";
      tile_calls.push_back(std::move(g));
    }
    for (auto& [key, g] : maps) {
      g.resource = va_segments[key.first];
      g.heap = tile_heaps[key.second].heap;
      g.what = "UpdateTileMappings (address space pages)";
      tile_calls.push_back(std::move(g));
    }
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
  // A lazy page gets a tile only once a host buffer views it (want_lazy), not because
  // the page table names it: lifted programs read no page table, only the views, root views and
  // vertex and index buffers the host makes. Tiles under every page the title maps for its GPU
  // held 1.9 GiB of video memory in run 10, nearly all of it pages no lifted program read (the
  // streamed textures' pages: their textures are made from title memory). AMERICAS_LAZY_TILES=all:
  // tiles under every page the page table names.
  static bool tiles_on_demand() {
    static const bool on = [] {
      char v[8] = {};
      return !GetEnvironmentVariableA("AMERICAS_LAZY_TILES", v, sizeof v) || std::strcmp(v, "all") != 0;
    }();
    return on;
  }
  std::unordered_set<uint32_t> lazy_wanted;  // the entries host buffers view (tiles_on_demand), under pending_lock
  void count_lazy_entry(uint32_t entry, int change) {
    if (!entry || !lazy_ids[(entry >> 16) & 0xFFFF].load(std::memory_order_relaxed)) return;
    uint32_t& refs = lazy_refs[entry];
    if (change < 0 && refs == 0) return;
    if ((change > 0 && refs++ == 0) || (change < 0 && --refs == 0)) {
      if (change < 0 || !tiles_on_demand() || lazy_wanted.count(entry)) tile_changes.push_back(entry);
      if (change < 0) lazy_wanted.erase(entry);  // no longer mapped: a view of it later asks again
    }
  }
  // A host buffer views the lazy page of `entry`: its tile at the next flush (before the
  // submission's work; its bytes with it, take_lazy), kept while the title maps it. Under lock
  // and pending_lock.
  void want_lazy(uint32_t entry) {
    if (!tiles_on_demand() || !lazy_wanted.insert(entry).second) return;
    const auto it = lazy_refs.find(entry);
    if (it != lazy_refs.end() && it->second) tile_changes.push_back(entry);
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
  // The title's texture views: numbered from kViewSlots up, in CPU-only heaps of kViewSlots
  // slots made as they fill (as many as the title's textures need); the native heaps copy them
  // (native_views.cpp) and no program reads the translated heap's. Its 65536 slots (a layout the
  // translated programs keep) are the windows' then: run 73 (2026-12-09) had 60,924 textures alive,
  // their views took every slot, no window opened after (11,613 refused, 220,151 buffer views
  // made null) and the GPU hung in a draw.
  std::vector<ComPtr<ID3D12DescriptorHeap>> lifted_heaps;
  std::vector<uint32_t> lifted_live;  // a bit a lifted view handed out (a reattach forgets them)
  uint32_t next_lifted = kViewSlots;
  std::vector<uint32_t> free_lifted;
  std::vector<uint32_t> live = std::vector<uint32_t>(kHeapSize / 32, 0u);  // the heap's slots in use, a bit each
  void set_live(uint32_t n, bool on) {
    if (on) live[n >> 5] |= 1u << (n & 31);
    else live[n >> 5] &= ~(1u << (n & 31));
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
  // 1 GiB (16384 pages: a table entry's page field holds 65536; the physical page pool's window
  // is as large). A chunk is a reserved buffer, memory only under its tiles, so its size costs
  // nothing; but a flush makes a tile call per buffer it changes, and with 64 MiB chunks (123 in
  // the stress route) the calls, ~0.1 ms each whatever their size, followed the chunks touched
  // (run 1218-1225: 106,583 calls of the lazy chunks', 2.4 regions each).
  static constexpr uint64_t kLazyChunkPages = 16384;
  // The lazy-pool copies' batches (record_lazy_copies' upload buffers, upload_after_rebuild's
  // least room): 64 MiB.
  static constexpr uint64_t kLazyCopyBatchPages = 1024;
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
    // Per page: 1 homed on the card (its tile a card page, the page's only home: never uploaded
    // from RAM, never unmapped while homed).
    std::vector<uint8_t> home;
    // Per page: 1 the GPU wrote it (our copies and fills on the GPU: lazy_pool_gpu_wrote) since it
    // was last uploaded from the CPU's side, which has none of those writes (diagnosis: an upload
    // of the whole page then puts back what the CPU's side held there, g_lazy_gpu_overwritten).
    std::vector<uint8_t> gpu_wrote;
  };
  std::unordered_map<uint64_t, LazyChunk> lazy_chunks;
  std::unordered_map<uint32_t, uint64_t> lazy_by_window;  // window -> chunk
  // The tiles behind the lazy copies: heaps of kTilesPerHeap tiles, in video memory while the
  // card has room (lazy_room), else in system memory the GPU reads over the bus. Tiles are mapped
  // and unmapped on the host queue (UpdateTileMappings), in order with the submissions: the
  // console's queues all submit to that one queue.
  // 256 MiB: a flush makes one tile call per heap a resource's pages land in, and with 64 MiB heaps
  // (15 under the stress route's 960 MiB) a flush of scattered pages made ~23 calls at ~0.4 ms
  // each (run 1218-0345: tile calls 8.5 ms a submission, the cost following the calls).
  static constexpr uint32_t kTilesPerHeap = 4096;
  struct TileHeap {
    ComPtr<ID3D12Heap> heap;
    // 0 video memory, 1 system memory, 2 card pages: a GPU upload heap (Resizable BAR) the CPU
    // writes through `cpu`, a placed buffer over all of it mapped once (title pages homed on the
    // card: TitleMemory::CardHomes).
    uint8_t kind = 0;
    ComPtr<ID3D12Resource> cpu_buffer;
    uint8_t* cpu = nullptr;
    bool given_back = false;  // its place is free (update_tiles gave the heap back; grow_tiles takes it again)
  };
  std::vector<TileHeap> tile_heaps;  // a heap given back leaves its place null (grow_tiles takes it again)
  std::vector<int32_t> free_tiles;
  std::vector<ComPtr<ID3D12Heap>> tiles_given_back_now;  // at this flush: kept until the queue passes it (tiles_retiring)
  std::vector<std::pair<uint64_t, ComPtr<ID3D12Heap>>> tiles_retiring;  // (fence value, heap)
  uint64_t tile_heaps_given_back = 0, tile_heaps_pinned = 0, tile_pages_moved = 0;
  uint64_t tiles_used[3] = {};  // by heap kind: video, system, card pages
  std::vector<uint32_t> unmap_next;  // pages no entry named at the last flush: unmapped at this one
  // Windows that are lazy-pool copies (by window number; read without the lock by gpu_sees): a
  // copy holds what was last uploaded, which the game's own CPU writes may have changed since.
  std::array<std::atomic<uint8_t>, 65536> lazy_ids{};
  std::array<std::atomic<uint32_t>, 65536> lazy_chunk_of{};  // a lazy window's chunk + 1 (read without the lock: homed_entry)
  // Card pages (docs/notes/memory-plan.md, "The three steps", 2a; TitleMemory::CardHomes): title
  // pages storage wrote before anything committed their RAM page live on the card alone, a tile
  // of a card-page heap (CPU-writable video memory) each, written by the CPU in place
  // (card_home_write). `homes_on`: the device has GPU upload heaps and AMERICAS_CARD_HOMES is not 0.
  bool homes_on = false;
  std::vector<int32_t> free_home_tiles;
  // Card-page tiles unmapped at a flush: work in flight may still read them, and the CPU writes a
  // reused one at once, outside the queue's order: reused once the host queue has passed a fence
  // signalled after that flush (flush_page_table stamps them).
  std::vector<int32_t> home_unmapped;
  std::vector<std::pair<uint64_t, int32_t>> home_retiring;  // (fence value, tile)
  std::vector<uint32_t> home_maps;          // entries whose card page the next flush maps in their chunk
  std::vector<uint64_t> home_live_pages;    // GPU pages showing card pages mapped at this flush: their textures told after it
  std::vector<uint64_t> home_named;         // CPU views given card pages' entries since the last flush (pending_lock)
  uint64_t home_bytes = 0, homes_now = 0, homes_lost = 0;
  std::atomic<uint64_t> home_writes{0};  // counted under the lock shared too (card_home_write's page that has its card page)
  // One home (memory-plan.md 11, the move: card_home_move): pages moved to the card, and moves
  // refused because the page's copy holds GPU writes, copies being recorded read it, an upload plan
  // has it, or there was no card page.
  uint64_t moves = 0, moves_refused[4] = {};
  uint64_t home_given_back = 0;  // pages a fault took back to RAM in another slot (card_home_give_back)
  std::unique_ptr<std::atomic<uint64_t>[]> home_bits;  // by lazy-pool page: homed (read without the lock)
  std::atomic<uint64_t> home_bit_words{0};             // set once home_bits is made
  bool homed_index(uint64_t index) const {
    return index / 64 < home_bit_words.load(std::memory_order_acquire) &&
           ((home_bits[index / 64].load(std::memory_order_relaxed) >> (index % 64)) & 1);
  }
  // Card pages on when the device has GPU upload heaps (Resizable BAR) and AMERICAS_CARD_HOMES is
  // not 0. Under lock, once the lazy pool is known.
  bool start_homes() {
    char v[8] = {};
    if (GetEnvironmentVariableA("AMERICAS_CARD_HOMES", v, sizeof v) && v[0] == '0') {
      logf("gpu memory: card pages off (AMERICAS_CARD_HOMES=0): title pages storage writes stay in RAM");
      return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
    if (!device || FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16)) || !o16.GPUUploadHeapSupported) {
      logf("gpu memory: no GPU upload heaps (Resizable BAR): title pages storage writes stay in RAM");
      return false;
    }
    const uint64_t words = (lazy_pages + 63) / 64;
    home_bits.reset(new std::atomic<uint64_t>[words]());
    home_bit_words.store(words, std::memory_order_release);
    homes_on = true;
    logf("gpu memory: card pages on: lazy-pool pages storage writes live on the card alone (CPU-writable video memory)");
    return true;
  }
  void set_home_bit(uint64_t index, bool on) {
    if (index / 64 >= home_bit_words.load(std::memory_order_relaxed)) return;
    if (on) home_bits[index / 64].fetch_or(uint64_t{1} << (index % 64), std::memory_order_relaxed);
    else home_bits[index / 64].fetch_and(~(uint64_t{1} << (index % 64)), std::memory_order_relaxed);
  }
  // Whether a page-table entry names a card page (without the lock).
  bool homed_entry(uint32_t e) const {
    const uint32_t c1 = lazy_chunk_of[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed);
    return c1 && homed_index(uint64_t{c1 - 1} * kLazyChunkPages + (e & 0xFFFF));
  }
  uint8_t* home_cpu(int32_t t) const {
    const TileHeap& h = tile_heaps[t / kTilesPerHeap];
    return h.kind == 2 && h.cpu ? h.cpu + uint64_t(t % kTilesPerHeap) * kPage : nullptr;
  }
  // Another heap of card pages, while the card has room (DXGI's budget, less the reserve).
  bool grow_home_tiles() {
    const uint64_t bytes = uint64_t{kTilesPerHeap} * kPage;
    uint64_t free_bytes = 0;
    if (!lazy_room(bytes, &free_bytes)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        logf("gpu memory: no room on the card for more card pages (%s free, %s of them): title pages go to RAM",
             format_bytes(free_bytes).c_str(), format_bytes(home_bytes).c_str());
      }
      return false;
    }
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = bytes;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Properties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;  // every page is written before it is read
    TileHeap h;
    h.kind = 2;
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&h.heap))) ||
        FAILED(device->CreatePlacedResource(h.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.cpu_buffer))) ||
        FAILED(h.cpu_buffer->Map(0, nullptr, reinterpret_cast<void**>(&h.cpu)))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu memory: a heap of card pages not made: title pages go to RAM");
      return false;
    }
    h.heap->SetName(L"card pages (title pages homed on the card)");
    ledger_track(MemoryKind::CardPages, h.heap.Get(), 0, 0, "card pages: title pages storage wrote, homed on the card");
    home_bytes += bytes;
    const int32_t base = static_cast<int32_t>(tile_heaps.size() * kTilesPerHeap);
    tile_heaps.push_back(std::move(h));
    for (int32_t k = kTilesPerHeap - 1; k >= 0; --k) free_home_tiles.push_back(base + k);
    return true;
  }
  // A free card page: one whose last unmapping the host queue has passed, else a new heap's.
  int32_t take_home_tile() {
    if (free_home_tiles.empty() && !home_retiring.empty()) {
      if (present::HostGpu* gpu = present::host_gpu()) {
        std::erase_if(home_retiring, [&](const std::pair<uint64_t, int32_t>& r) {
          if (!gpu->done(r.first)) return false;
          free_home_tiles.push_back(r.second);
          return true;
        });
      }
    }
    if (free_home_tiles.empty() && !grow_home_tiles()) return -1;
    const int32_t t = free_home_tiles.back();
    free_home_tiles.pop_back();
    return t;
  }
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
    if (page >= c.pages || c.dirty[page] >= (fresh ? 2 : 1) || c.home[page]) return;  // a card page is its own truth
    if (c.gpu_wrote[page]) {
      c.gpu_wrote[page] = 0;
      const uint64_t n = g_lazy_gpu_overwritten.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 16 || (n & (n - 1)) == 0) {
        logf("gpu memory: lazy pool page %llu (chunk %llu) uploaded again from the CPU's side after the GPU wrote it: the GPU's "
             "writes there replaced (%llu pages so far)",
             static_cast<unsigned long long>(chunk * kLazyChunkPages + page), static_cast<unsigned long long>(chunk),
             static_cast<unsigned long long>(n));
      }
    }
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
    if (c.vram) {
      c.vram->SetName(widen("lazy pool chunk " + std::to_string(chunk)).c_str());
      ledger_name_addresses(MemoryKind::LazyTiles, c.vram.Get(), 0, "a lazy pool chunk");
    }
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
    lazy_chunk_of[c.window & 0xFFFF].store(static_cast<uint32_t>(chunk + 1), std::memory_order_relaxed);
    lazy_by_window[c.window] = chunk;
    c.dirty.assign(c.pages, 0);
    c.tile.assign(c.pages, -1);
    c.home.assign(c.pages, 0);
    c.gpu_wrote.assign(c.pages, 0);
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
  // The lazy pages whose mirror bytes copies being recorded read (record_lazy_copies runs without
  // the lock), with how many plans: a move does not reset such a page under them.
  std::unordered_map<uint64_t, uint32_t> lazy_reading;
  void mark_reading(const std::vector<LazyCopy>& plan, bool on) {
    for (const LazyCopy& c : plan) {
      if (on) {
        ++lazy_reading[c.index];
      } else if (const auto it = lazy_reading.find(c.index); it != lazy_reading.end() && --it->second == 0) {
        lazy_reading.erase(it);
      }
    }
  }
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
    h.kind = in_system ? 1 : 0;
    if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&h.heap)))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu memory: a heap of lazy-pool tiles in %s memory not made", in_system ? "system" : "video");
      return false;
    }
    h.heap->SetName(in_system ? L"lazy pool tiles (system memory)" : L"lazy pool tiles");
    ledger_track(MemoryKind::LazyTiles, h.heap.Get(), 0, 0, "tiles under the lazy pool");
    (in_system ? lazy_system_bytes : lazy_bytes) += bytes;
    // A place given back is taken again (its tiles' numbers name no page now).
    size_t place = tile_heaps.size();
    for (size_t k = 0; k < tile_heaps.size(); ++k) {
      if (tile_heaps[k].given_back) {
        place = k;
        break;
      }
    }
    const int32_t base = static_cast<int32_t>(place * kTilesPerHeap);
    if (place == tile_heaps.size()) tile_heaps.push_back(std::move(h));
    else tile_heaps[place] = std::move(h);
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
      // Mirror pages whose entry changed: their new lazy pages want tiles too, in this flush.
      for (const uint64_t page : va_changes) {
        const uint32_t e = known_entry(page);
        if (e && lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) want_lazy(e);
      }
      if (tile_changes.empty() && unmap_next.empty() && va_changes.empty() && home_maps.empty()) return;
      for (const uint32_t e : unmap_next) {
        const auto it = lazy_refs.find(e);
        if (it == lazy_refs.end() || it->second == 0) unmap.push_back(e);
      }
      unmap_next.clear();
      for (const uint32_t e : tile_changes) {
        const auto it = lazy_refs.find(e);
        if (it != lazy_refs.end() && it->second) {
          if (!tiles_on_demand() || lazy_wanted.count(e)) map.push_back(e);
        } else {
          unmap_next.push_back(e);
          if (it != lazy_refs.end()) lazy_refs.erase(it);
        }
      }
      tile_changes.clear();
    }
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return;
    std::vector<uint32_t> retiled;  // entries whose tile changed: the mirror pages showing them follow
    // One call per buffer and heap (mapping) or per buffer (unmapping).
    std::map<std::pair<ID3D12Resource*, int32_t>, TileCall> maps;
    std::map<ID3D12Resource*, TileCall> unmaps;
    for (const uint32_t e : unmap) {
      const auto w = lazy_by_window.find(e >> 16);
      if (w == lazy_by_window.end()) continue;
      LazyChunk& c = lazy_chunks[w->second];
      const uint32_t page = e & 0xFFFF;
      if (page >= c.pages || c.tile[page] < 0 || c.home[page]) continue;  // a card page stays while the page lives there
      TileCall& u = unmaps[c.vram.Get()];
      u.resource = c.vram;
      u.at.push_back({page, 0, 0, 0});
      retiled.push_back(e);
      --tiles_used[tile_heaps[c.tile[page] / kTilesPerHeap].kind];
      // A later mapping of it comes after this unmapping on the queue; a card page is written by
      // the CPU at once, so it waits for the work in flight (home_unmapped).
      (tile_heaps[c.tile[page] / kTilesPerHeap].kind == 2 ? home_unmapped : free_tiles).push_back(c.tile[page]);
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
      ++tiles_used[tile_heaps[t / kTilesPerHeap].kind];
      TileCall& g = maps[{c.vram.Get(), t / static_cast<int32_t>(kTilesPerHeap)}];
      g.resource = c.vram;
      g.at.push_back({page, 0, 0, 0});
      g.offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
      mark_lazy(c, w->second, page, true);  // its bytes, before work that reads it
      retiled.push_back(e);
    }
    // Card pages written since the last flush, mapped in their chunks before this submission's
    // work; the textures over them are told after the flush (home_live_pages): one made or
    // uploaded between the write and this flush read the chunk without them.
    std::vector<uint32_t> homes;
    homes.swap(home_maps);
    for (const uint32_t e : homes) {
      const auto w = lazy_by_window.find(e >> 16);
      if (w == lazy_by_window.end()) continue;
      LazyChunk& c = lazy_chunks[w->second];
      const uint32_t page = e & 0xFFFF;
      if (page >= c.pages || !c.home[page] || c.tile[page] < 0 || !c.vram) continue;
      const int32_t t = c.tile[page];
      TileCall& g = maps[{c.vram.Get(), t / static_cast<int32_t>(kTilesPerHeap)}];
      g.resource = c.vram;
      g.at.push_back({page, 0, 0, 0});
      g.offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
      retiled.push_back(e);
    }
    // A heap of tiles given back once the free tiles hold a heap's worth besides its tiles in use
    // (the heaps' own size: the step they grow by), the one with the fewest in use first, one a
    // flush. Tiles were taken as views asked and freed as the title unmapped pages, never given
    // back: run 288 held 2.0 GiB of tile heaps with 1.1-1.5 GiB of tiles in use. A page moves to a
    // free tile of another heap and is copied there again from the CPU's side in this flush
    // (take_lazy, after this); a page the GPU wrote since its upload has its only current bytes in
    // its tile, so its heap stays. The heap goes once the host queue has passed this flush.
    if (!full && free_tiles.size() >= 2 * size_t{kTilesPerHeap}) {
      std::vector<uint32_t> free_in(tile_heaps.size(), 0);
      for (const int32_t t : free_tiles) ++free_in[t / kTilesPerHeap];
      std::vector<size_t> order;
      for (size_t h = 0; h < tile_heaps.size(); ++h) {
        if (tile_heaps[h].heap && tile_heaps[h].kind != 2) order.push_back(h);
      }
      std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return free_in[x] > free_in[y]; });
      for (const size_t h : order) {
        const uint32_t used = kTilesPerHeap - free_in[h];
        if (free_tiles.size() - free_in[h] < size_t{used} + kTilesPerHeap) break;  // (the emptiest first: none later fits better)
        // Its pages in use, and whether any holds bytes only its tile has.
        std::vector<std::pair<uint64_t, uint32_t>> pages;  // (chunk, page)
        bool pinned = false;
        for (auto& [chunk, c] : lazy_chunks) {
          for (uint32_t k = 0; k < c.pages && !pinned; ++k) {
            if (c.tile[k] < 0 || static_cast<size_t>(c.tile[k] / kTilesPerHeap) != h) continue;
            pinned = c.gpu_wrote[k] || c.home[k] || !c.vram || c.window == UINT32_MAX;
            pages.emplace_back(chunk, k);
          }
          if (pinned) break;
        }
        if (pinned) {
          ++tile_heaps_pinned;
          continue;
        }
        std::erase_if(free_tiles, [&](int32_t t) { return static_cast<size_t>(t / kTilesPerHeap) == h; });
        for (const auto& [chunk, k] : pages) {
          LazyChunk& c = lazy_chunks[chunk];
          const int32_t t = free_tiles.back();
          free_tiles.pop_back();
          --tiles_used[tile_heaps[h].kind];
          ++tiles_used[tile_heaps[t / kTilesPerHeap].kind];
          c.tile[k] = t;
          TileCall& g = maps[{c.vram.Get(), t / static_cast<int32_t>(kTilesPerHeap)}];
          g.resource = c.vram;
          g.at.push_back({k, 0, 0, 0});
          g.offsets.push_back(static_cast<UINT>(t % kTilesPerHeap));
          mark_lazy(c, chunk, k, true);
          retiled.push_back((c.window << 16) | k);
        }
        (tile_heaps[h].kind == 1 ? lazy_system_bytes : lazy_bytes) -= uint64_t{kTilesPerHeap} * kPage;
        tiles_given_back_now.push_back(std::move(tile_heaps[h].heap));
        tile_heaps[h].heap.Reset();
        tile_heaps[h].given_back = true;
        ++tile_heaps_given_back;
        tile_pages_moved += pages.size();
        break;  // one a flush
      }
    }
    std::vector<uint64_t> va_now;
    {
      std::lock_guard p(pending_lock);
      for (const uint32_t e : homes) {
        if (const auto names = pool_page_names.find(e); names != pool_page_names.end()) {
          home_live_pages.insert(home_live_pages.end(), names->second.begin(), names->second.end());
        }
      }
      if (!left.empty()) tile_changes.insert(tile_changes.end(), left.begin(), left.end());
      if (!va_wanted.empty()) {
        for (const uint32_t e : retiled) {
          const auto names = pool_page_names.find(e);
          if (names == pool_page_names.end()) continue;
          for (const uint64_t page : names->second) {
            if (va_wanted.count(page)) va_changes.push_back(page);
          }
        }
      }
      va_now.swap(va_changes);
    }
    for (auto& [resource, g] : unmaps) {
      g.what = "UpdateTileMappings (pages to null)";
      tile_calls.push_back(std::move(g));
    }
    for (auto& [key, g] : maps) {
      g.heap = tile_heaps[key.second].heap;
      g.what = "UpdateTileMappings (pages)";
      tile_calls.push_back(std::move(g));
    }
    remap_va(va_now);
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
  // stale lazy-pool pages among them are planned (the pages' watches, storage writes and our own
  // copies mark them: every write to them is seen). Under lock.
  // Pages without a tile among pages whose bytes are on the GPU alone (card-homed, or written by
  // our GPU copies since their upload: gpu_wrote): no side holds all the texture's bytes (an
  // untiled page's are in RAM alone), so those pages are asked for tiles (want_lazy, under
  // pending_lock: after lock, as everywhere) and counted in `*wanted`.
  uint64_t tile_waits_gpu_written = 0;  // of those asks, for GPU-written pages with no card page among them
  bool take_lazy_for_upload(const uint32_t* entries, uint64_t count, uint64_t* wanted) {
    std::vector<uint32_t> untiled;
    bool homed = false, gpu_written = false;
    for (uint64_t k = 0; k < count; ++k) {
      if (!entries[k]) return false;
      const auto it = lazy_by_window.find(entries[k] >> 16);
      if (it == lazy_by_window.end()) continue;
      const auto c = lazy_chunks.find(it->second);
      const uint64_t page = entries[k] & 0xFFFF;
      if (c == lazy_chunks.end() || !c->second.vram || page >= c->second.pages) return false;  // no memory behind it
      if (c->second.home[page]) homed = true;
      if (c->second.gpu_wrote[page]) gpu_written = true;
      if (c->second.tile[page] < 0) untiled.push_back(entries[k]);  // none yet
    }
    if (!untiled.empty()) {
      if ((homed || gpu_written) && wanted) {
        std::lock_guard p(pending_lock);
        for (const uint32_t e : untiled) want_lazy(e);
        *wanted = untiled.size();
        tile_waits_gpu_written += !homed;
      }
      return false;
    }
    for (uint64_t k = 0; k < count; ++k) {
      const auto it = lazy_by_window.find(entries[k] >> 16);
      if (it == lazy_by_window.end()) continue;
      const uint64_t chunk = it->second, page = entries[k] & 0xFFFF;
      LazyChunk& c = lazy_chunks[chunk];
      if (c.home[page] || !c.dirty[page]) continue;  // a card page is the page itself
      c.dirty[page] = 0;
      if (--c.dirty_count == 0) std::erase(dirty_chunks, chunk);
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
    ready_now.store(true, std::memory_order_release);
    present::on_gpu_reattach(100, &forget_memory);  // after the views' owners have forgotten theirs
    return true;
  }

  // The shader heap (the page table's view, null views in every other slot), the page table and
  // the root signatures, on `device`.
  bool make_device_objects() {
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return fail("no shader-visible heap");
    step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC td{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSize, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&td, IID_PPV_ARGS(&twins)))) return fail("no heap of view twins");
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kTableEntries * 4, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> made_table;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&made_table)))) {
      return fail("no page table");
    }
    {
      std::lock_guard p(pending_lock);  // (flush reads it under it alone)
      table = made_table;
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
    present::check_removed(device, "CreateShaderResourceView", [&] { return present::describe_srv(table.Get(), &sv); });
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
        present::check_removed(device, "CreateUnorderedAccessView", [&] { return present::describe_uav(nullptr, nullptr, &nv); });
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
        present::check_removed(device, "CreateUnorderedAccessView", [&] { return present::describe_uav(b.Get(), nullptr, &fv); });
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
    ++device_epoch;
    ready_now.store(false, std::memory_order_release);  // before its objects go (read_ready)
    heap.Reset();
    twins.Reset();
    root.Reset();
    graphics_root.Reset();
    mesh_root.Reset();
    split_root.Reset();
    {
      std::lock_guard p(pending_lock);  // (flush reads them under it alone)
      table.Reset();
      uploads.clear();
      spare_uploads.clear();
      spare_lazy.clear();
    }
    rebuild_plan.clear();  // for the lost device's copies
    for (Window& w : windows) {
      w.aligned.clear();
      w.buffer.Reset();
      w.heap.Reset();
    }
    for (auto& [chunk, c] : lazy_chunks) c.vram.Reset();
    for (TileHeap& t : tile_heaps) {
      t.heap.Reset();
      t.cpu_buffer.Reset();
      t.cpu = nullptr;
    }
    tiles_given_back_now.clear();  // the lost device's heaps
    tiles_retiring.clear();
    // Card pages are lost with the device: the title's pages they held read zeros on the new one.
    // (Completing the reattach means replaying their storage requests: memory-plan 2a.)
    if (homes_now) {
      homes_lost += homes_now;
      logf("gpu memory: %llu title pages lived on the card (%s): lost with the device", static_cast<unsigned long long>(homes_now),
           format_bytes(homes_now * kPage).c_str());
    }
    va_segments.clear();  // made again as their pages are mapped again at the next flush (rebuild)
    va_tile.clear();
    va_mapped = 0;
    va_refused = false;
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
    present::check_removed(device, "CreateUnorderedAccessView", [&] { return present::describe_uav(w.buffer.Get(), nullptr, &uv); });
  }

  // After forget, on the new device: everything as it was, at the same numbers (the page table's
  // entries name windows; lazy pages name tiles): title allocations and the pool opened again,
  // the lazy chunks' reserved copies made again with their tiles mapped and every mapped page
  // uploaded again, the page table uploaded again whole. Under lock.
  bool rebuild() {
    ++device_epoch;
    ready_now.store(false, std::memory_order_release);
    lost = false;
    usable = false;
    const uint64_t t0 = GetTickCount64();
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu || FAILED(gpu->device.As(&device))) return false;
    std::fill(live.begin(), live.end(), 0u);
    next_view = shader::kFeedbackView;
    free_views.clear();
    lifted_heaps.clear();
    lifted_live.clear();
    next_lifted = kViewSlots;
    free_lifted.clear();
    if (!make_device_objects()) return false;
    for (TileHeap& t : tile_heaps) {
      if (t.given_back) continue;
      D3D12_HEAP_DESC hd{};
      hd.SizeInBytes = uint64_t{kTilesPerHeap} * kPage;
      hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      hd.Properties.Type = t.kind == 2 ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
      if (t.kind == 1) {
        hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
        hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
      }
      hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
      if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&t.heap)))) {
        logf("gpu memory: rebuild: a heap of lazy-pool tiles not made again");
        continue;
      }
      ledger_track(t.kind == 2 ? MemoryKind::CardPages : MemoryKind::LazyTiles, t.heap.Get(), 0, 0,
                   t.kind == 2 ? "card pages (made again, their bytes lost)" : "tiles under the lazy pool (made again)");
      if (t.kind == 2) {
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, hd.SizeInBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(device->CreatePlacedResource(t.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t.cpu_buffer))) ||
            FAILED(t.cpu_buffer->Map(0, nullptr, reinterpret_cast<void**>(&t.cpu)))) {
          t.heap.Reset();
          t.cpu_buffer.Reset();
          t.cpu = nullptr;
        }
      }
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
          ledger_name_addresses(MemoryKind::LazyTiles, c.vram.Get(), 0, "a lazy pool chunk (made again)");
          w.buffer = c.vram;
          std::map<int32_t, std::pair<std::vector<D3D12_TILED_RESOURCE_COORDINATE>, std::vector<UINT>>> by_heap;
          for (uint64_t k = 0; k < c.pages; ++k) {
            const int32_t t = c.tile[k];
            if (t < 0 || !tile_heaps[t / kTilesPerHeap].heap) {
              if (t >= 0) {  // its heap was not made again: no tile
                --tiles_used[tile_heaps[t / kTilesPerHeap].kind];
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
            if (!c.home[k]) {  // (a card page's bytes went with the device: no RAM copy to upload)
              rebuild_plan.push_back({c.vram, c.mirror + k * kPage, k * kPage, lazy->second * kLazyChunkPages + k});
              ++pages_again;
            }
          }
          std::lock_guard q(g_tile_queue);  // after the flushes planned before it
          for (auto& [h, g] : by_heap) {
            const std::vector<UINT> ones(g.first.size(), 1u);
            gpu->queue->UpdateTileMappings(c.vram.Get(), static_cast<UINT>(g.first.size()), g.first.data(), nullptr,
                                           tile_heaps[h].heap.Get(), static_cast<UINT>(g.second.size()), nullptr, g.second.data(),
                                           ones.data(), D3D12_TILE_MAPPING_FLAG_NONE);
            present::check_queue_removed(gpu->queue.Get(), "UpdateTileMappings (a lazy chunk again)", [&] {
              return present::describe_tiles(c.vram.Get(), static_cast<UINT>(g.first.size()), g.first.data(), nullptr, tile_heaps[h].heap.Get(),
                                             static_cast<UINT>(g.second.size()), nullptr, g.second.data(), ones.data());
            });
          }
        }
      } else if (w.size) {
        // A title allocation (or the pool's mirror view): opened in place again.
        if (n != pool_window) mem::release_for_host_write(reinterpret_cast<const void*>(w.base), w.size);
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, w.size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        if (FAILED(open_heap(device.Get(), w.base, w.size, !w.part, w.heap)) ||
            FAILED(device->CreatePlacedResource(w.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&w.buffer)))) {
          w.heap.Reset();
          w.buffer.Reset();
        } else {
          w.buffer->SetName(widen("window over 0x" + hex(w.base) + " (" + format_bytes(w.size) + ")").c_str());
          ledger_track(MemoryKind::Window, w.heap.Get(), w.size, n == pool_window ? 0 : w.base, "title memory opened again");
          ledger_name_addresses(MemoryKind::Window, w.buffer.Get(), 0, "a window over title memory");
        }
      }
      (w.buffer ? made : refused) += 1;
      write_window_view(n, w);
      set_live(n, true);
    }
    {
      std::lock_guard p(pending_lock);
      va_changes.assign(va_wanted.begin(), va_wanted.end());  // the mirror's pages again (remap_va makes their segments)
      pending.clear();
      pending.emplace_back(0, std::vector<uint32_t>(kTableEntries, 0u));  // every page without a window first (flush)
      for (const auto& [chunk, entries] : known) pending.emplace_back(chunk << 10, std::vector<uint32_t>(entries.get(), entries.get() + 1024));
    }
    usable = true;
    ready_now.store(true, std::memory_order_release);
    logf("gpu memory: rebuilt on the new device in %llu ms: %u windows made again (%u not), %llu lazy pages to upload again, "
         "%zu page-table chunks",
         static_cast<unsigned long long>(GetTickCount64() - t0), made, refused, static_cast<unsigned long long>(pages_again), known.size());
    return true;
  }

  bool fail(const char* why) {
    logf("gpu memory: %s", why);
    return false;
  }

  // The host allocation `address` lies in: [*base, *end) and whether it is private memory, from
  // Windows' record of the allocation (QueryVirtualMemoryInformation, MemoryRegionInfo), false for
  // free memory. VirtualQuery's answer for a page sizes the run of like pages from it on by
  // walking them: in the title's large committed allocations milliseconds a query (run
  // past-end-memo: 7,751 views past their allocation's end, open's three queries 4.1 ms each
  // under the exclusive lock, every other lookup waiting 61 s on it in all).
  static bool allocation_span(uint64_t address, uint64_t* base, uint64_t* end, bool* is_private) {
    using Query = BOOL(WINAPI*)(HANDLE, const void*, WIN32_MEMORY_INFORMATION_CLASS, void*, SIZE_T, SIZE_T*);
    static const Query query = [] {
      HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
      return kernelbase ? reinterpret_cast<Query>(GetProcAddress(kernelbase, "QueryVirtualMemoryInformation")) : nullptr;
    }();
    if (!query) return false;
    const uint64_t s0 = cpu_timing_start();
    WIN32_MEMORY_REGION_INFORMATION r{};
    const bool ok = query(GetCurrentProcess(), reinterpret_cast<const void*>(address), MemoryRegionInfo, &r, sizeof r, nullptr) != FALSE;
    if (s0) g_spans.fetch_add(1, std::memory_order_relaxed), g_span_ticks.fetch_add(lookup_ticks() - s0, std::memory_order_relaxed);
    if (!ok) return false;
    *base = reinterpret_cast<uint64_t>(r.AllocationBase);
    *end = *base + r.RegionSize;
    *is_private = r.Private != 0;
    return true;
  }

  // The title allocation around `address`: its base and size (one host allocation).
  // An allocation's reserved span never changes while it lives, so its size is kept by its base and
  // checked with two queries (its last page still its, the page after not) instead of walking its
  // regions again: the write watch splits the title's 2 GiB allocations into thousands of regions
  // of other protections, and every new part opened walked them all (run 49: 12 s of thread time in
  // 30 s in open's walk, some of it under the native lock).
  static bool allocation(uint64_t address, uint64_t& base, uint64_t& size) {
    const uint64_t a0 = cpu_timing_start();
    MEMORY_BASIC_INFORMATION m;
    if (VirtualQuery(reinterpret_cast<void*>(address), &m, sizeof m) != sizeof m || m.State != MEM_COMMIT ||
        m.Type != MEM_PRIVATE) {
      return false;
    }
    base = reinterpret_cast<uint64_t>(m.AllocationBase);
    static std::mutex sizes_lock;
    static std::unordered_map<uint64_t, uint64_t> sizes;  // by base
    uint64_t known = 0;
    {
      std::lock_guard g(sizes_lock);
      if (const auto it = sizes.find(base); it != sizes.end()) known = it->second;
    }
    if (known) {
      MEMORY_BASIC_INFORMATION last, after;
      const bool last_ok = VirtualQuery(reinterpret_cast<void*>(base + known - 1), &last, sizeof last) == sizeof last &&
                           reinterpret_cast<uint64_t>(last.AllocationBase) == base && last.State != MEM_FREE;
      const bool after_ok = VirtualQuery(reinterpret_cast<void*>(base + known), &after, sizeof after) != sizeof after ||
                            reinterpret_cast<uint64_t>(after.AllocationBase) != base || after.State == MEM_FREE;
      if (last_ok && after_ok) {
        size = known;
        if (a0) g_alloc_known.fetch_add(1, std::memory_order_relaxed), g_alloc_known_ticks.fetch_add(lookup_ticks() - a0, std::memory_order_relaxed);
        return true;
      }
    }
    uint64_t p = base, regions = 0;
    while (VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof m) == sizeof m && reinterpret_cast<uint64_t>(m.AllocationBase) == base &&
           m.State != MEM_FREE) {
      p = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize;
      ++regions;
    }
    if (a0) {
      g_alloc_walked.fetch_add(1, std::memory_order_relaxed);
      g_alloc_regions.fetch_add(regions, std::memory_order_relaxed);
      g_alloc_walk_ticks.fetch_add(lookup_ticks() - a0, std::memory_order_relaxed);
    }
    size = p - base;
    if (size) {
      std::lock_guard g(sizes_lock);
      sizes[base] = size;
    }
    return size != 0;
  }

  // AMERICAS_WINDOW_PARTS=1 (prototype): a window over only the 64 MiB parts of a title
  // allocation that hold what the GPU is given ([address, address + len)), opened with
  // OpenExistingHeapFromAddress1 (ID3D12Device13), not the whole allocation: opening locks every
  // page of what is opened into the PC's memory, also pages the title never touched (VMMap, run
  // 1203-0402: the 2.15 GB and 1.14 GB allocations 100% locked, 3.3 GB of the 15.9 GB RAM;
  // jaxe's inplace.rs measured the same). Pages outside the parts opened read as nothing.
  // On unless AMERICAS_WINDOW_PARTS=0. Lifted programs read title memory only
  // through the views, root views, vertex and index buffers the host makes (host_buffer_at,
  // host_gpu_address), which open the parts they cover; no program follows a raw pointer into a
  // part nobody opened (the prototype's open question, translated programs only). Run 9 locked
  // 4.4 GiB of whole title allocations into RAM so (user, 2026-12-08: fix first).
  static bool window_parts() {
    static const bool on = [] {
      char v[8] = {};
      return !GetEnvironmentVariableA("AMERICAS_WINDOW_PARTS", v, sizeof v) || v[0] == '1';
    }();
    return on;
  }
  static constexpr uint64_t kWindowPart = 64ull << 20;
  // Views with a size (descriptors, vertex and index buffers) open parts of kViewPart around what
  // they view: run 11 opened 64 MiB parts for them, and those parts brought 2.2 GiB of the title's
  // private memory into RAM (VMMap: the 1.1 and 2.1 GiB allocations 0.76 and 0.96 GiB in the
  // working set, against 0.33 and 0.09 GiB in run 9), most of it pages no view read. Opening a
  // part brings every page of it into RAM.
  static constexpr uint64_t kViewPart = 2ull << 20;
  // Root views have no size (D3D12 checks no bounds; nor did the console): a window over
  // kRootReach from their address on (to the allocation's end at most), as the 64 MiB parts gave
  // them before at least to their part's end.
  static constexpr uint64_t kRootReach = 64ull << 20;
  // Title windows (not the pool's, not lazy-pool copies) by base, for open's lookup, and the
  // largest one's size (how far back a window holding an address can start).
  std::multimap<uint64_t, uint32_t> title_windows;
  uint64_t largest_title_window = 0;
  // Ranges D3D12 refused to open, by base (open): their size, the allocation they are in, the
  // part size open was asked with and whether it opened parts, and when.
  static constexpr uint64_t kRefusedRetryMs = 2000;
  struct Refused {
    uint64_t size, allocation_base, allocation_end, part, when;
    bool whole;
  };
  std::map<uint64_t, Refused> refused_ranges;
  std::mutex open_lock;        // one window made outside the lock at a time (OpenPlan)
  uint64_t device_epoch = 0;   // counted at each forget and rebuild: a plan of another device is dropped
  // Whether open(address, len, part, reach) would ask for a range D3D12 refused under
  // kRefusedRetryMs ago, told from that refusal without a VirtualQuery (a refused allocation's
  // views asked three each, under the native lock).
  bool recently_refused(uint64_t address, uint64_t len, uint64_t part, bool reach, uint64_t now) const {
    auto it = refused_ranges.upper_bound(address);
    if (it == refused_ranges.begin()) return false;
    --it;
    const Refused& r = it->second;
    if (now - r.when >= kRefusedRetryMs || address - it->first >= r.size || part != r.part) return false;
    if (reach) len = std::min(kRootReach, r.allocation_end - address);
    if (address + len > r.allocation_end) return false;
    uint64_t lo = r.allocation_base, hi = r.allocation_end;
    if (!r.whole) {
      lo = r.allocation_base + (address - r.allocation_base) / part * part;
      hi = std::min(r.allocation_end, r.allocation_base + ((address + len - 1 - r.allocation_base) / part + 1) * part);
    }
    return lo == it->first && hi - lo == r.size;
  }
  // The title window holding [address, address + len), or with `reach` one holding `address` and
  // reaching kRootReach past it or to its allocation's end; 0 when none does.
  // For host_buffer_at's thread cache: window n's range and the base of the next title window
  // above it (UINT64_MAX: none). A range inside the window and below that base is answered by
  // title_window_over with window n (it takes the highest base at or below the address first).
  void title_window_bounds(uint32_t n, uint64_t* base, uint64_t* end, uint64_t* next) const {
    const Window& w = windows[n];
    *base = w.base;
    *end = w.base + w.size;
    const auto it = title_windows.upper_bound(w.base);
    *next = it == title_windows.end() ? UINT64_MAX : it->first;
  }

  uint32_t title_window_over(uint64_t address, uint64_t len, bool reach) const {
    for (auto it = title_windows.upper_bound(address); it != title_windows.begin();) {
      --it;
      if (it->first + largest_title_window <= address) break;
      const Window& w = windows[it->second];
      if (address - w.base >= w.size) continue;
      const uint64_t end = w.base + w.size;
      if (reach ? end - address >= kRootReach || end >= w.allocation_end : address + len <= end) return it->second;
    }
    return 0;
  }

  // A heap over title memory [base, base + size): the whole allocation from its base, or with
  // Device13 any committed part of one.
  static HRESULT open_heap(ID3D12Device3* device, uint64_t base, uint64_t size, bool whole, ComPtr<ID3D12Heap>& out) {
    if (whole) return device->OpenExistingHeapFromAddress(reinterpret_cast<void*>(base), IID_PPV_ARGS(&out));
    ComPtr<ID3D12Device13> d13;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d13)))) return E_NOINTERFACE;
    return d13->OpenExistingHeapFromAddress1(reinterpret_cast<void*>(base), size, IID_PPV_ARGS(&out));
  }

  // The title window holding [address, address + len), opened now if none does (see
  // title_window_over for `reach`): its number, 0 when the memory cannot be opened. With window
  // parts, a new window covers the `part`-sized parts of its allocation the range touches.
  uint32_t open(uint64_t address, uint64_t len = 1, uint64_t part = kWindowPart, bool reach = false) {
    if (!len) len = 1;
    if (const uint32_t n = title_window_over(address, len, reach)) return n;
    const uint64_t now = GetTickCount64();
    if (recently_refused(address, len, part, reach, now)) return t_refused_lately = true, 0;
    if (!reach) {
      uint64_t span_base = 0, span_end = 0;
      bool is_private = false;
      if (allocation_span(address, &span_base, &span_end, &is_private) && (!is_private || address + len > span_end)) {
        return t_open_fail = kOpenPastEnd, 0;
      }
    }
    uint64_t base = 0, size = 0;
    if ((address >> kAddressBits) || !allocation(address, base, size)) return t_open_fail = kOpenNotAllocation, 0;
    const uint64_t allocation_base = base, allocation_end = base + size;
    if (reach) len = std::min(kRootReach, allocation_end - address);
    if (address + len > allocation_end) return t_open_fail = kOpenPastEnd, 0;
    bool whole = true;
    if (window_parts() && size > part) {
      static std::atomic<int> no_parts{-1};  // whether the device opens parts: -1 not asked
      if (no_parts.load() < 0) {
        ComPtr<ID3D12Device13> d13;
        no_parts = FAILED(device.As(&d13)) ? 1 : 0;
        logf("gpu memory: windows by part (AMERICAS_WINDOW_PARTS): %s", no_parts ? "the device has no OpenExistingHeapFromAddress1: whole allocations" : "on");
      }
      if (!no_parts) {
        const uint64_t lo = base + (address - base) / part * part;
        const uint64_t hi = std::min(base + size, base + ((address + len - 1 - base) / part + 1) * part);
        base = lo;
        size = hi - lo;
        whole = false;
      }
    }
    if (base % kPage || (base + size) >> kAddressBits || size > (uint64_t{0xFFFF} + 1) * kPage) return t_open_fail = kOpenBadSpan, 0;
    if (windows.size() + 1 >= next_view) return t_open_fail = kOpenNoRoom, fail("no room for more windows"), 0;
    // A range D3D12 refused to open is not asked again for kRefusedRetryMs: every view into it
    // tried again (release_for_host_write, OpenExistingHeapFromAddress, a walk of its regions), all
    // under the native lock (run 51: 61,496 views not reachable, most into the 108 KiB allocation
    // at 0x100000000, small integers read as a V#'s address; the title's recording threads waited
    // 43% of their time on that lock).
    if (const auto r = refused_ranges.find(base); r != refused_ranges.end()) {
      if (r->second.size == size && now - r->second.when < kRefusedRetryMs) return t_open_fail = kOpenRefusedBase, 0;
      refused_ranges.erase(r);
    }
    OpenPlan local;
    OpenPlan& plan = t_open_plan ? *t_open_plan : local;
    plan.wanted = true;
    plan.address = address, plan.len = len, plan.part = part, plan.reach = reach;
    plan.base = base, plan.size = size, plan.whole = whole, plan.when = now;
    plan.allocation_base = allocation_base, plan.allocation_end = allocation_end;
    plan.device = device;
    plan.epoch = device_epoch;
    if (t_open_plan) return t_open_fail = kOpenNoFail, 0;  // made outside the lock (open_then_find)
    make_window(plan);
    return publish_window(plan);
  }

  // The plan's heap and buffer (open's), on its device; no member state: run with or without the
  // memory's lock. plan.refused: D3D12 would not open the range.
  static void make_window(OpenPlan& plan) {
    const uint64_t base = plan.base, size = plan.size;
    const bool whole = plan.whole;
    Window& w = plan.w;
    w.base = base;
    w.size = size;
    w.part = !whole;
    w.allocation_end = plan.allocation_end;
    // D3D12 opens only an allocation whose pages are all read-write: one read-only page (a write
    // watch leaves watched pages so) and it refuses the whole allocation (the
    // title's 2.1 GiB allocation, full of textures, was refused so). Watched ranges in it are
    // released first: reported written, their textures are uploaded again.
    mem::release_for_host_write(reinterpret_cast<const void*>(base), size);
    if (FAILED(open_heap(plan.device.Get(), base, size, whole, w.heap))) {
      plan.refused = true;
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
      return;
    }
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(plan.device->CreatePlacedResource(w.heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&w.buffer)))) {
      logf("gpu memory: no buffer over an opened allocation");
      w.heap.Reset();
      return;
    }
    w.buffer->SetName(widen("window over 0x" + hex(base) + " (" + format_bytes(size) + ")").c_str());
    ledger_track(MemoryKind::Window, w.heap.Get(), size, base, whole ? "a title allocation opened" : "a part of a title allocation opened");
    ledger_name_addresses(MemoryKind::Window, w.buffer.Get(), base, "a window over title memory");
  }

  // The plan's window made a window (its number), under lock: refused ranges noted; dropped (0) if
  // the device changed meanwhile, or the window that another made meanwhile given instead.
  uint32_t publish_window(OpenPlan& plan) {
    plan.wanted = false;
    if (plan.epoch != device_epoch || !usable || lost) return 0;
    if (plan.refused) {
      t_open_fail = kOpenRefusedNow;
      refused_ranges[plan.base] = {plan.size, plan.allocation_base, plan.allocation_end, plan.part, plan.when, plan.whole};
      return 0;
    }
    if (!plan.w.buffer) return 0;
    if (const uint32_t n = title_window_over(plan.address, plan.len, plan.reach)) return n;
    if (windows.size() + 1 >= next_view) return t_open_fail = kOpenNoRoom, fail("no room for more windows"), 0;
    const uint64_t base = plan.base, size = plan.size;
    const bool whole = plan.whole;
    const uint64_t gpu_at = plan.w.buffer->GetGPUVirtualAddress();  // for a page fault's address
    const uint32_t n = add_window(std::move(plan.w));
    title_windows.emplace(base, n);
    largest_title_window = std::max(largest_title_window, size);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
      logf("gpu memory: window %u over %s at 0x%s (%s%s), at GPU 0x%s", n, whole ? "the allocation" : "a part of the allocation", hex(base).c_str(),
           format_bytes(size).c_str(), plan.reach ? ", a root view's reach" : "", hex(gpu_at).c_str());
    }
    std::vector<uint32_t> entries(size / kPage);
    for (uint32_t k = 0; k < entries.size(); ++k) entries[k] = (n << 16) | k;
    std::lock_guard p(pending_lock);
    add_pending(base / kPage, std::move(entries));
    return n;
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
    ledger_name_addresses(MemoryKind::Window, w.buffer.Get(), 0, "a window over title memory");
    const uint64_t gpu_at = w.buffer->GetGPUVirtualAddress();  // for a page fault's address
    pool_window = add_window(std::move(w));
    logf("gpu memory: window %u over the physical page pool, %s, at GPU 0x%s", pool_window, format_bytes(pages * kPage).c_str(),
         hex(gpu_at).c_str());
  }

  // [address, address + size) of the title's GPU memory as the page table maps it (the title's own
  // GPU mappings: map_gpu_pages, the pool's views): consecutive pages of one window, whose number
  // and offset come back; false otherwise. Lazy pages so viewed get tiles (want_lazy). Under lock
  // and pending_lock.
  bool window_by_table(uint64_t address, uint64_t size, bool reach, uint32_t* window, uint64_t* offset) {
    const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
    uint32_t first = 0;
    for (uint64_t p = page; p <= last; ++p) {
      const auto it = known.find(p >> 10);
      const uint32_t e = it == known.end() || !it->second ? 0u : it->second[p & 1023];
      if (!e) return false;
      if (p == page) first = e;
      else if (e != first + static_cast<uint32_t>(p - page) || (e >> 16) != (first >> 16)) return false;
    }
    const uint32_t n = first >> 16;
    if (!n || n >= windows.size() || !windows[n].buffer) return false;
    if (lazy_ids[n & 0xFFFF].load(std::memory_order_relaxed)) {
      // A root view (`reach`): every page the title maps on from it in a row in the same copy (its
      // buffer's size is not known). Run 11 gave its first page alone a tile: a mesh program read
      // zeros past it and the GPU hung (list 3915's DispatchMesh, root SRV 0x7921aa650).
      uint64_t end = last;
      if (reach) {
        for (uint64_t p = last + 1;; ++p) {
          const auto it = known.find(p >> 10);
          const uint32_t e = it == known.end() || !it->second ? 0u : it->second[p & 1023];
          if (!e || e != first + static_cast<uint32_t>(p - page) || (e >> 16) != (first >> 16)) break;
          end = p;
        }
      }
      for (uint64_t p = page; p <= end; ++p) want_lazy(first + static_cast<uint32_t>(p - page));
    }
    *window = n;
    *offset = uint64_t{first & 0xFFFF} * kPage + address % kPage;
    return true;
  }

  // The host buffer that shows title GPU memory [address, address + size), and the offset in it:
  // a window over title memory (opened now if need be), the pool's, or a lazy-pool chunk's copy.
  // Under lock.
  // `reach`: a root view (size unknown; see kRootReach).
  // The places that need no system call come first: a title window over it, the pool's pages, the
  // lazy pool's mirror; only then a new window over a title allocation (open: VirtualQuery). The
  // pool's and lazy pool's pages are views of sections, never the private memory open takes, so
  // the order changes no answer; asked first, every view of them queried its address (run 52: the
  // title's recording threads waited on the native lock behind make_buffer's queries, each slow
  // while the write watch's protection changes hold the process's address-space lock).
  // `window`: the window whose buffer it is (0 for the mirror's segments, which are no window).
  bool buffer_at(uint64_t address, uint64_t size, bool reach, ID3D12Resource** resource, uint64_t* offset, uint32_t* window = nullptr) {
    uint32_t unused = 0;
    if (!window) window = &unused;
    *window = 0;
    const auto from_window = [&](uint32_t n) {
      const Window& w = windows[n];
      if (!w.buffer) return false;
      *resource = w.buffer.Get();
      *offset = address - w.base;
      *window = n;
      return true;
    };
    // Open title windows first, then the pool's and the mirror's pages, and only then open asks
    // VirtualQuery (which opens only private memory, never those mapped pages): under contention
    // for the address space (the write watch's protection changes) one query took most of the
    // native lock's time (run 52: allocation < open < buffer_at the top stack while the title's
    // recording threads waited 54% of their time on that lock).
    t_found_by = kFoundNone;
    if (const uint32_t n = title_window_over(address, size ? size : 1, reach)) return t_found_by = kFoundTitleWindow, from_window(n);
    if (!pool_window || pool_window == UINT32_MAX) {
      const uint32_t n = open(address, size, reach ? kWindowPart : kViewPart, reach);
      if (n) t_found_by = kFoundOpened;
      return n && from_window(n);
    }
    std::unique_lock p(pending_lock);
    const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
    auto it = pool_views.upper_bound(page);
    if (it != pool_views.begin()) {
      --it;
      const uint64_t first = it->first, pool = it->second.second;
      uint64_t count = it->second.first;
      if (page - first < count && windows[pool_window].buffer) {
        // On through the views after it that go on in the title's pages and the pool's pages
        // alike: the title maps a large allocation of physical pages as several views (one per
        // run its pages came in), and a view across two of them was made null (run 19: the
        // title's 174 MiB UAV and indirect buffer, every view of it).
        for (auto next = std::next(it); last - first >= count && next != pool_views.end() && next->first == first + count &&
                                        next->second.second == pool + count;
             ++next) {
          count += next->second.first;
        }
        if (last - first < count) {
          *resource = windows[pool_window].buffer.Get();
          *offset = (pool + (page - first)) * kPage + address % kPage;
          *window = pool_window;
          t_found_by = kFoundPool;
          return true;
        }
      }
    }
    // Pages the title maps for its GPU only (the streamed meshes' and buffers' lazy-pool pages):
    // 566,878 buffer views were null in run 10 for want of this. Through the mirror of the title's
    // GPU addresses (va_segment): every page of the range at its own GPU address. A root view
    // (`reach`) reads on past its address, as far as the title maps pages in a row.
    const uint64_t seg = va_segment_of(page);
    const uint32_t first_entry = known_entry(page);
    // Committed-pool pages the pool's window does not show in a row (above): views of the pool's
    // section, which `open` never opens and the page table shows no other way. Answered here:
    // asking on held the GPU memory's lock 6.8 us a lookup (run 109: 7.9 million failed lookups,
    // 53 s, beside 172 s of other threads waiting for that lock).
    if (first_entry && (first_entry >> 16) == pool_window) return false;
    if (const uint32_t e = first_entry;
        e && lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed) && last < va_segment_end(seg)) {
      if (ID3D12Resource* mirror = va_segment(seg)) {
        if (va_used.insert(seg).second) {
          // A segment new to views: the pages views read through the one it overlaps are shown in
          // it too (remap_va, at the next flush).
          for (const uint64_t q : va_wanted) {
            if (q >= seg * kVaStridePages && q < va_segment_end(seg)) va_changes.push_back(q);
          }
        }
        if (!reach) {
          for (uint64_t q = page; q <= last; ++q) want_va(q);
        } else if (!va_root.count(va_key(page, seg))) {
          // A root view reads on to its buffer's end, which nothing says (the reference's copies:
          // to the copy's end): every page the title maps from it on in a row, to the segment's
          // end; and the pages it maps after them later (add_pending). With 64 MiB of them, run 14's
          // mesh programs read zeros from their geometry heaps and the GPU hung.
          const uint64_t end = mapped_run_end(page, va_segment_end(seg));
          for (uint64_t q = page; q <= end; ++q) {
            va_root.insert(va_key(q, seg));
            want_va(q);
          }
        }
        *resource = mirror;
        *offset = address - seg * kVaStride;
        t_found_by = kFoundMirror;
        return true;
      }
    }
    p.unlock();  // (open as before, outside it)
    if (const uint32_t n = open(address, size, reach ? kWindowPart : kViewPart, reach)) return t_found_by = kFoundOpened, from_window(n);
    if (t_open_plan && t_open_plan->wanted) return false;  // the window first, as here (open_then_find)
    p.lock();
    uint32_t n = 0;
    if (!window_by_table(address, size, reach, &n, offset)) return false;
    *resource = windows[n].buffer.Get();
    *window = n;
    t_found_by = kFoundTable;
    return true;
  }

  // buffer_at's answer where it changes nothing, under a shared hold of lock (it takes
  // pending_lock shared): kShown with the buffer, kNotShown where buffer_at gives none without
  // changing anything, kAsk where it would change something (open a window, make a mirror segment,
  // give pages new to views tiles or the mirror; the table's path): then buffer_at, exclusive. The
  // same order as buffer_at's, so the same answer.
  enum Shared { kShown, kNotShown, kAsk };
  Shared buffer_at_shared(uint64_t address, uint64_t size, bool reach, ID3D12Resource** resource, uint64_t* offset, uint32_t* window) {
    *window = 0;
    if (!started || !usable || lost) return kAsk;  // (ready()'s start or rebuild)
    t_found_by = kFoundNone;
    if (const uint32_t n = title_window_over(address, size ? size : 1, reach)) {
      if (!windows[n].buffer) return kNotShown;
      *resource = windows[n].buffer.Get();
      *offset = address - windows[n].base;
      *window = n;
      t_found_by = kFoundTitleWindow;
      return kShown;
    }
    if (!pool_window || pool_window == UINT32_MAX) return kAsk;
    const uint64_t w0 = cpu_timing_start();
    std::shared_lock p(pending_lock);
    if (w0) g_pending_wait_ticks.fetch_add(lookup_ticks() - w0, std::memory_order_relaxed);
    const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
    auto it = pool_views.upper_bound(page);
    if (it != pool_views.begin()) {
      --it;
      const uint64_t first = it->first, pool = it->second.second;
      uint64_t count = it->second.first;
      if (page - first < count && windows[pool_window].buffer) {
        for (auto next = std::next(it); last - first >= count && next != pool_views.end() && next->first == first + count &&
                                        next->second.second == pool + count;
             ++next) {
          count += next->second.first;
        }
        if (last - first < count) {
          *resource = windows[pool_window].buffer.Get();
          *offset = (pool + (page - first)) * kPage + address % kPage;
          *window = pool_window;
          t_found_by = kFoundPool;
          t_pool_run = {first, count, pool};
          return kShown;
        }
      }
    }
    const uint64_t seg = va_segment_of(page);
    const uint32_t e = known_entry(page);
    if (e && (e >> 16) == pool_window) return kNotShown;
    if (!e) {
      // No page-table entry for its first page: buffer_at's last two places are open (a title
      // allocation not opened yet: committed private memory, VirtualQuery) and the table (which
      // answers nothing without that entry). Memory that is not committed private is in neither:
      // answered here, without the exclusive hold. Run 289: 237,301 such lookups (V#s over pages
      // nothing maps) held the lock exclusively 16 us each, 3.9 s in which every other lookup waited.
      // Pages of a physical-page reservation are never private (title memory refuses commits there):
      // answered without asking Windows, whose query took 15 us a lookup while the address space was
      // busy (run shared-views: 3.0 million of them, 45.3 s).
      if (mem::title_memory().in_physical_reservation(address)) {
        g_lookups_reserved.fetch_add(1, std::memory_order_relaxed);
        return kNotShown;
      }
      // A view past the end of the title reservation it starts in: open gives no window for it
      // (past_reservation), nor the table without an entry.
      NotPrivate& np = t_not_private;
      np.refresh(g_lookup_submission.load(std::memory_order_acquire), mem::title_memory().private_commits());
      if (auto r = np.ranges.upper_bound(address); r != np.ranges.begin() && address < (--r)->second) {
        g_lookups_remembered.fetch_add(1, std::memory_order_relaxed);
        return kNotShown;
      }
      // Not private memory, or a view past the end of its allocation: open gives no window
      // (its checks, as allocation_span answers them), nor the table without an entry.
      {
        uint64_t base = 0, end = 0;
        bool is_private = false;
        if (allocation_span(address, &base, &end, &is_private) && (!is_private || (!reach && address + size > end))) {
          g_lookups_past_end.fetch_add(1, std::memory_order_relaxed);
          return kNotShown;
        }
      }
      g_lookups_queried.fetch_add(1, std::memory_order_relaxed);
      MEMORY_BASIC_INFORMATION mb;
      if (VirtualQuery(reinterpret_cast<void*>(address), &mb, sizeof mb) == sizeof mb && (mb.State != MEM_COMMIT || mb.Type != MEM_PRIVATE)) {
        const uint64_t start = reinterpret_cast<uint64_t>(mb.BaseAddress);
        np.ranges[start] = start + mb.RegionSize;
        return kNotShown;
      }
      // Committed private memory open refused lately: buffer_at's open would give no window
      // without trying again, nor its table without an entry (run miss-paths: 100,882 such lookups
      // held the lock exclusively).
      if (recently_refused(address, size, reach ? kWindowPart : kViewPart, reach, GetTickCount64())) return kNotShown;
      return kAsk;
    }
    if (!lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed) || last >= va_segment_end(seg)) return kAsk;
    const auto s = va_segments.find(seg);
    if (s == va_segments.end() || !s->second || !va_used.count(seg)) return kAsk;
    if (reach) {
      if (!va_root.count(va_key(page, seg))) return kAsk;
    } else {
      for (uint64_t q = page; q <= last; ++q) {
        if (!va_wanted.count(q)) return kAsk;
      }
    }
    *resource = s->second.Get();
    *offset = address - seg * kVaStride;
    t_found_by = kFoundMirror;
    return kShown;
  }
  // aligned_buffer_at's answer where its buffer is placed already (kAsk otherwise), as above.
  Shared aligned_buffer_at_shared(uint64_t address, uint64_t size, uint32_t element, ID3D12Resource** resource, uint64_t* offset) {
    uint64_t start = 0, back = 0;
    if (!aligned_start(address, size, element, &start, &back)) return kNotShown;
    ID3D12Resource* shown = nullptr;
    uint64_t at = 0;
    uint32_t n = 0;
    const Shared found = buffer_at_shared(start, back + size, false, &shown, &at, &n);
    if (found != kShown) return found;
    if (at % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT || !n || !windows[n].heap) return kNotShown;
    const Window& w = windows[n];
    const uint64_t end = std::min(w.size, (at + back + size + kViewPart - 1) / kViewPart * kViewPart);
    const auto placed = w.aligned.find({at, end - at});
    if (placed == w.aligned.end() || !placed->second) return kAsk;
    *resource = placed->second.Get();
    *offset = back;
    return kShown;
  }

  // A buffer over title memory [address, address + size) in which `address` lies a whole number of
  // `element`-byte elements from its start (D3D12 starts a structured view at a whole element of
  // its buffer; the console's V# starts at any byte, so a window's own buffer, at the window's 2 MiB
  // boundary, starts few of the title's structured views): a buffer placed on the heap of the window
  // that shows the memory, at the 64 KiB boundary (D3D12's placement alignment) T at or below
  // `address` with address - T a multiple of `element`, over [T, address + size) and on to the end
  // of that 2 MiB part. The view reads and writes the title's bytes in place: before, such a view
  // read an aligned copy refreshed only between submissions (not what the GPU wrote in between),
  // and a UAV was null (its writes lost). Title windows and the pool's (their buffers are placed at
  // offset 0 of a heap); a lazy-pool chunk's reserved copy has no heap to place on. Under lock.
  // The 64 KiB boundary T at or below `address` with address - T a whole number of `element`s
  // (aligned_buffer_at): T and address - T; false when there is none.
  static bool aligned_start(uint64_t address, uint64_t size, uint32_t element, uint64_t* start, uint64_t* back_out) {
    constexpr uint64_t kPlace = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (!element || !size) return false;
    const uint64_t g = std::gcd(uint64_t{element}, kPlace), r = address % kPlace;
    if (r % g) return false;  // no whole number of elements from a 64 KiB boundary reaches it
    // k elements back, k * element = r (mod kPlace): k = (r / g) * (element / g)^-1 mod kPlace / g,
    // element / g odd (its inverse modulo 2^64 by Newton's iteration, 3 bits right doubling 5 times).
    const uint64_t odd = element / g, m = kPlace / g;
    uint64_t inverse = odd;
    for (int i = 0; i < 5; ++i) inverse *= 2 - odd * inverse;
    const uint64_t back = (r / g) * inverse % m * element;
    if (back > address) return false;
    *start = address - back;
    *back_out = back;
    return true;
  }
  bool aligned_buffer_at(uint64_t address, uint64_t size, uint32_t element, ID3D12Resource** resource, uint64_t* offset) {
    constexpr uint64_t kPlace = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    uint64_t start = 0, back = 0;
    if (!aligned_start(address, size, element, &start, &back)) return false;
    ID3D12Resource* shown = nullptr;
    uint64_t at = 0;
    uint32_t n = 0;
    if (!buffer_at(start, back + size, false, &shown, &at, &n) || at % kPlace || !n || !windows[n].heap) return false;
    Window* w = &windows[n];
    const uint64_t end = std::min(w->size, (at + back + size + kViewPart - 1) / kViewPart * kViewPart);
    ComPtr<ID3D12Resource>& placed = w->aligned[{at, end - at}];
    if (!placed) {
      D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, end - at, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                             D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      if (FAILED(device->CreatePlacedResource(w->heap.Get(), at, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed)))) {
        w->aligned.erase({at, end - at});
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
          logf("gpu memory: no buffer placed at +%s of the window over 0x%s (%s)", format_bytes(at).c_str(), hex(w->base).c_str(),
               format_bytes(end - at).c_str());
        }
        return false;
      }
      placed->SetName(widen("aligned buffer at +" + format_bytes(at) + " of the window over 0x" + hex(w->base)).c_str());
      ++aligned_buffers;
    }
    *resource = placed.Get();
    *offset = back;
    return true;
  }
  uint64_t aligned_buffers = 0;  // placed so far (the frame summary)

  // Why buffer_at gives no buffer for [address, address + size) (the log's reason for a view made
  // null): the memory's kind there, the pool's views over it, the lazy pool's entry. Under lock.
  std::string unreachable_why(uint64_t address, uint64_t size) {
    std::string why;
    MEMORY_BASIC_INFORMATION mb{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mb, sizeof mb) == sizeof mb) {
      why += mb.State == MEM_FREE ? "free" : mb.State == MEM_RESERVE ? "reserved" : "committed";
      why += mb.Type == MEM_PRIVATE ? " private" : mb.Type == MEM_MAPPED ? " mapped" : mb.Type == MEM_IMAGE ? " image" : "";
      why += " (region of " + format_bytes(mb.RegionSize) + " at 0x" + hex(reinterpret_cast<uint64_t>(mb.BaseAddress)) + ")";
    }
    std::lock_guard p(pending_lock);
    const uint64_t page = address / kPage, last = (address + size - 1) / kPage;
    size_t views = 0, breaks = 0;
    uint64_t covered = 0, expect_title = 0, expect_pool = 0;
    auto it = pool_views.upper_bound(page);
    if (it != pool_views.begin()) --it;
    for (; it != pool_views.end() && it->first <= last; ++it) {
      const uint64_t vf = it->first, vn = it->second.first, vp = it->second.second;
      if (vf + vn <= page) continue;
      if (views && (vf != expect_title || vp != expect_pool)) ++breaks;
      ++views;
      covered += std::min(vf + vn, last + 1) - std::max(vf, page);
      expect_title = vf + vn;
      expect_pool = vp + vn;
    }
    why += "; pool views over it " + std::to_string(views) + " (" + std::to_string(covered) + " of " + std::to_string(last - page + 1) +
           " pages, " + std::to_string(breaks) + " breaks in the pool's order)";
    if (const uint32_t e = known_entry(page)) why += "; page-table entry 0x" + hex(e);
    if (pool_window == 0 || pool_window == UINT32_MAX) why += "; the pool is not open";
    return why;
  }

  // Lifted view `n`'s slot ({} for one not in a heap made on this device).
  D3D12_CPU_DESCRIPTOR_HANDLE lifted_handle(uint32_t n) const {
    if (n < kViewSlots) return {};
    const uint32_t k = n - kViewSlots;
    if (k / kViewSlots >= lifted_heaps.size()) return {};
    D3D12_CPU_DESCRIPTOR_HANDLE h = lifted_heaps[k / kViewSlots]->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{k % kViewSlots} * step;
    return h;
  }
  bool lifted_handed_out(uint32_t n) const {
    const uint32_t k = n - kViewSlots;
    return n >= kViewSlots && k / 32 < lifted_live.size() && (lifted_live[k / 32] & (1u << (k % 32)));
  }

  // A title texture view's number (lifted_heaps); 0 only when D3D12 makes no more heaps.
  uint32_t allocate_lifted_view(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
    uint32_t n = 0;
    if (!free_lifted.empty()) {
      n = free_lifted.back();
      free_lifted.pop_back();
    } else {
      if (next_lifted == UINT32_MAX) return 0;
      if ((next_lifted - kViewSlots) / kViewSlots >= lifted_heaps.size()) {
        D3D12_DESCRIPTOR_HEAP_DESC d{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewSlots, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ComPtr<ID3D12DescriptorHeap> h;
        if (FAILED(device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)))) return fail("no heap for more texture views"), 0;
        lifted_heaps.push_back(std::move(h));
        lifted_live.resize(lifted_heaps.size() * (kViewSlots / 32), 0u);
        logf("gpu memory: texture views: heap %zu made (%zu views)", lifted_heaps.size(), lifted_heaps.size() * size_t{kViewSlots});
      }
      n = next_lifted++;
    }
    const uint32_t k = n - kViewSlots;
    lifted_live[k / 32] |= 1u << (k % 32);
    if (handle) *handle = lifted_handle(n);
    return n;
  }

  // A slot of the shader heap itself, from the top down (0 when it is full): the views our own
  // programs read through ResourceDescriptorHeap with that heap set (allocate_helper_view_slot).
  // The title's texture views take lifted slots (allocate_lifted_view).
  uint32_t allocate_helper_view(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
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
    if (n >= kViewSlots) {
      if (!lifted_handed_out(n)) return;  // (a reattach forgot it)
      D3D12_SHADER_RESOURCE_VIEW_DESC v{};
      v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      v.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(nullptr, &v, lifted_handle(n));  // copied from it later: a null view
      present::check_removed(device, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
      const uint32_t k = n - kViewSlots;
      lifted_live[k / 32] &= ~(1u << (k % 32));
      free_lifted.push_back(n);
      return;
    }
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
    present::check_removed(device, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
    set_live(n, false);
    free_views.push_back(n);
  }

  // The page table's changed entries uploaded into `list` (to `to`, the table as it was under
  // lock), and the GPU pages showing card pages mapped at this flush given back in `homes_live`. Not
  // under the memory's lock: under it every lookup and root signature's read waited behind the
  // upload buffer's making and filling (run lock-holds: flush_page_table held it alone 20.4 s in
  // all, the longest 268 ms).
  void flush(ID3D12GraphicsCommandList* list, ID3D12Device* d, ID3D12Resource* to, std::vector<uint64_t>* homes_live) {
    // Under pending_lock only what the flush takes: the entries changed since the last one, the
    // table, an upload buffer of an earlier flush the GPU is done with. Making, filling and
    // recording the upload outside it: buffer_at_shared takes it shared at every lookup in the
    // pool, and waited 32.5 s in a run behind flushes that made a new upload buffer each time under
    // it alone (run 1216-0547: 18,705 flushes).
    std::lock_guard one(flush_lock);
    std::vector<std::pair<uint64_t, std::vector<uint32_t>>> taken;
    ComPtr<ID3D12Resource> dest, upload;
    std::vector<ComPtr<ID3D12Resource>> let_go;  // released outside the lock
    size_t bytes = 0;
    {
      std::lock_guard drain(pending_lock);
      // Card pages' CPU views named since the last flush: their entries go up now, their textures
      // are told after it (flush_page_table).
      home_live_pages.insert(home_live_pages.end(), home_named.begin(), home_named.end());
      home_named.clear();
      homes_live->swap(home_live_pages);
      if (present::HostGpu* gpu = present::host_gpu()) {
        const uint64_t tick = GetTickCount64();
        std::erase_if(uploads, [&](Upload& u) {
          if (u.fence == kPending || !gpu->done(u.fence)) return false;
          if (u.lazy) spare_lazy.push_back({std::move(u.resource), tick});
          else if (u.entries) spare_uploads.push_back({std::move(u.resource), tick});
          else let_go.push_back(std::move(u.resource));
          return true;
        });
        const auto idle = [&](SpareLazy& s) {
          if (tick - s.since < kSpareIdleMs) return false;
          let_go.push_back(std::move(s.resource));
          return true;
        };
        std::erase_if(spare_lazy, idle);
        std::erase_if(spare_uploads, idle);
      }
      if (pending.empty() || !table || table.Get() != to) return;
      // The chunks (1024 entries) the changes touched, uploaded whole from the table as the CPU
      // knows it, runs of consecutive chunks in one copy: the changes one by one were a copy each,
      // thousands a flush (run 1218-1056: 21.5 ms of a submission's upkeep in the entries' upload).
      // `known` holds every change pending names (add_pending), so its chunks are their values.
      std::vector<uint64_t> chunks;
      for (const auto& [first, entries] : pending) {
        if (entries.empty()) continue;
        for (uint64_t c = first >> 10, last = (first + entries.size() - 1) >> 10; c <= last; ++c) chunks.push_back(c);
      }
      pending.clear();
      std::sort(chunks.begin(), chunks.end());
      chunks.erase(std::unique(chunks.begin(), chunks.end()), chunks.end());
      for (size_t k = 0; k < chunks.size();) {
        size_t run = 1;
        while (k + run < chunks.size() && chunks[k + run] == chunks[k] + run) ++run;
        std::vector<uint32_t> values(run * 1024, 0u);
        for (size_t r = 0; r < run; ++r) {
          if (const auto it = known.find(chunks[k + r]); it != known.end() && it->second) {
            std::memcpy(values.data() + r * 1024, it->second.get(), 1024 * sizeof(uint32_t));
          }
        }
        taken.emplace_back(chunks[k] << 10, std::move(values));
        k += run;
      }
      dest = table;
      for (const auto& [first, entries] : taken) bytes += entries.size() * 4;
      // The smallest done one that holds them; the others let go (what the flushes in flight hold
      // is all that is kept).
      auto best = spare_uploads.end();
      for (auto it = spare_uploads.begin(); it != spare_uploads.end(); ++it) {
        const uint64_t width = it->resource->GetDesc().Width;
        if (width >= bytes && (best == spare_uploads.end() || width < best->resource->GetDesc().Width)) best = it;
      }
      if (best != spare_uploads.end()) {
        upload = std::move(best->resource);
        spare_uploads.erase(best);
      }
    }
    if (!upload) {
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_UPLOAD;
      D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, std::bit_ceil(std::max<uint64_t>(bytes, 65536)), 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                             D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
      // The bytes used are written below: not zeroed (CREATE_NOT_ZEROED).
      if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&upload)))) {
        // None now: the entries go back, ahead of those changed since (the next flush takes them).
        std::lock_guard back(pending_lock);
        taken.insert(taken.end(), std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end()));
        pending.swap(taken);
        return;
      }
      upload->SetName(L"page table entries");
      ledger_track(MemoryKind::Upload, upload.Get(), 0, 0, "page table entries");
    }
    uint8_t* p = nullptr;
    if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&p))) || !p) {
      // Not mapped (a lost device: run 1216-1449 wrote the entries through null here): the
      // entries go back, as above.
      std::lock_guard back(pending_lock);
      taken.insert(taken.end(), std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end()));
      pending.swap(taken);
      return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {dest.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    size_t at = 0;
    for (const auto& [first, entries] : taken) {
      // A page without a window: the null view's entry on the GPU (shader::kUnmappedEntry).
      uint32_t* out = reinterpret_cast<uint32_t*>(p + at);
      for (size_t k = 0; k < entries.size(); ++k) out[k] = entries[k] ? entries[k] : shader::kUnmappedEntry;
      list->CopyBufferRegion(dest.Get(), first * 4, upload.Get(), at, entries.size() * 4);
      at += entries.size() * 4;
    }
    upload->Unmap(0, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    std::lock_guard noted(pending_lock);
    uploads.push_back({kPending, list, std::move(upload), true});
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
  AM_MEMORY_ALONE(g, m.lock);
  m.forget();
}

// The title memory's listener: views of physical pages mapped or unmapped.
void on_view(uint64_t address, uint64_t pages, int64_t pool_page, bool gpu_view) {
  // A page's views mapped from another slot by a move or a fill: their entries come from
  // card_home_moved or card_home_give_back, and the bytes they show do not go.
  if (mem::remapping_same_bytes()) return;
  // Ray-tracing structures named in pages unmapped or mapped again end (queued: the listener runs
  // under the title memory's lock); so are our copies of textures there (judged at the frame's end:
  // bindings_frame_ended).
  rt_title_memory_gone(address, pages * kPage);
  bindings_title_memory_gone(address, pages * kPage);
  GpuMemory& m = memory();
  if (!m.pool_window || m.pool_window == UINT32_MAX || (address >> kAddressBits)) return;
  std::vector<uint32_t> entries(pages, 0u);
  if (pool_page >= 0 || (gpu_view && pool_page <= -2)) {
    // The committed pool's views, and the lazy pool's the GPU sees where the CPU does (the title's
    // GPU page heap: gpu_view). Not every lazy view: the title maps views of its whole 6.1 GiB
    // allocation (the lazy pool) at its start, and windows over all of it (96 chunks) filled the
    // GPU's shared memory budget and paged the run to a crawl. Those lazy pages get windows where
    // the title maps them for the GPU itself (map_gpu_pages). A lazy page's code counts down.
    AM_MEMORY_ALONE(g, m.lock);
    const int64_t step = pool_page >= 0 ? 1 : -1;
    for (uint64_t k = 0; k < pages; ++k) entries[k] = m.pool_entry(pool_page + step * static_cast<int64_t>(k));
  } else if (pool_page <= -2 && m.home_bit_words.load(std::memory_order_acquire)) {
    // Card pages' CPU views (memory-plan 2a): the console's one address, so what the title names
    // there (its textures) the GPU reads from the card.
    bool any = false;
    for (uint64_t k = 0; k < pages && !any; ++k) any = m.homed_index(static_cast<uint64_t>(-2 - pool_page) + k);
    if (any) {
      AM_MEMORY_ALONE(g, m.lock);
      for (uint64_t k = 0; k < pages; ++k) {
        const int64_t code = pool_page - static_cast<int64_t>(k);
        if (m.homed_index(static_cast<uint64_t>(-2 - code))) entries[k] = m.pool_entry(code);
      }
    }
  }
  std::lock_guard p(m.pending_lock);
  const uint64_t first = address / kPage;
  g_alone_epoch.fetch_add(1, std::memory_order_acq_rel);  // (host_buffer_at's thread caches: pool views change)
  g_pool_view_changes.fetch_add(1, std::memory_order_relaxed);
  m.pool_views.erase(m.pool_views.lower_bound(first), m.pool_views.lower_bound(first + pages));
  if (pool_page >= 0) m.pool_views[first] = {pages, static_cast<uint64_t>(pool_page)};  // (the committed pool's: host addresses)
  m.add_pending(first, std::move(entries));
}

// Card pages (TitleMemory::CardHomes; docs/notes/memory-plan.md, "The three steps", 2a).
// Bytes of a lazy-pool page storage writes, into its card page (made, the rest of it zeros, if
// the page has none). The copy runs outside the lock: two requests into one new page each copy
// their own part, the page made and zeroed once, under the lock, before either copies.
bool card_home_write(int64_t code, uint64_t offset, const uint8_t* data, uint64_t size) {
  if (code > -2 || offset > kPage || size > kPage - offset) return false;
  GpuMemory& m = memory();
  const uint64_t index = static_cast<uint64_t>(-2 - code);
  const uint64_t chunk = index / GpuMemory::kLazyChunkPages, page = index % GpuMemory::kLazyChunkPages;
  uint8_t* p = nullptr;
  {
    // A page that has its card page already (most writes: run 1216-1338 held the lock alone 217k
    // times here, the host lookups waiting behind each) is only read: the lock shared.
    std::shared_lock g(m.lock);
    GpuMemory* r = m.started && m.usable && !m.lost ? &m : nullptr;  // (not ready(): it may start or rebuild, a change)
    if (r && r->homes_on) {
      const auto it = r->lazy_chunks.find(chunk);
      if (it != r->lazy_chunks.end() && it->second.window != UINT32_MAX && it->second.vram && page < it->second.pages && it->second.home[page] &&
          it->second.tile[page] >= 0) {
        p = r->home_cpu(it->second.tile[page]);
        if (p) r->home_writes.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  if (p) {
    std::memcpy(p + offset, data, size);
    return true;
  }
  {
    AM_MEMORY_ALONE(g, m.lock);
    GpuMemory* r = ready();
    if (!r || !r->homes_on || r->lazy_window(chunk) == UINT32_MAX) return false;
    GpuMemory::LazyChunk& c = r->lazy_chunks[chunk];
    if (!c.vram || page >= c.pages) return false;
    int32_t t = c.tile[page];
    if (c.home[page]) {
      p = t >= 0 ? r->home_cpu(t) : nullptr;
    } else {
      // A card page it kept as its copy (it lived on the card before) is used again; else a new
      // one, and a copy in video or system memory it had goes back (the chunk maps the card page
      // over it at the next flush, ahead of any later mapping of the old tile).
      const bool keep = t >= 0 && r->home_cpu(t);
      if (!keep) {
        const int32_t fresh = r->take_home_tile();
        if (fresh < 0) return false;
        if (t >= 0) {
          --r->tiles_used[r->tile_heaps[t / GpuMemory::kTilesPerHeap].kind];
          r->free_tiles.push_back(t);
        }
        t = fresh;
        c.tile[page] = t;
        ++r->tiles_used[2];
      }
      p = r->home_cpu(t);
      c.home[page] = 1;
      r->set_home_bit(index, true);
      ++r->homes_now;
      r->home_maps.push_back((c.window << 16) | static_cast<uint32_t>(page));  // (a kept one again: its textures told after the flush)
      if (c.dirty[page]) {
        c.dirty[page] = 0;
        if (--c.dirty_count == 0) std::erase(r->dirty_chunks, chunk);
      }
      // The page before this write: zeros, its RAM page never committed (TitleMemory homes only such
      // a page here). A kept card page too: it holds the bytes of the page's slot before, another
      // page's once a fill gave it back (the title's reads of the rest found them: run 1218-1621,
      // crash at game+0x4da63f8).
      if (p) {
        std::memset(p, 0, offset);
        std::memset(p + offset + size, 0, kPage - offset - size);
      }
    }
    if (p) ++r->home_writes;
  }
  if (!p) return false;
  std::memcpy(p + offset, data, size);
  return true;
}

// `size` bytes (a multiple of 64) of write-combined memory (a GPU upload heap: card pages) at
// `from` (64-byte aligned) to cached memory: streaming loads (SSE4.1 MOVNTDQA), which read a
// write-combined line whole. An ordinary copy reads it uncached a few bytes at a time: the fault
// handler's fills of card pages took 17% of the CPU in the stress flight (run 1218-0359: 26,546
// pages the title's code brought back, ~3.5 ms each).
static void read_write_combined(uint8_t* to, const uint8_t* from, size_t size) {
  _mm_mfence();  // (the CPU's earlier writes there are seen by these loads)
  auto* src = reinterpret_cast<__m128i*>(const_cast<uint8_t*>(from));
  auto* dst = reinterpret_cast<__m128i*>(to);
  for (size_t k = 0; k < size / 16; k += 4) {
    const __m128i a = _mm_stream_load_si128(src + k), b = _mm_stream_load_si128(src + k + 1);
    const __m128i c = _mm_stream_load_si128(src + k + 2), d = _mm_stream_load_si128(src + k + 3);
    _mm_storeu_si128(dst + k, a);
    _mm_storeu_si128(dst + k + 1, b);
    _mm_storeu_si128(dst + k + 2, c);
    _mm_storeu_si128(dst + k + 3, d);
  }
}

// Card pages read by the GPU: a copy queue's copy of the page into a readback buffer (cached
// system memory), then an ordinary copy. The CPU reads the card's memory uncached however it
// reads it: streaming loads took as long as a plain copy (run 1218-0412: ~7 ms a page, 20% of the
// CPU in the stress flight); the copy queue's DMA moves the page in a fraction of that.
struct CardReader {
  struct Slot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> readback;
    uint8_t* mapped = nullptr;
    uint32_t generation = 0;
  };
  std::mutex lock;
  uint32_t generation = UINT32_MAX;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> fence;
  uint64_t next = 1;
  std::vector<std::unique_ptr<Slot>> free;

  // A slot, its list recorded and submitted under `lock` (the fence's values in order); the
  // value it signals in `value`. Null when the copy queue or a slot cannot be made.
  std::unique_ptr<Slot> submit(present::HostGpu* gpu, ID3D12Resource* from, uint64_t offset, uint64_t* value) {
    std::lock_guard g(lock);
    if (generation != gpu->generation || !queue || !fence) {
      queue.Reset();
      fence.Reset();
      free.clear();  // (an older device's)
      generation = gpu->generation;
      D3D12_COMMAND_QUEUE_DESC qd{};
      qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
      if (FAILED(gpu->device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
          FAILED(gpu->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        queue.Reset();
        fence.Reset();
        return nullptr;
      }
      queue->SetName(L"card page reads");
      next = 1;
    }
    std::unique_ptr<Slot> s;
    if (!free.empty()) {
      s = std::move(free.back());
      free.pop_back();
      if (FAILED(s->allocator->Reset()) || FAILED(s->list->Reset(s->allocator.Get(), nullptr))) return nullptr;
    } else {
      s = std::make_unique<Slot>();
      s->generation = generation;
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_READBACK;
      const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kPage, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
      if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&s->allocator))) ||
          FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, s->allocator.Get(), nullptr, IID_PPV_ARGS(&s->list))) ||
          FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      IID_PPV_ARGS(&s->readback))) ||
          FAILED(s->readback->Map(0, nullptr, reinterpret_cast<void**>(&s->mapped)))) {
        return nullptr;
      }
      s->readback->SetName(L"card page read");
    }
    s->list->CopyBufferRegion(s->readback.Get(), 0, from, offset, kPage);
    if (FAILED(s->list->Close())) return nullptr;
    _mm_sfence();  // the CPU's writes to the card page (storage) out of its write-combining buffers first
    ID3D12CommandList* lists[] = {s->list.Get()};
    queue->ExecuteCommandLists(1, lists);
    *value = next++;
    queue->Signal(fence.Get(), *value);
    return s;
  }

  // The page at `offset` of `from` (a card heap's buffer) into `to`; false when the GPU could not
  // (no copy queue, or no answer in 2 s: a lost device), the caller then reading it itself.
  bool read(ID3D12Resource* from, uint64_t offset, uint8_t* to) {
    present::GpuUse use;
    present::HostGpu* gpu = present::host_gpu();
    if (!use.ok() || !gpu || !from) return false;
    uint64_t value = 0;
    std::unique_ptr<Slot> s = submit(gpu, from, offset, &value);
    if (!s) return false;
    ComPtr<ID3D12Fence> f;
    {
      std::lock_guard g(lock);
      f = fence;
    }
    thread_local HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (f->GetCompletedValue() < value) {
      if (FAILED(f->SetEventOnCompletion(value, event)) || WaitForSingleObject(event, 2000) != WAIT_OBJECT_0) {
        s.release();  // (the GPU may still write its buffer: kept, not reused)
        return false;
      }
    }
    std::memcpy(to, s->mapped, kPage);
    std::lock_guard g(lock);
    if (s->generation == generation) free.push_back(std::move(s));
    return true;
  }
};

CardReader& card_reader() {
  static CardReader* const r = new CardReader;
  return *r;
}

// A card page's bytes (the fault handler's fill): copied by the GPU (CardReader), else read by
// the CPU.
void card_home_read(int64_t code, uint8_t* to) {
  const uint8_t* p = nullptr;
  ComPtr<ID3D12Resource> buffer;
  uint64_t offset = 0;
  if (code <= -2) {
    GpuMemory& m = memory();
    const uint64_t index = static_cast<uint64_t>(-2 - code);
    AM_MEMORY_ALONE(g, m.lock);
    const auto it = m.lazy_chunks.find(index / GpuMemory::kLazyChunkPages);
    const uint64_t page = index % GpuMemory::kLazyChunkPages;
    if (it != m.lazy_chunks.end() && page < it->second.home.size() && it->second.home[page] && it->second.tile[page] >= 0) {
      const int32_t t = it->second.tile[page];
      p = m.home_cpu(t);
      if (p) {
        buffer = m.tile_heaps[t / GpuMemory::kTilesPerHeap].cpu_buffer;
        offset = uint64_t(t % GpuMemory::kTilesPerHeap) * kPage;
      }
    }
  }
  if (!p) {
    std::memset(to, 0, kPage);
    return;
  }
  const uint64_t c0 = cpu_timing_start();
  if (!card_reader().read(buffer.Get(), offset, to)) read_write_combined(to, p, kPage);
  cpu_timing_stop(kCpuCardRead, c0);
}

// A page moved onto the card or off it: its CPU views' entries follow (named, the textures
// there read the card; off, the page's tile is its lazy copy, unmapped once nothing names it).
// Under the title memory's lock.
void card_home_moved(int64_t code, bool homed, const std::vector<std::pair<uint64_t, uint64_t>>& views) {
  if (code > -2) return;
  GpuMemory& m = memory();
  const uint64_t index = static_cast<uint64_t>(-2 - code);
  uint32_t entry = 0;
  {
    AM_MEMORY_ALONE(g, m.lock);
    if (!m.pool_window || m.pool_window == UINT32_MAX) return;
    const auto it = m.lazy_chunks.find(index / GpuMemory::kLazyChunkPages);
    if (it == m.lazy_chunks.end() || it->second.window == UINT32_MAX) return;
    GpuMemory::LazyChunk& c = it->second;
    const uint64_t page = index % GpuMemory::kLazyChunkPages;
    if (page >= c.pages) return;
    entry = (it->second.window << 16) | static_cast<uint32_t>(page);
    if (!homed && c.home[page]) {
      c.home[page] = 0;
      m.set_home_bit(index, false);
      --m.homes_now;
      // Its RAM page holds its bytes now (a fault filled it): uploaded from there at the next
      // flush, which also watches its views, so the CPU writes after the fault reach the copy.
      m.mark_lazy(c, it->first, page);
      std::lock_guard p(m.pending_lock);
      m.tile_changes.push_back(entry);  // unmapped at a flush if no entry names it
    }
  }
  std::lock_guard p(m.pending_lock);
  for (const auto& [first, end] : views) {
    if ((first >> kAddressBits) || end <= first) continue;
    m.add_pending(first / kPage, std::vector<uint32_t>((end - first) / kPage, homed ? entry : 0u));
    if (homed) {
      for (uint64_t page = first / kPage; page < end / kPage; ++page) m.home_named.push_back(page);
    }
  }
}

// One home (memory-plan.md 11, the move; TitleMemory::CardHomes::move): a lazy page in RAM goes to
// the card as `to`, a slot never committed. `to` gets a card page holding `bytes` (as
// card_home_write makes one), mapped in its chunk at the next flush; every page-table entry naming
// `from` (the title's GPU page mappings, pool_page_names) names `to` from then on; `from`'s upload
// marks end and its page leaves our mirror view's working set (title memory resets it next). Under
// the title memory's lock (alone).
int card_home_move(int64_t from, int64_t to, const uint8_t* bytes, bool whole) {
  if (from > -2 || to > -2) return 0;
  GpuMemory& m = memory();
  const uint64_t fi = static_cast<uint64_t>(-2 - from), ti = static_cast<uint64_t>(-2 - to);
  const uint64_t fc = fi / GpuMemory::kLazyChunkPages, fp = fi % GpuMemory::kLazyChunkPages;
  const uint64_t tc = ti / GpuMemory::kLazyChunkPages, tp = ti % GpuMemory::kLazyChunkPages;
  // Not waited for under the title memory's lock (CardHomes::move): -1, and the caller waits with
  // no lock held (card_home_wait).
  std::unique_lock g(m.lock, std::try_to_lock);
  if (!g.owns_lock()) return -1;
  GpuMemory* r = ready();
  if (!r || !r->homes_on) return 0;
  const auto from_chunk = [&]() -> GpuMemory::LazyChunk* {
    const auto it = r->lazy_chunks.find(fc);
    return it != r->lazy_chunks.end() && it->second.window != UINT32_MAX && fp < it->second.pages ? &it->second : nullptr;
  };
  if (GpuMemory::LazyChunk* c = from_chunk()) {
    // Its copy holds bytes the GPU wrote that RAM has not: kept where the write leaves them.
    if (!whole && c->gpu_wrote[fp]) return ++r->moves_refused[0], 0;
  }
  // Copies being recorded read its mirror page without the lock; planned ones will.
  if (r->lazy_reading.count(fi)) return ++r->moves_refused[1], 0;
  const auto planned = [fi](const std::vector<GpuMemory::LazyCopy>& plan) {
    return std::any_of(plan.begin(), plan.end(), [fi](const GpuMemory::LazyCopy& c) { return c.index == fi; });
  };
  if (planned(r->upload_plan) || planned(r->rebuild_plan)) return ++r->moves_refused[2], 0;
  // `to`'s card page (as card_home_write makes one: a card page it kept as its copy, else a new
  // one, any other copy it had given back).
  if (r->lazy_window(tc) == UINT32_MAX) return ++r->moves_refused[3], 0;
  GpuMemory::LazyChunk& ct = r->lazy_chunks[tc];
  if (!ct.vram || tp >= ct.pages) return ++r->moves_refused[3], 0;
  int32_t t = ct.tile[tp];
  if (!ct.home[tp]) {
    if (!(t >= 0 && r->home_cpu(t))) {
      const int32_t fresh = r->take_home_tile();
      if (fresh < 0) return ++r->moves_refused[3], 0;
      if (t >= 0) {
        --r->tiles_used[r->tile_heaps[t / GpuMemory::kTilesPerHeap].kind];
        r->free_tiles.push_back(t);
      }
      t = fresh;
      ct.tile[tp] = t;
      ++r->tiles_used[2];
    }
    ct.home[tp] = 1;
    r->set_home_bit(ti, true);
    ++r->homes_now;
    r->home_maps.push_back((ct.window << 16) | static_cast<uint32_t>(tp));
    if (ct.dirty[tp]) {
      ct.dirty[tp] = 0;
      if (--ct.dirty_count == 0) std::erase(r->dirty_chunks, tc);
    }
  }
  std::memcpy(r->home_cpu(t), bytes, kPage);
  ++r->home_writes;
  ++r->moves;
  // The entries naming `from` name `to`; `from`'s marks end (title memory resets its page).
  if (GpuMemory::LazyChunk* c = from_chunk()) {
    const uint32_t from_entry = (c->window << 16) | static_cast<uint32_t>(fp), to_entry = (ct.window << 16) | static_cast<uint32_t>(tp);
    {
      std::lock_guard p(r->pending_lock);
      if (const auto names = r->pool_page_names.find(from_entry); names != r->pool_page_names.end()) {
        const std::vector<uint64_t> pages = names->second;  // (add_pending changes the list)
        for (const uint64_t page : pages) r->add_pending(page, std::vector<uint32_t>(1, to_entry));
      }
    }
    if (c->dirty[fp]) {
      c->dirty[fp] = 0;
      if (--c->dirty_count == 0) std::erase(r->dirty_chunks, fc);
    }
    c->gpu_wrote[fp] = 0;
    if (c->mirror) VirtualUnlock(const_cast<uint8_t*>(c->mirror) + fp * kPage, kPage);
  }
  return 1;
}

void card_home_wait() { AM_MEMORY_ALONE(g, memory().lock); }

// The move's reverse (TitleMemory::CardHomes::give_back, a fault on a card page): `from`'s card
// page into `to_bytes` (the RAM page of `to`, a free page's committed slot), `from` off the card as
// card_home_moved takes a page off (its tile unmapped at a flush once nothing names it), every
// page-table entry naming `from` names `to`, the CPU views (`views`, which named the card page) name
// nothing, and `to`'s copy is uploaded from RAM at the next flush. Under the title memory's lock
// (alone): the GPU side's lock is not waited for (-1).
int card_home_give_back(int64_t from, int64_t to, uint8_t* to_bytes, const std::vector<std::pair<uint64_t, uint64_t>>& views) {
  if (from > -2 || to > -2) return 0;
  GpuMemory& m = memory();
  const uint64_t fi = static_cast<uint64_t>(-2 - from), ti = static_cast<uint64_t>(-2 - to);
  const uint64_t fc = fi / GpuMemory::kLazyChunkPages, fp = fi % GpuMemory::kLazyChunkPages;
  const uint64_t tc = ti / GpuMemory::kLazyChunkPages, tp = ti % GpuMemory::kLazyChunkPages;
  std::unique_lock g(m.lock, std::try_to_lock);
  if (!g.owns_lock()) return -1;
  GpuMemory* r = ready();
  if (!r || !r->homes_on) return 0;
  // Copies being recorded read `to`'s mirror page without the lock; planned ones will.
  if (r->lazy_reading.count(ti)) return 0;
  const auto planned = [ti](const std::vector<GpuMemory::LazyCopy>& plan) {
    return std::any_of(plan.begin(), plan.end(), [ti](const GpuMemory::LazyCopy& c) { return c.index == ti; });
  };
  if (planned(r->upload_plan) || planned(r->rebuild_plan)) return 0;
  if (r->lazy_window(tc) == UINT32_MAX) return 0;
  const auto fit = r->lazy_chunks.find(fc);
  if (fit == r->lazy_chunks.end() || fit->second.window == UINT32_MAX || fp >= fit->second.pages || !fit->second.home[fp]) return 0;
  GpuMemory::LazyChunk& c = fit->second;
  GpuMemory::LazyChunk& ct = r->lazy_chunks[tc];
  if (tp >= ct.pages || ct.home[tp]) return 0;
  // (No `to_bytes`: title memory read them before and wrote `to` itself.)
  if (to_bytes) {
    const int32_t t = c.tile[fp];
    if (const uint8_t* p = t >= 0 ? r->home_cpu(t) : nullptr) {
      std::memcpy(to_bytes, p, kPage);
    } else {
      std::memset(to_bytes, 0, kPage);
    }
  }
  c.home[fp] = 0;
  r->set_home_bit(fi, false);
  --r->homes_now;
  ct.gpu_wrote[tp] = 0;
  r->mark_lazy(ct, tc, tp);
  const uint32_t from_entry = (c.window << 16) | static_cast<uint32_t>(fp), to_entry = (ct.window << 16) | static_cast<uint32_t>(tp);
  std::lock_guard p(r->pending_lock);
  r->tile_changes.push_back(from_entry);
  // The CPU views named the card page; in RAM they name nothing (as card_home_moved leaves them).
  for (const auto& [first, end] : views) {
    if ((first >> kAddressBits) || end <= first) continue;
    r->add_pending(first / kPage, std::vector<uint32_t>((end - first) / kPage, 0u));
  }
  if (const auto names = r->pool_page_names.find(from_entry); names != r->pool_page_names.end()) {
    const std::vector<uint64_t> pages = names->second;  // (add_pending changes the list)
    for (const uint64_t page : pages) r->add_pending(page, std::vector<uint32_t>(1, to_entry));
  }
  ++r->home_given_back;
  return 1;
}

const mem::TitleMemory::CardHomes kCardHomes{&card_home_write, &card_home_read, &card_home_moved, &card_home_move, &card_home_wait,
                                             &card_home_give_back};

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
    AM_MEMORY_ALONE(g, m.lock);
    if (!m.pool_window) {
      m.pool_window = UINT32_MAX;
      logf("gpu memory: no window over the physical page pool (AMERICAS_NO_GPU_POOL_WINDOW)");
    }
    return;
  }
  mem::TitleMemory& tm = mem::title_memory();
  bool homes = false;
  HANDLE section = tm.gpu_pool_section();
  const uint64_t pages = tm.gpu_pool_pages();
  uint64_t lazy_pages = 0;
  HANDLE lazy = tm.lazy_pool_section(&lazy_pages);
  if (!section) return;
  {
    AM_MEMORY_ALONE(g, m.lock);
    GpuMemory* r = ready();
    if (!r || r->pool_window) return;
    r->lazy_section = lazy;
    r->lazy_pages = lazy_pages;
    r->open_pool(section, pages);
    if (!r->pool_window || r->pool_window == UINT32_MAX) return;
    homes = r->start_homes();
  }
  tm.set_view_listener(&on_view);  // tells the views there are now, then every change
  tm.set_pages_written(&storage_pages_written);
  if (homes) tm.set_card_homes(&kCardHomes);
}

}  // namespace

bool open_gpu_window(uint64_t address) {
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  return m && m->open(address) != 0;
}

ID3D12DescriptorHeap* translated_shader_heap() {
  // Made once per device (a reattach makes it again): kept with its generation.
  static std::atomic<ID3D12DescriptorHeap*> made{nullptr};
  static std::atomic<uint32_t> made_for{UINT32_MAX};
  const uint32_t generation = present::gpu_generation();
  if (made_for.load(std::memory_order_acquire) == generation) {
    if (ID3D12DescriptorHeap* h = made.load(std::memory_order_acquire)) return h;
  }
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  ID3D12DescriptorHeap* h = m ? m->heap.Get() : nullptr;
  if (h) {
    made.store(h, std::memory_order_release);
    made_for.store(generation, std::memory_order_release);
  }
  return h;
}

// `get(m)` under a shared hold of the GPU memory's lock when it is ready as it is (most calls),
// else under the exclusive hold ready() needs to start or rebuild it. For the accessors the title's
// recording threads call once a command or more (the argument copy's root signature: run 288,
// 77,514 ExecuteIndirects each took the exclusive lock for it).
template <typename Get>
auto read_ready(Get get) -> decltype(get(memory())) {
  GpuMemory& mem = memory();
  // Without the lock once made: these are taken at every indirect call and lifted bind, and the
  // lock shared waited behind each exclusive hold (run 1216-0336's CPU sample: 695 samples of the
  // recording threads waiting in translated_split_root_signature).
  if (mem.ready_now.load(std::memory_order_acquire)) return get(mem);
  AM_MEMORY_ALONE(g, mem.lock);
  GpuMemory* m = ready();
  return m ? get(*m) : decltype(get(mem)){};
}

ID3D12Resource* feedback_buffer() {
  return read_ready([](GpuMemory& m) -> ID3D12Resource* { return m.feedback.Get(); });
}

ID3D12RootSignature* translated_root_signature() {
  return read_ready([](GpuMemory& m) -> ID3D12RootSignature* { return m.root.Get(); });
}

ID3D12RootSignature* translated_graphics_root_signature() {
  return read_ready([](GpuMemory& m) -> ID3D12RootSignature* { return m.graphics_root.Get(); });
}

ID3D12RootSignature* translated_split_root_signature() {
  return read_ready([](GpuMemory& m) -> ID3D12RootSignature* { return m.split_root.Get(); });
}

ID3D12RootSignature* translated_mesh_root_signature() {
  return read_ready([](GpuMemory& m) -> ID3D12RootSignature* { return m.mesh_root.Get(); });
}

D3D12_GPU_VIRTUAL_ADDRESS host_gpu_address(uint64_t address, uint64_t size) {
  ID3D12Resource* resource = nullptr;
  uint64_t offset = 0;
  return host_buffer_at(address, size, &resource, &offset) ? resource->GetGPUVirtualAddress() + offset : 0;
}

void host_lookups_new_submission() { g_lookup_submission.fetch_add(1, std::memory_order_acq_rel); }

namespace {
// buffer_at with the memory's lock held alone (`held`), a window it would open made with the lock let
// go (OpenPlan), then published and asked again under it. `held` is held again on return.
bool buffer_at_planned(GpuMemory& mem, AloneHold& held, uint64_t address, uint64_t size, bool reach, ID3D12Resource** resource, uint64_t* offset) {
  GpuMemory* m = ready();
  if (!m) return false;
  OpenPlan plan;
  t_open_plan = &plan;
  bool found = m->buffer_at(address, size, reach, resource, offset);
  t_open_plan = nullptr;
  if (found || !plan.wanted) return found;
  held.unlock();
  {
    std::lock_guard o(mem.open_lock);
    {
      std::shared_lock g(mem.lock);
      if (mem.title_window_over(plan.address, plan.len, plan.reach)) plan.wanted = false;  // made by another meanwhile
    }
    if (plan.wanted) GpuMemory::make_window(plan);
    held.lock();
    if (plan.wanted) mem.publish_window(plan);
  }
  // Asked again (with no plan: anything else it needs is done under the lock, as before).
  if (!(m = ready())) return false;
  *resource = nullptr;
  *offset = 0;
  found = m->buffer_at(address, size, reach, resource, offset);
  if (found && t_found_by == kFoundTitleWindow) t_found_by = kFoundOpened;
  return found;
}
}  // namespace

// The last title window a lookup of this thread found (host_buffer_at): its range, the base of
// the next title window above it, its buffer, and the exclusive holds' count it was found under.
// The scans look up runs of V#s in the same few windows (the title's constant rings): 137 million
// lookups in run 1218-0103, 85.6 s, 28.8 s of it waiting for the lock shared each took.
// Or the last run of the pool's views one found: [base, end) shows the pool's window from `at` on
// (next: UINT64_MAX; title windows open private memory, pool views are mapped physical pages, so
// no title window comes before it inside the run). Both change only with the count moved on.
struct LookupCache {
  uint64_t epoch = UINT64_MAX, base = 0, end = 0, next = 0, at = 0;
  ID3D12Resource* buffer = nullptr;
};
thread_local LookupCache t_lookup_cache;
std::atomic<uint64_t> g_lookups_cached{0};

bool host_buffer_at(uint64_t address, uint64_t size, ID3D12Resource** resource, uint64_t* offset) {
  *resource = nullptr;
  *offset = 0;
  if (!size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return false;
  open_pool_if_ready();
  {
    // The same answer title_window_over gives, while no exclusive hold has changed the windows.
    const LookupCache& c = t_lookup_cache;
    if (c.buffer && address >= c.base && address < c.next && address + size <= c.end &&
        g_alone_epoch.load(std::memory_order_acquire) == c.epoch) {
      *resource = c.buffer;
      *offset = c.at + (address - c.base);
      thread_local uint32_t hits = 0;  // (counted in fours of thousands: one shared line for every thread)
      if (++hits == 4096) g_lookups_cached.fetch_add(hits, std::memory_order_relaxed), hits = 0;
      return true;
    }
  }
  const uint64_t t0 = cpu_timing_start();
  GpuMemory& mem = memory();
  uint64_t t1 = 0;
  bool found = false, shared = false;
  {
    std::shared_lock g(mem.lock);
    t1 = t0 ? lookup_ticks() : 0;
    const uint64_t epoch = g_alone_epoch.load(std::memory_order_acquire);  // (no exclusive hold while this one is held)
    uint32_t window = 0;
    const GpuMemory::Shared answer = mem.buffer_at_shared(address, size, false, resource, offset, &window);
    shared = answer != GpuMemory::kAsk;
    found = answer == GpuMemory::kShown;
    if (found && t_found_by == kFoundTitleWindow && window) {
      LookupCache& c = t_lookup_cache;
      mem.title_window_bounds(window, &c.base, &c.end, &c.next);
      c.at = 0;
      c.buffer = *resource;
      c.epoch = epoch;
    } else if (found && t_found_by == kFoundPool) {
      LookupCache& c = t_lookup_cache;
      c.base = t_pool_run.first * kPage;
      c.end = (t_pool_run.first + t_pool_run.count) * kPage;
      c.next = UINT64_MAX;
      c.at = t_pool_run.pool * kPage;
      c.buffer = *resource;
      c.epoch = epoch;
    }
  }
  if (!shared) {
    *resource = nullptr;
    *offset = 0;
    const uint64_t w0 = t0 ? lookup_ticks() : 0;
    AM_MEMORY_ALONE(g, mem.lock);
    if (t0) t1 += lookup_ticks() - w0;  // (the exclusive wait is a wait too; the shared lookup's work counts as work)
    t_found_by = kFoundNone;
    t_refused_lately = false;
    t_open_fail = kOpenNoFail;
    found = buffer_at_planned(mem, g, address, size, false, resource, offset);
  }
  if (t0) {
    const FoundBy by = found ? t_found_by : kFoundNone;
    const uint64_t now = lookup_ticks();
    if (!found) {
      auto [count, ticks] = shared ? std::tie(g_none_shared, g_none_shared_ticks)
                             : t_refused_lately ? std::tie(g_none_refused, g_none_refused_ticks)
                                                : std::tie(g_none_other, g_none_other_ticks);
      count.fetch_add(1, std::memory_order_relaxed);
      ticks.fetch_add(now - t1, std::memory_order_relaxed);
      if (!shared && !t_refused_lately) {
        g_open_fail_count[t_open_fail].fetch_add(1, std::memory_order_relaxed);
        g_open_fail_ticks[t_open_fail].fetch_add(now - t1, std::memory_order_relaxed);
      }
    }
    g_lookup_wait.fetch_add(t1 - t0, std::memory_order_relaxed);
    g_lookup_ticks[by].fetch_add(now - t1, std::memory_order_relaxed);
    g_lookup_count[by].fetch_add(1, std::memory_order_relaxed);
    if (!shared) g_lookup_exclusive.fetch_add(1, std::memory_order_relaxed);
  }
  return found;
}

std::string host_lookup_report() {
  uint64_t calls = 0;
  for (const auto& c : g_lookup_count) calls += c.load(std::memory_order_relaxed);
  const uint64_t cached = g_lookups_cached.load(std::memory_order_relaxed);
  if (!calls && !cached) return {};
  static const double ticks_per_ms = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(f.QuadPart) / 1000.0;
  }();
  char part[320];
  std::snprintf(part, sizeof part, "host buffer lookups %llu answered by the thread's last window or pool run (pool views changed %llu times), %llu more (%llu exclusive): the memory's lock waited for %.1f ms; by where found:",
                static_cast<unsigned long long>(cached), static_cast<unsigned long long>(g_pool_view_changes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(calls), static_cast<unsigned long long>(g_lookup_exclusive.load(std::memory_order_relaxed)),
                static_cast<double>(g_lookup_wait.load(std::memory_order_relaxed)) / ticks_per_ms);
  std::string text = part;
  for (int k = 0; k < kFoundKinds; ++k) {
    const uint64_t c = g_lookup_count[k].load(std::memory_order_relaxed);
    if (!c) continue;
    std::snprintf(part, sizeof part, " %s %llu in %.1f ms;", kFoundNames[k], static_cast<unsigned long long>(c),
                  static_cast<double>(g_lookup_ticks[k].load(std::memory_order_relaxed)) / ticks_per_ms);
    text += part;
  }
  text.pop_back();
  std::snprintf(part, sizeof part, "; with no page-table entry: in a physical-page reservation %llu, asked Windows %llu, answered as Windows did in this submission %llu",
                static_cast<unsigned long long>(g_lookups_reserved.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_lookups_queried.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_lookups_remembered.load(std::memory_order_relaxed)));
  text += part;
  const auto ms = [&](const std::atomic<uint64_t>& t) { return static_cast<double>(t.load(std::memory_order_relaxed)) / ticks_per_ms; };
  std::snprintf(part, sizeof part, "; found none: shared %llu in %.1f ms, exclusive refused lately %llu in %.1f ms, exclusive other %llu in %.1f ms; pending_lock waited %.1f ms",
                static_cast<unsigned long long>(g_none_shared.load(std::memory_order_relaxed)), ms(g_none_shared_ticks),
                static_cast<unsigned long long>(g_none_refused.load(std::memory_order_relaxed)), ms(g_none_refused_ticks),
                static_cast<unsigned long long>(g_none_other.load(std::memory_order_relaxed)), ms(g_none_other_ticks), ms(g_pending_wait_ticks));
  text += part;
  std::snprintf(part, sizeof part, "; not private or past an allocation's end, answered shared %llu; allocations' spans asked %llu in %.1f ms; allocation spans known %llu in %.1f ms, walked %llu in %.1f ms (%llu regions)",
                static_cast<unsigned long long>(g_lookups_past_end.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_spans.load(std::memory_order_relaxed)), ms(g_span_ticks),
                static_cast<unsigned long long>(g_alloc_known.load(std::memory_order_relaxed)), ms(g_alloc_known_ticks),
                static_cast<unsigned long long>(g_alloc_walked.load(std::memory_order_relaxed)), ms(g_alloc_walk_ticks),
                static_cast<unsigned long long>(g_alloc_regions.load(std::memory_order_relaxed)));
  text += part;
  {
    std::vector<const HoldSite*> sites;
    for (const HoldSite* h = g_hold_sites.load(std::memory_order_acquire); h; h = h->next) {
      if (h->count.load(std::memory_order_relaxed)) sites.push_back(h);
    }
    std::sort(sites.begin(), sites.end(), [](const HoldSite* a, const HoldSite* b) {
      return a->held.load(std::memory_order_relaxed) > b->held.load(std::memory_order_relaxed);
    });
    text += "; the memory's lock held alone, by place:";
    for (size_t k = 0; k < sites.size() && k < 10; ++k) {
      const HoldSite* h = sites[k];
      std::snprintf(part, sizeof part, " %s:%d %llu held %.1f ms (the longest %.2f, waited %.1f),", h->function, h->line,
                    static_cast<unsigned long long>(h->count.load(std::memory_order_relaxed)), ms(h->held), ms(h->longest), ms(h->waited));
      text += part;
    }
    text.pop_back();
  }
  text += "; the exclusive others by why open gave none:";
  for (int k = 0; k < kOpenFails; ++k) {
    if (const uint64_t c = g_open_fail_count[k].load(std::memory_order_relaxed)) {
      std::snprintf(part, sizeof part, " %s %llu in %.1f ms,", kOpenFailNames[k], static_cast<unsigned long long>(c), ms(g_open_fail_ticks[k]));
      text += part;
    }
  }
  text.pop_back();
  return text;
}

bool host_aligned_buffer_at(uint64_t address, uint64_t size, uint32_t element, ID3D12Resource** resource, uint64_t* offset) {
  *resource = nullptr;
  *offset = 0;
  if (!size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return false;
  open_pool_if_ready();
  GpuMemory& mem = memory();
  {
    std::shared_lock g(mem.lock);
    const GpuMemory::Shared answer = mem.aligned_buffer_at_shared(address, size, element, resource, offset);
    if (answer != GpuMemory::kAsk) return answer == GpuMemory::kShown;
  }
  *resource = nullptr;
  *offset = 0;
  AM_MEMORY_ALONE(g, mem.lock);
  GpuMemory* m = ready();
  return m && m->aligned_buffer_at(address, size, element, resource, offset);
}

uint64_t host_aligned_buffers() {
  AM_MEMORY_ALONE(g, memory().lock);
  return memory().aligned_buffers;
}

bool host_root_buffer_at(uint64_t address, ID3D12Resource** resource, uint64_t* offset) {
  *resource = nullptr;
  *offset = 0;
  if (address >> kAddressBits) return false;
  open_pool_if_ready();
  GpuMemory& mem = memory();
  {
    std::shared_lock g(mem.lock);
    uint32_t window = 0;
    const GpuMemory::Shared answer = mem.buffer_at_shared(address, 1, true, resource, offset, &window);
    if (answer != GpuMemory::kAsk) return answer == GpuMemory::kShown;
  }
  *resource = nullptr;
  *offset = 0;
  AM_MEMORY_ALONE(g, mem.lock);
  return buffer_at_planned(mem, g, address, 1, true, resource, offset);
}

std::string host_memory_fault_owner(uint64_t va) {
  GpuMemory& m = memory();  // not ready(): the device is lost when this is asked
  std::unique_lock g(m.lock, std::try_to_lock);
  if (!g.owns_lock()) return "(the GPU memory's lock was held)";
  std::string out;
  const auto against = [&](const std::string& what, uint64_t start, uint64_t size) {
    if (va >= start && va - start < size) {
      out += "in " + what + " at +" + format_bytes(va - start) + "; ";
    } else if (va >= start + size && va - (start + size) < (uint64_t{64} << 20)) {
      out += format_bytes(va - (start + size)) + " past " + what + "; ";
    }
  };
  for (uint32_t n = 1; n < m.windows.size(); ++n) {
    const Window& w = m.windows[n];
    if (!w.buffer) continue;
    const uint64_t size = w.buffer->GetDesc().Width;
    against("window " + std::to_string(n) + (n == m.pool_window ? " (the physical page pool)" : " over 0x" + hex(w.base)), w.buffer->GetGPUVirtualAddress(), size);
  }
  for (const auto& [seg, r] : m.va_segments) {
    if (r) against("the mirror's segment " + std::to_string(seg) + " (title 0x" + hex(seg * GpuMemory::kVaStride) + ")", r->GetGPUVirtualAddress(), GpuMemory::kVaSegment);
  }
  if (m.heap) against("the translated heap", m.heap->GetGPUDescriptorHandleForHeapStart().ptr, uint64_t{kHeapSize} * m.step);
  if (m.table) against("the page table", m.table->GetGPUVirtualAddress(), m.table->GetDesc().Width);
  return out;
}

bool lazy_pages_under(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, std::vector<uint64_t>& out) {
  GpuMemory& m = memory();
  std::shared_lock p(m.pending_lock, std::try_to_lock);
  if (!p.owns_lock()) return false;
  for (const auto& [lo, hi] : ranges) {
    for (uint64_t page = (lo + kPage - 1) / kPage; (page + 1) * kPage <= hi && page < kTableEntries; ++page) {
      const uint32_t e = m.known_entry(page);
      if (!e) continue;
      if (const uint32_t c1 = m.lazy_chunk_of[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) {
        out.push_back(uint64_t{c1 - 1} * GpuMemory::kLazyChunkPages + (e & 0xFFFF));
      }
    }
  }
  return true;
}

bool host_page_entry_at(uint64_t address, ID3D12Resource** resource, uint64_t* offset, std::string* what) {
  *resource = nullptr;
  *offset = 0;
  what->clear();
  if (address >> kAddressBits) return *what = "outside the title's addresses", false;
  GpuMemory& m = memory();
  AM_MEMORY_ALONE(g, m.lock);
  if (!ready()) return *what = "no GPU memory", false;
  uint32_t e = 0;
  {
    std::lock_guard p(m.pending_lock);  // after m.lock, as everywhere
    e = m.known_entry(address / kPage);
  }
  if (!e) return *what = "no page-table entry", false;
  const uint32_t n = e >> 16, page = e & 0xFFFF;
  *what = "entry 0x" + hex(e) + ": ";
  if (n >= m.windows.size() || !m.windows[n].buffer) return *what += "window " + std::to_string(n) + " has no buffer", false;
  *resource = m.windows[n].buffer.Get();
  *offset = uint64_t{page} * kPage + address % kPage;
  if (n == m.pool_window) return *what += "the physical page pool's page " + std::to_string(page), true;
  const auto lazy = m.lazy_by_window.find(n);
  if (lazy == m.lazy_by_window.end()) return *what += "window " + std::to_string(n) + " over 0x" + hex(m.windows[n].base), true;
  const GpuMemory::LazyChunk& c = m.lazy_chunks.at(lazy->second);
  *what += "lazy chunk " + std::to_string(lazy->second) + " page " + std::to_string(page);
  if (page >= c.pages) return *what += " (past its " + std::to_string(c.pages) + " pages)", true;
  const int32_t tile = c.tile[page];
  if (tile < 0) {
    *what += ", no tile (reads zeros)";
  } else {
    static const char* const kKinds[] = {"video memory", "system memory", "a card page"};
    const uint32_t kind = m.tile_heaps[static_cast<uint32_t>(tile) / GpuMemory::kTilesPerHeap].kind;
    *what += ", tile " + std::to_string(tile) + " in " + kKinds[kind < 3 ? kind : 0];
  }
  if (c.dirty[page]) *what += c.dirty[page] == 2 ? ", dirty (fresh)" : ", dirty";
  if (c.home[page]) *what += ", homed on the card";
  if (c.gpu_wrote[page]) *what += ", written by the GPU since its upload";
  return true;
}

std::string host_unreachable_why(uint64_t address, uint64_t size) {
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  return m ? m->unreachable_why(address, size) : "no GPU memory";
}

UnreachableCause host_unreachable_cause(uint64_t address, uint64_t size) {
  if (!size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return kUnreachableOutside;
  GpuMemory& m = memory();
  // Shared, as buffer_at_shared reads the same: it changes nothing. Asked after every failed
  // lookup; held exclusive (run live-commit: 2.07 million views of pages mapped by nothing, on the
  // title's threads at its view calls), every other lookup waited behind it (36.8 s in all).
  std::shared_lock g(m.lock);          // (pool_window)
  std::shared_lock p(m.pending_lock);  // (the page table as the CPU knows it)
  const uint32_t first = m.known_entry(address / kPage), last = m.known_entry((address + size - 1) / kPage);
  if (!first || !last) return kUnreachableUnmapped;
  const auto kind = [&](uint32_t e) { return (e >> 16) == m.pool_window ? 1 : m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed) ? 2 : 3; };
  const int a = kind(first), b = kind(last);
  if (a != b) return kUnreachableOther;
  return a == 1 ? kUnreachablePool : a == 2 ? kUnreachableLazy : kUnreachableOther;
}

std::string host_root_reach(uint64_t address) {
  if (address >> kAddressBits) return "outside the title's addresses";
  GpuMemory& m = memory();  // not ready(): the device is lost when this is asked
  // Tried, not waited on: a loss may be reported by a thread holding them.
  std::unique_lock g(m.lock, std::try_to_lock);
  if (!g.owns_lock()) return "(the memory's lock was held)";
  std::unique_lock p(m.pending_lock, std::try_to_lock);
  if (!p.owns_lock()) return "(the page table's lock was held)";
  const uint64_t page = address / kPage, seg = GpuMemory::va_segment_of(page);
  const uint32_t first = m.known_entry(page);
  if (!first) return "its page is not mapped";
  const bool lazy = m.lazy_ids[(first >> 16) & 0xFFFF].load(std::memory_order_relaxed);
  const uint64_t end = m.mapped_run_end(page, GpuMemory::va_segment_end(seg));
  uint64_t shown = 0, committed = 0, untiled = 0, asked = 0, root = 0;
  for (uint64_t q = page; q <= end; ++q) {
    asked += m.va_wanted.count(q);
    root += m.va_root.count(GpuMemory::va_key(q, seg));
    const uint32_t e = m.known_entry(q);
    if (!m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) ++committed;
    else if (const auto t = m.va_tile.find(GpuMemory::va_key(q, seg)); t != m.va_tile.end() && t->second >= 0) ++shown;
    else ++untiled;
  }
  return std::string(lazy ? "lazy-pool page" : "committed-pool page") + "; mapped on for " + std::to_string(end - page + 1) + " pages (" +
         format_bytes((end - page + 1) * kPage) + ", to the segment's end " + std::to_string(GpuMemory::va_segment_end(seg) - page) +
         "): asked of the mirror " + std::to_string(asked) + " (of root runs " + std::to_string(root) + "), shown " + std::to_string(shown) +
         ", the committed pool's " + std::to_string(committed) + ", lazy without a tile " + std::to_string(untiled) +
         (m.va_tile.empty() ? " (the mirror's tiles already forgotten)" : "");
}

D3D12_GPU_VIRTUAL_ADDRESS host_root_address(uint64_t address) {
  ID3D12Resource* resource = nullptr;
  uint64_t offset = 0;
  return host_root_buffer_at(address, &resource, &offset) ? resource->GetGPUVirtualAddress() + offset : 0;
}

D3D12_CPU_DESCRIPTOR_HANDLE view_slot_twin(uint32_t index) {
  // Read only: shared (read_ready). Asked for every texture slot made, on the title's threads at
  // its view calls (run live-commit: 11.4 million), where an exclusive hold queued every buffer
  // lookup behind it.
  return read_ready([index](GpuMemory& m) -> D3D12_CPU_DESCRIPTOR_HANDLE {
    if (index >= kViewSlots) return m.lifted_handle(index);  // a lifted view's slot is its only one
    if (!m.twins || !index || index >= kHeapSize) return {};
    D3D12_CPU_DESCRIPTOR_HANDLE h = m.twins->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{index} * m.step;
    return h;
  });
}

void twin_srv(uint32_t index, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view) {
  if (index >= kViewSlots) return;  // a lifted view was made in its only slot
  const D3D12_CPU_DESCRIPTOR_HANDLE h = view_slot_twin(index);
  if (!h.ptr) return;
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) {
    m->device->CreateShaderResourceView(resource, view, h);
    present::check_removed(m->device, "CreateShaderResourceView", [&] { return present::describe_srv(resource, view); });
  }
}

void twin_uav(uint32_t index, ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* view) {
  if (index >= kViewSlots) return;  // a lifted view was made in its only slot
  const D3D12_CPU_DESCRIPTOR_HANDLE h = view_slot_twin(index);
  if (!h.ptr) return;
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) {
    m->device->CreateUnorderedAccessView(resource, nullptr, view, h);
    present::check_removed(m->device, "CreateUnorderedAccessView", [&] { return present::describe_uav(resource, nullptr, view); });
  }
}

uint32_t allocate_view_slot(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  return m ? m->allocate_lifted_view(handle) : 0;
}

uint32_t allocate_helper_view_slot(D3D12_CPU_DESCRIPTOR_HANDLE* handle) {
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  return m ? m->allocate_helper_view(handle) : 0;
}

void release_view_slot(uint32_t index) {
  if (!index) return;
  native_view_slot_released(index);  // host slots copied from its view: made null at their next use
  copy_back_view_released(index);
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) m->release_view(index);
}

void release_unused_view_slot(uint32_t index) {
  if (!index) return;
  copy_back_view_released(index);
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) m->release_view(index);
}

void release_unused_view_slots(const uint32_t* views, size_t count) {
  if (!count) return;
  for (size_t k = 0; k < count; ++k) {
    if (views[k]) copy_back_view_released(views[k]);
  }
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) {
    for (size_t k = 0; k < count; ++k) {
      if (views[k]) m->release_view(views[k]);
    }
  }
}

size_t allocate_helper_view_slots(size_t count, uint32_t* views, D3D12_CPU_DESCRIPTOR_HANDLE* handles) {
  if (!count) return 0;
  AM_MEMORY_ALONE(g, memory().lock);
  GpuMemory* m = ready();
  if (!m) return 0;
  size_t n = 0;
  for (; n < count; ++n) {
    if (!(views[n] = m->allocate_helper_view(&handles[n]))) break;
  }
  return n;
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
// else the source view), as runs. Whether any page now shows other bytes than before (the title
// maps the same pages again too: nothing of what is there changes then).
bool record_gpu_runs(GpuMemory& m, uint64_t address, const int64_t* pages, uint64_t count, uint64_t source, uint64_t source_step) {
  const uint64_t mirror = m.pool_mirror.load();
  std::vector<uint64_t> at(count), view(count);
  for (uint64_t k = 0; k < count; ++k) {
    view[k] = source ? source + k * source_step : 0;
    at[k] = mirror && pages[k] >= 0 ? mirror + static_cast<uint64_t>(pages[k]) * kPage : view[k];
  }
  std::lock_guard g(m.gpu_runs_lock);
  const uint64_t first = address / kPage;
  bool changed = false;
  {
    auto run = m.gpu_runs.upper_bound(first);
    if (run != m.gpu_runs.begin()) --run;
    for (uint64_t k = 0; k < count && !changed; ++k) {
      const uint64_t page = first + k;
      while (run != m.gpu_runs.end() && run->first + run->second.pages <= page) ++run;
      uint64_t before = 0;  // unmapped
      if (run != m.gpu_runs.end() && run->first <= page) {
        before = run->second.source ? run->second.source + (page - run->first) * run->second.step : 0;
      }
      changed = before != at[k];
    }
  }
  cut_gpu_runs(m.gpu_runs, first, count);
  for (uint64_t k = 0; k < count;) {
    uint64_t step = 0;
    if (k + 1 < count) step = !at[k] ? 0 : at[k + 1] == at[k] + kPage ? kPage : 0;
    uint64_t j = k + 1;
    while (j < count && at[j] == (at[k] ? at[k] + (j - k) * step : 0) && view[j] == (view[k] ? view[k] + (j - k) * step : 0)) ++j;
    m.gpu_runs[first + k] = {j - k, at[k], step, view[k]};
    k = j;
  }
  return changed;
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
  // The title's own GPU page table changed here (its tile mappings, queue.cpp): what it placed in
  // these pages before is gone for the GPU. Our copies of textures and the ray-tracing structures
  // there follow the game (judged at the frame's end: bindings_frame_ended; ray_tracing.cpp's
  // queue). Only a real change: the same pages mapped again leave them be.
  if (!(address >> kAddressBits) && address % kPage == 0 && record_gpu_runs(m, address, pages, count, source, source_step) && count) {
    rt_title_memory_gone(address, count * kPage);
    bindings_title_memory_gone(address, count * kPage);
  }
  if (!m.pool_window || m.pool_window == UINT32_MAX || (address >> kAddressBits) || address % kPage) return;
  std::vector<uint32_t> entries(count, 0u);
  {
    AM_MEMORY_ALONE(g, m.lock);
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
  // and nothing else said so (the write watches see only writes through the title's views, not
  // ours into the pages).
  // AMERICAS_STORAGE_PAGE_TEXTURES=0: not reported (as before 2026-12-03).
  static const bool report = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_STORAGE_PAGE_TEXTURES", text, sizeof text) && text[0] == '0');
  }();
  if (!report) return;
  GpuMemory& m = memory();
  std::vector<uint64_t> pages;
  {
    AM_MEMORY_ALONE(g, m.lock);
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

uint64_t lab_lazy_pool_all_written() {
  GpuMemory& m = memory();
  AM_MEMORY_ALONE(g, m.lock);
  uint64_t marked = 0;
  for (auto& [chunk, c] : m.lazy_chunks) {
    if (c.window == UINT32_MAX) continue;
    for (uint64_t page = 0; page < c.pages; ++page) {
      const uint64_t before = c.dirty_count;
      m.mark_lazy(c, chunk, page);
      marked += c.dirty_count != before;
    }
  }
  return marked;
}

void lazy_pool_gpu_wrote(uint64_t address, uint64_t size) {
  if (!size || (address >> kAddressBits)) return;
  {
    GpuMemory& m = memory();
    AM_MEMORY_ALONE(g, m.lock);
    if (m.lazy_chunks.empty()) return;
  }
  const uint64_t first = address / kPage, last = (address + size - 1) / kPage;
  if (last - first > 4096) return;
  std::vector<int64_t> codes(last - first + 1);
  mem::title_memory().gpu_pages_at(first * kPage, codes.size(), codes.data());
  GpuMemory& m = memory();
  AM_MEMORY_ALONE(g, m.lock);
  for (const int64_t code : codes) {
    if (code > -2) continue;
    const uint64_t index = static_cast<uint64_t>(-2 - code);
    const auto it = m.lazy_chunks.find(index / GpuMemory::kLazyChunkPages);
    if (it == m.lazy_chunks.end() || it->second.window == UINT32_MAX) continue;
    const uint64_t page = index % GpuMemory::kLazyChunkPages;
    if (page < it->second.gpu_wrote.size()) it->second.gpu_wrote[page] = 1;
  }
}

void lazy_pool_pages_written(const int64_t* codes, uint64_t count) {
  // Most writes name no lazy-pool page (codes -2 and below): no hold of the lock for them (run
  // 1216-1338: 547k holds alone here, each one making every host lookup wait).
  if (std::none_of(codes, codes + count, [](int64_t c) { return c <= -2; })) return;
  GpuMemory& m = memory();
  AM_MEMORY_ALONE(g, m.lock);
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
    std::shared_lock g(m.lock);  // a read: shared, as the lookups (held alone it made them all wait)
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
  std::shared_lock p(m.pending_lock);  // (reads only)
  for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last; ++page) {
    auto it = m.known.find(page >> 10);
    if (it == m.known.end() || !it->second || !it->second[page & 1023]) return false;
    const uint32_t e = it->second[page & 1023];
    if (!lazy_too && m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed) && !m.homed_entry(e)) return false;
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

uint64_t want_gpu_pages(uint64_t address, uint64_t size) {
  if (!size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return 0;
  GpuMemory& m = memory();
  // Under a shared hold when every lazy page there is wanted already (the steady state: the
  // title's argument copies read the same pages every frame); else as below, exclusive.
  {
    std::shared_lock g(m.lock);
    if (m.lazy_chunks.empty()) return 0;
    std::shared_lock p(m.pending_lock);
    uint64_t untiled = 0;
    bool asks = false;
    for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last && !asks; ++page) {
      const uint32_t e = m.known_entry(page);
      if (!e || !m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) continue;
      if (const auto w = m.lazy_by_window.find(e >> 16); w != m.lazy_by_window.end()) {
        const auto c = m.lazy_chunks.find(w->second);
        const uint32_t k = e & 0xFFFF;
        untiled += c != m.lazy_chunks.end() && k < c->second.pages && c->second.tile[k] < 0;
      }
      asks = GpuMemory::tiles_on_demand() && !m.lazy_wanted.count(e);
    }
    if (!asks) return untiled;
  }
  AM_MEMORY_ALONE(g, m.lock);
  if (m.lazy_chunks.empty()) return 0;
  std::lock_guard p(m.pending_lock);  // after m.lock, as everywhere
  uint64_t untiled = 0;
  for (uint64_t page = address / kPage, last = (address + size - 1) / kPage; page <= last; ++page) {
    const uint32_t e = m.known_entry(page);
    if (!e || !m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed)) continue;
    if (const auto w = m.lazy_by_window.find(e >> 16); w != m.lazy_by_window.end()) {
      const auto c = m.lazy_chunks.find(w->second);
      const uint32_t k = e & 0xFFFF;
      untiled += c != m.lazy_chunks.end() && k < c->second.pages && c->second.tile[k] < 0;
    }
    m.want_lazy(e);
  }
  return untiled;
}

void page_table_submitted(uint64_t fence_value, const void* list) {
  AM_MEMORY_ALONE(g, memory().lock);
  std::lock_guard p(memory().pending_lock);  // (flush changes `uploads` under it alone)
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
  const uint64_t found = cpu_timing_start();
  mem::title_memory().views_of_pages(indices, views);
  cpu_timing_stop(kCpuLazyViewsFound, found);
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
  uint64_t room = GpuMemory::kLazyCopyBatchPages * kPage;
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
  // In upload buffers of 64 MiB at most (the world's first frames take gigabytes at once).
  if (plan.size() > GpuMemory::kLazyCopyBatchPages) {
    for (size_t at = 0; at < plan.size(); at += GpuMemory::kLazyCopyBatchPages) {
      const size_t end = std::min(plan.size(), at + static_cast<size_t>(GpuMemory::kLazyCopyBatchPages));
      record_lazy_copies(list, std::vector<GpuMemory::LazyCopy>(plan.begin() + static_cast<std::ptrdiff_t>(at),
                                                                plan.begin() + static_cast<std::ptrdiff_t>(end)));
    }
    return;
  }
  const uint64_t bytes = plan.size() * kPage;
  g_lazy_copied_pages.fetch_add(plan.size(), std::memory_order_relaxed);
  uint64_t c0 = cpu_timing_start();
  ComPtr<ID3D12Resource> upload;
  {
    // A spare that fits, the smallest (one made for these copies before, the GPU done with it).
    GpuMemory& mem = memory();
    std::lock_guard spares(mem.pending_lock);
    auto best = mem.spare_lazy.end();
    for (auto it = mem.spare_lazy.begin(); it != mem.spare_lazy.end(); ++it) {
      const uint64_t width = it->resource->GetDesc().Width;
      if (width >= bytes && (best == mem.spare_lazy.end() || width < best->resource->GetDesc().Width)) best = it;
    }
    if (best != mem.spare_lazy.end()) {
      upload = std::move(best->resource);
      mem.spare_lazy.erase(best);
    }
  }
  if (!upload) {
    // Made at a power of two of pages (up to a chunk's), so later copies of other sizes fit it.
    const uint64_t made = std::bit_ceil(plan.size()) * kPage;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, made, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_NONE};
    // Every page is copied in before it is read: not zeroed (CREATE_NOT_ZEROED).
    if (FAILED(gpu->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&upload)))) {
      return;
    }
    upload->SetName(L"lazy pool pages");
    ledger_track(MemoryKind::Upload, upload.Get(), 0, 0, "lazy pool pages");
  }
  uint8_t* p = nullptr;
  if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
  ID3D12Resource* open = nullptr;  // the copy in COPY_DEST now
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  // The pages' bytes on every upload worker (a world start's first upkeep copied hundreds of MiB
  // here on one thread: 500 ms, run 1202-0315); pages the title has not touched are not committed
  // in the section and read as zeros.
  // Before the bytes are read: every view of these pages is watched (read-only until written), so
  // a write of the title's after this copy marks the page to be copied again (take_cpu_writes hands
  // the written ranges to lazy_pool_range_written). Without it only storage writes and our own
  // copies reached the copy: what the title's CPU wrote into the lazy pool itself (characters'
  // hair and clothes, rewritten each frame) stayed as first copied, and those meshes stretched
  // into spikes (the reference's lesson: VIctory-Belobug-AMD watch.rs, "parts of moving vehicles
  // left behind and stretched": guard every view of a page). AMERICAS_LAZY_WATCH=0 turns it off.
  cpu_timing_stop(kCpuLazyBuffer, c0);
  c0 = cpu_timing_start();
  watch_lazy_views(plan);
  cpu_timing_stop(kCpuLazyWatch, c0);
  c0 = cpu_timing_start();
  constexpr size_t kBatch = 16;
  run_on_upload_workers((plan.size() + kBatch - 1) / kBatch, [&](size_t b) {
    for (size_t k = b * kBatch; k < std::min(plan.size(), (b + 1) * kBatch); ++k) {
      if (!GpuMemory::copy_guarded(p + k * kPage, plan[k].from, kPage)) std::memset(p + k * kPage, 0, kPage);
    }
  });
  cpu_timing_stop(kCpuLazyBytes, c0);
  c0 = cpu_timing_start();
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
  // The same tiles are read through the mirror of the title's GPU addresses (va_segment), another
  // resource over them: an aliasing barrier (any resource to any) so what was copied is what it
  // reads.
  D3D12_RESOURCE_BARRIER alias{};
  alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  list->ResourceBarrier(1, &alias);
  upload->Unmap(0, nullptr);
  AM_MEMORY_ALONE(g, memory().lock);
  if (GpuMemory* m = ready()) {
    std::lock_guard p2(m->pending_lock);
    m->uploads.push_back({GpuMemory::kPending, list, std::move(upload), false, true});
  }
  cpu_timing_stop(kCpuLazyRecord, c0);
}

}  // namespace

void flush_page_table(ID3D12GraphicsCommandList* list) {
  open_pool_if_ready();
  std::vector<GpuMemory::LazyCopy> plan, again;
  std::vector<int32_t> unmapped;
  std::vector<uint64_t> live;
  std::vector<ComPtr<ID3D12Heap>> given_back;
  // In a traced frame (AMERICAS_TRACE_FRAMES): each step's time, as the "page table:" event (the
  // upkeep's page table spans 3-103 ms in runs clean-cpu-dred and measure-upkeep).
  const bool traced = frame_traced();
  const auto now_us = [traced] {
    return traced ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) : 0;
  };
  uint64_t s0 = now_us(), s_lock = 0, s_tiles = 0, s_take = 0, s_flush = 0;
  GpuMemory* flushing = nullptr;  // the entries' upload, after the memory's lock (GpuMemory::flush)
  ComPtr<ID3D12Device3> flush_device;
  ComPtr<ID3D12Resource> flush_table;
  std::vector<GpuMemory::TileCall> tile_calls;
  std::unique_lock<std::mutex> tile_queue(g_tile_queue, std::defer_lock);
  {
    uint64_t c0 = cpu_timing_start();
    AM_MEMORY_ALONE(g, memory().lock);
    cpu_timing_stop(kCpuTableLock, c0);
    s_lock = now_us();
    if (GpuMemory* m = ready()) {
      again.swap(m->rebuild_plan);
      c0 = cpu_timing_start();
      m->update_tiles();
      cpu_timing_stop(kCpuTableTiles, c0);
      s_tiles = now_us();
      c0 = cpu_timing_start();
      plan = m->take_lazy();
      cpu_timing_stop(kCpuTableTakeLazy, c0);
      s_take = now_us();
      m->mark_reading(plan, true);  // (and `again`: read until recorded below)
      m->mark_reading(again, true);
      flushing = m;
      flush_device = m->device;
      flush_table = m->table;
      unmapped.swap(m->home_unmapped);
      given_back.swap(m->tiles_given_back_now);
      tile_calls.swap(m->tile_calls);
      // Taken even with no calls of our own: work this submission records may use tiles another
      // flush planned (lazy copies into them), so it waits until that flush's calls are made.
      tile_queue.lock();
      if (present::HostGpu* gpu = present::host_gpu()) {
        std::erase_if(m->tiles_retiring, [gpu](const auto& r) { return gpu->done(r.first); });
      }
    }
  }
  if (tile_queue.owns_lock()) {
    const uint64_t c0 = cpu_timing_start();
    if (present::HostGpu* gpu = present::host_gpu()) {
      ID3D12CommandQueue* queue = gpu->queue.Get();
      // Each call's tiles as runs: tiles next to each other in the resource (the same row, slice
      // and subresource, x one on) form one region, and, mapped, those also next to each other in
      // the heap one range. The driver's cost follows the ranges: one a tile before (run 1218-0039:
      // 8.1 ms of tile calls a submission).
      std::vector<D3D12_TILED_RESOURCE_COORDINATE> starts;
      std::vector<D3D12_TILE_REGION_SIZE> sizes;
      std::vector<UINT> offsets, counts;
      // A resource's unmapping folded into its first mapping after it, the nulls first (a call's
      // regions apply in order, as the two calls did): one call fewer per resource that has both
      // (run 1218-1225: 68,494 of the run's 259,356 calls unmapped).
      for (size_t k = 0; k < tile_calls.size(); ++k) {
        GpuMemory::TileCall& u = tile_calls[k];
        if (u.heap || u.at.empty() || !u.resource) continue;
        for (size_t j = k + 1; j < tile_calls.size(); ++j) {
          GpuMemory::TileCall& g = tile_calls[j];
          if (g.resource != u.resource) continue;
          if (g.heap) {
            g.nulls = std::move(u.at);
            u.at.clear();
          }
          break;  // (the next call over it: folded into it, or kept apart when another unmapping)
        }
      }
      std::vector<D3D12_TILE_RANGE_FLAGS> flags;
      for (const GpuMemory::TileCall& t : tile_calls) {
        const UINT count = static_cast<UINT>(t.at.size());
        if (!count || !t.resource) continue;
        starts.clear();
        sizes.clear();
        offsets.clear();
        counts.clear();
        flags.clear();
        // The nulls' runs first: one range each, mapped to nothing.
        for (size_t k = 0; k < t.nulls.size(); ++k) {
          const D3D12_TILED_RESOURCE_COORDINATE& c = t.nulls[k];
          if (k) {
            const D3D12_TILED_RESOURCE_COORDINATE& p = t.nulls[k - 1];
            if (c.Subresource == p.Subresource && c.Z == p.Z && c.Y == p.Y && c.X == p.X + 1) {
              ++sizes.back().NumTiles;
              ++counts.back();
              continue;
            }
          }
          starts.push_back(c);
          D3D12_TILE_REGION_SIZE size{};
          size.NumTiles = 1;
          sizes.push_back(size);
          offsets.push_back(0);
          counts.push_back(1);
          flags.push_back(D3D12_TILE_RANGE_FLAG_NULL);
        }
        const size_t null_regions = starts.size();
        for (UINT k = 0; k < count; ++k) {
          const D3D12_TILED_RESOURCE_COORDINATE& c = t.at[k];
          if (k) {
            const D3D12_TILED_RESOURCE_COORDINATE& p = t.at[k - 1];
            const bool next = c.Subresource == p.Subresource && c.Z == p.Z && c.Y == p.Y && c.X == p.X + 1;
            if (next && starts.size() > null_regions && (!t.heap || t.offsets[k] == t.offsets[k - 1] + 1)) {
              ++sizes.back().NumTiles;
              if (t.heap) ++counts.back();
              continue;
            }
          }
          starts.push_back(c);
          D3D12_TILE_REGION_SIZE size{};
          size.NumTiles = 1;
          sizes.push_back(size);
          if (t.heap) {
            offsets.push_back(t.offsets[k]);
            counts.push_back(1);
            flags.push_back(D3D12_TILE_RANGE_FLAG_NONE);
          }
        }
        const UINT regions = static_cast<UINT>(starts.size());
        if (flushing) {
          const int kind = std::strstr(t.what, "address space") ? 0 : 1, mapped = t.heap ? 1 : 0;
          flushing->tile_call_count[kind][mapped].fetch_add(1, std::memory_order_relaxed);
          flushing->tile_call_regions[kind][mapped].fetch_add(regions - null_regions, std::memory_order_relaxed);
          flushing->tile_call_tiles[kind][mapped].fetch_add(count, std::memory_order_relaxed);
          if (null_regions) {  // (counted with the unmappings: their regions and tiles, in another's call)
            flushing->tile_call_regions[kind][0].fetch_add(null_regions, std::memory_order_relaxed);
            flushing->tile_call_tiles[kind][0].fetch_add(t.nulls.size(), std::memory_order_relaxed);
          }
        }
        if (!t.heap) {
          const D3D12_TILE_RANGE_FLAGS null_range = D3D12_TILE_RANGE_FLAG_NULL;
          queue->UpdateTileMappings(t.resource.Get(), regions, starts.data(), sizes.data(), nullptr, 1, &null_range, nullptr, &count,
                                    D3D12_TILE_MAPPING_FLAG_NONE);
          present::check_queue_removed(queue, t.what, [&] {
            return present::describe_tiles(t.resource.Get(), regions, starts.data(), sizes.data(), nullptr, 1, &null_range, nullptr, &count);
          });
          continue;
        }
        const D3D12_TILE_RANGE_FLAGS* range_flags = null_regions ? flags.data() : nullptr;
        queue->UpdateTileMappings(t.resource.Get(), regions, starts.data(), sizes.data(), t.heap.Get(), regions, range_flags, offsets.data(),
                                  counts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
        present::check_queue_removed(queue, t.what, [&] {
          return present::describe_tiles(t.resource.Get(), regions, starts.data(), sizes.data(), t.heap.Get(), regions, range_flags,
                                         offsets.data(), counts.data());
        });
      }
    }
    tile_queue.unlock();
    cpu_timing_stop(kCpuTableTileCalls, c0);
  }
  if (flushing && flush_device && flush_table) {
    const uint64_t c0 = cpu_timing_start();
    flushing->flush(list, flush_device.Get(), flush_table.Get(), &live);
    cpu_timing_stop(kCpuTableUpload, c0);
  }
  s_flush = now_us();
  // Tile heaps given back at this flush: released once the queue has passed it (the work before
  // it read through their tiles).
  if (!given_back.empty()) {
    if (present::HostGpu* gpu = present::host_gpu()) {
      const uint64_t after = gpu->signal();
      GpuMemory& m = memory();
      AM_MEMORY_ALONE(g, m.lock);
      for (auto& h : given_back) m.tiles_retiring.emplace_back(after, std::move(h));
    }
  }
  // Card pages unmapped just now: free once the queue has passed this point (the fence is signalled
  // after the unmappings, ahead of this submission).
  if (!unmapped.empty()) {
    if (present::HostGpu* gpu = present::host_gpu()) {
      const uint64_t after = gpu->signal();
      GpuMemory& m = memory();
      AM_MEMORY_ALONE(g, m.lock);
      for (const int32_t t : unmapped) m.home_retiring.emplace_back(after, t);
    }
  }
  // Textures over card pages mapped at this flush: uploaded again, behind it (apply_title_writes
  // runs later in this upkeep).
  if (!live.empty()) {
    std::sort(live.begin(), live.end());
    live.erase(std::unique(live.begin(), live.end()), live.end());
    for (size_t k = 0; k < live.size();) {
      size_t run = 1;
      while (k + run < live.size() && live[k + run] == live[k] + run) ++run;
      notify_storage_write(live[k] * kPage, run * kPage);
      k += run;
    }
  }
  uint64_t c0 = cpu_timing_start();
  upload_after_rebuild(again);  // submitted and done before `list`
  cpu_timing_stop(kCpuTableRebuilt, c0);
  const uint64_t s_rebuilt = now_us();
  c0 = cpu_timing_start();
  record_lazy_copies(list, plan);
  cpu_timing_stop(kCpuTableLazyCopies, c0);
  if (!plan.empty() || !again.empty()) {
    AM_MEMORY_ALONE(g, memory().lock);
    memory().mark_reading(plan, false);
    memory().mark_reading(again, false);
  }
  if (traced && s_flush) {
    const uint64_t s_end = now_us();
    trace_frame_event("page table: %.3f ms (lock wait %.3f, tiles %.3f, lazy pages taken %.3f, entries' upload %.3f, rebuilt copies "
                      "%.3f, lazy-pool copies %.3f: %zu)",
                      (s_end - s0) / 1000.0, (s_lock - s0) / 1000.0, (s_tiles - s_lock) / 1000.0, (s_take - s_tiles) / 1000.0, (s_flush - s_take) / 1000.0,
                      (s_rebuilt - s_flush) / 1000.0, (s_end - s_rebuilt) / 1000.0, plan.size());
  }
}

bool lazy_copies_for_upload(uint64_t address, uint64_t size, uint64_t* tiles_wanted) {
  static const bool on = [] {
    char text[8] = {};
    return !(GetEnvironmentVariableA("AMERICAS_LAZY_GPU_UPLOADS", text, sizeof text) && text[0] == '0');
  }();
  if (!on || !size || (address >> kAddressBits) || ((address + size - 1) >> kAddressBits)) return false;
  const uint64_t first = address / kPage, last = (address + size - 1) / kPage;
  if (last - first >= GpuMemory::kLazyCopyBatchPages) return false;
  GpuMemory& m = memory();
  std::vector<uint32_t> entries(last - first + 1);
  {
    std::shared_lock p(m.pending_lock);  // (reads only)
    for (uint64_t page = first; page <= last; ++page) {
      auto it = m.known.find(page >> 10);
      entries[page - first] = it == m.known.end() || !it->second ? 0u : it->second[page & 1023];
    }
  }
  AM_MEMORY_ALONE(g, m.lock);
  return ready() && !m.lazy_chunks.empty() && m.take_lazy_for_upload(entries.data(), entries.size(), tiles_wanted);
}

void record_lazy_for_uploads(ID3D12GraphicsCommandList* list) {
  std::vector<GpuMemory::LazyCopy> plan;
  {
    AM_MEMORY_ALONE(g, memory().lock);
    if (GpuMemory* m = ready()) {
      plan.swap(m->upload_plan);
      m->mark_reading(plan, true);
    }
  }
  if (plan.empty()) return;
  record_lazy_copies(list, plan);
  AM_MEMORY_ALONE(g, memory().lock);
  memory().mark_reading(plan, false);
}

std::vector<std::pair<uint64_t, uint64_t>> opened_title_ranges() {
  std::vector<std::pair<uint64_t, uint64_t>> r;
  {
    GpuMemory& m = memory();
    AM_MEMORY_ALONE(g, m.lock);
    for (uint32_t n = 1; n < m.windows.size(); ++n) {
      const Window& w = m.windows[n];
      if (n == m.pool_window || m.lazy_by_window.count(n) || !w.buffer || !w.size) continue;
      r.emplace_back(w.base, w.base + w.size);
    }
  }
  std::sort(r.begin(), r.end());
  std::vector<std::pair<uint64_t, uint64_t>> merged;
  for (const auto& [a, b] : r) {
    if (!merged.empty() && a <= merged.back().second) merged.back().second = std::max(merged.back().second, b);
    else merged.emplace_back(a, b);
  }
  return merged;
}

namespace {
// How much of [a, b) is in the process's working set: one 4 KiB page sampled per 64 KiB.
uint64_t resident_bytes(const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
  std::vector<PSAPI_WORKING_SET_EX_INFORMATION> samples;
  for (const auto& [a, b] : ranges) {
    for (uint64_t at = (a + kPage - 1) / kPage * kPage; at < b; at += kPage) {
      PSAPI_WORKING_SET_EX_INFORMATION w{};
      w.VirtualAddress = reinterpret_cast<void*>(at);
      samples.push_back(w);
    }
  }
  if (samples.empty() || !QueryWorkingSetEx(GetCurrentProcess(), samples.data(), static_cast<DWORD>(samples.size() * sizeof(samples[0])))) return 0;
  uint64_t n = 0;
  for (const auto& w : samples) n += w.VirtualAttributes.Valid;
  return n * kPage;
}
}  // namespace

// One kind of tile calls' counts: "calls/runs/tiles".
static std::string tile_calls_text(const GpuMemory& m, int kind, int mapped) {
  return std::to_string(m.tile_call_count[kind][mapped].load(std::memory_order_relaxed)) + "/" +
         std::to_string(m.tile_call_regions[kind][mapped].load(std::memory_order_relaxed)) + "/" +
         std::to_string(m.tile_call_tiles[kind][mapped].load(std::memory_order_relaxed));
}

// What GPU memory of ours is alive, for the memory line: the lazy-pool copies' tiles (in use,
// in video and in system memory, of the heaps made), the windows over title memory (and how much
// of what they cover is in RAM: opening may pin pages the title never touched), the page table.
std::string gpu_memory_counts() {
  const std::vector<std::pair<uint64_t, uint64_t>> opened = opened_title_ranges();
  uint64_t opened_bytes = 0;
  for (const auto& [a, b] : opened) opened_bytes += b - a;
  const uint64_t opened_resident = resident_bytes(opened);
  uint64_t pool_mirror = 0, pool_size = 0;
  {
    GpuMemory& m = memory();
    AM_MEMORY_ALONE(g, m.lock);
    if (m.pool_window && m.pool_window != UINT32_MAX && m.pool_window < m.windows.size()) {
      pool_mirror = m.windows[m.pool_window].base;
      pool_size = m.windows[m.pool_window].size;
    }
  }
  const uint64_t pool_resident = pool_mirror ? resident_bytes({{pool_mirror, pool_mirror + pool_size}}) : 0;
  GpuMemory& m = memory();
  AM_MEMORY_ALONE(g, m.lock);
  if (!m.usable) return std::string();
  size_t va_asked = 0, va_root = 0;
  uint64_t not_shown[3] = {};  // asked pages the mirror shows nothing of: the committed pool's, lazy without a tile, unmapped
  {
    std::lock_guard p(m.pending_lock);
    va_asked = m.va_wanted.size();
    va_root = m.va_root.size();
    for (const uint64_t page : m.va_wanted) {
      const uint64_t s0 = GpuMemory::va_segment_of(page);
      const auto shown = [&](uint64_t seg) {
        const auto t = seg <= s0 ? m.va_tile.find(GpuMemory::va_key(page, seg)) : m.va_tile.end();
        return t != m.va_tile.end() && t->second >= 0;
      };
      if (shown(s0) || shown(s0 - 1)) continue;
      const uint32_t e = m.known_entry(page);
      ++not_shown[!e ? 2 : m.lazy_ids[(e >> 16) & 0xFFFF].load(std::memory_order_relaxed) ? 1 : 0];
    }
  }
  uint64_t windows = 0, window_bytes = 0;
  for (uint32_t n = 0; n < m.windows.size(); ++n) {
    if (m.lazy_by_window.count(n) || !m.windows[n].buffer) continue;
    ++windows;
    window_bytes += m.windows[n].size;
  }
  return "mirror of GPU addresses: " + std::to_string(m.va_mapped) + " pages shown (" + format_bytes(m.va_mapped * kPage) + "), " +
         std::to_string(va_asked) + " asked (" + std::to_string(va_root) + " of root views' runs; not shown: the committed pool's " +
         std::to_string(not_shown[0]) + ", lazy without a tile " + std::to_string(not_shown[1]) + ", unmapped " + std::to_string(not_shown[2]) +
         "); card pages: " + (m.homes_on ? std::to_string(m.homes_now) + " title pages (" + format_bytes(m.homes_now * kPage) + "), heaps " +
                                                 format_bytes(m.home_bytes) + ", " + std::to_string(m.free_home_tiles.size()) + " free, " +
                                                 std::to_string(m.home_retiring.size()) + " waiting for the GPU, " + std::to_string(m.home_writes.load(std::memory_order_relaxed)) +
                                                 " writes" + (m.homes_lost ? ", " + std::to_string(m.homes_lost) + " lost with a device" : "") +
                                                 ", moved from RAM " + std::to_string(m.moves) + " (refused: GPU writes in the copy " +
                                                 std::to_string(m.moves_refused[0]) + ", copies being recorded " + std::to_string(m.moves_refused[1]) +
                                                 ", planned " + std::to_string(m.moves_refused[2]) + ", no card page " + std::to_string(m.moves_refused[3]) + "), back to RAM in another slot " +
                                                 std::to_string(m.home_given_back)
                                           : std::string("off")) +
         "; lazy-pool copies: " + std::to_string(m.lazy_chunks.size()) + " chunks, pages copied from the CPU's side " +
         std::to_string(g_lazy_copied_pages.load(std::memory_order_relaxed)) + ", tiles in use " + format_bytes(m.tiles_used[0] * kPage) +
         " in video memory (of " + format_bytes(m.lazy_bytes) + "), " + format_bytes(m.tiles_used[1] * kPage) + " in system memory (of " +
         format_bytes(m.lazy_system_bytes) + "; heaps given back " + std::to_string(m.tile_heaps_given_back) + " (" +
         std::to_string(m.tile_pages_moved) + " pages moved), passed over for a page the GPU wrote " + std::to_string(m.tile_heaps_pinned) +
         "); tile calls (calls/runs/tiles): address space mapped " + tile_calls_text(m, 0, 1) + ", to null " + tile_calls_text(m, 0, 0) +
         "; lazy chunks mapped " + tile_calls_text(m, 1, 1) + ", to null " + tile_calls_text(m, 1, 0) + "; other windows " + std::to_string(windows) + " (" + format_bytes(window_bytes) +
         "; title memory they open " + format_bytes(opened_bytes) + ", in RAM about " + format_bytes(opened_resident) + "; the pool's " +
         format_bytes(pool_size) + ", in RAM about " + format_bytes(pool_resident) + "); page table " + format_bytes(kTableEntries * 4) + "; lazy pages copied for GPU-path uploads " +
         format_bytes(m.upload_plan_pages * kPage) + " (uploads that waited for tiles over pages our GPU copies wrote, no card page among them, " +
         std::to_string(m.tile_waits_gpu_written) + ")" + "; storage-written pages reported to the textures " +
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
  AM_MEMORY_ALONE(g, m.lock);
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

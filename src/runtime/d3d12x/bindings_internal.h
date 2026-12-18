#pragma once
// The bindings' internals, shared by the files that make them up (not for other code):
//   bindings.cpp         the table, the samplers, the misses' readback, the upkeep, releases
//   texture_make.cpp     host textures from T#s and views, the video memory budget, target copies
//   texture_uploads.cpp  title memory to host textures: detiling, upload buffers, the GPU path
//   texture_watch.cpp    the title's events that change a texture's memory (writes, CPU write windows,
//                        video frames, releases); the checksum the buffer views' shadows use
//   view_formats.cpp     which host format a view reads

#include "runtime/d3d12x/bindings.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <vector>

#include "core/text.h"
#include "host/dxc_compile.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"
#include "runtime/memory/write_watch.h"
#include "runtime/present/host_gpu.h"
#include "shader/image_bindings.h"
#include "shader/translate.h"

namespace am::rt::d3d12x {

extern std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> g_table_address;
struct TitleWrite {
  uint64_t address, end;
  bool live;   // the GPU's (applied once it has run)
  bool whole;  // the textures over it uploaded whole (notify_texture_rewritten)
};
extern std::mutex g_title_writes_lock;
extern std::vector<TitleWrite> g_title_writes;
extern std::mutex g_copied_targets_lock;
extern std::vector<ID3D12Resource*> g_copied_targets;

// Typed and readable formats for views (view_formats.cpp).
DXGI_FORMAT typed_member(DXGI_FORMAT f);
uint32_t format_family(DXGI_FORMAT f);
DXGI_FORMAT readable_format(DXGI_FORMAT f);

namespace binding {

using Microsoft::WRL::ComPtr;

inline std::atomic<uint64_t> g_drop_epoch{0};  // bindings_drop_epoch

inline uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// texture_uploads.cpp
bool read_guarded(const void* from, void* to, size_t size);
bool read_gpu(uint64_t address, void* to, uint64_t size);
// What read_gpu read as zeros, its pages holding no RAM page (TitleMemory::no_ram_page): bytes;
// of them on card pages (their bytes on the card alone: TitleMemory::card_homed).
inline std::atomic<uint64_t> g_read_no_ram_bytes{0}, g_read_card_bytes{0};
// Uploads that waited for tiles under their lazy-pool pages, being over card pages too
// (lazy_copies_for_upload's tiles_wanted), and those pages.
inline std::atomic<uint64_t> g_tile_waits{0}, g_tile_wait_pages{0};
ID3D12PipelineState* upload_texels_pipeline();
// The same program reading a raw copy of the bytes (Upload::staged) through its own root
// signature: 12 root constants (b0), the upkeep's upload buffer (a root SRV, t0); the textures'
// views from the heap set (ResourceDescriptorHeap).
ID3D12RootSignature* upload_staged_root();
ID3D12PipelineState* upload_staged_pipeline();
bool gpu_uploads_on();
// texture_watch.cpp: a quick checksum of title memory as the GPU sees it (native_views.cpp's shadows).
uint64_t checksum_of(uint64_t address, uint64_t size);
// bindings.cpp
D3D12_SAMPLER_DESC sampler_from(const uint32_t w[4], bool& compare);

// The title's events, numbered in the order they happen: a texture made or named by a view, and a
// release of memory (bindings_title_memory_released). A release drops only the copies made or named
// before it (Texture::named_event).
inline std::atomic<uint64_t> g_texture_events{0};
// Memory the title released since the last frame's end, each with the event that released it: a
// lock of its own (the title's streaming threads release).
struct ReleasedRange {
  uint64_t address, end, event;
};
inline std::mutex g_released_lock;
inline std::vector<ReleasedRange> g_released;

// What marked a texture for upload (docs/notes/larp-comparison.md, "Design: textures by the
// title's events"): made; a copy, load or CPU write window into its memory (title writes we see);
// a GPU write or page mapping there; a view of it made again by the title; a video frame decoded
// into it; larger levels given to its copy (levels on demand: those levels alone).
enum : uint8_t { kWhyMade, kWhyCopy, kWhyGpuWrite, kWhyView, kWhyVideo, kWhyLevels, kWhyCount };
constexpr const char* kWhyNames[kWhyCount] = {"made", "copy/load/CPU write", "GPU write/map", "view made again", "video frame", "larger levels"};

// The fields the upkeep's walk over every texture tests (the dirty ones, end_upkeep; ~64,000
// textures in the world) come first, in the first cache line of each, which they start (alignas):
// the rest after them.
#pragma warning(push)
#pragma warning(disable : 4324)  // padded to the cache line: what the alignas asks
struct alignas(64) Texture {
  uint64_t address = 0, size = 0;
  ComPtr<ID3D12Resource> resource;
  // Levels on demand (AMERICAS_LEVELS_ON_DEMAND=1): the first level our copy has memory for (a
  // reserved texture with tiles from that level on), 0 for a whole copy.
  uint32_t first_level = 0;
  bool dirty = true;
  // An upload of its memory (all of it that has memory) is recorded. Until then its tiles hold
  // what the pool's last texture there left (texture_pool.cpp), which the draws would read: its
  // first upload is never left for a later upkeep (end_upkeep). False again when it grows levels.
  bool uploaded = false;
  uint8_t why = 0;  // what last marked it dirty (kWhy*): the upload statistics
  // Changed, but no slot of the title's heaps names it: its upload waits until one does
  // (end_upkeep). Set at the first upkeep that leaves it so (the statistics count it once).
  bool unnamed = false;
  // What of it changed since its upload, as bytes from its start: [dirty_lo, dirty_hi). Title
  // writes mark their range; everything else marks the whole. Only the subresources there are
  // uploaded again (on the GPU path).
  uint64_t dirty_lo = 0, dirty_hi = UINT64_MAX;
  void list_dirty() {  // (into Bindings::dirty_textures: index, listed, dirty_list below)
    if (listed || !dirty_list) return;
    listed = true;
    dirty_list->push_back(index);
  }
  void mark_whole() {
    dirty = true;
    dirty_lo = 0;
    dirty_hi = UINT64_MAX;
    list_dirty();
  }
  void mark_range(uint64_t from, uint64_t to) {  // title addresses
    const uint64_t lo = from > address ? from - address : 0, hi = std::min(to - address, size);
    if (!dirty) {
      dirty_lo = lo;
      dirty_hi = hi;
    } else {
      dirty_lo = std::min(dirty_lo, lo);
      dirty_hi = std::max(dirty_hi, hi);
    }
    dirty = true;
    list_dirty();
  }
  uint64_t named_event = 0;  // the title's event (g_texture_events) that made it or last named it by a view
  // Its place in Bindings::textures and the list of changed ones (Bindings::dirty_textures, where
  // it is put at its first mark: the upkeep reads that list, not every texture; push_texture and
  // erase_texture keep both).
  uint32_t index = 0;
  bool listed = false;
  std::vector<uint32_t>* dirty_list = nullptr;
  uint64_t host_bytes = 0;  // our copy's video memory
  // The pool's chunks (their heaps) its tiles lie in: the safety net gives chunks back whole
  // (look_at_room). Empty for a committed copy.
  std::vector<const void*> heaps;
  uint64_t full_bytes = 0;  // (levels on demand) what a whole copy would take
  // Its view as made before the first level's clamp (levels on demand: the view made again when
  // larger levels arrive, grow_levels).
  D3D12_SHADER_RESOURCE_VIEW_DESC view_desc{};
  D3D12_RESOURCE_DESC desc{};
  TextureLayout layout;
  uint32_t uploads_lately = 0;  // uploads since the last statistics line
  uint32_t view = 0;  // its view slot (the table's srv index)
  uint32_t words[8] = {};  // the T# it was made for (its entry in `images`)
  // The frame (Bindings::frames) it was last made, named again by a T# (a view of it, a miss) or
  // written: the budget drops the least recently used first (drop_least_used).
  uint64_t last_use = 0;
  // Made again within kProtectMs of being dropped (a shader still read it: a texture read through
  // the table every frame is never named again, so its last_use looks old although it is on
  // screen): the budget does not drop it before this tick (GetTickCount64). As the reference's
  // `slot_evict` (ref\Xiaohu-Victory-Nvidia-v1.9.14, resource.rs PROTECT_MS).
  uint64_t protect_until = 0;
  // The title's release of its memory (g_texture_events) when no view had named it since: kept,
  // not dropped (drop_released), until a view names it again or kReleasedKeepMs pass. 0: none.
  uint64_t released_event = 0;
  // Other T#s of this copy (the same host description, layout and bytes, read in its format or one
  // it casts to: add_texture's share_copy): a view of it each, no copy of their own
  // (docs/notes/memory-plan.md section 10). Run live-commit made 72,000 second copies so, 816 MiB
  // of them alive at frame 3300. Every path of the texture handles them with `view`.
  struct SharedView {
    uint32_t words[8] = {};
    uint32_t view = 0;
    uint32_t flags = 0;                            // its image's (shader::kImage*)
    D3D12_SHADER_RESOURCE_VIEW_DESC view_desc{};  // before the first level's clamp
  };
  std::vector<SharedView> shared;
};
#pragma warning(pop)
static_assert(offsetof(Texture, named_event) + sizeof(uint64_t) <= 64, "the walked fields in one cache line");
constexpr uint64_t kProtectMs = 60000;
// How long a copy over memory the title released is kept for a view to name it again: the window
// the drop census measures re-makes in (run 1218-0000: of 156,765 such copies dropped at once,
// 96,589 were made again within it).
constexpr uint64_t kReleasedKeepMs = kProtectMs;
// A texture made, named or written this recently is taken to be in use (the frames a miss takes to
// come back as a texture and be read; #1 keeps its hosted textures idle 4 frames before they go).
constexpr uint64_t kIdleFrames = 4;

struct Bindings;
// Under the bindings' lock. With `held` (that lock, as the caller holds it), a texture made from
// title memory is made with the lock let go, and the lock is held again on return.
void add_texture(Bindings* b, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                 const uint32_t words[8], ID3D12Resource* host, const TextureLayout& layout, std::unique_lock<std::mutex>* held = nullptr);
// A depth texture's binding made on its twin: its reads from the depth texture itself.
void read_depth_itself(Bindings* b, shader::ImageBinding& ib, const void* console_depth, const D3D12_SHADER_RESOURCE_VIEW_DESC& view);
// Every T# made (diagnosis: which ones a depth texture's memory had before it, bindings_report_views_in).
struct TSharpSeen {
  uint64_t address;
  uint32_t width, height, format, view_format, type;
  bool host;
};
inline std::mutex g_tsharps_lock;
inline std::vector<TSharpSeen> g_tsharps;
bool texture_from_descriptor(const uint32_t words[8], D3D12_RESOURCE_DESC& desc, uint64_t& address);
// The levels a T# names of a texture of `mips` (BASE_LEVEL to LAST_LEVEL, dword 3) and the level
// every read is clamped to (MIN_LOD, dword 1 bits 8-19, unsigned 4.8): the console's encoding of a
// view's MostDetailedMip, MipLevels and ResourceMinLODClamp (bind_texture_view).
struct TSharpLevels {
  uint32_t base = 0, count = 1;
  float min_lod = 0.0f;
};
TSharpLevels tsharp_levels(const uint32_t words[8], uint32_t mips);
// The first level a T#'s view reads: its base level, or its clamp's when later. Levels on demand
// give no memory to the levels before it.
uint32_t tsharp_first_level(const uint32_t words[8], uint32_t mips);

// Under the bindings' lock: drops the least recently used textures until `bytes` are freed (texture_make.cpp).
size_t drop_least_used(Bindings* b, uint64_t bytes);
// Under the bindings' lock: drops the textures `picked` (index, rank: why, as the drops above rank
// them), each with all its views (texture_make.cpp). The count dropped.
size_t drop_picked(Bindings* b, const std::vector<std::pair<size_t, int>>& picked);
// Under the bindings' lock, at each frame's end (texture_make.cpp): the copies of textures the game
// let go, and the safety net (drops while over the limit).
void drop_given_away(Bindings* b);
// Under the bindings' lock, at each frame's end (texture_make.cpp): the copies over memory the
// title released (bindings_title_memory_released) that no view named since.
void drop_released(Bindings* b);
void expire_released(Bindings* b);
void look_at_room(Bindings* b);
// For the memory line (texture_make.cpp): what keeping the pool's free tiles to one chunk would give
// back now, and the chunks textures in use that cannot move keep.
std::string pool_compaction_census(Bindings* b);
// Under the bindings' lock: moves the textures `ks` (reserved ones: is_movable) out of the pool
// chunks they lie in into tiles of the chunks that do not drain, on the GPU: a copy of each into a
// twin over the new tiles, then the twin's mappings copied onto it, behind the copy and ahead of
// any later submission. The texture and its views stay; its old tiles go once the GPU is past
// every list begun before. Stops when the pool has no tiles for the next. How many moved.
size_t move_textures(Bindings* b, const std::vector<size_t>& ks);
bool is_movable(const Texture& t);

// Levels on demand (texture_make.cpp; docs/notes/memory-plan.md step 2). The title places a
// texture's whole chain but may hold only its smaller levels: the larger levels' memory not
// there, or holding the next texture. A level is held when all of its title memory is there (the
// page table maps it: the title's GPU mappings of physical pages, which have no CPU memory at that
// address; or it is committed: allocations no window has opened) and it ends before `next_start`
// (where the next texture starts). The first held level, larger ones before it; `layout.mips`
// when none is. One-plane, one-layer layouts (others: 0).
bool title_committed(uint64_t at, uint64_t size);
uint32_t first_held_level(uint64_t address, const TextureLayout& layout, uint64_t next_start);
// Whether the title still holds any of what `t`'s copy has (docs/notes/video-memory.md): for a 2D
// texture of several levels, a level from its first_level on (the larger ones are the title's to
// stream), by the page table, or the smallest of them committed; otherwise its whole memory,
// mapped or committed.
bool copy_held(const Texture& t);
// The title bytes `t`'s copy holds, [from, to): with levels on demand, those of its levels from the
// first held one on; else all of it (bindings.cpp).
std::pair<uint64_t, uint64_t> copied_range(const Texture& t);
// Textures whose title memory holds only their smaller levels are made as reserved textures with
// memory from the first held level on (default; AMERICAS_LEVELS_ON_DEMAND=0: off).
bool levels_on_demand();
// The unsigned format of a texture's element (a compressed format's block) of the same size, which
// the upload program writes it through; UNKNOWN for none.
DXGI_FORMAT texel_write_format(DXGI_FORMAT f);
// Whether a title texture of host format `f` is made for the upload program to write
// (docs/notes/memory-plan.md section 6, cut 1): with unordered access and `casts`, its castable
// list, which holds its element's unsigned format and its family's other typed formats (an
// explicit list must name every format a view takes). False: made as before, uploaded on the CPU.
bool title_texture_writable(ID3D12Device* device, DXGI_FORMAT f, std::vector<DXGI_FORMAT>* casts = nullptr);
// Larger levels arrived for reserved texture `resource` (made from level `first_now` on): memory
// of their own for levels [from, first_now), mapped on the host queue now (before any upload
// recorded later), held by the texture; `bytes`: that memory. False when the device refuses (then
// nothing is mapped).
bool map_more_levels(ID3D12Device* device, ID3D12Resource* resource, uint32_t from, uint32_t first_now, uint64_t address, uint64_t& bytes,
                     std::vector<const void*>* heaps = nullptr);  // gets the pool chunks used
// The texture tile pool (texture_pool.cpp): title textures' video memory in shared heaps of 64 KiB
// tiles. `tiles` tiles in one run of one heap (`contiguous`: a placed texture) or in runs of any
// of its heaps (a reserved texture's mapping, one UpdateTileMappings per heap); the holder
// returned gives them back when released (set it as the resource's private data). The pool grows
// (`grow`) only within the room texture_room gives (kUrgent: its urgent room; kMove: never, and
// never from draining chunks: a texture moved out of them, move_textures). Null when it has not
// the tiles and may not grow, or the device refuses a heap.
enum class PoolGrow { kNo, kYes, kUrgent, kMove };
// A chunk's tiles: the pool grows by them (64 MiB: the driver's 256 KiB granule is 0.4% of it).
constexpr uint32_t kPoolChunkTiles = 1024;
constexpr uint64_t kPoolChunkBytes = uint64_t{kPoolChunkTiles} * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
struct PoolRun {
  ID3D12Heap* heap;       // held by the holder
  uint32_t first, count;  // tiles of the heap
};
Microsoft::WRL::ComPtr<IUnknown> pool_take(ID3D12Device* device, uint32_t tiles, bool contiguous, PoolGrow grow, std::vector<PoolRun>& runs);
// Tiles free in the pool's heaps: video memory DXGI counts as used that new textures take first.
uint64_t pool_free_bytes();
// The pool's chunks (by heap): their bytes, the free ones, and whether they drain.
struct PoolChunk {
  const void* heap;
  uint64_t bytes, free;
  bool draining;
};
std::vector<PoolChunk> pool_chunks();
// Chunks to give back whole (the safety net, look_at_room): they take tiles only when no other chunk
// has them, and go once all their tiles are back, as any chunk all free again
// (ref\lobomfz--victory-xmem pool.rs, its draining blocks).
void pool_drain(const std::vector<const void*>& heaps);
std::string pool_line();  // for the memory line
// The safety net for our texture copies (texture_make.cpp; docs/notes/memory-plan.md, "The plan
// (2026-12-11)"). Our copies follow the game (a copy goes when the game unmaps its memory:
// bindings_frame_ended), so the game's own Series S budget bounds
// them; this limit is only what may never be passed: the least of DXGI's budget, the commit room and
// the card's room (our usage plus its local segments' size less what every process holds resident:
// present::card_memory). TextureRoom::used is DXGI's usage (the pool's free tiles in it); 0 limit
// when the device does not say.
struct TextureRoom {
  uint64_t used = 0, limit = 0;
  uint64_t budget = 0, card = 0, commit = 0;  // the three bounds (UINT64_MAX: none)
  uint64_t card_size = 0, card_resident = 0;  // the card's local segments, every process's resident bytes
  uint64_t title_left = 0;  // the title's budget left (hle::title_budget_left), kept out of the commit room
  uint64_t left() const { return limit > used ? limit - used : 0; }
  // A texture dropped lately and asked for again is in use (a shader reads it now): it may take the
  // card's room past the limit (the frame's look then drops what is idle), never past the card.
  uint64_t urgent_left() const {
    const uint64_t most = card == UINT64_MAX ? limit : std::max(limit, card);
    return most > used ? most - used : 0;
  }
};
TextureRoom texture_room();
std::string texture_room_line();  // for the memory line
// The host description a title-memory T# is made with (make_title_texture), and its view of a
// texture of that description (before the first level's clamp) with the image's flags; false: no
// view the host takes. `address` and `layout`: what the first ones say.
D3D12_RESOURCE_DESC title_host_desc(const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, const uint32_t words[8]);
bool title_view_desc(ID3D12Device* device, const D3D12_RESOURCE_DESC& hd, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, const uint32_t words[8],
                     uint64_t address, const TextureLayout& layout, D3D12_SHADER_RESOURCE_VIEW_DESC* v, uint32_t* image_flags);
// The slots of the title's heaps that name a texture by any of its views (native_view_refs).
uint32_t named_slots(const Texture& t);
// The first level any T# of a texture reads (tsharp_first_level of each).
uint32_t first_read_level(const Texture& t);
// A title texture's view `v` (before the first level's clamp) of `resource`, from level
// `first_level` on, written into view slot `index` at `slot` and its twin.
void write_title_view(ID3D12Device* device, ID3D12Resource* resource, D3D12_SHADER_RESOURCE_VIEW_DESC v, uint32_t first_level, uint32_t index,
                      D3D12_CPU_DESCRIPTOR_HANDLE slot);

void forget_bindings();  // a reattach (Bindings::forget)

// The images the table binds, with an index by T#: the scans of the title's heaps look up every
// T# a changed slot holds, and walking every image for each (four walks a new T#) held the
// bindings' and the native heaps' locks for minutes while the title loads (run 25: 128 s of its
// 142 s of scans; the title's threads making views waited on those locks). A removal moves the
// last image into its place and mends the index there (run 26: making the index again after every
// removal, as the first form did, took most of add_texture's time while the title loaded). The
// order is not the table's business: build_bindings places images by their words. Equal T#s (not
// made: add_texture looks first): the index names one; removing it makes the index again at the
// next lookup.
class ImageList {
 public:
  using Item = shader::ImageBinding;
  Item* find(const uint32_t words[8]) {
    if (!indexed_) {
      index_.clear();
      index_.reserve(items_.size());
      duplicates_ = 0;
      for (size_t k = 0; k < items_.size(); ++k) {
        if (!index_.emplace(key_of(items_[k].words), static_cast<uint32_t>(k)).second) ++duplicates_;
      }
      indexed_ = true;
    }
    const auto it = index_.find(key_of(words));
    return it == index_.end() ? nullptr : &items_[it->second];
  }
  void push_back(const Item& item) {
    items_.push_back(item);
    if (indexed_ && !index_.emplace(key_of(item.words), static_cast<uint32_t>(items_.size() - 1)).second) ++duplicates_;
  }
  // Each image is asked once.
  template <class Pred>
  size_t erase_if(Pred pred) {
    size_t n = 0;
    for (size_t k = 0; k < items_.size();) {
      if (pred(static_cast<const Item&>(items_[k]))) {
        remove_at(k);
        ++n;
      } else {
        ++k;
      }
    }
    return n;
  }
  void erase(const Item* item) { remove_at(static_cast<size_t>(item - items_.data())); }
  void clear() {
    items_.clear();
    index_.clear();
    duplicates_ = 0;
    indexed_ = true;
  }
  size_t size() const { return items_.size(); }
  Item& back() { return items_.back(); }
  std::span<const Item> items() const { return items_; }

 private:
  void remove_at(size_t k) {
    if (indexed_) {
      const auto it = index_.find(key_of(items_[k].words));
      if (it != index_.end() && it->second == k) {
        index_.erase(it);
        if (duplicates_) indexed_ = false;  // another of these words may be left
      }
    }
    const size_t last = items_.size() - 1;
    if (k != last) {
      items_[k] = items_[last];
      if (indexed_) {
        const auto moved = index_.find(key_of(items_[k].words));
        if (moved != index_.end() && moved->second == last) moved->second = static_cast<uint32_t>(k);
      }
    }
    items_.pop_back();
  }
  using Key = std::array<uint32_t, 8>;
  struct KeyHash {
    size_t operator()(const Key& k) const noexcept {
      uint64_t h = 0x9E3779B97F4A7C15ull;
      for (const uint32_t w : k) h = (h ^ w) * 0x100000001B3ull + (h >> 29);
      return static_cast<size_t>(h);
    }
  };
  static Key key_of(const uint32_t w[8]) {
    Key k;
    std::copy(w, w + 8, k.begin());
    return k;
  }
  std::vector<Item> items_;
  std::unordered_map<Key, uint32_t, KeyHash> index_;
  size_t duplicates_ = 0;
  bool indexed_ = true;
};

struct Bindings {
  std::mutex lock;
  bool started = false, usable = false;
  bool lost = false;  // a reattach forgot the host objects (forget): made again at the next ready()
  uint64_t generation = 0;  // forgets so far: a texture made with the lock let go across one is not kept
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12DescriptorHeap> samplers;
  UINT sampler_step = 0, next_sampler = 0;
  ImageList images;
  std::vector<shader::SamplerBinding> sampler_bindings;
  std::vector<Texture> textures;
  // The textures marked changed since the upkeep last found them clean (Texture::list_dirty), by
  // index: what the upkeep walks (it walked all ~64,000 world textures, 0.5 ms a submission). May
  // hold an index twice or one no longer listed (an erase's move): the upkeep sorts them out.
  std::vector<uint32_t> dirty_textures;
  // `textures` by title address (several may start at one), by view slot, and by 64 KiB block of
  // title memory (each block's textures: those with a byte in it, with their range, so a lookup
  // reads no Texture), as indices. Kept by push_texture and erase_texture: an erase moves the last
  // texture into the gap, so no erase shifts the rest and each index mends one texture's entries.
  // add_texture's checks (the next one's start, a T# named again), the releases and
  // apply_title_writes walked every texture for each texture made or range written:
  // run 53, 0.83 ms a texture made among 50,000, under this lock, which the title's threads making
  // views wait for. Then a walk by address from the largest texture's size before the range (a
  // size that only grew): run 82, 20-42 ms a submission applying the title's writes.
  std::multimap<uint64_t, uint32_t> by_address;
  std::unordered_map<uint32_t, uint32_t> by_view;
  struct BlockEntry {
    uint64_t address, end;
    uint32_t index;
  };
  static constexpr uint32_t kBlockShift = 16;
  std::map<uint64_t, std::vector<BlockEntry>> by_block;
  void push_texture(Texture&& t);
  void erase_texture(size_t k);  // the last texture moves to k
  void clear_textures();
  // f(index) for every texture over [lo, hi), once each (from the block where it and the range
  // first meet); f neither adds nor erases textures.
  template <class F>
  void each_texture_over(uint64_t lo, uint64_t hi, F&& f) {
    if (lo >= hi) return;
    const uint64_t last = (hi - 1) >> kBlockShift;
    for (auto it = by_block.lower_bound(lo >> kBlockShift); it != by_block.end() && it->first <= last; ++it) {
      for (const BlockEntry& e : it->second) {
        if (e.address < hi && lo < e.end && (std::max(lo, e.address) >> kBlockShift) == it->first) f(static_cast<size_t>(e.index));
      }
    }
  }
  // The start of the first texture after `address` (UINT64_MAX: none).
  uint64_t next_texture_after(uint64_t address) const {
    const auto it = by_address.upper_bound(address);
    return it == by_address.end() ? UINT64_MAX : it->first;
  }
  Texture* texture_of_view(uint32_t view) {
    const auto it = by_view.find(view);
    return it == by_view.end() ? nullptr : &textures[it->second];
  }
  // A dropped texture's images out of `images`: its T#'s entry (found by the words), else by its
  // view; and its shared views' (Texture::shared).
  void erase_image_of(const Texture& t);
  // Views of copies other T#s share (Texture::shared): made so far (the memory line).
  uint64_t shared_views_made = 0;
  // Copies of render targets in another format (see target_has_copies).
  struct TargetCopy {
    ComPtr<ID3D12Resource> target, copy;
    uint32_t view = 0;  // the copy's view slot (its image's srv)
  };
  std::vector<TargetCopy> target_copies;
  bool table_dirty = true;
  ComPtr<ID3D12Resource> table, upload, readback, header_upload;
  uint64_t table_bytes = 0;
  uint32_t misses_at = 0, misses_capacity = 0;
  // The misses' readback: recorded into a list, then submitted (with the fence value after it).
  enum class Readback { idle, recorded, in_flight } readback_state = Readback::idle;
  uint64_t readback_fence = 0;
  // The translated programs' feedback buffer (shader/feedback.h, feedback.cpp): the frame and the
  // loop limit written at each upkeep (from a ring of small upload slots), its reports read back
  // about once a second (the same states as the misses' readback).
  ComPtr<ID3D12Resource> fb_ring, fb_readback;
  uint8_t* fb_ring_cpu = nullptr;
  uint32_t fb_ring_next = 0;
  Readback fb_state = Readback::idle;
  const void* fb_list = nullptr;
  uint64_t fb_fence = 0, fb_read_at = 0;
  uint32_t fb_loop_limit = 0;  // AMERICAS_LOOP_LIMIT (0: the programs' default)
  struct FeedbackTotals {
    uint64_t reads = 0, guards = 0, marks = 0;
  } fb_totals;
  std::vector<uint32_t> fb_guarded;                // by program slot: the frame (plus one) of its last guard, as last read
  std::map<uint32_t, uint64_t> fb_guard_programs;  // program slot -> reads that saw a new guard there
  // Records the frame and loop limit (and every second the readback) into the upkeep's list;
  // takes a readback the GPU has finished: texture marks into last_use, guards counted and their
  // programs logged.
  void feedback_flush(ID3D12GraphicsCommandList* list);
  void feedback_take();
  std::string feedback_line() const;
  // Buffers the GPU may still read (uploads), each with the fence value after the lists that use
  // them; kPending until those lists are submitted.
  static constexpr uint64_t kPending = UINT64_MAX;
  // The upkeeps' upload memory: one heap, sized to what the upkeeps ask (made anew, twice the
  // size, when an upkeep's buffer does not fit), handed out in submission order as a ring. An upkeep's buffer is placed in it (CreatePlacedResource: no allocation, no zeroing)
  // and its span is free again once the GPU is past it (reclaim). Made and released for every
  // upkeep, those buffers piled up under memory pressure (run 55: 2.1 GiB of staging buffers and
  // 1.8 GiB of upload buffers alive, most waiting for the release thread, video memory past its
  // budget). An outgrown heap is held by the buffers placed in it until the GPU is past them.
  struct Ring {
    struct Span {
      uint64_t start, end;
      bool done;
    };
    ComPtr<ID3D12Heap> heap;
    uint64_t size = 0, head = 0;
    std::deque<Span> spans;  // in flight, oldest first
    uint64_t idle_since = 0;
    // The largest buffer asked of it in its last kRingWindow asks, and how many asks that counts:
    // a ring grown for a burst (the world's first uploads, 750 MiB in one upkeep) is made again
    // of what the upkeeps ask now (ring_buffer).
    uint64_t window_peak = 0, window_asks = 0;
  };
  static constexpr uint64_t kRingWindow = 600;
  Ring upload_ring;
  // A buffer of `size` bytes placed in `ring`, which the CPU writes, and the heap and span end it
  // holds (for ring_done); null when the device refuses the heap.
  ComPtr<ID3D12Resource> ring_buffer(Ring& ring, uint64_t size, ComPtr<ID3D12Heap>& heap, uint64_t& end);
  // The GPU is past the buffer placed at the span ending at `end` of `heap`.
  static void ring_done(Ring& ring, const ID3D12Heap* heap, uint64_t end);
  struct Retired {
    uint64_t fence;
    const void* list;  // the list that reads it
    ComPtr<ID3D12Resource> resource;
    uint64_t bytes = 0;  // its size (upload memory in flight)
    Ring* ring = nullptr;  // a ring's buffer (ring_buffer): its span freed, not pooled
    ComPtr<ID3D12Heap> ring_heap;
    uint64_t ring_end = 0;
    std::vector<uint32_t> views;  // the upload program's views of the textures it wrote (helper slots)
  };
  uint64_t uploads_deferred = 0;
  uint64_t first_uploads_past = 0;  // first uploads made past the allowances (Texture::uploaded)
  std::vector<Retired> retired;
  // Upload buffers the GPU is done with, by size (powers of two from 64 KiB), to be used again:
  // making one per texture upload (a committed resource each) cost more than the upload itself.
  // Kept while their memory is within DXGI's budget (recycle).
  // Each with the tick it went idle at: let go once idle for kPoolIdleMs (trim_pools).
  struct Pooled {
    ComPtr<ID3D12Resource> resource;
    uint64_t idle_since = 0;
  };
  std::multimap<uint64_t, Pooled> upload_pool;
  uint64_t upload_pool_bytes = 0;

  ComPtr<ID3D12Resource> upload_buffer(uint64_t size);

  // Whether the memory segment (non-local: upload buffers) is within DXGI's budget, less a small
  // reserve (AMERICAS_POOL_RESERVE_MB, 256 by default): the pool keeps what the GPU is done with
  // while it is, and lets go of all of it when it is not.
  // (Before 2026-12-02: at most 256 MiB a pool, a fixed cap: a burst's 256 MiB upload buffer was
  // made again for each burst, 50-74 ms of an upkeep, run 1202-1522; HANDOFF rule 4.)
  static bool within_budget(DXGI_MEMORY_SEGMENT_GROUP group);
  // Whether the PC's free RAM, as Windows reports it, has room for keeping `bytes` more than the
  // same reserve. Upload buffers are system memory: DXGI's shared budget (half the RAM) is not
  // what runs out on this PC (15.9 GiB), RAM is (run 1203-0336: 0.4-1.6 GiB free, 1.5 GiB of it
  // in upload buffers, the device reset there with no work of ours stalled).
  static bool ram_room(uint64_t bytes);
  // Room for `bytes` more upload memory in RAM, as Windows reports it: ram_room, the commit Windows
  // has left (upload buffers are charged to it), and DXGI's shared budget (within_budget).
  static bool upload_room(uint64_t bytes);
  // A retired buffer the GPU is done with: kept for upload_buffer, at most two of
  // a size (what the upkeeps use again: a burst's buffer, and the one before it), while its memory
  // is within budget (within_budget); else released with the rest of its pool. Keeping all of it
  // up to the budget took the memory the lazy pool's tiles needed ("no room for more lazy-pool
  // tiles", run 1202-1619).
  static constexpr size_t kKeptPerSize = 2;
  // At each reclaim: the pool is a cache of idle buffers, let go when memory is short: when Windows
  // signals low memory or less RAM is free than the pool holds (it never keeps more idle than is
  // left). And a buffer no upkeep took again within kPoolIdleMs goes too: a burst's buffers serve
  // the bursts close after it (what the pool is for), not the quiet after them. Run 10 kept 338 MiB
  // of upload buffers in RAM at the world's start so, with nothing uploading (user, 2026-12-08).
  static constexpr uint64_t kPoolIdleMs = 1000;
  void trim_pools_under_pressure(std::vector<ComPtr<ID3D12Resource>>& dead);
  void recycle(ComPtr<ID3D12Resource>& r);
  // The table's versions. Each upload of it is one, made by the upkeep ahead of a submission
  // (upkeep_for_submission), so the GPU runs them in order and its table only moves forward.
  // (Uploaded inside the title's lists instead, a list recorded earlier and submitted later put
  // an older table back over a newer one: views of textures freed since, a GPU page fault.)
  uint64_t table_version = 0;  // the newest uploaded
  uint64_t version_done = 0;   // the newest the GPU has run
  // The first table version without a texture dropped now: the next one; 0 while no table was
  // uploaded (a game run uploads none: lifted programs bind the native heaps' views; only the
  // translator's tests do, flush_bindings), so no texture is in one.
  uint64_t version_without() const;
  struct VersionUpload {
    uint64_t version, fence;
    const void* list;
  };
  std::vector<VersionUpload> version_uploads;
  // Outgrown tables: lists recorded before the growth bind them (their root UAV is the address)
  // and may run any time later, so they are kept, their headers emptied by the upkeep that grew
  // the table (every lookup misses, no miss is queued).
  std::vector<ComPtr<ID3D12Resource>> outgrown;
  size_t outgrown_emptied = 0;  // outgrown[0, this) are emptied
  ComPtr<ID3D12Resource> zeros;  // an upload buffer of zeroed headers
  static constexpr uint64_t kFirstTableBytes = uint64_t{4} << 20;
  // Textures dropped (from the table, or the title's own released): their resource and view slot
  // go once the GPU has run a table without them (`version`), and is past a fence signalled 3
  // frames later, once no held queue keeps a list that began before the drop (render targets are
  // bound in lists directly; held lists are submitted late, seconds behind their waits).
  struct Evicted {
    uint64_t frame = 0, fence = 0;
    uint64_t epoch = 0;  // the drop epoch it was dropped in
    ComPtr<ID3D12Resource> resource;
    uint32_t view = 0;
    uint64_t version = 0;  // the first table version without it (0: it was in none)
    uint64_t address = 0;  // what it was (for a slot check's report): its title address
    uint32_t why = 0;      // 1 its view made again (larger levels), 2 dropped (drop_picked), 3 its console resource gone, 4 a target's copy
    uint64_t bytes = 0;    // its memory (the budget check counts what is on its way out)
    // Native heaps: the pass number its view's host copies are made null after
    // (native_view_slot_released, native_release_epoch); UINT64_MAX: not asked yet.
    uint64_t native_epoch = UINT64_MAX;
  };
  std::vector<Evicted> evicted;
  // Objects let go by their owners (bindings_release_after_lists), each with its drop epoch and
  // the fence signalled once no held list begun before it remains.
  struct Later {
    uint64_t epoch = 0, fence = 0;
    std::shared_ptr<void> keep;
  };
  std::vector<Later> let_go;
  // When the budget last dropped a texture at each title address (a texture made there again
  // within kProtectMs is kept), and how many came back that way.
  std::unordered_map<uint64_t, uint64_t> dropped_at;
  uint64_t remade_after_drop = 0;
  uint64_t remade_over_budget = 0;  // of those, made although over the budget
  // Textures dropped, by cause (kDrop*), and of those how many were made again at the same
  // address within kProtectMs (a shader asked for it again: the drop cost a remake and an upload).
  // The cause by address of the textures dropped lately (counted when made again, then forgotten).
  // Those up to kDropReleased are counted as made again too (drop_line).
  enum DropCause : uint8_t {
    kDropLevels, kDropBudget, kDropUnmapped, kDropGivenAway, kDropReleased, kDropConsole, kDropTargetCopy, kDropCauses
  };
  static constexpr const char* kDropNames[kDropCauses] = {"a larger level held", "the budget", "the budget, copy no longer held",
                                                         "the game unmapped its memory", "the game released its memory",
                                                         "console resource gone", "target copies"};
  uint64_t drops_by[kDropCauses] = {}, refaults_by[kDropCauses] = {};
  struct Gone {
    uint64_t tick = 0;
    uint8_t cause = 0;
  };
  std::unordered_map<uint64_t, Gone> gone_at;
  void note_gone(uint64_t address, uint8_t cause);
  void note_made(uint64_t address);
  std::string drop_line() const;
  // The host textures the images' views view, by the image's srv slot (textures the GPU writes;
  // bindings_forget_host).
  std::map<uint32_t, ID3D12Resource*> host_views;
  uint64_t frames = 0, evictions = 0;
  uint64_t budget_drops = 0, budget_refusals = 0;  // the card's room (add_texture, look_at_room)
  // T#s over memory the title holds none of, not made (add_texture: no copy of nothing), and
  // the bytes their copies would have taken.
  uint64_t nothing_held = 0, nothing_held_bytes = 0;
  // Uploads over pages that live on the card (TitleMemory::CardHomes) read on the CPU all the
  // same (thick 3D textures, memory the page table does not show whole): each such page is
  // faulted back to RAM (memory-plan 2a; counted to know whether the GPU path should take them).
  uint64_t budget_drops_named = 0;  // of budget_drops, textures a title heap still named (none other was left)
  // Textures the game may have let go (its GPU pages changed under them: bindings_title_memory_gone),
  // by view, judged at each frame's end until they go or are found still held; how many went.
  std::unordered_set<uint32_t> gone_views;
  uint64_t gone_drops = 0, gone_bytes = 0;
  uint64_t released_bytes = 0;  // of the copies over memory the title released (drop_released)
  // Copies over memory the title released, kept (drop_released), by view, with the tick of the
  // release, oldest first; how many were kept, named again by a view (found, not made again), and
  // dropped unnamed after kReleasedKeepMs.
  struct ReleasedKept {
    uint32_t view;
    uint64_t event, tick;  // the release (Texture::released_event) and its GetTickCount64
  };
  std::deque<ReleasedKept> released_kept;
  uint64_t released_kept_count = 0, released_renamed = 0, released_expired = 0;
  uint64_t chunks_drained = 0;  // pool chunks the safety net set draining (look_at_room)
  uint64_t moved_textures = 0, moved_bytes = 0;  // textures in use moved out of them (move_textures)
  // Lists of those moves' copies, each with the fence after it (reused once the GPU is past it).
  struct MoveList {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t fence = 0;
  };
  std::vector<MoveList> move_lists;
  const void* recording = nullptr;  // the list being flushed into
  const void* readback_list = nullptr;

  bool start();
  bool make_device_objects();

  // A reattach, under the lock (no GpuUse scope open): every host object here was made on the
  // lost device and is let go. Textures are made again from title memory as shaders miss them
  // (their T#s come back through the misses, as at the start), samplers the same way, the table
  // at its next use; their view slots went with the GPU memory's heap (it forgets after us).
  void forget();
  // The first ready() after the reattach: the device objects again.
  void renew();

  // `fresh`: every byte is written before it is read (upload buffers): not zeroed
  // (CREATE_NOT_ZEROED). Zeroed, a 128 MiB upload buffer cost ~90 ms of an upkeep on the
  // submitting thread (run 1202-1200: "begin 92 ms" of 139; research vram-and-amd-features item 4).
  ComPtr<ID3D12Resource> buffer(uint64_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                                bool fresh = false);

  void add_sampler(const uint32_t w[4]);
  std::vector<std::pair<D3D12_SAMPLER_DESC, uint32_t>> sampler_slots;  // the host samplers made, by heap slot

  // Reads the misses the GPU queued last time: samplers are added; unknown images are counted.
  // The T#s shaders used that no texture was made for (they read zeros): how many times each was
  // seen missing. Every 5 s a census by kind (type, first mip, slices), with examples (the dark
  // world, 2026-12-02: arrays, cubes, 3D textures and views from a later mip were not made then).
  std::map<std::array<uint32_t, 8>, uint64_t> not_made;
  uint64_t not_made_logged_at = 0;
  int not_made_lines = 0;
  void report_not_made();

  void take_misses();

  // A texture the title described itself (it wrote the T# into memory, no view call of ours):
  // made from the descriptor's own fields.
  bool add_from_descriptor(const uint32_t words[8], std::unique_lock<std::mutex>* held = nullptr);

  // A texture's upload in three steps: begin_upload (under the lock: its upload buffer mapped),
  // fill_upload (its bytes read and detiled into that buffer: no shared state, so the
  // textures of an upkeep are filled in parallel), end_upload (under the lock: the copies recorded).
  struct Upload {
    Texture* t = nullptr;
    ComPtr<ID3D12Resource> up;
    uint8_t* p = nullptr;
    UINT subs = 0;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp;
    std::vector<UINT> rows;
    std::vector<UINT64> row_bytes;
    bool first = false;  // its texture's first upload (Texture::uploaded was false)
    bool gpu = false;   // read and detiled on the GPU, written into the texture by the upload program
    bool shared = false;  // in the upkeep's one upload buffer (fp's offsets): mapped and retired once, not by this upload
    std::vector<UINT> which;  // gpu: the subresources uploaded (those over the dirty range)
    // gpu, from memory the GPU does not see as the CPU does (not mapped, or a stale lazy-pool
    // copy): the CPU copies the subresources' bytes as they lie (`raw`: from the texture's start,
    // to the upkeep's upload buffer) and the upload program detiles them from there (`src`: each
    // subresource's offset in it). Before, the CPU detiled them element by element.
    bool staged = false;
    struct RawSpan {
      uint64_t from, to, size;
    };
    std::vector<RawSpan> raw;
    std::vector<uint64_t> src;
  };

  // gpu: its subresources over the dirty range (`which`, their footprints for their sizes), no
  // buffer of its own: the upload program writes them into the texture.
  // cpu_end: its footprints placed in the upkeep's one upload buffer from *cpu_end on (moved past
  // them), made and mapped once for all (a committed buffer an upload cost ~0.9 ms each: 559 ms of
  // one world upkeep for 647 textures, run 1202-0315).
  uint64_t lazy_ticks = 0;  // an upkeep's lazy-pool copies (CPU timing)
  // staged (with gpu): the raw bytes placed in the upkeep's upload buffer from *cpu_end on.
  bool begin_upload(Texture& t, Upload& u, bool gpu = false, uint64_t* cpu_end = nullptr, bool staged = false);

  static void fill_upload(Upload& u);

  void end_upload(ID3D12GraphicsCommandList* list, Upload& u);

  // AMERICAS_PROBE_R32=1 (diagnosis): a small R32_FLOAT texture's first mip as title memory holds
  // it when it is uploaded (the game's CPU-made occlusion depth pyramids are such textures): the
  // range of its values and how many are 0, logged for its first uploads. Linear layouts only.
  std::map<uint64_t, uint32_t> probed;
  void probe_r32(const Texture& t);

  // The uploads read on the GPU (Upload::gpu), recorded into the upkeep list: the upload program
  // detiles each subresource and writes it into the texture, through a view in its element's
  // unsigned format (texel_write_format) in a helper slot of the translated heap, given back once
  // the GPU is past the upkeep (Retired::views). `raw`: the upkeep's upload buffer, which the
  // staged ones read. False when the heap has not the slots: nothing recorded.
  bool record_gpu_uploads(ID3D12GraphicsCommandList* list, std::vector<Upload>& uploads, ID3D12Resource* raw);

  // Fills the uploads, several threads at once (the CPU's other cores were idle while one thread
  // detiled up to 64 MiB a submission, 100-230 ms in the world).
  static void fill_uploads(std::vector<Upload>& uploads);

  // A texture's memory changes only at an event of the title's (docs/notes/larp-comparison.md,
  // "Design: textures by the title's events"): what marks it is told as it happens
  // (notify_title_write, notify_storage_write, notify_texture_rewritten, a view made again in
  // add_texture), and its copy goes when the title releases or unmaps the memory. Nothing hashes or
  // watches a texture's memory.
  //
  // At a submission, under the lock: the CPU's writes into the lazy pool's views (their own write
  // watches, which keep the pool's card copies current) mark the textures over them too.
  std::vector<std::pair<uint64_t, uint64_t>> written_ranges;
  uint64_t levels_remade = 0;  // levels on demand: textures made again from a larger held level (grow_levels refused)
  uint64_t levels_grown = 0;   // and those given the larger levels in place (grow_levels)
  int cpu_writes_told = 0;
  void take_cpu_writes();
  // Uploads by what marked them (kWhy*), logged every 5 s with the textures uploaded most.
  uint64_t why_uploads[kWhyCount] = {}, why_bytes[kWhyCount] = {};
  // And by the path they took: read on the GPU; copied as they lie by the CPU and detiled on the
  // GPU (memory the GPU sees through lazy-pool copies not refreshed, memory it does not see); or
  // detiled on the CPU (all uploads, thick 3D textures).
  enum : int { kPathGpu, kPathGpuLazy, kPathCpuOnly, kPathThick, kPathLazyCopy, kPathUnmapped, kPathCount };
  static constexpr const char* kPathNames[kPathCount] = {"on the GPU", "on the GPU (lazy-pool copies refreshed)", "on the CPU (all)",
                                                         "on the CPU (thick 3D)", "copied, detiled on the GPU (lazy-pool copy)",
                                                         "copied, detiled on the GPU (not mapped)"};
  uint64_t path_uploads[kPathCount] = {}, path_bytes[kPathCount] = {};
  // Textures whose upload began to wait for a slot to name them (Texture::unnamed), since the
  // last line: uploads not made while no program could read them.
  uint64_t unnamed_waits = 0, unnamed_bytes = 0;
  std::vector<uint32_t> named_again;  // (end_upkeep: native_views_named_again's, reused)
  uint64_t why_logged_at = 0;
  int why_lines = 0;
  void log_upload_reasons();

  // The uploads' own lists, run ahead of the title's in the same submission; each reused once
  // the GPU is past it.
  struct UploadList {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t fence = kPending;
  };
  std::vector<UploadList> upload_lists;

  // Resources the GPU is done with, released on a thread of their own: releasing a committed
  // resource takes ~0.2 ms in the driver, and the upkeep released thousands on the submitting
  // thread (reclaim 193-499 ms of a world upkeep, run 1202-0315).
  static void release_later(std::vector<ComPtr<ID3D12Resource>>&& dead);

  // Lets go of the buffers the GPU is done with; logs the ones waiting as they grow.
  void reclaim();

  // The upkeep list of a submission, open (begin_upkeep), then filled and closed (end_upkeep):
  // the page table's changes go in between, under the GPU memory's lock and not ours.
  ID3D12GraphicsCommandList* begin_upkeep();

  ID3D12CommandList* end_upkeep(ID3D12GraphicsCommandList* list);

  // The title writes noted since the last upkeep (notify_title_write): the textures there are
  // uploaded again. Textures sorted by address are searched for each write.
  // Writes the GPU makes (live: its copies, page mappings) are noted when recorded, before the
  // GPU has run them; uploaded at once, a texture was read before the write and again after it
  // (3-4 uploads a texture while the world loads). They are applied at the upkeep after next,
  // whose submission follows the one that runs them.
  std::vector<TitleWrite> held_gpu_writes;
  void apply_title_writes();

  // The table, made or grown to hold `bytes` (lists bind it as they record, so it exists from
  // the first). An outgrown one is kept and emptied (flush).
  bool ensure_table(uint64_t bytes);

  // The table's upkeep, recorded into `list` (the upkeep ahead of a submission; tests call it on
  // their own lists): the misses' readback, then the table when it changed (one version more).
  // The readback comes first, whether or not the table changes: there is one upkeep a submission
  // and the table changes at nearly every one while the game loads, so read only when it did not,
  // the misses were never read and the textures shaders asked for (the UI's text) never made.
  void flush(ID3D12GraphicsCommandList* list);

  // The misses the GPU queued so far go to the readback buffer; with `reset`, the count starts
  // again at 0 (a table upload after it starts it again anyway).
  void read_misses(ID3D12GraphicsCommandList* list, bool reset);
};

Bindings& bindings();
// The bindings, started (or made again after a reattach); null when they cannot be used.
Bindings* ready();

}  // namespace binding
}  // namespace am::rt::d3d12x

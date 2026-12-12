// The title textures' tile pool: their video memory in shared heaps of 64 KiB tiles.
//
// AMD's driver gives every heap and committed resource 256 KiB at least and rounds it to 256 KiB
// (measured 2026-12-09, RX 9060 XT: a heap of one tile took 256 KiB, a committed 64 KiB BC1 texture
// 256 KiB, a committed 1408 KiB one 1536 KiB). With a heap of its own for every reserved texture's
// levels and a committed resource for every other texture, that was about 83 KiB a texture the
// ledger did not see (run 55: 2.0 GiB of video memory "not in the ledger" at 51,775 textures,
// growing with them, 3.4 GiB at the end). Placed side by side in one heap, or mapped from one, a
// texture takes exactly its tiles (the same measurement: 64.0 KiB for the 64 KiB texture).
//
// A pool chunk is a heap of kChunkTiles tiles (a granule, not a limit: chunks are made as textures
// need them, a texture larger than one gets a chunk of its own size, and a chunk whose tiles are
// all free again is let go). A texture's tiles go back when its resource is destroyed (the holder
// is the resource's private data, so after the GPU is past it, as every texture release is).
//
// The pool grows only within the textures' limit (texture_room, docs/notes/video-memory.md): its
// free tiles are video memory the card counts as ours, which nothing but a texture can use. A
// reserved texture takes tiles from any chunks (run 91: with every texture's tiles from one chunk,
// the pool grew while 400+ MiB of it were free in pieces no chunk had enough of).
#include "runtime/d3d12x/bindings_internal.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>

namespace am::rt::d3d12x {
namespace binding {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
constexpr uint32_t kChunkTiles = 1024;  // 64 MiB: the driver's 256 KiB granule is 0.4% of it

struct Chunk {
  ComPtr<ID3D12Heap> heap;
  uint32_t tiles = 0;
  uint32_t free_tiles = 0;
  std::map<uint32_t, uint32_t> free;  // first tile -> count, runs merged
  bool attached = true;               // in the pool's list (false: a lost device's, going with its textures)
  bool draining = false;              // to be given back whole (pool_drain): takes tiles last
};

struct Pool {
  std::mutex lock;
  std::vector<std::shared_ptr<Chunk>> chunks;
  const ID3D12Device* device = nullptr;
  uint64_t free_bytes = 0;  // free tiles in attached chunks
  uint64_t chunks_made = 0, chunks_let_go = 0;
  uint64_t no_room = 0;  // takes refused: the pool could not grow within the textures' limit
  // One grower at a time (taken without `lock`): the room each finds counts the chunks made before
  // it. Textures are made on every core; without it each would find the same room and make a chunk.
  std::mutex grow_lock;
};

Pool& pool() {
  static Pool* const p = new Pool;
  return *p;
}

// Under the pool's lock: `count` tiles from `first` free again in `c`.
void give_back(Chunk& c, uint32_t first, uint32_t count) {
  auto next = c.free.lower_bound(first);
  if (next != c.free.begin()) {
    auto prev = std::prev(next);
    if (prev->first + prev->second == first) {
      first = prev->first;
      count += prev->second;
      c.free.erase(prev);
    }
  }
  if (next != c.free.end() && first + count == next->first) {
    count += next->second;
    c.free.erase(next);
  }
  c.free.emplace(first, count);
}

// Tiles taken from one chunk.
struct Taken {
  std::shared_ptr<Chunk> chunk;
  uint32_t first, count;
};

// The tiles a texture holds: given back when its resource lets its private data go.
class Holder final : public IUnknown {
 public:
  explicit Holder(std::vector<Taken> taken) : taken_(std::move(taken)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (!out) return E_POINTER;
    if (riid == __uuidof(IUnknown)) {
      *out = static_cast<IUnknown*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (!left) delete this;
    return left;
  }

 private:
  ~Holder() {
    Pool& p = pool();
    std::vector<std::shared_ptr<Chunk>> empty;  // let go after the lock
    {
      std::lock_guard g(p.lock);
      for (const Taken& t : taken_) {
        give_back(*t.chunk, t.first, t.count);
        t.chunk->free_tiles += t.count;
        if (t.chunk->attached) p.free_bytes += uint64_t{t.count} * kTile;
      }
      // A chunk all free again is let go, unless it is the pool's only chunk with room (the next
      // texture would make one again at once).
      for (const Taken& t : taken_) {
        Chunk& c = *t.chunk;
        if (!c.attached || c.free_tiles != c.tiles) continue;
        size_t with_room = 0;
        for (const auto& other : p.chunks) with_room += other->free_tiles > 0;
        if (with_room <= 1) continue;
        c.attached = false;
        p.free_bytes -= uint64_t{c.tiles} * kTile;
        std::erase(p.chunks, t.chunk);
        empty.push_back(t.chunk);
        ++p.chunks_let_go;
      }
    }
  }
  std::vector<Taken> taken_;
  std::atomic<ULONG> refs_{1};
};

// Under the pool's lock: `tiles` tiles from `c`, in one run (contiguous) or in as many as it takes
// (as many as it has when fewer: `got`).
uint32_t take_from(Chunk& c, uint32_t tiles, bool contiguous, std::vector<Taken>& taken, const std::shared_ptr<Chunk>& self) {
  if (contiguous) {
    for (auto it = c.free.begin(); it != c.free.end(); ++it) {
      if (it->second < tiles) continue;
      const uint32_t first = it->first, left = it->second - tiles;
      c.free.erase(it);
      if (left) c.free.emplace(first + tiles, left);
      taken.push_back({self, first, tiles});
      c.free_tiles -= tiles;
      return tiles;
    }
    return 0;
  }
  uint32_t got = 0;
  while (got < tiles && !c.free.empty()) {
    auto it = c.free.begin();
    const uint32_t first = it->first, n = std::min(tiles - got, it->second);
    const uint32_t left = it->second - n;
    c.free.erase(it);
    if (left) c.free.emplace(first + n, left);
    taken.push_back({self, first, n});
    got += n;
  }
  c.free_tiles -= got;
  return got;
}

// Under the pool's lock: `tiles` tiles, or none when the pool has not that many (in one run of one
// chunk when `contiguous`). Fullest chunks first: the emptier ones drain and are let go. Chunks
// draining (pool_drain) only when `draining`: pool_take asks them last, before growing.
bool take(Pool& p, uint32_t tiles, bool contiguous, std::vector<Taken>& taken, bool draining) {
  if (contiguous) {
    std::shared_ptr<Chunk> best;
    for (const auto& c : p.chunks) {
      if (c->draining && !draining) continue;
      if (c->free_tiles < tiles || (best && c->free_tiles >= best->free_tiles)) continue;
      bool fits = false;
      for (const auto& [first, count] : c->free) fits = fits || count >= tiles;
      if (fits) best = c;
    }
    if (!best || !take_from(*best, tiles, true, taken, best)) return false;
  } else {
    if (p.free_bytes < uint64_t{tiles} * kTile) return false;
    std::vector<std::shared_ptr<Chunk>> order;
    uint64_t room = 0;
    for (const auto& c : p.chunks) {
      if (!c->free_tiles || (c->draining && !draining)) continue;
      order.push_back(c);
      room += c->free_tiles;
    }
    if (room < tiles) return false;
    std::sort(order.begin(), order.end(), [](const auto& x, const auto& y) { return x->free_tiles < y->free_tiles; });
    uint32_t got = 0;
    for (const auto& c : order) {
      if (got == tiles) break;
      got += take_from(*c, tiles - got, false, taken, c);
    }
  }
  p.free_bytes -= uint64_t{tiles} * kTile;
  return true;
}

}  // namespace

ComPtr<IUnknown> pool_take(ID3D12Device* device, uint32_t tiles, bool contiguous, PoolGrow grow, std::vector<PoolRun>& runs) {
  runs.clear();
  if (!device || !tiles) return nullptr;
  Pool& p = pool();
  std::vector<Taken> taken;
  std::unique_lock<std::mutex> growing;
  // 0: as the pool is; 1: again as the one grower (another may have grown it meanwhile), and
  // growing it when it still lacks the tiles; 2: from what was grown.
  for (int attempt = 0; attempt < 3; ++attempt) {
    uint32_t short_by = tiles;  // what the pool lacks
    {
      std::lock_guard g(p.lock);
      if (p.device != device) {  // a new device: the old chunks go with their textures
        for (auto& c : p.chunks) c->attached = false;
        p.chunks.clear();
        p.free_bytes = 0;
        p.device = device;
      }
      if (take(p, tiles, contiguous, taken, false) || (grow != PoolGrow::kMove && take(p, tiles, contiguous, taken, true))) {
        for (const Taken& t : taken) runs.push_back({t.chunk->heap.Get(), t.first, t.count});
        ComPtr<IUnknown> holder;
        holder.Attach(new Holder(std::move(taken)));  // (its one reference, taken over)
        return holder;
      }
      if (!contiguous) short_by = tiles - static_cast<uint32_t>(p.free_bytes / kTile);
    }
    if (attempt == 2 || grow == PoolGrow::kNo || grow == PoolGrow::kMove) break;
    if (attempt == 0) {
      growing = std::unique_lock<std::mutex>(p.grow_lock);
      continue;
    }
    // None fits: a chunk, within the textures' limit, made with the lock let go (CreateHeap takes
    // milliseconds; textures are made on every core). kChunkTiles, or what is asked when that is
    // more; when less room is left, the room left in whole 256 KiB granules (AMD's unit, see
    // above), if that still holds what the pool lacks.
    const TextureRoom room = texture_room();
    const uint64_t left = room.limit ? (grow == PoolGrow::kUrgent ? room.urgent_left() : room.left()) : UINT64_MAX;
    constexpr uint32_t kGranuleTiles = 4;
    uint32_t chunk_tiles = std::max(short_by, kChunkTiles);
    if (uint64_t{chunk_tiles} * kTile > left) chunk_tiles = static_cast<uint32_t>(left / kTile / kGranuleTiles * kGranuleTiles);
    if (chunk_tiles < short_by) {
      std::lock_guard g(p.lock);
      ++p.no_room;
      return nullptr;
    }
    auto c = std::make_shared<Chunk>();
    c->tiles = chunk_tiles;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = uint64_t{c->tiles} * kTile;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&c->heap)))) return nullptr;
    c->heap->SetName(L"texture tile pool chunk");
    ledger_track(MemoryKind::Texture, c->heap.Get(), hd.SizeInBytes, 0, "the texture tile pool");
    c->free_tiles = c->tiles;
    c->free.emplace(0u, c->tiles);
    std::lock_guard g(p.lock);
    if (p.device != device) return nullptr;
    p.chunks.push_back(std::move(c));
    p.free_bytes += hd.SizeInBytes;
    ++p.chunks_made;
  }
  return nullptr;
}

uint64_t pool_free_bytes() {
  Pool& p = pool();
  std::lock_guard g(p.lock);
  return p.free_bytes;
}

std::vector<PoolChunk> pool_chunks() {
  Pool& p = pool();
  std::lock_guard g(p.lock);
  std::vector<PoolChunk> out;
  out.reserve(p.chunks.size());
  for (const auto& c : p.chunks) out.push_back({c->heap.Get(), uint64_t{c->tiles} * kTile, uint64_t{c->free_tiles} * kTile, c->draining});
  return out;
}

void pool_drain(const std::vector<const void*>& heaps) {
  Pool& p = pool();
  std::lock_guard g(p.lock);
  for (const auto& c : p.chunks) {
    if (std::find(heaps.begin(), heaps.end(), static_cast<const void*>(c->heap.Get())) != heaps.end()) c->draining = true;
  }
}

std::string pool_line() {
  Pool& p = pool();
  std::lock_guard g(p.lock);
  uint64_t bytes = 0;
  size_t draining = 0;
  for (const auto& c : p.chunks) {
    bytes += uint64_t{c->tiles} * kTile;
    draining += c->draining;
  }
  return "texture tile pool " + std::to_string(p.chunks.size()) + " chunks (" + format_bytes(bytes) + ", " + format_bytes(p.free_bytes) +
         " free; " + std::to_string(draining) + " draining; " + std::to_string(p.chunks_made) + " made so far, " + std::to_string(p.chunks_let_go) + " let go; " +
         std::to_string(p.no_room) + " takes found no room to grow)";
}

}  // namespace binding
}  // namespace am::rt::d3d12x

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
#include "runtime/d3d12x/bindings_internal.h"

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
};

struct Pool {
  std::mutex lock;
  std::vector<std::shared_ptr<Chunk>> chunks;
  const ID3D12Device* device = nullptr;
  uint64_t free_bytes = 0;  // free tiles in attached chunks
  uint64_t chunks_made = 0;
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

// The tiles a texture holds: given back when its resource lets its private data go.
class Holder final : public IUnknown {
 public:
  Holder(std::shared_ptr<Chunk> chunk, std::vector<PoolRun> runs) : chunk_(std::move(chunk)), runs_(std::move(runs)) {}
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
    std::shared_ptr<Chunk> empty;  // let go after the lock
    {
      std::lock_guard g(p.lock);
      uint32_t returned = 0;
      for (const PoolRun& r : runs_) {
        give_back(*chunk_, r.first, r.count);
        returned += r.count;
      }
      chunk_->free_tiles += returned;
      if (chunk_->attached) p.free_bytes += uint64_t{returned} * kTile;
      // All free again: let go, unless it is the pool's only chunk with room (the next texture
      // would make one again at once).
      if (chunk_->attached && chunk_->free_tiles == chunk_->tiles) {
        size_t with_room = 0;
        for (const auto& c : p.chunks) with_room += c->free_tiles > 0;
        if (with_room > 1) {
          chunk_->attached = false;
          p.free_bytes -= uint64_t{chunk_->tiles} * kTile;
          std::erase(p.chunks, chunk_);
          empty = std::move(chunk_);
        }
      }
    }
  }
  std::shared_ptr<Chunk> chunk_;
  std::vector<PoolRun> runs_;
  std::atomic<ULONG> refs_{1};
};

// Under the pool's lock: `tiles` tiles from `c`, in one run (contiguous) or in as many as it takes.
bool take_from(Chunk& c, uint32_t tiles, bool contiguous, std::vector<PoolRun>& runs) {
  if (c.free_tiles < tiles) return false;
  if (contiguous) {
    for (auto it = c.free.begin(); it != c.free.end(); ++it) {
      if (it->second < tiles) continue;
      const uint32_t first = it->first, left = it->second - tiles;
      c.free.erase(it);
      if (left) c.free.emplace(first + tiles, left);
      runs.push_back({first, tiles});
      c.free_tiles -= tiles;
      return true;
    }
    return false;
  }
  uint32_t need = tiles;
  while (need) {
    auto it = c.free.begin();
    const uint32_t first = it->first, n = std::min(need, it->second);
    const uint32_t left = it->second - n;
    c.free.erase(it);
    if (left) c.free.emplace(first + n, left);
    runs.push_back({first, n});
    need -= n;
  }
  c.free_tiles -= tiles;
  return true;
}

}  // namespace

ComPtr<IUnknown> pool_take(ID3D12Device* device, uint32_t tiles, bool contiguous, ID3D12Heap** heap, std::vector<PoolRun>& runs) {
  runs.clear();
  *heap = nullptr;
  if (!device || !tiles) return nullptr;
  Pool& p = pool();
  for (int attempt = 0; attempt < 2; ++attempt) {
    {
      std::lock_guard g(p.lock);
      if (p.device != device) {  // a new device: the old chunks go with their textures
        for (auto& c : p.chunks) c->attached = false;
        p.chunks.clear();
        p.free_bytes = 0;
        p.device = device;
      }
      // Fullest first that fits: the emptier ones drain and are let go.
      std::shared_ptr<Chunk> best;
      for (const auto& c : p.chunks) {
        if (c->free_tiles < tiles || (best && c->free_tiles >= best->free_tiles)) continue;
        if (contiguous) {
          bool fits = false;
          for (const auto& [first, count] : c->free) fits = fits || count >= tiles;
          if (!fits) continue;
        }
        best = c;
      }
      if (best && take_from(*best, tiles, contiguous, runs)) {
        p.free_bytes -= uint64_t{tiles} * kTile;
        *heap = best->heap.Get();
        ComPtr<IUnknown> holder;
        holder.Attach(new Holder(best, runs));  // (its one reference, taken over)
        return holder;
      }
    }
    if (attempt) break;
    // None fits: a chunk made with the lock let go (CreateHeap takes milliseconds; textures are
    // made on every core).
    auto c = std::make_shared<Chunk>();
    c->tiles = std::max(tiles, kChunkTiles);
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

std::string pool_line() {
  Pool& p = pool();
  std::lock_guard g(p.lock);
  uint64_t bytes = 0;
  for (const auto& c : p.chunks) bytes += uint64_t{c->tiles} * kTile;
  return "texture tile pool " + std::to_string(p.chunks.size()) + " chunks (" + format_bytes(bytes) + ", " + format_bytes(p.free_bytes) +
         " free; " + std::to_string(p.chunks_made) + " made so far)";
}

}  // namespace binding
}  // namespace am::rt::d3d12x

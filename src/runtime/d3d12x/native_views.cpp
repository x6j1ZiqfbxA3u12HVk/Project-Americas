#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/commands.h"
#include "core/tally.h"
#include "runtime/d3d12x/cpu_timing.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/constant_ring.h"

#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <iterator>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <execution>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/descriptor_marks.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/ray_tracing.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/present/removal_watch.h"
#include "runtime/process.h"
#include "shader/lift.h"

namespace am::rt::d3d12x {

namespace binding {
uint64_t checksum_of(uint64_t address, uint64_t size);  // texture_watch.cpp: the bytes the GPU sees (0: unreadable)
}

namespace {

using Microsoft::WRL::ComPtr;

// QueryPerformanceCounter's ticks (cpu_timing_start's).
uint64_t cpu_ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<uint64_t>(t.QuadPart);
}

uint64_t ticks_per_second() {
  static const uint64_t f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return static_cast<uint64_t>(q.QuadPart);
  }();
  return f;
}

// Per texture view, the host slots holding a copy of it (Slot::source): kept at every change of
// a slot's source (set_source), read apart from the native lock (native_view_refs).
// In blocks of 65536 made at a view's first count: the title's views are numbered past the translated
// heap's slots, as many as the title's textures need (gpu_memory.cpp, allocate_lifted_view).
constexpr uint32_t kRefBlock = 1u << 16;
std::atomic<std::atomic<uint32_t>*> g_view_refs[(uint64_t{1} << 32) / kRefBlock];

// Per texture view, its generation: one on each time its number is released (take_released).
std::atomic<std::atomic<uint32_t>*> g_view_gens[(uint64_t{1} << 32) / kRefBlock];

std::atomic<uint32_t>* view_block_entry(std::atomic<std::atomic<uint32_t>*>* blocks, uint32_t view, bool make) {
  std::atomic<std::atomic<uint32_t>*>& block = blocks[view / kRefBlock];
  std::atomic<uint32_t>* p = block.load(std::memory_order_acquire);
  if (!p && make) {
    auto* fresh = new std::atomic<uint32_t>[kRefBlock]();
    if (block.compare_exchange_strong(p, fresh, std::memory_order_acq_rel)) p = fresh;
    else delete[] fresh;  // another thread made it: `p` is theirs
  }
  return p ? &p[view % kRefBlock] : nullptr;
}

// Per shadow index, its generation: one on each time the index is freed (shadow_free).
std::atomic<std::atomic<uint32_t>*> g_shadow_gens[(uint64_t{1} << 32) / kRefBlock];
uint32_t shadow_gen(uint32_t shadow) {  // Slot::shadow (index + 1)
  const std::atomic<uint32_t>* g = view_block_entry(g_shadow_gens, shadow, false);
  return g ? g->load(std::memory_order_acquire) : 0;
}

uint32_t view_gen(uint32_t view) {
  const std::atomic<uint32_t>* g = view_block_entry(g_view_gens, view, false);
  return g ? g->load(std::memory_order_acquire) : 0;
}

// Views whose count of naming slots went from 0 to 1 since the upkeep last took them (a bit each,
// in blocks made on demand as view_refs' are): the upkeep lists their textures again when they wait
// changed but unnamed (bindings.cpp end_upkeep), so it does not walk every such texture each time.
constexpr uint32_t kNamedBlock = 1u << 16;  // views a block
std::atomic<std::atomic<uint64_t>*> g_named[(uint64_t{1} << 32) / kNamedBlock];
std::atomic<uint32_t> g_named_blocks{0};  // the highest block made + 1
std::atomic<bool> g_named_any{false};

void note_named(uint32_t view) {
  const uint32_t b = view / kNamedBlock;
  std::atomic<std::atomic<uint64_t>*>& block = g_named[b];
  std::atomic<uint64_t>* p = block.load(std::memory_order_acquire);
  if (!p) {
    auto* fresh = new std::atomic<uint64_t>[kNamedBlock / 64]();
    if (block.compare_exchange_strong(p, fresh, std::memory_order_acq_rel)) p = fresh;
    else delete[] fresh;
    uint32_t top = g_named_blocks.load(std::memory_order_relaxed);
    while (top < b + 1 && !g_named_blocks.compare_exchange_weak(top, b + 1, std::memory_order_acq_rel)) {
    }
  }
  const uint32_t in = view % kNamedBlock;
  p[in / 64].fetch_or(uint64_t{1} << (in % 64), std::memory_order_release);
  g_named_any.store(true, std::memory_order_release);
}

std::atomic<uint32_t>* view_refs(uint32_t view, bool make) {
  std::atomic<std::atomic<uint32_t>*>& block = g_view_refs[view / kRefBlock];
  std::atomic<uint32_t>* p = block.load(std::memory_order_acquire);
  if (!p && make) {
    auto* fresh = new std::atomic<uint32_t>[kRefBlock]();
    if (block.compare_exchange_strong(p, fresh, std::memory_order_acq_rel)) p = fresh;
    else delete[] fresh;  // another thread made it: `p` is theirs
  }
  return p ? &p[view % kRefBlock] : nullptr;
}

// views.cpp's record (the first 16 bytes of descriptors that hold no T# or V#): its magic and kinds.
constexpr uint32_t kRecordMagic = 0x56444D41;  // "AMDV"
constexpr uint16_t kRecordNull = 0, kRecordSampler = 6, kRecordStructure = 7;

bool read_title(uint64_t at, void* to, size_t size) {
  __try {
    std::memcpy(to, reinterpret_cast<const void*>(at), size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(to, 0, size);
    return false;
  }
}

struct BufferView {
  uint64_t address = 0, bytes = 0;
  uint32_t kind = 0, format = 0, stride = 0;
  bool raw = false;
  // A typed SRV's component mapping (a title V#'s selects: make_title_typed); views of ours the default.
  uint32_t mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
};

struct BufferKey {  // a shadow's view (Native::shadow_index)
  uint64_t address, bytes;
  uint32_t kind, format, stride, raw;
  bool operator==(const BufferKey&) const = default;
};
struct BufferKeyHash {
  size_t operator()(const BufferKey& k) const {
    uint64_t h = k.address * 0x9E3779B97F4A7C15ull ^ k.bytes;
    h = h * 0xBF58476D1CE4E5B9ull ^ (uint64_t{k.kind} << 48 | uint64_t{k.format} << 32 | uint64_t{k.stride} << 8 | k.raw);
    return static_cast<size_t>(h ^ (h >> 31));
  }
};

// A buffer view of ours in a title descriptor's words (native_note_buffer): the V#'s address
// (words 0-1), then kNativeTag, the size (word 5, and bits 0-7 of word 6), the kind (bits 8-9),
// raw (bit 10), the format (bits 16-31) and the stride (word 7). The descriptor is the whole view,
// as the console's is: copied anywhere, it names the same view.
constexpr uint64_t kBufferBytesLimit = uint64_t{1} << 40;

bool buffer_of(const uint32_t* w, BufferView* out) {
  if (w[4] != kNativeTag) return false;
  BufferView b;
  b.address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
  b.bytes = w[5] | (uint64_t{w[6] & 0xFFu} << 32);
  b.kind = (w[6] >> 8) & 3u;
  b.raw = ((w[6] >> 10) & 1u) != 0;
  b.format = w[6] >> 16;
  b.stride = w[7];
  *out = b;
  return true;
}

using TKey = std::array<uint32_t, 8>;
// FNV over the words, then mixed down: a multiply carries bits only upward, so without the mix the
// hash's low bits (the buckets the maps take) came from the words' low bits alone, and T#s told
// apart by their high bits (their addresses) shared buckets: the images lookup's key compares were
// 2.8% of the CPU's running samples in the stress flight (run 1218-0452).
struct TKeyHash {
  size_t operator()(const TKey& k) const {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t w : k) h = (h ^ w) * 0x100000001B3ull;
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return static_cast<size_t>(h);
  }
};

// How a host heap's slot was made (the title words it was made from: HostHeap::shadow).
// Atomic: binds make slots with the native lock shared (native_make_tables), each slot under its
// stripe lock, while other binds look at them.
struct Slot {
  std::atomic<uint32_t> made;    // 0: not made (or made null since); else the range type it was made as + 1
  std::atomic<uint32_t> source;  // the texture view it was copied from (allocate_view_slot's number); 0: none
  // The view's generation when it was copied (view_gen): a view released and its number given to
  // another texture since is a generation on, and the slot then holds a view of a texture gone (a
  // fill's slot is in no users list: copy_slot): not made for any bind that reads it (made_for).
  std::atomic<uint32_t> source_gen;
  std::atomic<uint32_t> shadow_gen;  // the same for its shadow (shadow_gen: one on at each shadow_free)
  std::atomic<uint32_t> shadow;  // the shadow (Native::shadows) its buffer view was made on + 1; 0: none
  // The null view the host slot holds: its range type + 1 (a sampler heap's: the sampler type +
  // 1); 0: a view. A slot made null again as the same null is not written again (make_null): the
  // title rewrites constants among its descriptors every frame (run 54: 60% of the slots scans
  // made were such words, made null each time).
  std::atomic<uint32_t> null;
  // The range type a bind read it as since its last make, + 1 (0: none): a bind finding it made as
  // another type, or not made, leaves it to the maker or the scan, which make it so (scan_type;
  // descriptor-fills.md, "The binds leave their slots to the maker"). Cleared by every make.
  std::atomic<uint32_t> want;
};

struct HostHeap {
  uint64_t address = 0;
  uint32_t count = 0, type = 0;  // the title heap's descriptors and D3D12_DESCRIPTOR_HEAP_TYPE
  // The host heap's descriptors: the title's count, or D3D12's documented size where the driver
  // refused that (1,000,000 views, 2,048 samplers); slots past it are counted, never made.
  uint32_t host_count = 0;
  uint32_t size = 32;            // bytes per title descriptor
  // The title's heap is shader-visible (a host heap the GPU reads behind it, and the twin) or
  // CPU-only (the twin alone): the PC's pair, views made in a CPU-only heap and copied into the
  // shader-visible one (descriptor-fills.md, "The PC build's way").
  bool visible = true;
  ComPtr<ID3D12DescriptorHeap> heap;  // shader-visible (visible heaps only)
  // CPU-only, the title's count of slots: where every view is written (cpu), then copied into
  // `heap` (publish); the source of copies into other slots (a shader-visible heap cannot be one).
  ComPtr<ID3D12DescriptorHeap> twin;
  SIZE_T twin_start = 0, shown_start = 0;
  uint32_t generation = 0;  // the device it was made on (present::gpu_generation)
  uint64_t serial = 0;      // never reused (a heap's address is): a scan's heap still the one it compared
  bool failed = false;
  // Its slots the title's stores mark as written (descriptor_marks.h): scans take the marks and
  // compare it once a second; a heap not marked is compared at each scan.
  bool marked = false;
  // Compared whole at the next scan: its shadow new (made or made again after a reattach), slots
  // written before it marked and taken meanwhile.
  bool compare_all = true;
  UINT step = 0;
  std::unique_ptr<Slot[]> slots;
  // The title's words each slot was made from, slot after slot as in the title's heap (`size`
  // bytes each; zeros for a slot not made), so a scan compares whole pages of the two at once.
  // Shared: a scan compares on its own references with the native lock let go (a reattach makes
  // new ones meanwhile).
  std::shared_ptr<uint32_t[]> shadow;
  // A scan's slots found changed, each chunk in its own part (host_count entries).
  std::shared_ptr<uint32_t[]> found;
  uint32_t* words(uint32_t i) const { return shadow.get() + size_t{i} * (size / 4); }
  // Where slot i's view is written: the twin.
  D3D12_CPU_DESCRIPTOR_HANDLE cpu(uint32_t i) const { return {twin_start + SIZE_T{i} * step}; }
  // Slot i in the shader-visible heap.
  D3D12_CPU_DESCRIPTOR_HANDLE shown(uint32_t i) const { return {shown_start + SIZE_T{i} * step}; }
  // Made on the current device's (generation checked apart).
  bool live() const { return visible ? heap != nullptr : twin != nullptr; }
};

// Counts since the start (the frame summary's native line).
enum Count {
  kMadeTextureSrv, kMadeTextureUav, kMadeBufferSrv, kMadeBufferUav, kMadeCbv, kMadeSampler, kMadeNull, kUnchanged,
  kTextureMissing, kTextureOnCbv, kBufferUnreachable, kRawMisaligned, kStructuredMisaligned, kTypedMisaligned,
  kCbvMisaligned, kCbvShort, kBufferPlain, kRecordView, kSamplerUnknown, kSamplerOther, kTableOutside, kTableUnset, kUnbounded,
  kUnreadable, kHeapFailed, kPastHostHeap, kTitleBuffer, kBufferEmpty, kShadowed, kCbvUpperWords, kPlaced, kBufferUnderElement, kStrideOverHost,
  kTypedClamped, kNoImage2D, kNoImage3D, kNoImageCube, kNoImageArray, kNoImageOther, kTextureDeferred, kNotTexture, kNullKept,
  kMadeStructure, kStructureLater, kTypedTitle, kTypedNoFormat, kTypedStride, kTypedUavSelects, kTypedUavFormat, kTypedOfUntyped,
  kTypedNotBuffer, kByteOffset, kByteOffsetRefused, kRawCbv, kNoTextureWords, kCounts
};
constexpr const char* kCountNames[kCounts] = {
    "texture SRVs", "texture UAVs", "buffer SRVs", "buffer UAVs", "CBVs", "samplers", "null", "unchanged",
    "texture without a host view", "texture in a CBV range", "buffer not reachable", "raw view misaligned",
    "structured view misaligned", "typed view misaligned", "CBV misaligned", "CBV under 256 bytes", "buffer view of no kind",
    "record without a view", "sampler unknown", "not a sampler", "table outside the heaps", "table not set", "unbounded range",
    "unreadable slot", "host heap not made", "slot past the host heap", "buffer descriptors the title wrote (counted again as made)",
    "buffer of no bytes",
    "buffer views made on an aligned copy (offset off their element or 256 bytes)",
    "CBV slots read as the V# of their first 16 bytes (other words after it)",
    "structured views made on a buffer placed over their memory where their first element starts (in place, not a copy)",
    "buffer of fewer bytes than one element (read as nothing: null)",
    "structured view of a stride over D3D12's 2048 bytes (null)",
    "typed view of over 2^27 elements (D3D12's most: the first 2^27 made)",
    "T#s asked of the bindings that made no view: 2D", "3D", "cube", "2D array", "other types",
    "texture slots made after the scan let the lock go (their views asked of the bindings meanwhile)",
    "words of no texture kind the host makes (not 2D, 3D, cube or 2D array: null, the bindings not asked)",
    "null kept (the slot held that null view already: not written again)",
    "ray-tracing structure SRVs",
    "ray-tracing structure SRVs made null until the host's empty structure is built (made again then)",
    "typed buffer views made from the title's V#s in their format",
    "typed buffer slots whose V# format D3D12 has no typed format of (null)",
    "typed buffer V#s whose stride is not their format's element (the console steps by the stride; made by the element)",
    "typed buffer UAVs whose V# selects are not the format's own (a UAV has no mapping: unswizzled)",
    "typed buffer UAVs of a format D3D12 takes no typed UAV of (null)",
    "typed buffer slots holding a raw or structured view of ours (made as it was)",
    "typed buffer slots holding no buffer descriptor (null)",
    "buffer views placed by byte offset (off their element, on the title's memory in place: no copy)",
    "buffer views by byte offset the runtime refused (made as before)",
    "table CBVs made as raw views (the lifted programs read them as raw buffers)",
    "words of a texture kind that describe no texture (no format, size or layer count one has: null, the bindings not asked)"};

// (Native holds cache-line-aligned stripes, so it is padded too: the point, not a fault.)
#pragma warning(disable : 4324)
struct Native {
  // Shared by binds (native_make_tables), by a scan's compare and making, and by the shadows'
  // copies (native_record_shadows); alone where heaps are made or let go, released views taken,
  // shadows given back. Who makes slots with it shared (a bind finding slots made as another range
  // type than its tables read, or never made; a scan, the slots the title wrote) makes each under
  // its stripe lock (stripe_of), the caches below (images, no_image, image_keys, copies, the
  // shadows, pending) under cache_lock. Under the lock alone, the title's recording
  // threads waited there 40 us a bind (run 99: 9.6 s of their 13.2 s in binds in each 5 s), for
  // 8.2 million of the 8.3 million binds that made slots were of slots its descriptor rings had
  // handed to another kind of view (run 100).
  std::shared_mutex lock;
  static constexpr uint32_t kStripes = 512;
  // A slot's lock: an SRW lock on a cache line of its own. As std::mutex (80 bytes, packed) two
  // stripes shared a line, which every recording thread's lock and unlock took from the others
  // (run 1218-0726: 3% of the CPU's running samples in the fills' lock and unlock).
  struct alignas(64) Stripe {
    SRWLOCK l = SRWLOCK_INIT;
    void lock() { AcquireSRWLockExclusive(&l); }
    void unlock() { ReleaseSRWLockExclusive(&l); }
    bool try_lock() { return TryAcquireSRWLockExclusive(&l) != 0; }
  };
  Stripe stripes[kStripes];
  Stripe& stripe_of(const HostHeap& h, uint32_t slot) {
    const uint64_t k = (reinterpret_cast<uintptr_t>(&h) >> 4) ^ (uint64_t{slot} * 0x9E3779B1u);
    return stripes[(k ^ (k >> 17)) % kStripes];
  }
  // Alone wherever the caches change; shared where binds only read the shadows (refresh_shadows,
  // mark_bound) or find a shadow made already (make_shadowed, which notes its slot under the
  // shadow's users_lock): the title's recording threads waited for each other here, one at a time
  // (run 1216-0532's CPU sample: 2,731 samples of theirs in make_shadowed and refresh_shadows).
  std::shared_mutex cache_lock;
  std::mutex scan_lock;  // one scan at a time (a heap's `found` is the scan's between its compare and its making)
  uint64_t next_heap_serial = 1;
  std::atomic<uint64_t> buffer_views{0};  // buffer views the title made (native_note_buffer)
  std::vector<D3D12_SAMPLER_DESC> samplers = std::vector<D3D12_SAMPLER_DESC>(1);
  std::map<std::array<uint8_t, sizeof(D3D12_SAMPLER_DESC)>, uint32_t> sampler_index;
  std::map<uint64_t, std::unique_ptr<HostHeap>> heaps;  // by title address
  std::atomic<uint64_t> heaps_epoch{1};  // one on at each change of `heaps` (under the lock alone)
  struct Image {
    uint32_t views[3];  // the bindings' srv, alt and uav slots
    uint32_t flags;
  };
  std::unordered_map<TKey, Image, TKeyHash> images;
  // T#s the bindings made no views of (image_of), with when they may be asked again: run 10's
  // scans asked again for the same 1x1 3D and cube T#s (no texture is made of those yet) 711,884
  // times, each a search of every image and a try to make one, 346 s in all.
  std::unordered_map<TKey, uint64_t, TKeyHash> no_image;
  uint64_t no_image_swept = 0;  // no_image's size at its last sweep
  // Texture slots whose T# is in neither cache, while `defer` is set (under `lock`): the bindings
  // are asked for their views apart from `lock` (native_make_written), since asking takes the
  // bindings' lock and may make a texture. Under `lock` the title's recording threads waited on
  // each scan in turn while it did so (run 49: a third of their time; scans 2.7 s a frame, 1.5 s of
  // it in image_of, at the world's first frames, 7.5 s a frame). 0: asked at once; 1 (tables): the
  // slot left changed (its words zeroed) for the scan before the submission; 2 (scans, which pass
  // it to make_slot themselves): also noted in `pending` (under cache_lock), made once the views
  // are known.
  int defer = 0;
  struct Pending {
    HostHeap* heap;
    uint64_t address;  // the heap's title address (the heap may go while the lock is let go)
    uint32_t slot, type;
    TKey key;
  };
  std::vector<Pending> pending;
  // Each slot once in `pending` (its title address -> its place there): a slot noted again before
  // the scan takes them replaces its entry. Without it the background maker noted the same slots
  // again on each pass while nothing was submitted (the frame lab, frozen: run 1216-1301 grew it
  // past 2 GiB and ran out of memory).
  std::unordered_map<uint64_t, size_t> pending_at;
  std::unordered_map<uint32_t, std::vector<std::pair<HostHeap*, uint32_t>>> copies;  // translated slot -> host slots copied from it
  std::unordered_map<uint32_t, std::vector<TKey>> image_keys;                       // translated slot -> T#s cached with it
  // Buffer views D3D12 cannot place where the title's are (make_buffer): a structured view's
  // offset must be a multiple of its stride, a typed one's of its element, a raw one's of 16
  // bytes, a CBV's of 256; the console's V# takes any address. Made null, a view read zeros where
  // the console reads the title's bytes, and a program's loop whose count it held ran ~4 billion
  // times (count - 1, unsigned): the GPU hung (runs 11-17: mesh pipelines 971180d5 and deee80d5,
  // their counts in 1-element structured buffers of 2044 and 680 bytes). So such a view is made on
  // a "shadow": an aligned place in our own buffers holding a copy of the view's bytes, copied
  // before each submission whose lists bound it when those bytes changed (native_record_shadows).
  // Its size is the view's: reads past it give zeros, as the console's.
  struct Shadow {
    BufferKey key{};
    ID3D12Resource* src = nullptr;  // where the host sees the title's bytes (a window, the mirror)
    uint64_t src_offset = 0, bytes = 0;  // bytes: what is copied
    ComPtr<ID3D12Resource> own;          // a large one's own buffer
    int32_t cls = -1;                    // else its place: size class and slot there
    uint32_t place = 0;
    ID3D12Resource* dst = nullptr;
    uint64_t dst_offset = 0;
    uint64_t hash = 0;     // the title's bytes when last copied (checksum_of)
    // Set by binds under the lock shared too (native_make_tables), hence atomic.
    std::atomic<bool> copied{false};    // copied at least once
    std::atomic<bool> used{true};       // bound since the last copy check
    std::atomic<uint64_t> last_use{0};  // GetTickCount64
    uint32_t generation = 0;
    uint32_t kind = 0;    // ShadowKind
    uint64_t serial = 0;  // never reused (an index is): for the lists' refreshed sets (fresh)
    // Held by the allocators of the lists that used it (native_make_tables' `keep`), so its place
    // outlives them (ShadowGone::users).
    std::shared_ptr<void> users = std::make_shared<char>(char{0});
    std::vector<std::pair<HostHeap*, uint32_t>> slots;  // host slots made on it
    std::mutex users_lock;  // `slots`, where binds note theirs with cache_lock shared
  };
  uint64_t next_shadow_serial = 1;
  // Per host list being recorded, the shadows copied in it (native_make_tables with a list) and
  // when: a draw or dispatch reads a shadow as the title's bytes are when the GPU reaches it, as the
  // console reads them. Copied only before each submission, a shadow missed what the GPU wrote
  // meanwhile: the title copies its constants on the GPU (a staging ring into its buffers), and a
  // program read a constant buffer off 256 bytes from a copy made before that copy ran, a heap
  // index out of what the memory held before, and the GPU faulted (runs 29-32, 2026-12-08). Copied
  // once a list, a shadow missed what the list's own dispatches wrote before a later read: the
  // list's barriers (native_shadows_stale) start a new epoch, and a shadow copied in an earlier one
  // is copied again at its next read.
  // Only the thread recording the list touches its entry (D3D12: one at a time), so binds ask it
  // without a lock (list_shadows); fresh_lock guards the map, whose entries are never erased (a
  // list begun again clears its own; the host's lists are few and reused).
  struct ListShadows {
    uint32_t epoch = 0;                             // the list's barriers and memory copies so far
    // (shadow generation << 32 | index) -> the epoch it was last copied in
    std::unordered_map<uint64_t, uint32_t> copied;
  };
  std::mutex fresh_lock;  // taken inside `lock` where both are
  std::unordered_map<const ID3D12GraphicsCommandList*, ListShadows> fresh;
  Tally shadow_list_copies;
  Tally shadow_list_again;  // of those, copied again after a barrier in the same list
  std::vector<std::unique_ptr<Shadow>> shadows;  // by index (Slot::shadow - 1); null: free index
  std::vector<uint32_t> free_shadows;
  std::unordered_map<BufferKey, uint32_t, BufferKeyHash> shadow_index;
  // Size classes 1 KiB << k for k < kShadowClasses: chunks of our own buffers cut in places.
  static constexpr int kShadowClasses = 7;  // 1 KiB .. 64 KiB; larger ones get a buffer each
  struct ShadowClass {
    std::vector<ComPtr<ID3D12Resource>> chunks;
    uint32_t per_chunk = 0;
    std::vector<uint32_t> free;
  };
  ShadowClass shadow_classes[kShadowClasses];
  // Places and buffers given back, free once the GPU is past `fence`.
  // A place is free again once the GPU is past `fence` (the work submitted when it was given back)
  // and no list that used it holds it (`users`: its lists' allocators keep Shadow::users until the
  // GPU is past them). A list recorded but not yet submitted may still copy into it
  // (native_make_tables): with the fence alone, such a list's copy reached a shadow's own buffer
  // after it was let go and the GPU faulted (run 33); waiting for the lists held queues keep
  // (bindings_release_after_lists) missed lists still recording or closed and not yet submitted
  // (run 34, 2026-12-08).
  struct ShadowGone {
    uint64_t fence;  // 0: at once (a lost device's)
    int32_t cls;
    uint32_t place;
    ComPtr<ID3D12Resource> own;
    std::weak_ptr<void> users;
  };
  std::vector<ShadowGone> shadows_gone;
  uint32_t shadow_generation = 0;
  uint64_t shadow_bytes = 0, shadow_copies = 0, shadows_freed = 0;
  Tally shadow_copied_bytes;
  // By ShadowKind: views made on shadows, copies (both kinds of copy) and their bytes.
  Tally shadow_kind_views[5], shadow_kind_copies[5], shadow_kind_bytes[5];
  // CBV views off 256 bytes, by where their address is: in the title's constant ring (its base
  // and bytes: constant_ring.h) or elsewhere; and by the address's alignment (16 << k).
  Tally cbv_off_in_ring, cbv_off_elsewhere, cbv_off_align[4];
  std::atomic<uint32_t> cbv_off_samples{0}, cbv_off_samples_ring{0};
  Tally counts[kCounts];
  std::atomic<int> told[kCounts] = {};
  // Translated slots given back, taken under `lock` at the next call (their release runs under
  // the bindings' and GPU memory's locks, which `lock` is taken outside of).
  std::mutex released_lock;
  std::vector<uint32_t> released;
  // The scans before submissions (native_make_written): how many, the slots they made, their time
  // in all and the longest (microseconds; of it, waiting for the lock and comparing), chunks of a
  // heap they could not read.
  std::atomic<uint64_t> scans{0}, scan_made{0}, scan_us{0}, scan_longest_us{0}, scan_unreadable{0}, scan_wait_us{0}, scan_compare_us{0};
  // The descriptor maker's passes (make_written in the background): how many, the marked slots they
  // made, their time (microseconds).
  std::atomic<uint64_t> maker_passes{0}, maker_made{0}, maker_us{0};
  // Time in image_of (the bindings' views of a T#, the texture made from title memory if new),
  // scans and tables alike (microseconds); of it asks that found or made views and asks that made
  // none, and how many of each.
  std::atomic<uint64_t> image_us{0}, image_found_us{0}, image_none_us{0}, image_found{0}, image_none{0};
  // AMERICAS_CPU_TIMING: slots made (not unchanged) by what their words are (MakeKind), and the
  // time (ticks) in make_slot for each; of the buffer views' time, finding their host buffer
  // (host_buffer_at: the GPU memory's lock and its lookup) and D3D12's view calls.
  Tally make_count[10], make_ticks[10], lookup_ticks, view_call_ticks;
  // (census) Buffer views made null for want of a host buffer over their memory, by cause
  // (UnreachableCause) and range type (SRV, UAV, CBV); and the distinct committed-pool buffers among
  // them (address, bytes; their pages out of the pool's order), under unreachable_lock.
  std::atomic<uint64_t> unreachable[kUnreachableCauses][3] = {};
  std::mutex unreachable_lock;
  std::unordered_map<uint64_t, uint64_t> unreachable_pool;
  // Binds (native_make_tables) that only looked (every slot made as read, the lock shared) and
  // those that made slots or counted something (the lock alone).
  Tally binds_looked, binds_made, binds_shared;
  // Slots binds left to the maker (Slot::want): noted and marked, not made on the binding thread.
  Tally slots_left;
  // The title's fills (native_table_filled): fills, entries; entries copied from their record's
  // twin, of them after the record's slot was made (new or stale); made from their words: the
  // record of another class, the image's null record, a record in no host heap; fills of a
  // table whose host heap was not made (left to the marks).
  Tally fills, fill_entries, fill_kept, fill_copied, fill_record_made, fill_other_class, fill_image, fill_elsewhere, fill_unready;
  // The title's view calls made at the call (native_view_written), its copies (native_views_copied):
  // slots copied from the source's twin, made from their words.
  Tally view_calls, copies_copied, copies_made;
  mutable Tally slots_looked;  // slots the binds' looks read (tables_made)
  Tally retyped_same, retyped_new;  // (census) make_slot
  // (census) Of retyped_same, by the make types (was, now: kRange* 0-7) and whether the words were
  // a buffer view of ours (0), a title V# (1) or other (2): which readings of one slot disagree.
  std::atomic<uint64_t> retyped_pair[8][8][3] = {};
  // (census, run 100) Why a bind took the lock alone: the first thing tables_made found (a
  // MadeCause), and of the slots it found made as another range type than the table reads, the
  // type made by the type read (SRV, UAV, CBV, sampler).
  Tally bind_causes[8];
  mutable std::atomic<uint64_t> bind_retyped[4][4] = {};
  // The marked heap's slots the scans took from the marks, and those the checks (a compare once a
  // second) found written without a mark.
  std::atomic<uint64_t> scan_marked{0}, scan_unmarked{0}, scan_checks{0};
};

Native& native() {
  static Native* n = new Native;  // never destroyed: threads may still record at exit
  return *n;
}

void count(Count c) { native().counts[c].fetch_add(1, std::memory_order_relaxed); }
// The same, the first few logged with `what()` (text made only for those: built at every count,
// the texts of title V#s and missing T#s cost each scan's slots a string or two).
template <class What>
void count(Count c, What&& what) {
  Native& n = native();
  n.counts[c].fetch_add(1, std::memory_order_relaxed);
  if (n.told[c].load(std::memory_order_relaxed) < 6 && n.told[c].fetch_add(1, std::memory_order_relaxed) < 6) {
    const std::string text = what();
    logf("native: %s: %s", kCountNames[c], text.c_str());
  }
}

ID3D12Device* device() {
  present::HostGpu* gpu = present::host_gpu();
  return gpu ? gpu->device.Get() : nullptr;
}

// A null descriptor at `at` of a heap of `heap_type`, for range type `type` (views: an SRV, UAV or
// CBV; samplers: point, clamp).
void write_null(ID3D12Device* d, uint32_t heap_type, uint32_t type, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  if (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    D3D12_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    d->CreateSampler(&s, at);
    present::check_removed(d, "CreateSampler", [&] { return present::describe_sampler(s); });
    return;
  }
  if (type == kRangeTypedUav) {
    // A typed buffer's: a typed view of no buffer (reads 0, writes dropped).
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d->CreateUnorderedAccessView(nullptr, nullptr, &u, at);
    present::check_removed(d, "CreateUnorderedAccessView", [&] { return present::describe_uav(nullptr, nullptr, &u); });
  } else if (type == kRangeRawCbv) {
    // A table CBV read as a raw buffer: a raw view of no buffer (reads 0).
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_TYPELESS;
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    d->CreateShaderResourceView(nullptr, &v, at);
    present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
  } else if (type == kRangeTypedSrv) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_UINT;
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d->CreateShaderResourceView(nullptr, &v, at);
    present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
  } else if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d->CreateUnorderedAccessView(nullptr, nullptr, &u, at);
    present::check_removed(d, "CreateUnorderedAccessView", [&] { return present::describe_uav(nullptr, nullptr, &u); });
  } else if (type == kRangeStructure) {
    // D3D12's null structure: Location 0, rays traced against it hit nothing.
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d->CreateShaderResourceView(nullptr, &v, at);
    present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
  } else if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    d->CreateConstantBufferView(nullptr, at);
    present::check_removed(d, "CreateConstantBufferView", [&] { return present::describe_cbv(nullptr); });
  } else {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    d->CreateShaderResourceView(nullptr, &v, at);
    present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(nullptr, &v); });
  }
}

// Every slot of a new host heap null. A slot never written holds whatever the driver's memory
// held: a program that reads one (a slot it picks by heap index that no table names, as the
// pixel program e7afa6cb's 16 textures) reads a wild address, and the GPU's page fault removes
// the device (runs 7 and 8: 0x185ccc000 and 0x142969000, no allocation of ours there). One null
// slot in a CPU-only block, doubled by copies over the block, the block copied over the heap
// (as ref\lobomfz--victory-xmem's descriptor\host.rs fill_null does).
bool fill_null(ID3D12Device* d, HostHeap& h) {
  constexpr uint32_t kBlock = 1u << 16;
  const auto type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type);
  D3D12_DESCRIPTOR_HEAP_DESC bd{};
  bd.Type = type;
  bd.NumDescriptors = std::min(kBlock, h.host_count);
  ComPtr<ID3D12DescriptorHeap> block;
  if (!bd.NumDescriptors || FAILED(d->CreateDescriptorHeap(&bd, IID_PPV_ARGS(&block)))) return false;
  const D3D12_CPU_DESCRIPTOR_HANDLE start = block->GetCPUDescriptorHandleForHeapStart();
  const auto at = [&](uint32_t i) {
    D3D12_CPU_DESCRIPTOR_HANDLE x = start;
    x.ptr += SIZE_T{i} * h.step;
    return x;
  };
  write_null(d, h.type, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, start);
  for (uint32_t filled = 1; filled < bd.NumDescriptors;) {
    const uint32_t n = std::min(filled, bd.NumDescriptors - filled);
    d->CopyDescriptorsSimple(n, at(filled), start, type);
    present::check_removed(d, "CopyDescriptorsSimple", [&] { return present::describe_copy(n, at(filled), start, type); });
    filled += n;
  }
  const auto fill = [&](SIZE_T to, uint32_t count) {
    for (uint32_t done = 0; done < count;) {
      const uint32_t n = std::min(bd.NumDescriptors, count - done);
      const D3D12_CPU_DESCRIPTOR_HANDLE at{to + SIZE_T{done} * h.step};
      d->CopyDescriptorsSimple(n, at, start, type);
      present::check_removed(d, "CopyDescriptorsSimple", [&] { return present::describe_copy(n, at, start, type); });
      done += n;
    }
  };
  fill(h.twin_start, h.count);
  if (h.visible) fill(h.shown_start, h.host_count);
  return true;
}

// Slot i's view, written in the twin, copied into the shader-visible heap (the PC's
// CopyDescriptorsSimple from a CPU-only heap).
void publish(const HostHeap& h, uint32_t i) {
  if (!h.visible || i >= h.count) return;
  ID3D12Device* d = device();
  if (!d) return;
  d->CopyDescriptorsSimple(1, h.shown(i), h.cpu(i), static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type));
}

// The host heaps' GPU ranges, apart from the heaps' lock: a lost device is often reported by a
// thread holding that lock, and the fault's address is set against these then.
struct HeapRange {
  uint64_t title = 0, start = 0, end = 0;
  uint32_t count = 0, step = 0;
};
std::mutex g_ranges_lock;
std::vector<HeapRange> g_ranges;

void note_heap_range(uint64_t title, uint64_t start, uint64_t end, uint32_t count, uint32_t step) {
  std::lock_guard g(g_ranges_lock);
  std::erase_if(g_ranges, [&](const HeapRange& r) { return r.title == title; });
  if (end > start) g_ranges.push_back({title, start, end, count, step});
}

// The host heaps made on the current device, apart from the native lock, for native_gpu_handle and
// native_heaps_for: the title's recording threads ask at every table and heap they set, and waited
// behind each scan holding that lock (run 49: 16 s of their 180 in 30 s in native_gpu_handle).
// Written under the native lock (ready, forget_heap); a heap gone from here is kept until the lists
// that may have set it are done (forget_heap), as before.
struct HeapPlace {
  uint64_t bytes = 0;  // of the title heap
  uint32_t size = 0, host_count = 0, generation = 0;
  UINT step = 0;
  uint64_t gpu_start = 0;
  ID3D12DescriptorHeap* heap = nullptr;
};
std::shared_mutex g_places_lock;
std::map<uint64_t, HeapPlace> g_places;  // by title address
// One on at each change of g_places (under its lock): the binds' per-thread places (PlaceCache)
// are taken again after one. Each table of each draw asked the map under the lock.
std::atomic<uint64_t> g_places_epoch{1};

// A recording thread's last heap places: the heaps a list sets stay the same from draw to draw.
struct PlaceCache {
  uint64_t epoch = 0;
  uint64_t address[2] = {};
  HeapPlace place[2];
  int next = 0;  // the entry the next miss replaces
  const HeapPlace* find(uint64_t at, uint64_t* base) const {
    for (int k = 0; k < 2; ++k) {
      if (place[k].bytes && at - address[k] < place[k].bytes) {
        *base = address[k];
        return &place[k];
      }
    }
    return nullptr;
  }
};
thread_local PlaceCache t_places;

// The place of the heap holding `at` and its address, from the thread's cache or the map; false:
// in no heap made yet.
bool place_of(uint64_t at, HeapPlace* out, uint64_t* base) {
  PlaceCache& c = t_places;
  const uint64_t epoch = g_places_epoch.load(std::memory_order_acquire);
  if (c.epoch != epoch) c = PlaceCache{epoch};
  if (const HeapPlace* p = c.find(at, base)) {
    *out = *p;
    return true;
  }
  std::shared_lock r(g_places_lock);
  const auto it = g_places.upper_bound(at);
  if (it == g_places.begin()) return false;
  const auto& [address, place] = *std::prev(it);
  if (at - address >= place.bytes) return false;
  if (g_places_epoch.load(std::memory_order_relaxed) == epoch) {  // (else a change since: not kept)
    c.address[c.next] = address;
    c.place[c.next] = place;
    c.next ^= 1;
  }
  *out = place;
  *base = address;
  return true;
}

void note_heap_place(const HostHeap& h) {
  std::unique_lock g(g_places_lock);
  g_places_epoch.fetch_add(1, std::memory_order_acq_rel);
  if (!h.heap) {
    g_places.erase(h.address);
    return;
  }
  g_places[h.address] = {uint64_t{h.count} * h.size, h.size, h.host_count, h.generation, h.step, h.heap->GetGPUDescriptorHandleForHeapStart().ptr,
                         h.heap.Get()};
}

// The slot's texture view and shadow, if any, are the ones their numbers name now.
bool source_current(const Slot& s) {
  const uint32_t v = s.source, sh = s.shadow;
  return (!v || s.source_gen == view_gen(v)) && (!sh || s.shadow_gen == shadow_gen(sh));
}

// Slot `s` copies texture view `view` now (0: none), of generation `gen` (kGenNow: the view's
// now; a slot put back as it was keeps its own): the views' counts follow, which count only the
// slots holding a view's current generation (take_released sets a released view's count to 0).
constexpr uint32_t kGenNow = UINT32_MAX;
void set_source(Slot& s, uint32_t view, uint32_t gen = kGenNow) {
  const uint32_t old = s.source;
  const uint32_t now = view ? view_gen(view) : 0;
  if (gen == kGenNow) gen = now;
  if (old == view && s.source_gen == gen) return;
  if (old && s.source_gen == view_gen(old)) view_refs(old, true)->fetch_sub(1, std::memory_order_relaxed);
  s.source.store(view, std::memory_order_release);
  s.source_gen.store(view ? gen : 0, std::memory_order_release);
  if (view && gen == now && view_refs(view, true)->fetch_add(1, std::memory_order_relaxed) == 0) note_named(view);
}

// A host heap's slots let go of their views (the heap forgotten or made again).
void drop_sources(HostHeap& h) {
  if (!h.slots) return;
  for (uint32_t i = 0; i < h.host_count; ++i) set_source(h.slots[i], 0);
}

// The host heap behind `h`, made (again after a reattach) on first use.
bool ready(HostHeap& h) {
  const uint32_t generation = present::gpu_generation();
  if (h.live() && h.generation == generation) return true;
  if (h.failed && h.generation == generation) return false;
  h.heap.Reset();
  h.twin.Reset();
  h.generation = generation;
  note_heap_place(h);  // (none until made again)
  ID3D12Device* d = device();
  if (!d) return false;
  const bool sampler = h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  const auto refused = [&](const char* what, HRESULT made) {
    h.failed = true;
    h.heap.Reset();
    h.twin.Reset();
    note_heap_place(h);
    count(kHeapFailed);
    logf("native: no %s host heap of %u %s descriptors behind the title's at 0x%s (0x%08lx)", what, h.count, sampler ? "sampler" : "view",
         hex(h.address).c_str(), static_cast<unsigned long>(made));
    return false;
  };
  if (h.visible) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type);
    // At least the lifted programs' heap size (shader/lift.h): they clamp heap indices from data to
    // its last slot, null like every slot past the title's.
    hd.NumDescriptors = std::max(h.count, sampler ? shader::kLiftSamplerHeapSlots : shader::kLiftViewHeapSlots);
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    HRESULT made = d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.heap));
    // The driver's refusal is what it reports of its largest heap (the SDK here has no query for
    // it): once more at D3D12's documented size (the reference falls back the same way).
    const uint32_t documented = sampler ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE : 1000000u;
    if (FAILED(made) && hd.NumDescriptors > documented) {
      logf("native: the driver refused a host heap of %u %s descriptors (0x%08lx): made with %u, slots past it counted; lifted "
           "programs' clamped heap indices now read past it",
           hd.NumDescriptors, sampler ? "sampler" : "view", static_cast<unsigned long>(made), documented);
      hd.NumDescriptors = documented;
      made = d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.heap));
    }
    if (FAILED(made)) return refused("shader-visible", made);
    h.host_count = hd.NumDescriptors;
    h.shown_start = h.heap->GetCPUDescriptorHandleForHeapStart().ptr;
  } else {
    h.host_count = h.count;
  }
  {
    // The twin: CPU-only, the title's count (slots past it are never written: null in the shader-
    // visible heap from the start).
    D3D12_DESCRIPTOR_HEAP_DESC td{};
    td.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type);
    td.NumDescriptors = std::min(h.count, h.host_count);
    td.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    const HRESULT made = d->CreateDescriptorHeap(&td, IID_PPV_ARGS(&h.twin));
    if (FAILED(made)) return refused("CPU-only", made);
    h.twin->SetName(L"native: the twin of a title heap (CPU-only, the copies' source)");
    h.twin_start = h.twin->GetCPUDescriptorHandleForHeapStart().ptr;
  }
  h.failed = false;
  h.step = d->GetDescriptorHandleIncrementSize(static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type));
  drop_sources(h);  // (a reattach: the old heap's copies are gone)
  h.slots.reset(new Slot[h.host_count]());
  h.shadow = std::make_shared<uint32_t[]>(size_t{h.host_count} * (h.size / 4));
  if (h.visible) h.found = std::make_shared<uint32_t[]>(h.host_count);
  h.compare_all = true;
  const bool null = fill_null(d, h);
  if (null) {
    const uint32_t kind = (sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : D3D12_DESCRIPTOR_RANGE_TYPE_SRV) + 1;
    for (uint32_t i = 0; i < h.host_count; ++i) h.slots[i].null.store(kind, std::memory_order_release);
  }
  if (!h.visible) return true;
  const uint64_t gpu_at = h.heap->GetGPUDescriptorHandleForHeapStart().ptr;
  note_heap_range(h.address, gpu_at, gpu_at + uint64_t{h.host_count} * h.step, h.host_count, h.step);
  note_heap_place(h);
  logf("native: host heap of %u %s descriptors behind the title's %u at 0x%s, at GPU 0x%s-0x%s (%u bytes a descriptor)%s", h.host_count,
       sampler ? "sampler" : "view", h.count, hex(h.address).c_str(), hex(gpu_at).c_str(), hex(gpu_at + uint64_t{h.host_count} * h.step).c_str(),
       h.step, null ? ", every slot null" : "; its slots NOT made null");
  return true;
}

// Slot i made a null view of range type `type`; false when it held that null already (not
// written again).
bool make_null(HostHeap& h, uint32_t i, uint32_t type) {
  const uint32_t null = (h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : type) + 1;
  Slot& s = h.slots[i];
  if (s.null == null) return false;
  ID3D12Device* d = device();
  if (!d) return false;
  write_null(d, h.type, type, h.cpu(i));
  publish(h, i);
  s.null.store(null, std::memory_order_release);
  return true;
}

// Notes host slot (h, i) among `users`, the slots made from one view or shadow. As the list fills,
// the slots made from something else since (`still(slot)` false) and repeats are dropped: every
// texture slot a scan made added one for good before (a translated slot's list grew by each time
// a slot was made from it).
template <class Still>
void add_user(std::vector<std::pair<HostHeap*, uint32_t>>& users, HostHeap* h, uint32_t i, Still&& still) {
  if (!users.empty() && users.size() == users.capacity()) {
    std::erase_if(users, [&](const std::pair<HostHeap*, uint32_t>& u) {
      return !u.first->live() || u.second >= u.first->host_count || !still(u.first->slots[u.second]);
    });
    std::sort(users.begin(), users.end());
    users.erase(std::unique(users.begin(), users.end()), users.end());
  }
  users.emplace_back(h, i);
}

// A bind making slots with the native lock shared (native_make_tables): what needs the lock alone
// (a shadow of an earlier device to give back, whose slots are other slots) is left to it, the slot
// left unmade (t_need_alone).
thread_local bool t_shared_make = false;
thread_local bool t_need_alone = false;

// --- Shadows (Native::Shadow): aligned copies of the buffer views D3D12 cannot place.

// The barrier before (`to_copy`) or after copies into a shadow's buffer, in a title's list between
// its draws or ahead of a submission: earlier reads of it (constant buffer, shader resource, a
// snapshot's copy) done before the copy writes; the copy's writes seen by every later read.
// Enhanced barriers, which keep no state: a list that read the buffer before the copy had it in
// the read state D3D12 promoted it to, not COMMON, and the legacy COMMON -> COPY_DEST there is
// not valid (the debug layer, id 527, run 78; runs 77 and 78 faulted or hung in the draw right
// after such copies). Legacy barriers only where the device has no enhanced ones.
void shadow_barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, bool to_copy) {
  ComPtr<ID3D12GraphicsCommandList7> l7;
  if (host_enhanced_barriers() && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7)))) {
    constexpr D3D12_BARRIER_ACCESS reads =
        D3D12_BARRIER_ACCESS_CONSTANT_BUFFER | D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_COPY_SOURCE;
    D3D12_BUFFER_BARRIER b{};
    b.SyncBefore = to_copy ? D3D12_BARRIER_SYNC_ALL : D3D12_BARRIER_SYNC_COPY;
    b.SyncAfter = to_copy ? D3D12_BARRIER_SYNC_COPY : D3D12_BARRIER_SYNC_ALL;
    b.AccessBefore = to_copy ? reads : D3D12_BARRIER_ACCESS_COPY_DEST;
    b.AccessAfter = to_copy ? D3D12_BARRIER_ACCESS_COPY_DEST : reads;
    b.pResource = dst;
    b.Offset = 0;
    b.Size = UINT64_MAX;  // the whole buffer
    D3D12_BARRIER_GROUP g{};
    g.Type = D3D12_BARRIER_TYPE_BUFFER;
    g.NumBarriers = 1;
    g.pBufferBarriers = &b;
    l7->Barrier(1, &g);
    return;
  }
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = to_copy ? D3D12_RESOURCE_TRANSITION_BARRIER{dst, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST}
                         : D3D12_RESOURCE_TRANSITION_BARRIER{dst, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
  list->ResourceBarrier(1, &b);
}

// A place of `bytes` whose offset is a multiple of `align`, for shadow `sh`; false: none.
bool shadow_place(Native& n, Native::Shadow& sh, uint64_t bytes, uint64_t align) {
  ID3D12Device* d = device();
  if (!d) return false;
  const uint64_t need = bytes + align - 1;
  int cls = 0;
  while (cls < Native::kShadowClasses && (uint64_t{1024} << cls) < need) ++cls;
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  if (cls == Native::kShadowClasses) {
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, (bytes + 255) & ~uint64_t{255}, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sh.own)))) return false;
    sh.own->SetName(L"aligned copy of a title buffer view");
    sh.cls = -1;
    sh.dst = sh.own.Get();
    sh.dst_offset = 0;
    n.shadow_bytes += bd.Width;
    return true;
  }
  Native::ShadowClass& c = n.shadow_classes[cls];
  const uint64_t size = uint64_t{1024} << cls;
  if (c.free.empty()) {
    // A chunk of 64 places (64 KiB at least, D3D12's placement for a buffer of its own).
    const uint64_t chunk_bytes = std::max<uint64_t>(size * 64, 65536);
    c.per_chunk = static_cast<uint32_t>(chunk_bytes / size);
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, chunk_bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> chunk;
    if (FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&chunk)))) return false;
    chunk->SetName(widen("aligned copies of title buffer views, " + format_bytes(size) + " places").c_str());
    const uint32_t first = static_cast<uint32_t>(c.chunks.size()) * c.per_chunk;
    for (uint32_t k = c.per_chunk; k-- > 0;) c.free.push_back(first + k);
    c.chunks.push_back(std::move(chunk));
    n.shadow_bytes += chunk_bytes;
  }
  sh.cls = cls;
  sh.place = c.free.back();
  c.free.pop_back();
  sh.dst = c.chunks[sh.place / c.per_chunk].Get();
  const uint64_t start = uint64_t{sh.place % c.per_chunk} * size;
  sh.dst_offset = (start + align - 1) / align * align;
  return true;
}

// Shadow `index` given back: the host slots still made on it made null (made again at their next
// bind or scan), its place free once the GPU is past `fence` (0: at once, a lost device's).
void shadow_free(Native& n, uint32_t index, uint64_t fence) {
  std::unique_ptr<Native::Shadow>& sh = n.shadows[index];
  if (!sh) return;
  // A generation on: slots still made on it and in no users list (fills') are stale (made_for).
  view_block_entry(g_shadow_gens, index + 1, true)->fetch_add(1, std::memory_order_acq_rel);
  for (const auto& [heap, slot] : sh->slots) {
    Slot& s = heap->slots[slot];
    if (s.shadow != index + 1 || !heap->live()) continue;
    make_null(*heap, slot, s.made ? s.made - 1 : D3D12_DESCRIPTOR_RANGE_TYPE_SRV);
    s.made.store(0, std::memory_order_release);
    s.shadow.store(0, std::memory_order_release);
    std::memset(heap->words(slot), 0, heap->size);  // (not made: zeros, so a scan or bind makes it again)
    if (heap->marked) descriptors_written(heap->address + uint64_t{slot} * heap->size, heap->size);
  }
  if (sh->cls >= 0 || sh->own) n.shadows_gone.push_back({fence, sh->cls, sh->place, std::move(sh->own), sh->users});
  n.shadow_index.erase(sh->key);
  sh.reset();
  n.free_shadows.push_back(index);
  ++n.shadows_freed;
}

// A typed buffer view's element count as D3D12 takes it: at most 2^27 texels
// (D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP; a console V# may give more), counted.
UINT host_elements(const BufferView& b, uint64_t elements) {
  constexpr uint64_t kMost = uint64_t{1} << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
  if (b.raw || b.stride || elements <= kMost) return static_cast<UINT>(elements);
  count(kTypedClamped, [&] { return "0x" + hex(b.address) + " " + std::to_string(elements) + " texels"; });
  return static_cast<UINT>(kMost);
}

// Why a view is on a shadow (Native::Shadow::kind; the report's split).
enum ShadowKind : uint32_t { kShadowCbvMisaligned, kShadowCbvShort, kShadowRaw, kShadowStructured, kShadowTyped };
constexpr const char* kShadowKindNames[5] = {"CBV off 256 bytes", "CBV under 256 bytes", "raw off 16 bytes", "structured off its stride",
                                             "typed off its texel"};
ShadowKind shadow_kind(uint32_t type, const BufferView& b, uint64_t src_offset, ID3D12Resource* src) {
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
    return (src->GetGPUVirtualAddress() + src_offset) % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT ? kShadowCbvMisaligned : kShadowCbvShort;
  return b.raw ? kShadowRaw : b.stride ? kShadowStructured : kShadowTyped;
}

// A CBV view off 256 bytes: where it lies (Native::cbv_off_*), the first ones of each place said.
void note_cbv_off(Native& n, const BufferView& b) {
  const uint64_t ring = title_constant_ring_base(), ring_bytes = title_constant_ring_size();
  const bool in_ring = ring && b.address >= ring && b.address - ring < ring_bytes;
  ++(in_ring ? n.cbv_off_in_ring : n.cbv_off_elsewhere);
  const int k = std::min(std::countr_zero(b.address | 256) - 4, 3);
  if (k >= 0) ++n.cbv_off_align[k];
  std::atomic<uint32_t>& said = in_ring ? n.cbv_off_samples_ring : n.cbv_off_samples;
  if (said.fetch_add(1, std::memory_order_relaxed) < 16)
    logf("native: CBV off 256 bytes: 0x%llx +%llu, %s (the ring: 0x%llx, %s)", static_cast<unsigned long long>(b.address),
         static_cast<unsigned long long>(b.bytes), in_ring ? ("in the constant ring at +0x" + hex(b.address - ring)).c_str() : "outside the constant ring",
         static_cast<unsigned long long>(ring), format_bytes(ring_bytes).c_str());
}

// Buffer view `b` of range type `type` at slot i, made on a shadow of its bytes (seen by the host
// at `src` + `src_offset`), `element` bytes an element; false: none could be made.
bool make_shadowed(Native& n, HostHeap& h, uint32_t i, uint32_t type, const BufferView& b, ID3D12Resource* src, uint64_t src_offset,
                   uint32_t element) {
  ID3D12Device* d = device();
  if (!d) return false;
  const bool cbv = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
  const uint64_t view_bytes = cbv ? std::min<uint64_t>((b.bytes + 255) & ~uint64_t{255}, 65536) : b.bytes / element * element;
  if (!view_bytes) return false;
  const BufferKey key{b.address, view_bytes, type, b.raw ? 0u : b.format, b.raw ? 0u : b.stride, b.raw ? 1u : 0u};
  const uint32_t generation = present::gpu_generation();
  uint32_t index = 0;
  // A view made on a shadow made already (nearly all): with cache_lock shared.
  std::shared_lock found(n.cache_lock);
  std::unique_lock<std::shared_mutex> cache;
  if (const auto it = n.shadow_index.find(key); it != n.shadow_index.end() && n.shadows[it->second]->generation == generation) {
    index = it->second;
  } else {
    found.unlock();
    cache = std::unique_lock(n.cache_lock);
  }
  if (cache.owns_lock()) {  // made here with the lock alone (or found: another made it meanwhile)
    if (const auto it = n.shadow_index.find(key); it != n.shadow_index.end() && n.shadows[it->second]->generation == generation) {
      index = it->second;
    } else {
      if (it != n.shadow_index.end() && t_shared_make) {  // a lost device's, whose slots are others': the lock alone
        t_need_alone = true;
        return false;
      }
      if (it != n.shadow_index.end()) shadow_free(n, it->second, 0);  // a lost device's
      auto sh = std::make_unique<Native::Shadow>();
      sh->key = key;
      sh->src = src;
      sh->src_offset = src_offset;
      // What the title's view holds (a CBV's last 256-byte row only as far as the host's buffer goes).
      sh->bytes = std::min<uint64_t>(view_bytes, src->GetDesc().Width - src_offset);
      sh->generation = generation;
      sh->kind = shadow_kind(type, b, src_offset, src);
      sh->serial = n.next_shadow_serial++;
      const uint64_t align = cbv ? D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT : std::max<uint64_t>(element, 16);
      if (!shadow_place(n, *sh, view_bytes, align)) return false;
      if (n.free_shadows.empty()) {
        index = static_cast<uint32_t>(n.shadows.size());
        n.shadows.push_back(std::move(sh));
      } else {
        index = n.free_shadows.back();
        n.free_shadows.pop_back();
        n.shadows[index] = std::move(sh);
      }
      n.shadow_index[key] = index;
    }
  }
  Native::Shadow& sh = *n.shadows[index];
  sh.used = true;
  sh.last_use = GetTickCount64();
  h.slots[i].shadow.store(index + 1, std::memory_order_release);
  h.slots[i].shadow_gen.store(shadow_gen(index + 1), std::memory_order_release);
  {
    std::lock_guard users(sh.users_lock);
    add_user(sh.slots, &h, i, [index](const Slot& s) { return s.shadow == index + 1; });
  }
  if (cbv) {
    const D3D12_CONSTANT_BUFFER_VIEW_DESC c{sh.dst->GetGPUVirtualAddress() + sh.dst_offset, static_cast<UINT>(view_bytes)};
    d->CreateConstantBufferView(&c, h.cpu(i));
    present::check_removed(d, "CreateConstantBufferView", [&] { return present::describe_cbv(&c); });
  } else {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    v.Shader4ComponentMapping = b.mapping;
    v.Format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
    v.Buffer.FirstElement = sh.dst_offset / element;
    v.Buffer.NumElements = host_elements(b, view_bytes / element);
    v.Buffer.StructureByteStride = b.raw ? 0 : b.stride;
    v.Buffer.Flags = b.raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
    d->CreateShaderResourceView(sh.dst, &v, h.cpu(i));
    present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(sh.dst, &v); });
  }
  count(kShadowed);
  ++n.shadow_kind_views[sh.kind];
  if (sh.kind == kShadowCbvMisaligned) note_cbv_off(n, b);
  return true;
}

// D3D12's view call's time (AMERICAS_CPU_TIMING).
template <class Call>
void timed_view_call(Call&& call) {
  const uint64_t c0 = cpu_timing_start();
  call();
  if (c0) native().view_call_ticks.fetch_add(cpu_ticks() - c0, std::memory_order_relaxed);
}

// --- Buffer views placed by byte offset (D3D12RevisedCreateViews: ID3D12Device15's
// TryCreateShaderResourceView and TryCreateUnorderedAccessView, the Agility SDK's runtime): a
// view at an offset its element does not divide, on the title's memory in place, where an
// element-placed view needs a placed buffer (host_aligned_buffer_at) or a copy (make_shadowed).

// The device's ID3D12Device15 if its driver takes byte-offset views (D3D12_OPTIONS22's
// CreateByteOffsetViewsSupported; this PC's RX 9060 XT does, 2026-12-16), else null. Asked once a
// device; the device holds the interface (not referenced here: a lost device is let go whole).
ID3D12Device15* byte_offset_views(ID3D12Device* d) {
  static std::atomic<ID3D12Device*> s_for{nullptr};
  static std::atomic<ID3D12Device15*> s_views{nullptr};
  if (s_for.load(std::memory_order_acquire) == d) return s_views.load(std::memory_order_relaxed);
  D3D12_FEATURE_DATA_D3D12_OPTIONS22 o{};
  const HRESULT asked = d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS22, &o, sizeof o);
  ID3D12Device15* views = nullptr;
  if (SUCCEEDED(asked) && o.CreateByteOffsetViewsSupported && SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&views)))) views->Release();
  else views = nullptr;
  s_views.store(views, std::memory_order_relaxed);
  if (s_for.exchange(d, std::memory_order_acq_rel) != d)
    logf("gpu: buffer views by byte offset: %s (D3D12_OPTIONS22 0x%08lx, supported %d)", views ? "on" : "off",
         static_cast<unsigned long>(asked), SUCCEEDED(asked) ? o.CreateByteOffsetViewsSupported : 0);
  return views;
}

// The alignment a byte-offset view of `b` needs (D3D12RevisedCreateViews' runtime validation): a
// raw view 16 bytes; a structured view the largest of 2, 4, 8 and 16 dividing its stride; a typed
// view its format's size where that is a power of two, else its channel's (R32G32B32: 4).
uint64_t byte_offset_align(const BufferView& b, uint32_t element) {
  if (b.raw) return 16;
  if (b.stride) return std::min<uint64_t>(uint64_t{1} << std::countr_zero(b.stride), 16);
  if (std::has_single_bit(element)) return element;
  return element % 4 == 0 ? 4 : element % 2 == 0 ? 2 : 1;
}

// Buffer view `b` (`elements` of `element` bytes) of range type `type` at slot i, at `offset` in
// `resource` by byte offset; false: the runtime refused it (the slot as it was).
bool make_by_byte_offset(ID3D12Device15* d, HostHeap& h, uint32_t i, uint32_t type, const BufferView& b, ID3D12Resource* resource,
                         uint64_t offset, uint32_t element, uint64_t elements) {
  const uint64_t size = uint64_t{host_elements(b, elements)} * element;
  const DXGI_FORMAT format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
  HRESULT made = E_INVALIDARG;
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER_BYTE_OFFSET;
    u.Format = format == DXGI_FORMAT_R32_FLOAT ? DXGI_FORMAT_R32_UINT : format;  // atomics: as make_buffer_view
    u.BufferByteOffset = {offset, size, b.raw ? 0 : b.stride, 0, b.raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE};
    timed_view_call([&] { made = d->TryCreateUnorderedAccessView(resource, nullptr, &u, h.cpu(i)); });
  } else {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER_BYTE_OFFSET;
    v.Shader4ComponentMapping = b.mapping;
    v.Format = format;
    v.BufferByteOffset = {offset, size, b.raw ? 0 : b.stride, b.raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE};
    timed_view_call([&] { made = d->TryCreateShaderResourceView(resource, &v, h.cpu(i)); });
  }
  if (FAILED(made)) {
    count(kByteOffsetRefused, [&] {
      return "0x" + hex(b.address) + " +" + std::to_string(size) + " offset " + std::to_string(offset) + " element " + std::to_string(element) +
             " stride " + std::to_string(b.stride) + " format " + std::to_string(b.format) + ": 0x" + hex(static_cast<uint32_t>(made));
    });
    return false;
  }
  count(kByteOffset);
  count(type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? kMadeBufferUav : kMadeBufferSrv);
  return true;
}

// A buffer view of entry `b` as range type `type` at slot i; false: made null (counted).
bool make_buffer(HostHeap& h, uint32_t i, uint32_t type, const BufferView& b) {
  if (type == kRangeRawCbv) {
    // A table CBV the lifted program reads as a raw buffer (kRangeRawCbv): the raw SRV of the
    // bytes its CBV would show (its rows of 16 bytes, 64 KiB at most, as a CBV's view below).
    BufferView raw = b;
    raw.raw = true;
    raw.stride = 0;
    raw.format = 0;
    raw.bytes = std::min<uint64_t>((b.bytes + 15) & ~uint64_t{15}, 65536);
    count(kRawCbv);
    return make_buffer(h, i, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, raw);
  }
  ID3D12Resource* resource = nullptr;
  uint64_t offset = 0;
  if (!b.bytes) {  // (a V# of no records: made null, as the console reads nothing there)
    count(kBufferEmpty);
    return false;
  }
  // A CBV reads 64 KiB at most (D3D12's limit, and its view's size below): only that much need be
  // reachable (a title's V# may give a far larger count).
  const uint64_t reach = type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? std::min<uint64_t>(b.bytes, 65536) : b.bytes;
  const uint64_t l0 = cpu_timing_start();
  const bool found = host_buffer_at(b.address, reach, &resource, &offset);
  if (l0) native().lookup_ticks.fetch_add(cpu_ticks() - l0, std::memory_order_relaxed);
  if (!found) {
    // The first ones with why (a V# of address 0 is no view the title meant: counted only).
    static std::atomic<int> told{0};
    if (b.address && told.fetch_add(1, std::memory_order_relaxed) < 24) {
      logf("native: buffer not reachable: 0x%s +%llu: %s", hex(b.address).c_str(), static_cast<unsigned long long>(b.bytes),
           host_unreachable_why(b.address, b.bytes).c_str());
    }
    count(kBufferUnreachable);
    const UnreachableCause cause = host_unreachable_cause(b.address, reach);
    Native& n = native();
    n.unreachable[cause][std::min<uint32_t>(type, 2)].fetch_add(1, std::memory_order_relaxed);
    if (cause == kUnreachablePool) {
      std::lock_guard g(n.unreachable_lock);
      uint64_t& bytes = n.unreachable_pool[b.address];
      bytes = std::max(bytes, reach);
    }
    return false;
  }
  ID3D12Device* d = device();
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    const D3D12_GPU_VIRTUAL_ADDRESS at = resource->GetGPUVirtualAddress() + offset;
    if (at % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) {
      // (Made as it is, D3D12 removes the device: DXGI_ERROR_INVALID_CALL, with or without its
      // debug layer, on AMD's hardware too, whose V# would take it.) On a shadow (make_shadowed).
      if (make_shadowed(native(), h, i, type, b, resource, offset, 1)) return true;
      count(kCbvMisaligned, [&] { return "0x" + hex(b.address) + " +" + std::to_string(b.bytes); });
      return false;
    }
    const uint64_t room = resource->GetDesc().Width - offset;
    uint64_t bytes = std::min<uint64_t>((b.bytes + 255) & ~uint64_t{255}, 65536);
    bytes = std::min<uint64_t>(bytes, room & ~uint64_t{255});
    if (bytes < 256) {
      if (make_shadowed(native(), h, i, type, b, resource, offset, 1)) return true;
      count(kCbvShort);
      return false;
    }
    D3D12_CONSTANT_BUFFER_VIEW_DESC c{at, static_cast<UINT>(bytes)};
    timed_view_call([&] { d->CreateConstantBufferView(&c, h.cpu(i)); });
    present::check_removed(d, "CreateConstantBufferView", [&] { return present::describe_cbv(&c); });
    count(kMadeCbv);
    return true;
  }
  // The element: raw views in dwords on 16 bytes (D3D12's rule for raw views), structured views in
  // their stride, typed views in their format's texels.
  uint32_t element = 0;
  Count misaligned = kRawMisaligned;
  uint64_t align = 16;
  if (b.raw) {
    element = 4;
  } else if (b.stride) {
    element = b.stride, misaligned = kStructuredMisaligned, align = b.stride;
  } else if (b.format) {
    element = format_size(b.format).bytes, misaligned = kTypedMisaligned, align = element;
  }
  if (!element) {
    count(kBufferPlain);
    return false;
  }
  if (b.bytes < element) {
    // Fewer bytes than one element: the console reads nothing through it (a load past its
    // records reads 0), and D3D12 takes no view of no elements: made as it was, AMD's driver
    // removed the device (DXGI_ERROR_INVALID_CALL; run 1209-0346: a raw view of under 4 bytes,
    // found by AMERICAS_FIND_REMOVAL). Null reads the same zeros.
    count(kBufferUnderElement, [&] { return "0x" + hex(b.address) + " +" + std::to_string(b.bytes) + " element " + std::to_string(element); });
    return false;
  }
  if (!b.raw && b.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
    // D3D12 takes structured views of strides up to 2048 bytes; a V#'s goes to 16383.
    count(kStrideOverHost, [&] { return "0x" + hex(b.address) + " +" + std::to_string(b.bytes) + " stride " + std::to_string(b.stride); });
    return false;
  }
  if (offset % align) {
    // Off its element: by byte offset where the device has it and the offset meets that rule.
    ID3D12Device15* by_offset = byte_offset_views(d);
    if (by_offset && (resource->GetGPUVirtualAddress() + offset) % byte_offset_align(b, element) == 0 &&
        make_by_byte_offset(by_offset, h, i, type, b, resource, offset, element, b.bytes / element))
      return true;
  }
  ID3D12Resource* placed = nullptr;
  uint64_t placed_at = 0;
  if (offset % align && (b.stride || b.format) && !b.raw && host_aligned_buffer_at(b.address, b.bytes, element, &placed, &placed_at)) {
    // A structured or typed view whose element does not divide its offset in the window: on a
    // buffer placed over the same memory where its first element starts (host_aligned_buffer_at),
    // in place.
    resource = placed, offset = placed_at;
    count(kPlaced);
  }
  if (offset % align) {
    // Read-only views on a shadow (make_shadowed); a UAV's writes would not reach the title's
    // memory: null, counted.
    if (type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV && make_shadowed(native(), h, i, type, b, resource, offset, element)) return true;
    count(misaligned, [&] { return "0x" + hex(b.address) + " +" + std::to_string(b.bytes) + " element " + std::to_string(element); });
    return false;
  }
  const uint64_t first = offset / element, elements = b.bytes / element;
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
    // R32_FLOAT as R32_UINT: D3D12 runs atomics on R32_UINT and R32_SINT views only (the light
    // list's pixel program 7fa880d52437ff03 ORs bits into its R32_FLOAT buffers u43 and u45, and
    // hung the GPU in runs 57, 73 and 75). The console's atomics ignore the view's format (ref
    // larp-main emit/lower.rs binds R32_UINT); loads and stores of 32 bits move the same bits.
    if (u.Format == DXGI_FORMAT_R32_FLOAT) u.Format = DXGI_FORMAT_R32_UINT;
    u.Buffer.FirstElement = first;
    u.Buffer.NumElements = host_elements(b, elements);
    u.Buffer.StructureByteStride = b.raw ? 0 : b.stride;
    u.Buffer.Flags = b.raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
    timed_view_call([&] { d->CreateUnorderedAccessView(resource, nullptr, &u, h.cpu(i)); });
    present::check_removed(d, "CreateUnorderedAccessView", [&] { return present::describe_uav(resource, nullptr, &u); });
    count(kMadeBufferUav);
    return true;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  v.Shader4ComponentMapping = b.mapping;
  v.Format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
  v.Buffer.FirstElement = first;
  v.Buffer.NumElements = host_elements(b, elements);
  v.Buffer.StructureByteStride = b.raw ? 0 : b.stride;
  v.Buffer.Flags = b.raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
  timed_view_call([&] { d->CreateShaderResourceView(resource, &v, h.cpu(i)); });
  present::check_removed(d, "CreateShaderResourceView", [&] { return present::describe_srv(resource, &v); });
  count(kMadeBufferSrv);
  return true;
}

// The bindings' views of the texture a T# names (made from title memory if not yet), cached.
// A T# no views were made of is asked again after kNoImageRetryMs (its memory may hold a texture
// the bindings can make by then).
constexpr uint64_t kNoImageRetryMs = 2000;

// Whether `key` is in neither cache (nor in no_image's still: one asked again after its time).
bool image_unknown(Native& n, const TKey& key) {
  if (n.images.count(key)) return false;
  const auto it = n.no_image.find(key);
  return it == n.no_image.end() || GetTickCount64() >= it->second;
}

// The bindings' answer for `key` (views[0] set: views) into the caches; the cached image or null.
const Native::Image* record_image(Native& n, const TKey& key, const Native::Image& image, bool made) {
  const uint64_t now = GetTickCount64();
  n.no_image.erase(key);
  if (!made) {
    const uint32_t kind = key[3] >> 28;
    const Count c = kind == 9 ? kNoImage2D : kind == 10 ? kNoImage3D : kind == 11 ? kNoImageCube : kind == 13 ? kNoImageArray : kNoImageOther;
    count(c, [&] { return "T# " + hex_bytes(key.data(), 32); });
    if (n.no_image.size() >= 2 * std::max<uint64_t>(n.no_image_swept, 4096)) {  // the expired ones out, now and then
      std::erase_if(n.no_image, [now](const auto& e) { return now >= e.second; });
      n.no_image_swept = n.no_image.size();
    }
    n.no_image[key] = now + kNoImageRetryMs;
    return nullptr;
  }
  const auto [it, added] = n.images.emplace(key, image);
  if (added) {
    for (const uint32_t v : image.views) {
      if (v) n.image_keys[v].push_back(key);
    }
  }
  return &it->second;
}

// Asks the bindings for `key`'s views (their lock; a texture made from title memory if new),
// timed by its outcome.
bool ask_image(Native& n, const TKey& key, Native::Image* image) {
  *image = {};
  const auto t0 = std::chrono::steady_clock::now();
  const bool made = bindings_image_views(key.data(), image->views, &image->flags) && image->views[0];
  const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
  (made ? n.image_found_us : n.image_none_us).fetch_add(us, std::memory_order_relaxed);
  (made ? n.image_found : n.image_none).fetch_add(1, std::memory_order_relaxed);
  return made;
}

const Native::Image* image_of(Native& n, const TKey& key) {
  if (const auto it = n.images.find(key); it != n.images.end()) return &it->second;
  if (!image_unknown(n, key)) return nullptr;
  Native::Image image;
  const bool made = ask_image(n, key, &image);
  return record_image(n, key, image, made);
}

// Makes slot i of `h` as range type `type` from the title's descriptor `w`.
// Every texture slot a scan finds changed is made, bound by a table or not: 21,282 of the 25,261
// lifted programs' root signatures index the heap directly (17,096 of the programs do: SFI0's
// resource heap indexing), so any slot may be read (2026-12-08; making them only once a table
// bound them was tried and fell back at once).
enum MakeKind { kMakeSampler, kMakeNull, kMakeNative, kMakeStructure, kMakeRecord, kMakeTitleBuffer, kMakeCbvWords, kMakeTexture, kMakeOther, kMakeKinds };
constexpr const char* kMakeKindNames[kMakeKinds] = {"samplers", "null", "buffer views of ours", "structures", "other records", "title V#s",
                                                    "CBV ranges' V#s", "T#s", "other words"};
// AMERICAS_CPU_TIMING: a make_slot's time, by what its words were (Native::make_ticks).
struct MakeTimer {
  Native& n;
  uint64_t start = cpu_timing_start();
  int kind = kMakeOther;
  ~MakeTimer() {
    if (!start) return;
    n.make_count[kind].fetch_add(1, std::memory_order_relaxed);
    n.make_ticks[kind].fetch_add(cpu_ticks() - start, std::memory_order_relaxed);
  }
};

// The structure a title descriptor `w` names, as the console's walk reads it: the descriptor's base
// address, 40 bits, down to 256 bytes (686180d5's code: s_and_b32 with 0xffffff00 and 0xff before
// it loads the root pointer at +48). The title names a structure this way with buffer views of its
// records as well as with views of a structure (run 122: 686180d5's t355 a 64-byte view at
// 0x58f412840). 0: none.
uint64_t structure_address(const uint32_t* w) {
  uint64_t address = 0;
  BufferView b;
  if (w[0] == kRecordMagic && (w[1] & 0xFFFF) == kRecordStructure) {
    address = w[2] | (uint64_t{w[3]} << 32);
  } else if (buffer_of(w, &b)) {
    address = b.address;
  } else if (w[0] != kRecordMagic && (w[3] >> 30) == 0 && !(w[4] | w[5] | w[6] | w[7])) {
    address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
  }
  return address & 0xFFFFFFFF00ull;
}

// A V#'s format (word 3 bits 12-18: RDNA 2's unified buffer format, the order format_table in
// shader/translate.cpp lists: each size's unorm, snorm, uscaled, sscaled, uint, sint, float) as the
// DXGI format whose typed view reads and writes the same, and its channels. dxgi 0: none (the
// scaled formats, which give floats of the integers; the 11_11_10 and 10_10_10_2 orders and the
// snorm and sint 2_10_10_10, which DXGI lacks).
struct TitleBufferFormat {
  uint32_t dxgi = 0, channels = 0;
};
TitleBufferFormat title_buffer_format(uint32_t code) {
  constexpr uint32_t k0 = DXGI_FORMAT_UNKNOWN;
  static constexpr uint32_t kDxgi[78] = {
      k0,  // invalid
      DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SNORM, k0, k0, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SINT,  // 1-6: 8
      DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_SNORM, k0, k0, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_FLOAT,  // 7-13: 16
      DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SNORM, k0, k0, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SINT,  // 14-19: 8_8
      DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_FLOAT,  // 20-22: 32
      DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM, k0, k0, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SINT,
      DXGI_FORMAT_R16G16_FLOAT,                                  // 23-29: 16_16
      k0, k0, k0, k0, k0, k0, DXGI_FORMAT_R11G11B10_FLOAT,       // 30-36: 10_11_11 (X 11 bits at bit 0, as DXGI's R11G11B10)
      k0, k0, k0, k0, k0, k0, k0,                                // 37-43: 11_11_10 (X 10 bits at bit 0)
      k0, k0, k0, k0, k0, k0,                                    // 44-49: 10_10_10_2 (X 2 bits at bit 0)
      DXGI_FORMAT_R10G10B10A2_UNORM, k0, k0, k0, DXGI_FORMAT_R10G10B10A2_UINT, k0,  // 50-55: 2_10_10_10 (X 10 bits at bit 0)
      DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM, k0, k0, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SINT,  // 56-61
      DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_FLOAT,  // 62-64: 32_32
      DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM, k0, k0, DXGI_FORMAT_R16G16B16A16_UINT,
      DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_FLOAT,  // 65-71: 16_16_16_16
      DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32_FLOAT,  // 72-74: 32_32_32
      DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_FLOAT};  // 75-77
  static constexpr uint8_t kChannels[78] = {0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2,
                                            2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                            4, 4, 4, 4, 4, 4, 4, 4, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4, 3, 3, 3, 4, 4, 4};
  if (code >= 78) return {};
  return {kDxgi[code], kChannels[code]};
}

// A typed buffer's slot from the title's V# `w` (address and stride in `b`): a typed view in the
// V#'s own format, as the console's typed loads and stores convert by it (a raw or structured view
// of the same words reads nothing through a typed handle: the exposure's 1x1 average read 0 and
// the picture washed out, run 240). Its records by the stride (the number of records is elements
// with a stride, bytes without); its selects (DST_SEL: 0 and 1 constants, 4-7 the format's X-W)
// as an SRV's component mapping.
bool make_title_typed(HostHeap& h, uint32_t i, uint32_t view_type, const uint32_t* w, BufferView b) {
  const uint32_t code = (w[3] >> 12) & 0x7Fu;
  const TitleBufferFormat f = title_buffer_format(code);
  if (!f.dxgi) {
    count(kTypedNoFormat, [&] { return "format " + std::to_string(code) + ": V# " + hex_bytes(w, 16); });
    return false;
  }
  const uint32_t element = format_size(f.dxgi).bytes;
  if (view_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && element == 12) {  // R32G32B32: SRVs only
    count(kTypedUavFormat, [&] { return "format " + std::to_string(code) + ": V# " + hex_bytes(w, 16); });
    return false;
  }
  if (b.stride != element) {
    count(kTypedStride, [&] { return "stride " + std::to_string(b.stride) + ", element " + std::to_string(element) + ": V# " + hex_bytes(w, 16); });
  }
  b.bytes = b.stride ? uint64_t{w[2]} * b.stride : w[2];
  b.format = f.dxgi;
  b.stride = 0;
  b.raw = false;
  b.kind = view_type;
  // What each component reads, as a token: a format channel 0-3, else 4 for 0 and 5 for 1 (a
  // channel past the format's reads 0, its W 1, on both).
  const auto token = [&](uint32_t m) { return m < 4 ? (m < f.channels ? m : m == 3 ? 5u : 4u) : m; };
  uint32_t m[4];
  bool own = true;
  for (uint32_t c = 0; c < 4; ++c) {
    const uint32_t sel = (w[3] >> (3 * c)) & 7u;
    m[c] = sel >= 4 ? sel - 4 : sel == 1 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
    own = own && token(m[c]) == token(c);
  }
  if (!own) {
    if (view_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
      count(kTypedUavSelects, [&] { return "V# " + hex_bytes(w, 16); });
    } else {
      b.mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(m[0], m[1], m[2], m[3]);
    }
  }
  count(kTypedTitle, [&] { return "format " + std::to_string(code) + " as DXGI " + std::to_string(f.dxgi) + ", stride " +
                                  std::to_string((w[1] >> 16) & 0x3FFFu) + ": V# " + hex_bytes(w, 16); });
  return make_buffer(h, i, view_type, b);
}

void make_slot(Native& n, HostHeap& h, uint32_t i, uint32_t type, int defer) {
  Slot& s = h.slots[i];
  uint32_t w[8] = {};
  if (!read_title(h.address + uint64_t{i} * h.size, w, h.size)) {
    count(kUnreadable);
    return;
  }
  if (s.made == type + 1 && std::memcmp(h.words(i), w, h.size) == 0) {
    if (const uint32_t k = s.shadow) {  // bound again: copied again if its bytes changed
      std::lock_guard cache(n.cache_lock);
      if (k <= n.shadows.size() && n.shadows[k - 1]) {
        Native::Shadow& sh = *n.shadows[k - 1];
        sh.used = true;
        sh.last_use = GetTickCount64();
      }
    }
    s.want.store(0, std::memory_order_release);
    count(kUnchanged);
    return;
  }
  // (census) A slot made as another range type: the same words (one console descriptor read as
  // two range types, which one host slot cannot hold) or new ones (a ring's slot reused).
  if (const uint32_t was = s.made; was && was != type + 1) {
    const bool same = std::memcmp(h.words(i), w, h.size) == 0;
    (same ? n.retyped_same : n.retyped_new).fetch_add(1, std::memory_order_relaxed);
    if (same) {
      BufferView ours;
      const int kind = buffer_of(w, &ours) ? 0 : w[0] != kRecordMagic && (w[3] >> 30) == 0 && !(w[4] | w[5] | w[6] | w[7]) ? 1 : 2;
      n.retyped_pair[std::min<uint32_t>(was - 1, 7)][std::min<uint32_t>(type, 7)][kind].fetch_add(1, std::memory_order_relaxed);
    }
  }
  std::memcpy(h.words(i), w, h.size);
  // Made (s.made) once its view is written: a bind with the lock shared that finds it made takes
  // the view as written (one finding it unmade waits for this make at its stripe lock).
  s.made.store(0, std::memory_order_release);
  const uint32_t old_source = s.source, old_gen = s.source_gen, old_shadow = s.shadow, old_shadow_gen = s.shadow_gen;  // kept if the slot is left for later (defer)
  set_source(s, 0);
  s.shadow.store(0, std::memory_order_release);
  ID3D12Device* d = device();
  if (!d) return;
  bool made = false;
  MakeTimer timer{n};
  // The D3D12 range type of the slot's view (a typed buffer's: its SRV or UAV).
  const uint32_t view_type = range_view_type(type);
  const bool typed = type == kRangeTypedSrv || type == kRangeTypedUav;
  // A table CBV read as a raw buffer (kRangeRawCbv): its words read as a CBV's, its view made by
  // make_buffer as the raw SRV of the same bytes.
  const uint32_t read_type = type == kRangeRawCbv ? static_cast<uint32_t>(D3D12_DESCRIPTOR_RANGE_TYPE_CBV) : type;
  if (h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    timer.kind = kMakeSampler;
    if (w[0] == kRecordMagic && (w[1] & 0xFFFF) == kRecordSampler) {
      const uint32_t index = w[2], generation = w[3];
      if (index && index < n.samplers.size() && generation == 1) {
        d->CreateSampler(&n.samplers[index], h.cpu(i));
        present::check_removed(d, "CreateSampler", [&] { return present::describe_sampler(n.samplers[index]); });
        count(kMadeSampler);
        made = true;
      } else {
        count(kSamplerUnknown);
      }
    } else if (w[0] | w[1] | w[2] | w[3]) {
      count(kSamplerOther, [&] { return "words " + hex_bytes(w, 16); });
    }
  } else if (type == kRangeStructure) {
    // A slot the lifted program reads as a ray-tracing structure (its PSV0: mark_ranges): a
    // view of the host's structure at the address the title's descriptor names
    // (structure_address), else of the empty one, never the descriptor's own view (D3D12 walks
    // whatever the slot holds as a structure: a buffer view there faults).
    timer.kind = kMakeStructure;
    made = rt_structure_view(&h, i, structure_address(w), h.cpu(i));
    count(made ? kMadeStructure : kStructureLater);
  } else if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) {
    timer.kind = kMakeNull;
  } else if (BufferView ours; buffer_of(w, &ours)) {
    timer.kind = kMakeNative;
    if (typed && (ours.raw || ours.stride)) {
      count(kTypedOfUntyped, [&] { return std::string(ours.raw ? "raw" : "structured") + " view at 0x" + hex(ours.address) + " +" + std::to_string(ours.bytes); });
    }
    made = make_buffer(h, i, type == kRangeRawCbv ? kRangeRawCbv : view_type, ours);
  } else if (w[0] == kRecordMagic) {
    timer.kind = kMakeRecord;
    if ((w[1] & 0xFFFF) != kRecordNull) count(kRecordView, [&] { return "kind " + std::to_string(w[1] & 0xFFFF) + " as range type " + std::to_string(type); });
  } else if ((w[3] >> 30) == 0 && !(w[4] | w[5] | w[6] | w[7])) {
    // A buffer descriptor (V#) the title wrote itself, not through CreateShaderResourceView (its
    // engine writes console descriptors; an image's T# has type 8 or above in word 3's top
    // bits), or a CBV's (views.cpp): the view its fields describe. RDNA 2: base address 48 bits, stride 14 bits, the
    // number of records (elements by the stride, bytes without one): a structured view by the
    // stride, a raw view without one (the reference's book.rs reads them the same way).
    // A typed buffer's slot: a typed view in the V#'s format (make_title_typed).
    BufferView b;
    b.address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
    b.stride = (w[1] >> 16) & 0x3FFFu;
    timer.kind = kMakeTitleBuffer;
    count(kTitleBuffer, [&] { return "V# " + hex_bytes(w, 16); });
    if (typed) {
      made = make_title_typed(h, i, view_type, w, b);
    } else {
      b.raw = b.stride == 0;
      b.bytes = uint64_t{w[2]} * std::max(b.stride, 1u);
      b.kind = read_type;
      made = make_buffer(h, i, type, b);
    }
  } else if (read_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && (w[3] >> 30) == 0) {
    // A CBV range's slot: the console's program loads its first 4 dwords (a V#) and reads
    // through them; the other 16 bytes are no part of it, and the title leaves other words there
    // (run 18: 15,872 such slots made null, their V#s pointing into its 174 MiB GPU buffer).
    BufferView b;
    b.address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
    b.stride = (w[1] >> 16) & 0x3FFFu;
    b.raw = true;
    b.bytes = uint64_t{w[2]} * std::max(b.stride, 1u);
    b.kind = read_type;
    timer.kind = kMakeCbvWords;
    count(kCbvUpperWords, [&] { return "V# " + hex_bytes(w, 32); });
    made = make_buffer(h, i, type, b);
  } else if (read_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    count(kTextureOnCbv, [&] { return "slot " + std::to_string(i) + ": " + hex_bytes(w, 32); });
  } else if (typed) {
    // A typed buffer's slot holding an image's T# or other words: the program reads a buffer.
    count(kTypedNotBuffer, [&] { return "slot " + std::to_string(i) + ": " + hex_bytes(w, 32); });
  } else if (const uint32_t kind = w[3] >> 28; kind != 9 && kind != 10 && kind != 11 && kind != 13) {
    // Words of no texture kind the host makes (a T#'s type: 2D, 3D, cube or 2D array, as
    // texture_from_descriptor takes them): mostly constants the title keeps among its descriptors
    // (floats: 1.0 is 0x3f800000), rewritten every frame. Null, as the bindings would answer,
    // without asking them (run 54: 335,504 such asks).
    count(kNotTexture, [&] { return "words " + hex_bytes(w, 32); });
  } else if (bindings_words_name_no_texture(w)) {
    // Of a texture kind but describing none (mostly the title's constants whose top bits read as a
    // cube: 191,903 cube T#s asked of the bindings in run 1217-0117, again every 2 s, each under the
    // bindings' lock): null, as the bindings would answer, without asking them.
    count(kNoTextureWords, [&] { return "words " + hex_bytes(w, 32); });
  } else {
    timer.kind = kMakeTexture;
    TKey key;
    std::copy(w, w + 8, key.begin());
    std::unique_lock cache(n.cache_lock);
    if (defer && image_unknown(n, key)) {
      // Asked of the bindings apart from the lock (Native::defer): the slot keeps its view until
      // then, and what released views take back (its source, its aligned copy); its words zeroed,
      // it is found changed by the scan before the submission and made then.
      std::memset(h.words(i), 0, h.size);
      if (h.marked) descriptors_written(h.address + uint64_t{i} * h.size, h.size);
      set_source(s, old_source, old_gen);
      s.shadow.store(old_shadow, std::memory_order_release);
      s.shadow_gen.store(old_shadow_gen, std::memory_order_release);
      s.made.store(type + 1, std::memory_order_release);
      if (defer == 2) {
        const Native::Pending p{&h, h.address, i, type, key};
        const auto [at, fresh] = n.pending_at.try_emplace(h.address + uint64_t{i} * h.size, n.pending.size());
        if (fresh) n.pending.push_back(p);
        else n.pending[at->second] = p;
      }
      return;
    }
    // Timed under AMERICAS_CPU_TIMING only: two clock reads and an add to one shared line at every
    // texture slot made cost more than the lookup they timed when it found the image.
    const uint64_t t0 = cpu_timing_start();
    const Native::Image* image = image_of(n, key);
    if (t0) n.image_us.fetch_add((cpu_ticks() - t0) * 1000000 / ticks_per_second(), std::memory_order_relaxed);
    const uint32_t view = !image ? 0 : type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? image->views[2] : image->views[0];
    if (!view) cache.unlock();
    const D3D12_CPU_DESCRIPTOR_HANDLE from = view ? view_slot_twin(view) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    if (from.ptr) {
      d->CopyDescriptorsSimple(1, h.cpu(i), from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      present::check_removed(d, "CopyDescriptorsSimple", [&] { return present::describe_copy(1, h.cpu(i), from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); });
      set_source(s, view);
      add_user(n.copies[view], &h, i, [view](const Slot& slot) { return slot.source == view; });
      cache.unlock();
      count(type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? kMadeTextureUav : kMadeTextureSrv);
      made = true;
    } else {
      count(kTextureMissing, [&] { return "T# " + hex_bytes(w, 32); });
    }
  }
  if (t_need_alone) {  // left for the native lock alone (make_shadowed): unmade
    std::memset(h.words(i), 0, h.size);
    set_source(s, old_source, old_gen);
    s.shadow.store(old_shadow, std::memory_order_release);
    s.shadow_gen.store(old_shadow_gen, std::memory_order_release);
    return;
  }
  if (made) {
    s.null.store(0, std::memory_order_release);
    publish(h, i);
  } else {
    count(make_null(h, i, type) ? kMadeNull : kNullKept);
  }
  s.made.store(type + 1, std::memory_order_release);
  s.want.store(0, std::memory_order_release);
}

// Translated slots given back since the last call: host slots copied from them made null (and
// made again at their next use), cached T#s naming them forgotten.
// The passes of take_released (under the native lock, one at a time): numbered when they take
// the released views (under released_lock), and the last one done.
uint64_t g_release_taken = 0;                // released_lock
std::atomic<uint64_t> g_release_done{0};

// The native lock held alone, timed from the ask to the release (AMERICAS_CPU_TIMING): every
// bind's shared hold waits behind it.
struct Alone {
  CpuPart part;
  uint64_t t0;
  std::unique_lock<std::shared_mutex> g;
  Alone(Native& n, CpuPart p) : part(p), t0(cpu_timing_start()), g(n.lock) {}
  // Only if no one holds it now (housekeeping that can wait for a later pass): a request for it
  // alone waits for the shared holds (a scan's or the maker's making, milliseconds), and every
  // bind asking for it shared queues behind that request meanwhile (run binds-leave-3: 7-10 ms each).
  Alone(Native& n, CpuPart p, std::try_to_lock_t) : part(p), t0(cpu_timing_start()), g(n.lock, std::try_to_lock) {}
  bool held() const { return g.owns_lock(); }
  ~Alone() {
    if (!g.owns_lock()) return;
    g.unlock();
    cpu_timing_stop(part, t0);
  }
};

// Whether views were released since the last take_released (taken by a later pass otherwise).
bool released_waiting(Native& n) {
  std::lock_guard g(n.released_lock);
  return !n.released.empty();
}

void take_released(Native& n) {
  std::vector<uint32_t> released;
  uint64_t pass = 0;
  {
    std::lock_guard g(n.released_lock);
    released.swap(n.released);
    pass = ++g_release_taken;
  }
  // Done (below): every view released before this pass took them is null by then.
  struct Done {
    uint64_t pass;
    ~Done() { g_release_done.store(pass, std::memory_order_release); }
  } done{pass};
  for (const uint32_t index : released) {
    // A generation on: every slot still holding the view, listed or not (fills list none), is
    // stale from now (made_for), and no longer counted.
    view_block_entry(g_view_gens, index, true)->fetch_add(1, std::memory_order_acq_rel);
    if (std::atomic<uint32_t>* r = view_refs(index, false)) r->store(0, std::memory_order_relaxed);
    if (const auto it = n.copies.find(index); it != n.copies.end()) {
      for (const auto& [heap, slot] : it->second) {
        Slot& s = heap->slots[slot];
        if (s.source != index || !heap->live()) continue;
        make_null(*heap, slot, s.made ? s.made - 1 : 0);
        s.made.store(0, std::memory_order_release);
        set_source(s, 0);
        std::memset(heap->words(slot), 0, heap->size);  // (not made: zeros, so a scan makes it again)
        if (heap->marked) descriptors_written(heap->address + uint64_t{slot} * heap->size, heap->size);
      }
      n.copies.erase(it);
    }
    if (const auto it = n.image_keys.find(index); it != n.image_keys.end()) {
      for (const TKey& key : it->second) n.images.erase(key);
      n.image_keys.erase(it);
    }
  }
}

// The range type a heap slot of class CBV is made as: the raw view lifted programs read it by
// (kRangeRawCbv). Every lifted program's table CBVs are raw buffers (the installed .rs files hold no
// table CBV range: 10,822 raw ones in 4,231 programs, 2026-12-17), so a CBV made as a CBV is made
// again at its first bind: 11.7M slots made again of the same words in run 1217-0106, where 3.0M
// before the raw CBVs (run 1216-2122). Root CBVs take no heap slot.
constexpr uint32_t kHeapCbvType = kRangeRawCbv;

// What a slot a scan found changed is made as: a structure's or a typed buffer's as before (its
// bind said so), or its words unchanged since it was made; a buffer view as the title made it; else
// what the slot was made as before (a table's range type); else an SRV (what e7afa6cb declares for each of the 16 textures it picks by
// index). A table that reads it otherwise makes it so.
uint32_t scan_type(const HostHeap& h, uint32_t i, const uint32_t* w) {
  if (h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
  const Slot& s = h.slots[i];
  if (const uint32_t want = s.want) return want - 1;  // as a bind read it since its last make
  const uint32_t made = s.made;
  if (made == kRangeStructure + 1 || made == kRangeTypedSrv + 1 || made == kRangeTypedUav + 1 || made == kRangeRawCbv + 1) return made - 1;
  // Its words as it was made from: as it was made (a bind made them as the type its range reads; made
  // over as the title's type, a list already recorded read it as a type its range does not have).
  if (made && std::memcmp(h.words(i), w, h.size) == 0) return made - 1;
  BufferView b;
  if (buffer_of(w, &b)) return b.kind == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? kHeapCbvType : b.kind;
  return s.made ? s.made - 1 : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
}

// The slots of [first, end) whose title words differ from their shadow, into `out`: how many, or
// -1 when the title's memory there could not be read. Page by page (4 KiB of each side compared at
// once; a page that differs, slot by slot), on the title's memory where it is: no copy.
int64_t changed_slots(const uint8_t* title, const uint8_t* shadow, uint32_t size, uint32_t first, uint32_t end, uint32_t* out) {
  constexpr uint64_t kPage = 4096;
  const uint64_t bytes = uint64_t{end - first} * size;
  int64_t n = 0;
  __try {
    for (uint64_t at = 0; at < bytes; at += kPage) {
      const uint64_t len = std::min(kPage, bytes - at);
      if (std::memcmp(title + at, shadow + at, len) == 0) continue;
      for (uint64_t s = at; s < at + len; s += size) {
        if (std::memcmp(title + s, shadow + s, size) != 0) out[n++] = first + static_cast<uint32_t>(s / size);
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -1;
  }
  return n;
}

// What a scan compares of a heap, taken under the native lock and compared without it: the title
// heap's place and the arrays (its own references, kept whatever the heap does meanwhile).
struct HeapView {
  HostHeap* heap = nullptr;  // compared again by address and serial before it is used
  uint64_t address = 0, serial = 0;
  uint32_t generation = 0, size = 0, total = 0;
  std::shared_ptr<uint32_t[]> shadow, found;
  bool marked = false, compare_all = false;
};

// `slots` (ascending) laid out as compare_heap lays out what it finds: in v.found, each chunk of
// kScanChunk slots in its part; returns the counts.
std::vector<int64_t> place_found(const HeapView& v, const std::vector<uint32_t>& slots);

constexpr uint32_t kScanChunk = 16384;  // slots (512 KiB of views)

// The slots of the heap whose title slot holds something else than it was made from (zeros for a
// slot not made), into v.found: how many in each chunk of kScanChunk slots (-1: unreadable). Over
// all cores, without the native lock: binds look and make meanwhile (a slot made meanwhile may be
// found changed and made again, as when the title writes it during a scan). `compare_us`: its time.
std::vector<int64_t> compare_heap(const HeapView& v, uint64_t* compare_us) {
  const auto t0 = std::chrono::steady_clock::now();
  constexpr uint32_t kChunk = kScanChunk;
  const uint32_t chunks = (v.total + kChunk - 1) / kChunk;
  std::vector<int64_t> found(chunks, 0);
  std::vector<uint32_t> order(chunks);
  std::iota(order.begin(), order.end(), 0u);
  const auto* title = reinterpret_cast<const uint8_t*>(v.address);
  const auto* shadow = reinterpret_cast<const uint8_t*>(v.shadow.get());
  std::for_each(std::execution::par, order.begin(), order.end(), [&](uint32_t c) {
    const uint32_t first = c * kChunk, end = std::min(v.total, first + kChunk);
    found[c] = changed_slots(title + uint64_t{first} * v.size, shadow + uint64_t{first} * v.size, v.size, first, end, v.found.get() + first);
  });
  *compare_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
  return found;
}

std::vector<int64_t> place_found(const HeapView& v, const std::vector<uint32_t>& slots) {
  std::vector<int64_t> counts((v.total + kScanChunk - 1) / kScanChunk, 0);
  for (const uint32_t i : slots) {
    if (i >= v.total) continue;
    const uint32_t c = i / kScanChunk;
    v.found[uint64_t{c} * kScanChunk + static_cast<uint64_t>(counts[c]++)] = i;
  }
  return counts;
}

// Makes `count` slots a scan found (`indices`) with the native lock shared, as a bind makes its
// slots: each under its stripe lock; texture slots of T#s not known yet noted in `pending`
// (defer 2). A slot that needs the lock alone (t_need_alone) is left unmade and put in `alone`.
void make_found_shared(Native& n, HostHeap& h, const uint32_t* indices, uint32_t count, std::vector<uint32_t>& alone) {
  t_shared_make = true;
  struct Done {
    ~Done() { t_shared_make = false; }
  } done;
  for (uint32_t k = 0; k < count; ++k) {
    const uint32_t i = indices[k];
    uint32_t w[8] = {};
    read_title(h.address + uint64_t{i} * h.size, w, h.size);
    std::lock_guard one(n.stripe_of(h, i));
    t_need_alone = false;
    make_slot(n, h, i, scan_type(h, i, w), 2);
    if (t_need_alone) alone.push_back(i);
  }
}

}  // namespace

void native_note_buffer(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t bytes, uint32_t format, uint32_t stride, bool raw) {
  Native& n = native();
  n.buffer_views.fetch_add(1, std::memory_order_relaxed);
  if (bytes >= kBufferBytesLimit) {  // more than any title memory holds
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
      logf("native: a buffer view of %llu bytes at 0x%s: made of the first 2^40", static_cast<unsigned long long>(bytes), hex(address).c_str());
    }
    bytes = kBufferBytesLimit - 1;
  }
  // The V# (words 0-3, encode_buffer_descriptor) holds the address; the rest goes after the tag.
  words[4] = kNativeTag;
  words[5] = static_cast<uint32_t>(bytes);
  words[6] = static_cast<uint32_t>(bytes >> 32) | (kind & 3u) << 8 | (raw ? 1u : 0u) << 10 | (raw ? 0u : format) << 16;
  words[7] = raw ? 0u : stride;
}

uint64_t native_note_sampler(const D3D12_SAMPLER_DESC& desc) {
  Native& n = native();
  std::array<uint8_t, sizeof(D3D12_SAMPLER_DESC)> key{};
  std::memcpy(key.data(), &desc, sizeof desc);
  Alone g(n, kCpuAloneSamplers);
  const auto [it, added] = n.sampler_index.emplace(key, static_cast<uint32_t>(n.samplers.size()));
  if (added) n.samplers.push_back(desc);
  return uint64_t{it->second} | (uint64_t{1} << 32);
}

D3D12_SAMPLER_DESC sampler_desc_from_x(const uint32_t* x) {
  // D3D12XBOX_SAMPLER_DESC (d3d12_xs.h, the SDK's CreateSamplerX page): flags, magnification,
  // minification and mip filters, z filter, filter mode, address U V W, min and max LOD, mip
  // bias, a second mip bias, max anisotropy, anisotropy bias and threshold, comparison, border
  // colour, then performance and min-mip fields.
  D3D12_SAMPLER_DESC d{};
  float f[4];
  const uint32_t mag = x[1], min = x[2], mip = x[3], mode = x[5];
  const uint32_t compare = x[16];
  const bool comparison = compare > D3D12_COMPARISON_FUNC_NEVER && compare <= D3D12_COMPARISON_FUNC_ALWAYS;
  const uint32_t reduction = mode == 1 ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM
                             : mode == 2 ? D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
                             : comparison ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON
                                          : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
  if (mag >= 2 || min >= 2) {
    d.Filter = static_cast<D3D12_FILTER>(D3D12_ENCODE_ANISOTROPIC_FILTER(reduction));
    d.MaxAnisotropy = std::clamp<uint32_t>(x[13], 1, 16);
  } else {
    d.Filter = static_cast<D3D12_FILTER>(D3D12_ENCODE_BASIC_FILTER(min == 1 ? 1 : 0, mag == 1 ? 1 : 0, mip == 2 ? 1 : 0, reduction));
    d.MaxAnisotropy = 1;
  }
  d.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(x[6]);
  d.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(x[7]);
  d.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(x[8]);
  std::memcpy(&d.MinLOD, &x[9], 4);
  std::memcpy(&d.MaxLOD, &x[10], 4);
  std::memcpy(&d.MipLODBias, &x[11], 4);
  if (mip == 0) d.MaxLOD = d.MinLOD;  // no mip filter: the base level
  d.ComparisonFunc = comparison ? static_cast<D3D12_COMPARISON_FUNC>(compare) : D3D12_COMPARISON_FUNC_NEVER;
  std::memcpy(f, &x[17], sizeof f);
  std::memcpy(d.BorderColor, f, sizeof f);
  return d;
}

// The host heap behind the title heap at `address` let go (its title heap released, or a new one
// made at the same address): no list of copies or shadow names its slots any more, and its
// descriptor heap is kept until no list that may have bound it can still run
// (bindings_release_after_lists). Released at once, held lists set it on the GPU afterwards and
// read freed descriptors. Under n.lock.
static void forget_heap(Native& n, std::map<uint64_t, std::unique_ptr<HostHeap>>::iterator it) {
  const HostHeap* gone = it->second.get();
  if (gone->marked) descriptor_marks_heap_gone(it->first);
  drop_sources(*it->second);
  for (auto& [index, list] : n.copies) std::erase_if(list, [&](const auto& e) { return e.first == gone; });
  for (auto& sh : n.shadows) {
    if (sh) std::erase_if(sh->slots, [&](const auto& e) { return e.first == gone; });
  }
  note_heap_range(it->first, 0, 0, 0, 0);
  {
    std::unique_lock g(g_places_lock);
    g_places_epoch.fetch_add(1, std::memory_order_acq_rel);
    g_places.erase(it->first);
  }
  if (it->second->heap) bindings_release_after_lists(std::shared_ptr<void>(std::make_shared<ComPtr<ID3D12DescriptorHeap>>(std::move(it->second->heap))));
  n.heaps_epoch.fetch_add(1, std::memory_order_relaxed);
  n.heaps.erase(it);
}

static void start_descriptor_maker();

void native_heap_made(uint64_t address, uint32_t count, uint32_t type, bool visible) {
  if (!count || type > D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
  if (!visible && type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;  // (CPU-only samplers: made from their words where copied)
  Native& n = native();
  auto h = std::make_unique<HostHeap>();
  h->address = address;
  h->count = count;
  h->type = type;
  h->visible = visible;
  h->size = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 16 : 32;
  std::lock_guard g(n.lock);
  h->serial = n.next_heap_serial++;
  if (const auto it = n.heaps.find(address); it != n.heaps.end()) forget_heap(n, it);
  if (visible && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) h->marked = descriptor_marks_heap(address, count);
  if (h->marked) start_descriptor_maker();
  n.heaps_epoch.fetch_add(1, std::memory_order_relaxed);
  n.heaps[address] = std::move(h);
}

void native_heap_gone(uint64_t address) {
  Native& n = native();
  std::lock_guard g(n.lock);
  if (const auto it = n.heaps.find(address); it != n.heaps.end()) forget_heap(n, it);
}

uint64_t native_release_epoch() { return g_release_done.load(std::memory_order_acquire); }

void native_views_named_again(std::vector<uint32_t>& out) {
  if (!g_named_any.exchange(false, std::memory_order_acq_rel)) return;
  const uint32_t blocks = g_named_blocks.load(std::memory_order_acquire);
  for (uint32_t b = 0; b < blocks; ++b) {
    std::atomic<uint64_t>* p = g_named[b].load(std::memory_order_acquire);
    if (!p) continue;
    for (uint32_t w = 0; w < kNamedBlock / 64; ++w) {
      if (!p[w].load(std::memory_order_relaxed)) continue;
      uint64_t bits = p[w].exchange(0, std::memory_order_acq_rel);
      while (bits) {
        const unsigned long bit = static_cast<unsigned long>(std::countr_zero(bits));
        bits &= bits - 1;
        out.push_back(b * kNamedBlock + w * 64 + bit);
      }
    }
  }
}

uint32_t native_view_refs(uint32_t index) {
  const std::atomic<uint32_t>* r = view_refs(index, false);
  return r ? r->load(std::memory_order_relaxed) : 0;
}

std::string native_fault_owner(uint64_t va) {
  std::vector<HeapRange> ranges;
  {
    std::lock_guard g(g_ranges_lock);
    ranges = g_ranges;
  }
  std::string out;
  for (const HeapRange& r : ranges) {
    if (!r.step) continue;
    if (va >= r.start && va < r.end) {
      out += "in the host heap behind title 0x" + hex(r.title) + " at slot " + std::to_string((va - r.start) / r.step) + "; ";
    } else if (va >= r.end && va - r.end < (uint64_t{1} << 32)) {
      out += "past the host heap behind title 0x" + hex(r.title) + " (" + std::to_string(r.count) + " slots) by " + format_bytes(va - r.end) +
             ": slot " + std::to_string((va - r.start) / r.step) + "; ";
    } else if (va < r.start && r.start - va < (uint64_t{1} << 30)) {
      out += format_bytes(r.start - va) + " before the host heap behind title 0x" + hex(r.title) + "; ";
    }
  }
  return out;
}

uint64_t native_release_mark() {
  Native& n = native();
  std::lock_guard g(n.released_lock);
  return g_release_taken;
}

uint64_t native_view_slot_released(uint32_t index) {
  if (!index) return 0;
  Native& n = native();
  std::lock_guard g(n.released_lock);
  n.released.push_back(index);
  return g_release_taken;  // the pass that takes it is a later one
}

// The shadows `stale` (indices) refreshed in `list` before its draw or dispatch: those not copied
// in it since its last barrier or memory copy, copied now, in the list's order (the title's bytes
// as the GPU has them when it reaches this draw or dispatch). Under the native lock, shared or alone.
// The shadow state of `list`, which the calling thread records: its entry, found under
// fresh_lock once per list the thread turns to, then kept by the thread (entries are never erased).
static Native::ListShadows& list_shadows(Native& n, const ID3D12GraphicsCommandList* list) {
  thread_local const ID3D12GraphicsCommandList* t_list = nullptr;
  thread_local Native::ListShadows* t_fresh = nullptr;
  if (t_list != list || !t_fresh) {
    std::lock_guard f(n.fresh_lock);
    t_fresh = &n.fresh[list];
    t_list = list;
  }
  return *t_fresh;
}

static void refresh_shadows(Native& n, const std::vector<uint32_t>& stale, ID3D12GraphicsCommandList* list,
                            std::vector<std::shared_ptr<void>>* keep) {
  if (stale.empty()) return;
  // Those copied in this list since its last barrier are skipped without a lock: nearly all (run
  // fills-unlisted-2: 134,142 copies in lists for ~540,000 refreshes in the world, each 11.3 us,
  // most of it waiting for the cache lock and fresh_lock).
  Native::ListShadows& fresh = list_shadows(n, list);
  thread_local std::vector<std::pair<uint32_t, uint32_t>> due;  // index, generation
  due.clear();
  uint64_t again = 0;
  for (const uint32_t k : stale) {
    const uint32_t gen = shadow_gen(k + 1);
    const auto [at, first] = fresh.copied.try_emplace(uint64_t{gen} << 32 | k, fresh.epoch);
    if (!first) {
      if (at->second == fresh.epoch) continue;  // copied since the list's last barrier
      at->second = fresh.epoch;
      ++again;
    }
    due.emplace_back(k, gen);
  }
  if (due.empty()) return;
  if (again) n.shadow_list_again.fetch_add(again, std::memory_order_relaxed);
  const uint64_t timed = cpu_timing_start();
  struct Stop {
    uint64_t t0;
    ~Stop() { cpu_timing_stop(kCpuShadowCopies, t0); }
  } stop{timed};
  const uint32_t generation = present::gpu_generation();
  std::vector<std::pair<ID3D12Resource*, std::vector<uint32_t>>> by_dst;
  std::shared_lock cache(n.cache_lock);  // read only (binds with the native lock shared make shadows: alone)
  {
    const uint64_t now = GetTickCount64();
    for (const auto& [k, gen] : due) {
      Native::Shadow* sh = k < n.shadows.size() ? n.shadows[k].get() : nullptr;
      if (!sh || !sh->dst || !sh->src || sh->generation != generation || shadow_gen(k + 1) != gen) {
        fresh.copied.erase(uint64_t{gen} << 32 | k);  // not copied: asked again at its next read
        continue;
      }
      sh->used = true;  // bound (native_record_shadows gives back those not bound for a while)
      sh->last_use = now;
      if (keep) keep->push_back(sh->users);  // its place outlives this list
      sh->copied = true;  // (atomic: native_record_shadows reads it with the native lock shared)
      auto it = std::find_if(by_dst.begin(), by_dst.end(), [&](const auto& e) { return e.first == sh->dst; });
      if (it == by_dst.end()) it = by_dst.insert(by_dst.end(), {sh->dst, {}});
      it->second.push_back(k);
    }
  }
  const int64_t gpu_timed = by_dst.empty() ? -1 : timing_begin(list, [] { return std::string("ours: buffer views' shadow copies in lists"); });
  struct GpuStop {
    ID3D12GraphicsCommandList* list;
    int64_t n;
    ~GpuStop() { timing_end(list, n); }
  } gpu_stop{list, gpu_timed};
  for (const auto& [dst, list_of] : by_dst) {
    shadow_barrier(list, dst, true);
    for (const uint32_t k : list_of) {
      Native::Shadow& sh = *n.shadows[k];
      list->CopyBufferRegion(dst, sh.dst_offset, sh.src, sh.src_offset, sh.bytes);
      ++n.shadow_list_copies;
      n.shadow_copied_bytes += sh.bytes;
      ++n.shadow_kind_copies[sh.kind];
      n.shadow_kind_bytes[sh.kind] += sh.bytes;
    }
    shadow_barrier(list, dst, false);
  }
}

namespace {

// The host heap holding title address `at` (a whole slot), its slot in `*slot`; null when none.
HostHeap* heap_at(Native& n, uint64_t at, uint32_t* slot) {
  const auto it = n.heaps.upper_bound(at);
  if (it == n.heaps.begin()) return nullptr;
  HostHeap& h = *std::prev(it)->second;
  const uint64_t off = at - h.address;
  if (off >= uint64_t{h.count} * h.size || off % h.size) return nullptr;
  *slot = static_cast<uint32_t>(off / h.size);
  return &h;
}

// heap_at through the thread's last two heaps (with the native lock held, shared or alone; the
// cache holds while `heaps` is unchanged): the title's fills name the same table and record heaps
// fill after fill, and each looked them up in the map (run 1218-1734: 1% of the CPU's running
// samples in heap_at).
HostHeap* heap_at_cached(Native& n, uint64_t at, uint32_t* slot) {
  struct Cache {
    uint64_t epoch = 0;
    HostHeap* heap[2] = {};
    int next = 0;
  };
  thread_local Cache c;
  const uint64_t epoch = n.heaps_epoch.load(std::memory_order_relaxed);
  if (c.epoch != epoch) c = Cache{epoch};
  for (HostHeap* h : c.heap) {
    if (h && at >= h->address) {
      const uint64_t off = at - h->address;
      if (off < uint64_t{h->count} * h->size) {
        if (off % h->size) return nullptr;
        *slot = static_cast<uint32_t>(off / h->size);
        return h;
      }
    }
  }
  HostHeap* h = heap_at(n, at, slot);
  if (h) {
    c.heap[c.next] = h;
    c.next ^= 1;
  }
  return h;
}

bool usable(const HostHeap& h, uint32_t generation) { return h.live() && h.generation == generation && h.slots; }

// Host heap `h` made on this device: with the native lock alone, only when it is not (its first
// use, a reattach). The caller holds no hold of the lock.
void make_ready(Native& n, uint64_t address) {
  Alone g(n, kCpuAloneHeaps);
  uint32_t slot = 0;
  if (HostHeap* h = heap_at(n, address, &slot)) ready(*h);
}

// Slot i of `h` as `want` reads it: made so, or made as the same class of view where the view
// does not depend on the range's typing (our buffer views are made as the title described them,
// typed or not: a typed range of the class reads the same view).
bool made_for(const HostHeap& h, uint32_t i, uint32_t want) {
  const Slot& s = h.slots[i];
  const uint32_t made = s.made;
  if (!source_current(s)) return false;
  if (made == want + 1) return true;
  if (!made || s.null) return false;
  const uint32_t m = made - 1;
  const bool srv = (m == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || m == kRangeTypedSrv) && (want == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || want == kRangeTypedSrv);
  const bool uav = (m == D3D12_DESCRIPTOR_RANGE_TYPE_UAV || m == kRangeTypedUav) && (want == D3D12_DESCRIPTOR_RANGE_TYPE_UAV || want == kRangeTypedUav);
  return (srv || uav) && h.words(i)[4] == kNativeTag;
}

// The range type a slot of class `type` is made as from its words: a structure's record as a
// structure (its view follows the builds: rt_structure_view), a CBV as kHeapCbvType, else `type`.
uint32_t make_type_of(const uint32_t* w, uint32_t type) {
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) return kHeapCbvType;
  return type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && w[0] == kRecordMagic && (w[1] & 0xFFFF) == kRecordStructure ? kRangeStructure : type;
}

// Whether a slot made as range type `made` serves a slot of make type `want`: the same view class,
// and a raw CBV only for a raw CBV (its view, a raw SRV of the CBV's bytes, is not the SRV a V#
// of the same words makes).
bool same_make_class(uint32_t made, uint32_t want) {
  if ((made == kRangeRawCbv) != (want == kRangeRawCbv)) return false;
  return range_view_type(made) == range_view_type(want);
}

// Slot r of `from` holds the view of title words `w` (it was made from them on this device), as a
// view of class `cls` (-1: any): its twin may be copied. Not a structure's (each slot of those is
// remade as the builds move: rt_structure_view).
bool holds(const HostHeap& from, uint32_t r, const uint32_t* w, int cls) {
  const Slot& s = from.slots[r];
  const uint32_t made = s.made;
  if (!made || made == kRangeStructure + 1 || !source_current(s)) return false;
  if (cls >= 0 && !same_make_class(made - 1, static_cast<uint32_t>(cls))) return false;
  return std::memcmp(from.words(r), w, from.size) == 0;
}

// Slot i of `to` takes slot r of `from`'s view: the twin's descriptor copied (the PC's
// CopyDescriptorsSimple from a CPU-only heap) and shown, and what the slot was made from with it
// (its words, range type, null, texture view and shadow, whose users it joins). Both slots' stripes
// held, the native lock shared. `listed`: the slot joins its texture view's users, which a release
// makes null (a copy's: persistent tables, read by ranges no bind looks at whole). A fill's slot does
// not (the PC's way: a table filled for the draw after it, its texture alive while lists that read
// it are; noting each cost 6.7 us under the cache lock, run fill-timers): should the view be released
// and the table bound again unfilled, its generation is stale and no bind takes it as made.
void copy_slot(Native& n, HostHeap& to, uint32_t i, const HostHeap& from, uint32_t r, bool listed) {
  ID3D12Device* d = device();
  if (!d) return;
  Slot& t = to.slots[i];
  const Slot& f = from.slots[r];
  t.made.store(0, std::memory_order_release);  // (made again below: a look meanwhile finds it unmade)
  d->CopyDescriptorsSimple(1, to.cpu(i), from.cpu(r), static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(to.type));
  publish(to, i);
  std::memcpy(to.words(i), from.words(r), to.size);
  t.null.store(f.null.load(std::memory_order_relaxed), std::memory_order_release);
  const uint32_t view = f.source, gen = f.source_gen, shadow = f.shadow;
  if (!listed) {
    // A fill's slot: in no users list, its generations say (made_for); the bind after the fill
    // marks its shadow used and keeps it for its list (refresh_shadows).
    set_source(t, view, gen);
    t.shadow.store(shadow, std::memory_order_release);
    t.shadow_gen.store(f.shadow_gen.load(std::memory_order_relaxed), std::memory_order_release);
  } else if (view || t.source || shadow || t.shadow) {
    const uint64_t users = cpu_timing_start();
    struct Stop {
      uint64_t t0;
      ~Stop() { cpu_timing_stop(kCpuFillUsers, t0); }
    } stop{users};
    std::lock_guard cache(n.cache_lock);
    set_source(t, view, gen);
    if (view) add_user(n.copies[view], &to, i, [view](const Slot& slot) { return slot.source == view; });
    t.shadow.store(shadow, std::memory_order_release);
    t.shadow_gen.store(f.shadow_gen.load(std::memory_order_relaxed), std::memory_order_release);
    if (shadow && shadow <= n.shadows.size() && n.shadows[shadow - 1]) {
      Native::Shadow& sh = *n.shadows[shadow - 1];
      sh.used = true;
      sh.last_use = GetTickCount64();
      add_user(sh.slots, &to, i, [shadow](const Slot& slot) { return slot.shadow == shadow; });
    }
  }
  t.want.store(0, std::memory_order_release);
  t.made.store(f.made.load(std::memory_order_relaxed), std::memory_order_release);
}

// Slot i of `to` holds what copy_slot from slot r of `from` would give it already: the same words,
// made as the record's slot is, from the same texture view and shadow at the same generations,
// not asked for as another type since. The title fills its tables from its descriptor rings, and a
// ring's slot is often filled again with the record it held (run 1217-2337: 163 million entries
// copied, 4 s of the recording threads' CPU in each 5); such a slot needs no copy (fills to the GPU
// heap are seen by lists recorded after them, and this slot's view has not changed).
bool already_copied(const HostHeap& to, uint32_t i, const HostHeap& from, uint32_t r) {
  const Slot& t = to.slots[i];
  const Slot& f = from.slots[r];
  return t.made.load() == f.made.load() && t.want.load() == 0 && t.null.load() == f.null.load() && t.source.load() == f.source.load() &&
         t.source_gen.load() == f.source_gen.load() && t.shadow.load() == f.shadow.load() &&
         t.shadow_gen.load() == f.shadow_gen.load() && std::memcmp(to.words(i), from.words(r), to.size) == 0;
}

// Two slots' stripes, held together (one when they share it).
struct TwoStripes {
  std::unique_lock<Native::Stripe> a, b;
  TwoStripes(Native::Stripe& x, Native::Stripe& y) {
    if (&x == &y) {
      a = std::unique_lock(x);
    } else {
      std::lock(x, y);
      a = std::unique_lock(x, std::adopt_lock);
      b = std::unique_lock(y, std::adopt_lock);
    }
  }
};

// Slot i of `h` made as `type` with the native lock shared, under its stripe (held by the caller);
// left to the maker or the scan when it needs the lock alone (a shadow of an earlier device).
void make_shared_slot(Native& n, HostHeap& h, uint32_t i, uint32_t type) {
  t_need_alone = false;
  make_slot(n, h, i, type, 1);
  if (t_need_alone && h.marked) descriptors_written(h.address + uint64_t{i} * h.size, h.size);
  t_need_alone = false;
}

struct SharedMake {
  SharedMake() { t_shared_make = true; }
  ~SharedMake() { t_shared_make = false, t_need_alone = false; }
};

}  // namespace

void native_view_written(uint64_t dest, uint32_t type) {
  if (!dest) return;
  Native& n = native();
  const uint32_t generation = present::gpu_generation();
  for (int attempt = 0; attempt < 2; ++attempt) {
    {
      std::shared_lock r(n.lock);
      uint32_t i = 0;
      HostHeap* h = heap_at(n, dest, &i);
      if (!h) return;
      if (usable(*h, generation)) {
        uint32_t w[8] = {};
        if (!read_title(dest, w, h->size)) return;
        const SharedMake shared;
        std::lock_guard one(n.stripe_of(*h, i));
        make_shared_slot(n, *h, i, h->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER : make_type_of(w, type));
        n.view_calls.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (h->failed && h->generation == generation) return;
    }
    if (!device()) return;
    make_ready(n, dest);
  }
}

void native_views_copied(uint64_t dest, uint64_t src, uint32_t count, uint32_t heap_type) {
  if (!dest || !src || !count) return;
  Native& n = native();
  const uint32_t generation = present::gpu_generation();
  const uint32_t size = heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 16 : 32;
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool unready = false;
    {
      std::shared_lock r(n.lock);
      const SharedMake shared;
      for (uint32_t k = 0; k < count; ++k) {
        uint32_t i = 0, j = 0;
        HostHeap* to = heap_at(n, dest + uint64_t{k} * size, &i);
        if (!to || to->size != size) continue;
        if (!usable(*to, generation)) {
          unready = !(to->failed && to->generation == generation);
          break;
        }
        uint32_t w[8] = {};
        if (!read_title(dest + uint64_t{k} * size, w, size)) continue;
        HostHeap* from = heap_at(n, src + uint64_t{k} * size, &j);
        if (from && from->type == to->type && usable(*from, generation)) {
          const TwoStripes held(n.stripe_of(*to, i), n.stripe_of(*from, j));
          if (holds(*from, j, w, -1)) {
            copy_slot(n, *to, i, *from, j, true);
            n.copies_copied.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          const uint32_t made = from->slots[j].made;
          make_shared_slot(n, *to, i, made ? made - 1 : scan_type(*to, i, w));
          n.copies_made.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        std::lock_guard one(n.stripe_of(*to, i));
        make_shared_slot(n, *to, i, scan_type(*to, i, w));
        n.copies_made.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (!unready || !device()) return;
    make_ready(n, dest);
  }
}

void native_table_filled(uint64_t table, const FillEntry* entries, size_t count) {
  if (!count) return;
  Native& n = native();
  const uint64_t timed = cpu_timing_start();
  const uint32_t generation = present::gpu_generation();
  static constexpr uint32_t kClass[3] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, D3D12_DESCRIPTOR_RANGE_TYPE_CBV};
  uint64_t kept = 0, copied = 0, record_made = 0, other = 0, image = 0, elsewhere = 0;
  {
    const uint64_t waited = cpu_timing_start();
    std::shared_lock r(n.lock);
    cpu_timing_stop(kCpuFillLockWait, waited);
    uint32_t first = 0;
    HostHeap* h = heap_at_cached(n, table, &first);
    if (!h || !h->visible || h->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !usable(*h, generation)) {
      // Not made yet (the first frames, a reattach): the slots marked, made by the maker or the scan.
      for (size_t k = 0; k < count; ++k) descriptors_written(table + uint64_t{entries[k].slot} * 32, 32);
      n.fill_unready.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const SharedMake shared;
    // The records' heap: a fill's records are mostly in one (the title's descriptor ring), found
    // once and not by a walk of the heaps' map an entry (the map holds while the lock is shared).
    HostHeap* last_from = nullptr;
    const auto record_heap = [&](uint64_t at, uint32_t* slot) -> HostHeap* {
      if (last_from && at >= last_from->address) {
        const uint64_t off = at - last_from->address;
        if (off < uint64_t{last_from->count} * last_from->size) {
          if (off % last_from->size) return nullptr;
          *slot = static_cast<uint32_t>(off / last_from->size);
          return last_from;
        }
      }
      HostHeap* found = heap_at_cached(n, at, slot);
      if (found) last_from = found;
      return found;
    };
    for (size_t k = 0; k < count; ++k) {
      const FillEntry& e = entries[k];
      const uint32_t i = first + e.slot;
      if (i >= h->count || e.run > 2) continue;
      const uint32_t run_class = kClass[e.run];
      const uint32_t cls = run_class == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? kHeapCbvType : run_class;  // as the record's slot is made
      uint32_t w[8] = {};
      if (!read_title(h->address + uint64_t{i} * 32, w, 32)) continue;
      const uint32_t type = make_type_of(w, run_class);
      uint32_t j = 0;
      HostHeap* from = record_heap(e.record, &j);  // (the image's null records too: copied when their view was made)
      if (from && from->type == h->type && type != kRangeStructure && usable(*from, generation) && !(from == h && j == i)) {
        const TwoStripes held(n.stripe_of(*h, i), n.stripe_of(*from, j));
        if (holds(*from, j, w, static_cast<int>(cls))) {
          if (already_copied(*h, i, *from, j)) {
            ++kept;
            continue;
          }
          copy_slot(n, *h, i, *from, j, false);
          ++copied;
          continue;
        }
        // The record's slot not made from these words (new, or written since by a store no call
        // names): made now as the run's class, then copied. One made as another class (a view read
        // both ways) is left as it is; the table's slot made from the words.
        const uint32_t made = from->slots[j].made;
        if (!made || same_make_class(made - 1, cls)) {
          make_shared_slot(n, *from, j, cls);
          if (holds(*from, j, w, static_cast<int>(cls))) {
            copy_slot(n, *h, i, *from, j, false);
            ++record_made;
            continue;
          }
        }
        make_shared_slot(n, *h, i, type);
        ++other;
        continue;
      }
      std::lock_guard one(n.stripe_of(*h, i));
      make_shared_slot(n, *h, i, type);
      ++(e.image ? image : elsewhere);
    }
  }
  n.fills.fetch_add(1, std::memory_order_relaxed);
  n.fill_entries.fetch_add(count, std::memory_order_relaxed);
  n.fill_kept.fetch_add(kept, std::memory_order_relaxed);
  n.fill_copied.fetch_add(copied, std::memory_order_relaxed);
  n.fill_record_made.fetch_add(record_made, std::memory_order_relaxed);
  n.fill_other_class.fetch_add(other, std::memory_order_relaxed);
  n.fill_image.fetch_add(image, std::memory_order_relaxed);
  n.fill_elsewhere.fetch_add(elsewhere, std::memory_order_relaxed);
  cpu_timing_stop(kCpuTableFills, timed);
}

// A bind's tables, looked at only: true when every slot they read is made as they read it, in a
// host heap made on this device, with the shadows those slots are made on in `shadows`; false at
// the first that is not, or at a table unset, outside the heaps, past its host heap or unbounded
// (the full pass makes and counts those). Under the native lock shared.
enum MadeCause { kAllMade, kCauseUnset, kCauseOutside, kCauseHeap, kCauseUnbounded, kCausePast, kCauseNever, kCauseRetyped };
constexpr const char* kCauseNames[8] = {"all made", "a table not set", "a table outside the heaps", "its host heap not made on this device",
                                        "an unbounded range", "a slot past the host heap", "a slot never made",
                                        "a slot made as another range type"};

static MadeCause tables_made(const Native& n, const RootSignatureDesc& rs, const uint64_t* args, size_t params, std::vector<uint32_t>& shadows) {
  const uint32_t generation = present::gpu_generation();
  // The slots looked at, counted once a call (a count each range was 0.55% of the CPU's running
  // samples in the stress flight, run 1218-0552).
  struct Looked {
    const Native& n;
    uint64_t slots = 0;
    ~Looked() {
      if (slots) n.slots_looked.fetch_add(slots, std::memory_order_relaxed);
    }
  } looked{n};
  for (size_t k = 0; k < params; ++k) {
    const RootParameter& p = rs.parameters[k];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.empty()) continue;
    const uint64_t handle = args[k];
    if (!handle) return kCauseUnset;
    const auto it = n.heaps.upper_bound(handle);
    if (it == n.heaps.begin()) return kCauseOutside;
    const HostHeap& h = *std::prev(it)->second;
    if (handle - h.address >= uint64_t{h.count} * h.size) return kCauseOutside;
    if (!h.heap || h.generation != generation) return kCauseHeap;
    const uint32_t first = static_cast<uint32_t>((handle - h.address) / h.size);
    uint32_t at = 0;
    for (const RootRange& r : p.ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      if (r.count == UINT32_MAX) return kCauseUnbounded;
      for (uint32_t j = 0; j < r.count; ++j) {
        const uint64_t slot = uint64_t{first} + start + j;
        if (slot >= h.count) break;
        if (slot >= h.host_count) return kCausePast;
        const Slot& s = h.slots[slot];
        if (const uint32_t want = range_make_type(r, j); !made_for(h, static_cast<uint32_t>(slot), want)) {
          if (h.marked && s.want == want + 1) continue;  // left to the maker by a bind as this type (no shadow yet)
          if (!s.made) return kCauseNever;
          if (s.made <= 4 && want < 4) n.bind_retyped[s.made - 1][want].fetch_add(1, std::memory_order_relaxed);
          return kCauseRetyped;
        }
        if (s.shadow) shadows.push_back(s.shadow - 1);
      }
      looked.slots += r.count;
      at = start + r.count;
    }
  }
  return kAllMade;
}

// Shadows `stale` bound with no list: marked bound, so native_record_shadows keeps them.
static void mark_bound(Native& n, const std::vector<uint32_t>& stale) {
  if (stale.empty()) return;
  const uint64_t now = GetTickCount64();
  std::shared_lock cache(n.cache_lock);  // (used and last_use: atomic)
  for (const uint32_t k : stale) {
    if (k < n.shadows.size() && n.shadows[k]) n.shadows[k]->used = true, n.shadows[k]->last_use = now;
  }
}

// A bind's slots made with the native lock shared (Native::lock): its tables' slots made as
// another range type than read, or never made, each under its stripe lock, texture slots of T#s
// not known yet left for the scan (as a bind with the lock alone leaves them). False, nothing
// made, where a table needs the lock alone: unset, outside the heaps, its host heap not made on
// this device, an unbounded range or a slot past the host heap (counted there); false too after
// a slot that needs it (t_need_alone), the slots made before it kept. `shadows`: the shadows of
// the tables' slots.
static bool make_tables_shared(Native& n, const RootSignatureDesc& rs, const uint64_t* args, size_t params, std::vector<uint32_t>& shadows) {
  const uint32_t generation = present::gpu_generation();
  struct Table {
    HostHeap* heap;
    uint32_t first;
    const RootParameter* p;
  };
  thread_local std::vector<Table> tables;
  tables.clear();
  for (size_t k = 0; k < params; ++k) {
    const RootParameter& p = rs.parameters[k];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.empty()) continue;
    const uint64_t handle = args[k];
    if (!handle) return false;
    const auto it = n.heaps.upper_bound(handle);
    if (it == n.heaps.begin()) return false;
    HostHeap& h = *std::prev(it)->second;
    if (handle - h.address >= uint64_t{h.count} * h.size || !h.heap || h.generation != generation) return false;
    const uint32_t first = static_cast<uint32_t>((handle - h.address) / h.size);
    uint32_t at = 0;
    for (const RootRange& r : p.ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      if (r.count == UINT32_MAX) return false;
      const uint64_t last = uint64_t{first} + start + r.count;
      if (std::min<uint64_t>(last, h.count) > h.host_count) return false;
      at = start + r.count;
    }
    tables.push_back({&h, first, &p});
  }
  t_shared_make = true;
  t_need_alone = false;
  struct Done {
    ~Done() { t_shared_make = false; }
  } done;
  for (const Table& t : tables) {
    HostHeap& h = *t.heap;
    uint32_t at = 0;
    for (const RootRange& r : t.p->ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      for (uint32_t j = 0; j < r.count; ++j) {
        const uint64_t slot = uint64_t{t.first} + start + j;
        if (slot >= h.count) break;
        const uint32_t i = static_cast<uint32_t>(slot);
        const uint32_t type = range_make_type(r, j);
        if (!made_for(h, i, type) && !(h.marked && h.slots[i].want == type + 1)) {
          std::lock_guard one(n.stripe_of(h, i));
          Slot& s = h.slots[i];
          if (!made_for(h, i, type) && h.marked) {
            // Left to the maker (or the scan before the submission): noted as the type this range
            // reads and marked. A make here costs a host buffer lookup on the title's recording
            // thread (descriptor-fills.md, "The binds leave their slots to the maker").
            if (s.want != type + 1) {
              s.want.store(type + 1, std::memory_order_release);
              descriptors_written(h.address + uint64_t{i} * h.size, h.size);
              n.slots_left.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
          }
          if (!made_for(h, i, type)) make_slot(n, h, i, type, 1);
          if (t_need_alone) return false;
        }
        if (const uint32_t sh = h.slots[i].shadow) shadows.push_back(sh - 1);
      }
      at = start + r.count;
    }
  }
  return true;
}

// The textures a bind's UAV slots hold, into `out` (copy_back.h CopyBackWrites); unknown where
// they cannot all be told: a resource heap the programs index directly, an unbounded UAV range, a
// UAV slot not made as one (left to the maker or the scan before the submission, which make it
// after this bind). Buffers' slots hold no texture. Under the native lock (shared or alone), after
// the tables' slots are made.
static void note_uav_writes(const Native& n, const RootSignatureDesc& rs, const uint64_t* args, size_t params, CopyBackWrites* out) {
  if (!out) return;
  // A heap indexed directly: what its programs write is told by the tables unless they take a UAV
  // from the heap (their .writes record, RootSignatureDesc::heap_uavs).
  CopyBackBind why = (rs.flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) && rs.heap_uavs ? kBindHeapIndexed : kBindTold;
  bool told = why == kBindTold;
  for (size_t k = 0; k < params && told; ++k) {
    const RootParameter& p = rs.parameters[k];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.empty() || !args[k]) continue;
    const auto it = n.heaps.upper_bound(args[k]);
    if (it == n.heaps.begin()) continue;
    const HostHeap& h = *std::prev(it)->second;
    if (args[k] - h.address >= uint64_t{h.count} * h.size) continue;  // (not bound: the bind is skipped)
    const uint32_t first = static_cast<uint32_t>((args[k] - h.address) / h.size);
    uint32_t at = 0;
    for (const RootRange& r : p.ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      at = start + r.count;
      if (r.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV) continue;
      if (r.count == UINT32_MAX) {
        told = false;
        why = kBindUnbounded;
        break;
      }
      for (uint32_t j = 0; j < r.count; ++j) {
        const uint64_t slot = uint64_t{first} + start + j;
        if (slot >= h.count || slot >= h.host_count) break;
        const uint32_t want = range_make_type(r, j);
        if (want == kRangeTypedUav) continue;  // a typed buffer's
        if (!made_for(h, static_cast<uint32_t>(slot), want)) {
          told = false;
          why = kBindNotMade;
          break;
        }
        if (const uint32_t view = h.slots[slot].source) {
          // A slot deferred to the scan (its T# not known yet: make_slot) keeps its old view, its
          // words zeroed: the view it will hold is not known.
          const uint32_t* w = h.words(static_cast<uint32_t>(slot));
          if (h.size >= 32 && !(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) {
            told = false;
            why = kBindDeferred;
            break;
          }
          if (ID3D12Resource* t = copy_back_view_texture(view)) out->add(t);
        }
      }
      if (!told) break;
    }
  }
  if (!told) out->unknown = true;
  copy_back_count_bind(why);
}

void native_make_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count_args, ID3D12GraphicsCommandList* list,
                        std::vector<std::shared_ptr<void>>* keep, CopyBackWrites* wrote) {
  Native& n = native();
  const size_t params = std::min(rs.parameters.size(), count_args);
  // Most binds find every slot their tables read made (the scans before submissions make what the
  // title wrote): they only look, under the lock shared, the title's recording threads together.
  // Under the lock alone, each bind waited for the others and for every scan (run 82: the five
  // recording threads in the world waited there in 35 of 55 samples; 3 frames a second).
  std::vector<uint32_t> stale;
  {
    const uint64_t waited = cpu_timing_start();
    std::shared_lock r(n.lock);
    cpu_timing_stop(kCpuLockWait, waited);
    uint64_t timed = cpu_timing_start();
    const MadeCause cause = tables_made(n, rs, args, params, stale);
    cpu_timing_stop(kCpuTablesLook, timed);
    n.bind_causes[cause].fetch_add(1, std::memory_order_relaxed);
    if (cause == kAllMade) {
      timed = cpu_timing_start();
      if (list) refresh_shadows(n, stale, list, keep);
      else mark_bound(n, stale);
      note_uav_writes(n, rs, args, params, wrote);
      cpu_timing_stop(kCpuTablesShadows, timed);
      n.binds_looked.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (cause == kCauseRetyped || cause == kCauseNever) {
      stale.clear();
      if (make_tables_shared(n, rs, args, params, stale)) {
        if (list) refresh_shadows(n, stale, list, keep);
        else mark_bound(n, stale);
        note_uav_writes(n, rs, args, params, wrote);
        n.binds_shared.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    }
  }
  stale.clear();
  n.binds_made.fetch_add(1, std::memory_order_relaxed);
  Alone g(n, kCpuAloneBind);
  take_released(n);
  // Texture slots whose views are not known yet: left for the scan before the submission, which
  // asks the bindings apart from this lock (Native::defer).
  n.defer = 1;
  struct Undefer {
    Native& n;
    ~Undefer() { n.defer = 0; }
  } undefer{n};
  // The shadows the tables' slots are made on, to refresh in `list` before its draw or dispatch
  // (without a list: marked bound, so native_record_shadows keeps them).
  const auto note_shadow = [&](const HostHeap& h, uint32_t slot) {
    const uint32_t s = h.slots[slot].shadow;
    if (!s) return;
    if (list) {
      stale.push_back(s - 1);
    } else if (s <= n.shadows.size() && n.shadows[s - 1]) {
      n.shadows[s - 1]->used = true;
      n.shadows[s - 1]->last_use = GetTickCount64();
    }
  };
  for (size_t k = 0; k < params; ++k) {
    const RootParameter& p = rs.parameters[k];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || p.ranges.empty()) continue;
    const uint64_t handle = args[k];
    if (!handle) {
      count(kTableUnset);
      continue;
    }
    auto it = n.heaps.upper_bound(handle);
    if (it == n.heaps.begin()) {
      count(kTableOutside, [&] { return "0x" + hex(handle); });
      continue;
    }
    HostHeap& h = *std::prev(it)->second;
    if (handle - h.address >= uint64_t{h.count} * h.size) {
      count(kTableOutside, [&] { return "0x" + hex(handle); });
      continue;
    }
    if (!ready(h)) continue;
    const uint32_t first = static_cast<uint32_t>((handle - h.address) / h.size);
    uint32_t at = 0;
    for (const RootRange& r : p.ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      if (r.count == UINT32_MAX) {
        count(kUnbounded);  // to come: the heap's pages the title wrote
        break;
      }
      for (uint32_t j = 0; j < r.count; ++j) {
        const uint64_t slot = uint64_t{first} + start + j;
        if (slot >= h.count) break;
        if (slot >= h.host_count) {
          count(kPastHostHeap);
          break;
        }
        // What the title wrote is the scans' (one before each submission makes every slot it
        // changed); a table says how its slots are read: one made as another range type, or
        // never, is made here. Reading and comparing every bound slot at every draw (run 54:
        // 2.4 million unchanged in 5 frames, under this lock) told nothing the scan did not.
        if (const uint32_t type = range_make_type(r, j); !made_for(h, static_cast<uint32_t>(slot), type)) make_slot(n, h, static_cast<uint32_t>(slot), type, n.defer);
        note_shadow(h, static_cast<uint32_t>(slot));
      }
      at = start + r.count;
    }
  }
  if (list) refresh_shadows(n, stale, list, keep);
  note_uav_writes(n, rs, args, params, wrote);
}

void native_list_begun(const ID3D12GraphicsCommandList* list) {
  Native::ListShadows& fresh = list_shadows(native(), list);
  fresh.copied.clear();
  fresh.epoch = 0;
}

void native_shadows_stale(const ID3D12GraphicsCommandList* list) {
  // Every shadow copied again at its next use in this list (not only those over the bytes written:
  // which views a dispatch wrote through, the heap's included, is not known here).
  ++list_shadows(native(), list).epoch;
}

namespace {

const char* range_name(uint32_t type) {
  return type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "t" : type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? "u" : type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? "b" : "s";
}

bool write_file(const std::filesystem::path& file, const void* data, size_t size) {
  std::ofstream out(file, std::ios::binary);
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  return out.good();
}

// Title memory [at, at + size) into a file (unreadable pages as zeros).
void dump_title(const std::filesystem::path& file, uint64_t at, uint64_t size) {
  std::vector<uint8_t> bytes(size);
  constexpr uint64_t kPage = 4096;
  for (uint64_t done = 0; done < size;) {
    const uint64_t n = std::min(kPage - (at + done) % kPage, size - done);
    read_title(at + done, bytes.data() + done, n);
    done += n;
  }
  write_file(file, bytes.data(), bytes.size());
}

}  // namespace

void native_describe_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count_args, const std::string& tag,
                            std::vector<DescribedView>* views, bool heaps) {
  Native& n = native();
  std::lock_guard g(n.lock);
  TitleProcess* p = process();
  // No tag: only `views` (a GPU snapshot's), nothing written.
  const bool files = !tag.empty();
  const std::filesystem::path dir = (p ? p->logs_dir() : std::filesystem::path(".")) / "describe" / tag;
  std::error_code e;
  if (files) std::filesystem::create_directories(dir, e);
  const auto dump = [&](const std::string& name, uint64_t at, uint64_t size) {
    if (files) dump_title(dir / name, at, size);
  };
  std::string index;
  // Where the host reads [address, address + bytes) from: a window over title memory, the pool's,
  // the mirror of the title's GPU addresses or a lazy-pool copy (lifted programs read only views).
  const auto host_of = [](uint64_t address, uint64_t bytes, bool root) -> std::string {
    ID3D12Resource* r = nullptr;
    uint64_t offset = 0;
    const bool found = root ? host_root_buffer_at(address, &r, &offset) : host_buffer_at(address, bytes, &r, &offset);
    if (!found || !r) return "; host: none (a null view)";
    std::string owner = host_memory_fault_owner(r->GetGPUVirtualAddress() + offset);
    while (!owner.empty() && (owner.back() == ' ' || owner.back() == ';')) owner.pop_back();
    return "; host: " + (owner.empty() ? "0x" + hex(r->GetGPUVirtualAddress() + offset) : owner);
  };
  const size_t params = std::min(rs.parameters.size(), count_args);
  for (size_t k = 0; k < params; ++k) {
    const RootParameter& rp = rs.parameters[k];
    char line[512];
    if (rp.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      std::snprintf(line, sizeof line, "p%zu type %u register %u space %u: 0x%llx", k, rp.type, rp.shader_register, rp.space,
                    static_cast<unsigned long long>(args[k]));
      index += line;
      const bool view = args[k] && rp.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      const std::string host = view ? host_of(args[k], 1, true) : std::string();
      index += host + "\n";
      if (view && views) views->push_back({"p" + std::to_string(k) + "-root", args[k], 65536, true, host});
      // A root view's first 64 KiB as the title's CPU sees them (it has no size; a constant
      // buffer's most).
      if (view) dump("p" + std::to_string(k) + "-root.bin", args[k], 65536);
      continue;
    }
    auto it = n.heaps.upper_bound(args[k]);
    if (!args[k] || it == n.heaps.begin()) {
      std::snprintf(line, sizeof line, "p%zu table 0x%llx: in no heap\n", k, static_cast<unsigned long long>(args[k]));
      index += line;
      continue;
    }
    HostHeap& h = *std::prev(it)->second;
    const uint32_t first = static_cast<uint32_t>((args[k] - h.address) / h.size);
    std::snprintf(line, sizeof line, "p%zu table at slot %u of heap 0x%llx (%u slots, host %u)\n", k, first,
                  static_cast<unsigned long long>(h.address), h.count, h.host_count);
    index += line;
    uint32_t at = 0;
    for (const RootRange& r : rp.ranges) {
      const uint32_t start = r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? at : r.table_offset;
      const uint32_t count = r.count == UINT32_MAX ? 1 : r.count;
      for (uint32_t j = 0; j < count; ++j) {
        const uint32_t slot = first + start + j;
        uint32_t w[8] = {};
        read_title(h.address + uint64_t{slot} * h.size, w, h.size);
        const uint32_t made = slot < h.host_count && h.slots ? h.slots[slot].made.load() : 0u;
        std::string what = hex_bytes(w, h.size);
        uint64_t address = 0, bytes = 0;
        uint32_t stride = 0;
        BufferView b;
        if (h.type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && buffer_of(w, &b)) {
          address = b.address, bytes = b.bytes, stride = b.stride;
          what = "buffer view 0x" + hex(b.address) + " +" + std::to_string(b.bytes) + " stride " + std::to_string(b.stride) + " format " +
                 std::to_string(b.format) + (b.raw ? " raw" : "") + " kind " + std::to_string(b.kind);
        } else if (h.type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && (w[3] >> 30) == 0 && !(w[4] | w[5] | w[6] | w[7]) && (w[0] | w[1] | w[2])) {
          address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
          stride = (w[1] >> 16) & 0x3FFFu;
          bytes = uint64_t{w[2]} * std::max(stride, 1u);
          what = "title V# 0x" + hex(address) + " +" + std::to_string(bytes) + " stride " + std::to_string(stride) + " (" + what + ")";
        }
        std::snprintf(line, sizeof line, "  %s%u space %u: slot %u, made as %d: %s", range_name(r.type), r.base_register + j, r.space, slot,
                      static_cast<int>(made) - 1, what.c_str());
        index += line;
        if (!address && h.type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || r.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)) {
          // A texture's slot: the texture of ours its views show, and where that came from.
          TKey key;
          std::copy(w, w + 8, key.begin());
          uint32_t view = 0;
          {
            std::lock_guard cache(n.cache_lock);
            if (const auto image = n.images.find(key); image != n.images.end()) {
              view = r.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? image->second.views[2] : image->second.views[0];
            }
          }
          index += "; " + (view ? bindings_view_story(view) : std::string("no image of ours for these words"));
        }
        const std::string host = address && bytes ? host_of(address, bytes, false) : std::string();
        index += host + "\n";
        if (address && bytes) {
          char name[96];
          std::snprintf(name, sizeof name, "p%zu-%s%u-space%u", k, range_name(r.type), r.base_register + j, r.space);
          dump(std::string(name) + ".bin", address, bytes);
          if (views) views->push_back({name, address, bytes, false, host});
          // On a shadow: what the program reads (the copy made before it), its bytes too.
          const uint32_t shadow = slot < h.host_count && h.slots ? h.slots[slot].shadow.load() : 0u;
          if (shadow && shadow <= n.shadows.size() && n.shadows[shadow - 1]) {
            const Native::Shadow& sh = *n.shadows[shadow - 1];
            index += "    on shadow " + std::to_string(shadow - 1) + " (" + std::to_string(sh.bytes) + " bytes copied, " +
                     (sh.copied ? "copied" : "never copied") + ")\n";
            if (views) {
              DescribedView v{std::string(name) + "-shadow", address, sh.bytes, false, "; read from its shadow"};
              v.shadow = sh.dst;
              v.shadow_offset = sh.dst_offset;
              views->push_back(std::move(v));
            }
          }
        }
      }
      if (r.count == UINT32_MAX) break;
      at = start + count;
    }
  }
  // The heaps: the title's bytes and how each host slot was made (its range type + 1; 0 not made).
  if (!files) return;
  for (const auto& [address, heap] : n.heaps) {
    if (!heaps) break;
    const std::string name = hex(address);
    dump_title(dir / ("heap-" + name + ".bin"), address, uint64_t{heap->count} * heap->size);
    if (heap->slots) {
      std::vector<uint32_t> made(heap->host_count);
      for (uint32_t i = 0; i < heap->host_count; ++i) made[i] = heap->slots[i].made;
      write_file(dir / ("made-" + name + ".bin"), made.data(), made.size() * 4);
    }
  }
  write_file(dir / "tables.txt", index.data(), index.size());
  logf("native: described %s's tables%s in %s", tag.c_str(), heaps ? " and heaps" : "", narrow(dir.wstring()).c_str());
}

namespace {

// A GPU snapshot (native_snapshot_views): the bytes each view held where the draw ran, copied into
// a readback buffer that stays mapped, so they can be read after a loss too.
struct Snapshot {
  uint64_t seq = 0;
  std::string text, constants;
  int instance = 0;
  std::vector<DescribedView> views;
  std::vector<uint64_t> at, copied;  // each view's offset in the buffer and the bytes copied (0: none)
  Microsoft::WRL::ComPtr<ID3D12Resource> readback;
  uint8_t* p = nullptr;
  uint64_t bytes = 0;
  // Whether the GPU reached the copies: the buffer starts as 0xEE bytes, and a copy's first 16
  // bytes all 0xEE is taken for not reached.
  bool reached() const {
    for (size_t i = 0; i < views.size(); ++i) {
      if (!copied[i]) continue;
      const uint8_t* q = p + at[i];
      for (uint64_t b = 0; b < std::min<uint64_t>(copied[i], 16); ++b) {
        if (q[b] != 0xEE) return true;
      }
    }
    return false;
  }
};

struct Snapshots {
  std::mutex lock;
  std::deque<std::shared_ptr<Snapshot>> ring;
  uint64_t next = 0;
};
Snapshots& snapshots() {
  static Snapshots* const s = new Snapshots;
  return *s;
}
// Newest kept: the title records at most a few frames ahead of the GPU (a hung draw's snapshot
// is then still among them); older ones go once the lists that may use them are done.
constexpr size_t kSnapshotsKept = 64;
// Each view's first 64 KiB only (a diagnosis copy, kept small while RAM is short at the world):
// enough for the small tables a draw indexes; larger views are cut, and the cut is written down.
constexpr uint64_t kSnapshotViewBytes = uint64_t{64} << 10;

void write_snapshot(const Snapshot& s, const char* why) {
  TitleProcess* p = process();
  const std::filesystem::path dir =
      (p ? p->logs_dir() : std::filesystem::path(".")) / "describe" / (s.text + "-gpu-" + std::to_string(s.seq) + "-" + why);
  std::error_code e;
  std::filesystem::create_directories(dir, e);
  std::string index = "snapshot " + std::to_string(s.seq) + " of " + s.text + ", instance " + std::to_string(s.instance) + ", " +
                      (s.reached() ? "the GPU reached its copies" : "the GPU did not reach its copies") + "\n";
  if (!s.constants.empty()) index += "root constants:" + s.constants + "\n";
  for (size_t i = 0; i < s.views.size(); ++i) {
    const DescribedView& v = s.views[i];
    index += v.name + ": title 0x" + hex(v.address) + " +" + std::to_string(v.bytes) + (v.root ? " (root view)" : "") + v.host + "; copied " +
             std::to_string(s.copied[i]) + (s.copied[i] && s.copied[i] < v.bytes ? " (cut)" : "") + "\n";
    if (s.copied[i]) write_file(dir / ("gpu-" + v.name + ".bin"), s.p + s.at[i], static_cast<size_t>(s.copied[i]));
    if (!v.shadow) dump_title(dir / ("cpu-now-" + v.name + ".bin"), v.address, std::min(v.bytes, kSnapshotViewBytes));
  }
  write_file(dir / "views.txt", index.data(), index.size());
  logf("native: GPU snapshot %llu of %s (instance %d) written to %s", static_cast<unsigned long long>(s.seq), s.text.c_str(), s.instance,
       narrow(dir.wstring()).c_str());
}

// At a loss: the newest snapshot the GPU reached (a hung draw's copies run before it) and the two
// before it, and the newest of all if the GPU did not reach it.
void snapshots_at_loss() {
  Snapshots& ss = snapshots();
  std::unique_lock g(ss.lock, std::try_to_lock);
  if (!g.owns_lock() || ss.ring.empty()) return;
  size_t newest_reached = SIZE_MAX, unreached_after = 0;
  for (size_t i = ss.ring.size(); i-- > 0;) {
    if (ss.ring[i]->reached()) {
      newest_reached = i;
      break;
    }
    ++unreached_after;
  }
  logf("native: GPU snapshots at the loss: %zu kept, the newest the GPU reached is %s, %zu after it not reached", ss.ring.size(),
       newest_reached == SIZE_MAX ? "none" : std::to_string(ss.ring[newest_reached]->seq).c_str(), unreached_after);
  if (newest_reached != SIZE_MAX) {
    for (size_t k = 0; k < 3 && k <= newest_reached; ++k) write_snapshot(*ss.ring[newest_reached - k], k ? "before-loss" : "at-loss");
  }
  if (unreached_after) write_snapshot(*ss.ring.back(), "not-reached");
}

}  // namespace

size_t native_write_snapshots() {
  Snapshots& ss = snapshots();
  std::lock_guard g(ss.lock);
  size_t written = 0;
  for (const std::shared_ptr<Snapshot>& s : ss.ring) {
    if (!s->reached()) continue;
    write_snapshot(*s, "lab");
    ++written;
  }
  return written;
}

void native_snapshot_views(ID3D12GraphicsCommandList* list, const std::string& text, int instance, const std::vector<DescribedView>& views,
                           const std::string& constants, std::vector<std::shared_ptr<void>>* keep) {
  present::HostGpu* gpu = present::host_gpu();
  if (!list || !gpu || views.empty()) return;
  auto s = std::make_shared<Snapshot>();
  s->text = text;
  s->instance = instance;
  s->constants = constants;
  s->views = views;
  // Where each view is read from, and how much of it is copied.
  std::vector<std::pair<ID3D12Resource*, uint64_t>> from(views.size(), {nullptr, 0});
  for (size_t i = 0; i < views.size(); ++i) {
    const DescribedView& v = views[i];
    ID3D12Resource* r = nullptr;
    uint64_t offset = 0;
    const bool found = v.shadow ? (r = v.shadow, offset = v.shadow_offset, true)
                       : v.root   ? host_root_buffer_at(v.address, &r, &offset)
                                  : host_buffer_at(v.address, v.bytes, &r, &offset);
    uint64_t n = 0;
    if (found && r) {
      const uint64_t width = r->GetDesc().Width;
      n = offset < width ? std::min({v.bytes, width - offset, kSnapshotViewBytes}) : 0;
    }
    from[i] = {r, offset};
    s->at.push_back(s->bytes);
    s->copied.push_back(n);
    s->bytes += (n + 255) & ~uint64_t{255};
  }
  if (!s->bytes) return;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = s->bytes;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&s->readback))) ||
      FAILED(s->readback->Map(0, nullptr, reinterpret_cast<void**>(&s->p)))) {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) logf("native: no readback buffer of %s for a GPU snapshot", format_bytes(s->bytes).c_str());
    return;
  }
  s->readback->SetName(L"describe snapshot");
  std::memset(s->p, 0xEE, static_cast<size_t>(s->bytes));
  // What earlier work wrote is seen (the copies read as the draw will).
  D3D12_RESOURCE_BARRIER uav{};
  uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  list->ResourceBarrier(1, &uav);
  for (size_t i = 0; i < views.size(); ++i) {
    if (s->copied[i]) list->CopyBufferRegion(s->readback.Get(), s->at[i], from[i].first, from[i].second, s->copied[i]);
  }
  list->ResourceBarrier(1, &uav);
  if (keep) keep->push_back(s);  // the list's allocator holds it until the GPU is past the list
  Snapshots& ss = snapshots();
  std::shared_ptr<Snapshot> old;
  {
    std::lock_guard g(ss.lock);
    s->seq = ss.next++;
    if (s->seq == 0) present::set_loss_reporter(&snapshots_at_loss);
    ss.ring.push_back(s);
    if (ss.ring.size() > kSnapshotsKept) {
      old = std::move(ss.ring.front());
      ss.ring.pop_front();
    }
  }
  // A list may still copy into it: held by that list's allocator (`keep`), or else until the
  // lists held queues keep are done.
  if (old && !keep) bindings_release_after_lists(std::move(old));
}

// The scan (native_make_written), or with `background` the descriptor maker's pass: the marked
// heap's marks only (the compares, of heaps not marked or new and the once-a-second check, stay with
// the scans before submissions), and none while a scan runs.
static void make_written(bool background) {
  Native& n = native();
  std::unique_lock one(n.scan_lock, std::defer_lock);
  if (!background) one.lock();
  else if (!one.try_lock()) return;
  const auto t0 = std::chrono::steady_clock::now();
  uint64_t made = 0, compare_us = 0, wait_us = 0;
  // The lock alone only when there is something for it: taken twice a millisecond by the maker's
  // passes, every bind's shared hold queued behind it (run queued-present-2: 5-8 us a bind).
  if (released_waiting(n) || rt_remade_waiting()) {
    // Views let go before the compare: their slots (made null, their words zeroed) made again by
    // this scan, as before the compare was apart. The maker's pass only if the lock is free now
    // (Alone's try): else a later pass, or the scan before the submission, takes them.
    std::optional<Alone> alone_hold;
    if (background) {
      alone_hold.emplace(n, kCpuAloneScan, std::try_to_lock);
      if (!alone_hold->held()) return;
    } else {
      alone_hold.emplace(n, kCpuAloneScan);
    }
    wait_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    take_released(n);
    // Views of ray-tracing structures whose place changed (a build at a new place ran on the GPU,
    // the structure ended, the host's empty one was built): their words zeroed, so this scan makes
    // them again. A slot the title has written another view into since is left as it is.
    std::vector<std::pair<const void*, uint32_t>> not_shown;
    for (const auto& [heap, slot] : rt_take_remade()) {
      HostHeap* h = nullptr;
      for (const auto& [address, held] : n.heaps) {
        if (held.get() == heap) h = held.get();
      }
      // Gone, or made as something else since: it leaves its structure's list.
      if (!h || !h->heap || slot >= std::min(h->count, h->host_count) || h->slots[slot].made != kRangeStructure + 1) {
        not_shown.emplace_back(heap, slot);
        continue;
      }
      std::memset(h->words(slot), 0, h->size);  // (made stays: the scan makes it as a structure again)
      if (h->marked) descriptors_written(h->address + uint64_t{slot} * h->size, h->size);
    }
    rt_slots_not_shown(not_shown);
  }
  // The compare without the lock, the making with it alone. Held alone for the whole scan (4-6 ms,
  // ~66 scans a second in the world), the title's recording threads waited on every scan (run 82:
  // 41% of the time); held shared for the compare, a bind that had to make a slot queued for it
  // alone, and every later bind queued behind that (run 83).
  std::vector<HeapView> views;
  {
    std::shared_lock r(n.lock);
    const uint32_t generation = present::gpu_generation();
    for (auto& [address, heap] : n.heaps) {
      if (!heap->heap || heap->failed || heap->generation != generation) continue;  // made at its first bind
      views.push_back({heap.get(), address, heap->serial, generation, heap->size, std::min(heap->count, heap->host_count), heap->shadow, heap->found,
                       heap->marked, heap->compare_all});
    }
  }
  // A marked heap: its marked slots, compared whole only when new (compare_all) and once a second
  // (the check: slots found written that no mark names are counted). The compare first: a slot the
  // title writes meanwhile is marked by the time the marks are taken.
  static uint64_t checked_at = 0;  // (under scan_lock)
  const uint64_t now = GetTickCount64();
  const bool check = !background && now - checked_at >= 1000;
  if (check) checked_at = now;
  std::vector<std::vector<int64_t>> found(views.size());
  for (size_t k = 0; k < views.size(); ++k) {
    const HeapView& v = views[k];
    if (background && (!v.marked || v.compare_all)) continue;  // (found[k] empty: nothing made)
    if (!v.marked) {
      found[k] = compare_heap(v, &compare_us);
      continue;
    }
    std::vector<uint32_t> compared;
    if (v.compare_all || check) {
      const std::vector<int64_t> counts = compare_heap(v, &compare_us);
      for (size_t c = 0; c < counts.size(); ++c) {
        for (int64_t j = 0; j < counts[c]; ++j) compared.push_back(v.found[c * kScanChunk + static_cast<size_t>(j)]);
      }
    }
    std::vector<uint32_t> marked;
    take_marked_slots(v.address, marked);
    n.scan_marked.fetch_add(marked.size(), std::memory_order_relaxed);
    if (!compared.empty()) {
      if (!v.compare_all) {
        n.scan_checks.fetch_add(1, std::memory_order_relaxed);
        std::vector<uint32_t> unmarked;
        std::set_difference(compared.begin(), compared.end(), marked.begin(), marked.end(), std::back_inserter(unmarked));
        n.scan_unmarked.fetch_add(unmarked.size(), std::memory_order_relaxed);
        {
          std::vector<uint64_t> at(unmarked.size());
          for (size_t j = 0; j < unmarked.size(); ++j) at[j] = v.address + uint64_t{unmarked[j]} * v.size;
          descriptor_writers_found(at.data(), at.size(), v.size);
        }
        uint64_t trapped = UINT64_MAX;
        for (const uint32_t i : unmarked) {
          const uint64_t at = v.address + uint64_t{i} * v.size;
          if ((at >> 12) != trapped) descriptor_writers_trap(at);
          trapped = at >> 12;
        }
        descriptor_writers_report();
        static std::atomic<int> told{0};
        for (const uint32_t i : unmarked) {
          if (told.fetch_add(1, std::memory_order_relaxed) >= 16) break;
          uint32_t w[8] = {};
          read_title(v.address + uint64_t{i} * v.size, w, v.size);
          logf("native: slot %u of the marked heap written without a mark: %s", i, hex_bytes(w, v.size).c_str());
        }
      }
      std::vector<uint32_t> both;
      std::set_union(compared.begin(), compared.end(), marked.begin(), marked.end(), std::back_inserter(both));
      marked.swap(both);
    }
    found[k] = place_found(v, marked);
  }
  if (released_waiting(n)) {
    // Views let go during the compare: taken before their slots are made again (the maker's pass
    // ends here when the lock is held: its marks go back, so a later pass finds those slots).
    std::optional<Alone> alone_hold;
    if (background) {
      alone_hold.emplace(n, kCpuAloneScan, std::try_to_lock);
    } else {
      alone_hold.emplace(n, kCpuAloneScan);
    }
    if (!alone_hold->held()) {
      for (size_t k = 0; k < views.size(); ++k) {
        const HeapView& v = views[k];
        if (!v.marked) continue;
        for (size_t c = 0; c < found[k].size(); ++c) {
          for (int64_t j = 0; j < found[k][c]; ++j) {
            descriptors_written(v.address + uint64_t{v.found[c * kScanChunk + static_cast<size_t>(j)]} * v.size, v.size);
          }
        }
      }
      return;
    }
    take_released(n);
  }
  // The making with the lock shared: each slot under its stripe lock, as binds make theirs. With
  // the lock alone (1.3 ms a scan, 13 scans a frame) every recording thread waited for it: 77 ms
  // of their time a frame, a third of their binds' (run 105, docs/notes/frame-time.md). On this
  // thread: on the upload workers in parallel (run 106) a scan took twice as long, its slots'
  // buffer lookups queued on the GPU memory's lock (host_buffer_at) and its texture slots on
  // cache_lock, and the workers took the cores the title's threads record on.
  const auto still = [&](const HeapView& v, uint32_t generation) {
    // The heap may have gone, or been made again (a reattach), meanwhile.
    const auto it = n.heaps.find(v.address);
    return it != n.heaps.end() && it->second.get() == v.heap && v.heap->serial == v.serial && v.heap->heap && v.heap->generation == generation &&
           v.heap->shadow == v.shadow;
  };
  std::vector<std::vector<uint32_t>> alone(views.size());
  bool any_alone = false;
  {
    std::shared_lock r(n.lock);
    const uint32_t generation = present::gpu_generation();
    for (size_t k = 0; k < views.size(); ++k) {
      const HeapView& v = views[k];
      if (!still(v, generation)) continue;
      for (size_t c = 0; c < found[k].size(); ++c) {
        if (found[k][c] < 0) {
          n.scan_unreadable.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        make_found_shared(n, *v.heap, v.found.get() + c * kScanChunk, static_cast<uint32_t>(found[k][c]), alone[k]);
        made += static_cast<uint64_t>(found[k][c]);
      }
      any_alone = any_alone || !alone[k].empty();
      if (v.compare_all && !background) v.heap->compare_all = false;  // (only scans touch it, one at a time)
    }
  }
  // Slots that need the lock alone (a shadow of an earlier device to give back): made with it.
  if (any_alone) {
    Alone g(n, kCpuAloneScan);
    const uint32_t generation = present::gpu_generation();
    for (size_t k = 0; k < views.size(); ++k) {
      const HeapView& v = views[k];
      if (alone[k].empty() || !still(v, generation)) continue;
      for (const uint32_t i : alone[k]) {
        uint32_t w[8] = {};
        read_title(v.address + uint64_t{i} * v.size, w, v.size);
        make_slot(n, *v.heap, i, scan_type(*v.heap, i, w), 2);
      }
    }
  }
  // Texture slots of T#s not known yet: asked of the bindings on the upload workers by the scans
  // only (the maker would hold the workers from a submission's uploads).
  std::vector<Native::Pending> pending;
  if (!background) {
    std::lock_guard cache(n.cache_lock);  // (make_slot notes them under it)
    pending.swap(n.pending);
    n.pending_at.clear();
  }
  if (!pending.empty()) {
    // Their T#s asked of the bindings with the native lock let go (the title's threads record
    // meanwhile), then the slots made under it again.
    std::vector<TKey> keys;
    {
      std::unordered_set<TKey, TKeyHash> seen;
      for (const Native::Pending& p : pending) {
        if (seen.insert(p.key).second) keys.push_back(p.key);
      }
    }
    std::vector<Native::Image> images(keys.size());
    std::vector<char> answered(keys.size());
    const auto a0 = std::chrono::steady_clock::now();
    // On every hardware thread: textures are made with the bindings' lock let go (add_texture),
    // each T# by one thread. One by one they took 0.93 s of a world frame (run 53).
    run_on_upload_workers(keys.size(), [&](size_t k) { answered[k] = ask_image(n, keys[k], &images[k]); });
    n.image_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - a0).count()),
                         std::memory_order_relaxed);
    Alone g(n, kCpuAloneScan);
    // The answers first: views released meanwhile are taken back out by take_released after them.
    for (size_t k = 0; k < keys.size(); ++k) record_image(n, keys[k], images[k], answered[k] != 0);
    take_released(n);
    const uint32_t generation = present::gpu_generation();
    for (const Native::Pending& p : pending) {
      const auto it = n.heaps.find(p.address);
      if (it == n.heaps.end() || it->second.get() != p.heap || !p.heap->heap || p.heap->generation != generation) continue;  // gone meanwhile
      make_slot(n, *p.heap, p.slot, p.type, 0);
      count(kTextureDeferred);
    }
  }
  const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
  if (background) {
    n.maker_passes.fetch_add(1, std::memory_order_relaxed);
    n.maker_made.fetch_add(made, std::memory_order_relaxed);
    n.maker_us.fetch_add(us, std::memory_order_relaxed);
    return;
  }
  // In a traced frame (AMERICAS_TRACE_FRAMES): each scan's parts. The submission's upkeep spans
  // 0-118 ms before its page table (runs clean-cpu-dred, clean-cpu-nodred), the scan among them.
  if (frame_traced()) {
    trace_frame_event("scan: %.3f ms (the lock alone waited %.3f, compare %.3f%s, slots made %llu, T#s asked %zu)", us / 1000.0, wait_us / 1000.0,
                      compare_us / 1000.0, check ? " with the whole-heap check" : "", static_cast<unsigned long long>(made), pending.size());
  }
  n.scan_wait_us.fetch_add(wait_us, std::memory_order_relaxed);
  n.scan_compare_us.fetch_add(compare_us, std::memory_order_relaxed);
  n.scans.fetch_add(1, std::memory_order_relaxed);
  n.scan_made.fetch_add(made, std::memory_order_relaxed);
  n.scan_us.fetch_add(us, std::memory_order_relaxed);
  uint64_t longest = n.scan_longest_us.load(std::memory_order_relaxed);
  while (us > longest && !n.scan_longest_us.compare_exchange_weak(longest, us, std::memory_order_relaxed)) {
  }
}

void native_make_written() { make_written(false); }

// The descriptor maker (docs/notes/frame-time.md, "The serial step"): the slots of the marked heap
// made as the title writes them, a pass every millisecond on a thread of its own, so the scan before
// each submission (under the submission order lock, the title's submitting thread waiting on it)
// finds only the last millisecond's. On the console a descriptor is memory the GPU reads when the
// work runs, and the title overwrites one only once the GPU is done with it: a slot made at any time
// after the title's write is as right as one made at the submission. Started with the first marked
// heap.
static void start_descriptor_maker() {
  static std::once_flag started;
  std::call_once(started, [] {
    std::thread([] {
      SetThreadDescription(GetCurrentThread(), L"americas descriptor maker");
      // A millisecond is the timer's step (a high-resolution one; the plain one steps 15.6 ms).
      HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!timer) logf("native: the descriptor maker has no high-resolution timer (%lu): it waits with Sleep", GetLastError());
      // AMERICAS_DESCRIPTOR_MAKER=0 (a measurement): the maker pauses, the scans make every slot as
      // before; read again twice a second, so a frame's cost is compared with and without it in one
      // scene (the lab's `set`, or the environment at the start).
      bool on = true;
      uint64_t read_at = 0;
      for (;;) {
        if (const uint64_t now = GetTickCount64(); now - read_at >= 500) {
          char v[8] = {};
          on = !(GetEnvironmentVariableA("AMERICAS_DESCRIPTOR_MAKER", v, sizeof v) && v[0] == '0');
          read_at = now;
        }
        if (timer) {
          LARGE_INTEGER due;
          due.QuadPart = -10000;  // 1 ms from now, in 100 ns
          if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
        } else {
          Sleep(1);
        }
        if (!on) continue;
        present::GpuUse use;
        if (use.ok()) make_written(true);
      }
    }).detach();
  });
}

uint32_t native_heaps_for(const uint64_t heap_address[2], ID3D12DescriptorHeap* out[2]) {
  {
    // Heaps made on this device: from their places, without the native lock.
    const uint32_t generation = present::gpu_generation();
    uint32_t count = 0;
    bool all = true;
    for (int k = 0; k < 2 && all; ++k) {
      if (!heap_address[k]) continue;
      HeapPlace place;
      uint64_t base = 0;
      all = place_of(heap_address[k], &place, &base) && base == heap_address[k] && place.generation == generation;
      if (all) out[count++] = place.heap;
    }
    if (all) return count;
  }
  Native& n = native();
  Alone g(n, kCpuAloneHeaps);
  uint32_t count = 0;
  for (int k = 0; k < 2; ++k) {
    const auto it = heap_address[k] ? n.heaps.find(heap_address[k]) : n.heaps.end();
    if (it == n.heaps.end() || !ready(*it->second)) continue;
    out[count++] = it->second->heap.Get();
  }
  return count;
}

bool native_view_in_uav_slot(uint32_t view) {
  if (!view) return false;
  Native& n = native();
  std::shared_lock g(n.lock);
  std::lock_guard cache(n.cache_lock);
  const auto it = n.copies.find(view);
  if (it == n.copies.end()) return false;
  for (const auto& [h, i] : it->second) {
    if (!h->live() || i >= h->host_count) continue;
    const Slot& slot = h->slots[i];
    if (slot.source == view && slot.made == D3D12_DESCRIPTOR_RANGE_TYPE_UAV + 1) return true;
  }
  return false;
}

uint64_t native_structure_at(uint64_t table, uint32_t offset) {
  uint32_t w[8] = {};  // a view descriptor's 32 bytes (native_heap_made: HostHeap::size)
  if (!table || !read_title(table + uint64_t{offset} * sizeof w, w, sizeof w)) return 0;
  return structure_address(w);
}

D3D12_GPU_DESCRIPTOR_HANDLE native_gpu_handle(uint64_t title_handle) {
  if (!title_handle) return {};
  {
    // In a heap made on this device: from its place, without the native lock.
    HeapPlace place;
    uint64_t address = 0;
    if (place_of(title_handle, &place, &address) && place.generation == present::gpu_generation()) {
      const uint64_t slot = (title_handle - address) / place.size;
      if (slot >= place.host_count) return {};  // past the host heap (counted where its slots are made)
      return {place.gpu_start + slot * place.step};
    }
  }
  Native& n = native();
  Alone g(n, kCpuAloneHeaps);
  auto it = n.heaps.upper_bound(title_handle);
  if (!title_handle || it == n.heaps.begin()) return {};
  HostHeap& h = *std::prev(it)->second;
  if (title_handle - h.address >= uint64_t{h.count} * h.size || !ready(h)) return {};
  if ((title_handle - h.address) / h.size >= h.host_count) return {};  // past the host heap (counted where its slots are made)
  D3D12_GPU_DESCRIPTOR_HANDLE at = h.heap->GetGPUDescriptorHandleForHeapStart();
  at.ptr += ((title_handle - h.address) / h.size) * h.step;
  return at;
}

// Shadows `ks` (bound since the last submission, or kept after an idle while): their copies
// recorded in `list` where the title's bytes changed since their last, grouped by their buffer.
// Under the native lock shared with cache_lock, or alone.
static void copy_changed(Native& n, const std::vector<uint32_t>& ks, ID3D12GraphicsCommandList* list, ShadowPass& pass) {
  std::vector<std::pair<ID3D12Resource*, std::vector<uint32_t>>> by_dst;
  for (const uint32_t k : ks) {
    Native::Shadow* sh = n.shadows[k].get();
    sh->used = false;
    ++pass.looked;
    pass.summed_bytes += sh->bytes;
    // (The checksum takes whole 8-byte words: a view of under 64 bytes is copied each time.)
    const uint64_t hash = binding::checksum_of(sh->key.address, (sh->bytes + 7) & ~uint64_t{7});
    if (sh->copied && sh->bytes >= 64 && hash && hash == sh->hash) continue;
    sh->hash = hash;
    auto it = std::find_if(by_dst.begin(), by_dst.end(), [&](const auto& e) { return e.first == sh->dst; });
    if (it == by_dst.end()) it = by_dst.insert(by_dst.end(), {sh->dst, {}});
    it->second.push_back(k);
  }
  const int64_t gpu_timed = by_dst.empty() ? -1 : timing_begin(list, [] { return std::string("ours: buffer views' shadow copies before submissions"); });
  struct GpuStop {
    ID3D12GraphicsCommandList* list;
    int64_t n;
    ~GpuStop() { timing_end(list, n); }
  } gpu_stop{list, gpu_timed};
  for (const auto& [dst, list_of] : by_dst) {
    shadow_barrier(list, dst, true);
    for (const uint32_t k : list_of) {
      Native::Shadow& sh = *n.shadows[k];
      list->CopyBufferRegion(dst, sh.dst_offset, sh.src, sh.src_offset, sh.bytes);
      sh.copied = true;
      ++pass.copied;
      pass.copied_bytes += sh.bytes;
      ++n.shadow_copies;
      n.shadow_copied_bytes += sh.bytes;
      ++n.shadow_kind_copies[sh.kind];
      n.shadow_kind_bytes[sh.kind] += sh.bytes;
    }
    shadow_barrier(list, dst, false);
  }
}

// Places given back whose work the GPU is past: free again (on a lost device's, at once). Under
// the native lock shared with cache_lock, or alone.
static void free_gone(Native& n, present::HostGpu& gpu) {
  std::erase_if(n.shadows_gone, [&](Native::ShadowGone& g) {
    if (g.fence && !gpu.done(g.fence)) return false;
    if (g.fence && !g.users.expired()) return false;  // a list not yet past holds it
    if (g.cls >= 0 && !g.own) n.shadow_classes[g.cls].free.push_back(g.place);
    else if (g.own) n.shadow_bytes -= std::min<uint64_t>(n.shadow_bytes, g.own->GetDesc().Width);
    return true;
  });
}

ShadowPass native_record_shadows(ID3D12GraphicsCommandList* list) {
  ShadowPass pass;
  if (!list) return pass;
  Native& n = native();
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return pass;
  const uint32_t generation = present::gpu_generation();
  // Those bound since the last submission, copied when the title's bytes changed, with the lock
  // shared (binds mark and make shadows under cache_lock): alone, before each of the 13
  // submissions a world frame, the title's recording threads waited on it (run 105, 5.7 ms a
  // frame; docs/notes/frame-time.md). Those not bound for kIdleMs are looked at after, only when
  // there are such (given back when no slot is made on them).
  constexpr uint64_t kIdleMs = 2000;
  const uint64_t now = GetTickCount64();
  std::vector<uint32_t> idle;
  {
    LARGE_INTEGER w0, w1;
    QueryPerformanceCounter(&w0);
    std::shared_lock r(n.lock);
    std::lock_guard cache(n.cache_lock);
    QueryPerformanceCounter(&w1);
    pass.lock_wait_ticks = static_cast<uint64_t>(w1.QuadPart - w0.QuadPart);
    if (generation == n.shadow_generation) {
      free_gone(n, *gpu);
      std::vector<uint32_t> bound;
      for (uint32_t k = 0; k < n.shadows.size(); ++k) {
        const Native::Shadow* sh = n.shadows[k].get();
        if (!sh) continue;
        if (sh->used) bound.push_back(k);
        else if (now - sh->last_use >= kIdleMs) idle.push_back(k);
      }
      copy_changed(n, bound, list, pass);
      if (idle.empty()) return pass;
    }
  }
  if (generation != n.shadow_generation) {
    // A new device: the old one's buffers and places go (views on them were made again by now),
    // their slots made null: with the lock alone.
    Alone g(n, kCpuAloneShadows);
    if (generation == n.shadow_generation) return pass;  // done by another submission's pass meanwhile
    free_gone(n, *gpu);
    for (uint32_t k = 0; k < n.shadows.size(); ++k) {
      if (n.shadows[k]) shadow_free(n, k, 0);
    }
    n.shadows_gone.clear();
    for (Native::ShadowClass& c : n.shadow_classes) c = {};
    n.shadow_bytes = 0;
    n.shadow_generation = generation;
    return pass;  // (none left)
  }
  // Those no host slot is made on any more (the title wrote them over) and not bound for a while,
  // given back. Not one a slot is still made on: giving it back made that slot null at once, and
  // lists recorded before and not yet run read the slot when the GPU runs them (the title's heap
  // is read then, as the console's): CS_DefragHeap_ProcessFreeRequests, run once in minutes, read
  // its constants (48 bytes off 256) as zeros where the GPU ran seconds behind at the world's
  // load, its count 0, and its firstbitlow(count) - 1 rounds ran ~4 billion times: the GPU hung
  // (runs 62, 65, 67, 2026-12-09).
  // With the lock shared and cache_lock, as the bound ones above: shadows are made (make_shadowed)
  // and refreshed (refresh_shadows) under cache_lock, and one given back here has no slot to
  // write. With the lock alone, its request waited for the scans' and the maker's shared holds
  // and every bind queued behind it: 7-12 ms, 40-50 times in 30 s (runs binds-leave-2 and -3).
  std::shared_lock r(n.lock);
  std::lock_guard cache(n.cache_lock);
  free_gone(n, *gpu);
  uint64_t fence = 0;  // one for all given back now: the work submitted until now
  const auto has_slots = [&](const Native::Shadow& sh, uint32_t k) {
    for (const auto& [heap, slot] : sh.slots) {
      if (heap->live() && slot < heap->host_count && heap->slots[slot].shadow == k + 1) return true;
    }
    return false;
  };
  std::vector<uint32_t> kept;
  for (const uint32_t k : idle) {
    Native::Shadow* sh = k < n.shadows.size() ? n.shadows[k].get() : nullptr;
    if (!sh || sh->used || now - sh->last_use < kIdleMs) continue;  // bound (or made new) meanwhile
    if (!has_slots(*sh, k)) {
      if (!fence) fence = gpu->signal();
      shadow_free(n, k, fence);
      continue;
    }
    // Slots still made on it that no table bound for a while (programs that index the heaps read
    // them without one): looked at again each kIdleMs, copied when the title's bytes changed
    // (given back and made again, as before, they were so refreshed every 2 s).
    sh->last_use = now;
    kept.push_back(k);
  }
  pass.idle = static_cast<uint32_t>(idle.size());
  copy_changed(n, kept, list, pass);
  return pass;
}

std::string native_counts() {
  Native& n = native();
  std::string text;
  for (int c = 0; c < kCounts; ++c) {
    const uint64_t v = n.counts[c].load(std::memory_order_relaxed);
    if (!v) continue;
    if (!text.empty()) text += ", ";
    text += std::string(kCountNames[c]) + " " + std::to_string(v);
  }
  size_t buffers = 0, samplers = 0, heaps = 0, shadows = 0;
  uint64_t shadow_bytes = 0, shadow_copies = 0, shadow_copied = 0, shadows_freed = 0, list_copies = 0;
  {
    std::lock_guard g(n.lock);
    buffers = n.buffer_views.load(std::memory_order_relaxed);
    samplers = n.samplers.size() - 1;
    heaps = n.heaps.size();
    shadows = n.shadows.size() - n.free_shadows.size();
    shadow_bytes = n.shadow_bytes;
    shadow_copies = n.shadow_copies;
    list_copies = n.shadow_list_copies;
    shadow_copied = n.shadow_copied_bytes;
    shadows_freed = n.shadows_freed;
  }
  std::string shadow_kinds = "CBVs off 256 bytes in the title's constant ring " + std::to_string(n.cbv_off_in_ring.load()) + ", elsewhere " +
                             std::to_string(n.cbv_off_elsewhere.load()) + ", their addresses on 16/32/64/128 bytes " +
                             std::to_string(n.cbv_off_align[0].load()) + "/" + std::to_string(n.cbv_off_align[1].load()) + "/" +
                             std::to_string(n.cbv_off_align[2].load()) + "/" + std::to_string(n.cbv_off_align[3].load()) + "; ";
  for (int k = 0; k < 5; ++k)
    shadow_kinds += std::string(k ? ", " : "") + kShadowKindNames[k] + " " + std::to_string(n.shadow_kind_views[k].load()) + " / " +
             std::to_string(n.shadow_kind_copies[k].load()) + " / " + format_bytes(n.shadow_kind_bytes[k].load());
  std::string scans;
  if (const uint64_t s = n.scans.load(std::memory_order_relaxed)) {
    char line[600];
    std::snprintf(line, sizeof line,
                  "; scans before submissions %llu (%.1f ms in all: %.1f waiting for the lock, %.1f comparing; longest %.2f ms), slots they made %llu; "
                  "texture views looked up or made in %.1f ms (scans and tables; asked of the bindings: %llu found or made views in %.1f ms, %llu "
                  "made none in %.1f ms)%s",
                  static_cast<unsigned long long>(s), static_cast<double>(n.scan_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<double>(n.scan_wait_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<double>(n.scan_compare_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<double>(n.scan_longest_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<unsigned long long>(n.scan_made.load(std::memory_order_relaxed)),
                  static_cast<double>(n.image_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<unsigned long long>(n.image_found.load(std::memory_order_relaxed)),
                  static_cast<double>(n.image_found_us.load(std::memory_order_relaxed)) / 1000.0,
                  static_cast<unsigned long long>(n.image_none.load(std::memory_order_relaxed)),
                  static_cast<double>(n.image_none_us.load(std::memory_order_relaxed)) / 1000.0,
                  n.scan_unreadable.load(std::memory_order_relaxed) ? (", chunks unreadable " + std::to_string(n.scan_unreadable.load())).c_str() : "");
    scans = line;
    if (const uint64_t passes = n.maker_passes.load(std::memory_order_relaxed)) {
      std::snprintf(line, sizeof line, "; the descriptor maker's passes %llu (%.1f ms in all), marked slots they made %llu",
                    static_cast<unsigned long long>(passes), static_cast<double>(n.maker_us.load(std::memory_order_relaxed)) / 1000.0,
                    static_cast<unsigned long long>(n.maker_made.load(std::memory_order_relaxed)));
      scans += line;
    }
  }
  if (const uint64_t fills = n.fills.load(std::memory_order_relaxed); fills || n.view_calls.load(std::memory_order_relaxed)) {
    char line[600];
    std::snprintf(line, sizeof line,
                  "; the title's fills %llu (entries %llu: already holding their record's view %llu, copied from it %llu, of them after making the record's %llu; made from "
                  "their words: another class's record %llu, the image's null records %llu, records in no host heap %llu), fills of unmade heaps %llu; "
                  "view calls made at the call %llu, copies copied %llu, made %llu",
                  static_cast<unsigned long long>(fills), static_cast<unsigned long long>(n.fill_entries.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_kept.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_copied.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_record_made.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_other_class.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_image.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_elsewhere.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.fill_unready.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.view_calls.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.copies_copied.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(n.copies_made.load(std::memory_order_relaxed)));
    scans += line;
  }
  std::string causes;
  for (int c = 1; c < 8; ++c) {
    if (const uint64_t v = n.bind_causes[c].load(std::memory_order_relaxed)) causes += std::string(causes.empty() ? "" : ", ") + kCauseNames[c] + " " + std::to_string(v);
  }
  static constexpr const char* kTypes[4] = {"SRV", "UAV", "CBV", "sampler"};
  std::string retyped;
  for (int a = 0; a < 4; ++a) {
    for (int b = 0; b < 4; ++b) {
      if (const uint64_t v = n.bind_retyped[a][b].load(std::memory_order_relaxed)) {
        retyped += std::string(retyped.empty() ? "" : ", ") + kTypes[a] + " read as " + kTypes[b] + " " + std::to_string(v);
      }
    }
  }
  if (n.make_count[kMakeNull].load(std::memory_order_relaxed) || n.make_count[kMakeTitleBuffer].load(std::memory_order_relaxed)) {
    static const double ticks_per_ms = [] {
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    std::string kinds;
    for (int k = 0; k < kMakeKinds; ++k) {
      const uint64_t c = n.make_count[k].load(std::memory_order_relaxed);
      if (!c) continue;
      char part[120];
      std::snprintf(part, sizeof part, "%s%s %llu in %.1f ms", kinds.empty() ? "" : ", ", kMakeKindNames[k], static_cast<unsigned long long>(c),
                    static_cast<double>(n.make_ticks[k].load(std::memory_order_relaxed)) / ticks_per_ms);
      kinds += part;
    }
    char part[160];
    std::snprintf(part, sizeof part, "; of the buffer views', finding their host buffer %.1f ms, D3D12's view calls %.1f ms",
                  static_cast<double>(n.lookup_ticks.load(std::memory_order_relaxed)) / ticks_per_ms,
                  static_cast<double>(n.view_call_ticks.load(std::memory_order_relaxed)) / ticks_per_ms);
    scans += "; slots made (AMERICAS_CPU_TIMING), by their words: " + kinds + part;
    if (const std::string lookups = host_lookup_report(); !lookups.empty()) scans += "; " + lookups;
  }
  {
    static constexpr const char* kCauses[kUnreachableCauses] = {"past the title's addresses", "a page mapped by nothing",
                                                               "committed-pool pages out of the pool's order", "lazy-pool pages", "other"};
    std::string by_cause;
    for (int c = 0; c < kUnreachableCauses; ++c) {
      const uint64_t srv = n.unreachable[c][0].load(std::memory_order_relaxed), uav = n.unreachable[c][1].load(std::memory_order_relaxed),
                     cbv = n.unreachable[c][2].load(std::memory_order_relaxed);
      if (!(srv | uav | cbv)) continue;
      by_cause += std::string(by_cause.empty() ? "" : ", ") + kCauses[c] + " (SRV " + std::to_string(srv) + ", UAV " + std::to_string(uav) + ", CBV " +
              std::to_string(cbv) + ")";
    }
    if (!by_cause.empty()) {
      size_t pool_buffers = 0;
      uint64_t pool_bytes = 0;
      {
        std::lock_guard g(n.unreachable_lock);
        pool_buffers = n.unreachable_pool.size();
        for (const auto& [address, b] : n.unreachable_pool) pool_bytes += b;
      }
      scans += "; buffer views made null for want of a host buffer, by cause: " + by_cause + "; distinct committed-pool buffers among them " +
               std::to_string(pool_buffers) + " (" + format_bytes(pool_bytes) + ")";
    }
  }
  if (!causes.empty()) scans += "; binds that made slots, by the first thing found: " + causes;
  if (!retyped.empty()) scans += "; slots made as one type and read as another: " + retyped;
  scans += "; slots made again as another range type, their words the same " + std::to_string(n.retyped_same.load(std::memory_order_relaxed)) +
           ", new " + std::to_string(n.retyped_new.load(std::memory_order_relaxed));
  {
    static constexpr const char* kKinds[3] = {"ours", "title V#", "other"};
    std::string pairs;
    for (int a = 0; a < 8; ++a)
      for (int b = 0; b < 8; ++b)
        for (int k = 0; k < 3; ++k) {
          if (const uint64_t c = n.retyped_pair[a][b][k].load(std::memory_order_relaxed)) {
            pairs += (pairs.empty() ? "" : ", ") + std::to_string(a) + "->" + std::to_string(b) + " " + kKinds[k] + " " + std::to_string(c);
          }
        }
    if (!pairs.empty()) scans += " (by make type, was->now: " + pairs + ")";
  }
  return "slots made: " + (text.empty() ? std::string("none") : text) + "; buffer views the title made " + std::to_string(buffers) +
         " (each in its descriptor), samplers known " + std::to_string(samplers) + "; title heaps " + std::to_string(heaps) + "; aligned copies of views: " + std::to_string(shadows) +
         " alive in " + format_bytes(shadow_bytes) + ", " + std::to_string(shadows_freed) + " given back, copied " + std::to_string(shadow_copies) +
         " times before submissions and " + std::to_string(list_copies) + " in lists before their draws and dispatches (" +
         std::to_string(n.shadow_list_again.load(std::memory_order_relaxed)) + " of them again after a barrier in the same list)" +
         " (" + format_bytes(shadow_copied) + "; by kind, views made / copies / bytes: " + shadow_kinds + "); buffers placed for structured views " + std::to_string(host_aligned_buffers()) +
         "; binds that only looked " + std::to_string(n.binds_looked.load(std::memory_order_relaxed)) + " (slots read " +
         std::to_string(n.slots_looked.load(std::memory_order_relaxed)) + "), that made slots with the lock shared " +
         std::to_string(n.binds_shared.load(std::memory_order_relaxed)) + ", with it alone " +
         std::to_string(n.binds_made.load(std::memory_order_relaxed)) + ", slots they left to the maker " +
         std::to_string(n.slots_left.load(std::memory_order_relaxed)) + "; marked slots taken " +
         std::to_string(n.scan_marked.load(std::memory_order_relaxed)) + ", written without a mark " +
         std::to_string(n.scan_unmarked.load(std::memory_order_relaxed)) + " in " + std::to_string(n.scan_checks.load(std::memory_order_relaxed)) +
         " checks" + scans;
}

}  // namespace am::rt::d3d12x

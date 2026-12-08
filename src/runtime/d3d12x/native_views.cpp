#include "runtime/d3d12x/native_views.h"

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
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {
namespace {

using Microsoft::WRL::ComPtr;

bool env_text_is(const char* name, const char* value) {
  char text[32] = {};
  return GetEnvironmentVariableA(name, text, sizeof text) && _stricmp(text, value) == 0;
}

// views.cpp's record (the first 16 bytes of descriptors that hold no T# or V#): its magic and kinds.
constexpr uint32_t kRecordMagic = 0x56444D41;  // "AMDV"
constexpr uint16_t kRecordNull = 0, kRecordSampler = 6;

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
  uint32_t generation = 1;
};

struct BufferKey {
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

using TKey = std::array<uint32_t, 8>;
struct TKeyHash {
  size_t operator()(const TKey& k) const {
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t w : k) h = (h ^ w) * 0x100000001B3ull;
    return static_cast<size_t>(h);
  }
};

// What a host heap's slot was made from.
struct Slot {
  uint32_t words[8];
  uint32_t made;    // 0: not made (or made null since); else the range type it was made as + 1
  uint32_t source;  // the translated heap's slot its view was copied from (textures); 0: none
};

struct HostHeap {
  uint64_t address = 0;
  uint32_t count = 0, type = 0;  // the title heap's descriptors and D3D12_DESCRIPTOR_HEAP_TYPE
  // The host heap's descriptors: the title's count, or D3D12's documented size where the driver
  // refused that (1,000,000 views, 2,048 samplers); slots past it are counted, never made.
  uint32_t host_count = 0;
  uint32_t size = 32;            // bytes per title descriptor
  ComPtr<ID3D12DescriptorHeap> heap;
  uint32_t generation = 0;  // the device it was made on (present::gpu_generation)
  bool failed = false;
  UINT step = 0;
  std::unique_ptr<Slot[]> slots;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu(uint32_t i) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T{i} * step;
    return h;
  }
};

// Counts since the start (the frame summary's native line).
enum Count {
  kMadeTextureSrv, kMadeTextureUav, kMadeBufferSrv, kMadeBufferUav, kMadeCbv, kMadeSampler, kMadeNull, kUnchanged,
  kTextureMissing, kTextureOnCbv, kBufferUnknown, kBufferUnreachable, kRawMisaligned, kStructuredMisaligned, kTypedMisaligned,
  kCbvMisaligned, kCbvShort, kBufferPlain, kRecordView, kSamplerUnknown, kSamplerOther, kTableOutside, kTableUnset, kUnbounded,
  kUnreadable, kHeapFailed, kPastHostHeap, kTitleBuffer, kCounts
};
constexpr const char* kCountNames[kCounts] = {
    "texture SRVs", "texture UAVs", "buffer SRVs", "buffer UAVs", "CBVs", "samplers", "null", "unchanged",
    "texture without a host view", "texture in a CBV range", "buffer view unknown", "buffer not reachable", "raw view misaligned",
    "structured view misaligned", "typed view misaligned", "CBV misaligned", "CBV under 256 bytes", "buffer view of no kind",
    "record without a view", "sampler unknown", "not a sampler", "table outside the heaps", "table not set", "unbounded range",
    "unreadable slot", "host heap not made", "slot past the host heap", "buffer descriptors the title wrote (counted again as made)"};

struct Native {
  std::mutex lock;
  std::vector<BufferView> buffers = std::vector<BufferView>(1);  // index 0: none
  std::unordered_map<BufferKey, uint32_t, BufferKeyHash> buffer_index;
  std::vector<D3D12_SAMPLER_DESC> samplers = std::vector<D3D12_SAMPLER_DESC>(1);
  std::map<std::array<uint8_t, sizeof(D3D12_SAMPLER_DESC)>, uint32_t> sampler_index;
  std::map<uint64_t, std::unique_ptr<HostHeap>> heaps;  // by title address
  struct Image {
    uint32_t views[3];  // the bindings' srv, alt and uav slots
    uint32_t flags;
  };
  std::unordered_map<TKey, Image, TKeyHash> images;
  std::unordered_map<uint32_t, std::vector<std::pair<HostHeap*, uint32_t>>> copies;  // translated slot -> host slots copied from it
  std::unordered_map<uint32_t, std::vector<TKey>> image_keys;                       // translated slot -> T#s cached with it
  std::atomic<uint64_t> counts[kCounts] = {};
  std::atomic<int> told[kCounts] = {};
  // Translated slots given back, taken under `lock` at the next call (their release runs under
  // the bindings' and GPU memory's locks, which `lock` is taken outside of).
  std::mutex released_lock;
  std::vector<uint32_t> released;
};

Native& native() {
  static Native* n = new Native;  // never destroyed: threads may still record at exit
  return *n;
}

void count(Count c, const char* what = nullptr) {
  Native& n = native();
  n.counts[c].fetch_add(1, std::memory_order_relaxed);
  if (what && n.told[c].fetch_add(1, std::memory_order_relaxed) < 6) logf("native: %s: %s", kCountNames[c], what);
}

ID3D12Device* device() {
  present::HostGpu* gpu = present::host_gpu();
  return gpu ? gpu->device.Get() : nullptr;
}

// The host heap behind `h`, made (again after a reattach) on first use.
bool ready(HostHeap& h) {
  const uint32_t generation = present::gpu_generation();
  if (h.heap && h.generation == generation) return true;
  if (h.failed && h.generation == generation) return false;
  h.heap.Reset();
  h.generation = generation;
  ID3D12Device* d = device();
  if (!d) return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd{};
  hd.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(h.type);
  hd.NumDescriptors = h.count;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  HRESULT made = d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.heap));
  // The driver's refusal is what it reports of its largest heap (the SDK here has no query for
  // it): once more at D3D12's documented size (the reference falls back the same way).
  const uint32_t documented = h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE : 1000000u;
  if (FAILED(made) && h.count > documented) {
    logf("native: the driver refused a host heap of %u %s descriptors (0x%08lx): made with %u, slots past it counted", h.count,
         h.type ? "sampler" : "view", static_cast<unsigned long>(made), documented);
    hd.NumDescriptors = documented;
    made = d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.heap));
  }
  if (FAILED(made)) {
    h.failed = true;
    count(kHeapFailed);
    logf("native: no host heap of %u %s descriptors behind the title's at 0x%s (0x%08lx)", h.count, h.type ? "sampler" : "view",
         hex(h.address).c_str(), static_cast<unsigned long>(made));
    return false;
  }
  h.failed = false;
  h.host_count = hd.NumDescriptors;
  h.step = d->GetDescriptorHandleIncrementSize(hd.Type);
  h.slots.reset(new Slot[h.host_count]());
  logf("native: host heap of %u %s descriptors behind the title's %u at 0x%s", h.host_count, h.type ? "sampler" : "view", h.count,
       hex(h.address).c_str());
  return true;
}

void make_null(HostHeap& h, uint32_t i, uint32_t type) {
  ID3D12Device* d = device();
  if (!d) return;
  if (h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    D3D12_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    d->CreateSampler(&s, h.cpu(i));
    return;
  }
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d->CreateUnorderedAccessView(nullptr, nullptr, &u, h.cpu(i));
  } else if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    d->CreateConstantBufferView(nullptr, h.cpu(i));
  } else {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    d->CreateShaderResourceView(nullptr, &v, h.cpu(i));
  }
}

// A buffer view of entry `b` as range type `type` at slot i; false: made null (counted).
bool make_buffer(HostHeap& h, uint32_t i, uint32_t type, const BufferView& b) {
  ID3D12Resource* resource = nullptr;
  uint64_t offset = 0;
  if (!b.bytes || !host_buffer_at(b.address, b.bytes, &resource, &offset)) {
    count(kBufferUnreachable, ("0x" + hex(b.address) + " +" + std::to_string(b.bytes)).c_str());
    return false;
  }
  ID3D12Device* d = device();
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    const D3D12_GPU_VIRTUAL_ADDRESS at = resource->GetGPUVirtualAddress() + offset;
    if (at % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) {
      // (Made as it is, D3D12 removes the device: DXGI_ERROR_INVALID_CALL, with or without its
      // debug layer, on AMD's hardware too, whose V# would take it.)
      count(kCbvMisaligned, ("0x" + hex(b.address) + " +" + std::to_string(b.bytes)).c_str());
      return false;
    }
    const uint64_t room = resource->GetDesc().Width - offset;
    uint64_t bytes = std::min<uint64_t>((b.bytes + 255) & ~uint64_t{255}, 65536);
    bytes = std::min<uint64_t>(bytes, room & ~uint64_t{255});
    if (bytes < 256) {
      count(kCbvShort);
      return false;
    }
    D3D12_CONSTANT_BUFFER_VIEW_DESC c{at, static_cast<UINT>(bytes)};
    d->CreateConstantBufferView(&c, h.cpu(i));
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
  if (offset % align) {
    count(misaligned, ("0x" + hex(b.address) + " +" + std::to_string(b.bytes) + " element " + std::to_string(element)).c_str());
    return false;
  }
  const uint64_t first = offset / element, elements = b.bytes / element;
  if (type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
    u.Buffer.FirstElement = first;
    u.Buffer.NumElements = static_cast<UINT>(elements);
    u.Buffer.StructureByteStride = b.raw ? 0 : b.stride;
    u.Buffer.Flags = b.raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
    d->CreateUnorderedAccessView(resource, nullptr, &u, h.cpu(i));
    count(kMadeBufferUav);
    return true;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.Format = b.raw ? DXGI_FORMAT_R32_TYPELESS : b.stride ? DXGI_FORMAT_UNKNOWN : static_cast<DXGI_FORMAT>(b.format);
  v.Buffer.FirstElement = first;
  v.Buffer.NumElements = static_cast<UINT>(elements);
  v.Buffer.StructureByteStride = b.raw ? 0 : b.stride;
  v.Buffer.Flags = b.raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
  d->CreateShaderResourceView(resource, &v, h.cpu(i));
  count(kMadeBufferSrv);
  return true;
}

// The bindings' views of the texture a T# names (made from title memory if not yet), cached.
const Native::Image* image_of(Native& n, const TKey& key) {
  if (const auto it = n.images.find(key); it != n.images.end()) return &it->second;
  Native::Image image{};
  if (!bindings_image_views(key.data(), image.views, &image.flags) || !image.views[0]) return nullptr;
  const auto [it, added] = n.images.emplace(key, image);
  for (const uint32_t v : image.views) {
    if (v) n.image_keys[v].push_back(key);
  }
  return &it->second;
}

// Makes slot i of `h` as range type `type` from the title's descriptor `w`.
void make_slot(Native& n, HostHeap& h, uint32_t i, uint32_t type) {
  Slot& s = h.slots[i];
  uint32_t w[8] = {};
  if (!read_title(h.address + uint64_t{i} * h.size, w, h.size)) {
    count(kUnreadable);
    return;
  }
  if (s.made == type + 1 && std::memcmp(s.words, w, h.size) == 0) {
    count(kUnchanged);
    return;
  }
  std::memcpy(s.words, w, h.size);
  s.made = type + 1;
  s.source = 0;
  ID3D12Device* d = device();
  if (!d) return;
  bool made = false;
  if (h.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    if (w[0] == kRecordMagic && (w[1] & 0xFFFF) == kRecordSampler) {
      const uint32_t index = w[2], generation = w[3];
      if (index && index < n.samplers.size() && generation == 1) {
        d->CreateSampler(&n.samplers[index], h.cpu(i));
        count(kMadeSampler);
        made = true;
      } else {
        count(kSamplerUnknown);
      }
    } else if (w[0] | w[1] | w[2] | w[3]) {
      count(kSamplerOther, ("words " + hex_bytes(w, 16)).c_str());
    }
  } else if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) {
    // null
  } else if (w[4] == kNativeTag) {
    const uint32_t index = w[5], generation = w[6];
    if (index && index < n.buffers.size() && n.buffers[index].generation == generation) {
      made = make_buffer(h, i, type, n.buffers[index]);
    } else {
      count(kBufferUnknown);
    }
  } else if (w[0] == kRecordMagic) {
    if ((w[1] & 0xFFFF) != kRecordNull) count(kRecordView, ("kind " + std::to_string(w[1] & 0xFFFF)).c_str());
  } else if ((w[3] >> 30) == 0 && !(w[4] | w[5] | w[6] | w[7])) {
    // A buffer descriptor (V#) the title wrote itself, not through CreateShaderResourceView (its
    // engine writes console descriptors; an image's T# has type 8 or above in word 3's top
    // bits): the view its fields describe. RDNA 2: base address 48 bits, stride 14 bits, the
    // number of records (elements by the stride, bytes without one): a structured view by the
    // stride, a raw view without one (the reference's book.rs reads them the same way).
    BufferView b;
    b.address = w[0] | (uint64_t{w[1] & 0xFFFFu} << 32);
    b.stride = (w[1] >> 16) & 0x3FFFu;
    b.raw = b.stride == 0;
    b.bytes = uint64_t{w[2]} * std::max(b.stride, 1u);
    b.kind = type;
    count(kTitleBuffer, ("V# " + hex_bytes(w, 16)).c_str());
    made = make_buffer(h, i, type, b);
  } else if (type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
    count(kTextureOnCbv, ("slot " + std::to_string(i) + ": " + hex_bytes(w, 32)).c_str());
  } else {
    TKey key;
    std::copy(w, w + 8, key.begin());
    const Native::Image* image = image_of(n, key);
    const uint32_t view = !image ? 0 : type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? image->views[2] : image->views[0];
    const D3D12_CPU_DESCRIPTOR_HANDLE from = view ? view_slot_twin(view) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    if (from.ptr) {
      d->CopyDescriptorsSimple(1, h.cpu(i), from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      s.source = view;
      n.copies[view].emplace_back(&h, i);
      count(type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? kMadeTextureUav : kMadeTextureSrv);
      made = true;
    } else {
      count(kTextureMissing, ("T# " + hex_bytes(w, 32)).c_str());
    }
  }
  if (!made) {
    make_null(h, i, type);
    count(kMadeNull);
  }
}

// Translated slots given back since the last call: host slots copied from them made null (and
// made again at their next use), cached T#s naming them forgotten.
void take_released(Native& n) {
  std::vector<uint32_t> released;
  {
    std::lock_guard g(n.released_lock);
    released.swap(n.released);
  }
  for (const uint32_t index : released) {
    if (const auto it = n.copies.find(index); it != n.copies.end()) {
      for (const auto& [heap, slot] : it->second) {
        Slot& s = heap->slots[slot];
        if (s.source != index || !heap->heap) continue;
        make_null(*heap, slot, s.made ? s.made - 1 : 0);
        s.made = 0;
        s.source = 0;
      }
      n.copies.erase(it);
    }
    if (const auto it = n.image_keys.find(index); it != n.image_keys.end()) {
      for (const TKey& key : it->second) n.images.erase(key);
      n.image_keys.erase(it);
    }
  }
}

}  // namespace

bool lifted_mode() {
  static const bool on = env_text_is("AMERICAS_PROGRAMS", "lifted");
  return on;
}

bool native_heaps_on() {
  static const bool on = lifted_mode() || GetEnvironmentVariableA("AMERICAS_NATIVE_HEAPS", nullptr, 0) != 0;
  return on;
}

void native_note_buffer(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t bytes, uint32_t format, uint32_t stride, bool raw) {
  if (!native_heaps_on()) return;
  Native& n = native();
  const BufferKey key{address, bytes, kind, raw ? 0u : format, raw ? 0u : stride, raw ? 1u : 0u};
  uint32_t index = 0;
  {
    std::lock_guard g(n.lock);
    const auto [it, added] = n.buffer_index.emplace(key, static_cast<uint32_t>(n.buffers.size()));
    if (added) {
      BufferView b;
      b.address = address;
      b.bytes = bytes;
      b.kind = kind;
      b.format = key.format;
      b.stride = key.stride;
      b.raw = raw;
      n.buffers.push_back(b);
    }
    index = it->second;
  }
  words[4] = kNativeTag;
  words[5] = index;
  words[6] = 1;
}

uint64_t native_note_sampler(const D3D12_SAMPLER_DESC& desc) {
  if (!lifted_mode()) return 0;  // translated programs key samplers by the record's words as they were
  Native& n = native();
  std::array<uint8_t, sizeof(D3D12_SAMPLER_DESC)> key{};
  std::memcpy(key.data(), &desc, sizeof desc);
  std::lock_guard g(n.lock);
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

void native_heap_made(uint64_t address, uint32_t count, uint32_t type) {
  if (!native_heaps_on() || !count || type > D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
  Native& n = native();
  auto h = std::make_unique<HostHeap>();
  h->address = address;
  h->count = count;
  h->type = type;
  h->size = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 16 : 32;
  std::lock_guard g(n.lock);
  n.heaps[address] = std::move(h);
}

void native_heap_gone(uint64_t address) {
  if (!native_heaps_on()) return;
  Native& n = native();
  std::lock_guard g(n.lock);
  const auto it = n.heaps.find(address);
  if (it == n.heaps.end()) return;
  const HostHeap* gone = it->second.get();
  for (auto& [index, list] : n.copies) std::erase_if(list, [&](const auto& e) { return e.first == gone; });
  n.heaps.erase(it);
}

void native_view_slot_released(uint32_t index) {
  if (!native_heaps_on() || !index) return;
  Native& n = native();
  std::lock_guard g(n.released_lock);
  n.released.push_back(index);
}

void native_make_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count_args) {
  if (!native_heaps_on()) return;
  Native& n = native();
  std::lock_guard g(n.lock);
  take_released(n);
  const size_t params = std::min(rs.parameters.size(), count_args);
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
      count(kTableOutside, ("0x" + hex(handle)).c_str());
      continue;
    }
    HostHeap& h = *std::prev(it)->second;
    if (handle - h.address >= uint64_t{h.count} * h.size) {
      count(kTableOutside, ("0x" + hex(handle)).c_str());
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
        make_slot(n, h, static_cast<uint32_t>(slot), r.type);
      }
      at = start + r.count;
    }
  }
}

bool lifted_stage(const char* stage) {
  if (!lifted_mode()) return false;
  static const std::string stages = [] {
    char text[64] = {};
    return GetEnvironmentVariableA("AMERICAS_LIFTED_STAGES", text, sizeof text) ? std::string(text) : std::string();
  }();
  if (stages.empty()) return true;
  for (size_t at = 0; at <= stages.size();) {
    const size_t end = std::min(stages.find_first_of(",;", at), stages.size());
    if (stages.compare(at, end - at, stage) == 0) return true;
    at = end + 1;
  }
  return false;
}

bool lifted_graphics() {
  static const bool on = lifted_stage("vs") || lifted_stage("ps") || lifted_stage("ms") || lifted_stage("gs");
  return on;
}

uint32_t native_heaps_for(const uint64_t heap_address[2], ID3D12DescriptorHeap* out[2]) {
  Native& n = native();
  std::lock_guard g(n.lock);
  uint32_t count = 0;
  for (int k = 0; k < 2; ++k) {
    const auto it = heap_address[k] ? n.heaps.find(heap_address[k]) : n.heaps.end();
    if (it == n.heaps.end() || !ready(*it->second)) continue;
    out[count++] = it->second->heap.Get();
  }
  return count;
}

D3D12_GPU_DESCRIPTOR_HANDLE native_gpu_handle(uint64_t title_handle) {
  Native& n = native();
  std::lock_guard g(n.lock);
  auto it = n.heaps.upper_bound(title_handle);
  if (!title_handle || it == n.heaps.begin()) return {};
  HostHeap& h = *std::prev(it)->second;
  if (title_handle - h.address >= uint64_t{h.count} * h.size || !ready(h)) return {};
  if ((title_handle - h.address) / h.size >= h.host_count) return {};  // past the host heap (counted where its slots are made)
  D3D12_GPU_DESCRIPTOR_HANDLE at = h.heap->GetGPUDescriptorHandleForHeapStart();
  at.ptr += ((title_handle - h.address) / h.size) * h.step;
  return at;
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
  size_t buffers = 0, samplers = 0, heaps = 0;
  {
    std::lock_guard g(n.lock);
    buffers = n.buffers.size() - 1;
    samplers = n.samplers.size() - 1;
    heaps = n.heaps.size();
  }
  return "slots made: " + (text.empty() ? std::string("none") : text) + "; views known: " + std::to_string(buffers) + " buffers, " +
         std::to_string(samplers) + " samplers; title heaps " + std::to_string(heaps);
}

}  // namespace am::rt::d3d12x

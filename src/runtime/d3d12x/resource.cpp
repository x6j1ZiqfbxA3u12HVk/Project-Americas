// Resources. Memory is unified on the console: a resource's GPU virtual address is its CPU
// address, and its memory comes from XMemAlloc with the graphics runtime's allocator id, so the
// title's allocation hooks place it (the game places its back buffers in a budget of its own and
// checks that they filled it).
//
// The resource's slots follow D3D12's ID3D12Resource order (to confirm by the game's calls; each
// implemented slot traces its first calls).

#include <map>
#include <vector>
#include <mutex>
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>

#include "core/text.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/object.h"
#include "runtime/hle/xmem.h"
#include "runtime/log.h"
#include "runtime/title_hooks.h"

namespace am::rt::d3d12x {
namespace {

namespace xalloc = hle::xalloc;

// Textures the GPU writes (render targets, depth, unordered access), by their memory's start:
// a descriptor the title builds itself names memory, not a resource (gpu_texture_at).
std::mutex g_gpu_textures_lock;
std::map<uint64_t, const void*> g_gpu_textures;
std::map<uint64_t, uint64_t> g_gpu_texture_sizes;  // by start: bytes
// Every one placed at each start, oldest first (aliased memory: several at one address).
std::map<uint64_t, std::vector<const void*>> g_gpu_textures_all;

void note_gpu_texture(const void* resource, const D3D12_RESOURCE_DESC& d, uint64_t address) {
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !address) return;
  if (!(d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return;
  std::lock_guard g(g_gpu_textures_lock);
  g_gpu_textures[address] = resource;  // the latest placed there wins (aliased memory)
  g_gpu_textures_all[address].push_back(resource);
  D3D12_RESOURCE_ALLOCATION_INFO info = allocation_info(d);
  g_gpu_texture_sizes[address] = info.SizeInBytes == UINT64_MAX ? 0 : info.SizeInBytes;
}

void forget_gpu_texture(const void* resource, uint64_t address) {
  std::lock_guard g(g_gpu_textures_lock);
  auto it = g_gpu_textures.find(address);
  if (it != g_gpu_textures.end() && it->second == resource) g_gpu_textures.erase(it);
  if (auto all = g_gpu_textures_all.find(address); all != g_gpu_textures_all.end()) {
    std::erase(all->second, resource);
    if (all->second.empty()) g_gpu_textures_all.erase(all);
  }
}

struct Resource : Object {
  D3D12_RESOURCE_DESC desc{};
  D3D12_HEAP_PROPERTIES heap{};
  uint32_t heap_flags = 0;
  uint32_t initial_layout = 0;  // a D3D12_BARRIER_LAYOUT (slot 127) or D3D12_RESOURCE_STATES (slot 27)
  uint64_t address = 0;     // CPU and GPU address
  uint64_t size = 0;        // bytes reserved for it
  uint64_t attributes = 0;  // XMemAlloc's, for the free
  bool owned = false;       // false: placed in the title's memory, which stays the title's
  Object* device = nullptr;

  ~Resource() {
    copy_back_forget_resource(this);
    forget_gpu_texture(this, address);
    forget_host_texture(this);
    if (owned && address) hle::xmem_free(reinterpret_cast<void*>(address), attributes);
  }
};

// Slot 7: GetDevice(riid, out).
HRESULT WINAPI get_device(Resource* self, const GUID* iid, void** out) {
  trace(self, 7, "GetDevice", 0, 0, 0);
  if (!out) return E_POINTER;
  if (!self->device) {
    *out = nullptr;
    return E_FAIL;
  }
  return query_interface(self->device, iid, out);
}

// Slot 8: Map(subresource, read range, data). Every resource is CPU-visible here; textures map
// at their start (subresource offsets wait for the console's texture layouts).
HRESULT WINAPI map(Resource* self, UINT subresource, const D3D12_RANGE*, void** data) {
  trace(self, 8, "Map", subresource, reinterpret_cast<uint64_t>(data), 0);
  if (data) *data = reinterpret_cast<void*>(self->address);
  return S_OK;
}

// Slot 9: Unmap(subresource, written range). Memory is unified: nothing to copy. The end of the
// CPU's write window on a texture: our copy of it is uploaded again (the title's texture events,
// title_hooks.h). Inside tex_unlock, which makes most of the title's Unmaps, the lock says what
// was written: nothing when it was taken to read, else its range; any other Unmap of a texture,
// the whole texture. Buffers are not textures' memory: nothing.
void WINAPI unmap(Resource* self, UINT subresource, const D3D12_RANGE*) {
  trace(self, 9, "Unmap", subresource, 0, 0);
  if (self->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !self->address) return;
  const uint64_t first = self->address, end = self->size == UINT64_MAX ? first : first + self->size;
  if (const TitleUnlock* lock = title_unlock_now()) {
    if (lock->mode == kLockRead) {
      // The CPU reads what the GPU wrote: copied back for linear textures (copy_back.h).
      if (self->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        copy_back_read_map(self, self->desc, self->address);
      }
      return;
    }
    const uint64_t at = title_gpu_address(lock->pointer);
    if (lock->size && at >= first && at < end) {
      notify_title_write(at, std::min(lock->size, end - at));
      return;
    }
  }
  if (end > first) notify_title_write(first, end - first);
}

// Slot 10: GetDesc (struct return).
D3D12_RESOURCE_DESC* WINAPI get_desc(uint64_t a0, uint64_t a1) {
  Object* self = nullptr;
  auto* out = struct_return_args<D3D12_RESOURCE_DESC>(a0, a1, self);
  trace(self, 10, "GetDesc", 0, 0, 0);
  std::memcpy(out, &static_cast<Resource*>(self)->desc, sizeof(D3D12_RESOURCE_DESC));
  return out;
}

// Slot 11: GetGPUVirtualAddress. D3D12 gives 0 for textures; the console's textures have
// addresses too, and the title's shaders read them from descriptors it writes itself.
uint64_t WINAPI get_gpu_virtual_address(Resource* self) {
  trace(self, 11, "GetGPUVirtualAddress", self->address, 0, 0);
  return self->address;
}

// Slot 14: GetHeapProperties(properties, flags).
HRESULT WINAPI get_heap_properties(Resource* self, D3D12_HEAP_PROPERTIES* props, D3D12_HEAP_FLAGS* flags) {
  trace(self, 14, "GetHeapProperties", 0, 0, 0);
  if (props) *props = self->heap;
  if (flags) *flags = static_cast<D3D12_HEAP_FLAGS>(self->heap_flags);
  return S_OK;
}

const Kind& resource_kind() {
  static const Kind k("resource", 64,
                      {
                          {7, "GetDevice", reinterpret_cast<void*>(&get_device)},
                          {8, "Map", reinterpret_cast<void*>(&map)},
                          {9, "Unmap", reinterpret_cast<void*>(&unmap)},
                          {10, "GetDesc", reinterpret_cast<void*>(&get_desc)},
                          {11, "GetGPUVirtualAddress", reinterpret_cast<void*>(&get_gpu_virtual_address)},
                          {14, "GetHeapProperties", reinterpret_cast<void*>(&get_heap_properties)},
                      });
  return k;
}

}  // namespace

// Large pages for resources of 2 MiB and more (the game's back-buffer budget takes only those),
// 64 KiB pages for the rest unless they need no more than 4 KiB alignment. Memory type 0: no
// handler on the path reads it.
uint64_t resource_attributes(uint64_t size, uint64_t alignment) {
  constexpr uint64_t k2M = 2u << 20, k64K = 64u << 10;
  const uint64_t page = size >= k2M ? xalloc::kPageLarge : alignment >= k64K ? xalloc::kPage64K : xalloc::kPage4K;
  const uint32_t shift = static_cast<uint32_t>(std::countr_zero(std::max<uint64_t>(std::bit_ceil(alignment), 16)));
  return xalloc::attributes(page, xalloc::kAllocatorD3D, shift);
}

HRESULT create_committed_resource(Object* device, const D3D12_HEAP_PROPERTIES* heap, uint32_t heap_flags,
                                  const D3D12_RESOURCE_DESC* desc, uint32_t initial_layout,
                                  const D3D12_CLEAR_VALUE* /*clear*/, const GUID* /*riid*/, void** out) {
  if (!desc || !heap) return E_INVALIDARG;
  const D3D12_RESOURCE_ALLOCATION_INFO info = allocation_info(*desc);
  if (info.SizeInBytes == UINT64_MAX || !info.SizeInBytes) return E_INVALIDARG;
  if (!out) return S_FALSE;  // D3D12: a null out pointer only checks the arguments
  *out = nullptr;
  const uint64_t alignment = std::max<uint64_t>(info.Alignment, desc->Alignment);
  const uint64_t attributes = resource_attributes(info.SizeInBytes, alignment);
  void* memory = hle::xmem_alloc(info.SizeInBytes, attributes);
  if (!memory) {
    logf("d3d12x: no memory for a resource of %s", format_bytes(info.SizeInBytes).c_str());
    return E_OUTOFMEMORY;
  }
  // D3D12 hands out committed resources zeroed unless asked not to.
  if (!(heap_flags & D3D12_HEAP_FLAG_CREATE_NOT_ZEROED)) std::memset(memory, 0, info.SizeInBytes);

  auto* r = make_object<Resource>(resource_kind());
  r->desc = *desc;
  r->heap = *heap;
  r->heap_flags = heap_flags;
  r->initial_layout = initial_layout;
  r->address = reinterpret_cast<uint64_t>(memory);
  r->size = info.SizeInBytes;
  r->attributes = attributes;
  r->owned = true;
  note_gpu_texture(r, *desc, r->address);
  r->device = device;
  static std::atomic<int> logged{0};
  const uint32_t cf = static_cast<uint32_t>(desc->Format);
  if (logged.fetch_add(1, std::memory_order_relaxed) < 64 || (cf >= 118 && cf <= 120)) {
    logf("d3d12x: committed resource (dim %u, %llux%u x%u, %u mips, format %u, flags 0x%x; heap %u, flags 0x%x, layout %u)"
         " = %p: %s at 0x%s, attributes 0x%s",
         desc->Dimension, static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize,
         desc->MipLevels, desc->Format, desc->Flags, heap->Type, heap_flags, initial_layout, static_cast<void*>(r),
         format_bytes(r->size).c_str(), hex(r->address).c_str(), hex(attributes).c_str());
  }
  *out = r;
  return S_OK;
}

const void* gpu_texture_at(uint64_t address) {
  std::lock_guard g(g_gpu_textures_lock);
  auto it = g_gpu_textures.find(address);
  return it == g_gpu_textures.end() ? nullptr : it->second;
}

const void* gpu_texture_at_sized(uint64_t address, uint64_t width, uint32_t height) {
  std::lock_guard g(g_gpu_textures_lock);
  auto it = g_gpu_textures_all.find(address);
  if (it == g_gpu_textures_all.end()) return nullptr;
  for (auto r = it->second.rbegin(); r != it->second.rend(); ++r) {
    D3D12_RESOURCE_DESC d{};
    if (resource_memory(*r, &d, nullptr) && d.Width == width && d.Height == height) return *r;
  }
  return nullptr;
}

const void* gpu_texture_covering(uint64_t address, uint64_t* base) {
  std::lock_guard g(g_gpu_textures_lock);
  auto it = g_gpu_textures.upper_bound(address);
  if (it == g_gpu_textures.begin()) return nullptr;
  --it;
  const auto size = g_gpu_texture_sizes.find(it->first);
  if (size == g_gpu_texture_sizes.end() || address >= it->first + size->second) return nullptr;
  if (base) *base = it->first;
  return it->second;
}

bool resource_memory(const void* object, D3D12_RESOURCE_DESC* desc, uint64_t* address) {
  Object* o = object_of_kind(object, resource_kind());
  if (!o) return false;
  const auto* r = static_cast<const Resource*>(o);
  if (desc) *desc = r->desc;
  if (address) *address = r->address;
  return r->address != 0;
}

HRESULT create_placed_resource_at(Object* device, uint64_t address, const D3D12_RESOURCE_DESC* desc,
                                  uint32_t initial_layout, const D3D12_CLEAR_VALUE* /*clear*/, const GUID* /*riid*/,
                                  void** out) {
  if (!desc) return E_INVALIDARG;
  const D3D12_RESOURCE_ALLOCATION_INFO info = allocation_info(*desc);
  if (info.SizeInBytes == UINT64_MAX || !info.SizeInBytes) return E_INVALIDARG;
  if (!out) return S_FALSE;
  *out = nullptr;
  auto* r = make_object<Resource>(resource_kind());
  r->desc = *desc;
  r->heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  r->initial_layout = initial_layout;
  r->address = address;
  r->size = info.SizeInBytes;
  r->device = device;
  note_gpu_texture(r, *desc, address);
  {
    // The console's 16-bit depth with stencil (118-120) and what else the title places over its
    // memory (its planes may be written through another resource there): logged.
    static std::mutex lock;
    static std::vector<std::pair<uint64_t, uint64_t>> d16s8;
    struct Placed {
      uint64_t at, size;
      uint32_t dim, format, flags;
      uint64_t width;
      uint32_t height;
    };
    static std::vector<Placed> placed;  // every placed resource so far (what was there before a D16S8)
    const uint32_t f = static_cast<uint32_t>(desc->Format);
    std::lock_guard g(lock);
    const bool mine = f >= 118 && f <= 120;
    bool over = false;
    for (const auto& [at, size] : d16s8) over = over || (address < at + size && at < address + r->size);
    if (mine && d16s8.size() < 64) {
      d16s8.emplace_back(address, r->size);
      for (const Placed& p : placed) {
        if (address < p.at + p.size && p.at < address + r->size) {
          logf("d3d12x: placed before over the 16-bit depth with stencil at 0x%s: dim %u, %llux%u, format %u, flags 0x%x, at 0x%s +0x%llx, %s",
               hex(address).c_str(), p.dim, static_cast<unsigned long long>(p.width), p.height, p.format, p.flags, hex(p.at).c_str(),
               static_cast<unsigned long long>(p.at >= address ? p.at - address : 0), format_bytes(p.size).c_str());
        }
      }
    }
    if (placed.size() < 1000000) {
      placed.push_back({address, r->size, static_cast<uint32_t>(desc->Dimension), f, static_cast<uint32_t>(desc->Flags), desc->Width, desc->Height});
    }
    static std::atomic<int> told{0};
    if ((mine || over) && told.fetch_add(1, std::memory_order_relaxed) < 96) {
      logf("d3d12x: placed resource %s (dim %u, %llux%u x%u, %u mips, format %u, layout 0x%x, flags 0x%x; at 0x%s, %s) = %p #%04llx",
           mine ? "of 16-bit depth with stencil" : "over a 16-bit depth with stencil's memory", desc->Dimension,
           static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize, desc->MipLevels, desc->Format,
           static_cast<uint32_t>(desc->Layout), desc->Flags, hex(address).c_str(), format_bytes(r->size).c_str(), static_cast<void*>(r),
           static_cast<unsigned long long>((reinterpret_cast<uint64_t>(r) >> 4) & 0xFFFF));
    }
  }
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
    logf("d3d12x: placed resource (dim %u, %llux%u x%u, %u mips, format %u, layout 0x%x, flags 0x%x; at 0x%s, %s) = %p",
         desc->Dimension, static_cast<unsigned long long>(desc->Width), desc->Height, desc->DepthOrArraySize,
         desc->MipLevels, desc->Format, static_cast<uint32_t>(desc->Layout), desc->Flags, hex(address).c_str(),
         format_bytes(r->size).c_str(), static_cast<void*>(r));
  }
  *out = r;
  return S_OK;
}

}  // namespace am::rt::d3d12x

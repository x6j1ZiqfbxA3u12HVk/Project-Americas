// The D3D12.X device. Created by d3d12_xs!D3D12XboxCreateDevice; its slots are learned from the
// game's calls (object.h). Implemented so far: what the game calls before it creates anything.

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/object.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/root_signature.h"
#include "core/text.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/descriptor_marks.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/shader_service.h"

namespace am::rt::d3d12x {
namespace {

// The game asks for this interface (read from its call of D3D12XboxCreateDevice).
constexpr GUID kDeviceIid = {0x5405c344, 0xd457, 0x444e, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};

// Laid out as the title's inlined d3d12_x.h code reads it (docs/notes/descriptor-writes.md): its
// CreateConstantBufferView and CopyDescriptorsSimple test byte +0x18 and call the device when it
// is non-zero, else write the descriptors themselves (the reference's device.rs `out_of_line`).
// Through the device, every slot they write is ours to mark and is written whole.
struct Device : Object {
  uint8_t unread[0x10] = {};  // +0x08: the console device's fields the title's inlined code does not read
  uint8_t out_of_line = 1;    // +0x18
  uint32_t params[20] = {};   // the creation parameters, as passed
  Object* dxgi = nullptr;     // the DXGI view, made on first request
};

// Slot 0: D3D12 interfaces answer with the device itself; DXGI's with the device's DXGI view.
HRESULT WINAPI device_query_interface(Device* self, const GUID* iid, void** out) {
  if (!out) return E_POINTER;
  if (iid && is_dxgi_device_iid(*iid)) {
    if (!self->dxgi) self->dxgi = create_dxgi_device(self);
    add_ref(self->dxgi);
    *out = self->dxgi;
    return S_OK;
  }
  return query_interface(self, iid, out);
}

// Slot 26: GetCustomHeapProperties(node mask, heap type). The console's memory is unified: the
// answers are D3D12's for a UMA adapter.
D3D12_HEAP_PROPERTIES* WINAPI get_custom_heap_properties(uint64_t a0, uint64_t a1, UINT node_mask,
                                                         D3D12_HEAP_TYPE type) {
  Object* self = nullptr;
  auto* out = struct_return_args<D3D12_HEAP_PROPERTIES>(a0, a1, self);
  D3D12_HEAP_PROPERTIES p{};
  p.Type = D3D12_HEAP_TYPE_CUSTOM;
  p.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
  p.CreationNodeMask = node_mask ? node_mask : 1;
  p.VisibleNodeMask = p.CreationNodeMask;
  switch (type) {
    case D3D12_HEAP_TYPE_UPLOAD: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE; break;
    case D3D12_HEAP_TYPE_READBACK: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK; break;
    default: p.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE; break;
  }
  std::memcpy(out, &p, sizeof p);
  return out;
}

// Slot 8: CreateCommandQueue(desc, riid, out), as in D3D12.
HRESULT WINAPI create_command_queue(Device*, const void* desc, const GUID* riid, void** out) {
  return create_queue(desc, 16, riid, out, "CreateCommandQueue");
}

// Slot 36: CreateFence(initial value, flags, riid, out), as in D3D12.
HRESULT WINAPI create_fence_slot(Device*, UINT64 initial, UINT flags, const GUID* riid, void** out) {
  return create_fence(initial, flags, riid, out);
}

// Slot 48: the console's own queue creation; the game asks for the same interface as from
// CreateCommandQueue, with a larger description.
HRESULT WINAPI create_command_queue_x(Device*, const void* desc, const GUID* riid, void** out) {
  return create_queue(desc, 24, riid, out, "CreateCommandQueueX (slot 48)");
}

// Slot 9: CreateCommandAllocator(type, riid, out), as in D3D12.
HRESULT WINAPI create_command_allocator(Device*, UINT type, const GUID* riid, void** out) {
  return create_allocator(type, riid, out);
}

// Slot 73: the console's command list creation: (16-byte description, allocator, initial
// pipeline, riid, out).
HRESULT WINAPI create_command_list_x(Device*, const uint32_t* desc, Object* allocator, Object* pipeline,
                                     const GUID* riid, void** out) {
  return create_command_list(desc, allocator, pipeline, riid, out);
}

// Slot 15: GetDescriptorHandleIncrementSize(type), as in D3D12 (sizes: descriptor_size).
UINT WINAPI get_descriptor_handle_increment_size(Device* self, UINT type) {
  trace(self, 15, "GetDescriptorHandleIncrementSize", type, 0, 0);
  return descriptor_size(type);
}

// Slot 14: CreateDescriptorHeap(console description, riid, out).
HRESULT WINAPI create_descriptor_heap_slot(Device*, const void* desc, const GUID* riid, void** out) {
  return create_descriptor_heap(desc, riid, out);
}

// Slot 16: CreateRootSignature(node mask, blob, size, riid, out), as in D3D12.
HRESULT WINAPI create_root_signature_slot(Device*, UINT node_mask, const void* data, SIZE_T size, const GUID* riid,
                                          void** out) {
  return create_root_signature(node_mask, data, size, riid, out);
}

// Slot 62: the console's compute pipeline creation: (D3D12_COMPUTE_PIPELINE_STATE_DESC, two
// arguments passed as 0 so far, riid, out).
HRESULT WINAPI create_compute_pipeline_x(Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, uint64_t extra0,
                                         uint64_t extra1, const GUID* riid, void** out) {
  return create_compute_pipeline(desc, extra0, extra1, riid, out);
}

// Slot 86: CreatePipelineState(stream description, riid, out), as in D3D12.
HRESULT WINAPI create_pipeline_state(Device*, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* riid,
                                     void** out) {
  return create_pipeline_from_stream(desc, riid, out);
}

// Slots 57 and 67: console pipeline creations, (description, riid, out, ...). Slot 55: a
// pipeline derived from another with some state replaced: (base pipeline, count, descriptions,
// riid, out); each description is a type and the state (2: a D3D12_BLEND_DESC).
HRESULT WINAPI deserialize_graphics_pipeline_state_x(Device*, const void* desc, const GUID* riid, void** out) {
  return create_console_pipeline("DeserializeGraphicsPipelineStateX", false, desc, riid, out);
}
HRESULT WINAPI deserialize_compute_pipeline_state_x(Device*, const void* desc, const GUID* riid, void** out) {
  return create_console_pipeline("DeserializeComputePipelineStateX", true, desc, riid, out);
}
HRESULT WINAPI create_derived_graphics_pipeline_state_x(Device*, uint64_t a1, UINT count, const void* desc, const GUID* riid, void** out) {
  return create_derived_pipeline(reinterpret_cast<const void*>(a1), count, desc, riid, out);
}

// Slot 27: CreateCommittedResource(heap properties, heap flags, description, initial state,
// clear value, riid, out), as in D3D12.
HRESULT WINAPI create_committed_resource_slot(Device* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                              const D3D12_RESOURCE_DESC* desc, UINT initial_state,
                                              const D3D12_CLEAR_VALUE* clear, const GUID* riid, void** out) {
  return create_committed_resource(self, heap, heap_flags, desc, initial_state, clear, riid, out);
}

// Slot 76: CreateCommittedResourceX (SDK page id3d12device_createcommittedresourcex): D3D12's
// arguments with a D3D12XBOX_RESOURCE_DESC, D3D12_RESOURCE_DESC followed by DCC options (the
// compression of the console's colour targets, nothing on the PC). AMD's FidelityFX upscaler makes
// its resources with it (the Series S's upscaler).
HRESULT WINAPI create_committed_resource_dcc(Device* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                             const D3D12_RESOURCE_DESC* desc, UINT initial_state,
                                             const D3D12_CLEAR_VALUE* clear, const GUID* riid, void** out) {
  return create_committed_resource(self, heap, heap_flags, desc, initial_state, clear, riid, out);
}

// Slot 38: GetCopyableFootprints(description, first subresource, count, base offset, layouts,
// row counts, row sizes, total), as in D3D12. The layouts only describe a buffer the title fills
// and hands back to CopyTextureRegion, which reads them as given (copy.cpp), so D3D12's own
// rules answer (the host device's). The description's console flags and alignment are not
// D3D12's and change no footprint. FidelityFX sizes its upload buffers with it.
void WINAPI get_copyable_footprints(Device*, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count, UINT64 base,
                                    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* row_sizes,
                                    UINT64* total) {
  present::HostGpu* gpu = present::host_gpu();
  if (!desc || !gpu || !gpu->device) {
    if (total) *total = UINT64_MAX;
    return;
  }
  D3D12_RESOURCE_DESC d = *desc;
  d.Alignment = 0;
  d.Flags &= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
             D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  else if (d.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  gpu->device->GetCopyableFootprints(&d, first, count, base, layouts, rows, row_sizes, total);
}

// Slot 133: the console's placed resource creation at a GPU virtual address: (address,
// description, initial layout, clear value, riid, out). The game passes layout 0xFFFFFFFF
// (D3D12_BARRIER_LAYOUT_UNDEFINED).
HRESULT WINAPI create_placed_resource_x(Device* self, uint64_t address, const D3D12_RESOURCE_DESC* desc,
                                        UINT initial_layout, const D3D12_CLEAR_VALUE* clear, const GUID* riid,
                                        void** out) {
  return create_placed_resource_at(self, address, desc, initial_layout, clear, riid, out);
}

// Slot 70: the console's view creation from a description: (resource description, view
// description followed by the resource's GPU address at +40, destination descriptor).
void WINAPI create_view_x(Device*, const D3D12_RESOURCE_DESC* resource, const uint8_t* view, uint64_t dest) {
  const DescriptorsWritten written{dest, 32};  // (a shader-visible heap's slots marked: descriptor_marks.h)
  if (!view || !dest) return;
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  std::memcpy(&v, view, sizeof v);
  uint64_t address = 0;
  std::memcpy(&address, view + 40, sizeof address);
  write_shader_view(dest, resource, v, address);
}

// Slot 71: the unordered-access twin of slot 70: (resource description, UAV description followed
// by the resource's GPU address at +40, destination descriptor). Buffers get a V# over the
// address range (raw views in dwords); a texture gets the T# of a view over its memory.
void WINAPI create_uav_x(Device*, const D3D12_RESOURCE_DESC* resource, const uint8_t* view, uint64_t dest) {
  const DescriptorsWritten written{dest, 32};
  if (!view || !dest) return;
  D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
  std::memcpy(&u, view, sizeof u);
  uint64_t address = 0;
  std::memcpy(&address, view + 40, sizeof address);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("d3d12x: UAV (slot 71): dimension %u, format %u, at 0x%s", u.ViewDimension, u.Format, hex(address).c_str());
  }
  {
    // A view into the memory of a texture the GPU writes as a depth target (its planes written as
    // plain memory): said once each.
    uint64_t base = 0;
    if (const void* g = gpu_texture_covering(address, &base)) {
      D3D12_RESOURCE_DESC rd{};
      static std::atomic<int> told_depth{0};
      if (resource_memory(g, &rd, nullptr) && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
          told_depth.fetch_add(1, std::memory_order_relaxed) < 32) {
        logf("d3d12x: UAV (slot 71) into depth texture #%04llx (%llux%u format %u) +0x%llx: dimension %u, format %u, %u elements",
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(g) >> 4) & 0xFFFF), static_cast<unsigned long long>(rd.Width),
             rd.Height, rd.Format, static_cast<unsigned long long>(address - base), u.ViewDimension, u.Format, u.Buffer.NumElements);
      }
    }
  }
  if (u.ViewDimension == D3D12_UAV_DIMENSION_BUFFER || (resource && resource->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
    const bool raw = (u.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    const FormatSize f = format_size(u.Format);
    const uint64_t element = raw ? 4 : u.Buffer.StructureByteStride ? u.Buffer.StructureByteStride : std::max<uint32_t>(f.bytes, 1);
    const uint64_t count = u.Buffer.NumElements ? u.Buffer.NumElements : (resource ? resource->Width / element : 0);
    uint32_t words[8] = {};
    encode_buffer_descriptor(words, address + u.Buffer.FirstElement * element, count * element,
                             raw ? 0u : static_cast<uint32_t>(element));
    native_note_buffer(words, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, address + u.Buffer.FirstElement * element, count * element,
                       !raw && !u.Buffer.StructureByteStride ? static_cast<uint32_t>(u.Format) : 0u, raw ? 0u : u.Buffer.StructureByteStride, raw);
    std::memcpy(reinterpret_cast<void*>(dest), words, sizeof words);
    return;
  }
  // Textures: a view over the same memory (as slot 70 makes one).
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  v.Format = u.Format;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Texture2D.MipLevels = 1;
  v.Texture2D.MostDetailedMip = u.Texture2D.MipSlice;
  write_shader_view(dest, resource, v, address);
}

// Slot 39: CreateQueryHeap(description, riid, out): an object the title holds. An occlusion heap
// (types 0 and 9) keeps an answer for each query, which list.cpp counts on the host GPU and its
// ResolveQueryData stores; the other heaps' queries are answered when resolved (list.cpp,
// collect_writes).
struct QueryHeap : Object {
  D3D12_QUERY_HEAP_DESC desc{};
  std::shared_ptr<QueryAnswers> answers;  // occlusion heaps
};
const Kind& query_heap_kind() {
  static const Kind k("query heap", 16, {});
  return k;
}
HRESULT WINAPI create_query_heap(Device*, const D3D12_QUERY_HEAP_DESC* desc, const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  auto* h = make_object<QueryHeap>(query_heap_kind());
  if (desc) {
    h->desc = *desc;
    if (desc->Type == D3D12_QUERY_HEAP_TYPE_OCCLUSION || static_cast<uint32_t>(desc->Type) == 9) {
      h->answers = std::make_shared<QueryAnswers>();
      h->answers->counts.assign(desc->Count, 0);
    }
  }
  *out = h;
  return S_OK;
}

// Slot 41: CreateCommandSignature(description, root signature, riid, out): the record layout of
// indirect execution (ExecuteIndirect), kept for when the host runs it.
struct CommandSignature : Object {
  uint32_t stride = 0;
  std::vector<D3D12_INDIRECT_ARGUMENT_DESC> arguments;
};
const Kind& command_signature_kind() {
  static const Kind k("command signature", 16, {});
  return k;
}
}  // namespace

bool command_signature_shape(const void* object, uint32_t* stride, uint32_t* first_type, uint32_t* count) {
  Object* o = object_of_kind(object, command_signature_kind());
  if (!o) return false;
  const auto* s = static_cast<const CommandSignature*>(o);
  *stride = s->stride;
  *count = static_cast<uint32_t>(s->arguments.size());
  *first_type = s->arguments.empty() ? 0xFFFFFFFFu : static_cast<uint32_t>(s->arguments[0].Type);
  return true;
}

std::shared_ptr<QueryAnswers> query_answers(const void* heap) {
  Object* o = object_of_kind(heap, query_heap_kind());
  return o ? static_cast<const QueryHeap*>(o)->answers : nullptr;
}

namespace {

HRESULT WINAPI create_command_signature(Device*, const D3D12_COMMAND_SIGNATURE_DESC* desc, Object* /*root*/, const GUID* /*riid*/,
                                        void** out) {
  if (!out) return E_POINTER;
  if (!desc || (desc->NumArgumentDescs && !desc->pArgumentDescs)) return E_INVALIDARG;
  auto* s = make_object<CommandSignature>(command_signature_kind());
  s->stride = desc->ByteStride;
  s->arguments.assign(desc->pArgumentDescs, desc->pArgumentDescs + desc->NumArgumentDescs);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    std::string kinds;
    for (const auto& a : s->arguments) kinds += " " + std::to_string(a.Type);
    logf("d3d12x: command signature: stride %u, arguments%s", s->stride, kinds.c_str());
  }
  *out = s;
  return S_OK;
}

// Slot 74, RegisterPagePoolX(pool address, pages, handle out): locks a page pool's physical pages
// for the GPU's page mappings (queue slot 31). Our mappings take pool pages as they come; the
// handle names the pool (its address).
HRESULT WINAPI register_page_pool_x(Device*, uint64_t pool, UINT pages, HANDLE* handle) {
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("d3d12x: RegisterPagePoolX(0x%llx, %u pages)", static_cast<unsigned long long>(pool), pages);
  }
  if (!handle) return E_POINTER;
  *handle = reinterpret_cast<HANDLE>(pool | 1);
  return pool && pages ? S_OK : E_INVALIDARG;
}

// Slot 127: committed resource creation, shaped like D3D12's CreateCommittedResource3: (heap
// properties, heap flags, description, initial barrier layout, clear value, protected session,
// castable format count, castable formats, riid, out). The game asks for ID3D12Resource.
HRESULT WINAPI create_committed_resource_x(Device* self, const D3D12_HEAP_PROPERTIES* heap, UINT heap_flags,
                                           const D3D12_RESOURCE_DESC* desc, UINT initial_layout,
                                           const D3D12_CLEAR_VALUE* clear, void* /*protected_session*/,
                                           UINT /*castable_count*/, const DXGI_FORMAT* /*castable*/,
                                           const GUID* riid, void** out) {
  return create_committed_resource(self, heap, heap_flags, desc, initial_layout, clear, riid, out);
}

std::vector<Method> device_methods() {
  std::vector<Method> m = {
      {0, "QueryInterface", reinterpret_cast<void*>(&device_query_interface)},
      {8, "CreateCommandQueue", reinterpret_cast<void*>(&create_command_queue)},
      {9, "CreateCommandAllocator", reinterpret_cast<void*>(&create_command_allocator)},
      {14, "CreateDescriptorHeap", reinterpret_cast<void*>(&create_descriptor_heap_slot)},
      {15, "GetDescriptorHandleIncrementSize", reinterpret_cast<void*>(&get_descriptor_handle_increment_size)},
      {16, "CreateRootSignature", reinterpret_cast<void*>(&create_root_signature_slot)},
      {26, "GetCustomHeapProperties", reinterpret_cast<void*>(&get_custom_heap_properties)},
      {27, "CreateCommittedResource", reinterpret_cast<void*>(&create_committed_resource_slot)},
      {36, "CreateFence", reinterpret_cast<void*>(&create_fence_slot)},
      {48, "CreateCommandQueueX", reinterpret_cast<void*>(&create_command_queue_x)},
      {55, "CreateDerivedGraphicsPipelineStateX", reinterpret_cast<void*>(&create_derived_graphics_pipeline_state_x)},
      {57, "DeserializeGraphicsPipelineStateX", reinterpret_cast<void*>(&deserialize_graphics_pipeline_state_x)},
      {62, "CreateComputePipelineStateX", reinterpret_cast<void*>(&create_compute_pipeline_x)},
      {67, "DeserializeComputePipelineStateX", reinterpret_cast<void*>(&deserialize_compute_pipeline_state_x)},
      {70, "CreatePlacedRawShaderResourceViewX", reinterpret_cast<void*>(&create_view_x)},
      {71, "CreatePlacedRawUnorderedAccessViewX", reinterpret_cast<void*>(&create_uav_x)},
      {38, "GetCopyableFootprints", reinterpret_cast<void*>(&get_copyable_footprints)},
      {39, "CreateQueryHeap", reinterpret_cast<void*>(&create_query_heap)},
      {41, "CreateCommandSignature", reinterpret_cast<void*>(&create_command_signature)},
      {74, "RegisterPagePoolX", reinterpret_cast<void*>(&register_page_pool_x)},
      {76, "CreateCommittedResourceX", reinterpret_cast<void*>(&create_committed_resource_dcc)},
      {73, "CreateCommandListX", reinterpret_cast<void*>(&create_command_list_x)},
      {86, "CreatePipelineState", reinterpret_cast<void*>(&create_pipeline_state)},
      {127, "CreateCommittedResource3", reinterpret_cast<void*>(&create_committed_resource_x)},
      {133, "CreatePlacedResourceX1", reinterpret_cast<void*>(&create_placed_resource_x)},
  };
  add_view_methods(m);
  add_frame_methods(m);
  return m;
}

const Kind& device_kind() {
  static const Kind k("device", 256, device_methods());
  return k;
}

}  // namespace

// The game sizes its descriptor heaps in title memory with these. Resource descriptors on the
// console's GPU are 32 bytes for images (T#) and 16 for buffers (V#): a heap that holds both
// needs 32-byte slots. Samplers (S#) are 16. Render-target and depth descriptors exist only for
// our own use, so their size is ours to choose. (To confirm against the descriptor-table strides
// in the console's shaders.)
uint32_t descriptor_size(uint32_t type) {
  switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: return 32;
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: return 16;
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: return 64;
    default: return 32;  // the console's own heap type 4
  }
}

HRESULT WINAPI create_device(void* adapter, const uint32_t* params, const GUID* riid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  static_assert(offsetof(Device, out_of_line) == 0x18);
  auto* d = make_object<Device>(device_kind());
  if (params) std::memcpy(d->params, params, sizeof d->params);
  logf("D3D12XboxCreateDevice(adapter %p, iid %s)", adapter, riid ? guid_text(*riid).c_str() : "null");
  start_upload_workers();  // threads made here, with no lock of ours held (bindings.h)
  logf("  parameters: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
       d->params[0], d->params[1], d->params[2], d->params[3], d->params[4], d->params[5], d->params[6], d->params[7],
       d->params[8], d->params[9], d->params[10], d->params[11], d->params[12], d->params[13], d->params[14],
       d->params[15], d->params[16], d->params[17], d->params[18], d->params[19]);
  if (riid && !IsEqualGUID(*riid, kDeviceIid)) logf("  (an interface we have not seen the game ask for)");
  // The title wants its GPU programs from here on. The shader service compiles translated
  // programs: lifted mode runs lifted programs only (user, 2026-12-08), so it is not started.
  if (lifted_mode()) logf("shader service: not started: lifted mode (lifted programs only, no translated ones are compiled)");
  else start_shader_service();
  *out = d;
  return S_OK;
}

}  // namespace am::rt::d3d12x

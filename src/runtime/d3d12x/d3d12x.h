#pragma once

// d3d12_xs.dll's entry points (plan, section 5.5).

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace am::rt::d3d12x {

// D3D12XboxCreateDevice(adapter, parameters, riid, device): the adapter is null in the game's
// call; the parameters are an 80-byte block.
HRESULT WINAPI create_device(void* adapter, const uint32_t* params, const GUID* riid, void** out);

// Objects the device creates (queue.cpp). `how` names the creating method in the log.
HRESULT create_queue(const void* desc, size_t desc_size, const GUID* riid, void** out, const char* how);
HRESULT create_fence(uint64_t initial, uint32_t flags, const GUID* riid, void** out);

// replay.cpp: the freeze key (F9) was pressed: the frame lab captures the next world frame and the
// title stands still; pressed in the lab, the title goes on.
void replay_freeze_key();

struct Object;
// dxgi.cpp: the device's DXGI view (IDXGIDevice, with its adapter and output).
bool is_dxgi_device_iid(const GUID& iid);
Object* create_dxgi_device(Object* device);

// device.cpp: bytes per descriptor of a heap type, as the device reports them.
uint32_t descriptor_size(uint32_t type);

struct Method;
// views.cpp: device slots 17-25 and 108 (views, descriptor copies, allocation sizes).
void add_view_methods(std::vector<Method>& out);

// views.cpp: what a view wrote into its descriptor (kind: 1 CBV, 2 SRV, 3 UAV, 4 RTV, 5 DSV,
// 6 sampler; the resource object, or a GPU address for CBVs). False if the descriptor holds no
// view of ours.
struct ViewInfo {
  uint16_t kind = 0;
  uint16_t format = 0;
  uint64_t resource = 0;
  // A render-target or depth view's subresource: its mip, first slice and slice count (0: from
  // the first to the last). The title draws a texture's levels one by one (each a view of its
  // own) and a shadow map's faces slice by slice.
  uint16_t mip = 0, first_slice = 0, slices = 0;
};
bool read_view(uint64_t descriptor, ViewInfo& out);
// The descriptor a shader resource view writes for translated shaders, which read it as the
// console GPU does: a buffer descriptor (V#, 16 bytes) for buffers; for textures our record for
// now (texture descriptors come with images in the runtime binding).
void write_shader_view(uint64_t dest, const D3D12_RESOURCE_DESC* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view,
                       uint64_t address);
// An RDNA 2 buffer descriptor: base address, bytes, stride (0: raw).
void encode_buffer_descriptor(uint32_t out[4], uint64_t base, uint64_t bytes, uint32_t stride);
// A buffer view the title made (an SRV or UAV, `kind` its range type) of the buffer at `address`
// of `width` bytes: its descriptor in `words` (the V#, then the native heaps' note). `flags` as
// D3D12_BUFFER_SRV_FLAGS / _UAV_FLAGS, with the console's STRIDED_TYPED (2); `elements` 0: the
// whole buffer.
void write_buffer_view(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t width, uint32_t format, uint64_t first,
                       uint32_t elements, uint32_t stride, uint32_t flags);

// views.cpp: the bytes and alignment a resource needs (GetResourceAllocationInfo's rules).
D3D12_RESOURCE_ALLOCATION_INFO allocation_info(const D3D12_RESOURCE_DESC& d);

// resource.cpp: committed resources, their memory taken through XMemAlloc as on the console.
HRESULT create_committed_resource(Object* device, const D3D12_HEAP_PROPERTIES* heap, uint32_t heap_flags,
                                  const D3D12_RESOURCE_DESC* desc, uint32_t initial_layout,
                                  const D3D12_CLEAR_VALUE* clear, const GUID* riid, void** out);
// Device slot 133: a resource placed at a GPU virtual address of the title's (memory is
// unified: no heap). The memory stays the title's.
HRESULT create_placed_resource_at(Object* device, uint64_t address, const D3D12_RESOURCE_DESC* desc,
                                  uint32_t initial_layout, const D3D12_CLEAR_VALUE* clear, const GUID* riid,
                                  void** out);
// A resource's description and memory; false when `object` is not one of our resources.
bool resource_memory(const void* object, D3D12_RESOURCE_DESC* desc, uint64_t* address);
// The title's texture the GPU writes whose memory starts at `address` (the latest placed
// there); nullptr for none.
const void* gpu_texture_at(uint64_t address);
// Of the title's GPU-written textures whose memory starts at `address` (the title places several
// over the same memory: shadow maps of different sizes), the latest of that width and height;
// nullptr for none.
const void* gpu_texture_at_sized(uint64_t address, uint64_t width, uint32_t height);
// The one whose memory holds `address` (and its start); nullptr for none.
const void* gpu_texture_covering(uint64_t address, uint64_t* base);
// The XMemAlloc attributes for a resource's memory of `size` bytes at `alignment`.
uint64_t resource_attributes(uint64_t size, uint64_t alignment);

// pipeline.cpp: compute pipelines (device slot 62; the two extra arguments are kept), stream
// pipelines (slot 86), and the console's own pipeline creations (slots 55, 57, 67), whose
// descriptions are not read yet.
HRESULT create_compute_pipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, uint64_t extra0, uint64_t extra1,
                                const GUID* riid, void** out);
HRESULT create_pipeline_from_stream(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* riid, void** out);
HRESULT create_console_pipeline(const char* how, bool compute, const void* desc, const GUID* riid, void** out);
// device.cpp: a command signature's byte stride, its first argument's type and its argument
// count; false when `object` is not one of ours.
bool command_signature_shape(const void* object, uint32_t* stride, uint32_t* first_type, uint32_t* count);
// Slot 55: a pipeline derived from `base` (one of ours) with the state in `desc` replaced: a type
// (2: a D3D12_BLEND_DESC follows it) and the state.
HRESULT create_derived_pipeline(const void* base, UINT count, const void* desc, const GUID* riid, void** out);
// "how it was made, then each shader's stage and hash" (logs).
std::string describe_pipeline(const void* pipeline);
// Why a graphics or mesh pipeline has no host pipeline now (for the log of skipped draws): a
// program not compiled yet (named), a stage we do not make, being made, refused, ...
std::string pipeline_wait_reason(const void* pipeline);
// Its depth-stencil state as the host draws with it (for the log); empty for none of ours.
std::string describe_depth_state(const void* pipeline);
// A compute pipeline's program marker ("" for others).
std::string compute_marker_of(const void* pipeline);
// Whether a pipeline is a mesh pipeline (a mesh program and a pixel shader: DispatchMesh draws it).
bool pipeline_is_mesh(const void* pipeline);
// A compute pipeline's group size as the console program declares it (its registers), else its
// DXIL's once made; false when neither is known.
bool compute_group_size(const void* pipeline, uint32_t out[3]);

// xg.cpp: xg_xs.dll, the console's texture layout library.
HRESULT WINAPI xg_suggest_swizzle_mode(const D3D12_RESOURCE_DESC* desc, UINT flags, UINT* layout);
HRESULT WINAPI xg_create_texture_computer(const D3D12_RESOURCE_DESC* desc, void** out);

// present.cpp: the command queue's slot 32, PresentX(plane count, planes, parameters).
HRESULT WINAPI queue_present_x(Object* self, UINT plane_count, const void* planes, const void* parameters);

// frame.cpp: device slots 78-80, the frame interval and frame events.
void add_frame_methods(std::vector<Method>& out);

// descriptor_heap.cpp: the console's description (D3D12's, then memory address and size).
HRESULT create_descriptor_heap(const void* desc, const GUID* riid, void** out);
// A descriptor heap of ours: its type (0 CBV/SRV/UAV, 1 sampler, ...) and the GPU address of its
// first descriptor (title memory); false for anything else.
bool descriptor_heap_address(const void* heap, uint32_t* type, uint64_t* address);

// device.cpp: an occlusion query heap's answers (heap types 0 OCCLUSION and 9, the Xbox's
// OCCLUSION_NO_SYNC: d3d12_xs.h): each query's count of samples that passed depth and stencil,
// kept by list.cpp's query steps on the value writer's thread, in the GPU's order. Null for
// other heaps and other objects.
struct QueryAnswers {
  std::vector<uint64_t> counts;
};
std::shared_ptr<QueryAnswers> query_answers(const void* heap);

// list.cpp
HRESULT create_allocator(uint32_t type, const GUID* riid, void** out);
HRESULT create_command_list(const uint32_t* desc, Object* allocator, Object* pipeline, const GUID* riid, void** out);

}  // namespace am::rt::d3d12x

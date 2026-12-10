#pragma once
// The title's ray-tracing structures as the host's own DXR structures (docs/notes/ray-tracing.md).
// The title builds them through XboxBvhBuilder.dll, whose imports hle/bvh_builder.cpp serves with
// these; its trace programs (lifted: RayQuery) read them through views of a structure, which
// native heaps make from the address the title named (native_views.cpp).

#include <d3d12.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace am::rt::d3d12x {

// GetRaytracingAccelerationStructurePrebuildInfo: the sizes (result, scratch, update scratch)
// the title is told for the 24-byte D3D12 inputs at `inputs` (title memory): the host's; 0 for
// inputs the host does not build (the title's word for no structure).
void rt_prebuild(const void* inputs, uint64_t sizes[3]);

// BuildRaytracingAccelerationStructureBatched2X(list, count, descs): `count` 80-byte batched
// descriptions (D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2) built as host
// structures on the title's list `list`, at this point of it.
void rt_build(void* list, uint32_t count, const uint8_t* descs);

// RehydrateRaytracingAccelerationStructureBatched2X(list, count, descs, sources): `count` 48-byte
// D3D12 build descriptions of offline-built structures, each a full host build of its inputs.
void rt_rehydrate(void* list, uint32_t count, const uint8_t* descs);

// CopyRaytracingAccelerationStructure(list, dest, source, mode): the host structure at `source`
// cloned or compacted to `dest` (title addresses).
void rt_copy(void* list, uint64_t dest, uint64_t source, uint32_t mode);

// Native heaps: host slot `at` (slot `slot` of host heap `heap`) shows the structure the title
// named at `title` (views.cpp's record of a structure view): a view of the host top level built
// there, else of an empty one of ours. False without host ray tracing (the slot is made null).
// The slot is remembered: once the first build at a new place there has run on the GPU,
// rt_take_remade gives it back to be made again.
bool rt_structure_view(const void* heap, uint32_t slot, uint64_t title, D3D12_CPU_DESCRIPTOR_HANDLE at);
// The slots (heap, slot) to make again now (native heaps, before each scan, under their lock).
// The caller checks that each still holds a view of a structure.
std::vector<std::pair<const void*, uint32_t>> rt_take_remade();

// The title unmapped GPU memory [address, address + bytes): host structures named in it end at
// the next call above. Any thread, under any lock (it takes only its own).
void rt_title_memory_gone(uint64_t address, uint64_t bytes);

// For the frame summary: calls, builds, refusals, structures alive and their bytes, views
// shown. Empty until the title has called the builder.
std::string rt_counts();

}  // namespace am::rt::d3d12x

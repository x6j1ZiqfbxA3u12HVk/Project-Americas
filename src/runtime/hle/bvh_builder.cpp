// XboxBvhBuilder.dll: the console's builder of ray-tracing structures, a class the title makes
// once and calls for every structure (prebuild sizes, batched builds, rehydrates of the bottom
// levels its packages hold built offline, copies). Its seven imports are served here, so the DLL
// and its GPU programs never run: each structure is built by the host's DXR instead
// (d3d12x/ray_tracing.cpp; docs/notes/ray-tracing.md).
//
// The members take the object first (rcx). The object is the title's memory and keeps nothing of
// ours: every structure is named by its title address.

#include "runtime/hle/bvh_builder.h"

#include <cstdint>
#include <cstring>

#include "runtime/d3d12x/ray_tracing.h"

namespace am::rt::hle {
namespace {

// XboxBvhBuilder::XboxBvhBuilder(ID3D12Device11*, bool): returns the object, as constructors do.
void* builder_make(void* self, void* /*device*/, bool /*flag*/) { return self; }

// XboxBvhBuilder::~XboxBvhBuilder().
void builder_end(void* /*self*/) {}

// XboxBvhBuilder::Set64BitMortonCodes(bool): how the console's builder sorts its leaves; the
// host's builder chooses its own.
void builder_morton(void* /*self*/, bool /*on*/) {}

// XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo(inputs, XDXR stream, info).
void builder_prebuild(void* /*self*/, const void* inputs, const void* /*stream*/, void* info) {
  uint64_t sizes[3];
  d3d12x::rt_prebuild(inputs, sizes);
  if (info) std::memcpy(info, sizes, sizeof sizes);
}

// XboxBvhBuilder::BuildRaytracingAccelerationStructureBatched2X(list, count, descs).
void builder_build(void* /*self*/, void* list, uint32_t count, const uint8_t* descs) {
  if (count && descs) d3d12x::rt_build(list, count, descs);
}

// XboxBvhBuilder::RehydrateRaytracingAccelerationStructureBatched2X(list, count, descs, sources):
// `sources` are the offline structures' CPU addresses, which the host does not read (it builds
// from the inputs each description names). S_OK.
int32_t builder_rehydrate(void* /*self*/, void* list, uint32_t count, const uint8_t* descs, const uint64_t* /*sources*/) {
  if (count && descs) d3d12x::rt_rehydrate(list, count, descs);
  return 0;
}

// XboxBvhBuilder::CopyRaytracingAccelerationStructure(list, dest, source, mode).
void builder_copy(void* /*self*/, void* list, uint64_t dest, uint64_t source, uint32_t mode) {
  d3d12x::rt_copy(list, dest, source, mode);
}

}  // namespace

void add_bvh_builder(std::vector<Function>& out) {
  constexpr const char* kModule = "XboxBvhBuilder.dll";
  out.push_back(Function{kModule, "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z", reinterpret_cast<void*>(&builder_make)});
  out.push_back(Function{kModule, "??1XboxBvhBuilder@@QEAA@XZ", reinterpret_cast<void*>(&builder_end)});
  out.push_back(Function{kModule, "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z", reinterpret_cast<void*>(&builder_morton)});
  out.push_back(Function{kModule,
                         "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_"
                         "STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
                         reinterpret_cast<void*>(&builder_prebuild)});
  out.push_back(Function{kModule,
                         "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_"
                         "BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z",
                         reinterpret_cast<void*>(&builder_build)});
  out.push_back(Function{kModule,
                         "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_"
                         "BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z",
                         reinterpret_cast<void*>(&builder_rehydrate)});
  out.push_back(Function{kModule,
                         "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_"
                         "ACCELERATION_STRUCTURE_COPY_MODE@@@Z",
                         reinterpret_cast<void*>(&builder_copy)});
}

}  // namespace am::rt::hle

#pragma once

// Root signatures: d3d12_xs!D3D12SerializeVersionedRootSignature, and the description the device
// reads back from a serialized blob in CreateRootSignature.
//
// Blobs use D3D12's serialized layout (the payload of a shader container's RTS0 part), so a root
// signature serialized here and one embedded in a shader read the same way:
//
//   header      version (1 = 1.0, 2 = 1.1, 3 = 1.2), parameter count, parameters' offset,
//               static sampler count, samplers' offset, flags
//   parameters  type, shader visibility, payload offset (12 bytes each)
//   payloads    tables: range count, ranges' offset; ranges of 20 bytes (1.0) or 24 (1.1, with
//               flags before the table offset); constants: register, space, count; descriptors:
//               register, space (and flags from 1.1)
//   samplers    D3D12's static sampler fields, 52 bytes (56 from 1.2, with flags)
//
// Offsets count from the blob's start. The console's own flag bits pass through unchanged.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace am::rt::d3d12x {

struct RootRange {
  uint32_t type = 0;  // D3D12_DESCRIPTOR_RANGE_TYPE
  uint32_t count = 0;
  uint32_t base_register = 0;
  uint32_t space = 0;
  uint32_t flags = 0;  // from 1.1
  uint32_t table_offset = 0;
  // An SRV the lifted program reads as a ray-tracing structure (its PSV0 resource of kind 16,
  // RTAccelerationStructure; mark_ranges): not serialized (D3D12's ranges do not say it); its
  // slots are made as views of structures (native_views.cpp), never as the buffer the title's
  // descriptor names.
  bool structure = false;
  // The registers of the range (from base_register, sorted) the lifted programs read as typed
  // buffers (PSV0 typed SRVs and UAVs of kind TypedBuffer: Buffer, RWBuffer; mark_ranges): their
  // slots are made as typed views in the format the title's descriptor names (a V#'s own, which
  // the console's typed loads and stores convert by), not as the raw or structured view its other
  // fields describe (through which a typed load reads nothing). Not serialized; marks, not a split
  // range, so a VS and PS pair whose ranges are the same merge whatever each reads typed.
  std::vector<uint32_t> typed;
};

// The type a range's slot j is made as (native_views.cpp): its D3D12 range type, kRangeStructure
// for a structure's, kRangeTypedSrv or kRangeTypedUav for a typed buffer's, kRangeRawCbv for a
// table CBV the lifted program reads as a raw buffer.
constexpr uint32_t kRangeStructure = 4;
constexpr uint32_t kRangeTypedSrv = 5;
constexpr uint32_t kRangeTypedUav = 6;
constexpr uint32_t kRangeRawCbv = 7;
// The lifted programs' SRV ranges in spaces from here (to the lift's spare spaces at 1000) are
// table CBVs read as raw buffers (shader/lift.h kLiftRawCbvSpace): their slots hold the title's
// CBV descriptors, made as raw SRVs of the same bytes, placed by byte offset on 16 bytes where a
// CBV needs 256.
constexpr uint32_t kRawCbvSpace = 500, kRawCbvSpaceEnd = 1000;
inline uint32_t range_make_type(const RootRange& r, uint32_t j) {
  if (r.structure) return kRangeStructure;
  if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && r.space >= kRawCbvSpace && r.space < kRawCbvSpaceEnd) return kRangeRawCbv;
  if (!r.typed.empty() && std::binary_search(r.typed.begin(), r.typed.end(), j)) {
    return r.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? kRangeTypedUav : kRangeTypedSrv;
  }
  return r.type;
}
// The D3D12 range type of a make type's views (a structure's and a typed SRV's: SRV).
inline uint32_t range_view_type(uint32_t make) {
  return make == kRangeStructure || make == kRangeTypedSrv || make == kRangeRawCbv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
         : make == kRangeTypedUav                          ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                                                           : make;
}

struct RootParameter {
  uint32_t type = 0;  // D3D12_ROOT_PARAMETER_TYPE
  uint32_t visibility = 0;
  uint32_t shader_register = 0;  // constants and descriptors
  uint32_t space = 0;
  uint32_t constants = 0;  // 32-bit values, for root constants
  uint32_t flags = 0;      // descriptors, from 1.1
  std::vector<RootRange> ranges;  // descriptor tables
  // A root SRV of ours for a lifted program's hit-triangle positions (mark_ranges; after the
  // title's slots, never set by the title): kPositionsArena, or kPositionsTable, the instance table
  // of the structure at register structure_register, space structure_space. Not serialized.
  uint32_t positions = 0;
  uint32_t structure_register = 0, structure_space = 0;
};

constexpr uint32_t kPositionsArena = 1;
constexpr uint32_t kPositionsTable = 2;
// The space a lifted program reads hit-triangle positions in (docs/notes/ray-tracing.md): t0 the
// arena, t1, t2.. the instance tables of its structures in register order.
constexpr uint32_t kPositionsSpace = 2;

struct RootSignatureDesc {
  uint32_t version = 0;  // 1, 2 or 3
  uint32_t flags = 0;
  std::vector<RootParameter> parameters;
  std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers;  // Flags is 0 before 1.2
  // A lifted program's root SRVs for hit-triangle positions (mark_ranges): merged after every
  // slot (merge_lifted). Not serialized.
  std::vector<RootParameter> positions;
  // Whether its programs may take an unordered access view from the resource heap: what they write
  // is then not told by the tables alone (copy-back, native_views.cpp note_uav_writes). A lifted
  // program's from its <marker>.writes (load_lifted_writes); true where not known (a title's, a
  // program installed before the record). Not serialized.
  bool heap_uavs = true;
};
// A lifted program's <marker>.writes beside its .rs (am-shaders lift --install): desc.heap_uavs.
void load_lifted_writes(const std::filesystem::path& lifted_dir, const std::string& marker, RootSignatureDesc& desc);

// From a D3D12_VERSIONED_ROOT_SIGNATURE_DESC (any of 1.0, 1.1, 1.2).
bool read_root_signature_desc(const void* versioned, RootSignatureDesc& out, std::string& error);
std::vector<uint8_t> serialize_root_signature(const RootSignatureDesc& desc);
// A serialized blob, or a shader container holding one in its RTS0 part.
bool parse_root_signature(const void* data, size_t size, RootSignatureDesc& out);
// A lifted program's root signature (`desc`, its .rs) marked by its DXIL's PSV0: each table
// register it reads as a ray-tracing structure gets a range of its own with `structure` set; each
// it reads as a typed buffer is marked in its range's `typed`; each raw SRV in kPositionsSpace no
// slot of `desc` holds is a root SRV of ours (desc.positions). False (logged once) when the DXIL
// has no PSV0 to read; `desc` is then unmarked.
bool mark_ranges(RootSignatureDesc& desc, const std::vector<uint8_t>& dxil, const std::string& marker);

// d3d12_xs!D3D12SerializeVersionedRootSignature(description, blob, error blob).
HRESULT WINAPI serialize_versioned_root_signature(const void* desc, void** blob, void** error_blob);

// The description of a root signature object of ours; nullptr for anything else.
const RootSignatureDesc* root_signature_desc(const void* object);

// The console's user data layout: each stage's root parameters (those visible to it, in order)
// fill its user data SGPRs from `first` on: a descriptor table 1 (the low half of its GPU
// address), a root CBV / SRV / UAV 2 (its address), root constants one each. Learned from the
// game's shaders: vertex and pixel programs read their descriptor tables and root views from s8
// (and s9), and a pixel shader's primitive mask follows its last one. Mesh programs (a merged
// stage: eight system SGPRs, then the console's own eight user SGPRs) read theirs from s16: their
// metadata names user dword N, and the code reads s(N + 8) (the world's mesh programs read their
// table from s17 for dword 9). `visibility` is a D3D12_SHADER_VISIBILITY. `args` holds each
// parameter's address, `constants` each parameter's 32-bit values.
constexpr uint32_t kUserDataFirst = 8, kMeshUserDataFirst = 16;
//
// A root signature that lets shaders index the descriptor heaps directly (CBV_SRV_UAV_HEAP_DIRECTLY_
// INDEXED 0x400, SAMPLER_HEAP_DIRECTLY_INDEXED 0x800) gives each stage the heaps' 32-bit addresses
// in the user SGPRs after its parameters, the resource heap's first (the programs' own register
// tables name them, root types 5 and 6: the world's G-buffer mesh programs load their meshlets'
// descriptors from s23 = the resource heap; left 0, they read address 0 and drew nothing).
// `heaps`: the list's bound heaps' addresses (resource, sampler), nullptr for none.
void user_data_sgprs(const RootSignatureDesc& desc, uint32_t visibility, const uint64_t* args,
                     const std::vector<uint32_t>* constants, uint32_t* sgprs, uint32_t count, uint32_t first = kUserDataFirst,
                     const uint64_t* heaps = nullptr);

// The title's root signature made on the host (lifted programs bind with it: native_views.h), made
// once per device; nullptr when the host takes none. `blob`: what it was made from (pipeline
// cache keys).
ID3D12RootSignature* host_root_signature(const void* object, std::vector<uint8_t>* blob = nullptr);

// A lifted pipeline's host root signature (docs/notes/lifted-runtime.md): its programs' own root
// signatures (<marker>.rs, the registers their code binds at the title's slots) merged slot by
// slot over the title's, so the title's arguments bind slot for slot while each range, root view
// and static sampler names the register the lifted code reads. The console matches root
// parameters by slot only: the title's own registers, spaces and range types need not be the
// code's. Made once per device and description; kept for the process.
struct LiftedRoot {
  ID3D12RootSignature* root = nullptr;  // nullptr: the host refused it
  RootSignatureDesc desc;               // as made (bind_lifted makes tables and sets arguments by it)
  std::vector<uint8_t> blob;            // as D3D12 serialized it (pipeline cache keys)
  uint32_t generation = 0;
};
// `programs`: each program's root signature (as its .rs holds it). nullptr when they cannot be
// merged (said once a reason) or the host refuses the result.
const LiftedRoot* lifted_root_signature(const void* title_object, const std::vector<RootSignatureDesc>& programs);
// The same over a title description (a prebuild: the title's root signatures runs recorded).
const LiftedRoot* lifted_root_signature_of(const RootSignatureDesc* title, const std::vector<RootSignatureDesc>& programs);

// The bytes the title made a root signature object of ours from (CreateRootSignature); empty
// for no such object. A prebuild makes the same object again from them (lifted pipeline recipes).
std::vector<uint8_t> title_root_bytes(const void* object);

// Device slot 16, CreateRootSignature(node mask, blob, size, riid, out).
HRESULT create_root_signature(uint32_t node_mask, const void* data, size_t size, const GUID* riid, void** out);

}  // namespace am::rt::d3d12x

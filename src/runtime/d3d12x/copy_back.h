#pragma once

// Textures the GPU writes and the title's CPU reads (docs/notes/gpu-written-textures.md): the
// GPU-written console textures in the console's linear layout. Behind each title submission that
// may have written one, the GPU copies its host texture into the texture's own title memory, rows
// at the console's pitch, so the CPU finds what the GPU wrote at the texture's address, as on the
// console. The title's fences land once the whole submission, copies included, has run.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "runtime/d3d12x/host_allocators.h"

namespace am::rt::d3d12x {

// A host texture made now for a GPU-written console resource (host_resources.cpp host_texture):
// `console` its console description (layout included), `address` its title memory. Kept when that
// layout is linear; copied once the title's CPU reads it (copy_back_cpu_reads).
void copy_back_note(const void* console_resource, ID3D12Resource* texture, const D3D12_RESOURCE_DESC& console, uint64_t address);
// The title took the CPU address of a console resource's memory (its tex_cpu_address_of_q, which
// every CPU view of a texture's memory comes from: title_hooks.cpp), or read-Mapped it: the CPU
// reads it. Remembered until the resource goes (copy_back_forget_resource).
void copy_back_cpu_reads(const void* console_resource);
void copy_back_forget_resource(const void* console_resource);
// The host texture goes (forget_host_texture), or all of them (a reattach).
void copy_back_forget(ID3D12Resource* texture);
void copy_back_forget_all();
// Whether any texture is kept: list.cpp notes written textures only then.
bool copy_back_any();

// What a host list's work may have written: the host textures it moved into a write state
// (host_use) and those its binds' UAV slots hold (native_make_tables). `unknown`: a bind whose
// UAV slots could not all be told (a slot not made yet, an unbounded UAV range, a directly indexed
// resource heap): its submission copies every kept texture shaders may write.
struct CopyBackWrites {
  std::vector<ID3D12Resource*> textures;
  bool unknown = false;
  void clear() {
    textures.clear();
    unknown = false;
  }
  void add(ID3D12Resource* t) {
    if (std::find(textures.begin(), textures.end(), t) == textures.end()) textures.push_back(t);
  }
};
// A texture's UAV view (the bindings' view number, as heap slots name their source) is made, or
// its number given back: which texture a UAV slot holds, for a bind's writes.
void copy_back_uav_view(uint32_t view, ID3D12Resource* texture);
void copy_back_view_released(uint32_t view);
// The texture of a UAV view; nullptr for none (a buffer's or a released view).
ID3D12Resource* copy_back_view_texture(uint32_t view);
// A bind's UAV slots told (each held texture noted) or not (CopyBackWrites::unknown): counted.
// Why: kBindTold, or the first thing that kept it from being told.
enum CopyBackBind { kBindTold, kBindHeapIndexed, kBindUnbounded, kBindNotMade, kBindDeferred, kBindKinds };
void copy_back_count_bind(CopyBackBind why);

// The copies behind one submission, in a host list of their own.
struct CopyBackWork {
  AllocatorLease lease;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
  uint32_t generation = 0;
};
// Records into `work` the copies of the kept textures the CPU reads among `written` (the
// submission's lists' writes), and of every such texture shaders may write when one of them is
// `unknown`. False when there is nothing to copy (or no list could be had).
bool copy_back_record(const std::vector<const CopyBackWrites*>& written, CopyBackWork& work);
// The submission with `work`'s list went to the GPU at fence `done` (0: it did not go).
void copy_back_submitted(CopyBackWork& work, uint64_t done);

// A read Unmap (the title's tex_unlock in read mode) of a GPU-written texture: counted by whether
// its layout is linear (copied back) or not (the CPU reads a layout no copy fills: said once each).
void copy_back_read_map(const void* console_resource, const D3D12_RESOURCE_DESC& console, uint64_t address);

// The frame summary's line.
std::string copy_back_report();

}  // namespace am::rt::d3d12x

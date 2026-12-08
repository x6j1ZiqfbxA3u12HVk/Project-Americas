#pragma once

// Native bindings (docs/notes/lifted-runtime.md): lifted programs read the title's views through
// host descriptor heaps kept behind the title's shader-visible heaps, slot for slot, so a table's
// GPU handle and a heap index mean the same on both sides.
//
// What a title descriptor holds (views.cpp writes them):
//   textures  the T# (the binding table's key, one per view); its host view comes from the
//             bindings' image of that T# (texture_make.cpp), copied from the view's CPU twin
//   buffers   the V# (words 0-3), then kNativeTag, the entry's index in the buffer views and its
//             generation (words 4-6): the view as the title asked for it (kind, format, stride)
//   samplers  views.cpp's record; in lifted mode its 8-byte field is the entry's index and
//             generation in the samplers (the host description)
// A slot of a host heap is made from the title's slot when a draw or dispatch that reads it
// through a table is recorded, and again whenever the title's slot holds something else then.

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>

#include "runtime/d3d12x/root_signature.h"

namespace am::rt::d3d12x {

// Lifted mode (AMERICAS_PROGRAMS=lifted): the game runs lifted programs only, bound natively.
bool lifted_mode();
// The host heaps are kept: in lifted mode, or with AMERICAS_NATIVE_HEAPS=1 next to the
// translated programs (made and counted, not read: what native binding would find).
bool native_heaps_on();

constexpr uint32_t kNativeTag = 0x564E4D41;  // "AMNV", word 4 of a buffer view's descriptor

// A buffer view or constant buffer view the title made (views.cpp, device.cpp): its entry's index
// and generation go to words[4..6]. `kind`: D3D12_DESCRIPTOR_RANGE_TYPE (0 SRV, 1 UAV, 2 CBV).
// `bytes`: the view's size from `address`; `format`: a typed view's DXGI format (0 otherwise);
// `stride`: a structured view's; `raw`: a byte-address view.
void native_note_buffer(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t bytes, uint32_t format, uint32_t stride, bool raw);
// A sampler the title made: the 8 bytes its record keeps in lifted mode (the entry's index and
// generation), 0 otherwise.
uint64_t native_note_sampler(const D3D12_SAMPLER_DESC& desc);
// D3D12's description of a console sampler description (D3D12XBOX_SAMPLER_DESC, 27 dwords).
D3D12_SAMPLER_DESC sampler_desc_from_x(const uint32_t* x);

// The title's shader-visible descriptor heaps (descriptor_heap.cpp): a host heap behind each.
void native_heap_made(uint64_t address, uint32_t count, uint32_t type);
void native_heap_gone(uint64_t address);

// A view slot of the translated heap is given back (gpu_memory.cpp, before it is): host slots
// made from its view are made null.
void native_view_slot_released(uint32_t index);

// A draw or dispatch is recorded with `rs` and these root arguments (`args[k]`: a table's GPU
// handle, the title heap address of its first descriptor): each table's slots are made where the
// title's slots changed since.
void native_make_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count);

// Lifted mode's stages: every stage, or those AMERICAS_LIFTED_STAGES lists ("cs,ps": a frame-lab
// switch that keeps the other stages translated, to compare pictures; never for game runs).
// `stage`: "cs", "vs", "ps", "ms", "gs".
bool lifted_stage(const char* stage);
// Graphics pipelines are made of lifted programs (any graphics stage lifted: a pipeline's stages
// share one root signature, so they are all lifted or none).
bool lifted_graphics();

// The host heaps behind the title's bound heaps (their addresses: CBV/SRV/UAV, sampler; 0 none):
// how many go to SetDescriptorHeaps, in `out`.
uint32_t native_heaps_for(const uint64_t heap_address[2], ID3D12DescriptorHeap* out[2]);
// A title descriptor handle (an address in one of its shader-visible heaps) as the host heap's GPU
// handle of the same slot; {} when it is in none.
D3D12_GPU_DESCRIPTOR_HANDLE native_gpu_handle(uint64_t title_handle);

// For the frame summary: slots made by kind, unchanged, refused by cause.
std::string native_counts();

}  // namespace am::rt::d3d12x

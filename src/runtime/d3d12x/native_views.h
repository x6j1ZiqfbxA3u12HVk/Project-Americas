#pragma once

// Native bindings (docs/notes/lifted-runtime.md): lifted programs read the title's views through
// host descriptor heaps kept behind the title's shader-visible heaps, slot for slot, so a table's
// GPU handle and a heap index mean the same on both sides.
//
// What a title descriptor holds (views.cpp writes them):
//   textures  the T# (the binding table's key, one per view); its host view comes from the
//             bindings' image of that T# (texture_make.cpp), copied from the view's CPU twin
//   buffers   the V# (words 0-3), then kNativeTag, the entry's index in the buffer views and its
//             generation (words 4-6): the view as the title asked for it (kind, format, stride);
//             a CBV only its V#, the other words zero (its address and size are all of it)
//   samplers  views.cpp's record; in lifted mode its 8-byte field is the entry's index and
//             generation in the samplers (the host description)
// A slot of a host heap is made from the title's slot when a draw or dispatch that reads it
// through a table is recorded, and again whenever the title's slot holds something else then.

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <memory>
#include <vector>

#include "runtime/d3d12x/root_signature.h"

namespace am::rt::d3d12x {

// Lifted mode (AMERICAS_PROGRAMS=lifted): the game runs lifted programs only, bound natively.
bool lifted_mode();
// The host heaps are kept: in lifted mode, or with AMERICAS_NATIVE_HEAPS=1 next to the
// translated programs (made and counted, not read: what native binding would find).
bool native_heaps_on();

constexpr uint32_t kNativeTag = 0x564E4D41;  // "AMNV", word 4 of a buffer view's descriptor

// A buffer view the title made (views.cpp, device.cpp): its entry's index and generation go to
// words[4..6]. `kind`: D3D12_DESCRIPTOR_RANGE_TYPE (0 SRV, 1 UAV, 2 CBV).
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
// made from its view are made null, by a later pass than the number returned.
uint64_t native_view_slot_released(uint32_t index);
// How many slots of the title's descriptor heaps name the texture view `index` (their host
// slots hold a copy of it): the game's own record of the textures it binds. 0: the game names
// it in no heap now (it overwrote those slots). Without the native lock (bindings.cpp's drops).
uint32_t native_view_refs(uint32_t index);
// Before each submission's work (the upkeep list, after the page table's): the aligned copies of
// buffer views D3D12 cannot place where the title's are (offset off their element, or a CBV off
// 256 bytes), refreshed where the lists since bound them and the title's bytes changed.
void native_record_shadows(ID3D12GraphicsCommandList* list);
// The last pass that made released views' host slots null: past the number a release returned,
// its copies are null in the heaps the GPU reads (bindings.cpp: a dropped texture is let go only
// after that, and after work submitted until then).
uint64_t native_release_epoch();
// The number of the last pass that has taken released views (or 0): every view released before
// this call is taken by a later pass (bindings.cpp asks once for all the views of the drops it
// has not seen yet, after releasing them).
uint64_t native_release_mark();
// Where a page fault's GPU address lies against the host heaps (in one, past one's end, just
// before one), for the loss report; empty when nowhere near them.
std::string native_fault_owner(uint64_t va);

// A draw or dispatch is recorded with `rs` and these root arguments (`args[k]`: a table's GPU
// handle, the title heap address of its first descriptor): each table's slots are made where the
// title's slots changed since. With `list` (lifted draws and dispatches), the shadows those slots
// are made on that `list` has not copied since it began or since its last barrier or memory copy
// (native_shadows_stale) are copied from the title's bytes in it now, before the draw or dispatch
// (the bytes as the GPU has them when it gets there; native_record_shadows copies only before each
// submission).
// `keep` (the list's allocator's) takes a hold on each shadow the list uses, so its place is not
// given to another shadow, nor its buffer let go, before the GPU is past the list.
void native_make_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count, ID3D12GraphicsCommandList* list = nullptr,
                        std::vector<std::shared_ptr<void>>* keep = nullptr);
// A host list begins recording: none of the shadows is refreshed in it yet.
void native_list_begun(const ID3D12GraphicsCommandList* list);
// From here on in `list`, the title's memory may hold what the GPU wrote: at a title barrier or
// pipeline sync (the console's reads after one see every earlier write: a dispatch's or a draw's
// UAV stores, by any view, bound or indexed in the heap) and after the list's own memory copy or
// fill. The shadows it reads after this are copied again first.
void native_shadows_stale(const ID3D12GraphicsCommandList* list);

// Before each submission (lifted mode): every slot of the host heaps whose title slot holds
// something else than it was made from is made again. The title's root signatures index the
// heaps directly (SM 6.6), and its programs pick slots by indices they read from memory (e7afa6cb:
// 16 textures), which no table names. The title's memory at submission is what the console's GPU
// would read.
void native_make_written();

// The ray-tracing structure the title's descriptor `offset` of the table at `table` (a table's
// handle: title heap memory) names, as a structure slot made from it shows it (rt_structure_view's
// address); 0: none.
uint64_t native_structure_at(uint64_t table, uint32_t offset);
// Diagnosis (AMERICAS_DESCRIBE_DRAWS, list.cpp): what a draw's or dispatch's tables hold, slot by
// slot, into <logs>\describe\<tag>\tables.txt, with the title bytes of each buffer they view, the
// host memory each is read from, and (`heaps`) every title heap's bytes and how each host slot was
// made, for reading offline. `views` gets the buffers viewed (root views: their first 64 KiB), for
// a GPU-side copy of what the draw reads (list.cpp).
struct DescribedView {
  std::string name;  // the file name its bytes go under, as "p0-t50-space0"
  uint64_t address = 0, bytes = 0;
  bool root = false;  // a root view (its size is not known)
  std::string host;   // the host memory it is read from ("; host: ...")
  // A view made on a shadow (an aligned copy, native_views.cpp): where the program reads it, the
  // snapshot copies from there (the title's bytes are another view of the same name).
  ID3D12Resource* shadow = nullptr;
  uint64_t shadow_offset = 0;
};
void native_describe_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count, const std::string& tag,
                            std::vector<DescribedView>* views = nullptr, bool heaps = true);
// A GPU snapshot of `views` where the draw recorded next runs: the copies are recorded into
// `list` before it, into a readback buffer kept mapped; at a device loss the newest snapshots the
// GPU reached (a hung draw's among them) are written to <logs>\describe\<text>-gpu-<n>-at-loss.
void native_snapshot_views(ID3D12GraphicsCommandList* list, const std::string& text, int instance, const std::vector<DescribedView>& views,
                           const std::string& constants, std::vector<std::shared_ptr<void>>* keep = nullptr);
// The frame lab's "snapshots" (the GPU idle): every kept snapshot the GPU reached, written as at a
// loss (<text>-gpu-<n>-lab); how many.
size_t native_write_snapshots();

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

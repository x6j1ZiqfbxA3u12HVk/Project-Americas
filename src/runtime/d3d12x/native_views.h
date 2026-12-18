#pragma once

// Native bindings (docs/notes/lifted-runtime.md): lifted programs read the title's views through
// host descriptor heaps kept behind the title's shader-visible heaps, slot for slot, so a table's
// GPU handle and a heap index mean the same on both sides.
//
// What a title descriptor holds (views.cpp writes them):
//   textures  the T# (the binding table's key, one per view); its host view comes from the
//             bindings' image of that T# (texture_make.cpp), copied from the view's CPU twin
//   buffers   the V# (words 0-3), then kNativeTag and the view as the title asked for it (words
//             5-7: size, kind, raw, format, stride), so the descriptor is the whole view; a CBV
//             only its V#, the other words zero (its address and size are all of it)
//   samplers  views.cpp's record; its 8-byte field is the entry's index and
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

struct CopyBackWrites;  // copy_back.h

// The game runs lifted programs only, bound as a PC title binds (user, 2026-12-08): the host
// heaps behind the title's, the title's root signatures made on the host.

constexpr uint32_t kNativeTag = 0x564E4D41;  // "AMNV", word 4 of a buffer view's descriptor

// A buffer view the title made (views.cpp, device.cpp), its V# in words[0..3] already: the rest of
// it goes to words[4..7]. `kind`: D3D12_DESCRIPTOR_RANGE_TYPE (0 SRV, 1 UAV, 2 CBV).
// `bytes`: the view's size from `address`; `format`: a typed view's DXGI format (0 otherwise);
// `stride`: a structured view's; `raw`: a byte-address view.
void native_note_buffer(uint32_t words[8], uint32_t kind, uint64_t address, uint64_t bytes, uint32_t format, uint32_t stride, bool raw);
// A sampler the title made: the 8 bytes its record keeps (the entry's index and generation).
uint64_t native_note_sampler(const D3D12_SAMPLER_DESC& desc);
// D3D12's description of a console sampler description (D3D12XBOX_SAMPLER_DESC, 27 dwords).
D3D12_SAMPLER_DESC sampler_desc_from_x(const uint32_t* x);

// The title's descriptor heaps (descriptor_heap.cpp): a host heap behind each shader-visible one
// (and its CPU-only twin, where views are written), a CPU-only host heap behind each CPU-only view
// heap (descriptor-fills.md, "The PC build's way").
void native_heap_made(uint64_t address, uint32_t count, uint32_t type, bool visible);
void native_heap_gone(uint64_t address);

// The title's view call wrote slot `dest` (Create*View, the X forms, CreateSampler): made on the
// host now, as `type` (D3D12_DESCRIPTOR_RANGE_TYPE; kRangeStructure for a structure's), when it
// lies in a host heap. From the device's calls (views.cpp, device.cpp), after the title's words.
void native_view_written(uint64_t dest, uint32_t type);
// The same, at the end of a view call's scope (after its words are written).
struct ViewWritten {
  uint64_t dest;
  uint32_t type;
  ~ViewWritten() { native_view_written(dest, type); }
};
// The title's CopyDescriptors(Simple) wrote `count` slots at `dest` from `src` (`type`: the heap
// type): each copied from the source's twin where it still holds what it was made from, else made
// from its words.
void native_views_copied(uint64_t dest, uint64_t src, uint32_t count, uint32_t heap_type);

// The title filled a draw's or dispatch's table at `table` (title_hooks.cpp, after the title's own
// stores): each entry's table slot, the record it was copied from, and its run (0 SRV, 1 UAV,
// 2 CBV). Each slot copied from the record's twin where that holds what it was made from as the
// run's class, else made from its words.
struct FillEntry {
  uint64_t record;   // the 32 bytes the title copied (a title address)
  uint16_t slot;     // in the table
  uint8_t run;       // 0 SRV, 1 UAV, 2 CBV
  uint8_t image;     // 1: the record is the image's null record for an empty binding
};
void native_table_filled(uint64_t table, const FillEntry* entries, size_t count);

// A view slot of the translated heap is given back (gpu_memory.cpp, before it is): host slots
// made from its view are made null, by a later pass than the number returned.
uint64_t native_view_slot_released(uint32_t index);
// How many slots of the title's descriptor heaps name the texture view `index` (their host
// slots hold a copy of it): the game's own record of the textures it binds. 0: the game names
// it in no heap now (it overwrote those slots). Without the native lock (bindings.cpp's drops).
uint32_t native_view_refs(uint32_t index);
// The views a slot came to name since the last call, when none had (their count of naming slots
// went from 0 to 1): appended to `out`. For the upkeep (bindings.cpp end_upkeep).
void native_views_named_again(std::vector<uint32_t>& out);
// Before each submission's work (the upkeep list, after the page table's): the aligned copies of
// buffer views D3D12 cannot place where the title's are (offset off their element, or a CBV off
// 256 bytes), refreshed where the lists since bound them and the title's bytes changed.
// What a pass did (for the frame trace): shadows looked at, their bytes summed, those copied and
// their bytes, and the idle ones looked at after.
struct ShadowPass {
  uint32_t looked = 0, copied = 0, idle = 0;
  uint64_t summed_bytes = 0, copied_bytes = 0;
  uint64_t lock_wait_ticks = 0;  // waiting for the native lock and cache_lock (QueryPerformanceCounter's)
};
ShadowPass native_record_shadows(ID3D12GraphicsCommandList* list);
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
// `wrote` (while textures are copied back): the textures the tables' UAV slots hold are added,
// or it is marked unknown where they cannot all be told (copy_back.h CopyBackWrites).
void native_make_tables(const RootSignatureDesc& rs, const uint64_t* args, size_t count, ID3D12GraphicsCommandList* list = nullptr,
                        std::vector<std::shared_ptr<void>>* keep = nullptr, CopyBackWrites* wrote = nullptr);
// A host list begins recording: none of the shadows is refreshed in it yet.
void native_list_begun(const ID3D12GraphicsCommandList* list);
// From here on in `list`, the title's memory may hold what the GPU wrote: at a title barrier or
// pipeline sync (the console's reads after one see every earlier write: a dispatch's or a draw's
// UAV stores, by any view, bound or indexed in the heap) and after the list's own memory copy or
// fill. The shadows it reads after this are copied again first.
void native_shadows_stale(const ID3D12GraphicsCommandList* list);

// Before each submission: every slot of the host heaps whose title slot holds
// something else than it was made from is made again. The title's root signatures index the
// heaps directly (SM 6.6), and its programs pick slots by indices they read from memory (e7afa6cb:
// 16 textures), which no table names. The title's memory at submission is what the console's GPU
// would read. The marked heap's slots are made as the title writes them by the descriptor maker, a
// thread of ours (a pass every millisecond): the scan finds the last millisecond's.
void native_make_written();

// Whether a texture view (the bindings' number, as copy_back.h names it) sits in a live host heap
// slot made as a UAV: a shader may write its texture through that slot (directly indexed texture
// slots are made as SRVs unless a table made them UAVs: scan_type). Takes the native lock shared.
bool native_view_in_uav_slot(uint32_t view);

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

// The host heaps behind the title's bound heaps (their addresses: CBV/SRV/UAV, sampler; 0 none):
// how many go to SetDescriptorHeaps, in `out`.
uint32_t native_heaps_for(const uint64_t heap_address[2], ID3D12DescriptorHeap* out[2]);
// A title descriptor handle (an address in one of its shader-visible heaps) as the host heap's GPU
// handle of the same slot; {} when it is in none.
D3D12_GPU_DESCRIPTOR_HANDLE native_gpu_handle(uint64_t title_handle);

// For the frame summary: slots made by kind, unchanged, refused by cause.
std::string native_counts();

}  // namespace am::rt::d3d12x

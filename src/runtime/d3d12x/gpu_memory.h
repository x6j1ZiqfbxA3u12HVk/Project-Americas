#pragma once

// The title's memory as host GPU memory (plan 5.2, class C): translated shaders read and write
// console GPU addresses in place, zero copy.
//
// Each title allocation the GPU touches is opened as a host heap over its own pages
// (OpenExistingHeapFromAddress) with one buffer over all of it: a "window", whose raw view sits
// in the shader-visible heap. A page table maps every 64 KiB of the console's address space,
// [0, 2^40), to its window's view and its page in the window (window << 16 | page; none: the null
// view's entry, shader::kUnmappedEntry, on the GPU; 0 in the runtime's own copy).
// The translator's runtime binding reads it (shader/translate.cpp, kRuntimeBinding):
//
//   shader heap [0]      the page table (raw, 64 MiB)
//   shader heap [1 + n]  window n (raw, writable), from the bottom up
//   shader heap [65534]  the feedback buffer (shader/feedback.h)
//   shader heap [65535]  the null view (shader::kNullMemoryView)
//   shader heap [below]  texture views (bindings.cpp), from the top down
//
// Physical pages come from two pools (memory/title_memory.h). The committed pool (the game's
// small batches: descriptors, per-frame data) is one window too; the title memory reports every
// view of its pages and the page table follows. The pool committed on touch (the streaming
// heap) cannot be opened in place: its pages get VRAM copies instead (to come).
//
// Translated programs use one root signature: 20 root constants at b0 (the user data SGPRs) and
// the image binding table as root UAV u0 (bindings.h); views from the shader heap by index.

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace am::rt::d3d12x {

constexpr uint32_t kPageTableIndex = 0;
constexpr uint32_t kUserDataConstants = 20;

// Opens the window of the title allocation holding `address` (if it is not open yet); false
// when the address is not in one we can open.
bool open_gpu_window(uint64_t address);
// The shader-visible heap and the root signature of translated programs; nullptr without a
// host GPU.
ID3D12DescriptorHeap* translated_shader_heap();
ID3D12RootSignature* translated_root_signature();
// The translated programs' feedback buffer (shader/feedback.h, heap slot shader::kFeedbackView);
// nullptr without one. The bindings' upkeep writes its frame and reads its reports.
ID3D12Resource* feedback_buffer();
// Compute: user data at root parameter 0, the binding table at 1. Graphics: the vertex stage's
// user data at root parameter 0, the pixel stage's at 1 (both b0, 20 constants, each visible to
// its stage), the binding table at 2.
ID3D12RootSignature* translated_graphics_root_signature();
// Mesh pipelines: the mesh stage's user data at root parameters 0 (b0, the first 20 SGPRs) and 1
// (b1, the next 12), the pixel stage's at 2 (b0), the binding table at 3.
constexpr uint32_t kMeshUserDataConstants = 32;
ID3D12RootSignature* translated_mesh_root_signature();
// Split programs' (translate.h): the compute root signature, then the threads' records as a root
// UAV (u3) and four 32-bit constants (b1).
ID3D12RootSignature* translated_split_root_signature();
// The host GPU address of title memory [address, address + size): in a window of its own
// allocation, or in the committed page pool where its pages lie in a row there; 0 when neither
// (vertex and index buffers bind it in place).
D3D12_GPU_VIRTUAL_ADDRESS host_gpu_address(uint64_t address, uint64_t size);
// Title memory [address, address + size) as one host buffer and the offset in it: a window of its
// own allocation, or the committed page pool where its pages lie in a row there (as
// host_gpu_address); false when neither (native views, native_views.h).
bool host_buffer_at(uint64_t address, uint64_t size, ID3D12Resource** resource, uint64_t* offset);
// Before a submission reaches the queue: the tile mappings every page-table flush before it planned
// are on the queue (they are made on a thread of their own, flush_page_table).
void wait_tile_calls();
// A submission begins: what host_buffer_at's lookups remember of Windows' answers is forgotten.
void host_lookups_new_submission();
// As host_buffer_at, a buffer in which `address` lies a whole number of `element`-byte elements
// from its start (`offset` a multiple of `element`): one placed on the heap of the window that
// shows the memory, at a 64 KiB boundary below `address` (D3D12 starts a structured view at a whole
// element of its buffer; the console's V# at any byte). False when none can be (the address not
// on a multiple of the largest power of 2 in `element`, or memory with no heap to place on).
bool host_aligned_buffer_at(uint64_t address, uint64_t size, uint32_t element, ID3D12Resource** resource, uint64_t* offset);
uint64_t host_aligned_buffers();  // how many such buffers were placed (the frame summary)
// A root view's buffer (no size: D3D12 checks no bounds): as host_buffer_at, the host memory
// reaching as far past `address` as it can (a window kRootReach on, the whole run of lazy-pool
// pages mapped from it in a row, with tiles).
bool host_root_buffer_at(uint64_t address, ID3D12Resource** resource, uint64_t* offset);
D3D12_GPU_VIRTUAL_ADDRESS host_root_address(uint64_t address);
// For the device-lost report: what the host shows of a root view's memory at `address` (the run
// of pages mapped from it on; of them, shown through the mirror, the committed pool's, untiled).
std::string host_root_reach(uint64_t address);
// Why no host buffer reaches [address, address + size) (a view made null): for the log.
std::string host_unreachable_why(uint64_t address, uint64_t size);
// The same as a cause (census): what the page table maps at the range's first and last pages.
enum UnreachableCause {
  kUnreachableOutside,     // past the title's 40-bit addresses (words no buffer has)
  kUnreachableUnmapped,    // its first or last page mapped for the GPU by nothing
  kUnreachablePool,        // both in the committed pool: its pages out of the pool's order
  kUnreachableLazy,        // in the lazy pool (the mirror refused)
  kUnreachableOther,       // a title window's memory, or across kinds
  kUnreachableCauses
};
UnreachableCause host_unreachable_cause(uint64_t address, uint64_t size);
// (AMERICAS_CPU_TIMING) host_buffer_at's time: the wait for the memory's lock, and the lookups by
// where they found the memory; "" when nothing was timed.
std::string host_lookup_report();
// Where a page fault's GPU address lies against the windows, the mirror's segments, the translated
// heap and the page table (in one, or just past one); for the loss report.
std::string host_memory_fault_owner(uint64_t va);
// The frame lab's `peek-gpu`: the buffer and offset the page-table entry of `address`'s page names,
// which the upload programs read title memory through (the mirror maps only pages views read), and
// in `what` what backs that page: the physical page pool, or a lazy-pool page with its tile, dirty,
// home and GPU-written state. False without an entry (`what` says why).
bool host_page_entry_at(uint64_t address, ID3D12Resource** resource, uint64_t* offset, std::string* what);
// The lazy-pool pages (their indices, TitleMemory's slots) the page table shows under every whole
// 64 KiB page of `ranges` (title GPU addresses): the one-copy census (TitleMemory::staging_census).
// False, `out` untouched, when the page table's lock is busy (it is asked under the bindings' lock,
// so it never waits).
bool lazy_pages_under(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, std::vector<uint64_t>& out);
// The texture views' CPU-only twins, kept with native heaps on (native_views.h): those heaps copy
// views from them, as D3D12 copies descriptors only out of heaps shaders do not see. The twin of
// slot `index` ({} without one), and making a slot's twin next to its own view.
D3D12_CPU_DESCRIPTOR_HANDLE view_slot_twin(uint32_t index);
void twin_srv(uint32_t index, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view);
void twin_uav(uint32_t index, ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* view);
// The translated heap's slots (our own programs' views, allocate_helper_view_slot); the title's
// texture views are numbered from it up, in CPU-only heaps made as they fill (view_slot_twin is
// their only slot).
constexpr uint32_t kViewSlots = 65536;
// A number for a title texture view (and the CPU handle to make it in); 0 only when D3D12 makes
// no more heaps.
uint32_t allocate_view_slot(D3D12_CPU_DESCRIPTOR_HANDLE* handle);
// A slot of the translated heap, for the views our own programs read through
// ResourceDescriptorHeap with that heap set (texel copies, the plane pass).
// The numbers from allocate_view_slot lie past that heap's end: read there, they took
// descriptors from whatever memory followed it (runs 204, 207: page faults in texel copies).
// Given back with release_view_slot.
uint32_t allocate_helper_view_slot(D3D12_CPU_DESCRIPTOR_HANDLE* handle);
// Gives a slot back (once no submitted work reads it): the next allocation takes it. The slot
// holds a null view until then: a stale read of it reads zeros, not a freed texture's memory.
void release_view_slot(uint32_t index);
// A slot whose view nothing was given (no table, heap or copy named it): free again at once, no
// release pass of the native heaps (whose pass would make null the copies of the slot's next view).
void release_unused_view_slot(uint32_t index);
// The same for several slots in one hold of the memory's lock: every hold of it alone makes the
// host lookups wait (run 1216-1338: 1.69M single releases, the lookups waited 25.8 s in all).
void release_unused_view_slots(const uint32_t* views, size_t count);
// Up to `count` helper slots (allocate_helper_view_slot) in one hold of the lock; how many it took.
size_t allocate_helper_view_slots(size_t count, uint32_t* views, D3D12_CPU_DESCRIPTOR_HANDLE* handles);
// Records the page table's pending updates into `list` (before work that reads them): the
// runtime does it in each submission's upkeep (upkeep_for_submission), tests on their lists.
void flush_page_table(ID3D12GraphicsCommandList* list);
// `list` (one that flushed) was submitted; `fence_value` follows it: its uploads are freed once
// that completes.
void page_table_submitted(uint64_t fence_value, const void* list);
// The GPU's own page mapping (queue slot 31): the 64 KiB pages from `address` read GPU pool
// pages `pages` (-1: unmapped or not in the committed pool), whatever the CPU sees there. On
// the CPU side their bytes are at `source` (title memory, the pages' view; 0: nowhere), a page
// further each (`source_step` 64 KiB) or all on one page (0).
void map_gpu_pages(uint64_t address, const int64_t* pages, uint64_t count, uint64_t source, uint64_t source_step);
// Where the CPU reads the bytes the GPU sees at `address`: for pages the GPU's own mapping
// placed, the pages it put there; elsewhere `address` itself. nullptr where the GPU sees
// nothing. `*bytes`: how many bytes from there stay in a row.
const void* gpu_bytes_at(uint64_t address, uint64_t* bytes);
// Our GPU memory alive (lazy-pool copies and how much of them is mapped, windows, the page
// table), for the memory line.
std::string gpu_memory_counts();
// The title memory opened as windows (allocations or their parts; not the pool's mirror, not the
// lazy-pool copies), as sorted [first, end) ranges that do not overlap: for the memory census.
std::vector<std::pair<uint64_t, uint64_t>> opened_title_ranges();
// Where the title's CPU writes the bytes the GPU sees at [address, address + size), as
// [first, end) ranges: its views of the pages the GPU's own mapping placed, elsewhere the
// addresses themselves. False where the GPU sees pages no view of the title's shows.
bool gpu_write_ranges(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>& out);
// Whether the page table maps every 64 KiB page of [address, address + size): the GPU sees
// memory there (once the upkeep ahead of the list's submission has run).
bool gpu_sees(uint64_t address, uint64_t size);
// Lazy pool pages the CPU's side wrote (as TitleMemory::pool_page_code codes, or title addresses
// in views of them): their video memory copies, where the GPU has them, are brought up to date
// at the next page-table flush.
void lazy_pool_pages_written(const int64_t* codes, uint64_t count);
// Pages our GPU copies and fills wrote (list.cpp), whose lazy-pool copies now hold what the CPU's
// side does not (diagnosis: counted and logged when such a page is uploaded again from the CPU's
// side, g_lazy_gpu_overwritten).
void lazy_pool_gpu_wrote(uint64_t address, uint64_t size);
// The frame lab's `reupload`: every lazy-pool page's video memory copy brought up to date from CPU
// memory over the next page-table flushes. A value a GPU program left in a copy for the next frame
// is replaced until it writes it again. Returns the pages marked.
uint64_t lab_lazy_pool_all_written();
// Pool pages a storage request wrote (title memory's pages-written listener): their lazy-pool
// copies as above, and the textures at every GPU address that shows them uploaded again.
void storage_pages_written(const int64_t* codes, uint64_t count);
void lazy_pool_range_written(uint64_t address, uint64_t size);
// Diagnosis (the dark picture): an address a GPU program writes each frame for the next frame's
// GPU work (the light-scale factor of ComputeLuxCompressionInfo). A CPU write to its 64 KiB page
// re-uploads the whole lazy-pool page from CPU memory, which would replace the GPU's value with
// the CPU's stale one: logged when it happens (lazy_pool_range_written).
void watch_gpu_output(uint64_t address, const char* what);
// Whether the page table maps [address, address + size) for the GPU's own work, lazy-pool copies
// included (gpu_sees leaves them out: their CPU side may be newer).
bool gpu_maps(uint64_t address, uint64_t size);
// Our own GPU work that reads or writes [address, address + size) through the page table (memory
// copies and fills, texel copies, UAV clears, argument copies), recorded now: the lazy-pool pages
// there get tiles at the next page-table flush, ahead of it, their bytes with them, as pages host
// views read do. Without a tile a page reads zeros and drops writes. Returns how many had none.
uint64_t want_gpu_pages(uint64_t address, uint64_t size);
// A texture upload on the GPU path over lazy-pool memory (memory-plan step 3): true when every
// 64 KiB page of [address, address + size) is a lazy-pool page with a copy in video memory (or
// the committed pool); its copies' stale pages are then queued, and record_lazy_for_uploads
// copies them into the upkeep's list ahead of the upload. AMERICAS_LAZY_GPU_UPLOADS=0: off.
// `tiles_wanted` (when not null) gets how many lazy-pool pages without a tile were asked for one
// because the range also holds pages whose bytes are on the GPU alone (card-homed, or written by
// our GPU copies since their upload): no side holds all its bytes (the staged path reads a card
// page as zeros, a GPU-written one as the CPU's stale side), so the untiled pages get tiles at the
// next page-table flush, their bytes with them, and the texture takes this path at the next upkeep.
bool lazy_copies_for_upload(uint64_t address, uint64_t size, uint64_t* tiles_wanted = nullptr);
void record_lazy_for_uploads(ID3D12GraphicsCommandList* list);

}  // namespace am::rt::d3d12x

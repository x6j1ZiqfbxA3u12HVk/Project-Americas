#pragma once
#include <cstdint>
#include <vector>
#include <functional>
#include <memory>
#include <string>

// Images and samplers for translated shaders (shader/image_bindings.h). A console shader reads
// a texture's descriptor (T#, 8 words) and a sampler's (S#, 4 words) from memory or builds them
// in registers; the translated shader looks those words up in a table the runtime keeps, which
// gives it host descriptor heap indices, and queues the words it does not find.
//
// * Texture views made through our API (slot 70) write a real T# into the title's descriptor
//   and add it to the table, with a host texture whose data comes from the title's memory
//   (laid out as layout.h says), uploaded again at the title's events: a view of it made again,
//   its memory written through a path we see (storage, copies, XG, the GPU, the CPU's write
//   windows, video frames); dropped when the title releases or unmaps the memory
//   (docs/notes/larp-comparison.md, "Design: textures by the title's events").
// * Samplers arrive as misses (shaders build most S# from constants): decoded and added.
// * At each submission the table is rebuilt if it changed, the textures that changed are
//   uploaded, and the misses the GPU queued are read back for the next frame.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

namespace am::rt::d3d12x {

// A texture view's T# (written to `words`), its host texture and its table entry. With `host`
// (a texture the GPU renders into), the entry views that texture: nothing is uploaded.
void bind_texture_view(const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                       uint32_t words[8], ID3D12Resource* host = nullptr);
// The title's memory in [address, address + size) was written: textures over it are uploaded
// again at the next submission. `live`: by the GPU, in work recorded now (its copies, page
// mappings): uploaded at the submission after the one that runs it.
void notify_title_write(uint64_t address, uint64_t size, bool live = false);
// The title's CPU rewrote the texture whose memory holds `address` whole, outside any lock (a
// video frame's plane, title_hooks.h): uploaded again whole at the next submission.
void notify_texture_rewritten(uint64_t address);
// The same for pages a storage request wrote, at a GPU address that shows them (gpu_memory.cpp
// storage_pages_written): only the textures; the lazy-pool copies are told by the caller. May be
// called under title memory's or the GPU memory's locks: it takes only its own.
void notify_storage_write(uint64_t address, uint64_t size);

// The frame summary's memory line: the textures' bookkeeping and the memory ledger
// (memory_ledger.h, where every piece of host GPU memory is registered).
std::string host_memory_counts();
// Called once a frame (PresentX): dropped textures are released some frames later; the textures
// over memory the title gave away or released go, and the card's room is looked at
// (docs/notes/memory-plan.md, "The plan (2026-12-11)").
void bindings_frame_ended();
// The title released [address, address + bytes) of its streaming memory (title_hooks.h: a
// physical chunk, a resource map's), at a GPU address. The texture copies over it that no view
// named since go at the frame's end. Any thread; takes only its own lock.
void bindings_title_memory_released(uint64_t address, uint64_t bytes);
// The title unmapped `bytes` of its memory at `address`, or mapped other pages there (gpu_memory's
// view listener). Queued (the listener runs under the title memory's lock); the textures over it
// are judged at the next frame's end.
void bindings_title_memory_gone(uint64_t address, uint64_t bytes);
// How many times textures were dropped so far. A host list notes it when it begins: a dropped
// texture is released only once no held queue keeps a list that began before its drop
// (oldest_held_list_epoch, list.cpp), as such a list may still read its view.
uint64_t bindings_drop_epoch();
// A host texture whose console resource is gone (host_resources.cpp): the images viewing it leave
// the table, and it and their views are released as dropped textures are (once no work recorded
// before can read them). Before, a new resource at the same place with the same descriptor found
// the old entry and read the freed texture. `own_views`: heap slots of ours viewing it outside the
// table (the plane pass's view of a depth twin, the texel copies' views), given back with it.
void bindings_forget_host(Microsoft::WRL::ComPtr<ID3D12Resource> host, std::vector<uint32_t> own_views = {});
uint64_t oldest_held_list_epoch();  // list.cpp; UINT64_MAX when none is held
// An object host lists may still name whose owner let it go (a pipeline's host pipelines, a
// title descriptor heap's host heap): kept until no held queue keeps a list begun before now and
// the GPU is past what was submitted by then, as dropped textures are. Any thread, under no lock
// of ours (it takes only its own).
void bindings_release_after_lists(std::shared_ptr<void> keep);
// Where element (x, y, z) of a subresource lies in a texture's memory, as uploads read it and XG's
// ElementOffset tells the title: by the console's swizzle pattern for its mode (swizzle.h; a 2D
// array's slice taken from the subresource), mip tails placed; row by row for linear textures and
// modes without a pattern. z is the depth slice of a 3D texture (0 for 2D).
struct TextureLayout;
uint64_t texture_element_offset(const TextureLayout& layout, uint32_t subresource, uint32_t x, uint32_t y, uint32_t z);
// Whether a subresource's elements lie by a swizzle pattern (else row by row).
bool subresource_tiled(const TextureLayout& layout, uint32_t subresource);
// Records the table's upkeep into `list` (the table when it changed, else the misses' readback).
// The runtime does it in each submission's upkeep (upkeep_for_submission); tests on their lists.
void flush_bindings(ID3D12GraphicsCommandList* list);
// Textures of another format over a render target's memory (the title views a target's bytes
// as another format: R32_UINT drawn, R9G9B9E5 read) are copies of it. Whether `target` has
// any; and recording the copies (`target` in COPY_SOURCE) after the title drew into it.
bool target_has_copies(ID3D12Resource* target);
void copy_target(ID3D12GraphicsCommandList* list, ID3D12Resource* target);
// At a submission, made and submitted in one order with it (list.cpp): the page table's changes,
// the uploads of textures whose memory changed (live ones checked now), and the binding table or
// the misses' readback, as a closed list to run ahead of the title's; nullptr when it cannot be
// made. So the GPU's tables only move forward, whatever order the title's lists were recorded in.
// bindings_submitted and page_table_submitted follow with that list.
ID3D12CommandList* upkeep_for_submission();
// `list` (one that flushed) was submitted; `fence_value` follows it: what it reads is freed and
// its readback read once that completes.
void bindings_submitted(uint64_t fence_value, const void* list);
// Makes the threads that fill texture uploads, once; called at device creation, where no lock of
// ours is held (a thread's start runs the title's thread-start code).
void start_upload_workers();
// Runs f(0) ... f(n - 1) on the upload workers and the calling thread (the submitting thread's
// upkeep: one caller at a time).
void run_on_upload_workers(size_t n, const std::function<void(size_t)>& f);
// The table (root UAV u0 of translated programs; made on first use) and the shader-visible
// sampler heap.
D3D12_GPU_VIRTUAL_ADDRESS bindings_table();
// How many samplers the table has (for tests: a sampler shaders queued as a miss is added).
size_t bindings_sampler_count();
ID3D12DescriptorHeap* sampler_heap();

// An RDNA 2 image descriptor's GPU format for a DXGI format (0 when we have none).
uint32_t image_format(uint32_t dxgi_format);
// The format field of the T#s we write for views: image_format, or 256 + the DXGI format when
// there is none (distinct T#s for every view format: the binding table keys images by T#).
uint32_t view_format_code(uint32_t dxgi_format);
// A T#'s channel selects (DST_SEL_X-W, dword 3 bits 0-11: 0 zero, 1 one, 4-7 the format's
// channels X-W) as the D3D12 component mapping of a view of format `view`, and back: the
// selects of a view of DXGI format `format` with the title's `mapping` (no always-set bit: the
// default), as bind_texture_view writes them. The default mapping's are XYZW, and ZYXW for
// B8G8R8A8 (the console's 8_8_8_8 with its channels swapped).
uint32_t tsharp_mapping(const uint32_t words[8], DXGI_FORMAT view);
uint32_t tsharp_selects(uint32_t format, uint32_t mapping);

// The views of the texture a T# names (native heaps, native_views.h): its image's srv, alt (a
// cube's 2D array) and uav slots in the shader heap (0: none), made from title memory first if the
// table has no image of it; false when none can be made.
bool bindings_image_views(const uint32_t words[8], uint32_t views[3], uint32_t* flags);
// Words that describe no texture whatever memory holds (texture_from_descriptor refuses them: no
// format, size or layer count a texture has), and not one of our own T#s (format 256 and up, which
// the bindings know by their words): no view can ever be made of them. A pure test, no lock.
bool bindings_words_name_no_texture(const uint32_t words[8]);

// (Diagnosis) The T#s made so far whose memory starts in [at, at + size): logged.
void bindings_report_views_in(uint64_t at, uint64_t size, const char* what);
// (Diagnosis) What a view slot of the bindings shows: the texture of ours behind it, where it came
// from (the GPU's own, made from title memory, a copy of a target) and how fresh it is.
std::string bindings_view_story(uint32_t view);

}  // namespace am::rt::d3d12x

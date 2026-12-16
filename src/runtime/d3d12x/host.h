#pragma once

// Host GPU resources for the console's resources (plan, 5.2). A resource the GPU produces
// (render target, depth, storage texture) lives on the GPU only: it gets a host texture with
// its description the first time a command needs it, and its views get host descriptors.
// Resources the CPU produces (streamed textures, buffers) come with the binding model.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace am::rt::d3d12x {

// The host texture of a console resource made for the GPU to write (render target, depth or
// storage flags); made on first use when `create`. nullptr for other resources, or without a
// host GPU.
ID3D12Resource* host_texture(const void* console_resource, bool create = true);
// Host render-target and depth views (format 0: the resource's own, made typed for depth).
// ptr 0 when none can be made.
// Views of `texture` to draw into: of mip `mip`, slices from `first_slice` (`slices` of them,
// 0: to the last), as the title's view names them (ViewInfo).
D3D12_CPU_DESCRIPTOR_HANDLE host_rtv(ID3D12Resource* texture, uint32_t format, uint32_t mip = 0, uint32_t first_slice = 0, uint32_t slices = 0);
D3D12_CPU_DESCRIPTOR_HANDLE host_dsv(ID3D12Resource* texture, uint32_t format, uint32_t mip = 0, uint32_t first_slice = 0, uint32_t slices = 0);
// The formats host_rtv and host_dsv give a texture's views.
DXGI_FORMAT host_rtv_format(ID3D12Resource* texture, uint32_t format);
DXGI_FORMAT host_dsv_format(ID3D12Resource* texture, uint32_t format);
// A shader view of a host texture of `resource_format` the host accepts, from the title's view
// `v` (bindings.cpp): depth formats as their readable twins, a depth texture's depth plane in the
// one format it is read as and its stencil (an 8-bit view) on plane 1 as unsigned integers, only
// formats the device reads in shaders. False when there is none: an invalid view removes the
// device. `image_flags`: how shaders read it (shader::kImage*). `texture`: the host texture, when
// it may have been made castable (host_texture_castable): a view in a format of another family it
// casts to is then made as asked. `tsharp`: the T# the view is of; its channel selects become the
// view's component mapping (tsharp_mapping).
bool host_view_desc(ID3D12Device* device, DXGI_FORMAT resource_format, const uint32_t tsharp[8], D3D12_SHADER_RESOURCE_VIEW_DESC& v,
                    UINT mips, uint32_t& image_flags, ID3D12Resource* texture = nullptr);
// (diagnosis, the memory line) The title memory the live host targets stand for: their sizes
// summed, and the memory they cover (the title places transient targets over each other).
std::string host_target_cover();
// Drops a console resource's host texture and its views (the console resource is going away).
void forget_host_texture(const void* console_resource);
// The host texture of a GPU-written console resource whose memory starts at `address` (its
// description in `desc`), or nullptr. The title places several there (a frame's transient targets
// over each other's memory): with `like` (a T#'s texture, host formats), the one shaped as it
// (gpu_texture_serves), the latest made of those; else the latest made.
ID3D12Resource* host_texture_at(uint64_t address, D3D12_RESOURCE_DESC* desc, const D3D12_RESOURCE_DESC* like = nullptr);
// Whether a T#'s texture `t` (host formats) over the memory of a GPU-written texture `gpu` (its host
// texture's description) at the same address is read through that texture, as texture_make binds
// it: the same size, one sample, not depth, and the same format and dimension, or texels of one
// width (a view in another format, or a copy of a 2D target in it).
bool gpu_texture_serves(const D3D12_RESOURCE_DESC& gpu, const D3D12_RESOURCE_DESC& t);
// Whether a host texture may be viewed in `format` (made castable to the formats of its texel
// size, relaxed format casting).
bool host_texture_castable(ID3D12Resource* texture, uint32_t format);
// Whether the device casts formats relaxedly (D3D12_OPTIONS12) and has ID3D12Device10's calls that
// make castable resources (asked once; said in the log).
bool relaxed_format_casting(ID3D12Device* device);
// (diagnosis) A host texture of a GPU-written console texture of that size and console format.
ID3D12Resource* host_texture_like(uint64_t width, uint32_t height, uint32_t format);
// The console resource of a host depth texture whose title memory holds `address` (its planes),
// and that memory's start; nullptr for none.
const void* host_depth_covering(uint64_t address, uint64_t* base);
// A depth texture's colour twin (R16 or R32, unordered access): shaders' writes to its depth
// plane go there; list.cpp's plane pass draws it into the depth plane. nullptr without one.
ID3D12Resource* host_depth_twin(const void* console_resource, bool create = true);
// list.cpp: the plane pass's shader view of `twin`, taken out of its cache as the twin goes; its
// heap slot (0: none) is given back with the twin (bindings_forget_host).
uint32_t plane_pass_forget(ID3D12Resource* twin);
// list.cpp: the texel copies' views of `texture`, taken out of their cache as it goes; their heap
// slots are added to `slots`, to be given back with it (bindings_forget_host).
void texel_views_forget(ID3D12Resource* texture, std::vector<uint32_t>& slots);

// copy.cpp: a submitted list's copies (buffer and texture regions, whole resources), done in
// title memory in list order; how many were done and skipped so far.
struct Recording;
// The copies of commands [from, to) (a part of a list cut at its waits; all by default).
void run_copies(const Recording& r, size_t from = 0, size_t to = SIZE_MAX);
uint64_t copies_done();
uint64_t copies_skipped();
// A CopyTextureRegion from a texture the GPU writes (its host texture) into title memory (a
// texture's or a buffer footprint's), as rows of elements: the console's GPU texture compression
// writes blocks as 64- or 128-bit texels, then copies them into the block-compressed texture.
struct Command;
struct TexelCopy {
  ID3D12Resource* source = nullptr;  // the host texture
  uint32_t mip = 0, slice = 0, plane = 0;  // plane 1: a depth texture's stencil
  uint32_t x = 0, y = 0;  // the region's corner in the source, in its elements
  uint32_t width = 0, rows = 0, depth = 0;  // in elements
  uint32_t element_bytes = 0;
  uint64_t to = 0, row_pitch = 0, slice_pitch = 0;  // the destination's first element, its pitches
  uint64_t notify_at = 0, notify_bytes = 0;  // what the copy changes there
  // Into a texture whose elements lie by a swizzle pattern: the upload program's pattern number + 1
  // (swizzle_pattern_index), else 0. Then `to` is the subresource's first byte (its tail block's for
  // a mip in the tail), `pitch` its pitch in elements, (corner_x, corner_y) the region's corner in it
  // (moved by the mip's place in its tail) and `pattern_z` the slice the pattern takes as z.
  uint32_t pattern = 0, pitch = 0, corner_x = 0, corner_y = 0, pattern_z = 0;
};
bool plan_texel_copy(const Command& c, const Recording& r, TexelCopy& out);
// CopyTextureRegion between two textures the GPU writes (their host textures), recorded by
// list.cpp through a buffer (a depth texture's plane to a colour texture of its element size).
struct HostRegionCopy {
  ID3D12Resource *source = nullptr, *dest = nullptr;
  uint32_t source_sub = 0, dest_sub = 0;
  uint32_t x = 0, y = 0, z = 0;  // the destination's corner, in texels
  bool has_box = false;
  D3D12_BOX box{};
  uint32_t element_bytes = 0;
};
bool plan_host_region_copy(const Command& c, const Recording& r, HostRegionCopy& out);
// CopyResource from a texture the GPU writes: host texture to host texture (`*host_dst`), or
// texel copies of each subresource into the destination's memory.
bool plan_resource_copy(const Command& c, std::vector<TexelCopy>& out, ID3D12Resource** host_src, ID3D12Resource** host_dst);
// pipeline.cpp: a console pipeline's depth-stencil state from its register packet's
// DB_DEPTH_CONTROL, DB_STENCIL_CONTROL and DB_STENCILREFMASK (the masks; the reference is the
// list's, OMSetStencilRef).
D3D12_DEPTH_STENCIL_DESC console_depth_stencil(uint32_t depth_control, uint32_t stencil_control, uint32_t stencil_masks);

// host_pipeline.cpp: the 24-byte marker (hex) of a shader container's program of a stage (a
// stream subobject type: 1 VS, 2 PS, 6 CS).
std::string program_marker(std::span<const uint8_t> container, uint32_t subobject);
// A program's lifted DXIL, <cache>\shaders\lifted\<marker>.dxil
// (am-shaders lift --install); false when it has none (said once per program: its pipeline is
// not made, there is no translated stand-in).
bool load_lifted(const std::string& marker, std::vector<uint8_t>& dxil);
// A lifted program made for one pairing (<mesh marker>.<pixel marker>), if there is one; nothing logged when not.
bool load_lifted_pair(const std::string& name, std::vector<uint8_t>& dxil);
// Lifted programs whose host pipeline the driver made (compiled, or from the pipeline library):
// each once a run in <cache>\shaders\lifted\compiled.tsv (marker, kind), which
// scripts\shaders-dashboard.py counts.
void note_lifted_made(const std::vector<std::string>& markers, const char* kind);
// "graphics N made, M refused; programs not lifted K", for the frame log.
std::string lifted_pipeline_counts();
// A title root signature a lifted compute pipeline was made or dispatched with, kept
// for the prebuild below (<cache>\d3d12\title-roots\<hash>.rs, listed in compute.txt), once each;
// with `marker`, the pair too (pairs.txt: "<marker> <hash>"), so the prebuild makes each program
// only with the root signatures it was dispatched with.
void note_compute_title_root(const void* title_root, const std::string& marker = {});
// Lifted compute pipelines before a run (americas --compile lifted, prebuild.ps1 -What
// lifted): each installed lifted compute program with the title root signatures it was dispatched
// with (pairs.txt), or, never dispatched yet, with each one runs made lifted compute pipelines
// with (note_compute_title_root), merged as the runtime merges them: the same
// pipeline under the same library name, which the game then loads instead of compiling. A
// program whose own root signature does not fit a title one is not built with it. The programs
// runs dispatched (used.txt) first, then the rest, smallest first. `only`: one marker (the
// supervisor's suspect), else all. Returns how many failed.
int prebuild_lifted_compute(const std::wstring& cache, const std::string& only = std::string(), bool used_only = false);
// A compute program this run dispatched: "compute <marker>" in <cache>\d3d12\used.txt (started
// anew each run, each program once, in first-use order), for `americas --compile lifted-used`.
void note_dispatched(const std::string& marker);
ID3D12PipelineState* make_host_graphics_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, const char* what);
// A pipeline of lifted programs (`markers`) with a host root signature made from
// their own root signatures over the title's `root_signature` (an object of ours:
// lifted_pipeline_root), as make_host_graphics_pipeline.
ID3D12PipelineState* make_lifted_graphics_pipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC desc, const void* root_signature,
                                                   const std::vector<std::string>& markers, const char* what);
// The geometry shader the host puts between a vertex and a pixel program (DXIL containers): a
// rect list's fourth corner, or the vertex outputs in the registers the pixel program reads them
// from when the two do not link. Empty when none is needed, or when it cannot be made (`failed`).
std::vector<uint8_t> stage_geometry_shader(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool rect_list, bool& failed);
struct LiftedRoot;
struct RootSignatureDesc;
// A lifted program's own root signature, <cache>\shaders\lifted\<marker>.rs (am-shaders lift
// --install, install-rs); false when it has none.
bool load_lifted_root(const std::string& marker, RootSignatureDesc& out);
// The host root signature of a pipeline of these lifted programs: theirs merged over the title's
// (lifted_root_signature: `used`), or, when a program has no .rs or they do not merge, the
// title's own (host_root_signature: `used` nullptr). `blob`: what it was made from.
ID3D12RootSignature* lifted_pipeline_root(const void* title_root, const std::vector<std::string>& markers, std::vector<uint8_t>& blob,
                                          const LiftedRoot** used);
// Which merged root signature a lifted pipeline was made with (bind_lifted binds by it); nullptr:
// the title's (or not a lifted pipeline).
void note_pipeline_root(const ID3D12PipelineState* pso, const LiftedRoot* root);
const LiftedRoot* pipeline_root(const ID3D12PipelineState* pso);
// A blend state and target list D3D12 takes: dual-source factors (SRC1_*) only on target 0, and
// with them a single target. The console takes either. Factors of a target that does not blend are
// reset (they do nothing); SRC1 factors on another target become its own source's; dual source on
// target 0 with other targets: those drop out of the pipeline when nothing writes them (write mask
// 0), else target 0's SRC1 factors become its source's (D3D12 cannot do both: logged).
void legal_blend(D3D12_BLEND_DESC& b, UINT& targets, DXGI_FORMAT (&formats)[8]);

// A mesh pipeline (the translated mesh root signature filled in; lifted programs: the title's
// `root_signature` made on the host) from its programs and the description's states (blend,
// sample mask, rasterizer, depth, target and depth formats, samples): from the pipeline library,
// or compiled and stored. nullptr if the driver refuses it (`result`).
ID3D12PipelineState* make_host_mesh_pipeline(const std::vector<uint8_t>& ms, const std::vector<uint8_t>& ps,
                                             const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states, HRESULT* result = nullptr,
                                             const void* root_signature = nullptr, const std::vector<std::string>& markers = {});
// The same two made from a recorded title root signature (no title object): a recipe's
// (pipeline_recipes.cpp). Lifted programs' own root signatures merged over it, else nullptr.
ID3D12RootSignature* lifted_pipeline_root_of(const RootSignatureDesc* title, const std::vector<std::string>& markers, std::vector<uint8_t>& blob,
                                             const LiftedRoot** used);
ID3D12PipelineState* make_lifted_graphics_pipeline_of(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, const RootSignatureDesc* title,
                                                      const std::vector<std::string>& markers, const char* what);
ID3D12PipelineState* make_lifted_mesh_pipeline_of(const std::vector<uint8_t>& ms, const std::vector<uint8_t>& ps,
                                                  const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states, const RootSignatureDesc* title,
                                                  const std::vector<std::string>& markers);
// pipeline_recipes.cpp (user, 2026-12-16: the game waits at its start while every pipeline runs
// made is made): each lifted graphics and mesh pipeline a run makes is kept as a recipe in
// <cache>\d3d12\pipeline-recipes.txt (its states, input layout, the title root signature in
// title-roots\<hash>.rs, and where each program's DXIL comes from: a lifted program or pair by
// name, or the geometry shader made of the vertex and pixel programs), so a re-lift's programs
// make the same pipelines again. build_recorded_pipelines, before the title runs, makes every
// recipe's pipeline the library lacks on all the CPU's threads, and only then lets the title start.
void note_graphics_recipe(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, const RootSignatureDesc* title, const std::vector<std::string>& markers);
void note_mesh_recipe(const std::vector<uint8_t>& ms, const std::vector<uint8_t>& ps, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& states,
                      const RootSignatureDesc* title, const std::vector<std::string>& markers);
void build_recorded_pipelines();
// pipeline.cpp: a console pipeline's host pipeline (nullptr when there is none) and its console
// root signature object. The console's own pipelines (slot 57) are made at their first draw, for
// the render targets bound then.
// `rect_list`: drawn with the console's rect list (topology 17), which the host draws as triangles
// with a geometry shader adding each rectangle's fourth corner.
ID3D12PipelineState* host_pipeline(const void* console_pipeline, const void** root_signature, const DXGI_FORMAT* targets,
                                   uint32_t target_count, DXGI_FORMAT depth, bool rect_list);

// A console compute pipeline's host pipeline (nullptr when it is not a compute pipeline or its
// program is not precompiled) and its console root signature object.
ID3D12PipelineState* host_compute_pipeline(const void* console_pipeline, const void** root_signature);
// The same, but when the program is precompiled and only its host pipeline is still being made
// (the driver takes seconds, for the largest minutes), waits for it: a dispatch skipped drops
// the memory writes the title then waits for. All dispatches of one pipeline wait `max_ms` in
// all, from the first. A program not precompiled (or refused) returns nullptr at once.
ID3D12PipelineState* host_compute_pipeline_waiting(const void* console_pipeline, const void** root_signature, uint32_t max_ms);
// Where a console compute pipeline's root parameters arrive, from its program's metadata: per
// root parameter the user-data dword it starts at (s<user> for compute), its root type (0
// constants, 1 root descriptor, 3 table, 5 / 6 heap addresses) and descriptor dwords. nullptr
// when the pipeline has no such records (the packed order from s8 applies).
struct UserSlot {
  uint8_t root, user, slot, dwords;
};
const std::vector<UserSlot>* compute_user_layout(const void* console_pipeline);
// "N made, M not precompiled, ... of K queued", for the frame log.
std::string compute_pipeline_counts();

}  // namespace am::rt::d3d12x

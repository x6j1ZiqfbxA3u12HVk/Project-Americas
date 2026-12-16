#pragma once

// Command lists record what the title asks for, so a back end can run it.
//
// The console's command list (ID3D12GraphicsCommandList up to List8, its methods in their
// declaration order after IUnknown's three): D3D12's methods up to ExecuteBundle (27), then
// BeginQuery, EndQuery, ResolveQueryData, SetPredication (28-31), SetDescriptorHeaps (32) on to
// DiscardResource (55), SetMarker, BeginEvent, EndEvent, InsertGpuMarker, InsertTimingMarker
// (56-60), ExecuteIndirect (61), then the console's own: CopyMemoryToMemoryX (62),
// FillMemoryWith32BitValueX (63), OMSetDepthBoundsX (70), Write32/64BitValueBottomOfPipeX (71,
// 72: address, value, flush, flags), Wait32/64BitValueX (73, 74: address, comparison,
// reference), DispatchX (80), CopyTextureRegionX and CopyResourceX (85, 86), DriverHintX (101),
// DispatchMesh (129), SyncTopOfPipeX and SyncBottomOfPipeX (131, 132), ResetX (139),
// OMSetSampleMaskX (142), Barrier (146), AllocateFromCommandAllocatorX (148). The game's queues
// and its CPU wait on the memory values.
//
// The title's code records most commands inline: it writes packets into a buffer in the list
// object (cursor at +0x18, end at +0x30) and calls the method only when the buffer is full. Our
// list objects keep both fields 0, so every command reaches its method.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace am::rt::d3d12x {

struct Object;

// Console slot numbers of the commands we name.
enum Op : uint16_t {
  kClose = 9,
  kDrawInstanced = 12,
  kDrawIndexedInstanced = 13,
  kDispatch = 14,
  kCopyBufferRegion = 15,
  kCopyTextureRegion = 16,
  kCopyResource = 17,
  kCopyTiles = 18,
  kResolveSubresource = 19,
  kSetPrimitiveTopology = 20,
  kSetViewports = 21,
  kSetScissorRects = 22,
  kSetBlendFactor = 23,
  kSetStencilRef = 24,
  kSetPipelineState = 25,
  kResourceBarrier = 26,
  kSetDescriptorHeaps = 32,
  kSetComputeRootSignature = 33,
  kSetGraphicsRootSignature = 34,
  kSetComputeRootDescriptorTable = 35,
  kSetGraphicsRootDescriptorTable = 36,
  kSetComputeRoot32BitConstant = 37,
  kSetGraphicsRoot32BitConstant = 38,
  kSetComputeRoot32BitConstants = 39,
  kSetGraphicsRoot32BitConstants = 40,
  kSetComputeRootCbv = 41,
  kSetGraphicsRootCbv = 42,
  kSetComputeRootSrv = 43,
  kSetGraphicsRootSrv = 44,
  kSetComputeRootUav = 45,
  kSetGraphicsRootUav = 46,
  kSetIndexBuffer = 47,
  kSetVertexBuffers = 48,
  kSetStreamOutputTargets = 49,
  kSetRenderTargets = 50,
  kClearDepthStencilView = 51,
  kClearRenderTargetView = 52,
  kClearUavUint = 53,
  kClearUavFloat = 54,
  kDiscardResource = 55,
  kBeginQuery = 28,
  kEndQuery = 29,
  kResolveQueryData = 30,
  kSetPredication = 31,
  kSetMarker = 56,
  kBeginEvent = 57,
  kEndEvent = 58,
  kInsertGpuMarker = 59,
  kInsertTimingMarker = 60,
  kExecuteIndirect = 61,
  kCopyMemoryToMemory = 62,   // CopyMemoryToMemoryX(destination, source, size, flags)
  kFillMemory32 = 63,         // FillMemoryWith32BitValueX(destination, size, value, flags)
  kSetDepthBounds = 70,        // OMSetDepthBoundsX
  kWriteValue32 = 71,          // Write32BitValueBottomOfPipeX
  kWriteValue64 = 72,          // Write64BitValueBottomOfPipeX
  kWaitValue32 = 73,           // Wait32BitValueX
  kWaitValue64 = 74,           // Wait64BitValueX
  kSetPixelShaderZOrder = 75,  // SetPixelShaderDepthForceZOrderX (a hint: ignored)
  kSetShadingRate = 126,       // RSSetShadingRate (ignored: full rate)
  kSyncTopOfPipe = 131,        // SyncTopOfPipeX(flags, control flags, address, size)
  kSyncBottomOfPipe = 132,     // SyncBottomOfPipeX(flags, control flags, address, size)
  kReset = 139,                // ResetX
  kSetQuadSampleMask = 142,    // OMSetSampleMaskX: a sample mask a pixel of each 2x2 quad
  kBarrier = 146,
  kHostStep = 0xF000,  // ours, not a console slot: record_host_step
};

const char* op_name(uint16_t op);

// One recorded command: its arguments as passed (integer registers and stack slots), and the
// bytes its pointer arguments pointed at, copied while the call ran.
struct Command {
  uint16_t op = 0;
  uint32_t data_at = 0, data_size = 0;  // in the list's data
  uint64_t a[7] = {};
  float f[2] = {};  // float arguments (ClearDepthStencilView's depth)
  bool on_gpu = false;  // a copy the host GPU runs in the list's order (copy.cpp leaves it)
};

// list.cpp's occlusion query steps (QueryStep).
struct QueryStep;

// The commands a list holds since its last Reset, for a back end; nullptr if `list` is not one.
struct Recording {
  std::vector<Command> commands;
  std::vector<uint8_t> data;
  // The occlusion query steps, each after the command it follows (by index), in order: they go
  // with the value writes of the part holding that command.
  std::vector<std::pair<uint32_t, std::shared_ptr<QueryStep>>> queries;
  bool closed = false;
};
const Recording* recording_of(const void* list);

// A step of the host's own on a title list (hle/fidelityfx.cpp: AMD's PC FidelityFX upscaling in
// place of the console build's): at this point of the list's host recording, each console
// resource's host texture moved into its state, then `run` with the host list and those textures
// (nullptr where a resource has none). The list's root signatures and heaps are set again after
// it. `run` adds what the GPU reads or writes in the step to `keep`, which holds it until the GPU
// is past the list (d3d12x/ray_tracing.cpp's buffers). Kept in the recording as a command of its
// own (kHostStep), which replays leave out. False when `list` is not a title list or has no host
// list now (the step did not run). `what` names the step in the GPU timing (AMERICAS_GPU_TIMING).
bool record_host_step(
    void* list, const char* what, const std::vector<std::pair<const void*, D3D12_RESOURCE_STATES>>& resources,
    const std::function<void(ID3D12GraphicsCommandList*, const std::vector<ID3D12Resource*>&, std::vector<std::shared_ptr<void>>& keep)>& run);

// With DRED: a dispatch of ours recorded into a title list's host list `list` named (printf-style),
// so DRED's count of the list's dispatches stays in step with the names (list.cpp).
void note_helper_dispatch(const ID3D12GraphicsCommandList* list, const char* format, ...);

// queue.cpp's ExecuteCommandLists2X: submits the lists' host command lists, in order (their
// memory-value waits already met, or let go).
void submit_lists(unsigned count, void* const* lists);
// Whether a list's Wait32/64BitValueX are met, or will be by writes of work already submitted
// (then the host queue's order runs the list after that work). Not met: its console queue holds
// it.
bool list_waits_ready(const void* list);
// Whether the title has closed `list` since its last Reset.
bool list_closed(const void* list);
// A list's work as a held queue keeps it (list.cpp), apart from the list: the title may Reset
// and record the list again before its queue submits this. A list executed before its Close
// (the console runs it asynchronously; its queue backs up until the Close) gives its work at
// Close: closed until then is false.
struct ListWork;
std::shared_ptr<ListWork> take_list_work(void* list);
bool list_work_closed(const ListWork& w);
// A list is cut at each of its memory-value waits into parts (list.cpp): a held list's work goes
// part by part. submit_list_work_parts submits, in order, the parts whose waits are met (or let
// go) and says how many; list_work_done once all are. let_go_list_work_wait lets the wait before
// the next part go (logged and counted).
size_t submit_list_work_parts(const std::shared_ptr<ListWork>& w);
// Parts submit_list_work_parts finds ready on this thread are gathered from begin_part_batch on
// and go to the host GPU together at flush_part_batch (end_part_batch flushes and stops).
// Work not done, by reason: counted and logged with the frame summaries (list.cpp).
void note_skip(const char* what);
// The frame lab (AMERICAS_REPLAY, replay.cpp): a list's recording as its first part is submitted
// and each part's submission, in order (kept while the lab's frame is captured); the frame summary's world frame (UINT64_MAX before);
// a recording's render targets noted for the target dump; recordings translated and submitted
// again, in order, through lists of the lab's own.
void replay_note_piece(const Recording& r, uint32_t from);
uint64_t world_frame_number();
void note_recording_targets(const Recording& r);
// The frame lab: a frame's commands that bind targets and pipelines, draw, dispatch, copy, clear,
// wait, write or order (barriers, syncs), one a line in the order the GPU runs them (numbered as
// "upto" counts), into `path`; how many lines.
size_t write_frame_commands(const std::vector<std::shared_ptr<Recording>>& recordings, const std::vector<std::pair<size_t, uint32_t>>& steps,
                            const std::string& path);
void replay_recordings(const std::vector<std::shared_ptr<Recording>>& recordings, const std::vector<std::pair<size_t, uint32_t>>& steps,
                       std::vector<void*>& lists);
// At a present: whether this is the frame the lab captured (AMERICAS_REPLAY); then the lab runs
// (replay.cpp) until told to resume, showing each replay through `show` (a picture's name, or null).
bool replay_lab_due();
// The frame lab is capturing the frame being recorded; a draw of the world's tiled lighting in it.
bool replay_capturing();
// The lab captures one of the next few frames: PresentX then waits for its queued present to run,
// so the lab stops the title at the captured frame's present (present.cpp).
bool replay_capture_soon();
void replay_note_world_draw();
// The lab's "debug" (AMERICAS_DEBUG_BUFFER's slots now).
void report_debug_buffer_now();
// The lab's "count <texts>": queries around the draws of the next replay whose pipelines hold one
// of the comma-separated texts (list.cpp), then their results logged ("lab count N:").
bool arm_draw_counts(const std::string& text);
// Frame lab "upto <k>": the next replay leaves out the draws and dispatches past the k-th command
// in the order the GPU runs them (list.cpp); op_limit_report says how many ran of how many, the
// frame's command count, and names the last operation run and the next.
void arm_op_limit(uint64_t k);
std::string op_limit_report();
// Frame lab "taps": during the next replay, right after the command at each tap's place in the
// GPU's order (numbered as "upto" counts), `from` (a target) copied into `to` (a texture of the
// lab's, made like it, left in COMMON); replay_taps_taken disarms and says how many were copied.
struct ReplayTap {
  uint64_t rank;
  ID3D12Resource* from;
  ID3D12Resource* to;
};
void arm_replay_taps(std::vector<ReplayTap> taps);
size_t replay_taps_taken();
// The armed counts logged (the GPU idle), in the order the draws were recorded; disarms. `last`:
// the last 400 (the lab's "count-live": the frames the title ran since, the captured one last),
// else the first 400.
void report_draw_counts(bool last = false);
void replay_lab(const std::function<void(const char* shot)>& show);
// AMERICAS_DUMP_TARGETS (target_dump.cpp): a render target of the world frame being described,
// and, once that frame is presented, all of them read back and saved.
void note_frame_target(ID3D12Resource* resource, DXGI_FORMAT view, const std::string& label);
// AMERICAS_DUMP_TARGETS: a small texture shaders write, read back with every dump (its values logged).
void note_uav_texture(ID3D12Resource* resource, DXGI_FORMAT format, const std::string& label);
void dump_frame_targets();
// The frame lab: the targets noted for the next dump whose label holds one of the comma-separated
// texts (all with none): resource, the format the title draws it as, label.
std::vector<std::tuple<ID3D12Resource*, DXGI_FORMAT, std::string>> noted_targets(const std::string& only);
// The frame lab: the targets of the last dump whose label holds one of the comma-separated texts
// zeroed (CopyResource from a zeroed twin), done before it returns; how many.
size_t clear_dumped_targets(const std::string& only);
// The frame lab's "dump": targets noted and dumped without AMERICAS_DUMP_TARGETS, into `dir`;
// with `only` (comma-separated texts) only the targets whose label holds one, their pictures saved
// only with `pictures` (the statistics always).
void force_target_dumps(bool on, const std::string& dir = {}, const std::string& only = {}, bool pictures = false);
// The lab's "region": statistics of a rectangle of each target too (fractions; x1 <= x0: off).
void set_target_region(float x0, float y0, float x1, float y1);
std::string skip_counts();

void begin_part_batch();
void flush_part_batch();
void end_part_batch();
// Whether this thread gathers parts now (begin_part_batch to end_part_batch).
bool part_batch_open();
// Runs `f` once the parts gathered so far are submitted (at the next flush_part_batch, in order):
// a queue's signal after them, without cutting the batch.
void after_part_batch(void (*f)(void* object, uint64_t value), void* object, uint64_t value);
bool list_work_done(const ListWork& w);
void let_go_list_work_wait(ListWork& w);
// For the log: the list, its next part and what that part waits for.
std::string describe_list_work(const ListWork& w);
// `reach(object, value)` once the host GPU has run the work submitted so far (in order with
// that work's memory-value writes): a console queue's Signal. The object is the caller's to keep
// alive until then.
void after_submitted_work(void (*reach)(void* object, uint64_t value), void* object, uint64_t value);
// queue.cpp: memory values or fences changed (a held queue may go on).
void queue_values_changed();
// queue.cpp: PresentX's op on its queue (`queue`, the title's queue object): `present` runs once
// the queue's work before it has gone to the host GPU, its waits met, on the title's thread at once
// when the queue holds nothing, else on the held queues' thread.
void queue_present(void* queue, std::function<void()> present);
// The frame lab set or gave back switches (SetEnvironmentVariable): switches read per call keep
// their value until then.
void lab_switches_changed();
// AMERICAS_GPU_TIMING (list.cpp): a timed call's start and end in a list, its name made only when
// timing is on; -1 without timing. Names of our own work (not the title's) begin "ours: ".
int64_t timing_begin(ID3D12GraphicsCommandList* list, const std::function<std::string()>& name);
void timing_end(ID3D12GraphicsCommandList* list, int64_t n);
// A scope of `list` timed under `name` (AMERICAS_GPU_TIMING; nothing without it).
struct GpuTimed {
  GpuTimed(ID3D12GraphicsCommandList* list, const char* name) : list(list), n(timing_begin(list, [name] { return std::string(name); })) {}
  ~GpuTimed() { timing_end(list, n); }
  GpuTimed(const GpuTimed&) = delete;
  GpuTimed& operator=(const GpuTimed&) = delete;
  ID3D12GraphicsCommandList* list;
  int64_t n;
};
// AMERICAS_TRACE_FRAMES=<frame> (diagnosis): from that frame on, for 3 frames, what the queues,
// the value writes, the fences and the presents do, each line with the milliseconds since the
// trace began ("trace:" lines). frame_traced says whether a frame is being traced now.
bool frame_traced();
void trace_frame_event(_Printf_format_string_ const char* format, ...);
uint64_t frames_presented();
void start_frame_trace_soon();  // AMERICAS_TRACE_FRAMES=auto: 20 frames from now (once)
// ExecuteIndirect's argument copy for one call (list.cpp): `records` bytes of title memory at
// `source`, records of `stride` bytes, then the count (the dword at `count_source`, or `max`
// without one; at most `max`), into the argument buffer at `at`. `kind` (1 draw, 2 indexed draw,
// 3 dispatch, 4 mesh dispatch; 0 copied as it is): a record whose counts cannot be the title's
// (all ones: one it has not filled) runs empty.
struct IndirectCopy {
  uint64_t source = 0, records = 0, count_source = 0, at = 0;
  uint32_t max = 0, stride = 4, kind = 0;
};
// The copies of one barrier segment's indirect calls into `to` (a UAV buffer), on the GPU in
// `list`'s order, one after another with no barrier between them (each writes a region of its
// own); none after them: the caller's barrier orders them before what reads them. `table`: the
// binding table. It binds the split root signature. False without the copy program.
bool copy_indirect_arguments(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, ID3D12Resource* to, const IndirectCopy* copies,
                             size_t count);
// Whether the host device takes enhanced barriers (D3D12_OPTIONS12; asked once, logged when not).
bool host_enhanced_barriers();

// A memory copy or fill (`fill`: `bytes` of the 32-bit pattern `value`) between title addresses,
// on the GPU in `list`'s order, as translated programs read and write memory (list.cpp; the
// shader heap set, `table` the binding table). It binds the split root signature. False when the
// page table does not map both ranges.
bool record_memory_copy(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, uint64_t to, uint64_t from, uint64_t bytes,
                        bool fill, uint32_t value);

// A texel copy (host.h's TexelCopy: from a texture the GPU writes into title memory) on the GPU
// in `list`'s order, the source read through a UAV (list.cpp). It binds the split root
// signature. False when it cannot be done there.
struct TexelCopy;
bool record_texel_copy(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS table, const TexelCopy& t);

// PresentX ends the frame (submitted lists are counted in its summary as they go).
void frame_present();

}  // namespace am::rt::d3d12x

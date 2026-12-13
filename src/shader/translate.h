#pragma once

// The shader translator: console RDNA 2 programs to HLSL, compiled by DXC to DXIL (plan, 5.6).
//
// Version 1 emulates the wave faithfully, one HLSL thread per console lane (compute at the
// program's own wave size, [WaveSize]; vertex and pixel shaders at the host's):
// * SGPRs, VCC, EXEC, M0 and SCC are variables that every lane holds alike; VGPRs are per lane;
// * EXEC is kept exactly: every vector write is predicated on the lane's EXEC bit, compares
//   build their lane masks with WaveActiveBallot;
// * branches on this GPU are always wave-uniform (scalar conditions), so control flow is a
//   dispatcher loop, a switch over block starts: correct for every program without
//   structuring. Structuring, EXEC removal and uniformity analysis come later, as speed;
// * memory goes through small functions of a binding model: `Test` maps GPU addresses onto one
//   flat buffer and dumps the registers at s_endpgm, for the GPU tests; the runtime's model
//   (the graphics layer's page table and descriptors) comes with M4.
//
// Every instruction a program reaches must be supported; the others are named, not guessed.

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "shader/console_program.h"

namespace am::shader {

// <dxil dir>\current-form.txt: programs (markers, or "<ps>~<ms>") a pipeline uses that AMD's
// compiler crashed on (the compile's pipeline step lists them). They take today's translation;
// every other program keeps DXIL made from an older but equivalent form (TranslateInput's
// entry_wqm_quad_reads), so such a change does not compile thousands of programs again.
inline constexpr wchar_t kCurrentFormFile[] = L"current-form.txt";
// <dxil dir>\slot-form.txt: programs (markers) that take the slot form (TranslateInput::slot_map,
// docs/notes/slot-map.md), one a line. Listing one makes its DXIL stale once; others are as they
// were. The runtime keeps the slot maps while any program is listed.
inline constexpr wchar_t kSlotFormFile[] = L"slot-form.txt";


// Bumped whenever the output for some input changes: part of the cache key.
constexpr uint32_t kTranslatorVersion = 6;
// The shader-visible heap slot of a null raw UAV (reads give zero, writes are dropped): title
// memory a page without a GPU window maps to, so memory access needs no branch.
constexpr uint32_t kNullMemoryView = 65535;
// The GPU page table's entry for a page without a window: the null view's, page 0. Today's form
// takes an entry's window as it is (no test for 0 at each access); older DXIL, which takes 0 as
// "the null view", reads this one as the null view too. The runtime's own copy of the table keeps
// 0 for "none" and writes this value to the GPU's.
constexpr uint32_t kUnmappedEntry = kNullMemoryView << 16;

enum class Binding : uint8_t { Test, Runtime };

// Graphics stages: the shader's interface, from the container's signatures and the console
// record (stage_io.h reads both).
struct StageInput {
  std::string semantic;
  uint32_t semantic_index = 0;
  uint32_t components = 4;
  uint32_t vgpr = 0;  // VS: the first VGPR the console's vertex fetch fills with it
};
struct StageOutput {
  std::string semantic;
  uint32_t semantic_index = 0;
  uint32_t components = 4;  // mesh: the output's width (its signature mask's highest component + 1)
};
// A mesh program's outputs are declared at their own widths (packed) when as float4s they would
// pass D3D12's 32 KiB of mesh outputs: more than this many rows a vertex.
constexpr size_t kMeshFloat4Rows = 16;

// Compute programs whose dispatches the runtime runs in slices (list.cpp dispatch): kSlices
// dispatches in a row, each with its slice in root constants 18 and 19 (am_user[4].z, .w: a
// console compute program has at most 16 user dwords); a group runs in the slice of
// (x + y + z) mod kSlices and returns at once in the others. One dispatch's groups may run in any
// order, so in a row is one of the console's own; between dispatches Windows can preempt, so no
// single one passes the GPU timeout. 868f80d5 (probe interpolation, a loop over most of its code
// whose counts follow the scene): single calls of 4-8+ s lost the device (runs 1202-1131, 1602,
// 1624; TdrDelay is 8 s here), then its sibling 898680d5 (run 1936). The family: compute,
// wave32, VGPRs 112, SGPRs 101, 8,600-10,000 dwords, dispatched indirectly one after another
// (DRED's breadcrumbs, run 1936); ours use all 256 VGPRs and spill ~7 KB. Only these programs
// change.
inline constexpr std::string_view kSlicedPrograms[] = {
    "868f80d5150bfe037433d66cbbfb80d5c867ff037def54ec", "898680d5fd49ff0376d7dc06e95d80d599cfff03dff17470",
    "a64780d53751ff0307a5380fa5f180d5ba21ff03c503d3ea", "682580d5ee69ff033d7c206ee40580d52151fe030d07abb8",
    "19a880d56653fe0307f358d9cfc280d59d23ff038fce65ec", "c0e980d52a53ff03afda9450032280d540adff03652e8524",
    "a5ae80d507c1ff03ab60a01eeafc80d58df5fe030ed5e012", "389c80d5a1c5ff034ae4fc617b1880d58c7dff030ec9b56e",
    "e7d380d58677fe0348900737021e80d52df3fe03c0e6ad82", "63fa80d50cd3fe031631c96b180180d529a7fe03cc96482c"};
inline constexpr uint32_t kSlices = 16;
inline bool sliced_program(std::string_view marker) {
  for (const std::string_view m : kSlicedPrograms) {
    if (m == marker) return true;
  }
  return false;
}

struct TranslateInput {
  std::span<const uint32_t> code;
  HwStage stage = HwStage::Cs;
  bool wave32 = false;
  uint32_t vgprs = 0;      // the record's count: at least the highest VGPR + 1
  uint32_t lds_bytes = 0;
  uint32_t cs_rsrc2 = 0;
  uint32_t cs_threads[3] = {1, 1, 1};
  // VS: vertex attributes; PS: the attributes v_interp reads, attribute N = inputs[N].
  std::vector<StageInput> inputs;
  // VS: exp parameter N = outputs[N]; PS: exp mrt N = outputs[N] (an SV_Target).
  std::vector<StageOutput> outputs;
  uint32_t user_sgprs = 16;  // graphics: the user data SGPRs the binding fills (the runtime's: at most 20)
  // Mesh: the group's lanes, the most vertices and primitives (lane n exports vertex n and
  // primitive n; console_program.h), its user SGPRs (from s8: eight system SGPRs come first).
  // Its outputs (exp param N) are `outputs`, as a vertex shader's.
  uint32_t ms_threads = 0, ms_max_vertices = 0, ms_max_primitives = 0, ms_user_sgprs = 0;
  // Pixel: SPI_PS_INPUT_ADDR (NativeProgram::ps_input_addr). The system values it places in the
  // first VGPRs (position, front face, coverage, fixed-point position) are given to the program
  // when it reads them before writing them; barycentric VGPRs stay 0 (v_interp reads the
  // attributes itself).
  uint32_t ps_input_addr = 0;
  // The body in the goto form: each console block a label, its branches gotos, for our own
  // HLSL compiler (shader/dxil/hlsl.h), which keeps the console's control flow. DXC cannot take
  // it. Off, the output is unchanged.
  bool goto_form = false;
  // The structured form however deeply it nests (for our compiler, which has no limit like DXC's
  // 256 brackets): no chained form. Programs that fit DXC's limit are unchanged.
  bool any_depth = false;
  // The form from before 2026-12-02 for a pixel program's s_wqm of its entry mask and of its
  // live mask: quad reads, where today's form says "every lane on" (the same for everything
  // written: Ctx::entry_mask and Ctx::live_masks in translate.cpp).
  // A refresh keeps DXIL made from this form (only today's form avoids AMD's compiler crash; a
  // program a crashed pipeline uses is listed in current-form.txt and takes today's form), so
  // the change compiles again only what needs it, not the ~4,500 pixel programs it touches.
  bool entry_wqm_quad_reads = false;
  // The form from before 2026-12-02 09:00 for the legacy multiply (v_mul_legacy_f32,
  // v_fma_legacy_f32): its zero test `x == 0.0f`, which a denormal fails on the host (today's
  // form tests the exponent bits: a denormal counts as zero, as RDNA 2 flushes it). Most programs
  // use it; a refresh keeps DXIL made from this form, and only programs listed in
  // current-form.txt (the deferred lights' that wrote NaNs) take today's form.
  bool legacy_mul_plain_zero = false;
  // The form from before 2026-12-03 for whole-wave sections (`s_or_saveexec -1` ... the saved
  // mask back: the compiler's wave reductions, an identity in the inactive lanes, DPP and
  // permlane steps, then v_readlane): each step translated as it is, so with lanes as threads
  // the lanes that are not running give 0 to the DPP reads and the lane read may name one of
  // them (the light PS 630380d5's light range: lanes past every light read light indices from
  // nowhere, run 1203-0957). Today's form follows each section lane by lane (whole_wave_reads)
  // and a lane read of a reduction becomes the HLSL wave operation over the running lanes. A
  // refresh keeps DXIL made from this form; programs listed in current-form.txt take today's.
  bool whole_wave_plain = false;
  // The form from before 2026-12-03 23:00 for typed buffer loads: am_fmt_load is the generic
  // decoder only. Today's form takes formats whose channels are all 32 bits wide as they are
  // (buffer_helpers in translate.cpp); it changes every program's source (the helpers are in all
  // of them), so a refresh keeps DXIL made from this form, and programs listed in
  // current-form.txt take today's.
  bool typed_loads_generic = false;
  // The form from before 2026-12-04 (the user's "native PC" form: one recompile of the programs
  // the game uses, so later runtime work needs none). Today's form, with the runtime binding,
  // reports to the runtime through the feedback buffer (shader/feedback.h): the textures it
  // looks up (a mark by view slot, with the frame), whether a wave reached a page the page table
  // does not map (its program listed), and the loop guards it reaches (the same); it takes its
  // loop guard's limit from that buffer (the runtime tunes it). Where memory lives (RAM or video
  // memory) stays the page table's, the runtime's choice. A refresh keeps DXIL made from this
  // form; programs listed in current-form.txt take today's.
  bool feedback_plain = false;
  // Prototype (user, 2026-12-02: measured in the lab first, no recompile of the cache): with
  // lanes as threads, branches on lane masks take the wave's test as the console does (so every
  // thread of a wave takes one path, and a scalar's value is the same in all of them), and scalar
  // loads take the first lane's address: the compiler keeps them, and what is computed from
  // them, in scalar registers. Off, the output is unchanged.
  bool uniform_scalars = false;
  // A compute program the title dispatches by a count of threads (DispatchX with the dispatch
  // initiator's "use thread dimensions" bit, 0x20), whose last group may be partial: the console's
  // ray-tracing structure builder's programs of one dimension (those whose root parameters arrive
  // in a spilled user-data table). On the console the lanes past the count do not run; they count
  // the lanes of a wave and store (the reference fork, lobomfz--victory-xmem, lower.rs
  // `counted_in_threads`: a rehydration stage run on whole groups stored over the structures after
  // its own). The runtime gives the count of threads in x in user constant 16 (am_user[4].x; 0: a
  // dispatch of groups, every lane runs); the lanes past it start with EXEC off, and a wave with
  // none before it returns (not with s_barrier: its lanes stay, EXEC off). Off, the output is
  // unchanged.
  bool counted_in_threads = false;
  // Split mode (compute programs in the goto form whose group is one wave): the program as about
  // this many compute programs ("parts": runs of its blocks in reverse postorder, cut where few
  // branches cross, and before every block dozens of branches reach), for programs too large
  // for the driver's compiler in one. A thread's state (the block it runs next, SCC, the runaway
  // count, its SGPRs and VGPRs, and the group's LDS) waits in a scratch buffer (u3) between
  // parts; root constants (b1) give the dispatch's groups in x and y and the round. Part 0 starts
  // the program in round 0; a branch into another part saves the state (each branch at an exit
  // of its own) and ends the thread's pass there; the runtime runs the parts in order, round
  // after round, until every thread is done (Translation: split_*). 0 or 1: one program.
  uint32_t split_parts = 0;
  // The slot form (docs/notes/slot-map.md; per program: slot-form.txt in the DXIL folder lists
  // them; with the feedback form, the runtime binding, one part). A T# or S# whose registers only
  // ever get a scalar load from a descriptor table's or heap's address (root types 3, 5, 6, and
  // scalar sums and copies of them) is looked up by the place it was read from in the title's
  // heap, in the runtime's slot map (a uniform read through the scalar cache, and the frame stored
  // at the slot's mark), not by its words in the binding table (a hash, two probes of the table,
  // compares, a miss queue). Others keep the binding table. Measured on the hot 786280d5: 170 to
  // 89 KB of code, 192 to 168 VGPRs. `root_layout`: where the roots arrive (NativeProgram's).
  // Off, the output is unchanged.
  bool slot_map = false;
  std::vector<RootArrival> root_layout;
};

struct Translation {
  bool ok = false;
  std::string hlsl;
  std::string entry = "main";
  std::string profile = "cs_6_6";
  uint32_t wave_size = 64;
  uint32_t vgpr_count = 0;           // VGPRs the HLSL keeps per lane
  bool structured = false;           // nested ifs and loops (else one loop over a switch)
  bool lanes = false;                // lanes as threads (else the wave's masks: see translate.cpp)
  int nested_depth = 0;              // the nested structured form's bracket depth (chains past 200)
  uint32_t split_blocks = 0;         // blocks copied to make an irreducible CFG reducible (node splitting)
  // Split mode: each part's HLSL (part 0 starts the program; `hlsl` stays the whole program),
  // the scratch bytes a thread group needs, and where in a group's block its LDS copy starts.
  std::vector<std::string> parts;
  uint32_t split_group_bytes = 0;
  uint32_t split_record_bytes = 0;   // a thread's record: next block, SCC, runaway count, s[128], v[]
  static constexpr uint32_t kSplitDone = 0xFFFFFFFFu;  // a record's next block when the thread has ended
  // The scratch buffer starts with a flag a round (8 bytes, 64-bit for predication): a thread that
  // branches to an earlier part sets the next round's, and the runtime runs a round only when its
  // flag is set (D3D12 predication). Part 0 clears them at the start. The groups' blocks follow.
  static constexpr uint32_t kSplitMaxRounds = 256;
  static constexpr uint32_t kSplitFlagsBytes = 8 * kSplitMaxRounds;
  std::string failure;               // the first reason it failed
  std::map<std::string, int> unsupported;  // instruction names (or reasons) and how often
};

Translation translate(const TranslateInput& in, Binding binding);

// The width a mesh program declares its output k at: a float4, or the output's own width when its
// outputs as float4s would pass D3D12's mesh output limit (packed: kMeshFloat4Rows).
uint32_t mesh_output_width(const std::vector<StageOutput>& outputs, size_t k);
// A pixel program made to follow a mesh program whose outputs are packed (D3D12 links a pixel
// shader only to inputs laid out as the stage before writes them, and a pixel shader's are
// float4s): its inputs become the mesh outputs as the mesh program declares them (attribute N =
// output N, as the hardware's parameters: the same names, widths and order). False when the
// pixel program reads an attribute past them.
bool link_to_mesh(TranslateInput& ps, const std::vector<StageOutput>& mesh_outputs);

// For the tests' binding model: the dump's layout.
constexpr uint32_t kDumpSgprs = 0;     // 128 SGPRs, then SCC, written by thread 0 of group 0
constexpr uint32_t kDumpLanes = 1024;  // from here, each thread's VGPRs (vgpr_count dwords)

// The HLSL a translated program with the runtime binding starts with (helpers, the binding:
// am_load, am_store over title memory, am_user root constants): for the runtime's own helper
// shaders, which use the same root signature.
std::string runtime_prelude();
// After translate: the instruction that kept the program from lanes as threads (a register
// holding a lane mask on one path and a number on another), empty when none did.
std::string mask_conflict();

}  // namespace am::shader

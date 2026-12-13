# How larp runs the same game, and what we change (2026-12-13)

Asked by the user: compare our code with the references and say why our development is slow,
where the frame rate goes and what to change. This note is the review. Sources: `ref\larp`
(crates `larp-gpu`, `larp-game`, `docs\architecture.md`) and `ref\vodka` (`CHANGELOG.md`), read
2026-12-13. Our numbers: frame-time.md, memory-plan.md, picture-audit.md.

## The measuring stick

| | larp / vodka | ours |
|---|---|---|
| World frame rate | 30-50 a second (vodka 0.5.0, 6 cores, Series S settings) | 1-2 while the world streams, up to 15 when it does not (runs 162-167) |
| CPU time a frame | median frame prep 5-9 ms (vodka 0.5.0) | 200-500 ms of runtime work (run 105-107: ExecuteIndirect 53 us x ~2,000-4,700, binds 22 us x ~3,000-9,000, 6-25 submissions with an upkeep of 5-260 ms each) |
| Picture | in game, no runtime faults reported | faults found one by one (picture-audit 1-13) |

The gap is 30-100 times. A gap that size is not tuning. It is the design.

## The difference behind most of it: the title's events against inference

larp hooks the title. `larp-game\src\hooks.rs` holds about a hundred of the title's own
functions for build 1.0.2.1, by offset:
- GPU memory: `xmem_alloc_gpu_memory`, `xmem_free_gpu_memory`;
- textures: `tex_init_loaded_q`, `tex_create_thunk`, `tex_release`, `tex_lock`, `tex_unlock`;
- mip residency: `tex_mip_residency_update_q`, `tex_mip_release_levels_q`;
- descriptors: `desc_write_texture_srv`, `desc_view_pool_alloc_thunk`, the descriptor table
  fills;
- buffers: `gbuf_create_resource`, `gbuf_ring_fill`, `gbuf_release`;
- streaming: `xmem_stream_free_single_chunk_q`, `xmem_resource_map_release_q`, the pager's
  writeback.

Each tells larp when something becomes valid, changes, or goes. We have no hooks: our runtime
models the GDK's API only, and works out everything else from title memory at every use.

| What | larp (asks the title) | ours (infers from memory) |
|---|---|---|
| A texture's bytes | uploaded once, when the title creates its view; again only when it rewrites the view (`larp-gpu\src\texevents.rs`: "Nothing reads title memory at a use") | a copy per T# seen; changes found by per-texture write watches (VirtualProtect), live checksums, the watcher thread, storage-write reports (texture_watch.cpp, texture_uploads.cpp) |
| A texture going | the title's release events (`tex_release`, a placed chunk's release, the pager's unmap) | the GPU page table's changes, the "memory reused" overlap rule, today's stale-copy rule, the budget's safety net (texture_make.cpp) |
| CPU writes to a texture | the title's write window (`tex_lock` .. `tex_unlock`, `texevents.rs` `lock_written`) | hashing and write faults |
| Descriptor tables | the title's table fills, detoured (`tablefill.rs`); a record's host view made once (`descriptor\stage.rs`): "Nothing is checked at a use" | slots made from the title's heap writes, scans before each submission, a host buffer lookup per view (`host_buffer_at`: 137 million in 16 minutes, run 109; native_views.cpp) |
| The title's GPU heap | one buffer on the card, fed at the ranges the title says it wrote (`heapfeed.rs`); no compare | windows, the mirror, the lazy pool and its tiles, card pages, a page table flushed every submission (gpu_memory.cpp) |
| Title buffers | a host copy brought up to date from the kernel's write-watch bits (`MEM_WRITE_WATCH`), read-only first-write guards on sections (`watch.rs`, `shadow.rs`) | windows read in place; shadows for views D3D12 cannot place |

Every row on our side is a guess that a run must check, and every run finds a new edge case:
stale copies, overlaps, writes a hash missed, waits never met. Inference is ambiguous by nature,
so this does not converge. That is why development is slow. It is also most of the frame: the
upkeep (hashes, watches, CPU reads for uploads, the page table) and the per-use lookups are the
CPU time measured in frame-time.md.

## The other differences

- **Queues.** larp runs the title's graphics queue on one host queue and its four compute queues
  on another (`queues.rs`). It orders them by host fence waits only where something asks, and
  sends submissions from a thread of their own (`host.rs`, `late`). Ours puts every console
  queue on one host queue (queue.cpp): the title's async compute never overlaps its graphics,
  and every submission pays the whole upkeep on the submitting thread first.
- **Indirect arguments.** The same design in both: a GPU copy and clamp into scratch, then
  ExecuteIndirect (`indirect.rs`; our `copy_indirect_arguments`). Our 53 us a call is the
  binding work around it, not the copy.
- **Video memory.** larp keeps one budget for the whole layer (`cardmem.rs`), with classes:
  - caches are dropped first;
  - what can live in system memory goes there;
  - the title's own demand is left to the title's stream budget;
  - the rest is required.

  It places textures in heaps through D3D12 Memory Allocator (`texheap.rs`): small textures on
  4 KiB, one heap per size class. Ours: a 64 MiB tile pool of reserved resources, and a safety
  net on the commit room that let the textures take all of it (runs 247-249).
- **Shaders.** larp translates GFX10 programs at run time (`larp-shader`). We lift them offline
  to DXIL and chase bit identity. Both work. Our lifter's faults (wave counts, lane order;
  picture-audit 11-12) were found in game runs; a lifter test that runs each lifted program
  against the console code's results on recorded inputs would find them without runs.
- **Diagnostics on hot paths.** With DRED on (every run), every draw, dispatch and
  ExecuteIndirect formats a name string (list.cpp `note_name`, `execute_indirect`). They are read
  only after a device loss. Formatting them only then saves a few microseconds a call: a few
  percent, not the gap.

## Code review (2026-12-13)

What was checked, over `src` and `tests` (about 100,000 lines) and `scripts`:
- **Functions defined and never referenced: none.** The 49 candidates a scan found are HLE
  exports made by token-pasting macros (`my_*`) and HLSL helpers inside emitted shader text
  (`am_*` in translate.cpp).
- **Source files not built: none.** Every `.cpp` is in a CMakeLists.
- **Scripts nothing names: none.**
- **The translated mode was legacy, still wired in.** The runtime's own default was translated;
  only `run-game.ps1` set `AMERICAS_PROGRAMS=lifted`. Removed in step 5 (below).
- **110 `AMERICAS_*` switches.** About 60 are named nowhere in docs or scripts. Most are
  diagnostic hooks that cost nothing when off. They are history of finished investigations, to
  be pruned with the event work below, which removes the machinery most of them watch.
- **Comments carry run logs.** Many explain a rule by the runs that taught it ("run 55: 21,154
  of 30,660 ..."). The reasoning is worth keeping; the run history belongs in the notes.

## The plan, by impact, and what was decided (2026-12-13)

The user asked for all of it in one batch, then runs. Each step was weighed against the
measurements first (principle 3):
1. **Title hooks, the mechanism.** Built (design below).
2. **Textures by the title's events.** Built (design below).
3. **Two host queues: not built.** The measurements say no:
   - the GPU was busy 38% of the world's frame (run 162);
   - the frame was bound by the CPU's upkeep, paid once per submission (runs 163-164);
   - batching the held queues brought ~22 submissions a frame down to ~6 (runs 168-169).

   A second queue overlaps GPU work, but the GPU is not what bounds the frame. It would add
   cross-queue ordering for the uploads, the page table, the shadows and the lazy pool, with
   hangs and corruption as the failure mode, and no measured gain. Step 2 removes the upkeep's
   checks instead. Measure again after step 2.
4. **Descriptor tables by the title's fills: mostly in place already.** The descriptor marks
   (descriptor_marks.h, 2026-12-09) patch the title's six table stores, its 128-byte table copy
   and its memcpy: the scan before each submission takes marks, not compares. larp detours the
   two fill functions instead (`tablefill.rs`). What is left is the per-bind walk of each table's
   slot types (native_views.cpp `tables_made`); measure it before changing it.
5. **The translated mode out of the runtime.** Built.
6. **One video memory budget: in place.** The safety net (texture_make.cpp `look_at_room`)
   judges DXGI's whole usage of the card, every kind of our memory included, against the least
   of DXGI's budget, the commit room and the card's room. larp's classes become: copies the
   title released go at the release (step 2), then idle copies no slot names, then the least
   recently used.

## Design: title hooks (step 1)

Source: the GDK has no page on this (it is the title's code, not the API).
`larp-loader\src\detour.rs` and `larp-game\src\hooks.rs` were read for the method and the
function list. Every function below was read again in our own disassembly of the 1.0.2.1
executable (llvm-objdump) before its hook was written.

- `title_hooks.cpp` places a detour over a function's first whole instructions:
  - the bytes are compared with the build's first (another build is refused, never broken);
  - a five-byte `jmp rel32` goes to a relay in a page of ours within 2 GiB;
  - the relay does `jmp [rip]` to our hook;
  - the displaced instructions are copied after the relay, their RIP-relative displacements
    moved, then `jmp [rip]` goes back.

  Hooks go in before the title runs (process.cpp, with the settings').
- `title_settings.cpp`'s own twelve-byte jump moves onto it.
- The pager's windows: the title's globals at +0x9e1dac0 (window A, the CPU's), +0x9e1dac8
  (their size), +0x9e1dad0 (window B, the GPU's). The release functions name window A; textures
  are at GPU addresses (window B). An address in A is moved to B by the same offset.

## Design: textures by the title's events (step 2)

Source: `larp-gpu\src\texevents.rs` (header, `placed`, `object_unmapped`, `video_written`,
`released`) and `apps\larp\src\hooks.rs` (`chunk_released`, `map_released`).

A texture in title memory changes only at an event of the title's. The events, all seen
directly:

| Event | Where we see it | What it does to our copy |
|---|---|---|
| A view made (slot 70/71) of a T# we hold | `add_texture`, the T# found | uploaded again (the title has made this memory this texture again) |
| A T# named first | the scan or the view | made and uploaded (as before) |
| Storage writes, the copy engine, XG, the GPU's writes and page mappings | `notify_storage_write`, `notify_title_write` (as before) | the range marked |
| The CPU's write window | `tex_unlock` (+0x4e8abe0) keeps its lock's mode; the Unmap it makes (resource slot 9) | the resource's memory marked, unless the mode was read (1) |
| A video frame decoded | `tex_bink_writeback_frame_planes` (+0x532f140) | each present plane's memory marked |
| A streamed chunk released | `xmem_stream_free_single_chunk_q` (+0x4f8eb60), physical chunks | the copies over it dropped |
| A resource map released | `xmem_resource_map_release_q` (+0x4f8ea40): its physical chunks under 0x801 bytes, all of a map with a page count at +2 | the copies over it dropped |
| Pages unmapped or remapped | `bindings_title_memory_gone` (as before) | as before (`drop_given_away`) |

A release is numbered. It drops a copy only if the copy was made or named by a view before the
release: a view of the same T# made again at once after it is kept, and uploaded.

What goes, as inference the events replace:
- the live checks (`pick_live`, the live hashes, `quiet`);
- the watcher thread;
- the per-texture write watches (`watched`, `watch_ranges`, the VirtualProtect at each upload);
- the checksums, and with them the lazy pool's `all_pages` (a page a checksum found changed);
- the overlap rule (`kDropOverlap`) and the stale rule (`drop_stale`, `written_since_named`);
- `write_watch`'s single-view watches (only the lazy pool's every-view watches are left).

A view made again marks the copy whole but keeps the lazy pool's page copies as they are: every
write to those pages is seen already (their watches, storage writes, our copies), and copying all
of them from the CPU's side would put back what the GPU wrote there.

The event number of a new texture is taken before `add_texture` lets the bindings' lock go to make
it: a release while it is made comes after, and drops it.

The lazy pool's own watches stay: they keep its card copies current. The textures over a range
they report are still marked, as before, at no cost of their own.

## Design: the translated mode out of the runtime (step 5)

`lifted_mode()` was true in every run, so it became constant and went away. What went:
- the switches `AMERICAS_PROGRAMS`, `AMERICAS_NATIVE_HEAPS`, `AMERICAS_LIFTED_STAGES`, and
  `run-game.ps1`'s line that set the first;
- the shader service start (runtime shader_service.cpp, `--no-shader-service`, the ini's
  `shader_service` and `shader_jobs`), `note_wanted`, `note_graphics_recipe`,
  `load_precompiled`, `load_precompiled_split`;
- pipeline.cpp's translated choices: the translated compute, graphics and mesh pipelines, split
  programs, `compiler_crashes_on`, `mesh_outputs_packed`, retries for programs still compiling;
- list.cpp's translated binding (`bind_translated_draw`, `bind_translated_mesh`, the translated
  dispatch tail), split dispatches, the grading stand-in, and the diagnostics that only watched
  translated draws (`AMERICAS_WATCH_PIXEL`, `_PROGRAM`, `_MESH`, `_LUX`, `AMERICAS_GRADING`, the
  lab's `watch`);
- the game's upkeep no longer uploads the binding table or reads its misses and feedback (lifted
  mode skipped them already), so an evicted texture is freed once its fence passes
  (`version_without` is 0 while no table was uploaded);
- `AMERICAS_SLOT_CHECK` and the guard reports (miss kinds 3-5): the translator builds no
  programs with slot or lookup guards any more;
- feedback.cpp's program names by slot (lifted programs report nothing).

What stays, and why: the translator (the lift worker, `am-shaders` and the tests use it); the
translated root signatures and shader heap (our own helper programs bind through them: fills,
clears, memory and texel copies, indirect arguments, GPU uploads, the plane pass); the binding
table's buffer (helpers take its address) and `flush_bindings` with its misses and feedback (the
translator's GPU tests).

Removed afterwards at the user's word (2026-12-13), stale since runs are lifted only:
- the translated prebuild (`americas --compile wanted|used|all`, `prebuild.ps1 -What used|all`,
  graphics-recipes.bin, requests.txt, dispatched.txt, current-form rounds); `--compile` makes
  lifted compute pipelines only (`lifted-used` by default, `lifted`);
- the shader service (`am-shaders serve`, `guard-loops`, `scripts\shader-service.ps1`,
  shader/service.h: current-form.txt and slot-form.txt moved to shader/translate.h);
- `scripts\lab-variant.py`.

Outside the code: the PC's page file. F:'s is set to a fixed 64 GiB, but F:
has 57 GiB free, so Windows never made it. Runs 247-249 died at a commit cap of 20.8-23.4 GiB
(memory-plan.md 5). That cap, not the RAM, ends the runs.

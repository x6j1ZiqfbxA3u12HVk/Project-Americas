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
- **The translated mode is legacy, still wired in.** The runtime's own default is translated;
  only `run-game.ps1` sets `AMERICAS_PROGRAMS=lifted`. The user decided on 2026-12-08: lifted
  programs only. The translated path is about 600-1,000 lines over 8 files:
  - `lifted_mode()` and `native_heaps_on()`, 31 sites;
  - `Bindings::flush`'s table upload, `read_misses`, `take_misses`;
  - feedback.cpp and `feedback_buffer`;
  - `version_without` with the table versions;
  - `AMERICAS_SLOT_CHECK`;
  - `allocate_translated_view`;
  - `note_wanted` and the `!lifted` branches in pipeline.cpp;
  - `start_shader_service` in device.cpp.

  To be removed in one batch with a run, not without one: pipeline.cpp's program choice runs for
  every pipeline the game makes.
- **110 `AMERICAS_*` switches.** About 60 are named nowhere in docs or scripts. Most are
  diagnostic hooks that cost nothing when off. They are history of finished investigations, to
  be pruned with the event work below, which removes the machinery most of them watch.
- **Comments carry run logs.** Many explain a rule by the runs that taught it ("run 55: 21,154
  of 30,660 ..."). The reasoning is worth keeping; the run history belongs in the notes.

## The plan, by impact

Each step is one batch with its own run(s). None can be proved without runs.

1. **Title hooks, the mechanism.** We load the title's image ourselves, so hooks are placed at
   load:
   - a table of the title's functions for build 1.0.2.1, each found and checked by its bytes in
     our image;
   - our own trampolines.

   `larp-game\src\hooks.rs` names the functions and their offsets. We use that only as a
   pointer: each function is read in our own disassembly before it is hooked. Never copied.
2. **Textures by the title's events.**
   - Creation is the view (views.cpp already sees `CreateShaderResourceView`) and
     `tex_init_loaded_q`.
   - CPU writes are `tex_lock` .. `tex_unlock`.
   - Releases are `tex_release`, `xmem_free_gpu_memory`, `xmem_stream_free_single_chunk_q` and
     `xmem_resource_map_release_q`.

   Then these go:
   - the live checks, the watcher thread, the per-texture write watches and checksums;
   - the overlap rule, the stale rule and the given-away rule.

   Expected: the upkeep's hash, watch and walk work (frame-time.md: 6.6 ms live hashes and
   8.8 ms watches a submission at the steady state, most of the 40-260 ms while streaming), and
   the stale and overlapping copies (memory-plan.md 5).
3. **Two host queues** (graphics; the compute queues on the other), ordered by fence waits where
   the title's waits and signals say, and texture uploads on a copy queue ahead of the
   submission. This gives async compute back, and takes the upkeep off the path of every hop.
4. **Descriptor tables by the title's fills** (larp `tablefill.rs`): a bind becomes a copy of a
   list of views made once, and buffer lookups happen at view creation only.
5. **The translated mode out of the runtime** (the list above).
6. **One video memory budget with classes** (larp `cardmem.rs`), the commit room included.

Before any of it, outside the code: the PC's page file. F:'s is set to a fixed 64 GiB, but F:
has 57 GiB free, so Windows never made it. Runs 247-249 died at a commit cap of 20.8-23.4 GiB
(memory-plan.md 5). That cap, not the RAM, ends the runs.

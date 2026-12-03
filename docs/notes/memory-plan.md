# Fitting the console's one memory into the PC's two (plan, 2026-12-03)

Decided with the user to keep for later, or to take up when one of them is the bottleneck.
Measured on this PC (15.9 GiB RAM, RX 9060 XT 16 GB) in runs 1203-0349 to 1203-0649.

## Why we use more memory than the console

The Series X has one 16 GB pool; the title gets 13 GB of it (10 GB GPU Optimal + 3 GB Standard,
SDK `features/graphics/graphics-memory-overview`, "unified memory architecture"), and the CPU and
GPU use the same bytes. We hold most of it twice: the title's own memory in RAM (~11 GiB, which the
title's CPU code needs) and our copies in VRAM (targets 4.0 GiB, textures 3.7-6.7 GiB, lazy-pool
tiles 2.2-2.8 GiB). At the world, VRAM sits at 13.5-14.6 GiB of its 14.5 budget and RAM at
0.2-2 GiB free; the resets came there.

The rule to aim for, per kind of memory:

| Who uses it | Where it should live here |
|---|---|
| CPU only (game logic, world data) | RAM only (as now) |
| GPU only (render targets, GPU-written buffers) | VRAM only; the title's RAM pages under it untouched, unlocked, or released |
| CPU writes, GPU reads (textures, vertices, constants) | the title's RAM copy plus a VRAM copy of only what the GPU uses, refreshed by 64 KiB page when the CPU writes |

## Measured with the ledger (runs 1203-0721, 0728; window parts on)

`memory_ledger.cpp` registers every host GPU allocation (the memory line's "ledger:"; trace with
`AMERICAS_MEMORY_TRACE=1` or `=<MiB>`). At the world's load (frame ~1230-1650): textures 5.3 GiB,
targets 4.0 GiB, lazy tiles 1.4 GiB (video memory); upload buffers up to 1.7 GiB and windows
1.6 GiB (RAM). The upload pools kept two idle buffers of each size up to 512 MiB while RAM ran out:
they are now let go when Windows signals low memory or less RAM is free than they hold
(`trim_pools_under_pressure`, as jaxe's `residency.rs`).

Which path texture uploads take (the 5-second "by path" line): in the menus **all** of them on the
CPU, 2.6-2.8 GiB per 5 s (the background video, rewritten each frame), because the textures are in
lazy-pool memory, which the GPU path leaves out (`gpu_sees`: the lazy copy of a page is refreshed at
the *next* upkeep after a change is found). At the world's load ~1 GiB per 5 s on the CPU because
the memory is "not mapped": with window parts, an allocation's part is opened only when GPU work
names it. So the GPU path (a compute program reads title memory and detiles) is nearly unused.
Step 3 below is the fix for both: refresh the lazy copies of a texture's pages in the same upkeep
before its upload, and open (or read through a short-lived part of) the memory of a texture about to
be uploaded.

**Lazy-pool tiles hold textures twice.** Every page the title maps for the GPU in its physical pool
gets a tile in video memory (the raw bytes, for programs that read memory through the page table),
and a texture in those pages also gets its detiled host copy. At the world's end (run 0749) lazy
tiles were 2.9 GiB. Candidate: give tiles only to pages some GPU work reads raw, not to pages that
only texture copies read (needs a way to know; a fault record like Victory's page directory would
say which pages programs touch). Knowing it needs the programs' memory prelude to record a read of
a page with no tile (as the binding misses are recorded and read back): a change of every program,
so a full recompile: **the user's decision** (rule: no mass recompiles without asking).

## The steps, in order

1. **Windows over parts of title allocations** (done as a prototype, 0acae6a,
   `AMERICAS_WINDOW_PARTS=1`, off by default). `OpenExistingHeapFromAddress` locks every page of a
   whole allocation into RAM (VMMap, run 0402: the 2.15 GB and 1.14 GB allocations 100 % locked,
   3.3 GB); `ID3D12Device13::OpenExistingHeapFromAddress1` opens 64 MiB parts. Run 0640: windows
   1.2-1.6 GiB instead of 4.3, 6.3 GiB RAM free in the menus instead of 2.8. To do before it is the
   default: confirm the picture is the same with it off (run 0701 is that baseline), and handle
   shaders that follow raw pointers into parts not opened (they read nothing): a fault record like
   Victory's page directory, or open the parts a list's pointers name.
2. **Mip levels on demand** (VRAM, about 2-3 GiB). Our texture copies have every level; the title
   places a texture's whole chain but holds only the small levels, the larger levels' memory
   unmapped or holding the next texture (jaxe's `tiles.rs`: 2.2-3.0 GB of 4.3-5.5 GB of copies were
   levels not held). The title does **not** mark it in the T#: the census (run 0649) found 0
   textures with a MIN_LOD clamp. So: a reserved texture (`CreateReservedResource`), tiles mapped
   only for the levels whose title memory is mapped and lies before the next texture's start; the
   view from the first held level (ResourceMinLODClamp), made again when more levels arrive.
3. **The GPU reads texture bytes from title memory directly** (CPU time, upload RAM). **Done for
   lazy-pool memory (2026-12-03, default; `AMERICAS_LAZY_GPU_UPLOADS=0` turns it off):** a texture
   whose pages the page table maps to lazy-pool copies with tiles gets its copies' stale pages
   copied into the upkeep's list first (`lazy_copies_for_upload`, `record_lazy_for_uploads`; every
   page when only a checksum saw the change), then the GPU path detiles it. Before, these were read
   and detiled on the CPU, and their pages copied again at the next upkeep: the bytes crossed the
   CPU twice. Run 1203-0836: the menus' 2.0-2.7 GiB per 5 s all on the GPU; 1,988 frames by 130,000
   requests instead of 1,623 (run 0832, same script). Left on the CPU: "not mapped" textures
   (window parts open memory only for GPU work; opening a part for an upload would lock its RAM:
   the next thing to try is a short-lived part, released after the upload's fence). Today our
   CPU copies each texture's bytes into an upload buffer, then a compute shader detiles it (runs
   churn 5-32 GiB of upload buffers). A window over just the texture's pages lets the detiling
   shader read title memory itself; the write watch still decides when (the GPU copy goes where the
   CPU copy is made today, ordered after the title's write).
4. **GPU-only data placed in VRAM at load time** (removes a whole copy). When DirectStorage loads
   data only the GPU reads into title memory, write it (detiled) into VRAM at the load and let the
   RAM pages go (MEM_RESET). First measure which pages the CPU ever touches after a load (a texture
   streamer may read headers).
5. **Release the RAM under render targets.** The title's memory under its ~1,180 targets
   (3.9 GiB) is never needed on our side (the content is in the host targets). Never lock it (step
   1), and mark it `VirtualAlloc(MEM_RESET)` so Windows drops the pages without writing them out; a
   CPU read gets stale bytes, as it does now.
6. **BCPack decoding on the GPU, or cached** (CPU time), only if profiling shows the CPU decode
   matters (SDK DirectStorage pages first: the console decodes in hardware).

Not worth it: a precomputed PC-layout copy of all textures (100+ GB of disk, a matching problem
when the title streams bytes, nothing for textures the game makes; detiling is cheap on the GPU).
Not useful: aliasing host render targets like the title's (run 0402: 3.9 GiB summed, 3.8 GiB
covered: the title does not overlap them).

## The GPU losses at the world (separate cause)

Runs 0349, 0402 and 0640 lost the device on the same draw position (about draw 152-170 of a
217-operation list), fence stalled 9-22 s, DRED page faults inside a pipeline. The draw's pixel
program `15de80d56a1bfe0304b38924f04380d58309fe0360782094` is huge (710 KiB HLSL, nesting 26,
213 KiB DXIL; the driver took 26 s to compile it) and has data-driven loops over a list in title
memory (exit when an entry's value is <= 0), guarded at 4,194,304 passes per thread: over a screen
of pixels that is a hang. To do: compare that loop's translation with the console code, and find
what list it reads and whether its data is stale or missing. A lower guard for pixel programs is a
translator change (a recompile of all programs): ask the user first.

## References read

- jaxe (`ref\jaxe-main\crates\jaxe-gpu\src`): `inplace.rs` (what opening title memory locks,
  `OpenExistingHeapFromAddress1`, `OpenExistingHeapFromFileMapping` locks nothing but refuses
  SEC_RESERVE sections), `shadow.rs` (host copies only of buffers draws use, refreshed by page),
  `tiles.rs` (levels on demand), `residency.rs` (trims upload storage under RAM pressure).
- Victory (`ref\Xiaohu-Victory-Nvidia-v1.9.14`, `ref\victory-nvidia-8gb-main`): levels on demand,
  texture budget at 80-90 % of the card's, a page directory with faults read back each frame
  (`memory.rs`); they ask for 32 GB of RAM and run in 6.6-7.6 GB of VRAM.

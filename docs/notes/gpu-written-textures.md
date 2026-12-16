# Textures the GPU writes and the title's CPU reads (2026-12-15)

## The problem

The sea has no water near the shore, and a boat falls to the seabed. Frozen frame 3596 shows
distant water, and no draw is skipped. The title's CPU reads what its GPU wrote into some textures:
- the water's height fields and query targets, which give the CPU the surface the boat floats on;
- the ocean region maps;
- the exposure targets, the trail map's byte grids and the 1k block, which it Maps to read.

Here the GPU writes our host texture (the PC copy on the card), and the texture's title memory
keeps whatever it held before. The CPU reads zeros and finds no water.

## The sources

- **GDK** (graphics-memory-overview.md): one address space for the CPU and GPU. A texture is its
  memory; what the GPU writes there is what the CPU reads, once the title's fence says the work
  ran.
- **vodka** (crates/larp-gpu/src/copyback.rs, copyback/buffers.rs, read in full):
  - Every one of these textures is one level in the console's plain (linear) layout. Its rows are
    aligned to 256 bytes, as a copy's rows into a buffer are.
  - vodka copies each one into a readback buffer behind every submission that wrote it. It then
    points the title at that buffer: it replaces the water functions and answers read Maps with
    the buffer's address.
  - A read never waits. The title's own rule keeps a reader off a copy that has not run: a ring
    slot is read two ticks after its write, a Mapped target a frame later.
  - The title sees its submissions as run only once the copies behind them have run.
- **The standard PC way** (user, 2026-12-15: "Yeah just do it like that then"): the GPU copies the
  texture to memory the CPU reads, behind the work that wrote it, with no stall.

## The design

One address, as on the console: the copy lands in the texture's own title memory. No title
function is replaced, and no pointer is redirected.

- **Which textures.** A host texture of a GPU-written console resource whose console layout is
  linear (swizzle mode 0, layout.h `swizzle_mode_of`). On the console the GPU's own textures are
  swizzled; linear is chosen for what the CPU reads. Noted when its host texture is made
  (host_resources.cpp), forgotten with it, and all forgotten at a reattach.
- **When.** Behind each title submission, in one host list of ours after the title's lists, in the
  same ExecuteCommandLists on the one host queue. The title's value writes (its fences) land only
  once that whole submission has run (submit_pieces: value_writer at `done`). Copied are:
  - the noted textures that the submission's lists moved into a write state (host_use: render
    target, depth write, unordered access, copy or resolve destination); and
  - the noted textures that allow unordered access, whenever the submission runs shaders. Lifted
    programs write through the heaps, which the lists do not follow (list.cpp `states_to_common`).
- **How.** D3D12's CopyTextureRegion, from each subresource into a placed footprint over the
  texture's title memory (gpu_memory.h `host_buffer_at`: a window of its allocation or of the
  committed pool, both the title's RAM). The footprint's row pitch is the console's linear pitch,
  a multiple of 256 as D3D12 requires, so the bytes land exactly where the console keeps them.
  The texture goes to COPY_SOURCE and back to COMMON around the copies. Not copied, and counted
  for each reason:
  - a subresource whose bytes in a row differ from the console's (a host format of another size);
  - an offset that is not a multiple of 512 (D3D12's footprint placement);
  - memory with no host buffer.
- **Changes to title memory.** The copy changes title memory as a texel copy does: textures made
  from that memory are marked (notify_title_write, live), and lazy-pool copies are marked as
  written by the GPU (lazy_pool_gpu_wrote).

## Run copy-back-controls (2026-12-15): what was measured

- **Water physics:** boats float again (the user: "the physics work"); before, they sank to the
  seabed. The water is still not drawn near the shore, which is a separate cause: frozen frame 6404
  shows the sea ending at a straight edge in front of the boat.
- **The textures:** 109 linear GPU-written textures, all one level, from 4 KiB to 2 MiB.
  - Most are 256x256 and 64x64 targets; there are also 4096x64 and 2048x128 ones, and one
    32x32x36 array.
  - Nearly all allow both render-target and unordered access (flags 0x300005).
  - 105 are in an allocation's own pages (RAM), 2 in the lazy pool.
  - Nothing was refused (row size, placement, memory, shape).
- **The title's read Maps:** 5,640 by frame 6000, all of linear textures, never a swizzled one.
- **The cost:** every texture that shaders may write was copied behind every submission. That
  was 2.6 million copies by frame 6000, 551.6 GiB (about 22 MiB a submission, 4 submissions a
  frame), most of it for textures the CPU never reads.

**Only what the CPU reads: a first try that failed (run copy-back-cpu-reads).** After a texture's
first copy, its title pages were made no-access so the CPU's first touch would fault. Two things
went wrong:
- No touch was ever seen (54 watched, 0 touched, despite 24 read Maps): the CPU reads these
  textures through the pager's window A, not at the GPU's address in window B.
- D3D12 opens title memory for the GPU only when all of its pages are read-write: 4,646 copies
  found no buffer, and the GPU lost memory next to the watched textures.

The run was stopped and the watch removed.

**What is built: the title says which ones.** Every CPU view of a texture's memory comes from
`tex_cpu_address_of_q(memory, resource)` (+0x4fd2940; named in vodka apps/larp copyback.rs and
read again in our disassembly). It is `sub rsp, 28h; call` (the GPU address), then the move from
window B into window A through the pager's globals at +0x9e1dac8/+0x9e1dad0. A title hook
(title_hooks.cpp) marks the resource on each call, as does a read Unmap. The marks are kept by
console resource: the title takes a water target's address when it makes it, before its first
use makes the host texture. Only linear GPU-written textures that are marked are copied. The copy
lands at the GPU's address, window B, which shows the same physical pages as window A.

**Copies only behind the submissions that write them (2026-12-16).** Run play (frames 1,800 to
13,500) made about 400 copies a frame, about 80 MiB, flat through the run: the 54 textures the
CPU reads, all allowing unordered access, copied behind every submission, since every submission
runs shaders. (Not the cause of that run's fall from 20-27 to 4-9 frames a second: the copies
stayed flat while it fell.) Lifted programs write textures only through UAV slots of the host
heaps, and every bind's tables are walked by native_make_tables, which knows each slot's view.
So each bind notes the textures its UAV slots hold (the view's resource, kept by view number when
the bindings make a texture's UAV) among the list's written textures, as host_use notes targets.
Where a bind cannot tell, its piece is marked unknown and that submission copies as before: a
UAV slot not made yet (left to the maker or the scan before the submission), an unbounded UAV
range, a directly indexed resource heap. The report counts the binds each way.

Run play-fixes (1216-0045) showed that fallback took every submission: binds told 1,094,894,
not told 2,819,892 (the title's root signatures index the resource heap directly), and 6,908 of
6,925 submissions copied in full (80 GiB). So an untold bind no longer means every texture: a
shader writes a texture only through a host slot made as a UAV from that texture's UAV view
(scan_type makes directly indexed texture slots as SRVs unless a table made them UAVs), and every
slot is made before the copies are recorded (native_make_written). Behind a submission with an
untold bind, a kept texture shaders may write is copied when one of its UAV views sits in a live
slot made as a UAV now (native_view_in_uav_slot, over the users list of the view). The report
counts those copied and those left.

## What the run must show (measured, not assumed)

- Linear GPU-written textures: how many, their bytes, their flags, and where their memory lies:
  - window or committed pool (RAM: the CPU sees the copy);
  - a lazy-pool page with a card tile (the copy lands on the card, so the CPU does not see it);
  - nothing the GPU reaches.
- Copies per frame and their bytes; submissions with copies.
- Read Maps of GPU-written textures that are not linear (the CPU reads a layout we do not copy).
- The picture: water near the shore and boats that float (frame lab at the harbour).

## Not chosen

- **Rendering straight into title memory** (row-major cross-adapter textures over the windows):
  it would need no copy, but every pixel of every pass would be written and read over PCIe, the
  formats and flags are limited, and it only works on window pages.
- **vodka's pointer redirection**: it needs hooks in the title's water functions and its
  texture-lock path, and it gives two addresses for one texture. Landing at the texture's own
  address serves every reader, including those we have not found.

## The near water (run lab-snapshot2, 2026-12-15): what the lab showed

- The user: the water near the player "sometimes spawns ... and other times don't, like it
  flicker". Frozen frame 4749 has none; its replay draws the frame the same way (no water). So
  the commands are the same each time; what changes is data the frame reads.
- The frame's water chain (names from `cache\shaders\xdump\summary.tsv`, commands numbered as in
  `logs\lab\commands.txt`): CS_ClearWaterPatches (19532), CS_GenerateWaterPatchWritingJobs_
  WithLODStitching (19538, 628 groups), CS_ExecuteWaterPatchWritingJobs_WithLODStitching
  (19549, indirect), CS_ClearWaterPatches (19550), CS_CullWaterPatchesUsingCalmingInfo (19559,
  indirect), then PS_RasterizeWaterIndirectHW_MeshBased_NoOffset (7 draws, 19576-19594) and
  PS_RasterizeWaterIndirectHW_DepthOffset (indirect, 19601) into targets #2b4c (f57), #1d2c
  (f34) and depth #298c. Every Barrier with a count is a full UAV barrier on the host, so the
  chain has no missing barrier.
- The frame as the title ran it left #2b4c covering the whole sea up to the boat (92.6% of
  pixels), and no other command of the frame binds #2b4c as a target (only 19569): the water
  surface is rasterized near the shore, and the gap comes later (the water's
  resolve: CS_Classification_Water, CS_Tiling_Generate_Water, CS_ResolveGBuffer_Water,
  PS_ResolveWaterSurface, the upscale and temporal resolves). Next: stats of the water resolve's
  targets at their commands, in one capture.
- vodka keeps CS_CullWaterPatchesUsingCalmingInfo in its list of programs whose idle lanes read
  LDS (`crates/larp-shader/src/emit/by_hash/idle_lds_reads.rs`): a fault of its translator's
  flattened form; our lift keeps the console's branches.
- A start snapshot for the lab (what shaders may write copied at the capture and put back before
  each replay) was built and removed. The title's CPU threads keep running in the lab, and the
  buffer views reach CPU data: many V#s give the most records a count holds, and the host buffer
  under them is a window over a whole pool of title memory. Putting the snapshot back rolled the
  CPU's objects back: the title crashed at +0x4da9515 (an object found by an index it keeps,
  through 0x4da95c0, came back null) right after the restore, twice (runs lab-water, lab-water2;
  never in a lab session without it). Title memory is never written back while the title runs.
- Instead the lab's `taps <k,...> <texts>`: one replay of the whole frame, with the targets
  copied right after each command named, so the steps of a pass are read from the first replay
  (the reliable one) and none follows it.

## The near water's last step (run lab-taps, frame 3183; read offline, 2026-12-15)

- Replays are not used for it: in run lab-taps even the first replay hung the GPU early in the
  frame (list 59, PS_DeferredTextured's indirect mesh draw), long before the first tap.
- From dump-live (the frame as the title drew it): the water surface (#2ac8, PS_ResolveWaterSurface)
  and the water's lit colour (#7da4, R11G11B10) cover the sea up to the boat; the scene colour
  (#db8c) shows the seabed there. The water reaches the scene colour in the four water surface
  draws PS_ResolveDeferred_0..3 (vertex program VS_WaterResolveTiled_Variant, container
  a9311ec3...; vodka's code.rs names them so).
- The vertex program (our lift, read with dxc -dumpbin): vertex v, block v / 6 over 128x128
  screen blocks, ceil(width / 128) to a row; the corners from bits 1 and 0 of v (+2 for places
  3..5), as vodka describes the console's (two triangles cover the block). A block is drawn only
  if its bit is set in t341 (texel (bx >> 3, by >> 2), bit (by & 3) * 8 + (bx & 7)) and its bits
  in t343 and t344 equal the cbuffer's words 1 and 2; else every vertex is -1 (culled).
- So which blocks get water is decided by those three bit masks, written by CS_Classification_Water
  (atomic ORs; our lift is not bit-identical to the console compile: different from dword 7 of
  2240, as most lifted programs). Next: read the masks and the cbuffer as the title's own frames
  had them, without a replay (AMERICAS_DESCRIBE_DRAWS on the vertex program's marker: the GPU-side
  copies of what the described draws read), at a frame without the near water.

# Ray tracing on the host's DXR (design, 2026-12-10)

The interior is dark because the title's indirect light is ray traced and nothing on the PC traces
it (series-s-picture.md, run 97): 12 trace programs and the 52 programs of the console's structure
builder are not lifted. ref\larp-main's FAQ says the same of its build without host ray tracing:
"dark indirect lighting". The title's settings turn its ray-traced effects off; this lighting is
not one of them.

## Sources

- GDK `rt-standalone.md`: the title's ray queries are the XDXRStandaloneTraverse headers, whose
  `XboxRayQuery` "mirrors the RayQuery object from DXR 1.1", "nearly 1:1"; the walk of the
  console's own structure format is inlined into each program (`image_bvh*_intersect_ray` and
  loads of nodes by address).
- GDK `rt-xdxr.md`, `rt-bvhbuilders.md`: structures come from the builder: offline-built bottom
  levels loaded dehydrated and rehydrated on the GPU, top levels built at run time, batched.
- GDK reference: `D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2` (D3D12's
  48-byte build description, then the post-build count at +48 and pointer at +56, the XDXR stream
  description at +64: 80 bytes), `RehydrateRaytracingAccelerationStructureBatchedX` (D3D12's
  48-byte descriptions; "each description must match the original inputs used when building
  the acceleration structure offline"; no scratch; in place).
- The title imports from `XboxBvhBuilder.dll` (game_scarlett_master.exe's import table, read
  2026-12-10): the constructor `XboxBvhBuilder(ID3D12Device11*, bool)`, the destructor,
  `BuildRaytracingAccelerationStructureBatched2X(list, count, descs)`,
  `CopyRaytracingAccelerationStructure(list, dest, source, mode)`,
  `GetRaytracingAccelerationStructurePrebuildInfo(inputs, stream, info)`,
  `RehydrateRaytracingAccelerationStructureBatched2X(list, count, descs, const UINT64*)`,
  `Set64BitMortonCodes(bool)`. The DLL's other five exports are not imported.
- ref\larp-main (`crates\larp-gpu\src\bvh.rs`, `rt.rs`, `crates\larp-shader\src\emit\sites.rs`):
  the same approach on its translator: the DLL's calls hooked at the title's imports and answered
  with host DXR structures; each inlined walk replaced by a host ray query. Its findings used here,
  each to be checked on our runs: the console's packed index format 53 and quantised vertex
  format 16 (decoded to R16_UINT and R32G32B32_FLOAT by passes of its own); the stride's bit 15
  swapping corners 0 and 2 of a packed triangle; a geometry's transform written by the title
  only where it makes the record (read at the call); instance flags' byte holding 0xC0, which is
  no D3D12 flag; the title's compacted-size readback a CopyBufferRegion of 8 bytes; the stream
  description null at every prebuild.
- Run 99 (census): the title makes 5 views of structures in all, each once, with
  CreateShaderResourceView (Location = a title address: 0xa18808800, 0x9dc579200, 0x9dc866200,
  0x9dca06600, 0x9dca17a00). Its top levels are rebuilt in place at fixed addresses.
- This PC: RX 9060 XT (RDNA4), DXR tier 1.1 and up: traversal on its ray-tracing hardware.

## Why the host's DXR and not the console's structures

The other way (my message to the lift worker of 2026-12-09) ran the 52 builder programs lifted
and walked the console's nodes in the lifted programs: every program reading title memory by
address through 512 MiB windows over the mirror, every page they read given a tile, and the node
test done in shader arithmetic. With the host's DXR, none of that exists: no builder programs, no
console node format, no reads by address, no windows; the builds are the driver's and the
traversal the card's. The console's walk is the XboxRayQuery API compiled for its hardware; its
PC form is RayQuery.

## The two halves

**Lift (the lift worker, message 2026-12-10).** In the 64 trace programs' PC form, the kind-16
resource is a `RaytracingAccelerationStructure` at the register and space its console record
gives, and each walk is a RayQuery: TraceRayInline at the walk's entry with the ray, flags, mask
and t min the walk reads; the values the code after it reads given by the query's getters
(committed status, t, barycentrics, hit kind, instance id, index and contribution, geometry and
primitive index); a walk with an any-hit body a Proceed loop around the body. The 52 builder
programs are not lifted. The console form is unchanged.

**Runtime (mine).**

1. **The builder's imports served** (`src/runtime/hle/bvh_builder.cpp`, beside fidelityfx.cpp).
   The constructor keeps the device; the destructor and `Set64BitMortonCodes` do nothing the host
   needs (no Morton codes in a host build).
2. **Prebuild.** The 24-byte D3D12 inputs and the 56-byte geometry descriptions in host form:
   formats 53 and 16 as what their decodes give, other formats as given; the host device's sizes
   are the answer, so every size the title holds for a structure and its scratch is the host's.
   Inputs the host does not build (procedural, a format it does not take, an array of pointers)
   are answered 0, the title's own word for no structure. A scratch of 0 for a structure with a
   result is answered 256 (the title takes 0 as no structure too).
3. **Structures in host buffers, named by the title's address.** A build, rehydrate or copy
   names its destination by a title address; the host structure for it lies in our buffers
   (D3D12 wants a structure in a buffer made in the acceleration-structure state, which no title
   memory is). Ranges on 256 bytes in slabs, a large one in a buffer of its own; an update or a
   build that fits is in place. Its title range is [dest, dest + the size the title was told);
   the title's live ranges do not meet (it allocates by those sizes), so a structure placed over
   another's start ends that one, as does the title unmapping the memory at its name
   (gpu_memory's page table) and a reattach. Bytes alive go in the memory line: whether
   structures outlive their title memory is measured, not assumed.
4. **Build inputs.** Vertex, index and instance buffers are title memory: their host GPU
   addresses come from gpu_memory (host_buffer_at: a window, the committed pool, the mirror),
   and their bytes are current on the GPU as for any view. Formats 53 and 16 are decoded by two
   passes of ours into a buffer of the call. Transforms are read at the call into the list's
   upload memory.
5. **Instances.** A top level's instance descriptions name bottom levels by title address, and
   the title may write them on the GPU. A pass of ours rewrites each into a buffer of the call:
   the bottom level's host address from a table of (title, host) pairs sorted by title address
   (binary search), the flags byte cut to D3D12's four, an instance naming no host structure
   given mask 0 (it keeps its place, so instance indices do not move), counted.
6. **Compacted sizes.** A build whose post-build descriptions ask for the compacted size writes
   it (EmitRaytracingAccelerationStructurePostbuildInfo, at the build) to the title's destination
   through its host address, so the title's own copy of it reads the host's size. A compacting
   copy compacts the host structure; a clone clones it.
7. **Views.** A view of a structure (CreateShaderResourceView, dimension 11) at a title address
   is a host view of the host top level named there, or of an empty top level of ours until the
   first build there has run on the GPU (D3D12 traces only a built structure). The slots that
   show each address are kept; the first build there, or a move to another buffer, makes them
   again once its submission has run. Root views of a structure (if the lifted programs have
   them) bind the same address.
8. **What goes.** With the builder's calls served, its programs are never dispatched: the
   builder detection and its all-or-none gate (pipeline.cpp `builder_pipeline`, list.cpp
   `builder_runs`, `AMERICAS_BVH_BUILDER`) and the census of its root arguments go.
9. **Reattach.** Structures are GPU memory and go with a lost device. Top levels are built every
   frame; bottom levels are rehydrated once, at stream-in: each rehydrate's inputs are kept with
   its structure and built again after a reattach.

## Open (asked of the lift worker, 2026-12-10)

- Which header variants the walks are (ShortStack, HT; inline any-hit or not).
- Whether any program reads a hit triangle's positions (`XDXR_Get*HitTriangleVertexPositions`):
  DXR has no getter for them, and the runtime would keep a copy of each bottom level's
  positions (ref\larp-main keeps one).
- Each program's register and space of its structure, and whether it is in a table or a root
  view.

## Measures

- Picture: the interior's light against run 97's dark frames (frame 2000, same place).
- Counts each 5 s: builds, rehydrates, copies, refusals by reason, instances with no host
  structure, structures alive and their bytes, views shown host or empty.
- Cost: GPU time of the builds (AMERICAS_GPU_TIMING), against the frame.

## Built (2026-12-10)

- **The builder's imports.** `hle/bvh_builder.cpp` serves the seven, mangled names checked
  against the title's import table. The DLL is never loaded, so its 52 programs are never made.
- **The functions** are in `d3d12x/ray_tracing.cpp`.
- **Locks.** The runtime's lock is never held while recording into a title list or waiting on
  the GPU:
  - record_host_step can bind the list's tables under the native heaps' locks, and those call
    rt_structure_view under theirs;
  - the empty structures are built under a lock of their own.
- **Places.** Leases on 256 bytes in 32 MiB slabs; a structure over 8 MiB gets its own buffer.
- **Compacted sizes.** A lease owns its 8-byte compacted-size slot until the lease goes, after
  every list that may write the slot. The slot is zeroed when taken and at each build; 0 means
  the copy takes the full size.
- **Views.** Through a Structure record (views.cpp, kind 7). Native heaps make them
  (make_slot), and the scan before each submission makes again the slots rt_take_remade names.
- **What went.** The builder gate, its census and `AMERICAS_BVH_BUILDER` (HANDOFF section 2), and
  the ambient stand-in. The stand-in sat on the translated dispatch path, which the lifted runtime
  never reaches (no "ambient" line in run 101's log).

## Run 103 (2026-12-10 06:42, the first host builds)

- **Counts by frame 1934.**
  - Calls: prebuild 7,723, build 2,036, rehydrate 177, copy 490.
  - Built: 2,400 bottom levels and 1,884 top levels; 1,654 updates, but 17,150 updates built
    whole.
  - Refused: 22,295 descriptions not readable.
  - Instances: 489,160 of 1,070,339 named no host structure.
  - Views: 13,194 of host structures.
- **Speed.** 0.5-1.3 frames a second in the world (run 101: about 7).
- **Device hang** after frame 1934 (0x887a0006), DRED off.
- **The picture is unchanged.** The 12 trace programs are not lifted yet (`no lifted program`),
  so nothing traces the structures.
- **Updates of compacted structures.** The title updates its compacted structures in place.
  D3D12 gives an update's output the input's memory, so an update needs its source's bytes, not
  the prebuild's full size (ref\larp-main rt.rs `built` says the same). We asked for the full
  size: each update was built whole at a new place, and its range taken as the full size ended
  the neighbours the title packs after a compacted structure. Fixed for run 104: in place at the
  source's size, the range kept.
- **Descriptions naming no structure** (destination 0) are skipped, as the reference skips them,
  and counted. They are no longer refusals.
- **Refusals** now say what was not readable and where (run 104).

## Run 104 (2026-12-10 06:59, updates in place, refusals with detail)

- **No loss by frame 1800 with DRED on.** Run 103's hang did not come back.
- **Counts by frame 1616.**
  - Built: 856 bottom levels and 592 top levels, 432 updates, 1,494 updates built whole.
  - Refused: 5,881 descriptions not readable, 215 copies of no host structure.
  - Instances: 52,136 of 228,090 named no host structure.
  - Views: 0 of host structures, 321 empty, 1 made again.
- **Why descriptions were not readable.** Every refusal named the packed indices of a streamed
  mesh (0x7482ff400, 0x6e781d200, ...). The title maps streamed pages for its GPU only
  (map_gpu_pages, queue slot 31). The CPU has no memory at those addresses: the bytes are on the
  pages the GPU's mapping placed. packed_bytes read the header and block records at the address
  itself. ref\larp-main does the same as us here, in its own terms: bvh.rs `packed_indices`
  reads a piece's system copy (`crate::pieces::readable`). The GPU side was already right:
  host_gpu_address shows those pages through the mirror.
- **Fixed for run 105.** The packed indices' header and records, and the transforms, are read as
  the GPU sees them (`read_gpu`, through gpu_bytes_at, as copies and texture uploads read).
  The title's descriptions, which are CPU memory, are still read at their addresses.
- **Follow-on counts.** "Updates built whole: no structure there" and "a copy of no host
  structure" both follow from refused first builds.
- **Views never showed a host structure.** A view is made once, when the scan first makes its
  slot. It is made again when its top level turns ready (the build's ticket comes back), but
  only one slot was made again. Run 105 logs, for the first 8 empty views, what lies at the
  view's address: nothing, a bottom level, or a top level whose build has not run.

## Runs 118-122 (2026-12-10 afternoon): structure slots holding buffer views

- **The loss.** With the 7 trace programs lifted (13:28), runs 118 and 120-122 lost the device in
  them (686180d5 CS_IrradianceCache_ShadowTrace_WithFar, e8f580d5 CS_RTDistantShadowTrace32_Tiled):
  page faults at addresses that come from nothing the runtime gave out.
- **Cause (run 122's describe).** 686180d5's table at slot 825134 holds t355 and t356 at entries 4
  and 3. The lifted program declares them as RaytracingAccelerationStructure (PSV0 kind 16). The
  title wrote buffer views there: 0x58f412840 (64 bytes) and 0x58f412ac0 (128 bytes), stride 64,
  each record a 3x4 matrix and four words. The host made them as buffer SRVs, and the driver
  walked a buffer SRV as a BVH.
- **What the console does with them** (the console ISA, xdump 3b6920fe...). It loads the entry's
  V#, takes `base & 0xFFFFFF00` and the high byte (40 bits, 256-aligned), and reads the root
  pointer at +48. So the console treats any descriptor's base address, rounded down to
  256 bytes, as the structure. Here that is 0x58f412800 and 0x58f412a00.
- **Fix (run 123).** The runtime reads each lifted program's PSV0 (`mark_structures`,
  root_signature.cpp). A table register of kind 16 gets a range of its own, marked `structure`.
  Native heaps make its slots as views of a structure (range type `kRangeStructure`) whatever the
  title wrote there:
  - a structure record's address, a buffer view's address, or a title V#'s base, rounded down
    as the console does;
  - the host top level built at that address, else the empty one;
  - with no host ray tracing, D3D12's null structure (Location 0).

  The scan keeps such a slot a structure, and rt_take_remade makes it again when its place
  changes. Records of structures in plain SRV ranges are no longer made as structures.
- **Still open.** Whether host top levels are built at 0x58f412800 / 0x58f412a00 (the log's "a
  view of X shows the empty top level" lines tell).

## Hit-triangle positions (design, 2026-12-10 evening)

aa1380d5 (CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_WithFar) reads the committed
triangle's three object-space positions. The console walk reads them from its own leaf nodes;
DXR 1.1 has no getter. The lift worker lifts the read to buffers of ours.

- **Why not one buffer per top level** (the layout agreed at 16:20). Each top-level build would
  have to copy the positions of every bottom level it names (hundreds, every frame). Positions
  belong to bottom levels, which are built once and refitted in place.
- **The layout.**
  - t0 space 2: one ByteAddressBuffer for the run, the positions arena. Each bottom level
    holds a range of it: its geometry table (a uint per geometry, the absolute byte offset of
    that geometry's positions), then per geometry, per primitive, three float3 (36 bytes). The
    vertices are the build input's v0, v1, v2 in index order, after the geometry's Transform3x4
    (the space the bottom level is built in).
  - t1 space 2, t2 space 2: one per structure register of the program, in register order (t355,
    t356). A uint at InstanceIndex * 4 is the absolute offset of that instance's bottom level's
    geometry table in t0; 0xFFFFFFFF means none (no positions: reads 0).
  - The lifted read: `t0.Load3(t0.Load(tN.Load(InstanceIndex*4) + GeometryIndex*4) +
    PrimitiveIndex*36 + 12*v)`.
- **Writing it.**
  - Bottom level (build, rehydrate, update): a pass after the decode passes de-indexes each
    geometry (its decoded or title vertex and index buffers, the transform applied) into the
    bottom level's range. An update writes the range again (refitted peds and vehicles move
    their vertices).
  - Top level: the instances pass, which already finds each instance's bottom level in the
    sorted table, also writes the bottom level's geometry-table offset into the top level's
    instance table (a buffer per top-level place, beside its lease).
- **The arena.** Ranges on 256 bytes, let go with their bottom level (after the lists that may
  read them). It grows by a new buffer with the old ranges copied; uint offsets bound it at
  4 GiB, D3D12's limit for a raw view's addressing, not ours.
- **Binding.** The program's PSV0 lists t0-t2 space 2 (kind 11, raw). mark_structures appends
  root SRVs for them to the merged root signature. bind_lifted sets t0 to the arena and each tN
  to the instance table of the top level that its structure register's slot shows (the slot's
  words, read as make_slot reads them), or to a one-entry table of 0xFFFFFFFF.
- **Measures.** The arena's bytes and ranges, the passes' GPU time, and aa1380d5 running (the
  dispatches skipped for want of a root signature go to zero).

### Built (2026-12-10 evening, run 128 first)

- **The arena** (`ray_tracing.cpp`, Arena): one reserved buffer of 4 GiB (uint offsets), tiles
  from 64 MiB video-memory heaps mapped on the host queue (every console queue submits there) as
  ranges reach them, before the list that writes them is submitted. Mapped tiles stay mapped; a
  range let go (after the lists begun until then: `let_go`) is taken again. The last tile is never
  given out: the lifted read's none (offset 0xFFFFFFF0) lies in it and reads 0.
- **Ranges**: a structure holds one (Structure::positions). A rebuild or update at its place keeps
  it while it is big enough and no copy shares it (`range_for`); a clone or compaction shares its
  source's.
- **The triangles pass** (kPassesHlsl `triangles`): one dispatch per geometry after the decode
  passes, from the buffers the build reads (decoded packed indices and quantised positions
  included), every vertex format D3D12's builds take, the transform from root constants. Thread 0
  writes the geometry's entry of the geometry table.
- **Instance tables**: the instances pass looks up a 24-byte table (title address, host address,
  geometry-table offset) and writes each instance's offset into the top level's range;
  0xFFFFFFFF for an instance naming no host bottom level or one without positions.
- **Binding**: mark_structures turns PSV0 raw SRVs in space 2 that the program's .rs does not hold
  into `RootSignatureDesc::positions`. merge_lifted appends them after every slot. bind_lifted
  sets t0 to the arena and tN to `rt_positions_table` of the structure that the program's
  structure slot names (`native_structure_at`: the title descriptor read as make_slot reads it).
  The instance table of no top level (the empty one, or one whose build has not run while its view may still show its earlier place) is an upload buffer of 0xFF with an entry for every instance index D3D12 allows (2^24, 64 MiB): the read is a root view without bounds (run 176: a fault at 0x50068000 in 70c880d5 with 64 KiB).
- **States**: the arena stays in COMMON. Writes are root UAVs in host steps, followed by the
  steps' null UAV barriers, as the title's own memory is used.
- **Measures**: the frame summary's ray-tracing line gives the arena's bytes, ranges and mapped
  bytes.

## The 8e3480d5 GPU hang (runs 140-161, 2026-12-10 evening)

Lab at storage 163000, the hang an ExecuteIndirect (type 2) of program 8e3480d5 (container
fb8e97e04c1641582b2bd1daf1c5bdf1, nine ray walks). Bisected with `AM_CUT` variants of the lift
(a lab switch in Module::finish, kept as `C:\Project Americas\build\am_cut.patch` over the
worker's lifter at c5208cb, built in `build\cut`; `prefix:<k>` returns from RPO block k on, `zero:<reg>` makes a register's raw loads read 0,
`heap:<n>` / `heap0` points every heap handle at slot n, `drop:<op>`), each run fresh:

- Blocks up to 327 clean, 333 hangs: 327-332 are the ninth walk's any-hit body.
- RGA (gfx1200) of the hanging variants: no loops left (p333 with heap0 and no traces), so a load
  that never returns, not a loop. The driver drops block 1896 (dead in the cut): what is left over
  p327 is four bounds-checked loads, t340+4, t341+48, t347+20, t347+48.
- Ruled out by runs: GBV (silent), the data (GPU copy equals the CPU's), overlapping window parts
  (`AMERICAS_WINDOW_PARTS=0`), t347's placed buffer (a shadow instead), texture slots read as
  buffers (every heap handle on a buffer slot), t358/t7/t64.
- `zero:341` alone runs clean (1000 frames past the capture). t341's index is
  `CommittedInstanceIndex & 32767`.

Cause (a lift defect, sent to the lift worker): the PC form calls the Committed* hit getters
(instance, geometry and primitive index, contribution, barycentrics, front face) as soon as
Proceed returns false and selects on CommittedStatus afterwards. The DXR spec (Raytracing.html,
"RayQuery intrinsics", second table): with COMMITTED_NOTHING only RayFlags, WorldRayOrigin,
WorldRayDirection, RayTMin and CommittedRayT are valid; "Calling unsupported methods is invalid
and produces undefined results." AMD's CommittedInstanceIndex reads the instance node through the
no-hit pointer: the load never returns (DEVICE_HUNG, no DRED page fault). Wanted: the hit getters
only where CommittedStatus says a hit (triangle-only ones under COMMITTED_TRIANGLE_HIT), the no-hit
values on the other path; Candidate* likewise. Likely the same in 686180d5 and 70c880d5 (runs
146-147).

## Walks into wild addresses (runs 176-190, 2026-12-11)

Device losses every 5-6 minutes, always in a ray-walking program (70c880d5, e8f580d5, 686180d5,
4b1180d5, 8e3480d5), DEVICE_HUNG with DRED's breadcrumbs only. AMD's crash dump (RGD, the
Radeon Developer Panel CLI in crash mode, PLAN.md's Local tools) of run 188: a page fault at
0xbae0000000 during a 1x1x1 dispatch of 686180d5; run 189's address map (logs\address-map.txt,
written at every loss) puts all our buffers between 0x20005f000 and 0x11b3dc0000, so the walk
followed a wild pointer: a structure's bytes were not what the walk expected. 686180d5 binds no
root views (its root signature has tables and constants only): the pointer came from a structure.

Cause: a whole build of a bottom level went into the place its last build held when it fit,
while top levels built before named that place (their pins). DXR wants every top level over a
bottom level rebuilt before it is walked again; the title does not rebuild them all (about one
top build a frame for four top levels). Run 190 with every whole build in a new place: 15
minutes, no loss, the frame rate alike, structures 2.5 GiB against 1.4. Now: a whole build goes in
its place only when nothing else holds it (the lease's use count is the structure's alone).
That did not end them: e8f580d5 hung again in run 198 (the same day) and run 252 (2026-12-14,
00:05:49, an ExecuteIndirect of 340 groups, DEVICE_HUNG, no page fault; memory-plan.md section 6).

Sources: the GDKX pages (BuildRaytracingAccelerationStructure, rt-bvhbuilders) say nothing of a
top level over a bottom level built again. ref\larp-main (rt.rs, header and `freed`) builds every
structure in place at the title's address and relies on the title's order; ref\lobomfz--victory-xmem
docs\RT-PARITY.md lists "replacement of a BLAS still referenced by an older TLAS" as a case still
to verify. Why whole builds and not updates: an update keeps a bottom level's layout (same shape,
shape_of), a whole build need not, and a top level built before keeps what it took from the old
layout. Updates stay in place.

## Top levels that name a place not built yet (run 285, 2026-12-14)

- **The loss.** Run 285 (the user's session) hung after frame 7200: DRED stopped at an
  ExecuteIndirect (arguments 414 1 1) of 686180d54d11ff03 (CS_IrradianceCache_ShadowTrace_WithFar),
  DEVICE_HUNG, no page fault. The fifth such loss in a ray-walking program since run 190 (198, 252,
  285 among them).
- **Not the program.** Its PC form (`cache\shaders\lifted\686180d54d11ff03...dxil`, dxc -dumpbin)
  is two inline traces, flags 5 (FORCE_OPAQUE | ACCEPT_FIRST_HIT_AND_END_SEARCH) on t355 and 37
  (and CULL_FRONT_FACING) on t356, each `while (Proceed()) {}` then CommittedStatus only: no hit
  getter, and a Proceed loop over opaque geometry always ends. A hang can only be the driver's walk
  of bytes that are not a built structure.
- **The counts before it** (frame 7200): bottom levels built 242,633 (227,814 updates in place),
  moved 22,298 (a whole build in a new place: the old one is pinned by a top level), 4 top levels
  alive, built about once a frame; refused none, instances naming no host structure 0.
- **The gap.** A top level's build resolves its instances' bottom levels from the table made when
  the title *records* the call (`s.structures` then, with this call's own builds). A whole build
  recorded earlier into a new place sets that name's place at once. The GPU runs lists in the
  order they are submitted, not recorded: the console queues' lists are held until their waits are
  met (list.cpp), and the title records on many threads, so a list recorded later can run first.
  A top level built in such a list names the new place before its build has run: the walk reads
  whatever those bytes held (an older structure's, or nothing), and follows its pointers. On the
  console the name is the place: a top level built before the rebuild runs names the old bytes,
  which are still a structure.
- **Sources.** GDK: BuildRaytracingAccelerationStructure and rt-bvhbuilders say nothing of the
  order of builds in different lists. ref\larp (rt.rs, header and `live`) does not have the gap
  for the structures the title allocates: its host buffers are the title's structure memory, a
  structure's name is its card address, every build is in place, so a top level names the same
  bytes whatever the order. Its prebuilt (rehydrated) bottom levels have places of their own and
  the same record-time table (`Live`), moved only when a rehydrate does not fit. Our bottom levels
  cannot be built in place under an older top level (runs 176-190 above), so the place a top
  level names must be chosen when it runs.
- **DXR** (functional spec 1.52, "Acceleration structure update constraints"). A top-level
  update keeps only its instance count: "the definitions of each of the instances can be
  completely redefined during an acceleration structure update, including which bottom-level
  acceleration structure each instance points to". So an update may name the earlier place in
  one call and the new one in the next. A bottom level that changes at an address a top level
  points to makes that top level stale until it is built or updated again. The earlier place is
  not given to another structure while a top level names it (its pins hold it); updates in place
  write it, as the console's do, and the title builds its top levels again after them.

### Design: a place is named only once its build has run (on the GPU)

- **Stamps.** Each place (Lease) gets a token (a run-wide counter, never 0) and a 4-byte stamp in
  the hit-triangle arena (taken from 64 KiB ranges, given back with the lease). After a whole build,
  rehydrate or copy into the place has run, a pass of ours writes the token into the stamp, in the
  list's order (after the builds' UAV barrier). Updates in place keep the place's bytes a structure,
  and write nothing. A stamp read equal to the token: the place holds a built structure.
- **The earlier place.** Each structure keeps its last place known built (`ready_lease`: its
  ticket came back), held until a later place is known built, then let go after the lists begun.
- **Rows** of the instances pass's table (40 bytes): name, place, positions, the place's stamp and
  token, the earlier place. The stamp is checked only for a place not known built at the call
  (not ready) and not built by this call itself (its builds run before the top levels, behind a
  barrier); otherwise it is 0xFFFFFFFF, no check. On the GPU: the stamp differs from the token, so
  the place's build has not run: the instance gets the earlier place (none: the empty bottom
  level), counted (stats dword 2).
- **Pins** of a top level hold the earlier places too.
- **One call's builds over one place.** Builds in a call run without a barrier between them; a
  job whose place or source is the place of an earlier job in the call gets a UAV barrier before
  it (D3D12: builds between barriers must not write or read what another writes), counted.
- **Measures.** The count of instances given their earlier place (if never above 0 over a long
  run, the gap was not what hung, and the next loss is read again with this in place); the count
  of barriers between one call's builds; the losses: none in a run as long as 285 (30 minutes).

### Run 286 (the design as built, 2026-12-14, 14:41-15:00)

A lab run in the prison (four captures from storage 165,000), then free running. It ended at frame
6,730 on the memory limit (25.4 GiB), not on the GPU.
- Built by then: bottom levels 269,057 (238,470 updates), top levels 19,120, moved 32,389,
  compacted 4,419. Run 285 had built fewer before its loss (242,633 bottoms, 22,298 moved, frame
  7200).
- Instances given the earlier place 0; updates and copies from an unbuilt place 0; barriers
  between one call's builds over one place 0; earlier places kept 2-6 (at most 3.3 MiB).
- No device loss.

So the gap did not occur in this run: the fix was never needed, and the run says nothing yet about
whether it was run 285's cause. If a ray-walking program hangs again with these counts at 0, the
cause is elsewhere and the loss is read again from there.

## Places left by a top level a build behind (run 291, 2026-12-14)

Run 291 (AMERICAS_GPU_TIMING slowing the GPU) ended on the memory limit with the slabs at 4.4 GiB
used and 490 MiB of structures alive: 10,937 places waited "for their views" (`retire_at`), holding
with their pins the bottom levels they named, 4.0 GiB. A top level the title builds at a new place
each frame leaves its old place to `retire_at` (views may show it) until its build is seen run
(`take_queues`), which makes its views again and lets them go. With the GPU a build behind, the
notice of a build arrived after the next build had moved the structure on; it was skipped (not
the structure's place now), the views were never made again, and every place left stayed.

Now an earlier build of a top level seen run makes its views again too: they show the empty top
level until the latest build is seen run (views name only a place whose build has run, with that
build's hit-triangle positions; the earlier place's positions are let go at the next build, so it
is not shown), and the places left go once the lists begun before are done. Run 290 (no GPU timing,
the GPU keeping up) never left a place so: the slabs stayed at 22.

# Lifted programs in the runtime, bound natively

The user's decisions (2026-12-08):
- The game runs on lifted programs only. A program with no lifted form is not run (its pipeline
  is not made and the log says so); there is never a fallback to the translated form. Bit-identity
  work continues on the side and gets priority only where a lifted program behaves wrongly.
- **Native D3D12 bindings** ("B", chosen over the in-shader lookup "A" the same day: the binding
  table's lookup, its misses a frame late and its capacity were what limited the translated
  runtime). The lifted programs keep the game's own bindings: its root signatures, its registers,
  views made by the host from the game's descriptors before the GPU runs.

## The programs

The lift's PC form already is the native program (lift.cpp, `lift_root_signature`): root
parameter k is the title's root parameter k (from the console metadata's register table), with
the registers and spaces of the program's PSV0. `am-shaders lift <stage> --install` writes each
validated PC form to `<cache>\shaders\lifted\<marker>.dxil` (marker: the code's first 24 bytes in
hex, as the runtime names programs). The runtime creates its pipelines with the title's own root
signature (made on the host), which the program was compiled against.

## The runtime (lifted mode)

What the SDK says (gdkx-docs, D3D12.X descriptor pages) and what the furthest reference does
(`ref\lobomfz--victory-xmem`, `crates\victory-gpu\src\descriptor.rs`, `descriptor\host.rs`,
`crates\victory-loader\src\descriptor_sites.rs`) are noted per step as it is built.

1. **Descriptors hold records.** On the console a descriptor is 32 bytes of title memory (samplers
   16) that the title's own code copies (D3D12.X inlines `CopyDescriptorsSimple` as a memcpy).
   In lifted mode no shader reads descriptor words, so each view the title creates writes a record
   instead: a tag, the index of the view in a table of views (what was asked: kind, resource,
   description; for textures the T# words the texture code keys on) and a generation. Copies move
   records like any bytes and keep their meaning. (The reference does the same; translated mode
   keeps writing T# / V# words.)
2. **Host heaps behind the title's shader-visible heaps, slot for slot.** Slot i of the host heap
   is made from the record at the title's slot i, so a table's GPU handle and a heap index mean the
   same on both sides. The title's view heap holds a little over 1,000,000 descriptors (reference);
   the host heap takes the title's count plus room for per-draw slots and a null slot; the
   sampler heap the hardware's 2,048.
3. **When slots are made.** A view or copy through the API into a shader-visible heap: at once.
   Records the title copies itself: before each submission, the slots of the tables its draws and
   dispatches set are compared with what was made from (a shadow copy) and remade where they
   changed; slots read by heap index: the heap's pages the title wrote (a write watch).
   (The reference patches the title's six table-filler stores to mark slots; we start generic.)
4. **Views.** Textures: the host texture of the title's resource (render, depth and UAV targets:
   host_resources; others: the texture code's host texture for the view's T#). Buffers: title
   memory as a host resource and offset, where the range lies in one window or in a row of the
   pool (`host_gpu_address`'s rule). D3D12's alignments (raw views 16 bytes, structured views
   their stride, typed views their element, constant buffers 256) that a title view breaks: a
   copy for the submission (counted first, then built). Samplers: from the description.
5. **Root signatures and arguments.** The title's root signature (root_signature.h) made on the
   host (console flag bits off). Tables: the host heap's handle at the same slot. Root views: the
   host GPU address of the title address. Constants as given.
6. **Pipelines.** Lifted DXIL only, with the host root signature; none: no pipeline, logged, its
   draws and dispatches skipped and counted.

## Built so far (2026-12-08)

- `native_views.cpp` / `.h`: buffer views and CBVs registered when the title makes them (their
  index after the V#, words 4-6), samplers by description (lifted mode), host heaps behind every
  shader-visible title heap (made on first use, the title's count), slots made from the title's
  descriptors when a draw or dispatch is recorded, counters (`frame N: native:` with each memory
  line). Textures: the bindings' image of the T# (texture_make.cpp `bindings_image_views`, made
  from title memory if missing), its view copied from the view's CPU-only twin (gpu_memory.cpp
  `view_slot_twin`, written next to every texture view). Buffers: `host_buffer_at` (a window or the
  pool), D3D12's alignment rules counted where a view breaks them (made null for now).
- Root signatures: `host_root_signature` (root_signature.cpp): the title's, as D3D12 1.0 (all
  descriptors and data volatile: slots are made at recording), D3D12's flag bits only.
- Compute: `make_lifted_compute` (pipeline.cpp) loads `<cache>\shaders\lifted\<marker>.dxil`
  with the host root signature (pipeline cache keyed by the root signature too); none: no
  pipeline, logged. `lifted_dispatch` / `bind_lifted_compute` (list.cpp): host heaps, root
  signature, tables at the same slot, root views by host address, constants. Indirect dispatches
  of lifted programs: skipped and counted (the title's command signature on the host: to come).
- Graphics: stream and console pipelines in lifted mode load the lifted programs (an ES and GS
  pair as a vertex and a geometry program; a rect list's geometry program as before) and are made
  with the title's root signature (`make_lifted_graphics_pipeline`, `make_host_mesh_pipeline`'s
  root signature); draws and mesh draws bind them with `bind_lifted` (list.cpp), indirect
  dispatches too (the title's signatures hold one argument). One program missing: no pipeline.
- Host heaps the driver refuses at the title's size: made once more at D3D12's documented size
  (1,000,000 views, 2,048 samplers), slots past it counted ("slot past the host heap").
- Every lifted program whose pipeline the driver made is noted in `lifted\compiled.tsv` (the
  shader dashboard's Compiled column).
- The title's settings (title_settings.cpp): ray tracing off and the render at half size, at
  the entry of `frame_settings_mgr_apply`.
- **The constant ring on 256 bytes** (constant_ring.cpp, on by default in lifted mode,
  `AMERICAS_TITLE_CBV_ALIGN=0` off). The title's per-draw constant buffers come out of one ring on
  16 bytes; a D3D12 CBV off 256 bytes removes the device (DXGI_ERROR_INVALID_CALL, with or without
  the debug layer), so they were made null: ~83% of table CBVs in run 5, whose every picture was
  black (mean 0.0). The ring's two allocation entries (+0x4d9f3e0, +0x4e32420; the six places
  that make per-draw CBVs all call them) went to a copy of ours that raises the asked alignment
  to 256 (found by ref\reterrydavis--revictory, crates\victory-loader\src\constant_ring.rs).
  Since 2026-12-16 the patch is on the ring's two allocators themselves (+0x4d9f400, +0x4e32440:
  their 16-byte thunks, every call and jump into the ring found in the executable): the other
  callers, which skip the entries, made 11.8M CBVs off 256 bytes in run 1216-2058, all bound on
  copies (shadows). Run 6
  (2026-12-08 09:29): the loading screen draws correctly; by frame 1320, 11,629 CBVs made and 3
  misaligned (run 5: 70 made, 492 misaligned by frame 181); no device loss in 10 min (run 5 hung).
  Still null once the world loads (frame 1481): 4,407 CBVs off 256 bytes from another allocator
  (persistent addresses such as 0x33d9da80 +208), 1,062 structured views off their stride (non-
  power-of-two strides: 48, 304, 1580), and slots whose words are no descriptor (constant data in
  CBV and SRV ranges, likely unread tails of table ranges).

Installed (2026-12-08, `cache\shaders\lift-install\<stage>`): CS 2,610 of 2,682 (64 ray-tracing
programs, 8 refused), VS 2,191 of 2,191, PS 12,054 of 12,056, MS 8,765, ES 195, GS 195.

**A program AMD's compiler cannot finish (2026-12-08/09).** Runs 35-41 each had one compute
pipeline that never finished: 24ea80d5 (`8ae931bd...`), a random placement with a neighbourhood
search the back end unrolled (10,922 blocks, 1,895 tests of bit 29 of a typed buffer; 10,865 of
the blocks inside one loop, 5,331 inside a nested one; 1,942, 1,930 and 968 early exits into
three blocks). AMD's driver compiled it on its own thread through the whole world load while the
process's commit grew until it ran out (run 35). In RGA (gfx1200, `rga-2.15`, its own
`amdxc64.dll`) its memory grows steadily, about 65 MB/s for 250 s to about 19 GiB, drops, then
climbs past the PC's 24 GiB within a minute: the two phases the 2026-11-27 measurements found
(docs/archive/HANDOFF-2026-11-24-to-11-30.md, "The giants in AMD's driver"). A stack sample of
the compile (dbghelp, lab) puts nearly all of it under one function of AMD's own back end, not
its LLVM part. Lab variants of the lifted program, each past 24 GiB like the original (360 s):
exits rerouted through guards at the joins (a selector set at each exit, passed on at each join;
done on SSA after the optimizer it validated and ran right on the GPU in a test, 4,800 exits
through 3,390 guards): 138 s, worse; one annotateHandle per handle (1,527 made where each
handle is, not at each use): 306 s; the 33 unused wave ballots dropped: 288 s; scalar branches'
conditions read from the first lane (uniform to the driver): 291 s. Earlier: the skip-optimization
flag, removing loops, read-first-lanes kept (all 11-27, or tonight's first try). So no change of
form found so far makes it fit; the ways on are the 11-27 ones (split it into several dispatches;
a one-time build with the page file, which the prebuild's limit at physical memory does not allow
now; keep shrinking it). Meanwhile a lifted program on `prebuild-skip.txt` is not made in game
runs (its dispatches skipped, logged) until it is lifted anew (the entry then no longer stands,
`skip_list`), so it no longer takes the process's commit.

**Mesh pipelines from streams (2026-12-10).** The console numbers a pipeline stream's
amplification and mesh shader subobjects 23 and 24 (PC: 24 and 25). Its own types start at 25,
with sizes unknown; the reference says so (lobomfz--victory-xmem, victory-gpu pipeline.rs
`subobject`). We read type 24 as an amplification shader and refused the pipeline.
- Measured: every program the title passed as type 24 is a mesh program (DXIL kind 13 in its
  container: 9f84c7e0, e096cd09, 3efee9fe). In runs 95 and 96, 36 stream pipelines had one, and
  run 95 skipped 583 of their draws.
- Now `host_subobject` renumbers the title's types; a type past 24 ends the stream's reading.
- A stream with a mesh program is a lifted mesh pipeline (`make_host_mesh_pipeline`, the title's
  root signature), and `pipeline_is_mesh` knows it.
- `program_marker` finds a mesh program's console code by its stage (HwStage::Ms).

**Device losses at the world's first frames (2026-12-09).** Two kinds, both around frame 1350-1500
(runs 33-46): DXGI_ERROR_INVALID_CALL (runs 36, 38, 39, 43, 45) and DXGI_ERROR_DEVICE_HUNG with a
page fault (runs 33, 34, 42, 44, 46). D3D12Core's text for the first is "Removing device due to
driver-reported app error": AMD's driver refused the arguments of a call that returns nothing
(a view, a sampler, a descriptor copy, a tile mapping; a recording call's would fail its list's
Close), and DRED holds nothing (no list in flight). `AMERICAS_FIND_REMOVAL=1`
(`present/removal_watch.cpp`) reads the removed reason after each such call and each submission
(a kernel call, 0.74 us) and logs the first call that finds the device gone, with its arguments.
Run 45 named it: a raw buffer SRV of no elements (a title V# of under 4 bytes; `make_buffer` made
`bytes / 4` = 0 elements; the CBV path already knew a misaligned CBV does the same). Such a view
reads nothing on the console (a load past its records reads 0): now null, counted ("buffer of
fewer bytes than one element"), with D3D12's other two buffer-view limits counted where a V# can
pass them (structured strides over 2048 bytes: null; typed views of over 2^27 texels: the first
2^27). The page faults are a different cause: a mesh ExecuteIndirect (type 10) reads a heap slot
far past the host view heap (run 42: programs 6e2880d5, slot 59,841,792; run 46: 106080d5, slot
10,883,200, the program whose andn2 fault was fixed on 12-08), so a heap index from data that is
wrong when it runs (as e6be80d5's in run 25).

**Slow frames at the world's first frames (2026-12-09).** Runs 49-50 at frames 1500-1524: 3.3 s a
frame on average, 7.5 s at 1520-1524, the GPU busy 33-88 ms of it (`AMERICAS_GPU_TIMING`). The CPU
side: the scans before submissions took 2.7 s a frame (about 14 of them), 1.5 s of it in image_of
(the bindings' views of a T#: their lock, a texture made from title memory if new), all under the
native lock, which the title's recording threads take for every table (native_make_tables) and
every heap handle (native_gpu_handle): a third of their time waiting on it (`AMERICAS_SAMPLE`,
run 49's last 30 s). A queue's wait for a value a later list writes held its queue 2 s before it
was let go, about once a frame: the list that writes it was not yet submitted (the CPU's slowness,
not a cause of its own). And the T#s no texture was made of were asked again every scan, their
2-second negative cache shorter than a frame: those were our own T#s of cubes and 3D textures in
title memory (1x1 RGBA8 3D textures in SW_4KB_S_X and 1x1 cubes, the title's placeholders), which
`bind_texture_view` wrote and then made nothing of, and 2D array views, written as 2D. Changed:
cubes (type 11), 2D arrays (type 13, their slices in dword 4: DEPTH the last, BASE_ARRAY the first)
and 3D textures in every mode are made from title memory (the SDK's texture layouts: an array is
its slices' mip chains end to end, a cube a 2D array of 6; layout.cpp already laid them out so,
the uploads go by subresource) and viewed as lifted programs declare them (TextureCube,
TextureCubeArray, Texture2DArray, Texture3D); the scans and tables no longer ask the bindings under
the native lock (a slot of an unknown T# is left changed, the scan asks with the lock let go, then
makes those slots under it again); native_gpu_handle and native_heaps_for read the heaps' places
without it; the asks are counted by outcome and by T# type in the frame summary.

Then the native lock's holder sat in `GpuMemory::open` (make_buffer < host_buffer_at < buffer_at):
VirtualQuery, slow while the write watch's protection changes hold the address space's lock, and
open's walk of an allocation's regions (thousands: the write watch splits them). Changed: an
allocation's size is kept by its base and checked with two queries; buffer_at looks in the open
title windows, the pool's pages and the mirror before open asks VirtualQuery (which opens only
private memory, never those mapped pages); a range D3D12 refused is not asked again for 2 s and
told so without a query. Run 53: the title's recording threads waited on the lock 2.2 of 100
thread-seconds (run 52: 53.9), 1807 frames by 130k storage requests, no loss.

Then what lifted mode ran and did not need, and the bindings' walks of every texture (run 53's
sampler and counters; the loading screen fell from 33 ms a frame to 300-800 ms while the world's
textures were made behind it). Removed in lifted mode: the translated programs' binding table (a
hash of every image built and uploaded, up to 16 MiB, at each submission that made or dropped a
texture, under the bindings' lock the title's threads making views wait for), its misses' and
the feedback buffer's readbacks; a dropped texture is in no table (version 0), so it waits only for
the native heaps' copies and its fence. Removed: the memory line's census of every texture's held
levels (a memory query a level of 50,000 textures under that lock). Changed: the textures are
indexed by address and by view slot (an erase moves the last into the gap), so a new texture's
overlap check, the next texture's start, a T# named again and the title writes look up instead of
walking every texture; check_live sorts and merges the written ranges and passes over the textures
once; a texture from title memory is made (D3D12's calls, its levels' memory queries) with the
bindings' lock let go, and a scan asks its unknown T#s on every hardware thread. Run 54 (CPU timing
on): 1918 frames by 130k storage requests, no loss; the world's last frames 1.12 s each (run 53:
5.4 s), the loading screen's 113-392 ms (run 53: 223-1846 ms), texture asks 98 ms a world frame
(run 53: 934 ms). What is left of a world frame: the submissions' path 55 ms each (about 12 a
frame: uploads 17 ms, the scan about 20 ms, the page table 9 ms, live checksums 6 ms), under one
lock in submission order; the title's recording 450 us an ExecuteIndirect, 230 us a Dispatch.

Then the work the submissions and recordings did for nothing (run 54's counters). Tables make a
slot only when its range type differs from what it holds (they read and compared every bound slot:
4,988,360 unchanged); a scan makes words of no texture kind the host makes null without asking the
bindings (run 55: 1,007,458) and leaves a slot that holds that null already (1,488,136 not written
again; nulls written 142,486, run 54: 1,470,643); counters build their text only for the lines
they print; the copy and shadow lists of a slot drop dead entries when full (they grew without
end). Recording: ExecuteIndirect builds its text only for DRED or a watch, draw counts and DRED
names take no global lock (names per recording), lifted draws make no second table pass. Uploads:
memory the GPU does not see as the CPU does is copied as it lies into the upkeep's upload buffer
and detiled on the GPU (a root SRV over that buffer, the same program; only thick 3D textures are
detiled on the CPU now). Levels on demand: a texture whose title memory holds larger levels gets
their memory in place (a heap and a tile mapping on the upload workers, a new view from the new
first level; the old view goes as a dropped texture's): run 55 grew 2,401 so, none made again (run
54: about 290 a world frame dropped and made again). CPU timing splits the scans, the shadows and
the uploads' choice, reads and commands. Run 55: 1829 frames by 130k storage requests, no loss.
World frames 1500-1800: 224 ms on average (run 54: 225 ms), the best stretches 97 and 143 ms (run
54: 234 ms). Per submission now: choosing uploads 21-33 ms, the scan 19-27 ms, CPU reads 7-14 ms,
the page table 8-16 ms, live checksums 6-11 ms; recording 250 us-1.2 ms an ExecuteIndirect (title
threads wait in host_compute_pipeline_waiting for pipelines loading from the library). Both runs
end in the world's entry (root views' runs 4,200 to 6,161): run 55 spent 50 s there (run 54: 11 s),
and title windows for root views' reach grew 0.8 to 5.0 GiB, staging and upload buffers to 4 GiB
(2.1 GiB of them waiting for the release thread), video memory past its budget (15.5 of 14.4 GiB),
RAM 65 MiB free: 49,551 textures dropped for the budget and made again, frames 2.5-12 s.

Memory as the game keeps it (runs 56-58, 2026-12-09). The title holds a fixed pool of physical
pages (7.0 GiB) and reuses it; what it binds is what its descriptor heaps name. So drops for the
budget go by the native heaps: every native slot keeps the bindings view it copies, and a count per
view says how many title heap slots name it (native_view_refs). Budget drops take unmapped textures
first, then those no heap names, then the least recently used of the named. Video memory "not in
the ledger" was AMD's granule: every heap and committed resource from 64 KiB up takes 256 KiB at
least, in 256 KiB steps (measured on the RX 9060 XT: a 64 KiB texture took 256 KiB, a 1408 KiB one
1536 KiB; placed side by side in one heap, each took its size; committed textures of 16 KiB are
packed). Textures now take tiles of a pool of 64 MiB heaps (texture_pool.cpp): a placed texture
one run of tiles, a reserved one (levels on demand) any tiles, given back when the resource goes.
Upload and staging memory: one heap each, a ring (each upkeep's buffer placed in it, its span free
when the fence passes; an aliasing barrier for the staging buffer), not a buffer an upkeep (the
staging ring went on 2026-12-13: memory-plan.md section 6, cut 1). The
release thread runs at normal priority (below normal, it fell 2.1 GiB behind in run 55). The
uploads' choice is timed in parts (levels grown, write watches, lazy-pool copies). Run 56 against
run 55 at the same frames (1800-1830): not in the ledger 187-381 MiB (2.5-3.4 GiB), local video
memory 10-11.5 GiB of 13.8-15.1 (15.7 of 14.4), budget drops 0 (49,551), frames 94-169 ms
(750 ms-12 s), upload and staging rings 256 MiB each (4 GiB of buffers). Per submission at the
world's entry: choosing uploads 11 ms (levels grown 4, lazy-pool copies 4, write watches 2), the
page table 12 ms, the scans 18 ms.

Run 56 ended at frame 2021 on our own T# of a depth target's stencil view (format 22,
X32_TYPELESS_G8X24_UINT) whose target's view had gone: made from title memory, D3D12 makes the
texture but its view removes the device (a probe: any SRV of a 2560x1440 texture of format 22,
0x887a0001). Such T#s (depth and depth-plane view formats; only ours have them, the title's are
colour formats) make no texture now. Run 57 hung the GPU at frame 1939 (0x887a0006, no page
fault): a deferred light's cube (36 indices, 4 instances; PS 7fa880d52437ff03, no loops; the same
draw ran in runs 55 and 56). The pool had changed what a texture holds before its first upload:
another texture's tiles (a fresh heap of its own was zeros), and run 57 left first uploads for a
later upkeep 609 times, most at the world's entry, where it hung. First uploads are not left for
later now (the allowances hold back uploads of textures that have their contents already).
World entry costs found in run 57: mesh pipelines compiled there (3 not in the library: draws
waited 3 s each, 8 s of DispatchMesh in 10 s), buffer slots made at about 7 us each (400k in 19
frames), the scans' comparing (12.6 s of 24.8 s over the run).
Run 58 (first uploads not left for later): 37,686 first uploads went past the allowances by frame
1800 (each would have shown another texture's tiles), the upkeep 24 ms a submission on average
(run 57: 30 ms), RAM at the world's entry 1.8 GiB free at frame 1800 (run 57: 5.4 GiB; the
upload ring 512 MiB, title windows 1.3 GiB in RAM), 0.35 GiB at the end. It lost the device at
frame 1803 on the mesh ExecuteIndirect of PS 106080d5cbaffe03 again: a page fault 2.5 GiB past the
host view heap (slot 86,430,976), a heap index from data wrong when it runs (runs 42-52's fault;
not the pool's). The light draw run 57 hung in ran without hanging (AMERICAS_DESCRIBE_DRAWS on it:
a snapshot of every instance's views is kept and written at a loss; 39 kept).

Views of one level or slice (2026-12-09). The title's views of a texture's level (a UAV of mip N,
an SRV from mip N) and its target views of a level or slice were all taken as the first: our T#s
had no levels and the target records no subresource. The compute chain that writes each level
of the 1280x720 R11G11B10 texture from the one above landed every level in the first level's
top-left corner (a screenshot: the frame repeated smaller and smaller toward the corner), and
the faces of the 3- and 6-slice shadow maps all in their first slice. Our T#s now carry the
view's levels as the console's do (BASE_LEVEL, LAST_LEVEL; GPU-written textures only), each its
own image with views of that level; render-target and depth records carry mip, first slice and
count (their 64-byte descriptors). Run 59 (that and the describers on 106080d5 and 7fa880d5):
no device loss, frame 2773, the furthest yet; it ended at 120k storage requests on the title's
own crash: a 64 KiB commit refused at the run's memory limit (27.6 GiB: the process's private
commit, 20.0 GiB, and the title's 7.6 GiB of pages), then a read of the memory it did not get
(0xc0000005 at +0x17df6c). Process commit rose 17.8 to 20.0 GiB in frames 2700-2773, in 64 MiB
write-combined steps (driver memory: shared GPU memory 2.4 to 3.4 GiB), RAM 1.9 GiB free.

Where the memory goes (2026-12-09). Measured outside the game first (a probe on this PC's AMD
driver): every D3D12 heap or committed resource, in video memory or in RAM, is a private
write-combined region of its own size charged to the process's commit, so a byte of video memory
costs a byte of commit; windows over title memory cost none. The memory thread now logs `memory
owners` (every 10 s, on 1 GiB of growth and when the limit refuses a commit): one walk of the
address space split into video memory, GPU memory in RAM (ours by the ledger, the driver's), the
game's allocations (title memory's own list) and images (the loader's list), heaps (our C++ heap
and the game's malloc by striped counts: our operator new and delete are ours, americas_rt only),
thread stacks, and what is not seen; beside it the game's physical pages. Run 60 (16.1 GiB of
commit): video memory 9.4 GiB, GPU memory in RAM 0.4, the game's committed allocations and image
4.8, heaps and the rest 1.5 (ours 0.5, the driver's and Windows' 1.0), stacks 13 MiB; the game's
pages 5.1 GiB touched of 7.0 in use. Nothing leaked: the game ran as a Series X (`console = auto`
and no device type: it read `ConsoleMode` under HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM,
missing on a PC) and sized itself for one: 13.5 GiB of title memory, 4K targets, 11.4 GiB of its
own. The device type is now answered from the console setting (0x60 Series S, 0x64 Series X; SDK
page XSystemDeviceType, ref\larp-main `xsystem.rs` device_type), Series S by default; the title's
XMemGetWorkingSetStatistics counts its own allocations and malloc as well as its physical pages;
the texture budget is bounded by the commit the run has left as well as DXGI's budget. Run 60
lost the device (0x887a0020) with AMERICAS_WATCH_COMMITS on (it patches heap functions in the
driver's modules); not used since.

A Series S as the console has it (2026-12-09, runs 61-66; the user: a Series S with ray tracing off,
every other setting the title's own). The title's ray-tracing settings are the five fields we set
(title_settings.cpp); its lighting (screen probes, irradiance cache), distant and laser-light
shadows still trace rays with no setting of their own: 12 programs with ray queries, none lifted,
asked for as a Series X too (run 58). As a Series S the title upscales with AMD's FidelityFX
(amd_fidelityfx_upscaler_xbox.dll; frame_upscaler_pick_mode +0x7e93f0 picks it on a Series S,
the caps' 0x40 always set): it makes its resources with device slot 76, CreateCommittedResourceX
(run 61 crashed on it), sizes its uploads with slot 38, GetCopyableFootprints (run 63: its HRESULT
check threw), and asks pipeline slot 11 for a blob it may go without. Its 20 programs are in its
DLL, not the game's archives (kept in cache\shaders\runtime as .cpipe): until they are lifted
its passes are skipped and the 3D picture is black (run 66, after loading). For now the title
upscales with its own temporal upscaler on the Series S too (the user, 2026-12-09): the pick's
mode 7 (FidelityFX) is patched to 6 at +0x7e9414 (title_settings.cpp; `upscaler=fidelityfx` in
AMERICAS_TITLE_SETTINGS keeps the title's pick); run 67: no FidelityFX resources made. The title presents
two planes as a Series S (run 60 as a Series X: one at 3840x2160): its picture, 1920x1080, and a
3840x2160 HUD in front with the loading screens and the interface; we showed the first only, so
loading screens were black. The presenter now puts the planes together as the console's display
does (SDK page hardware-overlays: plane 0 behind, premultiplied alpha, each from its source
rectangle to its destination). Run 66: the loading screens shown; no device loss to 130k storage.
Runs 62 and 65 lost the device (0x887a0006, a GPU hang) in CS_DefragHeap_ProcessFreeRequests
(85d880d5..., 1x1x1), the title's GPU heap defragmenting, never run as a Series X: each
submission spent ~750 ms in the page table's upkeep (UpdateTileMappings) for 16 s before.
Memory as a Series S (run 62, 16.5 GiB of commit): video memory 9.7 GiB (ours 9.4), GPU memory in
RAM 1.6 (uploads 1.0), the game's allocations 3.0 and images 0.18, heaps 1.9 (ours 0.5); the
game's pages 5.0 GiB touched: the game holds 8.1 GiB (the console gives 7.8), our textures' copies
in video memory are the rest.

The defrag hang (runs 62, 65, 67): CS_DefragHeap_ProcessFreeRequests reads its request count
from a CBV off D3D12's 256-byte alignment, so on an aligned copy (a shadow, native_views.cpp). A
shadow nothing bound for a moment was given back at once, its slots made null, while lists not
yet run by the GPU still named them: the CBV read zeros, the count less one (s_ff1 of 0, -1) made
a loop of ~4 billion steps. Now a shadow is given back only when no slot is made on it (and after
the fence of the lists that used it); one with slots, unbound for a while, is looked at again
each 2 s and copied when the title's bytes changed. Each GPU snapshot now carries the shadow's
bytes as well as the title's (`<name>-shadow`). Not done the same way yet: texture views the
title releases (take_released) also null their slots at once.

Compile slots (core/compile_state.cpp): DXC and driver compiles share one slot per hardware thread
(two before: run 69 left the world's first compute pipelines, 10 to 20 KiB of DXIL, queued 75 to
260 s behind graphics compiles, and the title's watchdog wrote address 0 at game+0x23cf683 when
frames stalled). Programs over 1 MiB of DXIL still compile alone.

Run 73 (lifted, Series S, the title's own upscaler): past the world load for the first time, the
intro cinematic in 3D (its geometry and lights, the "NINE MONTHS AGO" card, lens flares), to
172k storage and frame 2100. Texture views took the translated heap's 65536 slots (60,924
textures alive), windows could not open (11,613 refused) and 220,151 buffer views were null.
Lifted mode's texture views are numbered from 65536 up now, in CPU-only heaps made as they fill
(gpu_memory.cpp, allocate_lifted_view; the native heaps copy them); the translated heap's slots
are the windows'. Run 74: no window refused. Runs 74 and 76 lost the device (0x887a0001) at 120k
on a 1280x720 texture of the console's format 119 (16-bit depth plane view) made from title
memory as R24_UNORM_X8_TYPELESS: such textures are R16_UNORM now (119, 118) and R8_UINT (120,
the stencil plane): their bytes in title memory, as ref\lobomfz--victory-xmem makes the depth
plane (resource.rs: R16 typeless), title_texture_format.

Hangs (0x887a0006) in the deferred lights' light-list draws: runs 57, 73, 75 and 79, each a cube
or cone (36 or 42 indices) of pixel program 7fa880d52437ff03 (container
5c6210acd4224aa0139c9c10baaafa1c_0, ps_light_proxy_conservative) after earlier draws of it in the
same list finished. Its lift is not the game's program: lift-ps/semantics.tsv "differs: loop" (the
game's 8 loops branch back on SCC, a scalar counter; ours on EXEC). The lifted DXIL has a path
that never leaves its loop (block 1891, latch 1914): when the pixel is outside an entry's bounds
the index is not advanced and the loop goes on, reading the same entry for ever; on the console
the scalar counter moves on for every lane. Bit-identity, so the lift worker's (2026-12-09, sent
with this evidence); 6,445 lifted pixel and 888 vertex programs differ in their loops, any of that
shape can hang. Its UAVs were R32_UINT already (format 42; the views of run 79's snapshot), not
R32_FLOAT as first read; R32_FLOAT UAVs are made R32_UINT anyway (buffers always, textures that
cast to it): D3D12 runs atomics on R32_UINT and R32_SINT only, and the console's ignore the view's
format (ref\larp-main emit/lower.rs).

Run 78 (D3D12 debug layer) found three faults of ours, all gone in run 79 (passed run 78's mesh
ExecuteIndirect hang at 164k, lost the device in 7fa8 at frame 1800+):
- id 527: the shadow chunks' legacy barriers (COMMON to COPY_DEST) after a shader had read the
  chunk in the same list (implicitly promoted). Enhanced buffer barriers now (shadow_barrier,
  native_views.cpp): read accesses to COPY_DEST and back, no state to track.
- ids 739/850 and 1296: textures of the console's 16-bit depth (118-120) made from title memory
  have one plane (R16_UNORM, R8_UINT) but their layout had two: uploads copied the stencil plane
  to subresource 1 of 1, and its footprint (all ones) gave the texel upload's Dispatch
  5 x 720 x 4294967295 groups. Their layout keeps the plane the view reads now (layout_plane,
  title_texture_plane).
Open from run 79: id 666, mesh program 858580d514f5ff03 does not write TEXCOORD11/12 that pixel
program 0e0980d5581bfe03 reads (r15, r16 free in the mesh program): D3D12 refuses the pipeline;
the console gives such inputs the record's default value (PsInput.def). A lift option for the
pixel program's unwritten inputs (their default) would make it. id 1088: windows asked over the
read-only allocation at 0x100000000 (refused, retried every kRefusedRetryMs). At the loss video
memory was full (14.4 of 14.4 GiB local).

Run 80 crashed in the title's code: an execute violation at game+0x14c640, a function's first
instruction, on a page of PAGE_EXECUTE_READ by the time the crash filter looked. The texture write
watch (memory/write_watch.cpp) protects the pages asked for read-only first and puts back those
that were not read-write: a watch asked over the title's code left it unexecutable for a moment.
Both protects run under the watch lock; the fault handler now takes that lock for execute faults
as for writes, and an access the page allows again runs again. Run 81 lost the device with
DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887a0020; no GPU work unfinished, the fence moved 47 ms
before) at 130k, video memory 14.4 of 14.5 GiB as at run 79's loss: textures 9.4 GiB (the tile
pool), render targets 2.2 GiB (1,374), lazy tiles 960 MiB, the upkeep rings 1 GiB. Textures fill
DXGI's whole budget (texture_budget) and nothing is left for what is made after them. The memory
line now breaks the textures down (texture memory: by format, title memory described by more than
one texture) and a "frames:" line gives frames a second, the longest frame and those over 66.7 ms
every 5 s; DRED (on by default in runs) adds work per command, so speed is measured with -NoDred.

Run 82 (-NoDred, CPU and GPU timing, the light-list draws skipped) measured the frame rate: 0.2
to 0.7 frames a second while the world loaded, 2.7 to 3.3 in it; the GPU busy ~15%. While it
loaded, applying the title's writes to textures (apply_title_writes) took 20-42 ms a submission:
each write walked the textures by address from "the largest texture's size" before it, a size that
only grew. Now each texture is also indexed by the 64 KiB blocks it touches (by_block) and the
writes are sorted and merged first. In the world, five title threads record ~15,000
ExecuteIndirect and ~10,000 Dispatch a second at 90-120 us each: their stacks (scripts\stacks.py,
25 snapshots) waited on the native views' one lock in 35 of 55 samples (native_make_tables, at
every bind), and the scan before each submission held that lock for its whole 4-6 ms, ~66 times a
second (41% of the time; 17 of its 26.5 s comparing). The lock is now shared: a bind whose table
slots are all made as it reads them only looks and refreshes its shadows (under it shared), the
scan compares under it shared and makes what it found under it alone (a heap serial checks the
heap is the one it compared). The scans make ~227,000 slots a second in the world (the title
rewrites its descriptors each frame). CPU timing now also names a dispatch's pipeline lookups,
the tables (and the wait for their lock), the rest of a bind, and ExecuteIndirect's setup and
argument copy. Texture memory at 164k: 7.5 GiB on the card for 8.1 GiB of title memory, 7.1 GiB of
it described again by 43,442 textures (views of other textures' memory, each its own copy):
the largest share of video memory, and of the 4-7 GiB uploaded every 5 s.

Runs 83 to 89 (2026-12-09) took the scan off the binds' lock and replaced most of its compare
with marks. Run 83 (the lock shared) still queued every bind behind one that had to make a slot.
It reached 192k and ended at the 900 s limit. The scan now compares lock-free snapshots of the
heaps (HeapView) and takes the lock alone only to make what it found. Run 86, the heap compared
that way with no marks, ran to 141k without a loss. The marks (descriptor_marks.h; the
reference's descriptor_sites.rs and port_descriptors.rs) let the scan take only the slots
written since the last scan. Runs 84 and 85 (the table fillers' stores and the frame allocator's
copies) lost the device at 106k (0x887a0006), and run 87 (the CRT imports added) at 118k
(0x887a0007). Each time, slots written without a mark had been made from what they held before.
AMERICAS_DESCRIPTOR_WRITERS=1 traps the first write to a page of such slots. In run 87 it named
+0x4fd2b89, one of four two-store descriptor copies. Run 88 crashed at 8k: the stubs for those
copies (137-139 bytes) ran into each other at a 128-byte stride. Run 89 (256-byte room for each)
passed 106k and lost the device at 166k with DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887a0020) and
video memory full, as run 81 did. Its writers of slots without a mark were the frame allocator's
data in heap memory, our own view calls between write and mark, and +0x555ebb9 and +0x6de45.
Those last two are d3d12_x.h's inlined CopyDescriptorsSimple and CreateConstantBufferView.
docs/notes/descriptor-writes.md has the whole design from the GDK, the reference and the title:
the device now sends the 11 inlined calls to its slots 17 and 24 (byte +0x18, as the reference's
device does), and the four copy patches and the two memcpy call patches are gone. Run 90 (that
change) reached 165k with no loss, and none of the 11 sites was among the writers of slots
without a mark.

Runs 69 to 72 and fidelityfx-pc-1/2 (2026-12-09) ran without `AMERICAS_PROGRAMS=lifted`: they ran
translated programs, their pictures (white, magenta) and faults (CS_Gather_Classified_2) say nothing
of lifted mode. scripts\run-game.ps1 now sets it unless `-Set` names AMERICAS_PROGRAMS.

Switches (until 2026-12-13): `AMERICAS_PROGRAMS=lifted` (lifted mode), `AMERICAS_NATIVE_HEAPS=1`
and `AMERICAS_LIFTED_STAGES=cs`. All three are gone with the translated mode
(larp-comparison.md, step 5): the runtime runs lifted programs with native heaps, nothing else.

Still open in the heaps: tables with unbounded ranges and programs that index the heaps directly
(SM 6.6) need every slot the title wrote, not only those tables name (the title's heap pages
written: a write watch); views D3D12's alignments refuse (a copy per submission); 2D views of one
slice of an array texture from title memory (still not made).

## Order of work

1. Install the lifted programs (am-shaders `--install`).
2. Records, host heaps, slot making, buffer and texture views: counted in a frame lab next to the
   translated programs (how many views can be made, misaligned, unreachable).
3. Compute pipelines on lifted programs with native bindings, in the frame lab.
4. Pixel and vertex pipelines (the title's input layouts; the programs' signatures are the
   game's own), then mesh (D3D12's 32 KiB of outputs), ES and GS.
5. A game run on lifted programs only, ray tracing off, Series S at its performance setting.

## Ray tracing off, Series S performance (ref\larp-main)

larp-main (`crates\larp-game\src\settings.rs`) lists the title's settings block (0x6F8 bytes, the
one `frame_settings_mgr_apply` copies in; `crates\larp-hle\src\settings.rs` writes fields at that
function's entry). Fields of interest (offsets in the block): `bvh_quality` 0x4F8,
`rt_directional_shadows` 0x588, `rt_local_shadows` 0x58C, `rt_lod_light_shadows` 0x590 (byte),
`rt_dynamic_shadows` 0x591 (byte), `scaling_mode` 0x594 (the title's render scale: 0 = 1/1, 1 =
1/2, ...). The 64 programs that do not lift are the ray queries: with ray tracing off the title
should not run them. To check against the title's code before relying on it.

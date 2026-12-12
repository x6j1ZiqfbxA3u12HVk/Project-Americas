# Fitting the console's one memory into the PC's two

## One copy per byte (2026-12-12, the user: "mimic what the Xbox S does")

Resizable BAR is on (rebar-on: GPU_UPLOAD heaps, 12 GiB tested). The question: can the title's
GPU memory be one copy, in video memory the CPU writes, as on the console?

**What the sources say.**
- GDK: on the console a texture is its memory plus a descriptor; titles alias memory freely.
- `ref\larp`: no one copy. A title buffer gets a host copy brought up to date from title memory
  (crates/larp-gpu/src/shadow.rs, write-watched pages); CPU-writable VRAM
  (`Host::card_mapped_buffer_as`, host.rs) holds those copies, staging arenas (staging.rs) and the
  binding directory (memory.rs). Streamed textures are copies in texheap.
- D3D12: a GPU_UPLOAD heap's CPU address is the driver's (`ID3D12Resource::Map`, no address
  argument). Nothing in user mode maps video memory at an address we choose, nor turns it into a
  section that `MapViewOfFile3` can place.

**So.** The title chooses where its pages appear (XMemMapPhysicalPages into its reservations,
the same page at several addresses, remapped at will), and the CPU address is its GPU address.
Its bytes therefore stay in our page-file sections, as now. Video memory cannot be them; it can
only hold what the PC needs in another form, or read them over the bus:
- **buffers and the title's allocations**: read in place through windows (one copy, already);
  the lazy-pool tiles are a second copy of the pages the GPU reads most (1.2 GiB). Kept for now:
  whether reading them over PCIe 3.0 x16 is fast enough is measured before they go.
- **textures**: the PC's layouts are not the console's, so a texture needs its own form on the
  card. One per byte of title memory is the floor: not one per texture object.
- **render targets**: run 205: 2.1 GiB of targets stand for 2.0 GiB of title memory, 1.3 GiB of
  it never committed on the CPU side. Already one copy.

**Where the second copies are (run 205, frame 3300, video memory 11.0 GiB in the ledger).**
Texture pool 5.3 GiB of which 2.0 GiB free (fragmentation: the texture moves, built, address it);
3.3 GiB of copies for 4.4 GiB of title memory, of which 2.0 GiB are copies of memory another
texture already describes (11,830 partly over one, 7,513 inside a larger one, most "elsewhere",
not a level or slice of it), and 853 MiB copies of memory the title holds nothing of.

**The three steps (user, 2026-12-12: one at a time).** Run 210 before the GPU stopped: 23.3 GiB in
all, the game 8.1 of it (Series S: 7.8); ours on the card 8.7 (textures 4.1, targets 2.1, lazy tiles
1.1), the driver's on the card 2.6, the driver's and Windows' in RAM 2.7, ours in RAM 1.2.

1. *The waste.* Read in full before any code, most of it was measured already:
   - copies named in no title heap are not unreachable: the game keeps T#s in plain memory too
     (run 198: 42% of those dropped asked for again within 60 s);
   - overlapping copies are read together: run 205's "memory reused" drops were made again within
     60 s 75% of the time;
   - the lazy tiles exist because reading the lazy pool in place pinned it in RAM and took the
     GPU's shared budget past its end (gpu_memory.cpp, the lazy pool's comment); they are made only
     behind pages the page table names;
   - the game's memory first: commit_room already keeps every physical page the game holds.
   What was wrong: the commit room was the free commit at start. It is now the least of that and
   what Windows has left now, less the game's pages not touched yet (TitleMemory::commit_room).
2. *One copy for streamed memory.* (User, 2026-12-12: the GDK says how the console works; larp is
   one data point, a more native way wins.)

   **What the console does** (GDKX: XMemAllocatePhysicalPages, XMemMapPhysicalPages,
   DirectStorage). A physical page is 64 KiB of the one memory. DirectStorage writes a request with
   a page destination straight into physical pages by number (our dstorage.cpp, kPageDestination);
   the GPU reads them through its page mappings. Nothing is copied.

   **What the game does with them (run 212, AMERICAS_PAGE_CENSUS=1, to frame 1979).** Of 3,849
   storage writes sampled (1 page in 16), every page had a CPU view, and the game's code touched
   none of them afterwards; our texture uploads read 2,232 (the RAM copy is there for us alone).
   The textures cover 4.9 GiB of title memory (run 210) of the 5.0 GiB of pages touched: the
   streamed pages are mostly textures, the rest meshes (the lazy tiles, 1.1 GiB).

   **What it costs us now** (a texture's bytes): the RAM page (commit), the texture's PC copy on the
   card (commit as well, memory_owners.cpp), and for pages a buffer view reads a third, the lazy
   tile. larp (crates/larp-gpu/src/streamed.rs `give_up`) discards the RAM pages of loaded textures
   with DiscardVirtualMemory: RAM goes back, the commit stays, so it does not reach what stops us.

   **The design: a streamed page's one home is the card, in one form.**
   - *2a. Storage writes to the card.* A request with a page destination writes its bytes into the
     page's card page (the lazy pool's chunks: a reserved buffer per 64 MiB, a 64 KiB tile behind
     each page that has one) through the upkeep's upload ring and a copy on the host queue, ahead of
     the status entry that tells the game (every later submission of the game's runs after it on
     that queue). The RAM page is not written: it stays uncommitted (pages commit on touch). The
     page is marked card-homed. Our reads go to the card: textures over card-homed pages are
     detiled on the GPU from the card pages (the page table path the lazy copies use today), no
     CPU read, no hash, no write watch. Should the game's CPU touch a card-homed page (the census:
     never), the fault handler commits it, fills it from the card (a copy and a wait) and the page
     is homed in RAM again; counted.
   - *2b. One form.* A card page that holds only bytes of textures whose PC copies are made whole
     is given back (its tile unmapped: no commit, no video memory). Those textures are then the
     bytes' home: not dropped while the game holds the memory (the game's own budget bounds them,
     as on the console), unless their bytes are first tiled back into card pages (the texel
     copy's console layouts, copy.cpp `aim_at_pattern`). A later need of the raw bytes (another
     T# over them, a buffer view, a CPU fault) tiles them back first. A storage write over a given
     back page makes it a new card page, and the textures over it stale (the console's semantics:
     they now show the new bytes; they are made again from them when named).
   - Expected (run 210's numbers): RAM -5 GiB (the pages), commit about -5 GiB, the card about the
     same (console pages there only until their textures are made; the lazy tiles become the card
     pages of meshes).
   - Order: 2a, one run (correct pictures, RAM and commit down, the card up for a while), then 2b,
     one run. Each measured against run 210/212.
   - *How 2a fits what is there* (gpu_memory.cpp, read 2026-12-12):
     - the card pages are the lazy pool's chunks (LazyChunk: a reserved buffer per 64 MiB, a tile
       per page from tile heaps); today a page has a tile only while a page-table entry names it
       (lazy_refs, tiles_on_demand) and its bytes come from RAM (c.mirror, take_lazy). A card-homed
       page keeps its tile from the storage write until the game frees the page or storage writes
       it again: its lifetime is the page's, not the GPU mapping's;
     - the GPU's page table holds the game's GPU mappings only ("other lazy pages reach the GPU only
       where the title maps them for it"); textures are named at CPU views of the pages (on the
       console one address for both), so their uploads read RAM ("copied, detiled on the GPU (not
       mapped)": 2.0 GiB in 5 s, run 207). A card-homed page's CPU views get page-table entries
       too (the console's one address space): its textures take the page-table path (gpu_sees)
       and are detiled from the card;
     - the storage write: the request's bytes into the upkeep's upload ring, a copy into the
       chunk's buffer at the page, submitted on the host queue before the request's status entry
       is written (HostGpu::submit_then; the game's later submissions run after it there);
     - the safety net: a fault on a card-homed page's CPU view commits it, copies the page back from
       the card (a readback and a wait) and homes it in RAM; counted in the census line.


3. *The driver's 2.6 GiB on the card* (pipelines, descriptor heaps): measured before anything.

**What ReBAR changes.** The upkeeps' staging (512 MiB of RAM) and the upload ring (512 MiB) can
be written straight into video memory: one copy instead of RAM + card. Commit: Windows charges
commit for video memory, so every GiB less on the card is a GiB less commit.

## The plan (2026-12-11; replaces the steps further down, which are kept as history)

Asked by the user: one clear plan for video memory instead of rules tuned run by run.

### What the runs measure (runs 195, 196; the ledger and the texture census)

The card: DXGI's budget 14.3 GiB, the card 15.9 GiB with ~1.2 GiB held by other processes.
Runs 192, 195 and 196 went over the budget (14.6-14.8 GiB) and Windows moved our memory into
system RAM ("shared" 4-7.3 GiB). The GPU then reads it over PCIe; run 195 slowed to a frame per
10 s and Windows reset the GPU (LiveKernelEvent 141, no fault).

| Ours at the world (run 195, frame 1682) | Size | On the console |
|---|---|---|
| Texture copies (the tile pool) | 7.1 GiB | none: a texture is its memory |
| Render targets | 2.2 GiB | the same (the title's own) |
| Windows over title memory | 2.4 GiB of RAM | none |
| Lazy tiles (copies of pages the GPU reads) | 1.3 GiB | none |
| Ray-tracing structures and scratch | 1.8 GiB | the title's (sizes from the PC's driver) |
| Buffers (staging ring) | 0.5 GiB | none |

The title's own memory in use: 4.6 GiB. The texture census at the loss: copies of memory the title
holds nothing of 1.7 GiB; held but named in no title heap 2.1 GiB; named 2.9 GiB (run 196: 0.85,
1.7, 2.4 GiB). Run 91 measured that dropping the first kind is safe (101 of 15,153 made again
within 60 s).

### The sources

- **GDK** (graphics-memory-overview, xg-memory-overview, series-s-optimizations): one memory for
  CPU and GPU; a texture is memory plus a descriptor, and titles alias memory freely ("memory
  aliasing": never viewed at once; "data aliasing": the same bytes in another format). The Series
  S title gets 7.8-8.0 GiB of GPU memory in all.
- **Reference** (ref\lobomfz--victory-xmem, victory-gpu resource.rs `let_go_idle`, host.rs
  `vram_keep`/`vram_plan`): one host copy per title texture; a copy goes when the title releases
  it, or when nothing holds it (no list, no descriptor slot) and it was idle; how long idle counts
  follows the whole card's use, with room kept for render targets not made yet.
- **Ours until now** (video-memory.md): one limit for textures alone, 19/20 of the least of the
  budget, the card's room and the commit room, checked when a texture is made and once a second.
  Everything else (targets, lazy tiles, ray tracing, scratch, the driver's) is made without a
  check, so the card goes over while textures still fit their limit.

### The model

Three kinds of video memory:
1. **What the console has too** (render targets, ray-tracing structures, the title's buffers):
   made when the title asks, never dropped by us.
2. **Copies the PC needs** (texture copies, lazy tiles): a cache of title memory. A copy may
   exist only while the title holds that memory; within that, it is kept while there is room.
3. **Copies nobody can read** (a texture whose memory the title gave away): none.

### The steps (one batch, one run)

1. **Copies of memory the title gave away go at once** when idle (4 frames, so no list in flight
   uses them), at every look, not only over a limit. Expected: -0.85 to -1.7 GiB.
2. **One limit for the whole card.** Room = the least of DXGI's budget and the card's room
   (local segment size less what other processes hold, as measured now). The cache (kind 2) gets
   what kinds 1 and the driver's leave, less the largest growth of kind 1 between two looks seen
   in the run: measured, not a fixed share. The 19/20 goes.
3. **Looked at each frame** (numbers only, no walk), not once a second, so a burst of targets or
   ray-tracing builds is answered by dropping the least recently used cached copies in the same
   frame.
4. **The memory line gives the three kinds and the room**, so every run shows the model's numbers.

### RAM (run 196 at the world: 23.3 GiB committed, 2.1 GiB of 23.9 GiB free)

| Where | RAM |
|---|---|
| The game's own (its physical pages 5.0 GiB, allocations 3.0 GiB) | 8.1 GiB |
| Our video memory Windows moved out (shared 7.3 GiB less our RAM buffers 2.7 GiB) | ~4.6 GiB |
| The driver's: command memory 1.2 GiB, heaps 1.9 GiB | 3.1 GiB |
| Ours: uploads 1.1 GiB, our C++ heap 0.9 GiB, lazy tiles 0.4 GiB | 2.4 GiB |

The moved video memory is the largest part we cause; the steps above remove it. The rest is
measured in the same run (the memory owners line) before anything is changed for it: the uploads'
ring after the world's load, our C++ heap (its owners named by a sampled profile first), the driver's
command memory against the commands a frame (~80,000).

### Run 197 and the design as built (2026-12-11)

Run 197 (the first version: CPU view unmaps as the signal, a measured margin) failed: no copy went
for given-away memory (the game changes its GPU mappings through its page table, not CPU views),
the margin (one frame's 2.2 GiB jump) dropped 44,718 copies of which 43% were asked for again
within 60 s, and ray tracing grew to 3.3 GiB. The device hung in 4b1180d5 (a ray-tracing walk).

The user's direction: do what the Xbox version does. On the console there is no drop system: the
game's own streaming keeps its textures within its Series S budget by mapping pages, writing
descriptors, and unmapping. So our copies follow the game:

- **A copy exists while the game has the texture**: its GPU page table maps the memory and one of
  its descriptors names it. Signals: `map_gpu_pages` (gpu_memory.cpp; only a real change, the same
  pages mapped again are none) and the CPU view listener call `bindings_title_memory_gone`;
  native_views.cpp's `set_source` calls `bindings_view_unnamed` when the last slot copying a view
  lets go. At each frame's end (`bindings_frame_ended`, `drop_given_away`) a texture so marked goes
  once idle 4 frames if the game holds nothing of its memory ("the game unmapped its memory") or
  no descriptor names it ("no descriptor of the game's names it").
- **Ray-tracing structures** follow the same GPU page-table signal (`rt_title_memory_gone`), as
  they followed the CPU views before. Render targets already match the game's (2.2 GiB for 2.1 GiB
  of its memory).
- **Our limit is only a safety net**: the least of DXGI's budget, the card's room and the commit
  room, no share kept ahead, looked at each frame (`look_at_room`). A texture in use may go up to
  the card's room. It should not fire; the drops "the budget" count it.

### Runs 198 and 199 (2026-12-11)

- Run 198 (copies dropped on GPU page-table changes and when no descriptor heap named them): the
  safety net never fired and the card stayed under the budget (14.2 of 14.3 GiB, nothing moved to
  RAM). "The game unmapped its memory": 31,749 drops, 8% asked for again within 60 s (right). "No
  descriptor heap names it": 50,465 drops, 42% asked for again: wrong, as the game keeps texture
  descriptors in plain memory too. That rule is removed; copies follow the game's memory only.
- Run 199 (that rule gone; 24ea80d5 skipped for one run): reached the cell (frames 3200, 3400),
  4.9-5.1 frames a second. "The game unmapped its memory" 30,499 drops (14% back). Still over the
  budget at the end (15.4 of 14.3 GiB), for two measured reasons:
  1. **The pool's free tiles**: 1.2 GiB free, spread over 110 chunks of 64 MiB, none empty, so none
     given back; the safety net subtracts free tiles from usage and saw 14.2 GiB. To do: the net
     counts real usage, and the emptiest chunks drain (no new textures placed there, their idle
     textures let go, the chunk given back): the reference's draining blocks (victory-xmem
     host.rs `vram_plan`, pool.rs).
  2. **Overlapping copies**: 5.6 GiB on the card for 4.9 GiB of the game's memory (the game has 4.6
     GiB in all); 4.1 GiB of it are textures over memory another texture also covers (the GDK's
     memory and data aliasing). The "memory reused" rule churns: 14,312 drops, 71% asked for again
     within 60 s. To design from the census of which overlaps are live at once.
  3. 1.3 GiB of copies whose memory the game holds nothing of were never signalled: another
     release path to find (CPU-committed memory freed with VirtualFree/XMemFree is the candidate).

### What the run must show (one run to the cell, ~10 minutes)

- GPU local never over the budget; shared only our windows, uploads and the driver's (no moved
  memory).
- Copies of given-away memory: ~0 after 4 frames.
- Named textures dropped for room: 0; drops made again within 60 s: under 1%.
- No device loss; frame rate at the world at least run 196's 4.4 a second.

### Not memory (measured in run 196, separate work)

- **The frame rate is bound by our CPU work:** ~4,700 ExecuteIndirect a frame at 54 us, ~9,000
  native table bindings at 21 us (AMERICAS_CPU_TIMING).
- **24ea80d5** (CS_ScreenProbes_ActivateRays, flattened): 57 ms a dispatch, ~40% of the GPU time;
  the lift worker makes a faster form.

---

The earlier plan (2026-12-03):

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

## Lifted mode (2026-12-08, runs 9-15)

Lifted programs read memory only through views the host makes (`host_buffer_at`, root views
`host_root_address`, vertex and index buffers), never through the page table, so in lifted mode:

- **Window parts are the default** (`AMERICAS_WINDOW_PARTS=0` turns them off): a sized view opens
  a 2 MiB part (`kViewPart`), a root view, which has no size, a part reaching 64 MiB or to its
  allocation's end (`kRootReach`). Opening a part brings its pages into the working set (VMMap,
  run 11), so parts stay small.
- **Lazy-pool tiles on demand** (`AMERICAS_LAZY_TILES=all` gives every mapped page one): a page
  gets a tile only when a host view reads it (`want_lazy`).
- **The mirror of the title's GPU addresses**: reserved buffers over the title's GPU address space
  in 1 GiB segments (offset = the title's GPU address), whose pages map onto the same tiles as the
  lazy-pool copies (`want_va`, `remap_va`, an aliasing barrier after the copies). The copies are
  laid out by pool page; a buffer at consecutive GPU addresses lies on pool pages in any order, so
  views into the copies read the wrong bytes past their first page (runs 11, 12: mesh draws with a
  root SRV hung the GPU). The same idea as lobomfz--victory-xmem's victory-gpu `shadow.rs`. One
  buffer over all 1 TiB lost the device at once (run 13), 4 GiB segments did too (run 15,
  DXGI_ERROR_INVALID_CALL); 1 GiB segments hold the geometry heaps once a root view reads the whole
  run the title maps (run 14 read only 64 MiB of it). A root view's run is every page mapped from it
  on in a row, to the segment's end, and grows as the title maps more (`va_root`).
  - **Segments overlap by half (2026-12-10, run 96).** End to end, a root view near a segment's end
    had no room. Run 96 hung there: a page fault at 0x78ca50000, which is "0 B past the mirror's
    segment 28" (title 0x700000000-0x740000000). It came from a lifted mesh program's ExecuteIndirect:
    its root view read on across the title's 0x740000000, which lies in another buffer elsewhere in
    the host's address space. On the console that memory simply goes on.
  - Segments are still 1 GiB (the size the device takes), but one now starts every 512 MiB.
  - A view takes the segment that starts last at or below its address, so at least 512 MiB of the
    title's addresses after it are in one buffer.
  - A page is shown in each segment views have landed in that covers it (two at most: `va_used`;
    `va_tile` and `va_root` are kept by page and segment parity). A segment new to views gets the
    pages already asked through the other one.
- **Idle pool buffers go after 1 s** (`kPoolIdleMs`), besides the pressure rules.

| | run 9/10 (translated binding) | run 12 (110k) | run 14 (~113k) |
|---|---|---|---|
| shared GPU memory | 5.9-6.0 GiB | 1.9 GiB | 2.4 GiB |
| title memory opened as windows | 4.4 GiB (whole allocations) | 542 MiB | 872 MiB (493 MiB in RAM) |
| RAM under targets (private) | (run 11: 805 MiB) | 157 MiB | 275 MiB |
| lazy tiles (video memory) | 2.2 GiB | 832 MiB | 1.0 GiB |
| staging buffers (video memory) | 572 MiB | 12 MiB | 13.6 MiB |
| upload buffers (RAM) | 338 MiB | 179 MiB | 136 MiB |
| null buffer views | 567k | 23k | 37.6k |

Left: free RAM is still low at the world (535-700 MiB, working set 8+ GiB); texture churn (137k
textures made, 14.9 GiB in all, and the native heap scan's cost); the parts' ~500 MiB in RAM.
The memory line measures residency (`QueryWorkingSetEx` per 64 KiB) of opened title memory, the
pool and the memory under targets, and counts the mirror's pages asked but not shown (the
committed pool's, lazy without a tile, unmapped).

### Native heaps and the hangs (runs 16-21)

- **Texture slots copy the translated heap's views** (CopyDescriptorsSimple), so an evicted
  texture is released only after every copy is null: each copy is registered (`n.copies`), the
  upkeep nulls them in numbered passes (`native_release_epoch`), and an eviction waits for a pass
  begun after its mark (`native_release_mark`), then for the table version and the GPU fence.
- **What a held list may still use goes through `bindings_release_after_lists`**: replaced host
  heaps (and shadows' slots in them), pipelines (host, split, console parts). They go once no list
  begun before the release is held and the GPU passed a fence.
- **Shadow heaps** (`make_shadowed`) give a list a snapshot of slots it uses while the title
  rewrites them (`native_record_shadows`).
- **Bindless**: lifted programs index heaps from data (`createHandleFromHeap`). A page fault at
  an address no allocation owns is checked against our objects (`set_fault_namer`: host heaps,
  their ends, windows, mirror segments, the page table) in the DRED report.
- **The title's 185 MiB of physical pages** hold its view heap (1,245,184 descriptors, 38 MiB) and,
  from +11 MiB, a 174 MiB buffer (UAV, indirect arguments) overlapping the heap's last 27 MiB: the
  GPU writes descriptors there. The title cuts the reservation into five placeholder pieces
  (10, 1, 27, 47, 100 MiB) and maps the allocation rotated: pages 0-2351 from +38 MiB on, pages
  2352-2959 at +0 (run 22's trace). So the buffer lay on two runs of the committed pool and every
  view of it was null. The committed pool's pages now have slots: an allocation takes one free run
  of the pool when there is one, and its pages take the slots in the order of the title addresses
  they are first mapped at, counted from the start of the reservation the pieces were cut from
  (`place_fresh`, `Region::origin`; only pages never mapped or written move).
- **The pixel program 106080d5 (mesh 40d280d5, 27 groups) faults at about 115k storage requests**
  in runs 18, 20 and 21, at an address 3 GiB past the host view heap: a heap index of ~100
  million. Its 64 heap indices come from t36 (the 174 MiB buffer: a null view, zeros, through run 22),
  stride-100/128 buffers, constants and phis with `undef` incoming.
- **Next (2026-12-08, after run 22):** run 23 with the reservation-anchored slots (the 174 MiB
  buffer should be reachable: no "buffer not reachable: <its address>" line; the trace
  `pages mapped at ... moved N` shows the moves), `AMERICAS_DESCRIBE_DRAWS=106080d5cbaffe03`
  (now with the root constants: t36's offset is constant 1 of p4) and, if it still faults,
  `AMERICAS_D3D12_GBV=106080d5cbaffe03` (GPU-based validation names a bad heap index).
  Run 22 (the debug layer on) lost the device at 111k on another draw (programs d62380d5 /
  000080d5, 2 groups, no page fault reported); the layer also found an amplification program
  reading a raw view of the pool window as a structured buffer of stride 68, and a window opened
  over reserved (uncommitted) title memory (OpenExistingHeapFromAddress1, 1.6 MiB at
  0x6F74600000). The two described draws of 106080d5 read t36 at 0x347fc70 and 0x33d4180.
- **Tile mappings onto a heap opened from an address** (OpenExistingHeapFromAddress) remove the
  device (DXGI_ERROR_INVALID_CALL, RX 9060 XT, tier 4; scratch test): the committed pool can only
  be reached through its window, by consecutive pages.
- **The 106080d5 fault's cause (worker, lift-rest 4cbbe33):** the lifter read the kept bool of
  `s_andn2_b64 vcc, exec, vcc` after writing VCC, so the branch went the other way: the record
  block (stride-100 buffer) ran with no record loaded and sampled heap[a stale register] (the
  0x18500000 phi). The same instruction is in 1,867 lifted containers (PS 1,200, MS 353, CS 130,
  VS 10); those are lifted and installed again (`lift-install\andn2`, the list in
  `containers.txt` there: the GDK dump's `s_andn2_b(64|32) vcc(_lo), exec(_lo), vcc(_lo)`).
- **Run 25** (GBV on 106080d5's lists: drawn, no report) lost the device at 111k on another
  program: compute e6be80d5 (CS_BatchCullPreSkinnedMeshlets, container e63924b0, no andn2), run
  by ExecuteIndirect, page fault at heap slot 11,671,808 (318 MiB past the host view heap). Its
  heap indices are data: a list entry at t77's base + groupId*4 picks a 24-byte record whose word
  0 & 0xFFFFFF is the index (and cb0[0].y/.z/.w). So the record data or the group count (the
  indirect arguments, copied from 0x2ce5fdc0) is wrong when it runs. AMERICAS_DESCRIBE_DRAWS now
  describes lifted dispatches too (their description names a compute program by its marker's
  words: `03ff6bba2f856100`).
- **The slow boot (run 25, `AMERICAS_SAMPLE=10`): the heap scans before submissions took 189 s
  of the first ~9 minutes (one scan 16.4 s), 167 s of it looking up or making texture views**
  (`image_of` → `bindings_image_views`), under the native heaps' lock and the bindings' lock. Each
  new T# walked every image four times (`bindings_image_views` twice, `add_from_descriptor`,
  `add_texture`) and every host texture (`host_depth_covering`, a lock and an object lookup each,
  only to log 64 lines). The title's threads making views waited on those locks
  (`native_note_buffer`: up to 51% of a thread's time, `bind_texture_view`), its loading thread
  on them, and the CPU, GPU and disk sat idle. Now the images have an index by T# (`ImageList`),
  `host_depth_covering` walks the depth textures only and is not called once its log is full, and
  the title's buffer views have a lock of their own (`Native::buffers_lock`), so making a view
  no longer waits for a scan.
- **The PC reset at 17:23 (2026-12-08), during `prebuild -What lifted-used`:** no crash dump and
  nothing in the System log (Kernel-Power 41 only). Today's nine GPU timeouts (LiveKernelEvent
  141, `WATCHDOG-*.dmp` 12:25-16:14) are runs 16-25's device losses, to the second. When the
  prebuild was started again, the worker's `check.py --stage ps` ran `am-shaders lift @names.txt`
  (build `lift-child`) at 28.5 GB private in one process; with the prebuild beside it the machine
  reached 40.2 of 45 GB committed (24 GB RAM, 1.3 GB free). Most likely the same at 17:23. The
  worker is to size the lift's parallel work by the free memory Windows reports and fix what holds
  it. The dashboard also took the prebuild (`americas --compile`) for a game run: it no longer does.
- **The losses at about 112k storage requests (runs 25-32, 2026-12-08 night): stale views.** Every
  run lost the device at the world's first big load, a page fault at a wild heap index in a
  different compute program each time. Three causes, found in order:
  1. *DRED named the wrong program for indirect dispatches.* Each ExecuteIndirect's name was noted
     before its dispatch, which is skipped when the program has no host pipeline (12 programs runs
     dispatch are not lifted); every later ExecuteIndirect of the list took the name before its own
     (runs 29-30 named dispatches of 0 groups). Now named as recorded (`record_indirect`). A
     pipeline's program: `cache\shaders\dxil\rt6\cpipe-index.tsv` maps its blocks hash to it.
  2. *Structured views off their stride* (819 UAVs null, their writes lost; 1,507 read-only views
     on copies refreshed only before submissions, 7.4 GiB copied): windows start at 2 MiB, the
     console's V# anywhere, and D3D12 starts a structured view at a whole element of its buffer.
     Now a buffer is placed on the window's heap at the 64 KiB boundary below the view where its
     first element starts (`host_aligned_buffer_at`): the view reads and writes the title's bytes in
     place. Run 30: 484 such buffers, 1 view left (stride 64 at an address 16 past 64), copies
     alive 135 instead of 1,507 and 35 MiB copied instead of 7.4 GiB.
  3. *A constant buffer off 256 bytes, filled by a GPU copy.* The deterministic fault (runs 30-32:
     the same address, list position and program `1c5d80d52445fe03`) read a texture's heap index
     from cb15 (row 33) at `0xdea510b40`; the title stages its constants in a ring and copies them
     on the GPU into its buffers before the dispatch. The shadow (D3D12 needs CBVs on 256 bytes)
     was refreshed before the submission, before that copy ran: it held what the memory held before,
     a pointer (`1087191324` as an index); the GPU snapshot showed `10773` there when it ran. Now
     each lifted draw and dispatch refreshes its shadows in its own list first, once per list and
     again after each GPU copy or fill of title memory the list records (`native_make_tables` with a
     list, `native_title_written`). Run 33 passed 123k. Its loss: a shadow's own buffer let go
     while a list recorded but not yet submitted still copied into it. Waiting for the lists held
     queues keep (`bindings_release_after_lists`, run 34: 141k) missed lists still recording or
     closed and not yet submitted; now each list's allocator holds the shadows it used
     (`Allocator::keep`, `Shadow::users`) until the GPU is past it, and a shadow's place or buffer
     goes only when none holds it.
  Still open: GPU writes by dispatches (UAVs) into memory a later draw reads through a shadow are
  not tracked (only copies and fills); the 12 programs not lifted are skipped (their consumers read
  what is there).
- **Run 35 (2026-12-08, 19:32): no lost device; out of host memory at 137k.** Process commit rose
  from 17 to 31 GiB in the 20 frames before (working set flat at 16 GiB), 1-2 GiB of new private
  allocations every look, mostly 15.8 MiB blocks (amdxc64.dll's, as on 11-27) and some 128 MiB
  write-combined ones; one thread ran in amdxc64.dll for the whole 260 s of the world load; a
  `bad_alloc` in `apply_title_writes` ended it. Run 34 had reached 27 GiB at 141k. Next run with
  `AMERICAS_WATCH_COMMITS=1` (now sampling every 64th block after the first 6, and write-combined
  commits of 32 MiB and up) to name the caller.
- **Texture churn while the world loads (run 35).** 165,403 textures made in all (19.8 GiB, 22.8 GiB
  of uploads) for 16,000 alive. Two causes found:
  1. *A texture that cannot fit dropped thousands that could.* A 16.0 GiB texture asked for in a
     15.1 GiB budget dropped 19,099 of 20,679 textures; 10,500 were asked for again within 8 s and
     made again; it was not made all the same (a 7.8 GiB one later dropped 1,480). Now a texture that
     does not fit even with every idle texture gone drops none and is said once with its T#, and the
     budget is checked against what its copy takes (from its first held level with levels on
     demand), not the whole texture. `drop_least_used` takes the dropped images out of the table in
     one pass (one pass a texture walked every image for each).
  2. *"Memory reused": 121,257 drops, 83,718 made again within 60 s.* add_texture drops a dirty
     texture another one overlaps; neighbours that overlap only by our layout's size (256x256 BC1
     textures 40 KiB apart, 80 KiB each by our layout) take turns dropping each other. Now a
     dirty texture another overlaps is kept when it is still in use (drawn within 4 frames or
     protected for 60 s after a drop) and when it has not changed; a drop records the address so
     the texture made there again is protected. Runs 38-41: about a sixth of the drops. Open: check
     the layout's size against the console's for these.
  3. *Garbage T#s.* Heap slots never written by the title read as T#s with all-ones words, image
     formats past 191 (run 37: 247, 248) or 3D sizes past D3D12's (4045 wide): none is made now.
- **Who commits the memory (runs 38-41).** A sampled live-heap profiler (`AMERICAS_WATCH_COMMITS=1`:
  every 1 MiB of `RtlAllocateHeap`, frees and reallocations hooked, the top stacks every 2 s) and
  the thread sampler (`AMERICAS_SAMPLE=10`, now 64 frames deep and naming our first frame under a
  driver's, `<<<`) both name one caller: AMD's driver (amdxc64.dll) compiling a large lifted
  compute program in the game, `cached_compute_pipeline` -> `CreateComputePipelineState` in the
  large lane (DXIL over 256 KiB), minutes on one thread and 4.4 GiB live from one stack (run 38).
  The large ones dispatched: `3db480d5...` (510 KiB DXIL) and `24ea80d5...` (421 KiB). They were not
  in the pipeline library because the re-lift came after the last prebuild: `prebuild.ps1 -What
  lifted-used` builds them outside the game (HANDOFF section 2).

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

# Video memory and this card's features: a ranked plan

*Research note, 2026-12-01. No code was changed. Sources: our code (`src\runtime\d3d12x\`,
`src\runtime\present\host_gpu.cpp`), the logs of runs 1130-* and 1201-0429, a standalone
`CheckFeatureSupport` probe run on this PC (results in the appendix), the SDK docs' pages on
graphics memory, page mappings and the GPU's queues, and the furthest reference's GPU back end.*

**This PC:** RX 9060 XT (RDNA 4), 15.9 GiB of video memory, DXGI local budget 15.1 GiB with
nothing running (14.6 GiB during runs), shared budget 7.3 GiB; i7-7700K, so PCIe 3.0 x16 to the
card (about 13 GB/s in practice); 16 GB RAM, 48 GB page file; Windows 11 26100, the built-in
D3D12 runtime (no Agility SDK in our build), AMD driver 32.0.32029.2010.

## 1. The short answer

* **About 5.75 GiB of the "~8 GiB uncounted" video memory is the lazy-pool copies.** Run
  1201-0429 made 98 of them (64 MiB each, the whole 6.1 GiB pool): 92 in video memory, 6 in
  system memory. None is ever freed. Most of the rest is ours too (swap chain, the split
  scratch, indirect argument buffers, the 64 MiB page table) or the driver's.
* **Most of the slowness in our own code comes from churn.** 95,930 textures were made
  (34.3 GiB) and 30,213 buffers (30.1 GiB) by frame 2196 of that run, each one a committed
  resource. On this card a committed texture costs 0.45-0.65 ms to make and 0.2 ms to free. A
  texture placed in a heap we already have costs 12-20 µs, and 1-2 µs to free (probe, appendix).
  The textures churn because the lazy copies and the render targets fill the card. The
  texture-budget code (a cap of a quarter of the budget, and the oldest tenth dropped each
  second above 95 %) then throws out textures that are still in use. Textures that are not
  made read as black. That is one plausible cause of the black lighting target (HANDOFF §4).
* **There is no resizable BAR.** `GPUUploadHeapSupported` is 0 and making a `GPU_UPLOAD` buffer
  fails (E_INVALIDARG). Every upload has to go through an upload heap and a copy, over PCIe 3.0.
  So copies we do not need cost a lot here, and a copy queue that overlaps them with drawing
  is worth more here than on newer PCs.
* **The built-in runtime already gives us what we need:** shader model 6.8, `ID3D12Device14`,
  enhanced barriers, tiled resources tier 4 (47 address bits per resource), work graphs 1.0,
  ExecuteIndirect tier 1.1, mesh shaders, 64-bit atomics on typed and heap-indexed resources,
  and 8 compute and 8 copy queues. We do not need an Agility SDK for any item in this plan.
* **Every console queue runs on one host queue, one after another.** The game makes 1 direct
  queue, 4 compute queues and 1 copy queue. We run them all on the host's single direct queue,
  behind one fence and one submission lock. The card has the hardware to run compute beside
  graphics and copies on its DMA engines, and we use none of it. In the traced frames of run
  1130-2153, every one of the compute queues' 64 lists and 64 signals was held, and the direct
  queue's went at once. Each held list ran on the one queue only after every direct list
  submitted before it. Section 3, item 2 shows where the code serializes and what overlap
  takes.
* **Fences and memory values make a round trip through the CPU.** The value writes the GPU
  makes at the bottom of the pipe (fence signals, `WriteValue`) are done by a CPU thread once
  the host fence has passed. The game's CPU waits on those values. The card can write them
  itself (`WriteBufferImmediate`, all four modes supported) into title memory it already sees.
* **How busy the GPU is in the world has not been measured.** In the menus it was busy about
  1 % of the time (`gpu timing:` 17-69 ms of GPU work per 5 s). With one queue the GPU waits on
  the CPU at every held list, so its idle time partly comes from the serialization itself.

| # | What | Gain | Risk |
|---|---|---|---|
| 1 | Lazy-pool copies only for pages the GPU reads as raw memory | several GiB of video memory (measure first); ends the texture churn | medium |
| 2 | **Async compute and copy queues:** the console's compute and copy queues on host compute queues, the upkeep on its own queue, waits on the GPU instead of the CPU | the overlap the console gets; console fences reach the CPU sooner; uploads overlap drawing | high (phased) |
| 3 | Textures placed in heaps; drop textures by last use, not by age; remove the fixed texture caps | ~70 s of one CPU thread per run (allocations); far fewer re-uploads | low-medium |
| 4 | Upload rings instead of a new upload buffer per flush; `CREATE_NOT_ZEROED`; batched barriers; binding table changed entry by entry (needed by item 2) | 12 ms per 96 MiB lazy flush; fewer CPU stalls and GPU barrier waits | low |
| 5 | GPU-written values (`WriteBufferImmediate`) for fence signals and memory values | console fences land when the GPU reaches them, not when the CPU sees the host fence | medium |
| 6 | Render targets that share title memory share one host heap (aliasing) | up to GiBs of the 4.0 GiB of targets (measure first) | high |
| 7 | Textures as reserved resources, with only the mips the title holds backed | part of 1.8-2.4 GiB of textures | medium-high |
| 8 | Copies in video memory of the hot title windows the GPU now reads over PCIe | GPU time on raw reads of those windows | medium-high |
| 9 | Native packed 16-bit math for the console's `v_pk_*` instructions | twice the FP16 rate in shaders that use them | medium (recompile) |
| 10 | Residency priorities and the budget-change event | handles overcommitted video memory more gracefully | low |
| 11 | Wave-size ranges (SM 6.8), ExecuteIndirect 1.1, work graphs, the game's shading rate (VRS) | shader-side | low-medium |
| 12 | The console's page mappings as D3D12 tile mappings (no page table lookup in shaders) | every raw memory access in every program; video memory per 64 KiB page | very high |
| 13 | DirectStorage / BCPack on the GPU | CPU time in streaming (not measured) | medium |
| 14 | AMD's driver extension (AGS) intrinsics | small | medium |

Section 3b lists the other native paths of this card that we do not use.

## 2. Where video memory and upload memory go today

Figures are from run 1201-0429, frame 2188 (step 30 in the world): GPU local 14.2 of 14.6 GiB,
shared 6.1 of 7.3 GiB.

| Place (file: function) | Heap | Size, lifetime | How often | Notes |
|---|---|---|---|---|
| `gpu_memory.cpp: GpuMemory::start` page table | DEFAULT | 64 MiB, for good | once | 16 Mi R32 entries for the 40-bit space |
| `gpu_memory.cpp: start` shader-visible heap | descriptor | 65,536 slots, for good | once | windows from the bottom, texture views from the top |
| `gpu_memory.cpp: open` windows over title allocations | opened existing heap (system memory, pinned) | 1.1 GiB + 2.1 GiB + many 64 KiB ones, for good | at first GPU use | count against the **shared** budget; shaders read them over PCIe |
| `gpu_memory.cpp: open_pool` window over the physical pool | opened existing heap (system) | 1.0 GiB, for good | once | shared budget |
| `gpu_memory.cpp: lazy_window` lazy-pool copies | DEFAULT (else CUSTOM L0) | 64 MiB per chunk, **never freed** | when first mapped | 92 in video memory = **5.75 GiB**, 6 in system |
| `gpu_memory.cpp: flush` page-table entries | UPLOAD committed | the changed entries, until its fence | **every submission** that changes the table | a new committed resource each time |
| `gpu_memory.cpp: record_lazy_copies` | UPLOAD committed | up to 96 MiB (`kLazyUploadBytes`), until its fence | every submission with dirty lazy pages | made and mapped in 11.9 ms at 96 MiB (probe); one barrier pair per chunk |
| `bindings.cpp: add_texture` title textures | DEFAULT committed | the texture, until dropped | 95,930 made in the run | 3,301 alive (1.8 GiB); every mip backed, held or not |
| `bindings.cpp: add_texture` target copies | DEFAULT committed | for good (while the target lives) | 31 | 218 MiB; copied after each pass into the target |
| `bindings.cpp: upload_buffer` / `staging_buffer` | UPLOAD / DEFAULT UAV, pooled by power of two | until the fence, then pooled up to 256 MiB per kind | every upkeep | 30,213 buffers made (30.1 GiB): the pool cap and power-of-two sizes miss often |
| `bindings.cpp: ensure_table` binding table | DEFAULT UAV | grows by doubling; outgrown ones kept for good | rarely | |
| `bindings.cpp: flush` table upload | UPLOAD (pool) | the whole table, every change | most upkeeps while loading | the whole table is rebuilt (`build_bindings`): 70 ms per upkeep in run 1130-2122 |
| `host_resources.cpp: host_texture` targets and depth | DEFAULT committed | while the console resource lives | 1,199 ever | 1,189 alive = **4.0 GiB**; one per console resource, no aliasing |
| `list.cpp: split_scratch`, indirect argument buffers, query readbacks | DEFAULT / READBACK | grow, kept | rarely | small |
| `resource.cpp: create_committed_resource` / `create_placed_resource_at` | title memory (`xmem_alloc` / the title's address) | the console's own | — | no host memory; a target's host copy is made in `host_texture` |

Counted alive in the memory line: ~6.5 GiB. Add the lazy copies (5.75 GiB) and the 64 MiB page
table and that is ~12.3 GiB of the 14.2 GiB in use. The rest (~1.9 GiB) is the swap chain, the
presenter, the split scratch, the indirect buffers, pipelines and the driver's own memory.

**Copies we could avoid:**
* A title texture in the lazy pool is in video memory twice: once as raw bytes in the lazy
  copy and once as the host texture. Its upload does not even read the lazy copy:
  `begin_upload` uses the GPU path only where `gpu_sees` is true, and `gpu_sees` is false for
  lazy copies. So the raw copy of a page that holds only texture data is never used.
* Each flush makes a new committed upload resource for the page-table entries and another for
  the lazy pages: one kernel allocation, zeroing and freeing each time.
* `record_lazy_copies` issues a COMMON↔COPY_DEST barrier pair for each chunk it touches.
  `gpu_memory.cpp: flush` and `bindings.cpp: end_upload` / `flush` do the same per resource.
  Buffers move into and out of COPY_DEST implicitly (promotion and decay), so the buffer
  barriers are not needed at all.
* The whole binding table is uploaded again whenever anything in it changes.

## 3. Ranked plan

Every size below comes from what the system reports (DXGI's budget and use, the commit limit,
the core count), with a small reserve. None of the items adds a fixed cap.

### 1. Lazy-pool copies only where the GPU reads raw memory
*Files:* `gpu_memory.cpp` (`lazy_window`, `pool_entry`, `map_gpu_pages`, `LazyChunk`),
`resource.cpp` (`create_placed_resource_at`: what the title places at an address).
* **Measure first:** for each lazy-pool page, record whether every GPU address it is mapped at
  lies inside a placed **texture** that is not a render target and has no UAV. Log those pages'
  share of the pool in the memory line.
* Then: such texture-only pages get no copy. Their page-table entry is 0, which is safe
  because no translated program reaches a texture's memory through the page table: image
  instructions go through the binding table to the host texture. Make the copies per page or
  per run of pages, not per 64 MiB chunk. Free a copy when every mapping of its pages is gone.
* Be conservative: a page also mapped under a buffer, a UAV texture or an unknown address keeps
  its copy. The code's own notes say why: a page the GPU reads that has no copy reads zeros,
  and a shader that loops until a count it reads (the shadow cascades) hangs the GPU.
* *Gain:* the texture share of 5.75 GiB, likely several GiB. Room in video memory ends the
  texture drops described in item 3, and with them perhaps the black lighting target.
* *Risk:* medium (classifying a page wrongly gives zeros). *Other hardware:* the same code
  everywhere; it helps most on cards with less memory.

### 2. Async compute and copy queues (first-class)

**What the console does** (the SDK docs' GPU overview and synchronization pages): the graphics
command processor and the compute command processor fetch and run work in parallel. The compute
side has 4 pipes of 8 queues, and each `D3D12_COMMAND_LIST_TYPE_COMPUTE` queue is one of them.
Async compute fills shader units that graphics leaves idle while its fixed-function stages
stall. The docs' performance advice puts copies, simulation, BVH builds, ray-traced shadows, AO
and the previous frame's post-processing on async compute. They add that the title may even
present from a compute queue. Page mappings may be changed on graphics and copy queues, not
on compute queues.

**What the game asks for** (run 1201-0429): `CreateCommandQueue` type 0 (direct),
`CreateCommandQueueX` four times with type 2 (compute) and once more with type 3 (copy).
In the traced frames of run 1130-2153, the compute queues submitted 64 lists and 64 signals.
Every one of them was "held" (41 behind earlier ops, 23 not ready: a memory-value wait not yet
met). The direct queue's 28 went at once.

**Where we serialize today** (each of these is one-queue code):

| Place | What it assumes |
|---|---|
| `present\host_gpu.cpp: make` | one `D3D12_COMMAND_LIST_TYPE_DIRECT` queue and one fence; `submit`, `signal`, `done`, `wait` all on them |
| `list.cpp: submit_pieces` | one static `order` mutex; every submission is an upkeep list plus the title's lists, sent to that one queue; one `g_last_submitted` |
| `list.cpp: host_begin` (allocators, lists) | every host list is DIRECT, whatever the console list's type |
| `list.cpp: split_scratch` | one scratch and predicate for all lists, which is safe only because "the console's queues all submit to the host's one queue, in order" (its comment) |
| `list.cpp: wait_ready`, `ValueWriter::pending_meets` | a memory-value wait counts as met by a write of work *already submitted*: the one queue runs the waiter after it |
| `list.cpp: after_submitted_work`, `write_value`, `ValueWriter` | console fence signals and `WriteValue`s are done on the CPU, once the host fence passes the submission that holds them |
| `queue.cpp: run_op` (`kWait`) | a console `Wait` whose signal is already issued passes at once ("the host queue's order does the rest") |
| `queue.cpp: queue_copy_page_mappings` | page mappings are applied at once on the CPU and reach the page table in the next upkeep, whichever queue submits it |
| `bindings.cpp: begin_upkeep`, `reclaim`, `Retired`, `Evicted`, `version_uploads` | the upkeep is a DIRECT list; buffers, dropped textures and table versions are freed by one fence value |
| `gpu_memory.cpp: flush`, `page_table_submitted`, `uploads` | page-table uploads freed by one fence value |
| `list.cpp` timing and statistics query heaps | one queue's timestamps |

**What overlap takes, in phases** (each phase is useful alone and can be tested alone):

*Phase A: the host's queues and a vector clock.*
* `HostGpu` gets the direct queue, one host compute queue per console compute queue the game
  makes, and an upkeep queue (compute type: it can copy and run the detile program). Each queue
  has its own fence. The card has 8 compute and 8 copy queues (probe).
* A "point in time" is a small vector: the last submitted value of each host queue. Everything
  that today stores one fence value stores this vector: `Retired`, `Evicted`,
  `VersionUpload`, `GpuMemory::Upload`, `UploadList`, and the allocators' fences. It is freed
  when every queue has passed its value (`done` takes the vector). Dropped textures and freed
  view slots must wait for every queue, because any queue's program can reach them bindlessly.
* `split_scratch`: one per host queue.

*Phase B: lists of the right type, on the right queue.*
* `queue.cpp: create_queue` notes the console type (desc word 0: 0 direct, 2 compute, 3 copy).
  The console's copy queue goes to a host **compute** queue: our copies of raw memory are
  compute programs (`am_copy_memory`, `am_copy_texels`, `am_fill`), which a copy queue cannot run.
  Native `CopyBufferRegion`/`CopyTextureRegion` work can later go to a real copy queue (item
  2-D).
* `list.cpp: host_begin` makes COMPUTE allocators and lists for lists executed on compute
  queues. The console list's own type is known when it is created (`create_command_list`).
  `host_use` keeps to the states a compute queue may use. Render targets and depth never leave the direct queue.
* Resource states across queues: buffers and UAV textures (made with simultaneous access,
  `host_resources.cpp`) decay to COMMON at the end of each `ExecuteCommandLists`, so they cross
  queues without barriers. Title textures are only read, from COMMON. With enhanced barriers
  (supported), the compute queue's lists use `LAYOUT_COMMON` / `COMPUTE_QUEUE_COMMON`.

*Phase C: waits on the GPU, not on the CPU.*
* Console `Signal` on queue Q: after Q's lists, signal Q's host fence and record that console
  fence value → (host queue, host value) (`queue.cpp: run_op`, `kSignal`).
* Console `Wait` on queue P for a value whose signal was issued on another host queue:
  `P->Wait(hostFence[Q], v)` before P's next work, instead of passing (`kWait`). A wait whose
  signal is not issued yet stays held on the CPU as today.
* A list's memory-value wait (`Wait32/64BitValueX`) that `pending_meets` answers with a write
  in a submitted list: return that write's (host queue, value) and wait for it on the GPU. Waits
  that only the CPU can answer (values the title's CPU writes, shader writes) stay as they are.
* The held thread (`run_held_queues`) then has far less to hold. Today it polls every 1 ms.
  Make it event-driven, woken by `queue_values_changed` only.

*Phase D: the upkeep on its own queue, ahead of the title's queues.*
* Today `submit_pieces` puts the upkeep list at the front of every submission on the one
  queue, under the `order` lock, so the PCIe copies (lazy pages, page-table entries, texture
  uploads) stall the direct queue. At ~13 GB/s, 96 MiB of lazy pages is ~7 ms. Submit the
  upkeep on the upkeep queue instead. The submission's own queue `Wait`s for the upkeep fence,
  which is a short wait because the upkeep is small and was sent first.
* The PCIe part can go one step further, as the SDK docs' "move copies to async" advice and the
  reference's optional copy queue do. A **copy** queue brings the bytes into a video-memory
  buffer of ours as soon as the upkeep is recorded, and the upkeep queue then copies inside
  video memory (the reference measured ~5 ms down to ~0.2 ms on its drawing queue).
* **The tables are the one hazard.** An upkeep that runs ahead must not change the page table
  or the binding table under another queue's work still running.
  * The page table: the console changes mappings on one queue's timeline, and the title
    synchronizes its other queues against that itself. So our upkeep applies a
    `CopyPageMappingsBatchX` in the issuing queue's order, not globally at once. Today it reaches
    the next upkeep of *any* queue's submission.
  * The binding table: today `flush` rebuilds and uploads the whole table. Running work on
    another queue could read a half-rewritten table. Change entries one at a time instead (item
    4): add an entry by writing its payload first and its key last; remove one by clearing its
    key. Free the textures behind removed entries only after every queue passes (phase A).
    Until that is done, an upkeep that rebuilds the table must first `Wait` for every queue's
    last submitted fence. That is safe, and only serializes while the table moves.
* The presenter (`present.cpp`, `presenter.cpp`) stays on the direct queue. The title's own
  fences order the frame's compute work before it (phase C turns them into GPU waits).

*Phase E: priorities.* The console's queue description is (type, flags, pipe index, queue
index). The SDK docs say compute pipes 1 and 3 are the higher-priority ones and 0 and 2 the
lower. The game asks for pipes 1, 2 and 3 (queue 0 each) and pipe 0 (queue 1). So the host
queues for pipes 1 and 3 get `D3D12_COMMAND_QUEUE_PRIORITY_HIGH` and the others NORMAL.
`GLOBAL_REALTIME` is reported supported, but Windows grants it only to privileged processes.

*How to see it working:* the Radeon Developer Tool Suite is already in `tools\rdts`. A Radeon
GPU Profiler capture of a world frame shows each queue's timeline, the idle gaps and the
overlap; `AMERICAS_TRACE_FRAMES` shows the CPU side (held lists and fence waits).

* *Gain:* the GPU time compute work can hide behind graphics (the console was designed for
  it). The CPU waits on the game's compute fences end sooner, because their work no longer
  queues behind direct work. The upkeep's PCIe copies leave the direct queue. How much of this
  shows in frames depends on how busy the GPU is in the world (measurement 3 in section 6). The
  latency gain does not.
* *Risk:* high, which is why it comes in phases. Phase A is low risk; phase B is medium (list types,
  states); phase C is medium (a wrong host Wait hangs, so log and time out as the held waits do);
  phase D is high (tables).
* *Other hardware:* every D3D12 device has compute and copy queues. Cards with less async
  capacity just overlap less. Keep `AMERICAS_ONE_QUEUE=1` as a diagnosis switch that runs
  everything on the direct queue, as today.

### 3. Texture churn: placed textures, use-based dropping, no fixed caps
*Files:* `bindings.cpp` (`add_texture`, the budget blocks, `reclaim`, `Evicted`, `buffer`,
`upload_buffer`, `staging_buffer`, `recycle`).
* **Place textures in heaps we make and keep** (`ALLOW_ONLY_NON_RT_DS_TEXTURES`,
  `CREATE_NOT_ZEROED`; the size of each heap follows the budget and what is in use), with a
  free-list allocator. Measured here: 12-20 µs to place and 1-2 µs to free, against 450-650 µs
  and ~210 µs for a committed texture. Over run 1201-0429's 95,930 textures that is about
  70 s of one thread. Do the same for staging and upload memory (item 4).
* **Drop by last use, not by age.** Today the drops take the oldest textures (`textures[0..k]`
  in creation order), and they fire every second whenever the card is over 95 % used. That is
  always the case now, so textures in use are thrown out and made again (dropped 56,505;
  32,657 of them for the budget).
  * Phase A (no recompile): bump a texture when the title writes a view of it (`create_view_x`),
    when a miss names it, or when its memory is written. Drop textures whose console resource
    or memory is gone before any others.
  * Phase B (at the next batched recompile, with the user's OK): the binding-table lookup in
    translated programs stores the frame number into the entry's slot in a "last used" array.
    That is one plain store, not an atomic, and the upkeep reads it back like the misses.
* **Remove the invented caps** (HANDOFF rule 4): the quarter-of-budget texture cap
  (`AMERICAS_TEXTURE_BUDGET_MB`'s default), the 95 % trigger and the tenth dropped. Make room
  only when a new texture would not fit in DXGI's budget minus what is in use (the check that
  already precedes them), and drop only enough for it.
* *Risk:* low for placement. Medium for the drop policy: test that the world's textures stay
  put. *Other hardware:* heaps work everywhere. On resource heap tier 1, keep buffers, textures
  and targets in separate heaps, which this plan does anyway.

### 4. Upload rings, no zeroing, batched barriers
*Files:* `gpu_memory.cpp` (`flush`, `record_lazy_copies`, `Upload`), `bindings.cpp`
(`upload_buffer`, `staging_buffer`, `recycle`, `end_upload`, `record_gpu_uploads`, `flush`).
* Use one persistently mapped UPLOAD ring for page-table entries, lazy pages, the table and
  texture uploads. Retire it by fence, grow it when the bytes in flight need it, and never
  shrink it while it is in use. Do the same for a DEFAULT ring of staging memory. This removes
  the 30,213 buffers made and the 11.9 ms each 96 MiB flush pays today. The size follows the
  submissions in flight, so there is no fixed 256 MiB pool and no fixed 512 MiB in-flight budget.
* Make the resources whose content we write in full anyway with `D3D12_HEAP_FLAG_CREATE_NOT_ZEROED`:
  staging, upload, lazy copies (they are written whole before their first use) and textures.
* Barriers: drop the buffer transitions (buffers promote and decay on their own). For textures,
  put all of an upkeep's transitions into one `ResourceBarrier` call before and one after,
  instead of a pair per resource. With enhanced barriers (supported), buffer copies need only
  a sync and access barrier, and textures can stay in `LAYOUT_COMMON` for copies.
* Also upload only the changed entries of the binding table, not the whole table (70 ms per
  upkeep in run 1130-2122).
* *Gain:* CPU time on the submitting thread every upkeep; fewer GPU waits on barriers. *Risk:*
  low. *Other hardware:* all of D3D12; enhanced barriers are optional (keep the legacy path).

### 5. GPU-written values: fence signals and memory values from the card
*Files:* `list.cpp` (`collect_writes`, `ValueWriter`, `write_value`, `after_submitted_work`),
`queue.cpp` (`kSignal`), `gpu_memory.cpp` (`host_gpu_address`: a title address the GPU sees).
* On the console the GPU writes a fence's value into memory at the bottom of the pipe, and the
  title's CPU reads it (`GetGpuAddressX` hands out that address). We do these writes on a CPU
  thread after the host fence passes the whole submission. That is late by the rest of the
  submission plus the CPU's wake-up.
* `ID3D12GraphicsCommandList2::WriteBufferImmediate` (modes `MARKER_IN` / `MARKER_OUT`, all
  supported: `WriteBufferImmediateSupportFlags` 0xf) writes a 32-bit value at a point in the
  list. Where the destination is title memory the GPU already sees (a window), record it there,
  at the console's place in the list. 64-bit values take two writes, high word first. The CPU
  write stays for addresses the GPU cannot see.
* The console's fence objects keep their value in our memory (`Fence::value`, slot 12 gives its
  address). For the GPU to write them, that memory must be GPU-visible: put the fences' values
  in one buffer opened for the GPU.
* *Gain:* the title sees its fences when the GPU gets there, not after the whole submission and
  a CPU wake-up; fewer lists held. *Risk:* medium (ordering against the CPU's own writes to the
  same address; the waits' bookkeeping in `g_written`). *Other hardware:* `WriteBufferImmediate`
  is in every D3D12 device of the last years (OPTIONS3); fall back to the CPU write.

### 6. Render targets that alias on the console alias here
*Files:* `host_resources.cpp` (`host_texture`, `forget_host_texture`), `list.cpp` (the
console's barriers into host barriers).
* The game places resources at addresses (`CreatePlacedResourceX`). Where two live targets
  overlap in title memory, the console uses the same memory for both, with a discard or
  initialisation between uses. We make a committed resource for each. **Measure first:** add to
  the memory line the bytes of live targets whose title memory overlaps another live target's.
  The first 64 placed resources in run 0429 (at boot) do not overlap; the world is unknown.
* If they do overlap: give each range of title memory that holds targets one host heap
  (`ALLOW_ONLY_RT_DS_TEXTURES`, sized to the range), and place each target at its offset in it.
  On a switch between aliases, use the console's own barrier: its layout UNDEFINED is a discard
  (`D3D12_TEXTURE_BARRIER_FLAG_DISCARD` with enhanced barriers, or an aliasing barrier).
* *Gain:* up to GiBs of the 4.0 GiB of targets, if the world aliases. *Risk:* high. A missed
  discard shows the old contents; RDNA's compression metadata needs a discard or clear before
  first use. *Other hardware:* placed resources work everywhere.

### 7. Textures that back only the mips the title holds
*Files:* `bindings.cpp` (`add_texture`, `begin_upload`, `fill_upload`, the views' first mip).
* The game streams a texture's mips, small ones first, and often has no memory mapped for the
  large ones, or uses that space for the next texture. We back every mip. Make such a texture
  reserved (`CreateReservedResource`) and give tiles from our texture heaps only to the mips
  whose title memory is mapped. Do the tile mapping on the queue, before the upload that writes
  those mips, and start the view's `MostDetailedMip` at the first backed mip.
* *Gain:* part of the 1.8-2.4 GiB of textures, and less upload work. *Risk:* medium-high (views
  must never reach an unbacked mip; tiled resources tier 4 here). *Other hardware:* tier 2+;
  otherwise committed as now.

### 8. Video-memory copies of the hot title windows
*Files:* `gpu_memory.cpp` (`open`, windows), `bindings.cpp: check_live` (write watching).
* The windows over the title's 1.1 GiB and 2.1 GiB allocations and over the physical pool are
  system memory that shaders read over PCIe 3.0. Do what the lazy pool does now: per 64 KiB page
  the GPU reads, keep a copy in video memory and upload the pages the CPU wrote since (write
  watching already finds them). Memory the title asked for as write-combined is CPU write-only
  (its per-frame rings), so it never needs reading back.
* Only after items 1 and 3 have freed video memory. *Gain:* GPU time of every raw read of those
  windows; their pages also leave the shared budget (6.1 of 7.3 GiB now). *Risk:* medium-high
  (GPU writes to those pages must go back to title memory, as they do for lazy copies). *Other
  hardware:* the same.

### 9. Native packed 16-bit math
*Files:* `shader\translate.cpp` (`packed16` and the other 16-bit handlers), the compile flags.
* The console's packed FP16 instructions (`v_pk_add_f16`, `v_pk_mul_f16`, `v_pk_fma_f16`,
  `v_pk_max_f16`, ...) are translated today by unpacking each half with `f16tof32`, doing the
  math in FP32 and packing back (`am_f16`). The card has native 16-bit shader ops (probe:
  `Native16BitShaderOpsSupported` 1), and RDNA runs packed half math at twice the FP32 rate.
* Emit `float16_t2` math (compile with 16-bit types on) for packed ops. This is also closer to
  the console, which rounds each operation to FP16 rather than once at the end.
* *Gain:* shaders heavy in FP16 (post-processing, particles); unmeasured. *Risk:* medium: a
  translator change and recompile (the user's OK; batch it with other translator changes).
  *Other hardware:* SM 6.2 16-bit types; keep the FP32 path where they are not supported.

### 10. Residency priorities and the budget-change event
*Files:* `host_gpu.cpp`, `gpu_memory.cpp`, `bindings.cpp`, `host_resources.cpp`.
* `ID3D12Device1::SetResidencyPriority`: MAXIMUM for the page table, binding table, descriptor
  heaps, targets and the split scratch; HIGH for lazy copies; NORMAL for title textures; LOW for
  staging. When the card is overcommitted, Windows then demotes the right things to system
  memory instead of the page table.
* `IDXGIAdapter3::RegisterVideoMemoryBudgetChangeNotificationEvent`: react to budget changes
  (other apps) instead of finding out on the next texture.
* Do **not** `Evict` anything a bindless program can reach: we cannot know which resources a
  list touches. A program that touches an evicted resource page-faults and the device is lost.
* *Gain:* robustness under pressure; small speed gain. *Risk:* low. *Other hardware:* all.

### 11. Shader-side features (SM 6.8 and the newer tiers)
* **Wave size:** compute already declares `[WaveSize(32|64)]` from the console's program
  (`translate.cpp`). For lanes-form compute programs that never read another lane, SM 6.8's
  `[WaveSize(32, 64)]` lets the driver choose. The SDK docs note that a pixel wave64 takes twice
  the launch clocks of wave32. Pixel, vertex and mesh stages cannot declare a size; the masks
  form is written to be lane-count agnostic, so nothing is lost there. Small gain; needs a
  recompile (user's OK).
* **ExecuteIndirect tier 1.1** (supported): incrementing constants give the draw index the
  console's indirect draws pass in registers, without our splitting.
* **Work graphs 1.0** (supported): a later option for the dispatch chains we now split on the
  CPU (mesh dispatches over 65,535 groups). Low priority.
* **Variable-rate shading** (tier 2): the game's `RSSetShadingRate` is recorded and dropped
  (`commands.h` `kSetShadingRate`, "ignored: full rate"). Honour it with the host's
  `RSSetShadingRate` (and the game's rate image, if it binds one), so passes the game shades
  coarsely are not shaded at full rate. It matches the console and is low risk.
* **Shader model:** 6.8 on the built-in runtime; the masks form needs 6.7. Other hardware:
  Windows 10 tops out at 6.5 without an Agility SDK, so there we would ship one (D3D12Core.dll
  next to `americas.exe` plus the two exports).

### 12. The console's page mappings as D3D12 tile mappings (long term)
* The SDK docs describe the console's page mappings as page-table edits on the GPU timeline,
  copied from a source page pool in 64 KiB pages. Those are D3D12's tile mappings
  (`UpdateTileMappings` / `CopyTileMappings` on the queue) over a reserved buffer with a tile pool
  heap. This card gives a resource 47 address bits, so one reserved buffer can cover the
  console's 40-bit space. Raw views are reached by a 32-bit offset, so 256 views of 4 GiB each
  would cover it.
* *Gain:* every translated raw access loses its page-table load (one dependent load less, in
  every program). Residency becomes per 64 KiB page, and pages can be freed. *Risk:* very high: a
  translator change (recompile of everything, the user's OK), and a lot of mapping calls on the
  CPU. Tile mappings into heaps opened from title memory are not allowed (the reference notes
  that they remove the device), so pool pages would still be copies. Research only, after items 1-11.

### 13. DirectStorage, GPU decompression
* The game's storage requests are zlib and BCPack (`storage\dstorage.cpp`), decoded on our CPU
  workers. PC DirectStorage decompresses only GDeflate on the GPU, so it does not apply as is.
  Options, in order: measure the workers' share of CPU while the world streams (`AMERICAS_SAMPLE`);
  a BCPack decoder of our own as a compute program that writes straight into the host texture
  (skipping the CPU decode and the upload). DirectStorage's file queue only helps if reads, not
  decoding, are the cost. *Risk:* medium; *gain:* unmeasured.

### 14. AMD's driver extension (AGS)
* Most of its intrinsics are in SM 6.x now (ballots, lane reads, 64-bit atomics). The remaining
  ones are min3/max3/med3 (the compiler fuses `min(min())` anyway) and the shader clocks (the
  console's `s_memtime`). They need the driver-extension UAV pattern in our DXIL and tie programs
  to AMD. Last; only if a program needs the clocks.

### Resizable BAR (`GPU_UPLOAD`): not available on this PC
The probe: `GPUUploadHeapSupported = 0`, and a `GPU_UPLOAD` buffer fails with E_INVALIDARG. This
needs "Above 4G decoding" and "Re-Size BAR support" in the motherboard's firmware; whether this
board (7th-generation Intel) offers them is the user's to check. If it ever does, the upload
ring (item 4) and the lazy and window copies (items 1 and 8) write straight into video memory,
and item 2's copy-queue step is not needed. Keep the upload-and-copy path as the fallback either way.

### The pipeline cache
* We keep a D3D12 pipeline library per driver and adapter (`pipeline_cache.cpp`). The driver
  also has its own automatic caches (`SHADER_CACHE` flags 0x7f: in-process and disk). Nothing to
  replace. One fix under rule 4: "driver compiles at most two at a time" (`compiles()`, a
  semaphore of 2) is a fixed limit. Size it by the commit the system has free, with the
  compile's own observed cost.

## 3b. This card's native paths, and which we use

| Path (probe) | Used? | Where it would go |
|---|---|---|
| Async compute queues (8 made) | no: all work on one direct queue | item 2 |
| Copy (DMA) queues (8 made) | no | item 2, phase D |
| Queue priorities (HIGH; realtime reported) | no | item 2, phase E |
| `WriteBufferImmediate` (all modes) | no: the CPU writes the GPU's values | item 5 |
| Native 16-bit ops | no: packed FP16 is emulated in FP32 | item 9 |
| Enhanced barriers | no: legacy transitions, a pair per resource | items 2, 4, 6 |
| Tiled resources tier 4, 47-bit resources | no | items 7, 12 |
| Variable-rate shading tier 2 | no: the game's `RSSetShadingRate` is dropped (`commands.h`, "ignored: full rate") | honour it: the console has the same feature, so pixels the game asked to shade coarsely are shaded coarsely (low risk, item 11) |
| ExecuteIndirect tier 1.1 (incrementing constants) | no | item 11 |
| Work graphs 1.0 | no | item 11 (later) |
| Sampler feedback 0.9 | no | another way to learn which textures and mips are sampled (item 3, phase B); heavier than a "last used" stamp |
| Hardware UAV clears | no: our `am_fill` program | small; `ClearUnorderedAccessViewUint` where a host view exists |
| Mesh shaders, wave ops, `WaveSize`, 64-bit atomics, SM 6.7 helper lanes | yes | — |
| Ray tracing 1.1 | no | does not apply as is: the game walks the console's own structures with translated programs |
| Copy-queue timestamps | no | per-queue GPU timing once item 2 exists |

**The card's clocks.** The reference notes that between many short submissions the card sits
idle, the driver lowers its clocks, and the next work starts slower. We submit many small
batches with CPU gaps between them, so this likely applies to us too. Item 2 (fewer stalls, work
on several queues) and the existing part batching both help. A Radeon GPU Profiler capture
(`tools\rdts`) shows the clocks and the gaps. Do not add a keep-busy workload before that
capture shows the clocks actually drop.

## 4. What the SDK docs and the reference say, and whether we match

**The SDK docs** (graphics memory overview; the page-mapping methods; the GPU overview):
* One CPU/GPU virtual space in the low 1,024 GiB (40 bits), 64 KiB and 2 MiB pages, and page
  mappings the title edits on the GPU's timeline, from a source page pool. *We match* the space
  (40-bit page table, 64 KiB entries) and apply mapping changes in the upkeep ahead of the
  submission that follows them. That is close to the GPU timeline, but not exact within a
  submission.
* Memory types: write-combined ("garlic": the CPU only writes), CPU-cached and coherent
  ("onion"), and GPU read-only. *We do not use them.* They tell which title memory never needs
  reading back from the GPU and which the CPU rewrites each frame (item 8).
* The GPU runs one graphics queue and up to 32 compute queues (4 pipes of 8) in parallel; async
  compute fills units that graphics leaves idle. Page mappings can be edited on graphics and
  copy queues, not on compute queues. *We do not match:* every queue runs on one host queue, in
  order (item 2).
* Waves are wave32 or wave64 per program. *We match* for compute (`WaveSize`); other stages are
  the driver's choice.
* A call that sets the priority of the GPU's memory traffic has no PC counterpart; we ignore it,
  correctly.

**The reference** (its GPU back end):
* It ships an Agility SDK runtime (1.620). We do not need one on this Windows build: SM 6.8 and
  every feature in this plan are in the built-in runtime.
* It keeps title buffers as copies on the card, refreshed from write watching, and pages
  outside buffers in arenas with a directory that shaders read. Our lazy copies are the same
  idea; the reference covers title buffers too (our item 8).
* It measured ~0.3 ms per allocation on its card and cuts textures and staging out of blocks
  it makes once (our item 3; we measured 0.45-0.65 ms here).
* Its textures are reserved resources with tiles only for the mips the title holds. It
  reports this saved 2.2-3.0 GB of copies (our item 7).
* It uses `GPU_UPLOAD` when the system offers it, and otherwise staging blocks in shared memory.
  It has an optional copy queue for uploads (off by default) that cut the drawing queue's upload
  time from ~5 ms to ~0.2 ms in its replay (our item 2, phase D).
* Title queues: it executes and waits for each submission. No async compute, no enhanced
  barriers, no residency priorities. Its host-memory pressure rules use fixed GiB thresholds,
  which we must not copy (rule 4).
* Aliased placed textures: it copies between them; it does not share memory (our item 6 goes
  further).
* Its notes say tile mappings into a heap opened from existing memory remove the device (our
  item 12 must keep copies).

## 5. Fixed caps found in our code (HANDOFF rule 4)

| Where | Cap | Size it by |
|---|---|---|
| `bindings.cpp` `kUploadBudget` | 512 MiB of uploads in flight | the shared budget minus what is in use (item 4) |
| `bindings.cpp` `kUploadPoolBytes` | 256 MiB pooled per kind | a ring sized by what is in flight (item 4) |
| `bindings.cpp` texture budget | a quarter of the local budget; drop a tenth above 95 % | room for the new texture only (item 3) |
| `bindings.cpp` `kUploadPerSubmission` / `kGpuUploadPerSubmission` | 64 / 256 MiB per upkeep | time measured per upkeep, or ring room |
| `bindings.cpp` `kRoundBytes` | 48 MiB hashed per watcher round | memory bandwidth measured |
| `bindings.cpp` `UploadWorkers::start` | `clamp(cores / 2, 2, 8) - 1` workers | the core count, less the threads the title keeps busy |
| `gpu_memory.cpp` `kLazyUploadBytes` | 96 MiB of lazy pages per flush | the upload ring's room |
| `pipeline_cache.cpp` `compiles()` | 2 driver compiles at once | free commit |

## 6. Measurements to take before the big items

1. Item 1: the share of lazy-pool pages that only placed textures map (no game run needed if it
   is logged in the next run that is made anyway).
2. Item 4: bytes of live targets that overlap another live target's title memory, in the world.
3. World GPU time: `AMERICAS_GPU_TIMING=1` past step 30, to size item 2's gain and decide items 9, 11 and 12.
4. CPU: `AMERICAS_SAMPLE=10` in the world, for the share of allocation, upkeep (`begin_upload`'s
   write watching was 143-374 ms per upkeep in run 1130-2122) and storage decoding.

## Appendix: the probe (built-in D3D12, this PC, 2026-12-01)

```
adapter: AMD Radeon RX 9060 XT (1002:7590), driver 32.0.32029.2010
dedicated video 15.87 GiB, shared 7.97 GiB; budget local 15.09 GiB, shared 7.33 GiB
ID3D12Device14; feature level 12_2; shader model 6.8
binding tier 3, tiled resources tier 4, resource heap tier 2, 64KB standard swizzle 0
wave ops, lanes 32-64, int64; not UMA; VA bits per resource 47, per process 48
render passes tier 0, raytracing 1.1, VRS tier 2, mesh shaders 1.0, sampler feedback 0.9
atomic64: typed 1, groupshared 1, on heap-indexed resources 1
enhanced barriers 1, relaxed format casting 1, unrestricted copy pitch 1
GPU upload heap (resizable BAR) 0; a GPU_UPLOAD buffer: E_INVALIDARG
work graphs 1.0, ExecuteIndirect tier 1.1, extended command info 1, SampleCmp grad/bias 1
max view descriptor heap 33,554,432; max sampler heap 4,096
shader cache support 0x7f; existing heaps 1; realtime compute queue priority 1
queues made: 8 compute, 8 copy
committed BC7 256x256 (128 KiB): 643 us to make, 214 us to free (not zeroed: 534 / 229)
committed BC7 1024x1024 (1.4 MiB): 444 us to make, 246 us to free (not zeroed: 482 / 204)
placed in one heap: 256x256 20 us / 2 us; 1024x1024 12 us / 1 us
QueryVideoMemoryInfo: 1.1 us a call
UPLOAD buffer made and mapped: 1 MiB 0.39 ms, 96 MiB 11.9 ms
```

# Frame time (2026-12-10)

Measured in run 105 (`AMERICAS_GPU_TIMING=1`, `AMERICAS_CPU_TIMING=1`), at its end: 212 frames in
20.4 s, 10.4 frames a second, 96 ms a frame. The world's load before it ran at 0.2-2 frames a
second for about 5 minutes.

## Where a frame's time went

**The GPU is not the limit.** All its timed calls add up to at most 33 ms a frame (calls overlap,
so less). Ray-tracing builds: 1.0 ms.

**The CPU is.** Our runtime's share, per frame:

- **Recording**, on the title's recording threads, in parallel: about 197 ms of thread time.
  - ExecuteIndirect: 134 ms (2,097 calls of 64 us).
  - Binding native tables: 111 ms (3,287 binds of 34 us). Of that, 77 ms was **waiting for the
    native heap lock** (23.5 us a bind).
  - Indirect argument copies: 16 ms.
  - About 20 us of each ExecuteIndirect was in none of the timed phases.
- **Submissions**, serial: 65 ms (13 submissions).
  - Upkeep: 46 ms (live-texture checksums 19, texture uploads 13 of which levels on demand 7,
    shadows 6, page table 5).
  - Native heap scans: 18 ms.

The title's own CPU work is not measured.

## Causes found by reading the code

1. **The lock wait.** Binds take the native heap lock shared. A scan before each submission made
   the slots the title wrote with the lock alone (about 1.3 ms, ~4,500 slots), and
   `native_record_shadows` held it alone in each upkeep (0.44 ms). Every recording thread
   waited through both. A Windows SRW lock also queues new shared takers behind an exclusive
   waiter.
   - Binds already make slots with the lock shared: each slot under its stripe lock, the caches
     under `cache_lock`, and what needs the lock alone flagged (`t_need_alone`).
   - Retyped slots (a slot made as one range type and read as another, 11.6 million binds of
     16 million in run 105) are not one descriptor read as two types. 42.05 million of the
     42.15 million retypes had new words: the title's descriptor rings handed the slot to another
     kind of view. Only 96,590 kept their words. No lifted program reads one slot as two types
     (all 25,261 programs' `.rs`: every range is one register, none at one offset twice).
2. **The upkeep's walks.** Each upkeep walks all ~64,000 textures 4-5 times: pick_live twice,
   levels on demand, the upload choice. The fields the walks test (`dirty`, `resource`,
   `watched`, `quiet`) lie past two D3D12 descriptions and the layout, 2-3 cache lines into each
   record. This happens 13 times a frame.
3. **DRED's names at every command.** DRED is on by default in runs. Each ExecuteIndirect and each
   draw built `describe_pipeline`, which hashes every shader's whole bytecode (`container_hash`)
   at each call, twice a draw. They also made wide-string copies for `SetMarker`, whose text
   DRED does not keep on this driver (the code's own notes).

## What was changed (run 106)

1. The scan makes the slots it found with the lock shared, on the upload workers in parallel:
   each slot under its stripe lock, as binds do. Slots that need the lock alone are made after,
   with it. `native_record_shadows` runs with the lock shared and `cache_lock` (shadows are kept
   under `cache_lock`: `make_shadowed` sets a slot's shadow only under it, binds mark them used
   only under it). Alone only when the device changed, or when shadows went unbound for 2 s:
   giving one back makes its slots null, which needs the lock alone; those are looked at again
   with it (a third lock pass, only for them). `refresh_shadows` sets a shadow's `copied` under
   `cache_lock` now, where it picks it (the shared pass reads it).
2. Texture's walk-tested fields come first, in one cache line (`alignas(64)`: address, size,
   checksum, resource, quiet, first_level, dirty, uploaded, watched, why, dirty range; 64,000
   textures in the world, walked 3-4 times a submission). pick_live walks the textures once, not
   twice (new and live ones in one walk from where the last turn ended: the new ones are no longer
   taken from the first texture on when their 128 MiB runs out). A sub-timer, "(live hashes: the
   walk)", splits the live phase into its walk and the hashing (the rest).
3. A pipeline's description is made once (its first use) and kept with it. The `SetMarker` calls
   are gone. DRED's names per operation stay (a loss report names the operation).
4. `AMERICAS_TRACE_FRAMES=fps:N`: the millisecond timeline of 3 frames, from the first 5-second
   window at N frames a second or more once the world frame was seen (the menus run at 28-30:
   without that they would trigger it), whatever the load took.

## Run 106 (2026-12-10 08:08-08:38, the four changes above)

No device loss in 30 minutes (DRED on). The user played: the world streamed most of the time, so
the windows compared with run 105 are at similar storage counts and fps, not the same frames.

- Binds: the native lock's wait fell from 23.5 us to 0.5-0.8 us a bind. A bind's own time did not
  fall with it (25-33 us against run 105's 34): its slots' work now runs beside the scan's.
- The submission thread (one at a time, under `order`) was busy 90-100% of every 5 s window, in run
  105 too: it bounds the frame. Scans: 4-6 ms a submission (run 105: about 2 ms at the same
  point), the upkeep 5-9 ms. In the heaviest streaming, scans 33 ms and the upkeep 51 ms a
  submission (levels grown 15 ms, choice 23 ms).
- The scan's making on the upload workers made each scan slower: its slots' buffer lookups
  (`host_buffer_at`) all take the GPU memory's lock, its texture slots `cache_lock`; sixteen
  threads queued there, and took the cores the title's recording threads run on. Per slot, about
  1 us of the scan's time against 0.7 us on one thread in run 105.
- The live phase's walk (new sub-timer): 1.3 ms a submission over ~64,000 textures, both budgets
  (128 + 32 MiB) spent nearly always; hashing 160 MiB the rest (1-3 ms on all cores).
- The trace (fps:8) fired; its frame took 1.4 s with the trace's own logging (926 lines in 3 frames):
  its numbers are not a frame's.

## What was changed (run 107)

1. The scan makes its slots on its own thread again, with the lock still shared (binds are not
   held).
2. pick_live stops once both budgets are spent (the next turn starts where the live one ended).
   A new texture that does not fit the hot budget's rest ends the new ones for this turn.
3. end_upkeep walks the textures once for the dirty ones; the levels' growth and the uploads' choice
   go over that list (found again only if a growth refused erased textures, which moves indices).

## Run 107 (2026-12-10 08:44-09:06, the three changes above)

No device loss. The user played and streamed, and the worker's shader compiler ran in part of it:
the windows are comparable only roughly. World windows, medians at 3-8 frames a second and at
least 185k storage requests:

| | Run 105 | Run 106 | Run 107 |
|---|---|---|---|
| ExecuteIndirect, a call | 79.5 us | 66.7 us | 53.4 us |
| bind, a call | 37.2 us | 29.4 us | 22.2 us |
| the native lock's wait, a bind | 20.2 us | 0.8 us | 0.8 us |
| scan, a submission | 2.44 ms | 4.14 ms | 3.32 ms |
| upkeep, a submission | 6.35 ms | 7.24 ms | 7.86 ms |
| live check, a submission | 2.01 ms | 2.63 ms | 2.74 ms |
| submission thread busy | 95% | 97% | 97% |
| frames a second (median) | 4.3 | 3.4 | 3.1 |

The recording threads got faster (binds, ExecuteIndirect), but the frame did not: the submission
thread (scan, then upkeep, one submission at a time under `order`) is busy nearly all the time, and
11-25 submissions a frame at 8-11 ms each bound it.

## What was changed (run 108)

1. pick_live steps through the textures without a division (`% n` per texture cost the single
   walk 1.3 ms).
2. AMERICAS_CPU_TIMING times the making of slots by their words, and of buffer views the host
   buffer lookup apart from D3D12's view calls.
3. A census of buffer views made null for want of a host buffer, by cause and view type
   (picture-audit.md).

## Run 108 (2026-12-10 09:24-09:31; lost at 197k, the plane pass: picture-audit.md)

- The walk: 0.57-0.72 ms a submission (run 106: 1.3 ms).
- Making slots, all threads, 7 minutes: our buffer views 7.5 million in 22.4 s, the title's own
  V#s 3.6 million in 19.2 s, T#s 1.8 million in 6.1 s. Of the buffer views, finding the host buffer
  (`host_buffer_at`) took 30.1 s and D3D12's view calls 2.2 s: the lookup is 93% of it. Run 109
  splits the lookup by where it found the memory and the wait for the memory's lock.

## What was changed (run 109)

The plane pass's freed-twin fix (picture-audit.md), and the host buffer lookups timed by where
they found the memory, with the wait for the memory's lock apart.

## Run 109 (2026-12-10 09:45-10:01; out of commit at 16 minutes, picture-audit.md)

- `host_buffer_at`, all threads, 16 minutes: 137 million lookups. They waited **172 s** for the
  GPU memory's lock (one `std::mutex` for every lookup), against 112 s of lookup work:

  | found in | lookups | time | each |
  |---|---|---|---|
  | none (made null) | 7.86 M | 53.2 s | 6.8 us |
  | the pool's window | 89.6 M | 42.1 s | 0.47 us |
  | the mirror | 15.1 M | 10.6 s | 0.70 us |
  | a title window open | 24.7 M | 4.5 s | 0.18 us |
  | a title window opened now | 398 | 1.8 s | 4.5 ms |

- A failed lookup holds the lock 6.8 us: past the pool and the mirror it tries `open`
  (VirtualQuery) and the page table, though pages of the pool and of the lazy pool are views of
  sections, which `open` never opens.

## What was changed (run 110)

1. A lookup over committed-pool pages that the pool's window does not show in a row answers "none"
   at once: no `open`, no page-table walk, which can never answer for views of the pool's section.
2. The texture memory census says where the textures inside a larger one lie (picture-audit.md, 3).

## Run 110 (2026-12-10 10:16-10:32; out of commit again, picture-audit.md)

- `host_buffer_at`, 65.5 million lookups. The GPU memory's lock waited **99.9 s**, still the
  largest cost:

  | found in | lookups | time | each |
  |---|---|---|---|
  | none (made null) | 3.40 M | 16.9 s | 5.0 us |
  | the pool's window | 43.6 M | 22.3 s | 0.51 us |
  | the mirror | 7.33 M | 5.8 s | 0.79 us |
  | a title window open | 11.2 M | 2.2 s | 0.19 us |
  | a title window opened now | 294 | 1.9 s | 6.5 ms |

- **The fast "none".** Pages of the committed pool that the pool's window does not show now answer
  at once. The share of failed lookups fell from 5.7% to 5.2%, and each costs 5.0 us instead of
  6.8 us. Most failed lookups are elsewhere: past the title's addresses (2.0 M views) and pages
  mapped by nothing (2.1 M views).
- **Next.** Lookups that only read the GPU memory's maps should share the lock instead of taking
  it whole. The lock's wait is 1.6 times the lookups' own work.

## Runs 162-163 (2026-12-10 evening): the world at 1-5 frames a second

Run 162 (lab at storage 163000, the seven hanging programs skipped, `AMERICAS_SAMPLE=10`,
`AMERICAS_CPU_TIMING=1`, `AMERICAS_GPU_TIMING=1`): menus at 28-30 frames a second, the world's
streaming at 0.8-2, after it 4.8-5.4. Nothing is saturated: the recording threads run 17% (60% of
their time the title's own wait), the submission thread 17%, the GPU's calls add up to 1.98 s in
5.2 s (38%).

Run 163's frame trace (`AMERICAS_TRACE_FRAMES=fps:4`, frames 1527-1528, world streaming): 556 ms
from present to present, 44 submissions in 4 s with **2.73 s of upkeep** (62 ms each). The direct
and compute queues wait for each other's value writes, so every hop of a frame passes a submission
and its upkeep. Of the upkeep: the uploads' write watches 1.20 s (three submissions 561, 383 and
177 ms), live hashes 0.58 s, the page table 0.30 s, live checks 0.30 s.

The samples (run 163) say where the watches wait: `begin_upload < watch < TitleMemory::in_physical_view`,
on the title memory's lock (`mutex_`). That lock, all threads:

| waits for it | samples |
|---|---|
| the page-fault handler (`on_access_violation`, 8 threads) | 1960 |
| `write_pages` (DirectStorage's writes, twice per call) | 2480 |
| `gpu_pages_at` | 1144 |
| `in_physical_view` (the watches) | 425 |
| `commit_on_fault` | 141 |

| holds it in a system call | samples |
|---|---|
| `unmap` (UnmapViewOfFile2, the title's XMemMapPhysicalPages) | 789 |
| `map_view` (MapViewOfFile3) | 564 |

and `write_pages` outside it: MapViewOfFile 702, UnmapViewOfFile 156 (a view of the section for
every write, which takes the process's address-space lock the others need).

### Design (the title memory's lock)

1. `mutex_` becomes a reader-writer lock (`std::shared_mutex`, an SRW lock). Changes of the maps
   (allocate, free, map and unmap, page allocation and freeing, the listener) take it alone;
   questions (`in_physical_view`, `gpu_pages_at`, `views_of_pages`, `xmem_flags`, `stats`, ...)
   and page commits take it shared.
2. Page commits under the shared lock: the `committed_` and `fresh_` bitmaps change by atomic bit
   operations (`std::atomic_ref`). A commit claims its page's bit first (fetch_or); the claimer
   commits (VirtualAlloc) and sets the protection, and clears the bit again if the commit fails.
   Another thread that finds the bit claimed waits until the page shows committed (or the claim
   is given back). Under the lock taken alone no one else touches the bits, so plain access stays
   there.
3. The fault handler's list of instances (`g_instances_mutex`, held by every fault while it
   waited for `mutex_`) becomes a reader-writer lock, shared in the handler.
4. `write_pages` writes through one view of each section of our own, mapped once with the pool
   (`ensure_pool`), not a view per write: pages new to commit are committed through it (VirtualAlloc
   on our view commits the section's page for every view, as the per-write view did).

Not changed: XMemMapPhysicalPages still maps under the lock alone (the views and the GPU's
listener must change together); the measure after this says whether that is next.

### Run 164 (the lock as designed; nothing skipped)

Samples waiting on the title memory's lock, per 10 s of sampling (run 163 → 164): the fault handler
178 → 35, DirectStorage's writes (write_pages, allocation_ranges) 225 → 77, gpu_pages_at 104 → 103;
write_pages' MapViewOfFile/UnmapViewOfFile (86 per 10 s) gone. What still holds the lock alone is
XMemMapPhysicalPages' MapViewOfFile3/UnmapViewOfFile2 (map_view 72, unmap 53 per 10 s), so
gpu_pages_at did not move. The frame rate did not move either (world 1-10 a second, as run 162):
the lock was not what bounds it. The run lost the device at 21:08:30 in 0cef80d5 (a page fault at
0x1dc4af000; run 163's was at 0xfc543ecc0000, the same program).

### What bounds the world's frame (runs 163-164)

Not the GPU (38% busy) and not the title memory's lock (run 164 cut its waits 4x, the frame rate
did not move). The direct and compute queues hand values back and forth through memory waits many
times a frame (run 163: about 20 hops in the 556 ms from one present to the next); each hop is a
submission, and every submission pays the whole upkeep on the submitting thread before its lists
go: run 164 in the world, 40-260 ms a submission, of it choosing uploads 18 ms (write watches 8.8,
lazy-pool copies 4.4, CPU reads 4.2, levels grown 3.8), the page table 7.7, live hashes 6.6, the
live check 2.1 (per submission, means over 79). On the console a hop costs the GPU microseconds.
So the frame is (hops x upkeep): what must shrink is the upkeep a submission pays before its lists
can go, not any one lock.

How ref\lobomfz--victory-xmem finds the title's writes (victory-gpu watch.rs): title GPU memory is
reserved with MEM_WRITE_WATCH (the kernel's dirty bit per 4 KiB page, read and reset in batches),
physical-page views by a read-only 64 KiB block and the first write's fault; no checksums. Ours
protects each texture as it is uploaded (a VirtualProtect a texture, 8.8 ms a submission) and
hashes the ones it cannot watch (live hashes). Design to write before code: the upkeep's parts by
what the next lists need (uploads of the textures they name) and what can run beside the
submissions (the hashing, the page table's flush of pages no list of this submission names).

### Runs 166-167: the views as a flat table; heap indices clamped

The title memory keeps its views also as a flat table (slot + 1 per 64 KiB of the 40-bit title
address range, committed a host page at a time), read without the lock by in_physical_view
(without the protection) and gpu_pages_at. Run 167: neither waits any more (run 164: gpu_pages_at
928 samples, the write watches' in_physical_view 454). The frame rate did not move (world 1-2 a
second while it streams, 15 while it does not), as the section above says it would not.

0cef80d5's page faults (runs 126, 163, 164): its material records give a view index of 0xFFFFFFFF
("none") that it puts through the heap unchecked; past the host heap's end, on AMD, a wild address.
Host view heaps are now 2^21 slots and sampler heaps 2048, every slot past the title's null, and
the lifter clamps every heap index that is not a constant to the last (shader/lift.h; as
ref\lobomfz--victory-xmem's VIEW_LIMIT). 0cef80d5 re-lifted so: run 167 ran past frame 1792 (163
and 164 lost the device near 1500). 18,080 other lifted programs have such indices; their re-lift
waits for the user. Run 166 crashed on the title's CPU at game+0x540abf5 reading 0x2a24c during the
world's load: the same place as run 40 (12-08, before these changes), not seen in 167.

### Runs 168-169: one batch for every held queue; signals in the batch

The held-queue thread now gathers the ready parts of every held queue into one batch, passing over
them until none moves (their locks in one order: no other thread holds two), and a queue's signal
in a batch no longer cuts it: the fence is issued right after the batch is submitted (never before
its work), and a fence wait later in the batch counts it as met (the host queue runs the batch in
order). Run 168: 17 submissions in a 4.5 s trace in the world (run 163: 44 in 4.0 s), about 6 a
frame instead of 22. Each upkeep grew (90-190 ms: the texture uploads, ~70 MiB each, 2,000 waiting;
CPU reads 88 ms, lazy-pool copies 62 ms a submission): while the world streams, its frame is bound
by the uploads' work, not the hops. A/B with the same switches (runs 167 and 169, the same replay):
the storage's 100,000th request ~20 s sooner, the 160,000th ~10 s sooner. Next: the uploads' CPU
reads and lazy-pool copies (why ~1 GB/s on every core: the lazy pages' first touch faults).

### Run 240: where a lab replay's CPU time goes (the lab `profile`, 2026-12-13)

The frame lab's new `profile [n]` (replay.cpp) samples the lab thread every millisecond during n
replays. scripts\profile.py sums the samples by function through the linker map, self and
inclusive (`--under <text>` for one subtree).

Run 240's captured frame: 14,915 commands, 256 ms a replay.
- **upkeep_for_submission: 82%.**
  - the `pick_live` walk 20%;
  - hashing (`checksum_span`, `checksum_of`) 28%;
  - end_upkeep 15.5%;
  - `gpu_bytes_at` 10%;
  - the rest waiting on the upload workers.
- **The commands themselves (`forward`): 12%**, about 32 ms.

With `set AMERICAS_CPU_TIMING=1`, 2 replays: 225 submissions, 162 upkeeps of about 1.6 ms each;
live hashes 167 ms (the walk 75 ms), end_upkeep 72 ms.

In 5 s of the frozen lab the upkeeps uploaded:
- copies and loads: 995, 392 MiB;
- GPU writes and maps: 2,733, 1.2 GiB;
- live checks: 1,761, 307 MiB.

**The lab overstates the upkeep.** A replay submits about 112 times. The game batches a frame
into about 6 submissions (runs 168-169), and each submission pays one upkeep. In the game the
upkeep's cost is the streaming uploads (above); in the lab it is the per-submission walk and
hashes, paid 112 times. To be measured in the game, not the lab, before it is changed.

## Run 288: where a world frame goes today (2026-12-14, `frame-profile`)

The user: 5-6 frames a second in the world, 30 at least wanted. Run 288: `AMERICAS_SAMPLE=10`,
`AMERICAS_CPU_TIMING=1`, `AMERICAS_TRACE_FRAMES=fps:4`, to 364,000 storage requests (it ended on
the memory limit at 15:23). With the sampling and timing on, the world ran at 2-10 frames a second
(run 285 without them: 5-8).

- **The GPU is not the bound.** Run 285 (`AMERICAS_GPU_TIMING`): 2.2-2.4 s of GPU time per 5 s
  in the world, 237,000 calls (7,600 a frame), the call times summed. The heaviest single program
  is CS_DefragHeap_ComputeRelocations (42be80d5: 10 ms a call, once a frame, 128 threads a group).
  Everything runs on one host queue (`host_gpu.cpp`), so it holds up all else; the console runs
  its async compute beside the graphics.
- **The submission path: about 43 ms a submission, on one thread.** The last 10 s report in the
  world: 87 submissions; the upkeep 24.2 ms each (page table 13.7, end_upkeep 7.6 of which choosing
  uploads 5.1, levels grown 2.0, lazy-pool copies 1.8; shadows 2.4) and the descriptor scans before
  each 19.2 ms. The frame trace (presents 1684-1686): 19 submissions with 1,022 ms of upkeep in
  2,210 ms, presents 342 and 801 ms apart. At 3-6 submissions a frame that alone is 130-260 ms a
  frame.
- **Recording: 25.5 s of CPU in 10 s, on the title's five render threads.** ExecuteIndirect
  92 us a call (77,517), the native tables' bind 49 us (106,987; `host_buffer_at`'s mutex is a
  wait for all five threads), DispatchMesh 115 us, Dispatch 61 us, the indirect argument copy
  17.5 us. The samples: those threads wait in the title's own job waits 55-60% of the time, so
  their recording is the frame's other half.

What must change for 30 a frame (33 ms): the submission path from ~43 ms per submission to a few,
and the recording's per-command cost several times down. In order of size:
1. the descriptor scans before each submission (19 ms);
2. the page table's flush in the upkeep (14 ms);
3. ExecuteIndirect and the native tables' bind (with its mutex);
4. the uploads' choice (5 ms);
5. on the GPU: the queues (async compute on a queue of its own) and the defrag program.
Each is designed from the GDK and ref\larp's way before code, then measured in the same run
setup as run 288.

## The batch after run 288 (2026-12-14): the GPU memory's lock shared, the flush timed

**What run 288 measured.** 89.0 million host buffer lookups (`host_buffer_at`: the scans' slot
making and every bind's root and table views) took the GPU memory's one mutex; their waits summed
to 215.6 s, their own work to 81 s. The scans make slots on several stripes at once and the title
records on five threads: all of them queued on that mutex, behind each other and behind the page
table's flush, which holds it through its tiles, lazy pages and entries' upload. The argument copy
of each ExecuteIndirect took it twice more, exclusively, to read two pointers (the split root
signature; `want_gpu_pages` for pages already wanted).

**The design.** Changing state stays exclusive; reading becomes shared (`std::shared_mutex`, an
SRW lock on Windows; the same for the page-table lock `pending_lock`):
- `GpuMemory::buffer_at_shared` answers as `buffer_at` does, in the same order, where the
  answer changes nothing: a title window open, the pool's pages, the mirror's segment where the
  segment is made and every page of the range is wanted already (a root view: its run is known).
  Where `buffer_at` would change something (open a window, make a segment, want new pages, the
  table's path, a start or rebuild) it says so, and the caller asks `buffer_at` exclusively. The
  aligned lookup does the same over its placed buffers (`aligned_buffer_at_shared`).
  `buffer_at` now says which window answered: the aligned lookup no longer searches every
  window for the buffer.
- The accessors the recording threads call per command (root signatures, the feedback buffer)
  read under a shared hold when the memory is ready (`read_ready`); `want_gpu_pages` counts under
  a shared hold when every lazy page in range is wanted already; `page_table_maps` (gpu_sees,
  gpu_maps) and the uploads' entry reads take the page table's lock shared.
- The page table's flush (13.7 ms a submission in run 288) is timed by phase: the lock's wait,
  the tiles, the lazy pages taken, the entries' upload, the copies after a rebuild, the lazy-pool
  copies. Its fix waits for those numbers (no part changed blind).

**Not changed in this batch, and why** (the four principles: measured benefit first):
- *Async compute on a host queue of its own.* Run 285's GPU time was 2.2-2.4 s per 5 s: the GPU
  is idle half the time, waiting for the CPU's submissions. ref\larp runs the title's compute
  queues on a second host queue (crates/larp-gpu/src/queues.rs) with cross-queue fence waits
  placed by what both queues touch; that is a model of its own (every title fence, our upkeep's
  copies, the texture copies back), worth building once the GPU is the bound.
- *The defrag program* (42be80d5, 10 ms a frame): GPU time, so the same.

**Run 289** (`shared-gpu-lock`, 15:42-15:58; the same switches as run 288). The memory limit was
21.3 GiB this time (the PC had 2 GiB less free commit at start than for run 288), and the run
reached it in the world's load at frame ~2250, before the world played: no steady-world frame rate
to compare. What it does show, over its last 10 s reports:
- the scans 16.3-16.7 ms a submission (run 288: 19.2);
- the native tables' bind 52-54 us (48.8), ExecuteIndirect 104-118 us (91.6), the argument
  copy 17.6-20.0 us (17.5): unchanged;
- the lookups' lock wait 2.85 us a lookup (run 288: 2.42), 6% of lookups still exclusive (251,241
  of 4.0 million), "none" answers 16 us each (open's queries, exclusive);
- the page table 10.9-13.3 ms a submission, now split: **lazy-pool copies 7.4-8.8 ms**, tiles
  1.6-2.4, the entries' upload 1.8-2.0, lazy pages taken 0.1-0.15, the lock's wait not among the
  top parts.
So the shared lock is not the lever measured in run 288's totals: the waits stay while any
exclusive holder (the flush, the "none" lookups' opens) is queued, and the binds' time is not the
lock. The page table's cost is the lazy pool's copies (record_lazy_copies: the views' write watch,
the pages' copies, a new upload buffer each time). Next: those copies, and the bind's own time
sampled in the world (the run must first reach it under the memory limit).

**Unmapped addresses answered shared (after run 289).** Lookups whose first page has no
page-table entry ask VirtualQuery in the shared path: memory that is not committed private is
neither in a title allocation `open` could open nor in the table, so the answer is none without
the exclusive hold (run 289: 237,301 such lookups held it 16 us each).

**Run 290** (`lazy-copies-none-shared`, 15:55-16:10, the limit 25.8 GiB: the PC had room again;
not reached in 15 minutes, frame ~6,900). The world at a steady **7.0-7.5 frames a second** (run
288: 4-9, mostly 5-7). Its last 10 s against run 288's:

| per call or submission | run 288 | run 290 |
|---|---|---|
| ExecuteIndirect | 91.6 us | 38.6 us |
| the native tables' bind | 48.8 us | 17.5 us |
| the argument copy | 17.5 us | 7.1 us |
| the scans | 19.2 ms | 7.5 ms |
| the upkeep | 24.2 ms | 1.6 ms |
| of it the page table | 13.7 ms | 0.54 ms |
| the lookups' lock wait | 2.42 us | 0.38 us |

The lazy-pool copies cost 0.38 ms a submission in the world (34 of 280 upkeeps copied pages; the
views' watch 2.8 ms each time it ran): run 288's 13.7 ms and run 289's 7-9 ms were the world's
load. Over the run 449,714 pages were copied from the CPU's side.

Now the samples: the title's five recording threads run 21-23% of the time and wait in the title's
own job waits 60-63%; the submitting thread (submit_pieces) waits 14.6% on the submission order
lock, held through each submission's scans and upkeep (~9 ms). Held console queue parts already
go at once when a write of submitted work meets their wait (`pending_meets`, as ref\larp meets a
title wait with a flight's bottom-of-pipe write): what stays held waits for work not yet
submitted. Next measured: the GPU's time per frame (AMERICAS_GPU_TIMING) and a steady world
frame's timeline.

**Run 291** (`tile-giveback-gpu-timing`, 16:14-16:29; with AMERICAS_GPU_TIMING=1, which slows the
world to 6.0-6.3 a second). The GPU's time: **1.76-2.39 s in each 5.2 s** (34-46%), 186,000-249,000
calls; at 6 frames a second 60-75 ms of each 166 ms frame. The defrag program (42be80d5) is no
longer among the longest; the longest is ca8f80d5 (112 ms in 5.2 s). So the GPU is still not the
bound and a host compute queue still has nothing to win: the frame waits on the CPU's side (the
title's job waits on its recording threads, the submission order lock, the console queues' order).
It ended on the memory limit (25.0 GiB) at frame ~6000: ray-tracing slabs grew to 4.4 GiB used with
490 MiB of structures alive (ray-tracing.md, "Places left by a top level a build behind").

**Run 292** (`rt-retire-fix-gpu-timing`, 16:34-16:49, the same switches as run 291). The places
left by top levels: none waiting (ray-tracing.md), slabs 12, 251 MiB. The game took another path
(199,000 storage requests at the end against 364,000; half the bottom levels) and ran at 8-10 a
second with GPU timing on. It ended on the memory limit at frame ~4200 for another reason: "the
driver's, Windows' and free heap space" grew from 0.7 to 7.1 GiB in steady steps, 3,800-4,900 new
allocations of about 64 KiB each 10 s (run 291: flat at 1.5 GiB). Its maker is not known yet: the
next run names it (AMERICAS_REGION_SITES=1).

## The frame waits, it does not compute (2026-12-14 evening, from run 290's samples)

The user: 7 frames a second is far from ref\larp's 20-30 ("the processor is the limit", its
recommended-settings.md); something costly is missed. This PC's processor is an i7-7700K: 4 cores,
8 hardware threads (the console gives the title 7 cores, 14 processors).

**What run 290's samples say** (`analyze-run.py --sections threads`, 890 s):
- all threads together ran on about **2.2 of the 8 processors** on average: the processor is not
  full. The frame is a chain of waits.
- the title's five recording threads run 21-23% of the time; 60-63% they wait at game+0x43c421e,
  which is the title's job workers' idle wait (a semaphore taken before the job queue at
  0x149c3be58 is read). Thread 5976 (28% running) and fourteen more wait at game+0x221c3c2, the same
  kind of wait (a job queue popped, then a semaphore). They are workers without work.
- the per-frame CPU of ours, run 290's last 10 s at 7.2 frames a second, about 3.9 submissions a
  frame: recording 308 ms of CPU a frame on the five threads (ExecuteIndirect 2,322 calls x 38.6 us,
  the native tables' bind 4,218 x 17.5 us, Dispatch 1,486 x 27 us), and on one path under the
  submission order lock the scans (7.5 ms) and the upkeep (1.6 ms) of each submission: ~36 ms a
  frame in series. The GPU: 60-75 ms of each frame (run 291), idle half the time.
- the scans' work, from the native census between frames 6600 and 6900: per frame about 30,700
  buffer SRVs, 8,100 CBVs, 18,500 nulls and 3,000 texture SRVs made, 31,600 slots compared unchanged:
  the title writes fresh descriptor tables for its draws every frame.

**What was not seen, and why.** The sampler counted a thread in any system module as waiting
(memcpy in vcruntime, the heap in ntdll, a lock's spin) and logged per thread only places of 2% or
more: where the running threads spend their time was invisible.

**The batch (one run measures it):**
1. *Thread placement* (src\runtime\hle\system.cpp). The GDK's "Floating threads" page: a console
   title pins its threads to its own cores, which nothing else runs on. ref\larp
   (crates\larp-hle\src\modules\placement.rs): the title places its threads with
   SetThreadGroupAffinity over the console's 14 processors (the five recording threads on 8-12), the
   video library with SetThreadAffinityMask on one; on Windows the masks put the recording threads
   on two and a half cores (a recording thread's twin hardware thread busy 76-84%, its kernel
   traces), and on a host whose cores are all alike (this one) larp passes no mask on. Ours passed
   every mask on: title threads pinned to single hardware threads of this 4-core PC, shared with our
   submission, scan and upload threads; masks of processors 8-13 failed. Now no title mask is passed
   on (each logged once), as ref\larp.
2. *The sampler sees the CPU* (src\runtime\process.cpp): a wait is a thread stopped in a system call
   (its leaf follows `syscall`, 0F 05); the running samples of all threads are counted by function
   (the leaf's unwind-data start; a system function with its first caller outside the system) and
   logged every window (`sample-running:`); `analyze-run.py` gives "Where the CPU runs" in cores.
   analyze-run.py also found no run's own map before (it looked for run-x.map, run-game.ps1 keeps
   run-x.txt.map): older runs were named through the newest build's map.
3. *The bind split* (native_views.cpp): the native tables' bind timed as its look at the slots
   (tables_made) and its shadows' copies (refresh_shadows); the slots the looks read are counted.
4. *DRED's cost measured*: every run had DRED on (run-game.ps1's default), and with it every draw,
   dispatch and ExecuteIndirect builds a name (the pipeline's description copied, snprintf, a list
   lock). The next measuring run runs with `-NoDred` against run 290's numbers.

**Run A** (`placement-sampler`, 17:36-17:48; AMERICAS_SAMPLE=10, AMERICAS_CPU_TIMING=1, DRED on: run
290's switches). The title's placement calls, now logged: SetThreadGroupAffinity with 0xff,
0x3fff, 0x1f00 (the recording threads, processors 8-12), 0x2000 and 0x3f00; SetThreadAffinityMask
with 0x1, 0x3, 0x7 and 0xf. On this 8-processor PC every mask past processor 7 had failed (the
recording threads were never pinned); what pinned were the SetThreadAffinityMask threads, on the
first one to four hardware threads. So the placement fix is the GDK's and ref\larp's rule, but
not the frame rate's lever: the world ran at 6-8.7 frames a second (run 290: 7.0-7.5), then
15-27 for 25 s in another scene, then ended on the memory limit (23.7 GiB = process commit 18.6
+ the game's pages 4.6, 336,000 storage requests). The world's windows: 2.64 of 8 processors busy;
the 60 functions logged a window hold 39% of the running samples, of which ours (americas_rt and
the system code it calls) 0.73 processors, the video library 0.13, the driver 0.06: the rest is a
long tail, mostly the title's own code over many functions.

## The serial step: descriptor slots made under the submission lock (2026-12-14 night)

**Measured (run A, frames 3000 on, `analyze-run.py --sections threads`).** The processor is not
full (2.78 of 8 busy) and no function of ours holds more than 1% of it: the frame is a chain.
The title's submitting thread (1280) waits 15% of its time in `submit_pieces` for the submission
order lock, held by the other submitter (the held queues' thread, 1768) through its scan and
upkeep. Per submission under that lock: the scan 10.3 ms (`native_make_written`: compare 0.12 ms,
texture views ~0.9 ms, the rest making the ~10,000 slots the title wrote since the last one, ~0.8
us each), the upkeep 3.4 ms; about 3.9 submissions a frame, so ~53 ms of every 140 ms frame in
one line, while the GPU sits idle half the frame. The recording threads also wait 13-15% for compute
pipelines still being made (`host_compute_pipeline_waiting`).

**Why the slots wait for the submission.** The title fills each draw's tables with stores we mark
(descriptor_marks.h); the scan takes the marks at the next submission and makes the slots. A bind
that comes first makes its own (73% of binds made slots: 6.9 million of 9.4 million in run A). The
title's semantics need neither moment: on the console a descriptor is memory the GPU reads when
the work runs, and the title only overwrites one the GPU is done with (its rings are fenced), so a
slot made any time after the title's write is as right as one made at the submission. ref\larp
makes a view when the title makes it, on the calling thread (larp-gpu descriptor\stage.rs:
"made once, when it makes the resource"), never in a serial pass.

**The change: a descriptor maker.** A thread of ours takes the marks every millisecond (a
high-resolution timer) and makes the marked slots, with the same code as the scan
(`native_make_written`, its background form: the marked heap's marks only; the compares of
unmarked and new heaps and the once-a-second check stay with the submissions). The scan at the
submission then finds what was written in the last millisecond. Its cost moves to an idle
processor and off the line; binds find more of their slots made (a look, not a make). Measured
by the native census (background passes, their time and slots) and the cpu timing's
`(submit: scans)` against run A.

**And one type rule.** A scan made a marked slot as the type the title made its view (a constant
buffer view) even where a bind had made the same words as another type since (the program reads
it as a buffer SRV): 104,771 times in run A ("their words the same"), each one a slot of a list
already recorded made over as a type its range does not read. The scan keeps the type a slot was
made as when its words have not changed (`scan_type`).

## Uploads no program reads (2026-12-14 night)

**Measured.** Run play-face-hunt-dred (the user playing, DRED on) fell to 0.6-0.8 frames a second
after ~15 minutes, the GPU idle: stacks showed the upload workers in `fill_uploads`, a thread in
`end_upkeep` and the submitters waiting for the order lock behind it. The upkeep uploaded 15,000-
20,000 textures (4-6 GiB) every 5 s, 15,957 of them marked by title copies, loads and CPU writes
(streaming). The texture census at the same time: 54,481 textures alive, 26,052 of them (2.3 GiB)
held but named by no slot of any title heap, 27,688 (2.9 GiB) named.

**Why.** Every dirty texture was uploaded within the upkeep's budgets, read by a program or not.
A copy made for a T# the title has stopped binding lies over memory the streaming threads go on
writing (the title's pools are reused for other assets), so each write marks it, and the upkeep
detiles it again for nothing. The console has no such step: a texture is its memory, read when a
draw reads it. Only a read needs our copy current.

**The rule.** A texture already uploaded once that no slot names (`native_view_refs` of its
view, the count `set_source` keeps) stays dirty and is not uploaded or grown (levels on demand);
it is uploaded at the first upkeep after a slot names it again. That slot is made at the title's
bind or by the submission's scan (or the descriptor maker), and the scan runs before the upkeep
under the order lock (list.cpp `submit_pieces`), so the upload is recorded ahead of every list
that reads it: no draw reads a stale copy that would not have read one before. First uploads are
unchanged (their slot is made with the texture). Title textures have one view index for srv and
alt (add_texture), so the one count covers cubes too. Counted in the 5 s uploads line ("changed
but named by no slot, left to wait"); measured against this run's 4-6 GiB per 5 s.

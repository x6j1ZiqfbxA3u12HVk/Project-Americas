# CPU: where the runtime's time goes, and the plan (2026-12-17)

The user's goal: ten times less CPU in a run. This PC has 8 logical processors; the runtime's own
command recording took ~30 s of CPU per 5 s window (6 of them) in run 1216-1338 (the last with
AMERICAS_CPU_TIMING=1), so the CPU is saturated and every call's time is inflated by waiting for a
core (IASetPrimitiveTopology, a field store and one D3D12 call, measured 107 us a call).

How a PC version of the game does it (the measure for every step): a view is made once, when its
resource is made, and tables are filled by copying descriptors (GDKX: prefer
CopyDescriptorsSimple, linear copies); no address lookups, no remaking, no locks shared by every
recording thread. ref\vodka makes slots at the title's writes too (descriptor/host.rs) and keeps a
per-heap buffer-view cache (draw.rs, Picks).

## Measured (run 1216-1338, ~17 min, frame 5100; run 1217-0106 for the CBV churn)

| Where | CPU |
|---|---|
| slot makes, by words: our buffer views 19.4M | 68.2 s |
| title V#s 16.1M | 61.3 s |
| T#s 13.6M | 32.4 s |
| other words 52.9M / null 11.3M / structures 1.9M | 13.0 / 2.8 / 6.3 s |
| of the buffer views: **finding their host buffer** (37.0M lookups) | **51.4 s** |
| of the lookups: **waiting for the memory's lock** | **25.8 s** (+ pending_lock 7.5 s) |
| of the buffer views: D3D12's view calls | 7.9 s |
| the memory's lock held alone by flush_page_table (27,711 times, up to 102 ms) | 7.3 s |
| scans before submissions (27,711) | 60.7 s |
| the descriptor maker's passes (159,498; 57.8M slots) | 76.7 s |
| ExecuteIndirect (176 us a call: argument copy 60, pages wanted 47) | ~4.7 s / 5 s window |
| upkeep before a submission | ~50 ms each |

Run 1217-0106 (raw CBVs): slots made again of the same words as another range type 11.7M (3.0M
before): the title's CBV descriptors were made as CBVs and every lifted program reads them raw.

## The plan, in order of measured CPU

1. **Done (unbuilt, 2026-12-17):** heap CBV descriptors made as raw views from the start
   (native_views.cpp kHeapCbvType: make_type_of, scan_type, fills, same_make_class): the 11.7M
   remakes. DRED off by default (run-game.ps1 -Dred): it names every command.
2. **Done (unbuilt run, 2026-12-17): the lookups' waits.** The exclusive holds that made the
   37M shared lookups wait were not flush_page_table's (1 ms a submission in the world) but ~2.7M
   short ones, each one draining every reader (an SRW lock lets no new reader in while a writer
   waits): release_unused_view_slot 1.69M (the upload helper views, one by one at each reclaim),
   lazy_pool_pages_written 547k (most naming no lazy page), card_home_write 217k (most into a page
   that has its card page), lazy_pool_range_written's empty check. Now: helper views taken and given
   back in one hold per upkeep (allocate_helper_view_slots, release_unused_view_slots), no hold when
   no lazy page is named, the card page's write and the empty check under the lock shared.
   Windows opened in a lookup (307 in 2.6 s, the longest hold 214 ms): now planned under the lock,
   their heap and buffer made with it let go (open_lock: one maker at a time), published under it
   again (OpenPlan, buffer_at_planned). Still alone: on_view (93k).
   The upkeep found its dirty textures by walking all ~64,000 (0.5 ms a submission): now a list
   of the marked ones (Bindings::dirty_textures, Texture::list_dirty).
   Earlier idea, measured first after the run above:
   **The memory lock out of the lookup** (51.4 s, 25.8 s of it waiting): the page table's flush
   holds it alone while it updates tiles and takes the lazy pages; every recording thread's lookup
   waits behind it. Either the flush's work done outside the exclusive hold (its inputs taken under
   it, the tile calls after), or the lookups' answers read from a snapshot the writers publish
   (epoch-checked), not under the lock. Measure first: the exclusive holders' counts per window
   (release_unused_view_slot 1.69M, card_home_write 217k) decide whether a snapshot lives long
   enough to pay.
3. **Views made once per distinct descriptor** (buffer slots 35.5M makes): a cache from the
   descriptor's words and make type to a CPU-only view, copied into the slot; valid while its
   resource lives (dropped with it). Hit rate measured before it is kept.
4. **Scans and maker** (60.7 + 76.7 s): with 2 and 3 most of a pass is copies.
5. **T#s that make no view** (282k asks in 14.8 s in run 1217-0106; cube 194k): why cube T#s make
   none (a visual bug too), then no retry every 2 s for a cause that cannot change.
6. **ExecuteIndirect's argument copy and page checks** (108 us of its 176).

Each step is measured in one run with AMERICAS_CPU_TIMING=1 against these numbers.

## Prepared, waiting for the run that measures 013b0bf..af1e583 (2026-12-17)

The user's order: these are designed, not coded, until the committed changes are measured. Each one
starts with the number that decides it, read from that run.

### A. on_view's exclusive holds (93k in 1216-1338, 0.2 s held, 1.3 s waited by others)
- **Decides:** "the memory's lock held alone, by place: on_view" in the run. If its waited time
  is under ~1 s of 480 s, drop this item.
- **Design:** of its two holds, the committed pool's branch (pool_page >= 0) only reads
  pool_window: pool_entry(code >= 0) changes nothing, so take the lock shared there. The lazy
  branch (pool_entry for code <= -2 calls lazy_window, which may make a chunk) and the card-page
  branch stay alone. First count the holds by branch, so we know the shared one is the frequent one.

### B. Each distinct buffer view made once (35.5M buffer makes, 130 s of CPU in 1216-1338)
- **Decides:** the run's "buffer views of ours" and "title V#s" make times after the lock fixes.
  If the lookup's share has fallen as expected (51 s, 26 s of it waiting), the cache saves only
  the D3D12 call (7.9 s): not worth a part. Build it only if the lookups themselves still cost
  most of it.
- **Design:**
  - A cache from (the 32 bytes of words, make type) to a CPU-only descriptor (its own
    non-shader-visible heap), copied into the slot with CopyDescriptorsSimple. GDKX and D3D12:
    tables are filled by copying descriptors.
  - Only views make_buffer made directly on a window, the pool or the mirror. Never shadows,
    placed buffers or byte-offset refusals, whose lifetime or user tracking is their own.
  - **Validity:** a window's buffer lives until forget or rebuild, but what an address shows can
    change. on_view remaps pool_views, and the mirror segments change with remap_va. So each entry
    keeps the generation of its pages, from a table of 64 KiB-page generations hashed to 64k
    counters. on_view, add_pending and remap_va bump the pages they change; an entry whose sum
    differs is made again. forget and rebuild clear the cache.
  - **Before it is kept:** a census in one run (the key looked up and counted, the view still
    made as now) gives the hit rate. Keep it only above ~80%.

- **Compared with pengvin (2026-12-17, `ref\pengvin` d3d12x/slot_map.rs, release_slots.rs,
  descriptors/).** pengvin translates a descriptor when the title writes it (`view_written`:
  native words published into the slot, the words -> image record kept in 64 lock-sharded maps)
  and never at a bind; its GPU reads the slots as they are. Its lookups (`view_of`) go through a
  per-thread two-way cache of 2048 sets keyed by the 32 bytes of words, validated by two global
  generations (`VIEW_GEN` for hits, bumped when a record is replaced or removed; `VIEW_ANY_GEN`
  for misses, bumped on any change). Our path already has the same shape: the title's view calls
  are made at the call (22.7M in run 1217-1947) and its table fills copy the record's view
  (78.1M of 78.2M entries copied). So the words-keyed cache of item B would repeat what the
  records do.
- **What run 1217-1947 (benchmark baseline) showed instead:** of the buffer views' 48.5 s finding
  their host buffer, 34.2 s was waiting for the GPU memory's lock, and flush_page_table held that
  lock alone 13.4 s of the 15.8 s anyone held it (longest 258 ms): its UpdateTileMappings calls
  were made under it. pengvin keeps its shard locks around map updates only. **Done instead of B:**
  the tile mappings are planned under the lock and made on the queue after it (in plan order,
  under g_tile_queue); a lookup needs which buffer covers an address, never the tile under it.
  B stays dropped unless the lookups still cost most after that.

### C. Raw and typed views off their alignment (run 1217-0117: raw 54,685 views copied 15.7 GiB, typed 4,040 copied 9.0 GiB)
- **Decides:** the run's "shadows by kind" (the CBV shadows, 3.7M views, should be gone since
  013b0bf) and AMERICAS_GPU_TIMING's "buffer views' shadow copies". Under ~5 ms/s of GPU, drop it.
- **Why a copy now:** D3D12 takes raw views at 16 bytes, even by byte offset (RevisedCreateViews),
  and typed views at their texel's size. The console's loads take any dword. Without the
  program's help, no view can start there.
- **Design (a lifter interface, for the lift worker; a re-lift and prebuild):**
  - The lifted program adds a per-slot byte offset (0-12) to its raw loads of heap-indexed
    buffers. The offsets come from one raw buffer the runtime keeps beside the heap: the slot's
    index times 4, written where the slot is made (make_buffer sets 0 or the remainder and makes
    the view at the 16-byte base).
  - Only programs whose loads may be off 16 read it: the lifter knows whether an address can be
    off 16, as it knew which programs write heap UAVs (913f080).
  - Typed views off their texel: their few programs (4,040 views) read the bytes raw and convert,
    or stay on copies. Decide from the count by program.
  - Ask the user before the re-lift (no mass recompiles).

### D. Copy-back (#5): 11.9 s of GPU a run left (run 1216-2029), from 96k untold binds of 50 programs
- **Decides:** AMERICAS_GPU_TIMING's "copy-back of GPU-written textures" in the run.
- **Design:** the copies exist so the title's CPU sees what the GPU wrote. In listener-skip only
  53 of the 109 copied textures were read by the title's CPU. Two steps, measured in order:
  1. **Narrow the 50 programs' binds:** the lifter records which heap ranges (or which root's
     table) a program's heap UAV writes can index. Where it can bound them, the bind is told
     those slots alone, not every live UAV slot.
  2. **Copy on the CPU's read:** a GPU-written texture's pages are protected after its write. The
     title's first CPU read faults, waits for that write's fence and copies back then (the fault
     handler's path, as card pages are read, card_home_read). A texture the CPU never reads is
     never copied. Read GDKX on the console's coherency (the CPU reads GPU writes after a fence)
     and ref\vodka's handling (larp-gpu) before choosing.

## Measured: run 1217-1758-cpu-batch-clean (8 min, CPU and GPU timing, 013b0bf..af1e583)

- The runtime's recording: 17-21 s of CPU a 5 s window in the world (26-35 s in 1216-1338): about
  1.6x less, not 10x. GPU busy ~50% (2.6 s of 5 s). No device loss. Commit 16.5 GiB.
- Run 1217-1747 had AMERICAS_FIND_REMOVAL: it calls GetDeviceRemovedReason after every view call
  and made every make ~3x slower (world ~3.8 fps). Keep it out of measuring runs.
- CBV shadows: 3.7M views -> 3.5k (raw heap CBVs). card_home_write's holds 217k -> 16k. A lookup's
  longest exclusive hold 214 ms -> 26 ms.
- **The lookups still waited 24.5 s (48.1M lookups, 16.6k exclusive).** The exclusive holds were
  not the cause. It is the shared hold itself: 48M acquisitions of one SRW lock's cache line by
  every recording thread (~0.5 us each). The fix is fewer lookups, or none under a lock:
  - **B above** (each distinct view made once), now justified: finding the host buffer is 54.8 s of
    the buffer views' 63.5 s.
  - Or the lookup reading a published snapshot without the lock.
- Still large: scans 78 s (10,916), the maker 98 s (131,730 passes), slot makes ~170 s in all.
- Slots made again of the same words as another range type: still 2.7M (1217-1747). The census by
  type pair (native_views.cpp retyped_pair) goes into the next run.
- The world's frame rate cannot be compared between these runs (the view differs): a fixed
  benchmark is wanted (the frame lab; a standing run from one save).

## 2026-12-17: tile mapper, bench load wait (not yet measured: no runs allowed)

- **Tile mapper** (gpu_memory.cpp). UpdateTileMappings took 9.6 ms of each submission on the
  submitting thread (run 1217-2037). D3D12 only needs them on the queue before the work that reads
  the tiles. flush_page_table now posts each flush's calls (plus the heaps given back and the card
  pages unmapped) to one thread, in plan order, under the GPU memory's lock. Every queue
  submission calls `wait_tile_calls()` first. The mapper never takes the memory lock (what it
  frees comes back through `take_tile_retired`), so a holder of that lock may wait for it.
  Expected: the 9.6 ms overlaps the rest of the upkeep (~10 ms of shadows and uploads).
- **Ray-tracing `shown`** is a hash set per address. ~30k slots showed one address, and the
  linear erase held the state's lock ~100 µs per view.
- **Bench**: fps is measured only in loaded areas. Each area waits until storage has been quiet
  for 3 s (90 s at most; the wait is logged and kept out of the flight clock). A start or teleport
  that takes longer than 120 s ends the run. No teleport is made when the player already stands
  at the start.

## 2026-12-17: the title's thread priorities kept, not passed on

- **Evidence.** Storage requests waited 10-45 ms for a worker while the 8 workers were 1-25% busy
  (runs 1217-1853, -1913, -2037). That held at normal, above normal and time-critical alike. The
  title asks time-critical for 8 threads and highest for 14, on a PC with 8 hardware threads.
- **Sources.** The GDK docs say nothing about how console levels map onto a shared PC. On the
  console the title owns its cores, so its levels rank only its own threads. ref\pengvin's
  `SetThreadPriority` is record-only (pengvin-win32 thread.rs). Its threads stay at the host's
  normal level, and its xmem `lift_thread` raises only the streaming thread the title put below
  normal.
- **Change.** hle system.cpp keeps the asked level per thread (by id and creation time) for
  GetThreadPriority. Background mode follows Windows' errors. Our own threads keep their levels:
  storage workers at highest (time-critical was only there to beat the title's time-critical
  threads), the tile mapper at highest. The xmem lift now reads the title's asked level.
- **Measure at the next run.** Storage "waited for a worker" should drop to near zero, the load
  timeline should get shorter, and fps should not fall.

## 2026-12-17: GPU barriers measured on this PC (standalone microbenchmark, not a game run)

720p RGBA16F target and D32S8 depth, one full-screen draw per iteration, RX 9060 XT:

| Per iteration | Cost |
|---|---|
| draw, no barrier | 14.4 µs |
| draw + global UAV barrier | 16.4 µs (+2.0) |
| + RENDER_TARGET/DEPTH_WRITE → COMMON → back | 19.1 µs (+2.7) |
| + → shader-read states → back | 18.3 µs (+1.9) |

At ~800 title barriers a frame, all barrier work is at most ~4 ms of the ~60 ms GPU frame
(runs 1216-1338 and -1415: GPU busy 82-93% at 12-15 fps). This agrees with title-barriers.md:
barriers are not where the GPU time goes. The GPU frame is the title's lifted programs and the
~1,400 indirect calls. 60 fps needs the GPU-side work in pengvin-study.md (A: buffers by address
in the program; the wave-uniform scalars). Those are lab prototypes on the hottest programs first,
then a re-lift with the user's agreement.

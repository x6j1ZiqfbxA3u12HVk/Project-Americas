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

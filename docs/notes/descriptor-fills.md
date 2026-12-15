# Descriptor tables the way the title fills them (2026-12-14)

Asked by the user after run play-hunt-6: the bind (native tables) costs ~220 ms of thread time a
world frame; do it as the console and a PC build of the title would.

## What the numbers say (play-hunt-6, the last census interval before the loss)

- 2.4 million binds made ~25 million slots again, ~10 a bind; 72% of binds made slots, 28% only
  looked. The bind cost 23.6 us (lock wait 5.5 us of it).
- The cause of the makes, by the census: "a slot made as another range type" 1.72 million of
  1.72 million binds that made; of those slot makes, 19,000 had the same words and 7.2 million new
  words.
- A slot's cost by its words: our buffer views 2.1 us, the title's own V#s 3.5 us, CBV ranges'
  V#s 2.7 us, T#s 3.5 us, ray-tracing structures 16 us. Of the buffer views' time, finding the host
  buffer 19.5 s against D3D12's view calls 2.7 s.
- The descriptor maker (marked slots, every 1 ms) spent 199 s making 163 million slots, 1.2 us
  each, and made the ring's new words as the type the slot was last read as (Slot::read). The
  ring's slots are reused by other tables, so that guess is mostly wrong and the bind makes the
  slot a second time.

So each slot of a draw's table is made twice, each time with a host-buffer lookup, at a time
(the bind) on the title's recording threads.

## The sources

**GDK** (`features/graphics/d3d12x/d3d12x-differences-from-pc.md`): the Xbox extensions give
"direct manipulation of descriptors"; CopyDescriptors and CopyDescriptorsSimple take any heap as
the source, "via an efficient cached read-only view for the source heap"; on PC a shader-visible
heap cannot be a copy's source. So a PC build keeps its views in CPU-only heaps, made once, and
copies them into the shader-visible ring.

**The title** (our llvm-objdump of 1.0.2.1):
- `+0x4d9efd0` (graphics and dispatches on a graphics context) and `+0x4eec8e0` (async compute)
  fill a transient table whole: `fn(block rcx, layout rdx, table r8)`, three loops (SRV, UAV, CBV)
  with their counts at layout `+0xb`, `+0xd`, `+0xf`, entries as u32 words from layout `+0x18`
  (the runs one after another). An entry's table slot is `(word >> 16) & 0x3FF` (the store is
  `vmovups [((word >> 11) & 0x7FE0) + table], ymm0`), its binding `word & 0x7FF`; the record is the
  block's object's (`+0x18`, CBVs `+0x38`), or a null record of the title's for an empty binding.
  Both begin with eight pushes (r15, r14, r13, r12, rsi, rdi, rbp, rbx): a detour can take the
  first three (6 bytes).
- The table is bound right after the fill, in the same call, on the same thread; nothing writes
  it after (each context's transient page is a ring of its own).
- The persistent tables of the title's global blocks are written through the device's
  CopyDescriptorsSimple (ours, views.cpp).
- Many programs index the heap themselves (SM 6.6, decompile.md "Descriptors from the heap").

**ref\larp** (`larp-gpu\src\tablefill.rs`, `descriptor\stage.rs`, `descriptor\host.rs`,
`apps\larp\src\hooks.rs`): detours the same two functions and reads the same layout fields;
makes a record's host view once in a staged region and builds per-draw lists of slots at the
bind, the list slots taken from one dynamic region under one mutex. Its translated programs read
those lists. Ours read the title's tables PC-style (lifted-native-bindings), through a host heap
that mirrors the title's slot for slot.

## The design

1. **A view cache.** A slot's view by its words and range type: the 32 words and the type
   (the make type: SRV, UAV, CBV, typed SRV/UAV) to a descriptor in a CPU-only heap of ours, made
   once (make_buffer and make_title_typed write there), then copied into the host slot
   (CopyDescriptorsSimple, the PC's form of the console's 32-byte copy). Buffer views only: our
   records, the title's V#s, CBV ranges' V#s. Not cached:
   - a view on a shadow (its slot is a user of the shadow, which can go);
   - a null (make_null keeps a null already there);
   - ray-tracing structures (one per slot, by the structure's address);
   - T#s (their own cache, `images`, is by words already: their cost is measured apart).
   The cache is sharded by the words' hash, each shard under its own mutex (the recording threads
   and the maker together). An entry no make asked for in kIdleMs (2 s, as the shadows) gives its
   CPU-only descriptor back at the next sweep; a host slot copied from it keeps its own copy.
   A new device (a reattach) empties it. The host buffers views are made on are the title windows,
   the pool's, the mirror's segments and the placed aligned buffers: none goes while the device
   lives, as before this change (make_buffer keeps none either).
2. **Slots made at the fill.** The two fill functions are detoured (title_hooks). After the
   title's fill, on its thread: under the native lock shared, each entry's slot of the table is
   made as the layout's class says (SRV, UAV, CBV; the slot's last read type where it is the
   same class: a typed or structure range), under the slot's stripe lock, through the cache, and
   its read type set. A slot that needs the lock alone (a shadow) is left for the bind, as binds
   leave it. The bind then finds its table made and only looks.
3. What stays: the marks and the descriptor maker for every other writer (the 128-byte copy,
   memcpy, the API's copies and views), the scans before each submission, the bind's look. The
   maker finds the fill's slots made from the same words as the same type: unchanged.

Expected (an estimate until measured): makes ~0.2 us with a hit; binds ~2-5 us, mostly looks;
the maker's work on the ring gone. Measured against play-hunt-6: bind us, binds that only
looked, slots made by cause, the cache's hits and misses, the fill's count and time.

Later, apart from this: root CBVs; buffer shifts in the lifted programs instead of shadows
(larp's SLOT_SHIFTS), a lifter interface change.

## Measured (runs fills-1, cache-only-1, 2026-12-14)

- **Slots made at the fill: a regression, taken out.** Each fill cost 137 us (up to 360 us) on the
  title's recording thread, the scans grew to 25-90 ms, and the cutscene ran at 1-2 frames a
  second against 11-26 without it. The hooks, `native_table_filled`, the slots'
  read type and `kCpuTableFills` are gone.
- **The view cache: taken out.** In the world it hit often (run ghost-share-1: 11.4 million copies
  of 16.4 million makes; the cutscene 1,131 of ~558,000), but its premise is false: host buffers do
  go while the device lives (since e262e9d lazy tile heaps are given back and old top-level places
  let go), and a copy of a cached view then names a freed buffer. Three runs with it on lost the
  device at the same page fault, 0x40000250d000, "near none of our objects" (read-type-reverted,
  no-fill-hooks, ghost-share-1). A cache would need the buffers' releases to drop its entries; the
  binds' cost is elsewhere first (scans 25-200 ms a submission), so it is not rebuilt now. The map
  clock in gpu_memory (only the cache used it) went with it.
- Losses without a page fault came with each switched off too (no-cache-1, all-off): another
  cause, still open (play-hunt-5 and -6 lost the device before either existed).

## The binds leave their slots to the maker (2026-12-15)

The user: the bind (native tables) still costs ~200 ms a second; find what went wrong and fix it.

**Run queued-present-2 (world, frame 7500, AMERICAS_CPU_TIMING)**, per 30 s window: the bind
6.0-7.1 s over ~250,000 binds (24-29 us each), of it the native lock's wait 1.3-2.0 s (5-8 us), the
look 0.6 us, the shadows 0.7 us; the rest (~17 us) is making slots. The census over the run:
- binds that only looked 11.8 million, binds that made slots 36.5 million, all for "a slot made as
  another range type" (36.4 million) or "never made" (44,000);
- slots made again as another type: the same words 303,820, new words 154.8 million. Typed planes
  (a CBV plane beside the SRV/UAV one) would spare only the first: rejected. The rest is the ring's
  new words, which need a make whatever the slot's layout;
- a make's cost is the host buffer lookup: of our buffer views' 395 s, 355 s finding the host
  buffer (300 million lookups, 123 s of it waiting for the GPU memory's lock); D3D12's view calls 60 s.

**Why the bind makes them at all.** The title fills a draw's table in its ring, then binds it in the
same call. The descriptor maker (a pass every millisecond) has not seen those words yet. A bind
whose slots were last made as the type it reads only looks and leaves the new words to the maker
and to the scan before the submission. A bind whose slots were last made as another type (most,
since the ring's slots move between tables) makes them on the title's recording thread, with a host
buffer lookup each.

**What the sources say.** GDK (d3d12x-differences-from-pc): on the console a descriptor is memory
the GPU reads when the work runs. The title overwrites a ring slot only once the GPU is done with it,
so a slot made any time between the title's write and the submission is as right as one made at
the bind. ref\larp makes a record's view once (staged) and builds lists at the bind: cheap at the
bind because the view is never made there again. Ours cannot be made cheaply at the bind (the
lookup), so it is not made there.

**The design.**
1. A bind that finds a slot of a marked heap made as another range type, or never made, does not
   make it. It notes the type its range reads (Slot::want, under the slot's stripe lock) and marks
   the slot (descriptors_written). The maker, or else the scan before the submission, makes it as
   that type (scan_type: a bind's want first). Any make clears the want. A later bind reading the
   same type finds it wanted and only looks. Unmarked heaps (the samplers') make at the bind as before.
2. The maker's passes take the native lock alone only when there is something for it: views
   released (take_released) or ray-tracing structure slots to make again (rt_take_remade). Each pass
   took it twice a millisecond, and every bind's shared hold queued behind it.

What changes for a draw: a slot made after its bind has no shadow when the bind refreshes shadows
in its list; the shadow is copied before the submission instead, as for every bind today whose slots
were already of the type it reads (their new words are the maker's too).

Measured against queued-present-2: the bind's us and lock wait, binds that only looked, slots left
to the maker, the maker's time and the scans' time a submission (that the maker keeps up).

**Measured (runs binds-leave-1 to -5, world, frames 2400-3000, per 30 s window).**

| | queued-present-2 | binds-leave-1 (1) | binds-leave-5 (1-3) |
|---|---|---|---|
| bind (native tables) | 24-29 us | 8.6-14.3 us | 6.1-7.7 us |
| of it, the lock wait | 5-8 us | 4.3-8.8 us | 1.0-1.5 us |
| bind time a window | 6.0-7.1 s | 1.5-3.5 s | 1.3-1.9 s |
| scan before a submission | 12-15 ms | 13-20 ms | 16-19 ms |
| frames a second, frames 2400-3000 | 5.26 | | 5.99 |
| aligned copies alive | 88-108 MiB | 41-67 MiB | 42-61 MiB |

3. Timing every hold of the native lock alone, by its holder (`(native lock alone: ...)`), found the
   rest of the wait: the shadows' idle pass in native_record_shadows held it 7-12 ms, 40-50 times a
   window. The hold was mostly its request waiting for the scans' and the maker's shared holds,
   with every bind queued behind the request; moving its checksums out (run 3) changed nothing.
   It does not need the lock alone: shadows are made (make_shadowed) and refreshed
   (refresh_shadows) under cache_lock, and one given back there has no slot made on it to write.
   It now runs with the lock shared and cache_lock; only a new device's clear-out (which makes
   slots null) takes it alone. Trying for the lock and leaving the pass for later when it is busy
   (run 4) kept 240-270 MiB of shadows alive: rejected.
4. The maker's pass takes the lock alone only if it is free at once (try). Otherwise a later pass,
   or the scan before the submission (which still waits for it), takes the released views; marks
   the pass took go back.

No device loss, no page fault in the five runs. The scans grew 3-4 ms a submission: they now make
the slots binds left that the maker had not reached. Next on the CPU: ExecuteIndirect (24 us,
~3.3 s a window) and the scans (~1.9 s a window).

## The PC build's way: views made when the title makes them, tables filled by copies (2026-12-15)

The user: build it the way Rockstar's PC release would (the plan agreed before: the table in the
same slots as the title's ring, a record's host view made at the title's creation call, the fill
copying, the bind only setting the table, freeing by fence and list order), throw the old ways out,
then measure.

**What a PC build does** (GDK, d3d12x-differences-from-pc): views are made once in CPU-only heaps
(Create*View into a CPU descriptor handle), then copied into the shader-visible ring with
CopyDescriptors(Simple), the shader-visible heap never being a copy's source. On the console the
copy is the title's 32-byte store from the record into the table.

**The title's fill, read again (1.0.2.1).** `descriptor_table_fill` (+0x4d9efd0) and
`cctx_descriptor_table_fill_impl` (+0x4eec8e0), `fn(block rcx, layout rdx, table r8)`, three runs
(SRV, UAV, CBV; counts at layout +0xb, +0xd, +0xf; entries from +0x18). For entry `word`:
binding `b = word & 0x7FF`, table slot `(word >> 16) & 0x3FF`. The record is a pointer kept in the
binding's object: graphics SRV `[[block - 0x12740 + 8b] + 0x18]`, UAV `[[block - 0xedc0 + 8b] +
0x18]`, CBV `[[block - 0xd240 + 8b] + 0x38]`; compute SRV `-0x122c0`, UAV `-0xe940`, CBV `-0xcdc0`.
An object rebuilt first when its dirty word (SRV `-0xc580`/`-0xc100`, CBV `-0xb6c0`/`-0xb240`) is
set; after the fill the arrays hold the objects it used. An empty binding's record is the image's
null record: SRV `[+0x75e7540 + 8i]`, UAV `[+0x75e7570 + 8i]` with `i = word < 0 (bit 15) ? 4 :
(word >> 12) & 3`; CBV `[+0x75e7598]`.

**Where the records' views come from.** Our device's view calls (create_srv/uav/cbv, the X forms
70 and 71, samplers) write the console words at the title's handle; the title's heaps are known
from CreateDescriptorHeap: the shader-visible view heap (1,245,184) and CPU-only ones (3,128 views
each, and others).

**The design.**
1. **Every view heap of the title has a host heap slot for slot**, the PC's pair:
   - a CPU-only host heap (the twin), where every view is written (Create*View, null, copies);
   - for the shader-visible heap also the shader-visible host heap, the twin's slot copied into it
     after each write (`publish`). The twin is the copy source the shader-visible heap cannot be.
   CPU-only title heaps get only the twin. Their slots keep what they were made from (words, range
   type, shadow, texture view), as the shader-visible heap's do.
2. **At the title's view call** (the device's Create*View and the X forms into a mirrored heap):
   the slot is made at once, on the title's thread, as the call's kind (SRV, UAV, CBV; a
   ray-tracing structure's record as a structure; a texture's view not known yet left to the scan,
   as now). No mark, no maker.
3. **At the title's CopyDescriptors(Simple)** into a mirrored heap: each slot is copied from the
   source's twin when the source slot is in a mirrored heap and still holds what it was made from
   (its words compared); else made from its words.
4. **At the title's fill** (the two functions detoured, after the title's own stores): each entry's
   record (as above) is found; when it lies in a mirrored heap and its slot still holds what it was
   made from as the run's class, the twin's view is copied into the table's slot (twin and
   shader-visible); else the table's slot is made from the words as the run's class. The six fill
   stores are no longer marked (the hook replaces them).
5. **The bind only looks.** A slot made as the run's class satisfies a typed range of the same
   class when the view does not depend on it (our records: their view is made as the title described
   it). A slot found otherwise is left to the maker (Slot::want), as now: a fallback, counted.
6. **Freeing**: as now. Ring slots are rewritten by the title only once the GPU is past them;
   texture views released null their copies (take_released), shadows are held by their slots and by
   the lists that used them (fence and list order).

What stays for other writers: the marks of the title's memcpy/memmove/memset and the frame
allocator's 128-byte copy, the maker for those marks, the scan before a submission and its compare
once a second (writers no mark names).

Counted: records by where they lie (a mirrored heap: copied, or made since stale/other type/unmade;
the image's null records; elsewhere), fills and their time, view calls made at the call.

### First runs of the PC build's way (2026-12-15, pc-way-1 and pc-way-2)

Both stopped at the commit cap while the world loaded (frames 2074 and 1857; the cap, the free
commit at start, was 22.2 and 23.2 GiB against binds-leave-5's 23.8 GiB; this build's process
commit was lower at the same frames: 16.0 against 18.9 GiB at frame 1800). No device loss.
- Fill census, pc-way-1 to frame 2074: 579,912 fills, 4,194,746 entries; copied from their
  record's view 3,687,323 (88%); the image's null records made from their words 503,143 (now
  looked up and copied as any record); records in no host heap 4,274; another class's 6; fills of
  unmade heaps 0.
- Cost: a fill 2.5-3.9 us (the hook's whole work, the copies included); a bind's look 1-2 us.
- The benchmark over frames 2400-3000 waits for runs that reach the world.

### The fills' cost, measured and cut (2026-12-15, runs fill-timers, fills-unlisted, -2)

World frames 2000-2500 (every run stopped at the commit cap soon after, 21.8-22.8 GiB at start):
- A slot's two D3D12 copies (twin, then shown): 0.09-0.11 us, the PC's cost.
- Noting the slot among its texture view's and shadow's users, under the global cache lock:
  6.7 us a slot (2.2 million of 7.6 million copies), 15 of 26.5 s of fills; a fill 29.8 us.
- So a fill's slot is in no users list (the PC's way: a table filled for the draw after it, its
  texture alive while the lists that read it are; the bind after the fill marks its shadow used and
  keeps it for its list). A view's release, and a shadow's free, move its generation on; a slot
  holds the generations it was copied with, and made_for takes a slot whose view or shadow is of
  an older generation as not made. The views' counts count current generations only (a released
  view's is set to 0). Copies into persistent tables (CopyDescriptors) stay listed: a release makes
  them null, as ranges no bind looks at whole may read them.
- After: a fill 14.3 us (8.1 slots: 0.09 us of copies each, ~1.6 us of lookups, stripes and
  bookkeeping each); the bind 13.9 us, of which its shadows' refresh 11.3 us (the aligned copies
  of the buffer views the bound slots are made on, copied again in each epoch of the list: 85% of
  binds now look only, and every one of them refreshes its slots' shadows; before, 72% left their
  slots to the maker); scans before a submission 7.5 ms (binds-leave-5: 17.2 ms).
- Next: the shadows' refresh (11.3 us a bind) and the fills' per-slot bookkeeping (1.6 us).

### The shadows' refresh cut; the world benchmark (2026-12-15, runs shadows-unlocked, live-commit)

- **The refresh without locks.** Only the thread recording a list touches its shadow state (D3D12:
  one thread a list), so a bind finds its list's entry in a per-thread pointer (the map under
  fresh_lock only when the thread turns to another list; entries never erased, a list begun again
  clears its own), skips the shadows copied in the list's current epoch with no lock, and takes
  the cache lock only for the ones it copies. A shadow given back moves its generation on, and the
  entries are keyed by generation, so a new shadow in the same index is never taken as copied.
- **A per-thread last heap in heap_at** (a fill's records lie in few heaps): fills 14.3 us before,
  15.7 us after, over the same frames: no gain measured, so it was taken out again.
- **World frames 2000-2450** (run live-commit, the first to pass the load since the redesign;
  before it, fills-unlisted-2 and binds-leave-5, the old design):

  | per call | binds-leave-5 (old) | fills-unlisted-2 | live-commit |
  |---|---|---|---|
  | bind, native tables | 5.91 us | 13.87 us | 8.48 us |
  | of it the shadows' refresh | 1.63 us | 11.29 us | 6.33 us |
  | a fill (title's thread) | none | 14.25 us | 15.74 us |
  | scans before a submission | 17.2 ms | 7.5 ms | 8.3 ms |
  | frames a second | 5.92 | 4.77 | 4.99 |

  Frames 2400-3000: live-commit 5.38 fps against binds-leave-5's 5.95; the fills there 8.3 us
  (7.97 million, 66 s of the title's threads' time), the shadows 5.86 us, scans 4.9 ms.
- So the PC build's way is behind the old design still: its fills put ~8-16 us each on the
  title's recording threads, where the old design's stores cost nothing and the scans made the
  slots apart; the bind is ~2.6 us dearer, its shadows' refresh most of it. The fills' copies
  are 0.1 us a slot; the rest is our per-slot bookkeeping (made_for, the stripe, the source and
  shadow generations), which the PC's tables do not have: their slot is the copy.

### The GPU memory's lock at the title's view calls (2026-12-15, from run live-commit's log)

- **What the log shows.** Buffer lookups (host_buffer_at) waited for the GPU memory's lock
  36.8 s in all (14.9 million lookups), against 7.0 s for 69.8 million in binds-leave-5. The
  failed ones took 10.6 us each (2.07 million, 22.0 s) against 2.4 us. Slots made by kind: a
  title V# 10.2 us, a buffer view of ours 5.1 us; of the buffer views, finding the host buffer
  took 65.9 s and D3D12's view calls 3.6 s.
- **Why.** The views are now made at the title's view calls, on its recording threads, and two
  calls there held that lock (and the page table's) exclusive although they change nothing:
  - host_unreachable_cause, asked after every failed lookup (for the census of null views by
    cause; 2.07 million of them were views of pages mapped by nothing). Each one held both locks
    alone, so every other thread's lookup queued behind it.
  - view_slot_twin, asked for every texture slot made (11.4 million T#s): a read of the twin heap's
    handle.
  In the old design the submitting thread made the slots, so one thread queued on itself.
- **The cut.** Both now hold the locks shared. host_unreachable_cause reads the same as
  buffer_at_shared (known_entry under pending_lock shared, pool_window, lazy_ids). view_slot_twin
  goes through read_ready, which is exclusive only to start or rebuild. What is made does not
  change. The A/B runs measure it.
- **Measured (run shared-views): no gain.** Lookups waited 53.7 s for 21.1 million, the failed ones
  15 us each (3.0 million, 45.3 s): the exclusive holds were not what made them slow. A failed
  lookup of a page with no page-table entry asks VirtualQuery (buffer_at_shared), and the address
  space is busy (56,923 title views, the write watch's protection changes): next to measure.

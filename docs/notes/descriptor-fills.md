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

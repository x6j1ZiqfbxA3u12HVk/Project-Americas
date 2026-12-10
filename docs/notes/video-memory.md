# Video memory at the world: what our textures hold (analysis, 2026-12-09)

Runs 81 and 89 lost the device with DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887a0020) with the card's
memory at its budget. This note gathers what the sources say and what the runs measured, and
sets the first step. That step is a measurement plus one clear fix: the drop policy is not
redesigned until the measurement says what to keep.

## Measured

**Run 89's loss (166k).**
- No submission was unfinished, and the fence had moved 47 ms before.
- Local memory was 13.9 of 14.5 GiB, shared 6.4 of 11.2 GiB.
- For the 30 s before, the card stood at 13.8 of 14.5 GiB, with a drop of 15-50 MiB of textures
  every few seconds.
- Run 81 lost it with the same code at 14.4 of 14.5 GiB.

**Run 90 at about 160k (frame 1307).** Local memory was 13.0 of 14.3 GiB. Of the ledger's
12.5 GiB:

| What | Size |
| --- | --- |
| Textures (the tile pool) | 8.3 GiB |
| Render targets | 2.2 GiB |
| Lazy tiles | 1.3 GiB |
| Buffers | 516 MiB |
| Scratch | 124 MiB |

The 69,531 textures alive take 8.2 GiB on the card for 7.6 GiB of title memory, while the title's
physical pages in use are 4.6 GiB for all of its memory. 5.6 GiB of the 8.2 describes memory that
another live texture also describes:

| How it lies against the other texture | Textures | On the card |
| --- | --- | --- |
| Inside a larger one | 40,304 | 3.3 GiB |
| Partly over one | 18,700 | 2.0 GiB |
| The same range in another format | 1,400 | 354 MiB |
| The same range and format | 29 | 12.6 MiB |

**Drops.** "Memory reused" drops: 10,185, and 6,437 of them (63%) were made again within 60 s.
Run 90 made no budget drops by then.

**Idle census at run 89's loss.** 64,197 of 72,315 textures were idle 4 frames or more. Of them,
33,226 were "no longer mapped", 14,572 named in no title heap, and 16,399 named.

## The sources

- **GDK.** On the console a texture is memory and a descriptor. The title places textures
  anywhere in its memory and writes T#s for them itself (descriptor-writes.md). Nothing in the
  GDK applies to the host's copies.
- **Reference (ref\lobomfz--victory-xmem, crates\victory-gpu\src\resource.rs).**
  - It keeps one host copy per title resource object.
  - A view placed inside the memory of a texture the host writes is diagnosed only
    (`placed_inside_target`), not merged. A same-size alias in another format is kept up to date
    by a copy (texture.rs `alias`).
  - New copies are made only while the card is under 92% of its budget, with 3 GiB kept for
    render targets (`room`, `targets_room_kept`, `room_cap_percent`), because past the budget
    "the system moves the card's memory into the PC's, which ended runs 20 and 24".
  - Those fixed percentages are not ours to take (no invented caps). The lesson they come from
    matches our runs: a card held at its budget ends the run.
- **Reference, its DRIVER_INTERNAL_ERROR (pipeline\library.rs).** A pipeline library read from a
  mapped file that a save replaced read zeros, and the driver removed the device. That does not
  apply to us: pipeline_cache.cpp reads the file into memory.
- **Research.** The D3D12 tiled resources spec
  (microsoft.github.io/DirectX-Specs/d3d/D3D12ExecuteTileMappings.html) says a driver that runs
  out of memory during tile mappings must remove the device. Levels on demand makes reserved
  textures and maps their tiles (`map_more_levels`, the tile pool). That is a lead for
  0x887a0020 at the card's limit, not a proof.

## Findings

1. **The "no longer mapped" test reads the whole console chain**
   (`gpu_maps(t.address, t.size)`). A texture made from a held level has larger levels that the
   title does not map; run 90 made 26,145 such textures. Each one counts as no longer mapped
   while its held levels are in use. The drop order (`drop_least_used`, which drops that rank
   first) and the census above are wrong for them. The idle census's 33,226 cannot be read as
   stale.
2. **A title write over a texture's memory sets its `last_use`** (texture_watch.cpp,
   `apply_title_writes`). A stale texture under memory the title streams new data into therefore
   looks in use. It is not idle enough to drop, and it is uploaded again.
3. **Which textures are really stale is not known yet.** When the title frees memory and
   allocates it again at the same addresses, the old texture's memory is mapped again with other
   contents, so "held memory unmapped" misses it. The descriptor heaps are the title's own record
   of what it binds (`native_view_refs`). How the duplicates divide between stale ones (one of the
   pair no longer named) and real aliasing (both named) decides the design.

## First step (one run)

1. **Fix the test.** The test of what a texture's copy holds covers its levels from `first_level`
   on, smallest first, for a 2D texture of several levels; otherwise the whole texture. "No longer
   mapped" means none of that is mapped by the page table. This one change fixes the drop order
   and the idle census.
2. **The memory line gives textures by state, with bytes:**
   - held memory no longer mapped;
   - mapped but named in no title heap;
   - named.

   For the four kinds of duplicate, it gives how many (and bytes) are named, and how many lie in
   or over a texture that is named.

Then the drop policy is designed from those numbers. Possible directions are dropping what
nothing names and nothing maps when idle, and keeping writes from making a texture look used.
Not before.

## Run 91 (the census; lost at 23:04:36)

**The loss.** 0x887a0020 at frame about 2120, DXGI's local memory 14.2 of 14.4 GiB. The budget
had fallen from 15.1 to 14.4 GiB at frame about 1936 while our textures grew. Runs 81, 89 and 91
all lost the device at 96-100% of the budget; run 90, at 91%, did not. The 64 MiB staging rings
the device refused came after the loss (a lost device refuses everything), so they are not a
cause.

**The census at frame 2100** (it takes 38-63 ms under the bindings' lock). Textures on the card
take 8.9 GiB:

| State | Textures | On the card |
| --- | --- | --- |
| The title holds nothing of their copy | 13,052 | 4.0 GiB |
| Held, named in no title heap | 25,045 | 2.4 GiB |
| Named | 24,146 | 2.5 GiB |

**Drops.** 15,153 textures were dropped for the budget, and 101 of them were made again within
60 s. With the fixed test the drops are the right ones (run 55: 21,154 of 30,660 made again).

**The pool.** 149 chunks, 150 made: one was ever let go. It held 405-469 MiB of free tiles
while it kept growing. The budget line's "13.7 of 14.4 GiB" is usage less those free tiles; the
card's real usage was 14.1-14.2 GiB.

**The card, measured at the idle desktop** (D3DKMTQueryStatistics, the statistics Task Manager
shows):
- The local segment holds 15.87 GiB, and other processes (the desktop compositor 1.4 GiB, the
  browser, the shell) keep 1.20 GiB resident.
- DXGI still gives a new process a budget of 15.09 GiB: more than the 14.67 GiB the card has
  free. The budget does not subtract what others hold, so a process at its budget plus the
  desktop overfills the card.
- One query takes 0.7 us (DXGI's takes 1.0 us).

## Findings (run 91)

4. **The textures' check lets the card fill.** It counts the pool's free tiles as room, which is
   right for a texture that fits in them, but the pool never gives them back. The room-ahead drop
   keeps only usage-less-free-tiles under 95% of the budget, so real usage reaches the whole
   budget. What is made without the check (targets, rings, lazy copies, the driver's own) then
   has nothing left.
5. **A texture's tiles come from one chunk.** Free tiles spread over chunks are no use to a
   texture larger than any chunk's share, so the pool grows while 400+ MiB of it are free.
6. **DXGI's budget is not the card's room.** It can be more than what other processes leave, and
   the OS moves it during a run. The card's room is what the system reports for its local segment:
   its size, less what every other process holds resident.
7. **Tile mappings need the driver's memory.** By the tiled resources spec, a driver out of memory
   during tile mappings must remove the device. With 28,000 reserved textures (levels on demand),
   a full card explains a loss with no fault and no unfinished program (run 91: 3 unfinished
   submissions, no programs in them). It is still a lead: run 92 measures the card's room.

## Design (run 92)

1. **One limit for textures, L:** 19/20 of the least of:
   - DXGI's budget;
   - the commit room (texture_budget);
   - the card's room: our usage plus the local segment's size less what every process holds
     resident.

   The 1/20 stays ahead for what is made without the check, as the room-ahead drop always meant.
   It is the margin that kept run 90 alive (91%), and run 92 measures it against the card.
2. **The pool grows only within L,** counting real usage, its free tiles included. A chunk is
   64 MiB, or what a texture needs when that is more. When less room than that is left, the chunk
   is the room left (whole 256 KiB granules, the driver's unit), and it must still hold what is
   asked.
3. **A reserved texture takes its tiles from any chunks,** with one UpdateTileMappings per heap,
   so every free tile is usable. A placed texture needs one run of one chunk. When there is none,
   it becomes a reserved texture from level 0 (one-slice textures) instead of a committed resource
   outside the pool. Committed resources stay for what is smaller than a tile and for arrays, also
   within L.
4. **The make-time check and the room-ahead drop** compare used memory (usage less the pool's free
   tiles) plus what is asked with L.
5. **The memory line gives the card:** its local segment's size, what every process holds
   resident, and the room L.

Measured in run 92:
- no loss;
- real usage at or under L;
- the pool's chunks made and let go, and its free tiles;
- textures not made now;
- drops made again.

## Run 94 (2026-12-09 23:38, DRED on, 12 minutes)

- No device loss in 12 minutes; the run ended on its timeout.
- Video memory settled at 13.8 GiB of DXGI's 14.4 GiB budget. The card held 15.1 of 15.9 GiB
  resident for every process. The texture pool grew to 145 chunks (8.9 GiB); none were let go
  after the first.
- The textures' limit (13.6 GiB) dropped 22,420 textures whose copies were no longer held.
  863 of them were made again within 60 s.
- Runs 81, 89, 91 and 93 lost the device at 17, 3.5, 5.5 and 5.5 minutes; run 94 did not. With one
  run on each side, this does not show whether DRED's lower pace avoids the loss. The next runs
  keep DRED on so that a loss names its operation.

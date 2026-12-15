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
   - *2a. Storage writes to the card.* A request with a page destination writes its bytes straight
     into the page's card page: CPU-writable video memory (a GPU upload heap, Resizable BAR), one
     memcpy, no RAM page, no copy on a queue. The page is then card-homed. Details below ("How 2a
     fits"). Our reads go to the card: textures over card-homed pages are detiled on the GPU from
     the card pages, with no CPU read, hash or write watch. Should any CPU code touch a card-homed
     page (the census: the game's never does), the fault handler commits the page and copies the
     card page into it; the page is homed in RAM again, and this is counted.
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
   - *The probe* (am-probe --upload-tiles, 2026-12-12, RX 9060 XT; the GPU-upload-heaps spec does
     not say whether a reserved resource's tiles may lie in such a heap). A reserved buffer's
     tiles map onto a GPU upload heap, here in reverse order. The GPU reads the CPU's bytes through
     the buffer, all 16 Mi words right. The CPU reads the GPU's write in the heap. Unmapped tiles
     read zeros. The CPU writes 5.3 GB/s into the heap and reads only 0.04 GB/s from it, the same
     with streaming loads (MOVNTDQA): about 2 ms a page. The heap costs its size in commit, as all
     video memory does on this driver.
   - *How 2a fits what is there* (gpu_memory.cpp, title_memory.cpp, dstorage.cpp, read
     2026-12-12). The 2026-12-12 copy design (an upload ring and a copy on the host queue ahead of
     the status entry) is replaced: with the card page writable by the CPU there is nothing to
     copy and nothing to order.
     - *Where a card page lives.* The lazy pool's chunks stay as they are: a reserved buffer per
       64 MiB, with a 64 KiB tile behind each page that has one. A card page is a tile from a
       *home heap*: 1024 tiles in a GPU upload heap, with one placed buffer over it, mapped once
       for the CPU. Tile heaps of every kind are in one list (video, system, home), so the
       mirror of the title's GPU addresses (remap_va) and the chunk mappings work unchanged.
     - *The write* (TitleMemory::write_pages). Each page of the request is homed on the card when
       it lies in the lazy section, its RAM page was never committed, and the GPU side has a card
       page for it. If the GPU side has no card page for it (no GPU upload heaps, the card has no
       room, or no device), the page is written to RAM as before. The GPU side, under its own
       homes lock:
       - a page without a card page takes a home tile, and the rest of the page is zeroed;
       - the bytes are copied in;
       - the chunk maps the tile at the next page-table flush, before any title work that the
         status entry lets run.
       A tile the page had as a lazy copy is given back. The page's dirty mark is cleared.
     - *One address* (the console's): every CPU view of a card-homed page gets its page-table
       entry, now (the views at the write, under title memory's shared lock so none changes
       meanwhile) and later (on_view). gpu_sees() counts a card-homed page as seen: the card is
       its truth, and CPU writes fault. Textures there take the page-table path and are detiled
       from the card. Storage writes reach them through pool_page_names, which now hold those
       views too.
     - *Never read on the CPU.* The checksums (live, the watcher, an upload's) skip card-homed
       pages. Their bytes change only by storage writes and GPU writes, both reported, or by a
       CPU write, which faults first. take_lazy and take_lazy_for_upload skip them. mark_lazy
       ignores them. update_tiles never unmaps them.
     - *The fault* (commit_on_fault, under the page's home lock since run 214). The card page is read into a buffer
       while the RAM page is still uncommitted, so other threads fault and wait. The RAM page is
       then committed and filled, and the page leaves its card home. Its CPU views lose their
       entries, and its tile stays as the lazy copy while the page table names it elsewhere.
       Counted: the game's code or ours, and ours by code address (americas.exe+RVA).
     - *Freed pages* (free_pages): the card home ends. A home tile the GPU may still read
       (unmapped at a flush, work in flight) is used again only once the host queue has passed a
       fence signalled after that flush. The CPU writes a reused tile at once, outside queue
       order.
     - *The commit room*: card-homed pages are not among the pages still to commit. Their
       commit is the video memory's, already in the process's.
     - *A reattach* (AMERICAS_REATTACH, off and not yet complete): card pages are lost with the
       device. Completing it means replaying their storage requests from the package files into
       the new device's card pages. Until then the count lost is logged.
     - AMERICAS_CARD_HOMES=0 turns it off (the A/B).
   - *Runs 213 and 214 (2026-12-12, card pages on).* Both are correct so far: no GPU fault, and
     no access by the game's code to a card page. Both still stop at the commit cap, about frame
     1950, as runs 211 and 212 did. Only 548 MiB of 6.6 GiB of storage writes went to the card:
     - Run 214 split the storage writes by path. Writes to physical pages by number were 822 MiB.
       Writes to addresses in the title's views of physical pages were 2,699 MiB, and they went
       through the views, so each page committed on its first touch. Writes elsewhere were
       773 MiB.
     - The census of first commits named the other pages' first touch:
       - 36,878 pages (2.3 GiB): those address writes, through dstorage's `guarded_copy`. The map
         names it `guarded_store`, since the linker folds identical functions.
       - 7,123: the game's code.
       - 5,956: kernel calls (commit_range).
       - 2,931 (183 MiB): our texture checksums reading never-touched pages.
     - 3,137 pages came back from the card into RAM through a fault, all in our
       `binding::read_guarded`. That is a 64 KiB read of video memory each, about 2 ms. Which
       caller was not known: the census kept one frame.
   - *So (the batch after run 214).*
     - Writes to addresses take the same way as writes to pages (TitleMemory::write_to_card). The
       request's pages are found through the title's views, under the lock. Each page that lives
       on the card, or that was never touched, is written to its card page. The rest is left to
       the copy through the views, as before.
     - The way a page goes is decided under the page's home lock: one of 256 locks, by slot, taken
       under the title memory's shared lock. Two sides decide:
       - a storage write tests whether the page is homed or never committed, writes the card
         page, and claims the page;
       - a fault, or a kernel call, tests whether the page is homed, then fills it from the card
         or commits it.

       Without the lock, a fault could commit the RAM page between the write's test and its
       claim. The title's next CPU write would then land in RAM while the GPU reads the card. A
       fill could also read a card page half written. The fill's one-at-a-time lock and its
       shared buffer are gone (a buffer per thread).
     - The checksums skip every page with no RAM page (TitleMemory::no_ram_page): card pages as
       before, and never-touched pages, which read as zeros.
     - The census keeps the caller of each site too ("A from B").
   - *Run 215 (that batch).* It reached frame 2700 without the crash, but it streamed only
     2.65 GiB in 43,000 requests; run 214 had streamed 6.6 GiB by its crash. Address writes now
     reached the card: 1,724 of 1,780 MiB. The game's code then brought 16,331 of those pages back,
     2 ms each, and the loading crawled. So address destinations are mostly the CPU's data, unlike
     page destinations, which the game never touched in runs 213 to 215.
     - Our 2,217 fills, and 810 first commits, came from `read_gpu` (texture_uploads.cpp), which
       the texture uploads' CPU path uses. The upload chose that path before a storage write homed
       the pages.
   - *So (the batch after run 215).*
     - The console says which memory the CPU reads: its caching attribute (GDK, graphics memory
       overview). "Garlic" memory is mapped write-combined (`PAGE_WRITECOMBINE` with graphics
       access). It is the GPU's: the CPU writes it, and its reads are uncached, slow on the
       console too, as a card page's are here. "Onion" and "cached garlic" are CPU-cached: the
       CPU reads them.
     - A title reservation keeps its caching attribute now (Region::caching, from the request's
       dropped bits). An address write goes to the card only where the title's view is garlic,
       or GPU-only (TitleMemory::memory_kind_at). Page destinations keep the 2a rule: the game
       never touched them.
     - The census counts card pages, and fills, by the kind of memory their view is.
     - `read_gpu` reads a page with no RAM page as zeros, without touching it. Never touched, it
       holds zeros. On the card, the storage write that homed it notifies the texture, which is
       uploaded again through the page table.
       - That second upload went staged again, and read zeros again, for a texture whose other
         pages are lazy-pool pages without a tile (picture audit 17, run 280: Lucia's face).
       - Such a texture now asks for tiles under those pages and takes the GPU path at the next
         upkeep (`take_lazy_for_upload`).
   - *Run 216 (that batch).* Loading ran at full speed: 124,000 requests and 7.7 GiB by frame
     1560, where the commit limit stopped it. Run 214 had stopped at 110,000.
     - The game's code touched no card page.
     - The caching rule decided nothing. Every card page, 10,958 from page destinations, lay in
       CPU-cached views, and so did every address write, which therefore stayed in RAM (4.4 GiB).
       This title maps its streamed memory cached, textures included. The rule is gone; the
       caching attribute stays in the mapping log.
     - Our 1,614 fills were address writes landing on pages already on the card, copied through
       the views. Such a write now goes to the card page.
     - Commit at the end (memory owners, frame 1540), 18.0 GiB of process commit:
       - video memory 11.6 GiB: in our ledger 9.3 GiB, the rest the driver's 2.3 GiB;
       - the game's allocations 3.0 GiB;
       - heaps 2.1 GiB.
       Beside it, the title's sections held 4.4 GiB of touched pages.
     - The ledger's video memory, 9.4 GiB:
       - textures 3.9 GiB, the PC copies of 4.7 GiB of title memory;
       - render targets 2.2 GiB;
       - lazy tiles 1.1 GiB;
       - card pages 704 MiB;
       - ray-tracing structures 579 MiB (the game builds them with its ray tracing off);
       - the staging ring 512 MiB;
       - scratch 466 MiB.
     - A card page costs commit as a RAM page does (the probe), so 2a lowers RAM, not commit. Commit
       falls only where a copy goes: 2b (a card page given back once its textures are whole), the
       lazy tiles, and the textures' raw bytes in RAM. The section's pages cannot be decommitted
       one by one, so bytes that reach RAM stay committed.
   - *Runs 217 and 218 (the page census over writes to addresses, 1 page in 16).*
     - Run 218, by frame 1200: 2,429 pages sampled. The game's code touched 1,099 of them first
       (835 reads, 264 writes), ours 792 (most of them storage writes into the rest of the page),
       and 450 were still untouched.
     - All of them lay in one reservation: 3.9 GiB at 0x218a00000 (XMem 0x23, GPU access 0x2000,
       CPU-cached). The title's streaming heap holds its resources' CPU parts and GPU parts side
       by side, page by page.
     - The game's sites (disassembled from the game's image) are a resource loader's work:
       - 0x144e956f1, a loop over a fix-up table patching pointers;
       - 0x144da6341, an object's vtable written in place;
       - 0x1409df92c, a file header's magic tested.
       The CPU builds the resources' object graphs in the pages storage just wrote.
     - So neither the console's attributes nor the reservation tell a page the CPU will touch from
       one it will not, before the write.
     - Run 217 crashed on a census guard (the game read a page left PAGE_NOACCESS). The title's
       protect() was told the guard's protection as the old one and put it back after the guard
       was gone. Now the title's protect() takes census guards off first. It also releases the
       write watches' read-only ranges first, reported written, the same leak.
   - *The probe (2026-12-12): section pages cannot give commit back.* On a pagefile-backed
     SEC_RESERVE section, VirtualFree(MEM_DECOMMIT) on the view fails (error 87).
     DiscardVirtualMemory and OfferVirtualMemory give back RAM, but not commit. Only closing the
     section does. A title page that reaches RAM stays committed until then.
   - *Where step 2 stands.*
     - For commit it comes down to the page destinations. The game never touched those in runs 213
       to 218, so they live on the card, and 2b gives back the card pages whose textures are whole.
     - Writes to addresses stay in RAM. The CPU builds objects in their pages, and a RAM page cannot
       be given back.
     - The batch also stops our own code from committing pages that hold nothing: checksums and the
       uploads' CPU reads of never-touched pages (run 214: 2,931 + 810 pages).
     - Measured: run 216 streamed 124,000 requests before the commit limit, against run 214's
       110,000.
   - *Run 219 (the batch, census off).* It stopped at the commit limit at frame 1593, after
     109,000 requests. The count at the limit varies from run to run: 110,000 in run 214, 124,000
     in run 216. There were no GPU faults and no crash.
     - Of 1,653 MiB written to pages by number, 746 MiB went to the card. 24,427 pages (1.5 GiB)
       found their RAM page committed already, most of them by an earlier write to an address
       (14,940) or by the game's code (6,383). The title reuses its pages between CPU data and
       GPU data, and a committed page cannot be given back. So the card's share shrinks as the
       game runs, toward none.
     - The game's code brought back 308 card pages: pages written by number, then by address
       (the title's CPU data), then touched.
   - *Conclusion for step 2.*
     - The title's own pages converge to its pool in RAM: 4.6 GiB in use, 4.3 GiB touched. That is
       the console's memory, within the Series S's 7.8 GiB.
     - What passes the limit is ours:
       - video memory about 12 GiB, which costs commit on this driver as all WDDM video memory does;
       - the driver's 2.3 GiB;
       - RAM for the GPU, and heaps, about 3 GiB.
     - Card pages trade RAM for video memory at equal commit, and the trade fades.
     - 2b gives back card pages, and so it fades with them: it is not worth its cost.
     - The texture copies (3.9 GiB) are the one large duplicate left. Removing them means
       sampling the title's bytes in place, which is the tiled-memory redesign (prototype only).

3. *The driver's 2.6 GiB on the card.* (User, 2026-12-12: "do step 3 now while keeping what's
   left of step 2 in mind".)

   **The tool.** The driver's share is what our ledger does not see, so it is measured with AMD's
   memory trace (Radeon Memory Visualizer). `run-game.ps1 -MemoryTrace` records one through
   `am-rmv --record`: AMD's RadeonDeveloperPanelCLI under a pseudo console. Its output to a pipe
   arrives only at its exit, and it refuses a program that connects before it reports "feature
   enabled". The trace is dumped while the game still runs; a dump asked for after the game is gone
   reports success and writes nothing. Two things ask for it:
   - stop-run-when.ps1, before it stops the run;
   - the runtime at its first commit refused for the memory limit (AMERICAS_RMV_TRACE). The
     refusing thread waits until the trace is saved, so the trace shows the run at its height.
     Run 222's title crashed three lines after its first refusal, and that trace was lost.
   `am-rmv <trace> [--top N] [--made-within S]` reports:
   - per heap: the allocations by what they hold, the ledger's names included (`ledger_track` now
     names every object it tracks);
   - the largest allocations, with when each was made;
   - what was made in the last S seconds.
   - RMV's page table counts a page once per GPU address, and our windows map pages many times, so
     its "mapped" figure overcounts. The allocations are the physical truth: run 221's 9,754 MiB on
     the card matched DXGI's 9.5 GiB.
   - RMV gives every resource the kernel driver as its owner. Only names tell ours from the
     driver's.

   **Run 221 (frame 1500, before the burst).** Driver objects on the card came to 0.45 GiB; the
   log's "the rest" was 470 MiB.

   **Run 223 (dumped at the first refused commit, 24.5 GiB, 114,000 requests).** 13,667 MiB on
   the card:
   - texture tile pool chunks 3,008;
   - targets 2,238;
   - the upkeeps' staging ring 2,048 (step 2's remainder: it doubles while the GPU is behind);
   - **driver allocations with no resource 1,773**;
   - lazy pool tiles 832;
   - textures 768;
   - ray tracing 1,086 (structures, call buffers, hit positions);
   - card pages 448;
   - pipelines 130, command buffers 106, descriptors 66, the rest small.

   The driver's share is almost all one allocation: **1,619 MiB, made 8.8 s before the dump**. It
   was never mapped and never made resident by a request. Its size is exactly
   1024 × 64 × 4 × 6,477 bytes. RMV shows the same kind of allocation elsewhere:
   - run 221: 248,774,656 bytes = 2^18 × 949;
   - run 223: a second one of 2^18 × 217.

   That is **the driver's shader scratch ring**: 1024 waves (this card's 32 compute units × 32)
   × 64 lanes × the largest per-lane scratch of any program it has run, in dwords. It never
   shrinks.

   **What the console does** (GDKX D3D12XBOX_CREATE_DEVICE_PARAMETERS,
   ID3D12GraphicsCommandList6::SetShaderScratchSpaceX). Scratch is a fixed allocation, 16 MB for
   graphics and 16 MB for compute by default. A program with more scratch runs fewer waves: the
   tmpring registers cap them, and memory stays fixed. The title takes the defaults: its device
   parameters have both sizes 0. PC D3D12 has no such setting, so AMD's driver sizes the ring for
   full occupancy.

   **Which programs.** RGA (gfx1200, the installed driver; `--cs-blob` with the lifted program's
   `.rs` root signature) on the 32 large programs first made in the burst:
   - 14 use scratch, from 112 to 4,304 bytes a lane, with no register spills;
   - the most is 72f680d5 at 4,304 bytes, which alone makes a 282 MiB ring;
   - 24ea80d5 (835 KiB of DXIL): see below.

   In the ISA, the scratch holds 8-dword arrays of wave-uniform values (SGPRs stored per lane),
   read with a per-lane index and bounds-checked. That is the lifter's select chain over an
   M0-indexed array (lift.cpp `movrel`), turned back into an array by AMD's compiler. Each such
   array gets its own frame slot: 029c80d5's 3,808 bytes are about 119 of them.

   **The burst after it.** In the 10 s after the ring appeared, the trace has:
   - 748 of the run's 776 DRED breadcrumb buffers, one per command list;
   - 753 command buffer allocations;
   - 619 one-MiB chunks in RAM and 564 small ones on the card, all with no resource: about
     1 GiB of driver command memory.

   Before the ring, few were made. The ring took the card past its budget (13.3 of 13.2 GiB), and
   the GPU stalled: one frame took 6.4 s. Our host lists and allocators then grew with the
   backlog, as the staging ring did. An allocator is kept with its list for the list's life.
   The memory owners line now counts the host lists and allocators made
   (`host_command_counts`).

   **24ea80d5 is the ring's owner (run 225, AMERICAS_SKIP_PROGRAMS=24ea80d5, dumped at 134,000
   requests).** RGA on 24ea80d5 ran over 20 minutes of CPU without an answer and was stopped, so
   the run measured it instead:
   - the scratch ring: 320,077,824 bytes = 2^18 × 1,221 (4,884 bytes a lane, from a program
     outside the 31 above), plus the graphics one of 2^18 × 217;
   - no commit refused for the memory limit: 18.9 GiB committed at 134,000 requests, against run
     223's 24.5 GiB at 114,000;
   - the card: 11,135 MiB in allocations, against 13,667;
   - the staging ring was back at its size (run 223: 2,048 MiB while the GPU was behind).

   **Where the scratch comes from.** Not the `movrel` chain: 029c80d5 has no `v_movrels`. It is
   `Module::index_arrays()`, one of the DXC-layout passes in `finish()`. The console back end
   writes an HLSL local array read at an index (`v[i]`) as a compare/select chain. The pass turns
   each such chain of 3 or more back into DXC's local array (alloca, a store per element, a load at
   the index), so the console compiler's round trip comes out identical. The lift ran it for both
   forms. AMD's PC compiler keeps each of those arrays in scratch, per lane. 029c80d5's installed
   PC form has 38 allocas (26 of `[8 x i32]`), which is the 8-dword arrays in its ISA.

   **The fix: the PC form keeps the chains** (`Module::set_chains_kept`, set for `LiftForm::Pc`).
   The chain is the console code's own form; the array exists only for the round trip, and the
   console form still gets it. 029c80d5 lifted again: the PC form has 0 allocas (1,422 selects,
   against 605 selects and the arrays); the console form is byte-identical.

   **Run 224's black screen.** Not our code. Under the memory trace, D3D12CreateDevice waited
   inside amdxc64 for the trace tool's handshake. cdb (non-invasive) showed the device creation
   blocked and the loader lock free, and the CLI never logged `POSTDEVICEINIT`. The call returned
   after about 7 minutes and the game reached 102,000 requests before it was stopped by mistake;
   run 220 stalled the same way. That is 2 of 6 traced runs. `am-rmv --record` now says so in
   `.cli.txt`; HANDOFF section 2: end the run and start it again.

   **The re-lift, measured (2026-12-12 evening).** The 353 used compute programs whose PC form had
   local arrays were lifted again with the merged lifter (lift-rest) and installed
   (`am-shaders lift @list --install`, 168 s). Checked: all 353 equal to the new lift, root
   signatures unchanged, none with an alloca; the 20 programs without arrays lifted byte-identical
   to the installed ones. The originals are kept in `cache\shaders\lifted-before-chains-1212`.
   `prebuild -What lifted-used`: 351 built, 519 already in the library, 0 failed.
   - Run 226 (same switches as 225) ended at frame ~300 in the menus with a title crash at
     game+0x540abf5 (below). Not the re-lift: the same place crashed runs 40, 166 and 182 (12-08 to
     12-11), and only 3 compute pipelines had been made.
   - Run 227 (the same again): 131,000 requests, no crash. **The compute scratch ring is gone**
     (run 225: 305.2 MiB; now no such allocation); the graphics one (54.2 MiB, 2^18 × 217) stays.
     Frames in the world 2-4 a second, as in run 225. Commit 18.7 GiB at the stop (run 225:
     18.9 GiB). The card's totals do not compare: run 227's trace ended inside an upload burst
     (an upkeep asked 268 MiB: the upload ring at 1 GiB and a 1 GiB buffer on the card), run
     225's after the rings had shrunk.
   With 24ea80d5 skipped, the program-made scratch on the card is now the graphics ring only.
   - 24ea80d5 itself, flattened with coloured variables (flatten.md, 2026-12-12 night): 0 bytes of
     scratch, 100 VGPRs. Run 230 runs it, and its trace still has no compute scratch ring.
     0.06-0.08 ms a dispatch (run 231), against 52-75 ms before. The skip
     (`AMERICAS_SKIP_PROGRAMS=24ea80d5`) is no longer needed.
   24ea80d5 itself: docs/notes/flatten.md (2026-12-12).

   **A title crash: a page of the title's small-block heap overwritten.** game+0x540abf5 is the
   title's small-block free (called from +0x187a2 via +0x4de7f42, from many callers). It takes the
   16 KiB page of the pointer (`ptr & ~0x3FFF`), reads the page's header, and through the owner
   pointer at page+0x18 the owner's block count at +0xB0. Four crashes there, each with the
   header gone: run 226 all zeros (owner 0), run 40 ASCII ("SignText"), runs 166 and 182 small or
   wild numbers. Runs 166, 182 and 226 have the page at 0x9a..., inside the title's 1.1 GiB
   allocation at 0x980200000 (XMem flags 0x183, protection 0x22004: CPU read-write, GPU
   read-write and coherent). Something writes that page after the title made it a small-block
   page: a GPU write through a zero-copy window, a DirectStorage write landing late, or one of
   our copies into title memory. Open; next time it happens, the page's last writers are wanted
   (which window or request covers it).

   **Still open.**
   - The title page overwritten above (4 of about 230 runs).
   - Seven unnamed 64 MiB heaps on the card (448 MiB, made while the game loads, 96–132 s before
     run 225's dump; six in run 223). Every heap of ours is named, so they are not ours.
   - The host command lists: 14 until the world, then 555 within 27 frames and 856 by 134,000
     requests, with no big ring. At the world the title records about 200 lists a frame and the
     frame rate falls to 3 a second. About 1.4 GiB of driver command memory goes with them
     (Application chunks with no resource: 504 MiB on the card, 859 MiB in RAM).

4. *Run 239 took the PC down (2026-12-13).*
   - **At its start** the system had only 20.7 GiB of commit room. Run 238 had 28.3 GiB, so
     other programs held about 7.6 GiB more. The commit limit is 37.8 GiB: 23.9 GiB of RAM and a
     fixed 14 GB pagefile.
   - **At frame 1848:** process commit 16.5 GiB, GPU shared 3.7 GiB (DXGI's budget had shrunk
     from 15.1 to 13.2 GiB), 3.4 GiB of RAM free.
   - **Then:** our limit refused a 64 KiB commit (the limit is the room at start, 20.7 GiB), and
     the title failed (an access violation at game+0x4684d5 on a reserved page of a mapped view).
   - **The bugcheck** (minidump in `logs\minidump\121326-18625-01.dmp`): 0xC2 BAD_POOL_CALLER,
     P1 0x61. An NTFS SetEndOfFile sent a TRIM (DSM IOCTL) down the storage stack.
     storport!RaUnitStorageDataSetManagementIoctl asked StorAllocateContiguousIoResources for a
     DMA common buffer. Under the exhausted memory that allocation failed, and its error path
     (MmFreeContiguousMemory) bugchecked. The disk's miniport is Intel's inbox RST driver
     (iaStorAVC 15.44, 2019). That is Windows' code; the trigger is the system out of memory.
   - So our footprint is what to cut. Run 240 (27.8 GiB of room at its start) at frame 1757:
     - process commit 18.5 GiB, and beside it the title's sections, 4.2 GiB touched: about
       23 GiB of the system's commit, against the Series S's 7.8 GiB for the game;
     - the ledger's video memory, 10.0 GiB:
       - textures 3.8 GiB, for 5.2 GiB of title memory (3.1 GiB of it described again by
         26,921 textures);
       - targets 2.2 GiB (1,371);
       - the upkeeps' staging ring 1.0 GiB;
       - lazy tiles 1.2 GiB;
       - card pages 832 MiB;
       - scratch 464 MiB;
       - ray-tracing structures 548 MiB (programs read them: 2,228 structure SRVs made, with the
         game's ray tracing off);
     - in RAM: the upload ring 1.0 GiB; the driver's command memory 1.0 GiB (890 host lists,
       908 allocators); heaps 2.3 GiB.
   - **The rings, sized to need (built 2026-12-13).** In run 240 one upkeep asked 284 MiB of
     staging and another 341 MiB of uploads. Each ring was made anew at twice the ask, rounded up
     to a power of 2: 1 GiB each. Rings are now sized in whole 64 KiB units: 576 and 704 MiB for
     those asks, about 770 MiB less at the peak.
   - **Not done: waiting for the GPU instead of growing.** A ring that is full only because the
     GPU has not passed its oldest span would wait for that span's fence. The upkeep holds the
     bindings' lock, though. The GPU's queued work can wait on a fence that a title thread
     signals, and that thread may need the lock, so the wait could deadlock.

5. *Stale copies (2026-12-13; the user: "why 12 GiB of video memory when the Xbox has 8 GiB in
   all?").*
   - **Run 248, frame 2250, the last line before its crash.**
     - The game: its pages 4.6 GiB and its allocations 3.0 GiB, 7.6 GiB in all (the Series S
       gives 7.8).
     - Ours on the card: 11.2 GiB.
       - textures 4.6 GiB: 40,422 of them, 32,769 at frame 2159, so 7,600 more in 91 frames;
       - targets 2.2 GiB;
       - lazy tiles 1.2 GiB;
       - ray-tracing structures 1.0 GiB;
       - card pages 0.64 GiB;
       - scratch 0.53 GiB;
       - the driver's 0.9 GiB.
     - Of the textures' 4.5 GiB, 2.8 GiB are textures over memory another texture describes:
       inside a larger one, 17,139 (16,048 of them not at a level or slice of it), and partly
       over one, 14,629.
     - No texture was dropped for the budget until the commit limit. The textures' limit is the
       commit room, all of it. The textures reached it (11.8 of 11.8 GiB), the game's next
       64 KiB was refused, and it crashed (game+0xf10095). Run 247 ended the same way.
   - **Why the copies stay.**
     - `apply_title_writes` gives every texture under a write `last_use = frames`, storage writes
       included. So a texture whose memory the game streams something else into looks used.
     - Neither `droppable` nor the "memory reused" rule in `add_texture` ever finds it idle while
       the streaming goes on.
     - Yet on the console a write is not a use. A T# made before the write reads the new bytes.
       The game uses it only if the bytes are its own again: streamed levels of that very texture.
   - **How lifted programs reach a texture.** Only through the host slots of the game's
     descriptor heaps:
     - `native_view_refs` counts those slots;
     - `image_of` caches T#s, and a released view leaves that cache (`image_keys`).
     - A copy no slot names is therefore read by no program. If a slot names its T# again, the
       copy is made again from the bytes there now.
     - A copy written since a T# last named it needs an upload before any use anyway, so
       dropping it costs a remake, not the bytes.
   - **The rule (built).**
     - `Texture::written_since_named` is set by each sign that its bytes changed:
       - storage and title writes (`apply_title_writes`);
       - the watch's writes and the CPU writes over hashed textures (`check_live`);
       - the live check's and the watcher's changed checksums.
     - It is cleared when a T# makes or names the texture, or when the feedback marks say a
       program looked it up.
     - At each frame's end, `drop_stale` drops the textures that are written since named, idle
       (`droppable`: neither named nor written for 4 frames) and named by no slot. The cause is
       "its bytes written over, named nowhere", with its made-again-within-60 s count.
   - **Measured only, not dropped: such textures a slot still names.** The memory line counts
     them, and those not idle yet.
     - A slot may hold a stale T# the game will never read again: it overwrites slots only when
       it reuses them.
     - Or it may be a texture on screen whose levels are streaming in, read through a slot that
       does not change. Nulling that slot would leave it black until the game wrote it again.
     - The run's census says how much of the 2.8 GiB is which, before any rule for them.
   - **Not changed.** The safety net. A margin kept for the rest has no measured basis: run 197's
     dropped 44,718 copies, 43% of them asked for again. The rule should keep the textures from
     reaching the net; the run shows whether it does.
   - **Run 249 (the rule), against run 248 at the same storage point, 128,000 requests.**

     | | run 248 | run 249 |
     |---|---|---|
     | textures alive | 37,274 | 26,846 |
     | the texture pool | 4.3 GiB | 2.9 GiB |
     | GPU local | 10.3 GiB | 9.7 GiB |
     | process commit | 17.4 GiB | 16.1 GiB |

     - The rule dropped 12,661 copies, and 6,397 of them were made again within 60 s (51%). Those
       are textures the game streamed back to the same place and named again. While a copy is
       gone no slot names it, so this costs a remake and a whole upload, not the picture.
     - Idle copies the rule leaves, named by a slot, stayed at 0.1-0.5 GiB.
     - The census's "inside a larger one" is mostly not second copies. The largest such texture,
       a 1024x1024 at 0x6d7498000, has a copy of only its small levels (64 KiB), and 56
       textures lie where its missing levels would be. The census now counts the textures whose
       copy holds bytes the other's copy holds too (`copied_range`): the duplicates proper.
     - Run 249 still ended at its cap, now 20.8 GiB: other programs held 2.6 GiB more commit at
       its start than at run 248's. Process commit was 16.1 GiB and the title's pages 4.6 GiB.
       - Video memory 9.6 GiB:
         - textures 2.9 GiB;
         - targets 2.2 GiB;
         - the staging ring 1.2 GiB;
         - lazy tiles 1.0 GiB;
         - ray tracing 0.65 GiB;
         - card pages 0.64 GiB;
         - scratch 0.47 GiB;
         - the driver's 0.9 GiB.
       - GPU memory in RAM 1.2 GiB, of it the driver's command memory 0.86 GiB (802 host lists).
       - Heaps 2.2 GiB.
     - The page file on F: is set to a fixed 64 GiB, but F: has 57 GiB free, so Windows never
       made it. Only C:'s 14 GiB page file is in use, and C: has 7 GB free.
   - **Run 250 (2026-12-13: title hooks, textures by the title's events, lifted only; commits
     d3169ea, c146265, 41a3624).** It ended at its cap like 247-249, at 102,000 requests:
     - the cap was 19.9 GiB (the free commit at its start). At frame 1660 process commit was
       15.1 GiB and the game's touched pages 4.3 GiB, so 0.5 GiB was left. The textures took
       it (9.8 of 9.8 GiB), the game's next 64 KiB was refused, and it crashed at game+0x465a75
       on a reserved page of a mapped view (as runs 216 and 243);
     - the hooks all installed and the pager windows were found; 6,148 copies (568 MiB) were
       dropped when the game released their memory; no GPU loss, no draw or dispatch skipped, no
       lifted pipeline refused;
     - frame rate at the same storage points against run 249: 80k 17 / 16-20, 90k 16.3 / 11.5,
       97k 17.6 / 7.5 a second; 100k reached after about 80 s of loading against about 140 s;
     - uploads from 60k on: made 7.5 GiB, copy/load/CPU write 11.7 GiB, GPU write 7.1 GiB, and
       "view made again" 15,205 textures, 5.4 GiB (run 249's live check: 13,214, 4.8 GiB).
       0.75 MiB of uploads a storage request, against run 249's 0.97;
     - the staging ring grew to 1.5 GiB (peak 1.9 GiB; run 249: 1.2 GiB).

6. *Run 251 and the copies we cut (2026-12-13; the user: "do both options ... including the real
   fix").*
   - **Run 251** (Chrome, Discord and Steam closed first: the cap 27.2 GiB at start, 26.6 GiB at
     the end; no time limit). 225,000 storage requests and 14.5 GiB streamed, against run 250's
     102,000. It ended as runs 247-250 did: at frame ~2700 the game's next 64 KiB passed the cap
     and the title crashed (game+0x4e95730, a reserved page of a mapped view). At its last line:
     - the game 7.7 GiB (pages 4.6, allocations 3.0; the Series S gives 7.8);
     - ours on the card 13.0 GiB: textures 5.1 (40,455; the pool 81 chunks, **1.1 GiB of them
       free tiles**), targets 2.2, lazy tiles 1.6, ray-tracing structures 0.55 and their call
       buffers 0.59 (**scratch kind, 265 buffers**), other scratch 0.23, card pages 0.64, the
       staging ring 0.14 (its peak 0.95), the driver's 1.1;
     - in RAM: the driver's command memory 1.4 GiB (1,084 host lists, 1,210 allocators), heaps
       3.1 GiB (ours 0.9).
     - Frame rate while the world streamed: 4-7 a second.
   - **Cut 1: the staging ring.** The GPU path detiles a texture's bytes into a buffer in video
     memory and copies the buffer into the texture: a compute program cannot write a compressed
     texture through a view of its own format. The ring is sized at twice the largest ask of
     600 upkeeps, so a burst holds up to 1.9 GiB (run 250), and every byte uploaded is copied once
     more on the GPU.
     - *Sources.* GDK: on the console a texture is its memory and a descriptor; nothing is copied.
       ref\larp detiles on the CPU into upload memory and copies that (larp-gpu texture.rs
       `detile_into`). D3D12 (DirectX-Specs, VulkanOn12 "Format List Casting"): a compressed
       resource may list uncompressed formats of its unit size, and a cast view of it has one level
       and one slice. The spec does not say whether such a resource may take
       ALLOW_UNORDERED_ACCESS, what size the view has, or what the flag costs.
     - *The probe* (`am-probe --texel-uav`, RX 9060 XT). 16 formats (BC1-BC7 and sRGB, 8- to
       128-bit, float and shared-exponent) on 4 shapes (2D, odd sizes at a small level, a slice of
       an array, a level of a volume). Each is made placed and reserved, written by a program
       through a view in R8/R16/R32/R32G32/R32G32B32A32_UINT, copied out and checked:
       - all 64 cases have every element right;
       - the view's size is in elements, blocks for a compressed format;
       - size and tiles are the same with the flag as without;
       - the debug layer is silent once the list also names the family's other format. Without
         it, CreateShaderResourceView in the title's sRGB/UNORM sibling is refused and the device
         removed: an explicit list must name every view format.
     - *The design.*
       - A title texture whose element (or block) is 1, 2, 4, 8 or 16 bytes, outside the depth
         families, is made with ALLOW_UNORDERED_ACCESS and a castable list: the unsigned format of
         that size and its family's other typed formats (`title_texture_writable`). All four places
         that make one take ID3D12Device10's calls: placed in the pool, reserved, committed, and a
         moved texture's twin.
       - Any other texture, or a device without relaxed casting, is made as before and uploaded on
         the CPU path (the upload ring and a copy).
       - The upload program writes each element into the texture itself, one thread an element:
         - its bytes come from title memory through the page table, or from the upkeep's upload
           buffer when staged;
         - they are stored through a view of the subresource in the unsigned format
           (ResourceDescriptorHeap). Each subresource uploaded takes a helper slot of the
           translated heap, given back once the GPU is past the upkeep (Retired).
       - Gone: the staging ring, its copy pass, the staging pool and `staging_buffer` (unused
         already), and the staged root signature's UAV.
     - *Expected.* The ledger's buffer kind falls by the ring (0.14-1.9 GiB of video memory, and
       the same commit). A copy of every GPU-path upload's bytes goes from the GPU.
   - **Cut 2: the ray-tracing call buffers.** Each build call takes its decoded inputs, scratch
     and uploads from a pool by power-of-2 size (ray_tracing.cpp `take_buffer`). A buffer is
     given back once the GPU is past the call, and nothing lets it go: the pool keeps every
     buffer any call ever needed (run 251: 265 of them, 589 MiB). Following the bindings' pools
     (`kPoolIdleMs`), a buffer idle for a second is let go. The status line counts the idle ones.
   - **Run 252** (2026-12-14, cuts 1 and 2; the same conditions as run 251: no time limit, the
     cap 26.7 GiB). The unit test of the upload program now writes every subresource of a texture
     made as the runtime makes them (1- to 16-byte elements, BC1 and BC7, six modes), read back
     and compared: all right. In the run, at the same frames as run 251:

     | frame | process commit | GPU local | ledger video memory | buffers (the ring) | scratch |
     |---|---|---|---|---|---|
     | ~1000 | - | - | - | 661 MiB (peak 784) -> 4 MiB | - |
     | 2134 | 18.3 -> 15.5 GiB | 11.1 -> 8.7 GiB | 10.2 -> 7.7 GiB | - | - |
     | 2400 | 20.8 -> 18.6 GiB | 13.1 -> 11.1 GiB | 12.0 -> 9.0 GiB | 4 MiB | 773 -> 223 MiB |

     - Cut 2: 866 call buffers (1.5 GiB) let go idle in the run; the pool held 0-1 at a time.
     - No upload-path message: every title texture was made writable or by the old calls, and no
       upkeep was short of helper slots.
     - It ended at frame ~2400 (00:05:49) on a GPU hang, not the commit cap. The hang was in
       e8f580d5 (CS_RTDistantShadowTrace32_Tiled, an ExecuteIndirect of 340 groups), with no
       page fault. This program walks rays and hung the same way in runs 172, 178, 189 and 198,
       before these cuts (ray-tracing.md, "Walks into wild addresses"). Its three "structure not
       built: no video memory" lines came after the GPU had stopped (the fence stood from
       00:05:49), not before. So whether the cap still ends a run at run 251's point is not
       measured yet.
   - **Run 253** (the same build and conditions, the cap 26.7 GiB). Past run 251's end: at frame
     2700 the commit was 19.8 GiB (run 251: 21.0), at 3000 still 19.8. It ended as run 251 did, at
     the cap, but at frame ~5170: 324,000 storage requests and 22.1 GiB streamed (run 251:
     225,000 and 14.5 GiB), no GPU loss. The frame rate over the first 45 five-second spans: 10.4
     a second (runs 251 and 252: 10.7 and 10.9).
     - The commit near the end (frame ~4500, 21.0 GiB) by owner:
       - video memory 12.5 GiB: ours in the ledger 11.4, the driver's 1.1;
       - the driver's command memory in RAM 1.3 GiB (1,190 host lists, 1,317 allocators);
       - the game's allocations 3.0 GiB;
       - heaps 3.7 GiB: our C++ heap 1.3, the driver's and Windows' 2.4.
     - The ledger at frame 5165: textures 5.1 GiB (82 chunks, **1.2 GiB of them free tiles**;
       the safety net never set a chunk draining), targets 2.2, lazy tiles 1.6 (1.1 in use),
       ray-tracing structures 1.6 with their hit-triangle positions 0.3, card pages 0.64,
       scratch 0.55 (0.34 at frame 4500).
     - In the last 10 s private memory grew 302 MiB (four 64 MiB blocks among 24 new
       allocations), and the title's next 64 KiB passed the cap.
     - Next, by size: the pool's free tiles (1.2 GiB), the driver's command memory (1.3 GiB), our
       C++ heap (1.3 GiB), the lazy tiles not in use (0.5 GiB). Each is measured before any rule.
   - **Measured only, for after the run.**
     - The pool's free tiles (1.1 GiB). A chunk goes back only when all of it is free. A texture
       that holds a placed run cannot move, and is pinned while in use. How much could go is
       measured before any rule.
     - The host command lists (1,084) and the RAM the driver keeps for them.
     - The lazy tiles (1.6 GiB).

7. *Run 254 and the host command allocators (2026-12-14; the user: "do memory first", real RAM
   only, near the console's 8 GB).*
   - **Run 254** (the heap census, `AMERICAS_HEAP_SITES=1`; stopped as planned at 180,000
     requests, frame ~1800, process commit 19.3 GiB):
     - the title keeps 625 command lists alive; our host side holds 1,179 allocators for them,
       every one made still alive; the driver's command memory in RAM is 1.2 GiB;
     - our C++ heap, 767 MiB, by site (`scripts\symbolize.py` names them): the storage workers'
       read buffers 158 MiB (12 blocks), the descriptor shadows' tables 104 MiB (3 blocks),
       pipelines about 105 MiB, buffer views 72 MiB, the texture table 34 MiB, recordings 67 MiB;
     - over its last 110 s the heap grew 290 MiB: buffer views +67, recordings +67, the storage
       buffers +20, the texture table +12; the rest stayed flat;
     - with the census on the frame rate fell to 4-5 a second (a stack capture every 64 KiB
       allocated): a switch for measuring only.
   - **The allocators.**
     - *Now.* Each console list (`HostList`) keeps its own allocators for its whole life, and makes
       one more whenever it records while its last is still in flight. An allocator's memory grows
       with what is recorded from it and is kept at its reset (D3D12). AMD's driver keeps at least
       a 1 MiB chunk in RAM per allocator (run 223's trace: 619 one-MiB chunks), so 1,179
       allocators hold 1.2 GiB, though most lists record a few KiB.
     - *GDK* (ID3D12CommandAllocator::Reset): the title resets an allocator once the GPU runs no
       list recorded from it; any number of lists record from one allocator, one at a time.
     - *ref\larp* (crates/larp-gpu/src/allocators.rs): a thread takes an allocator for the frame.
       Every list it opens in that frame records from it while no other list is recording from it,
       and a second open list takes a second allocator. Each list holds a lease until its work is
       done or dropped. Once the frame has moved on and every lease is back, the allocator is reset
       and goes back to its thread's free allocators: kept per thread, so a busy thread's
       high-water mark does not spread to the others.
     - *The design* (host_allocators.cpp):
       - `HostAllocator`: the D3D12 allocator, plus what lives as long as the commands recorded
         from it, moved from `HostList::Allocator`: the indirect argument buffers and the shadows
         its lists keep. Its state: leases out, a list recording, taken by a thread for a frame,
         the highest submission among its lists.
       - A recording holds an `AllocatorLease` from `host_begin` until its work is submitted (it
         gives the submission's fence) or dropped. Dropped means a reset, a lost device, a refused
         Close, or the part or list destroyed. The lease is RAII: every path that freed an
         allocator by storing fence 0 now drops the lease.
       - *Taking*: the first of this thread's allocators for the present frame
         (`frames_presented`) that no list is recording from; else one of this thread's free
         ones; else a new one. While no frame is presented (loading), a thread's allocators take
         its lists for a second at most: their memory grows with every list until their reset.
       - *Giving back*: at a thread's first take in a new frame, its allocators stop being taken.
         One that no lease and no recording holds is retired. It is reset once the GPU has passed
         its highest submission (checked at takes), then goes back to its thread's free
         allocators, or is let go if that thread has ended.
       - Free allocators idle for a second (`kIdleMs`, the bindings' pools' rule) are let go.
       - `HostList` keeps its D3D12 list: once closed and submitted, D3D12 lets it be reset onto
         any allocator. The lists are not pooled; their count and the driver's memory for them
         are measured first.
     - *Expected*: allocators about recording threads × frames in flight, tens instead of 1,179.
       Most of the driver's 1.2 GiB of command memory goes, and the indirect argument buffers
       (the scratch kind) with it. The memory owners line counts the allocators: alive, taken,
       waiting for the GPU, free, made, reset.
   - **The buffer views.** Each distinct buffer view the title made (address, size, kind, format,
     stride) got an entry in a table for the process's life: its descriptor carried the entry's
     index (native_note_buffer). The title makes views at ever new addresses, so the table only
     grew: 72 MiB at run 254's end, and 67 MiB more in 110 s. But the descriptor's 8 words have
     room for the whole view: the V# (words 0-3) holds the address. Word 5 and the low byte of
     word 6 hold the size, which is 40 bits. Word 6 also holds the kind, raw and the format, and
     word 7 the stride. As on the console, the descriptor is now the view, and the table, its
     index and its lock are gone (`buffer_of` reads the view back).
   - **Run 255** (both; stopped as run 254 at 180,000 requests, frame 1962), against run 254 at the
     same point:

     | | run 254 | run 255 |
     |---|---|---|
     | process commit | 19.3 GiB | 17.3 GiB |
     | the driver's in RAM (command memory) | 1.2 GiB | 658 MiB |
     | the driver's on the card | 1,021 MiB | 647 MiB |
     | scratch (indirect argument buffers) | 204 MiB | 80 MiB |
     | our C++ heap | 767 MiB | 671 MiB |
     | host allocators alive | 1,179 | 17 (203 made, 3,357 resets, 37,140 recordings) |

     The frame rate was 10-25 a second; no GPU loss, no refused reset. The texture pool was
     smaller too (3.5 against 4.9 GiB): the runs' scenes were not the same at that point.
   - **The host lists.** In run 255, at frame 1500, 14 lists had been made, and the driver held
     32 MiB. At its end 1,158 lists had been made, one or more for each console list, and the
     driver held 658 MiB: about 0.57 MiB for each list. D3D12 lets a list be reset onto any
     allocator once it has been executed, so a list is held only from its recording to its
     submission (or its list's reset). The free ones are shared (`give_host_list`,
     `take_host_list`: the last given back is taken first) and kept. HostList's spares are gone.
   - **Run 256** (the shared lists, with a free one let go after a second; stopped at 180,000
     requests): the driver's command memory fell to 133 MiB (from 658), process commit 17.1 GiB.
     But 4,128 lists were made and 3,465 let go: the title records a list's worth of work in
     bursts, so a list let go after a second was made again at the next burst. After frame ~1800
     the frame rate fell to 2-4 a second, with 12 waits on new pipelines; the scene had more new
     pipelines than run 255's (compute 952 against 867, mesh 621 against 438), so not all of the
     fall is the lists. The idle rule is gone for lists (the best part is no part): a free list
     keeps its share of the driver's memory, but the lists made are bounded by the most held at
     once (recorded and not yet submitted), as the free ones are taken first; making them again
     costs more than keeping them.
   - **The pool census** (run 256, every memory line): of the pool's 49-53 chunks, every one is
     pinned by a texture in use that cannot move (a placed texture, or an array). Compacting by
     moving gives back nothing; it would take placed textures that can move (a new resource and
     every view of it rewritten), which is not worth its parts while the chunks are this full.
     No rule acts on the census; it stays in the memory line as the measure.
   - **The title's budget, kept for the title.** Runs 247-253 ended at the PC's commit limit with
     the safety net never having fired: the textures' commit room was the process's room, and
     our copies filled what the title's next allocations needed. The commit room for textures now
     leaves out the title's budget left (`hle::title_budget_left`: the console's title memory,
     7,776 MiB on Series S, less what the title holds: physical pages, committed virtual memory
     and its heap). The textures' limit line says how much is kept.
   - **Run 257** (the lists kept, the reserve): the game crawled from 30,000 requests on, at
     0.2-2.4 frames a second where runs 255 and 256 ran 18-28, with the GPU idle and the game on
     about one core. The reserve asked the title's committed memory at each texture made
     (`texture_room`), and `committed_bytes` walked every one of the title's allocations with
     VirtualQuery under the title memory's lock, which the game's own allocations and faults
     wait on. It is now counted at the title's commits and frees (`TitleMemory::allocate` and
     `free` measure the pages they change), and the physical pages come from their atomic count:
     asking costs nothing. The memory owners line shows the count beside the walk's figure. The
     lists kept did their part: 12 host lists made in all (run 256: 4,128). The menus took 94
     presses where runs 255 and 256 took 9.
   - **Run 258** (the count; the region census on; stopped at 180,000 requests). Its frame rate is
     runs 255's and 256's: 17-28 a second to 100,000 requests, then 3-4 in the world's load,
     where all three slow alike. So run 256's late slowdown was the scene, not its lists. The
     menus took 8 presses. Process commit 17.5 GiB at the end.
     - The lists kept cost memory: 324 made, 232 of them free at the end, and the driver's
       command memory 330 MiB, against run 256's 133 MiB with the one-second rule at the same
       frame rate. The rule is back for lists.
     - *The region census* (`AMERICAS_REGION_SITES=1`, memory/region_sites.cpp: every loaded
       module's imported VirtualAlloc, VirtualFree and its heap calls for blocks of a MiB or more
       go through ours, which keep each allocation's maker). The memory owners' "rest", 2.3 GiB:
       - **the game's APU heap, 254 MiB** in two blocks (ApuAlloc). The title asks
         ApuCreateHeap for 255 MiB cached and 2.2 MiB non-cached; the GDK says the console makes
         that heap once, from the title's memory, for its wave assets and queues. It is the
         game's, as on the console: counted as the game's now (`hle::apu_heap_bytes`);
       - the storage workers' buffers, 83 MiB in 12 (the load never paused: their idle rule
         had no chance);
       - the native views' host-heap shadows, 104 MiB (ours, counted in our C++ heap);
       - D3D12's command list objects, 25 MiB for 406 lists;
       - the driver's own allocations, about 50 MiB;
       - heap segments, 1.8 GiB in 178 allocations, "not seen": the process heap and the
         driver's heaps, with their free space. Run 259 samples every module's heap blocks (one
         each time a MiB is allocated on a thread) to split them by module.
   - **Run 259** (the one-second rule back for lists; every module's heap blocks sampled; stopped at
     180,000 requests, frame ~2050, process commit 17.3 GiB). Its frame rate is runs 256's and
     258's: 26, then 19, then 3.4 a second in the world's load.
     - *Lists*: 2,025 made, 1,737 let go idle, 284 free at the end; the driver's command memory
       216 MiB (run 258, lists kept: 330 MiB; run 256: 133 MiB).
     - *The heap blocks by maker* (one block sampled each time a MiB is allocated on a thread,
       kept until it is freed; D3D12's frames named with Microsoft's public symbols, ours with
       `scripts\symbolize.py`): 1.8 GiB.
       - Ours, 838 MiB: the game's APU heap 254; the host heaps' shadows 104 (sized to the lifted
         programs' 2^21 view slots, as the D3D12 heap must be: the title's heap has 1,245,184, so
         42 MiB of them shadow slots the title cannot write; the size is the programs' interface,
         changed only with a recompile); the console pipelines 66; the storage workers' buffers
         47; recordings 34; the texture table 23.
       - D3D12, 560 MiB: the runtime's object for each placed texture, 218 MiB (40,949 textures
         alive: about 5.4 KiB each, CreatePlacedResource); for each reserved buffer, 120 MiB
         (CreateReservedResource: the 25 one-GiB mirrors of the title's GPU addresses, every
         address in two of them, and the lazy pool's chunks; about 300 bytes a 64 KiB tile);
         pipelines 87 MiB (CreatePipelineState); DRED's breadcrumbs for its command lists 31 MiB.
       - AMD's driver, 429 MiB (its largest site 152 MiB; no public symbols).
     - So the C++ heaps follow what we keep on the card: a texture alive costs its D3D12 object
       besides its copy, a mirror its tile table.
   - **Where it stands** (run 259 at 180,000 requests: 17.3 GiB of process commit, and the game's
     physical pages, 4.4 GiB touched, beside it in their section; 21.7 GiB in all):
     - the game, 7.8 GiB: its physical pages, its allocations 3.0, its images 0.18, its APU heap
       0.25. That is the console's Series S budget, all of it the game's;
     - on the card, 10.1 GiB in the ledger: textures 4.9 (copies in the PC's layouts, 1.3 GiB of
       them over bytes another texture's copy holds too), targets 2.2 (one copy: the title never
       commits most of their memory on the CPU side), lazy tiles 1.2, ray-tracing structures 0.87,
       card pages 0.77 (the one copy of the pages storage writes), scratch 0.18; the driver's 0.56;
     - in RAM besides: the driver's and Windows' heaps 1.9 GiB, ours 0.9 GiB, uploads 0.32.

     A D3D12 texture cannot be read in the console's layouts, so what the GPU samples is a second
     copy of the title's bytes (memory-plan, "One copy per byte"). The textures and the lazy tiles,
     6.1 GiB, are that second copy. Bringing them to one copy needs the programs to read title
     memory in its own layouts: a GPU redesign, a prototype first, and the user's decision.
   - **The storage workers' buffers.** Each worker kept its three buffers (the source, zlib's
     output, BCPack's) at their largest until a request passed 64 MiB. A worker with no request
     for a second now gives them back (the pools' rule). The console decompresses through the
     title's staging buffer (32 MiB here).
   - **The pool's free tiles, measured first.** The memory line now says what keeping the pool's
     free tiles to one chunk (the pool's growth step) would give back: the chunks no texture in use
     pins (one that cannot move: placed, arrays), the emptiest first, whose textures in use fit in
     the others' free tiles. The safety net's draining is now one function (`drain_chunks`), which
     both use. No rule acts yet.

**What ReBAR changes.** The upkeeps' staging (512 MiB of RAM) and the upload ring (512 MiB) can
be written straight into video memory: one copy instead of RAM + card. Commit: Windows charges
commit for video memory, so every GiB less on the card is a GiB less commit.

8. *The three asks of 2026-12-15* (the user: "do all 3 things", after runs pc-way-1 and pc-way-2
   stopped at the commit cap, frames 2074 and 1857; the cap was the free commit at start, 22.2 and
   23.2 GiB, against run binds-leave-5's 23.8 GiB, which reached the world with the same profile:
   process commit 18.9 GiB at frame 1800 plus 4.4 GiB of the title's touched pages).
   - **Ray-tracing structures with ray tracing off** (pc-way-2, frame 1857): 2,522 bottom levels
     and 4 top levels in 572 MiB (slabs of 32 MiB, 93% used), and the hit-triangle positions,
     162 MiB. They are read: the title's lighting (screen probes, irradiance cache), distant and
     laser-light shadows trace rays with no setting of their own (lifted-runtime.md, runs 61-66);
     45,476 views of host structures were made. Nothing to cut.
   - **Textures over bytes another texture's copy holds** (the same frame): 24,463 textures,
     2.3 GiB on the card, but that is the whole size of each overlapping texture; the title bytes
     held twice are 390 MiB. Of the overlaps only 249 (15.8 MiB) lie at a level or slice of the
     other in its shape, the one case a D3D12 subresource view could share; the rest are other
     shapes over the same bytes (formats, sizes, offsets), which a D3D12 texture cannot share,
     and run 205 measured that such copies are read together. Nothing worth building.
   - **One copy, the title's GPU memory in video memory**: not possible as said. Section 1 found
     it: nothing in user mode maps video memory at an address we choose, and the title's CPU
     address is its GPU address. The ways to one copy that remain:
     - (A) the programs read title memory in the console's layouts (the tiled-memory redesign,
       prototype only): texture units cannot sample those layouts, so a sample becomes the
       program's own addressing, decode and filtering, over PCIe for bytes in RAM;
     - (B) the card copy becomes the bytes' one home and the RAM page's commit goes back: today
       impossible, since a page-file-backed SEC_RESERVE section cannot decommit a page (section
       1's probe); it needs the pool in sections small enough to close one (a page, or a few),
       and a way back for a CPU access (the texture tiled back into the console's layout, copy.cpp
       `aim_at_pattern`) where the PC form is lossless.
     Both are large; the user decides after the numbers.
   - **The user's answer: the PC release's way** (2026-12-15: "How does AAA games and how would
     rockstar handle this for a pc release? That's the way we wanna do it"). The GDK's D3D12 pages
     (d3d12_heap_type: a discrete adapter's textures in the pool with the most GPU bandwidth, no
     CPU access; WriteToSubresource: textures cannot reside in local video memory that way, use
     the upload heap and CopyTextureRegion) say it: a texture lives once, in video memory; its
     bytes pass through upload memory, staging only. For us the title page storage writes a
     texture into is that staging: (B).
   - **The census (run pc-staging-census-2, frames 1500-2100; TitleMemory::staging_census, in the
     texture memory line).** Of the lazy pool's 3.1-3.3 GiB in RAM, the pages whose every byte lies
     under textures whose copy is whole and current: 182-591 MiB; in whole 1 MiB chunks 125-234
     MiB, 2 MiB chunks 102-160 MiB. Our copies hold the levels in use only (levels on demand: 7.5
     GiB of levels not made), so most texture bytes in RAM have no copy to be their home; the rest
     share pages with what the CPU builds. (B) would give back at most ~0.2-0.6 GiB, for the pool
     rebuilt in small sections and a way back for CPU touches: not worth its parts. The census
     stays in the memory line.
9. *Plenty of RAM free at the refusal* (the user, 2026-12-15: "there are plenty of ram left? over
   4gb"). Run census-kinds was refused at frame 1595 with 5.8 GiB of RAM free and a working set of
   11.9 GiB. The limit was commit, not RAM: process commit 15.0 GiB, of it video memory 9.3 GiB
   (Windows charges a process's video memory to its commit, so it can move it into RAM), plus
   the title's 4.3 GiB of touched pages, against the cap run-game.ps1 took at start, the free
   commit then (20.0 GiB). Other programs commit more than they touch, so free commit and free RAM
   differ by gigabytes; Windows itself would have refused within ~0.7 GiB more. The cap was also
   stale: 23.7 GiB was free minutes later (Chrome closed). Now no cap by default: the title's
   commits check what Windows has left to commit at each commit (`commit_room_for`,
   GlobalMemoryStatusEx's ullAvailPageFile), as the textures' room already did; `-MemoryMiB` sets
   a cap of our own only when asked.
   - **Where the commit goes** (the memory owners line at the refusal): outside video memory
     10.5 GiB, which is the RAM really used: the game 7.8 GiB (its touched pages 4.4, its
     allocations 3.0, images 0.18, APU heap 0.25: the Series S budget for CPU and GPU together),
     ours 0.97 GiB, the driver's, Windows' and stacks 1.8 GiB. Video memory 9.3 GiB: textures
     3.9 (copies of title bytes), render targets 2.2 (title memory the CPU side never committed:
     one copy), lazy tiles 1.2 (copies of lazy-pool pages in RAM), card pages 0.77 (one copy),
     ray tracing 0.47, the rest pipelines, descriptor heaps and the driver's. So "3x the Series S"
     is commit: 7.8 (the console's whole budget, in RAM) + 9.3 (what the GPU reads, in video
     memory) + 2.8 (ours and the driver's). In RAM alone it is 10.5 GiB against the console's 7.8.
   - **Held twice** (the same frame): the texture copies' bytes in RAM ~1.0 GiB (lazy-pool pages
     under textures), the lazy tiles 1.2 GiB, and textures whose bytes the title moved on from
     (named in no title heap 1.2 GiB, its memory held by nothing 0.19 GiB) still on the card:
     with no texture over the budget, nothing drops them until the room runs out.
   - **Run live-commit** (the live check, 21.8 GiB free to commit at start): past the load with no
     commit refused, stopped at frame 3300. There: process commit 18.3 GiB, working set 15.3 GiB,
     video memory 11.9 GiB of the 14.3 GiB budget (3.1 GiB shared), RAM 4.7 GiB free; outside
     video memory 10.8 GiB (the game 7.9, ours 0.84, the driver's and Windows' 2.1).

10. *One copy per texture, a view per T# (2026-12-15; the user: "the overlapping texture copies").*
   - **What the census missed** (section 8 looked only at textures inside a larger one). Run
     live-commit, frame 3300: 5,562 copies (816 MiB) lie over the very range of another copy in
     its format, and 2,566 (194 MiB) over its range in another format. The log names them: 72,000
     "second copy of a texture made at its address" by frame 3300 (7.3 GiB made), each the same
     description, levels and texel size as a copy there, its T# naming other levels (e.g. levels
     5-5, the other's 0-5). Copies are keyed by the T#'s words (`images.find(words)`), so every
     other T# of one texture made a copy of its own.
   - **Sources.** GDK: a texture is its memory and a descriptor; any number of descriptors name
     one memory. `ref\larp` (formatviews.rs, resource.rs `cast_at`): one host copy per title
     resource, and the views placed at its memory are views of that copy, in another format where
     the copy is made castable. D3D12: a shader resource view names its levels
     (MostDetailedMip, MipLevels), its clamp and a format the resource casts to; any number of
     views of one resource.
   - **The design.** A title-memory T# with no image of its own (add_texture, before the room
     check: a view costs no video memory) looks at the copies at its address (`by_address`). One
     serves when its host description equals the one this T# would make (`title_host_desc`:
     dimension, size, slices, levels), its layout is the same (size, swizzle mode, element size,
     levels, slices, planes, thickness), and the T#'s view format is the copy's format or one it
     casts to (`host_texture_castable`; neither format converted by title_texture_format, so the
     bytes are the same bytes). Then the T# gets a view of that copy (`title_view_desc`, the
     view make_title_texture makes, and write_title_view's clamp at the copy's first level),
     kept in the texture's `shared` views, indexed in `by_view`, and an image of its own.
   - **Every path of a texture handles all its views:** erase_image_of and drop_picked (their
     images and slots go with the copy, released after the GPU as the first view's), the growth
     of levels (each view made again from the new first level; the levels wanted are the least
     any of its T#s reads, `first_read_level`), a refused growth, erase_texture's index, the
     slots that name it (`named_slots`, for the upload wait, the drops and the census), and the
     feedback marks. Moves keep the resource (CopyTileMappings onto it), so views stay.
   - **Expected.** The 816 MiB and part of the 194 MiB go from the card (and from commit), and
     the uploads and detiles of those second copies with them. The memory line counts the views.
   - **A cast needs the copy's own list.** `host_texture_castable` reads a mark only the GPU's own
     textures carry; a title copy is castable when make_texture gave it title_texture_writable's
     list (it then has unordered access), so share_copy asks that list. The unit test
     (d3d12x_tsharps_of_one_texture_share_its_copy: the whole chain, a clamp, levels 2-5 and the
     sRGB T# of one BC1 texture view one copy; dropped, all four views go) found it.
   - **Run shared-views** (2026-12-15, the same profile and stop as run live-commit, frame 3300):

     | at frame 3300 | live-commit | shared-views |
     |---|---|---|
     | textures alive | 61,619 | 38,950 (and 25,287 T#s viewing them) |
     | the texture pool | 93 chunks, 5.8 GiB | 71 chunks, 4.4 GiB |
     | texture memory on the card | 5.0 GiB | 3.7 GiB |
     | GPU local | 11.9 GiB | 10.2 GiB |
     | process commit | 18.3 GiB | 16.2 GiB |
     | over the same range and format / another format | 5,562 / 2,566 | 0 / 583 |
     | second copies made in the run | 72,000 | 8 (formats the copy does not cast to) |
     | frames a second, frames 2400-3000 | 5.38 | 7.47 |
     | the upkeep a submission | 11.4 ms | 7.2 ms |

     Uploads by frame 3300: 23.3 GiB against 22.1 (a view made marks the copy to read again, as a
     view made again always did). No GPU fault, loss or crash.

11. *One home for streamed data (2026-12-15; the user: "One home for streamed data").*
   - **What is held twice now** (run live-commit, frame 3300): the lazy tiles, 1.0-1.4 GiB of video
     memory, are copies of lazy-pool pages whose bytes stay in RAM; and page-number storage writes
     over pages already committed (run 219: 24,427 pages, 1.5 GiB) are written to RAM, then copied
     to a tile. Card pages (2a) are one home already, but only for pages never committed.
   - **Why not the earlier ways.** A window reading the lazy pool in place commits and pins whole
     64 MiB chunks (the shared budget ran out, gpu_memory.cpp); decommitting a section page is
     impossible (the probe: error 87), so (B) needed the pool in per-page sections, a rewrite of
     every mapping of the game's memory.
   - **The way: discard, not decommit.** The goal is RAM (the user: real RAM only). The probe found
     DiscardVirtualMemory gives a section page's RAM back (its commit stays, which the live commit
     check sees). A page whose bytes live on the card (a home tile, CPU-visible video memory) can
     give its RAM back: discarded, and every CPU view of it made PAGE_NOACCESS (views_of_pages),
     as the write watch protects views. A CPU touch faults; the handler (commit_on_fault's path)
     reads the card page back into RAM, restores the views' protection, and the page leaves its
     card home, counted by who touched it.
   - **Which pages.** Only pages the CPU is not using: those storage writes by page number (the
     game never touched such pages in runs 213-219) and pages whose last writer was the GPU path,
     not the CPU's address writes (run 215: the CPU builds objects in those pages; each fault-back
     costs ~2 ms, a 64 KiB read of uncached video memory). The lazy tile of such a page becomes
     its home tile (a tile in a home heap, as card pages are), so the GPU reads the one copy.
   - **Steps, each measured.** (1) A probe (am-probe): DiscardVirtualMemory on a view of a
     SEC_RESERVE section page, then NOACCESS on its views, the fault, the read-back from a GPU
     upload heap: correct bytes, cost per page, RAM given back (working set). (2) Page-number
     writes over a committed page: discard instead of writing RAM, write the card page. (3) Lazy
     tiles of pages only the GPU path wrote: moved into home tiles, the RAM page discarded.
     Each with the census in the memory line: pages given back, fault-backs by who, RAM.
   - **The probe (am-probe --discard-home, 2026-12-15; 2,048 pages, our view and two title views
     of a SEC_RESERVE section, the home a GPU upload heap):**
     - the round trip is right: every page faulted back once, 0 words wrong through either view;
     - a page resident in any view stays in RAM whatever the others do: given back only once every
       view drops it (VirtualUnlock on memory not locked takes a range out of the working set);
     - VirtualUnlock on every view, then MEM_RESET through ours: 31 us a page one at a time, 19 us
       in runs of 16; the RAM all goes back (112-114 MiB of 128 more available). DiscardVirtualMemory
       does the same at 578 us a call (25 us a page over 2,048 at once): MEM_RESET it is;
     - NOACCESS on two views: 2.7 us a page; the copy to the card 12 us a page;
     - a fault back: 1.9-2.1 ms a page (the CPU reading 64 KiB of video memory), so only pages the
       CPU does not use are given back;
     - the commit stays (section commit), as expected.
   - **A committed page is moved, not protected** (read 2026-12-15: title_memory.cpp
     write_card_page, commit_on_fault, fill_from_card). Card homes today rely on the RAM page
     being uncommitted: every access faults by itself, whatever any protection says. A committed
     page given back with MEM_RESET would rely on NOACCESS alone, and three things change view
     protection (the title's protect(), the write watch, the census guards): any of them would
     make a reset page readable, and the CPU would read garbage. So such a page's views are
     remapped onto a slot never committed (the lazy pages get a slot indirection, as the committed
     pool's pages have: slot_of_), which faults by itself; the old slot is MEM_RESET (no title view
     maps it any more: VirtualUnlock on our view, then the reset gives its RAM back) and is the
     next slot a first commit takes, so commit does not grow. fill_from_card and every check of
     homed_ then work unchanged.
   - **Expected.** RAM down by the pages given back (up to the 1.5 GiB of run 219 and the lazy
     tiles' 1.0-1.4 GiB, less what the CPU brings back); video memory about the same (a home tile
     replaces the lazy tile); commit the same.
   - **Who keeps them in RAM (run shared-views, frame 3300).** 4.5 GiB of the 4.6 GiB of physical
     pages are committed, the lazy pool's 3.5 GiB of it; the working set is 15.3 GiB. Pages first
     committed by our code: 39,821, all but one by storage writes to addresses (dstorage `execute`,
     `guarded_store`); storage writes by page number that found a lazy page in RAM: 79,938 over
     pages our code committed, 20,960 the kernel's, 15,112 the game's. So the streaming heap's
     pages carry address-written (CPU) data first, then are written by page number (the GPU's,
     never touched by the game's code): those writes are the moves. Views are small: 56,370 views
     for 75,000 pages, so remapping a page's views is cheap.
   - **The move, as built (read 2026-12-15: title_memory.cpp, gpu_memory.cpp card pages, lazy
     chunks, update_tiles, take_lazy, record_lazy_copies, map_gpu_pages, queue.cpp's page
     mappings).**
     - *Slots for lazy pages.* A lazy page has a slot (lazy_slot_, at first its own index), as
       the committed pool's pages have. All slots stay in [0, lazy pages): the GPU side's chunks,
       windows and codes are unchanged. Each slot keeps the addresses of its page in every view
       (slot_views_, at map_view and unmap): a page's views are found without walking all views.
     - *When.* A storage write by page number (write_pages) over a lazy page committed in RAM and
       not on the card, with card pages on. Writes to addresses keep the RAM rule (run 215).
     - *The partner.* A free lazy page whose slot was never committed, is not on the card, and is
       in no view (a rotating search over the free pages). The two pages swap slots: the written
       page takes the never-committed slot, the free page the RAM slot. Commit does not grow: the
       RAM slot stays committed and serves the free page when the title takes it again.
     - *The card page.* The GPU side (CardHomes::move, under its lock) writes the whole page into
       the new slot's card page: the RAM page's bytes with the request's over them (a whole-page
       write needs no read). Every page-table entry naming the old slot (pool_page_names: the
       title's GPU page mappings, queue.cpp copies them by slot) names the new one, so the GPU
       reads the card page from the next flush on, as for any card page. The old slot's upload
       marks end, and its page leaves our mirror view's working set.
     - *Refused, the page stays in RAM as before:* no free never-committed slot; no card page
       (room); the old slot in a copy plan being recorded (record_lazy_copies reads its mirror
       without the lock: reset under it, it would upload zeros), in the texture uploads' plan or
       the rebuild's; or its copy holds GPU writes RAM has not (gpu_wrote) and the write leaves
       part of the page.
     - *The views.* Under title memory's lock (alone: views change), every view of the old slot
       is cut around the page and the page mapped from the new slot (unmap, map_view): the new
       slot is never committed, so every CPU access faults by itself, whatever any protection
       says, and fill_from_card brings it back (counted). The CPU views' entries follow
       (CardHomes::moved), as for a new card page.
     - *RAM back.* The old slot leaves our view's working set (VirtualUnlock) and is reset
       (MEM_RESET): its RAM goes, the commit stays (the probe: 31 us a page).
     - *Counted* in the card pages' line: pages moved, RAM given back, refusals by cause.
     - *Not in this step:* the lazy tiles of pages written by address (meshes the CPU built):
       measured after the moves.
   - **Measured (2026-12-15: runs one-home, play-one-home, slot-views; frames counted from
     the world's load at frame 900 in each).**
     - *RAM:* 30,808 pages moved by frame 3600 (1.9 GiB of RAM given back), 501 refused by the
       GPU side, none for want of a slot. At an equal point after the load, RAM free 5.2 GiB
       against 3.1 GiB in run shared-views; the working set 9.3 GiB against 15.3 GiB.
     - *Commit, the limit that ends runs now:* a move frees RAM, not commit (MEM_RESET keeps it,
       and the card page is video memory, which Windows charges to our commit too). The play run
       (the user, sound on) ended at frame ~9000 with "bad allocation": Windows' commit (37.8 GiB)
       full: our process 20.0 GiB (video memory 12.2 GiB of it), the title's touched physical
       pages 6.9 GiB, everything else on the PC ~15-17 GiB; three large lifted compute pipelines
       the library did not have were compiled in the run then (4-6 s each, an 18.6 s frame) and
       one was refused (0x8007000e) just before. Test run slot-views had 1.1 GiB of commit left at
       frame 3000 and was ended by hand. The frame's memory line now says Windows' commit free.
     - *Time:* the moves made "lazy copies: views found" 3.7 -> 10-13 ms a call. Walking every
       view was not the cause: with each slot's own views (slot_views_) the call still took
       11.9 ms (run slot-views, frames 2400-3000, 2236 calls) against 13.3 ms (run one-home): the
       moves hold title memory's lock exclusively over their unmaps and maps, and the call waits
       for it. Next: the move's view changes out of the exclusive lock, or fewer views per page.
     - *Lookups with no page-table entry:* the physical reservations' bitmap answers 315,102 of
       2,018,552 (16%) without VirtualQuery; the rest are outside them (22.99 s for 2.0M against
       24.56 s for 2.35M: 11.4 against 10.5 us each, no gain per lookup).
   - **Measured (2026-12-15: runs move-trylock-sites, rt-slots-heaps).**
     - *The slot index under its own lock* (title_memory.cpp `slot_views_lock_`, taken by
       ensure_pool, map_view, unmap and views_of_pages, never with the exclusive lock waited
       for): "views found" 11.9 ms -> about 25 us a call. Frames 2400-3000: 4.73 -> 8.46 fps,
       the upkeep 16.0 -> 6.0 ms. ExecuteIndirect is now the largest CPU cost.
     - *The GPU side tried, not waited for* (gpu_memory.cpp `card_home_move` takes the GPU
       memory's lock with try_lock; a busy page is retried up to 4 times after `wait`, with no
       lock held). What a move holds the lock for (17,264 moves, 13.5 s): views mapped again
       9.2 s (530 us a move), RAM given back 3.2 s, the GPU side 1.1 s, the partner search 1 ms.
       The views are the cost; next idea, not built: a page-protection fault in place of the
       remap (the write watch and the census use protection too: a design first).
     - *Storage reads on every CPU thread* (dstorage.cpp: hardware_concurrency workers, 8 here,
       not 2): reads wait 30-2,200 ms in bursts while moves hold the lock and run 10-19 ms then.
     - *The crashes at frame ~8100-9000 were not memory* (runs play-one-home, move-trylock-sites:
       bad_alloc in ray_tracing.cpp's remake_views): each slot showing a structure was added to
       that structure's list again at every new view and never left the list of the structure it
       showed before, so "made again" reached 113-144 million slots. Now each slot is in one
       list (`slot_shows`) and slots found showing nothing are let go (`rt_slots_not_shown`):
       run rt-slots-heaps at frame 2400 made 354k again (7.5M before), 11,239 slots showing;
       it passed frame 9000 and ran to ~10,900 (closed by the user), commit 17.1 GiB, 1.9 GiB
       of Windows' commit free.
     - *The unnamed RAM* (memory_owners.cpp now sums every Windows heap): the process heap holds
       1.5 GiB in blocks with 173 MiB free in them: ours (~594 MiB), the APU's (254 MiB) and
       ~650 MiB of other modules' (the driver's). Not fragmentation. vodka's command-allocator
       growth (allocators kept, never reset) is not ours: our unnamed video memory stays near
       0.9 GiB and idle allocators are let go (host_allocators.h).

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

## Lazy tiles given back, the pool's pinned chunks (runs 290-291, 2026-12-14)

- **Lazy-pool tile heaps given back** (gpu_memory.cpp `update_tiles`). Tiles were taken as views
  asked and freed as the title unmapped pages, but no heap went back: run 290 held 1.8 GiB of tile
  heaps for 1.2 GiB of tiles in use. Now, when the free tiles hold a heap's worth besides the
  emptiest heap's tiles in use, those pages move to free tiles of other heaps, are copied there
  again from the CPU's side in the same flush, and the heap goes once the host queue has passed
  it (one a flush; a heap with a page the GPU wrote since its upload stays). Run 291: 21 heaps
  given back (11,439 pages moved, none passed over), 1.2 GiB of heaps for 1.2 GiB in use.
- **What pins the texture pool's chunks** (the census, run 291): every texture in use that
  cannot move is a placed one, 16,667 of them, 1.5 GiB; no arrays or 3D. The free tiles inside
  chunks they pin cannot go back while they stay placed. Next: what makes them placed (a texture
  smaller than a tile, or a layout reserved textures do not take) and whether they can be
  reserved ones (CopyTileMappings moves those) or packed into chunks of their own.

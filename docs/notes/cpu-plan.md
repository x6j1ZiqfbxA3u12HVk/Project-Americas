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

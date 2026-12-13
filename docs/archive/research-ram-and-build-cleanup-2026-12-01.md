# RAM and build cleanup: research report

*2026-12-01. Read-only research: no code changed, nothing built or run, nothing deleted.*
Sources: `src/runtime/memory/*`, `src/runtime/d3d12x/gpu_memory.cpp`, `bindings.cpp`, `list.cpp`,
`rt_main.cpp`; the run logs `logs\run-1130-*.txt` (91 logs, scanned in parallel) and the newest run
`logs\run-1201-0429-vram-live.txt`; the SDK docs' memory pages; the reference's title-memory and
GPU-memory code; `tools\runs\*.cmd` (the switches of every run since `run-game.ps1` exists); git
history; the release build tree's `.ninja_log`.

"Measured" means read from a log or the build tree. "Derived" means computed from measured
figures. Everything else is marked as a guess.

---

## Part 1: how RAM is stored

### 1.1 What the code does

**Title memory** (`title_memory.cpp`):

* **Plain allocations** (`XMemVirtualAlloc` and the console's `VirtualAlloc` with a commit) go
  straight to `VirtualAlloc2`. They are committed when the game asks, as on the console. They cost
  RAM only once a page is touched: Windows supplies zero pages on demand.
* **Physical-page reservations** (64 KiB pages, no commit) are host placeholders. The game maps
  pool pages into them with `XMemMapPhysicalPages`, and each run of consecutive pages becomes a
  view (`MapViewOfFile3`).
* **The physical page pool** has two sections (`ensure_pool`, title_memory.cpp:308):
  * **The lazy pool** is the console's whole title memory, 7.6 GiB (`kSeriesS`, 7,776 MiB). It is
    a page-file section made with `SEC_RESERVE`. A page is committed on its first touch: the
    vectored handler `on_access_violation` calls `commit_on_fault`, and kernel writes go through
    `commit_range` and `write_pages`.
  * **The committed pool** is a `SEC_COMMIT` section of a fixed 1 GiB (`MemoryOptions::gpu_pool_bytes`,
    title_memory.h:36), committed up front.
  * Pages without flag 0x100 come from the committed pool while it has room; everything else comes
    from the lazy pool.
* **Freeing pages** (`free_pages`, :463) clears the bitmap bit only. A page keeps its commit and its
  contents for good, and a later allocation reuses it.
* **The commit cap** (`commit_allowed`, :484, and `write_pages`, :724) is checked against
  `PrivateUsage + committed pool pages × 64 KiB`.
* **Write watches** (`write_watch.cpp`): a watched range of private memory is made read-only. The
  first write faults, the range becomes writable again and is reported as written. The texture
  copies use this. Views of physical pages are never watched.

**The GPU's view of title memory** (`gpu_memory.cpp`):

| Kind | How the GPU sees it | Host memory it costs |
|---|---|---|
| Plain title allocation that a shader addresses | a window: `OpenExistingHeapFromAddress` over the whole allocation (`open`, :415) | **every page of the allocation is locked in RAM** (shared GPU memory), touched or not |
| Committed pool | one window over a mirror view of the section (`open_pool`, :485) | the whole 1 GiB, locked in RAM from the first frame |
| Lazy pool page that the GPU maps (queue slot 31, `map_gpu_pages`) | a 64 MiB chunk copy (`lazy_window`, :170), in video memory or, when that is full, in system memory (`CUSTOM`, L0) | a VRAM copy (or a locked system-memory copy), plus an upload heap of up to 96 MiB per flush (`record_lazy_copies`, :926); the first upload of a chunk sends all 64 MiB |
| Page table | 16 Mi × 4-byte entries in VRAM (64 MiB), plus a CPU-side chunk map | 64 MiB of VRAM, plus one upload heap per flush (`flush`, :549) |

Copies of title data made by the bindings (`bindings.cpp`):

* **Host textures**: one committed resource each, refilled from title memory through upload
  buffers.
* **Host render targets** (`host_resources.cpp`) and **target copies**.
* **Bindings buffers**: a new committed resource each time.

### 1.2 Where the commit and the RAM go (measured)

**Video memory counts toward the process's commit.** In run 1130-2339, between frames 199 and 200:

* `process commit` rose 7.9 → 11.0 GiB (+3.1).
* `GPU local` rose 2.1 → 5.0 GiB (+2.9), and targets went from 1.3 to 4.1 GiB (+2.8).
* The working set rose by only 0.2 GiB.

So `PrivateUsage` (the job limit, and the first half of our cap) includes video memory
allocations. The lazy section's commit is **not** in `PrivateUsage`: our cap adds it separately.

**Opening a window locks the whole allocation in RAM.** Run 1130-2339:

| Event | Working set | Shared GPU memory |
|---|---|---|
| frame 200, before | 3.9 GiB | 1.3 GiB |
| window 9 opened over `0xd80200000` (1.1 GiB) → frame 237 | 4.7 GiB (+0.8) | 2.4 GiB (+1.1) |
| window 12 opened over `0xdc9600000` (2.1 GiB) → frame 600 | 6.8 GiB (+2.1) | 4.5 GiB (+2.1) |

Shared memory grew by exactly the allocation sizes, while `process commit` stayed at 11.0–11.3 GiB:
those pages were already committed. Every run that reached the world since 11-30 00:18 opened
both windows (all 91 logs).

**The newest run** (1201-0429, frame 2196): process commit 24.1 GiB, working set 7.1 GiB. Title
physical pages: 7.0 GiB in use, 7.1 GiB touched (the whole 6.1 GiB allocation plus the 1 GiB
committed pool). GPU local 14.3 of 14.6 GiB, shared 6.2 of 7.3 GiB. There are **98 lazy-pool chunk
copies (6.1 GiB): 92 in video memory (≈5.75 GiB) and 6 in system memory (384 MiB)**.

**Video memory** (local, 14.3 GiB), measured unless marked:

| Holder | Size |
|---|---|
| lazy-pool chunk copies | ≈5.75 GiB |
| host targets (alive) | 4.0 GiB |
| host textures (alive) | 1.9 GiB |
| bindings buffers (alive) | 0.55 GiB |
| target copies | 0.22 GiB |
| page table | 64 MiB |
| rest (derived): `device.cpp` and `list.cpp` resources, the driver | ≈1.8 GiB |

So most of HANDOFF's "~8 GiB of uncounted video memory" is the lazy-pool copies: the whole 6.1 GiB
streaming allocation is mirrored.

**RAM that cannot be paged** (shared, 6.2 GiB):

| Holder | Size |
|---|---|
| committed pool window | 1.0 GiB |
| window 9 | 1.1 GiB |
| window 12 | 2.1 GiB |
| system-memory lazy copies | 0.4 GiB |
| rest (derived): upload heaps in flight (385 MiB of texture uploads, lazy uploads up to 96 MiB per flush) and evicted resources | ≈1.6 GiB |

**RAM that can be paged:**

* The lazy section's touched pages: 6.1 GiB.
* The rest of the title's private memory, plus our own heaps. Derived: about 4.6 GiB from
  `24.1 − 14.3 (local) − 2.0 (shared that is not a title window or pool) − 3.2 (windows)`. This
  part is not measured directly: a line splitting our heap from the title's would settle it.

Together that is about 17 GiB against 15.9 GiB of RAM (with Windows' own share on top), which
matches the heavy paging.

**The cap is nearly reached.** 24.1 GiB private + 7.1 GiB pool = 31.2 GiB of the 32 GiB run cap
at frame 2196. The next longer world run will hit **our** limit before the PC's (64 GiB):

* Title commits will get `ERROR_COMMITMENT_LIMIT` from `commit_allowed`.
* D3D12 allocations will likely fail too: the job's `ProcessMemoryLimit` (`rt_main.cpp:65`)
  counts `PrivateUsage`, which includes VRAM (a guess from the evidence above, not yet seen in a
  log).

### 1.3 What is duplicated, never touched, and what could be freed or shared

**Duplicated (the same bytes held more than once):**

* **Lazy-pool page that the GPU maps.**
  * Copy 1: the section page (RAM, or the page file).
  * Copy 2: the chunk copy in VRAM, or a locked system-memory copy (then the bytes sit in RAM
    twice).
  * Copy 3 while it syncs: an upload heap.
  * For **textures** in that page: also a host texture, and its upload buffer while it fills.
  * For **render targets** in that page: also a host target, which the GPU writes. The chunk
    copy's bytes for that target are then never right, and nothing should need them.
* **Texture in a private GPU-visible allocation (windows 9 and 12).** The locked title page plus
  the host texture.
* **Page table.** The CPU map (`known`), the VRAM table, and one upload heap per flush.

**Committed but never touched:**

* **Private title allocations.** Committed at allocation (as on the console), which costs commit
  but no RAM. The exception is a window over them: the lock makes every page resident, so 3.2 GiB
  of mostly untouched pages (a guess: the working-set jump equals the allocation size) take RAM.
* **The committed pool.** 1 GiB is locked, and the game's 0x280 requests take 895 MiB (710 + 185).
  About 130 MiB is locked and never handed out.
* **Lazy chunks.** A chunk is 64 MiB even if the GPU maps one page, and its first upload sends
  every page (zeros for pages the title never touched). In run 0429 the whole pool was touched, so
  this costs only VRAM there.

**Freed or shared:** nothing is ever decommitted. Freed physical pages keep their RAM and commit;
the game freed none in run 0429, but streaming may.

### 1.4 Proposed changes, ranked by memory saved

| # | Change | Files / functions | Gain | Risk |
|---|---|---|---|---|
| 1 | **Stop locking whole private allocations for the GPU.** Give private allocations the lazy-pool treatment: chunk copies in VRAM made on first GPU use, kept current by the existing write watch (private memory is watchable) and by the kernel-write paths. *Interim alternative:* open only the sub-range the GPU addresses with `ID3D12Device13::OpenExistingHeapFromAddress1`, if this PC's D3D12 runtime has it (check first). | `gpu_memory.cpp` `GpuMemory::open`, `host_gpu_address`; reuse `LazyChunk`, `take_lazy`, `record_lazy_copies` keyed by address; `write_watch.cpp` consumers | **up to 3.2 GiB of locked RAM** and 3.2 GiB of the 7.3 GiB shared budget (measured: the size of windows 9 and 12). Costs up to 3.2 GiB of VRAM for the chunks the GPU uses (less once #5 lands) | **High** for the full version: CPU writes between submissions must reach the copy, a watched hot page faults on every first write after an upload, and GPU writes stay in the copy (the same open write-back question as the lazy copies). **Medium** for the interim version |
| 2 | **No system-memory copies of lazy chunks.** When VRAM has no room, open the chunk's own pages for the GPU in place: commit any untouched pages of the chunk (`commit_range`), then `OpenExistingHeapFromAddress` on its mirror view, as `open_pool` already does for the committed pool. Same lock, no second copy, no uploads, and never stale. | `gpu_memory.cpp` `lazy_window` (the `in_system` branch), `lazy_system_room` | **384 MiB of RAM** in run 0429 (6 chunks), plus their upload traffic; more when VRAM is tighter | **Medium**: the chunk's pages stay locked; that `OpenExistingHeapFromAddress` accepts a view of a `SEC_RESERVE` section once it is committed is not verified (the committed pool's mirror view of a `SEC_COMMIT` section works) |
| 3 | **Size the committed pool to what the game asks for, not a fixed 1 GiB** (the 1 GiB default is an invented figure: HANDOFF rule 4). For example, one `SEC_COMMIT` section per `XMemAllocatePhysicalPages` call of the 0x280 class, each with its own window. | `title_memory.h:36` (`gpu_pool_bytes`), `ensure_pool`, `allocate_pages`, `pool_page_code`; `gpu_memory.cpp` `open_pool`, `on_view` | **≈130 MiB of locked RAM** now; no fixed figure afterwards | **Low–medium**: page codes and the page table assume one committed pool |
| 4 | **Persistent upload rings instead of a new committed upload resource per flush or per texture batch.** Size them from DXGI's non-local budget minus its usage, with a small reserve. | `gpu_memory.cpp` `flush`, `record_lazy_copies`; `bindings.cpp` `buffer()` (:586) and the texture uploads | **Commit churn**: run 0429 made 30,213 bindings buffers, 30.1 GiB in all; each "commit grew" line lists 8+ fresh 64–128 MiB write-combined allocations. Steady RAM stays about the in-flight peak (~0.4 GiB), but kernel allocation time and fragmentation go | **Low–medium** |
| 5 | **Mirror only lazy pages that the GPU reads as raw memory.** Do not copy pages a host target covers (the GPU writes the host target, never the chunk), and copy pages on demand at page granularity (a per-frame fault list read back, like the bindings' misses). **Measure first:** count, per chunk, the bytes covered by alive host targets and textures (cheap: both are in `bindings.cpp`). | `gpu_memory.cpp` `lazy_window`, `pool_entry`, `take_lazy`; the translator's null-view path for unmapped pages | **VRAM**: of the ≈5.75 GiB of chunk copies, the part under targets (≤4.0 GiB) and textures. Room for the ~19,000 textures not made in run 0429, the lead for the black screen. Also frees the same amount of commit | **High**: a compute program that reads target memory raw would read zeros |
| 6 | **Release freed physical pages.** When `free_pages` frees a page that no view shows, `MEM_RESET` it through a view: its RAM goes without a page-file write. | `title_memory.cpp` `free_pages` | **≈0 today** (run 0429 freed nothing); matters if the game frees streamed pages | **Low** (contents are undefined after a free, as on the console) |
| 7 | **Back the lazy pool with a sparse temporary file on the NVMe** instead of the page file. Its commit charge goes; RAM stays the same. | `ensure_pool` (`CreateFileMappingW`) | **Up to 6.1 GiB of commit, no RAM.** It only matters for our own cap (#8) | **Medium**: page-out goes to that file; it needs disk space |

**Not a saving, but blocking soon (#8): the run cap.** `-MemoryMiB 32768` in `run-game.ps1`, the
job limit, and `commit_allowed` all count VRAM (see 1.2), and the cap adds the pool section on top.
Per rule 4:

* Size the cap from the PC's commit limit (64 GiB) less a small reserve, or drop the job limit and
  let Windows' own limit apply.
* Make `commit_allowed` count only the title's pool commit against what the system reports.

Files: `scripts/run-game.ps1`, `rt_main.cpp` (`limit_memory`, :179), `title_memory.cpp`
(`commit_allowed`, `write_pages`).

**Also an invented cap (rule 4):** the texture budget is `local.Budget / 4`, with "95 % used →
drop a tenth" (`bindings.cpp` ~1908–1950). The block just above it already does the right thing
(budget minus usage). The fixed per-flush and per-submission sizes are bounds on time per
submission, not on memory, but they are fixed figures too and worth a look:

* `kLazyUploadBytes` (96 MiB)
* `kUploadBudget` (512 MiB)
* `kUploadPerSubmission` (64 MiB) and `kGpuUploadPerSubmission` (256 MiB)

### 1.5 What the SDK docs and the reference say, and whether we match

**The SDK docs (memory pages; the physical-page allocate and map pages; GPU page pools; graphics
memory overview):**

* **Partition size.** The console's title partition has no page file and holds only RAM. Series S:
  7,998 MiB (standard) or 8,572 MiB (advanced). Series X: 10,208 or 13,312 MiB.
  *We:* Series S 7,776 MiB, Series X 13.5 GiB. **Small mismatch**: harmless (the game's largest
  request, 6.1 GiB, fits), but the figures should follow the docs.
* **When pages are backed.** `XMemVirtualAlloc` 64 KiB and 2 MiB allocations get their pages at
  allocation time, uninitialized; plain `VirtualAlloc` is zero-filled on first touch.
  *We:* commit on allocation, back on first touch, with zeros. **Deliberately lazier**: correct
  for a game that reads only what it wrote, and it saves RAM.
* **Allocating physical pages.** `XMemAllocatePhysicalPages` returns 64 KiB page numbers and may
  return *fewer* pages than asked (the count is in/out). Flags 0x280 and 0x380 are bandwidth
  classes (GPU-optimal required / preferred), ignored outside Series X advanced mode;
  `XMEM_2MB_CLUSTERS` gives 2 MiB-aligned runs.
  *We:* all-or-none (allowed: success with the full count). We use bit 0x100 (preferred vs
  required) to route pages to the lazy or the committed pool. **That is our own heuristic**: it
  happens to split the game's small 0x280 batches from its 6.1 GiB 0x380 heap, and the docs give
  the bit no such meaning. 2 MiB clusters are not handled (the game never asked).
* **Mapping physical pages.** `XMemMapPhysicalPages` may map a page at several addresses, and a
  null page array unmaps. *We:* views of one section. **Match.**
* **GPU page pools.** A page pool must be registered (locked) before GPU page-mapping calls use
  it; GPU mappings are separate from the CPU's. *We:* the page table and `map_gpu_pages`. **Match**
  in intent.
* **Memory types.** Graphics memory is CPU write-combined ("garlic") or cached-coherent ("onion"),
  marked by the `PAGE_GRAPHICS_*` bits. *We:* drop the CPU caching bits (`console_flags.cpp`) and
  keep the GPU-access bits in `Region::gpu_access`, **unused by the GPU side**. Read-only versus
  read-write GPU access could decide which pages need a write-back, and which never need a copy at
  all (no GPU access).

**The reference (its console-memory module, and its GPU module's in-place, shadow and pool
files):**

* **Sections.** One page-file section per `XMemAllocatePhysicalPages` call, `SEC_RESERVE`,
  committed when pages are mapped or written. It keeps one persistent writable view per section
  for writes; mapping a view per write cost it time under the address-space lock.
  *We:* one big section, committed on first touch (lazier), and a temporary view per
  `write_pages` run: **a speed item for us**, not memory.
* **Freed pages.** Freed pages that no view shows are `MEM_RESET`. *We:* nothing (proposal #6).
* **Optional file backing.** On machines with ≤20 GiB of RAM and an NVMe drive, sections can be
  backed by a sparse delete-on-close file, to take their commit off the page file.
  *We:* page file only (proposal #7).
* **What it measured about D3D12 heaps over existing memory:**
  * Opening by address takes only a whole allocation, needs every page committed, and locks
    every page (our run data shows the same).
  * The newer sub-range form takes any committed part, including a committed view of a section.
  * Opening from a file mapping needs `SEC_COMMIT` and locks nothing.
  * In-place opening is **off** by default there.
* **Default GPU model.** Persistent host copies per title buffer, sized to the buffer, brought up
  to date per submission for the ranges draws read (write watch, or read-only guards on views).
  Raw accesses outside buffers go to per-64 KiB-page arenas, filled after a fault list is read
  back once a frame. Texture memory comes from big blocks instead of one allocation per texture
  (each allocation costs about 0.3 ms). Idle staging is trimmed under RAM or commit pressure.
* *We:* whole allocations locked (#1); whole 64 MiB chunks copied (#5); one committed resource per
  texture and per upload (#4); no trimming. **We differ on all four. Its per-buffer and per-page
  granularity is the main idea worth taking, in our own code.**

---

## Part 2: what can be removed so the build is better

### 2.1 Build time, binary size, compile flags (measured from the release tree)

* **Full build:** 439 outputs; 657 s of summed step time on 8 threads.
* **Compiles:** ≤7.5 s per file.
* **The three LTCG links dominate:**

  | Link | Time |
  |---|---|
  | `am_tests.exe` | 58.5 s |
  | `am-shaders.exe` | 38.3 s |
  | `americas_rt.dll` | 30.4 s |

* **Relinks per edit.** An edit in `src/runtime` relinks `americas_rt` and `am_tests` (~89 s of
  link); an edit in `src/shader` relinks all three (~127 s).
* **Sizes.** Binaries are small (`americas_rt.dll` 2.1 MB, `am-shaders.exe` 2.0 MB). The build
  tree is 811 MB, mostly objects with embedded debug info (`/Z7`); `am_runtime.lib` alone is 262 MB.
* **Flags now:**
  * Release is `/O2` (CMake's default) with `/GL` + `/LTCG` (`CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE`).
  * Linker: `/OPT:REF /OPT:ICF`.
  * No `/arch`, so SSE2 only; no `/Gw`; no PGO.
  * No SIMD intrinsics anywhere but CPU detection (`host/cpu.cpp`).

Ranked by benefit:

| # | Change | Benefit | Risk |
|---|---|---|---|
| B1 | **`/LTCG:INCREMENTAL`** for Release links (add to `am_options`' link options) | Relinks after small edits reuse the code generated for unchanged functions: most of the 30–58 s per link (measure after) | **Low**: same optimizer; adds `.iobj`/`.ipdb` files in the build tree |
| B2 | **`/arch:AVX2`** (this PC: i7-7700K, AVX2/FMA/BMI2; user rule 2026-12-01: this PC first) | Wider automatic vectorization of copies, detiling (`layout.cpp`), checksums and bitmap scans. Gain unmeasured (a guess: a few % on the CPU-bound upkeep) | **Low**: binaries need AVX2 (accepted by the user's rule); note it in HANDOFF §4 as a requirement |
| B3 | **`/Gw`** (with the existing `/OPT:REF`) | Drops unused global data; slightly smaller and faster links | **Very low** |
| B4 | **PGO** (`/GENPROFILE` → a world run → `/USEPROFILE`) | Typically 5–15 % on branchy CPU code (list recording, translator, bindings) | **Medium**: needs a game run to train (a heavy job), and the profile goes stale as code changes; worth it once the hot code settles. Not now |
| B5 | A game-only build target list (`--target americas_rt americas`) for runs between commits, as a script in `scripts\` listed in HANDOFF §2 | Skips the 58 s `am_tests` and 38 s `am-shaders` links when only a game run follows. Tests still run before every commit | **Low**, but it is a new procedure: the user or main session decides |
| — | `/Ox` instead of `/O2` | None: `/O2` already includes it (plus `/GF /Gy`) | — |

### 2.2 Diagnostic switches nobody uses any more

* There are 58 `AMERICAS_*` names in `src`.
* Since `run-game.ps1` started recording each run's switches (`tools\runs\*.cmd`, 37 runs from
  11-30 22:26), only 12 were set. HANDOFF §2 lists 18 as live.
* The rest were each added in a single commit, mostly 11-25 to 11-27, for a problem since solved.

**Removing a switch here changes no default behaviour:** each one either forces an old path or
adds logging. Note that the "as before" paths (CPU uploads, CPU copies) are still used as
fallbacks; only the *forcing switch* goes. Git keeps everything.

Safe to remove, with the evidence:

| Switch | What it is | Evidence it is unused |
|---|---|---|
| `AMERICAS_CHECK_PAGE_RELEASE`, `AMERICAS_CLAMP_PAGE_RELEASE` | patches of the game's page allocator at fixed RVAs, for the 11-26 loading stall (solved) | added in ff05f92 (11-26) only; no run since; ~200 lines in `process.cpp` (154–265, 340–436) |
| `AMERICAS_WATCH_TEXTURES` | hooks a texture init at a fixed RVA | ea27715 (11-26) only; tied to this build's addresses |
| `AMERICAS_TRACE_MALLOC` | whole file `hle/malloc_trace.cpp` (149 lines) | c44c25e (11-26) only; the commit hunt it served is over |
| `AMERICAS_WATCH_COMMITS` | patches the imports of `VirtualAlloc`/`RtlAllocateHeap` to catch 16 MiB commits | d009d26 (11-27) only; `list.cpp` 3832–3897 (~65 lines). Keep `log_commit_growth`: it runs without a switch and names commit growth (used above) |
| `AMERICAS_DEBUG_PS`, `_VS`, `_VS_ID`, `_NOCLEAR` | solid-colour shaders for the first draws (11-25) | 8b46fa1 only; `pipeline.cpp` 1480–1500, `list.cpp` ~2590–2600 |
| `AMERICAS_EAGER_COMPUTE`, `AMERICAS_NO_CONSOLE_DEPTH`, `AMERICAS_NO_XG_TILING`, `AMERICAS_NO_GPU_POOL_WINDOW`, `AMERICAS_NO_WRITE_WATCH` | "as before" fallbacks to behaviour long replaced | each from a single commit of 11-25 to 11-29; no run |
| `AMERICAS_CPU_UPLOADS`, `AMERICAS_CPU_COPIES` | force the CPU paths (which stay as fallbacks) | single commits (11-29, 11-30); no run |
| `AMERICAS_PROBE_R32`, `AMERICAS_SKIP_TEXTURE`, `AMERICAS_SKIP_PAGE_WRITES`, `AMERICAS_WATCH_ADDR` | one-off probes | single commits; no run |
| `AMERICAS_TRACE_MAPS`, `AMERICAS_TRACE_LIBRARY` | log every map / library call | single commits; no run; a `GetEnvironmentVariableA` per `map_pages` call (title_memory.cpp:652) on the title's hot path |
| `AMERICAS_NO_COMPUTE` | skips all dispatches | no run; `AMERICAS_SKIP_PROGRAMS` covers the need |

**Keep:**

* Live in HANDOFF: `GPU_TIMING`, `SAMPLE`, `INDIRECT_TRACE`, `WATCH_PROGRAM`, `SLOT_CHECK`,
  `BVH_BUILDER`, `LIST_WAIT_MS`, `WAIT_FORCE`, `OUTPUT_SIZE`, `LAZY_COPY_MB`.
* Configuration: `ROOT`, `DXC_DIR`, `SCRIPT`, `BCPACK_TABLES`, `PREBUILD_JOBS`/`_ONLY` (used by
  `prebuild.ps1`), `TITLE_WATCHDOG_S` (the patch is functional; only its default length is set
  here), `PRESS`.
* Split mode's `SPLIT_ROUNDS` and `SPLIT_SCRATCH_MB`: split mode is live, with 33 split dispatches
  in run 0429.
* General tools: `HW_WATCH` (data breakpoints) and `CAPTURE`.

**Turn into "budget minus usage" rather than keep as switches:** `TEXTURE_BUDGET_MB` and
`UPLOAD_BUDGET_MB` (see 1.4).

**Benefit:** roughly 600–700 lines out of `process.cpp`, `list.cpp`, `pipeline.cpp` and
`bindings.cpp`, one source file fewer, and a switch table that matches the code. Build-time gain:
small, since compile times are short.

### 2.3 Dead code, duplicates, unused files

* **`Module::heap_raw_buffer`** (`shader/dxil/dxil.cpp:520`, declared in `dxil.h:220`) has no
  caller in `src` or `tests`. Safe to remove.
* `/W4 /WX` already rejects unused functions with internal linkage, so other dead code would have
  external linkage. A word-count scan over `src` and `tests` found no other uncalled declared
  function; the remaining hits are HLSL helpers inside strings and hook functions registered by
  table.
* Every `.cpp` is in a `CMakeLists.txt`, and every header is included.
* **Duplicate paths:** texture uploads (CPU vs GPU) and buffer copies (title memory vs GPU) each
  have two implementations. Both are needed (the CPU path is the fallback when the GPU does not
  see the memory), so they are not dead. The cap check is written twice (`commit_allowed` and
  `write_pages`), and `write_pages` could call `commit_allowed`.
* **Memory line:** the "made in all" totals are now redundant next to the live "alive" counts.
  Keep one.
* **Scripts.** `scripts/wip-pipeline-stats.py` is a one-off patch script that has already been
  applied (`AMERICAS_PIPELINE_STATS` is in the code): safe to remove. `vtable_calls.py`,
  `global_vtable_calls.py` and `import_calls.py` are early analyses, referenced only from the
  archive: probably safe; the main session decides.
* **Outside the repository** (no build effect, just clutter):
  * `C:\Project Americas\tools\retired` (30 superseded `.cmd`/`.ps1` files, 95 KB) and
    `tools\step3` (old benchmark one-offs) are safe to delete.
  * `tools\downloads` holds only empty folders.
  * `tools\runs` grows by one `.cmd` per run.
  * `logs` is 2.2 GB in 415 files.
  * No large unused files are tracked in git: the largest are `rdna2_tables.inl` (291 KB,
    generated, used) and the archive HANDOFF.

### 2.4 Order of work suggested

1. Memory #8 (the cap) before the next long world run; it will otherwise end that run.
2. Memory #2 and #3 (small, contained, about 0.5 GiB of locked RAM).
3. Measure #5's split (chunk bytes under targets and textures), then do #5 or #1, whichever frees
   more for the black-screen work.
4. Build B1 + B3 together, then B2. Then the switch removals of 2.2 in one batch, after the
   current device-loss work settles: some of these files are being edited by the main session.

# Handoff: Project Americas

Project Americas runs the Xbox Series build of Grand Theft Auto VI natively on Windows: the game's
x86-64 code runs in our process; we supply the console libraries (HLE), a D3D12.X layer on the
host's D3D12, and a shader translator (console RDNA 2 programs to HLSL, compiled to DXIL). Design:
[PLAN.md](PLAN.md). Everything before 2026-11-30 22:30 is in
[archive/HANDOFF-2026-11-24-to-11-30.md](archive/HANDOFF-2026-11-24-to-11-30.md): look things up
there with grep when needed, never append to it, never read it whole.

This file has five parts, kept in this order and short (under ~350 lines):
1. **Ground rules**: for every agent, every session. They override habits.
2. **Standard procedures**: the one way to build, test, run, prebuild, and diagnose.
3. **Map**: where things are in our code and in the references.
4. **State and next steps**: replaced (not appended to) at the end of every session.
5. **Lessons**: short, durable facts that cost time to learn.

---

## 1. Ground rules

**Working together.** Several agents work on this in turn. Consistency matters more than any one
agent's preference.

1. **Read this file first, all of it** (it is short). Then the memory notes. Do not start by
   re-deriving the state from logs or the archive.
2. **One way to do each task: section 2.** Do not invent another way to build, run the game, start
   the shader service or prebuild. If a new procedure is needed, add it as a script in `scripts\`
   (versioned), list it in section 2, and use only that from then on. No new one-off `.cmd` files
   in `C:\Project Americas\tools` (the old ones are in `tools\retired`).
3. **Check the console SDK docs and the reference before guessing.** **Whenever a cause is not
   clear after one look, a fix did not work, or before any change to how the console's GPU,
   memory, queues, shaders or an API is modelled: first read the SDK docs' page on that feature
   (`tools\gdkx-docs`, `grep -rli "<feature>"`; e.g. mesh shaders are in
   `features\graphics\newfeatures\ms\`), then how the furthest reference does it** (`ref\`,
   git-ignored; section 3 says where). The SDK says what the console does; the reference shows
   one working way to do it on PC; neither is always right, so judge both. Write in the notes
   what each says and whether we match. A smart method: implement it ourselves, our own code.
   Never copy code or text, never run either's executables, never name the references or the
   SDK in anything we produce (code, comments, commits, this file): say "the reference", "the
   SDK docs".
4. **Use the hardware fully; no invented caps.** Do not add fixed fractions or limits on memory,
   video memory, threads or time (like "40 % of the card") on your own. Size by what the system
   reports (DXGI's budget minus what is in use, the PC's commit limit, the core count) with only a
   small reserve, and make any limit a setting. Ask the user before adding a limit they would feel.
5. **Fix, do not hide.** Between runs, root-cause and fix what the last run skipped or failed
   (pipelines not made, draws/dispatches/copies skipped, storage failures). A guard that keeps a
   run alive is not a fix; diagnostic switches stay off by default.
6. **Short, targeted game runs.** One question per run. Stop it as soon as it has answered (the log
   is kept automatically). One game at a time. Never leave a game running at the end of a session.
   Heavy jobs (long runs, prebuilds, bulk shader compiles) only when the user is away or agrees.
   The shader service stays off during measured runs (a run starts it in demand mode itself).
7. **Do not break the shader cache.** `C:\Project Americas\cache\shaders\dxil\rt6` holds ~20,000
   compiled programs (days of compiling). Never move or delete it wholesale, never bump
   `kTranslatorVersion` without the user's OK (that recompiles everything), and batch translator
   changes into one recompile after checking them against the reference. A diagnostic variant of a
   program installed in the cache is listed in section 4 until it is restored.
8. **Commits:** finished, tested work goes straight to `main`, one commit per batch, without
   asking; never push. Run the tests (section 2) before every commit. Messages say what changed and
   why, end with the Co-Authored-By line. Never commit anything from the game or derived from it
   (`scripts/check_assets.py`, the pre-commit hook, refuses it).
9. **The game folder is read-only:** `C:\GTA6.Xbox.v1.0.2.1` (and the original on `E:`). Generated
   files go under `C:\Project Americas`. Network stays off in game runs.
10. **Talking to the user:** no message per log line while a run goes; a short summary at
    milestones. Say plainly what is proven and what is a guess.
11. **End of a session (or when usage runs low): stop runs and services you started, restore
    installed diagnostic variants (or list them in section 4), replace section 4 with the state
    and the next steps, commit.** This file stays under ~350 lines: delete what is no longer true
    rather than adding "later" notes.

## 2. Standard procedures

All commands from the repository root, `C:\Users\Admin\Documents\GitHub\Project Americas`. Each
tool call is a fresh shell: enter the developer shell in the same command.

| Task | Command |
|---|---|
| Build | `. .\scripts\env.ps1; cmake --build --preset release` (PowerShell; first time: `cmake --preset release`) |
| Tests | `cmd /c "C:\Project Americas\build\release\bin\am_tests.exe 2>nul"` (all must pass; `am_tests.exe <name fragment>` runs some). `ctest --preset release` also runs the fixture loader |
| Game run | `powershell -NoProfile -File scripts\run-game.ps1 -Name <what it tests> [-Minutes 15] [-MemoryMiB 32768] [-Set AMERICAS_X=1,AMERICAS_Y=2] [-Menus]` |
| Stop a run | `Stop-Process -Name americas` (its log is kept anyway) |
| Shader service | `powershell -NoProfile -File scripts\shader-service.ps1` (start) / `-Stop` / `-Status` |
| Prebuild | `powershell -NoProfile -File scripts\prebuild.ps1 -What wanted` (compute, then graphics) or `-What graphics` |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` |
| One program's HLSL/DXIL | `C:\Project Americas\build\release\bin\am-shaders.exe translate <48-digit marker> --raw <dir>` |
| Disassemble a program | `am-shaders.exe disasm <marker or container prefix> --raw <dir>` |

**Game runs** (`scripts\run-game.ps1`): a console window of its own (the user watches it), the
menu script to the world (`scripts-run\to-world.txt`), DRED on, a 32 GiB commit cap (the PC's
commit limit is 64 GiB: 16 GB RAM and a 48 GB page file), the switches you pass. When it ends, the
log is kept as `logs\run-<MMdd-HHmm>-<name>.txt`; `logs\run.log` is the current run's. Captures:
`logs\script-N.bmp` (3840x2160; shrink before looking). `logs\hang.txt` holds every thread's stack
when the timeout ends a run. A frozen game whose log stops: `scripts\stacks.py` (no debugger
needed). Timeline of the menus: the world's first frames come ~5 min after the start.

**Diagnostic switches** (environment variables, all off by default; pass with `-Set`):

| Switch | What it gives |
|---|---|
| `AMERICAS_D3D12_DEBUG=1` | the D3D12 debug layer; `d3d12 debug (error` lines name invalid calls |
| `AMERICAS_D3D12_GBV=<markers>` | GPU-based validation for those programs (heavy) |
| `AMERICAS_D3D12_DRED=1` | on by default in runs: a lost device names the list and operation |
| `AMERICAS_GPU_TIMING=1` | GPU time by program every 5 s (`gpu timing:`), any call over 250 ms |
| `AMERICAS_SAMPLE=10` | every thread sampled every 4 ms; top places every 10 s (`sample:`) |
| `AMERICAS_TRACE_FRAMES=auto` | a millisecond timeline of 3 frames (`trace:`) |
| `AMERICAS_PIPELINE_STATS=1` | per host list of the world frame: mesh/vertex primitives, clipper in/out, pixels (`stats:`) |
| `AMERICAS_DUMP_TARGETS=1` | the world frame's render targets as `logs\target-*.bmp` |
| `AMERICAS_INDIRECT_TRACE=1` | each ExecuteIndirect's record as the GPU ran it; summaries every 5 s |
| `AMERICAS_WATCH_PROGRAM=<marker prefix>` | a compute program's user data and the memory it points at |
| `AMERICAS_WATCH_MESH=<blocks prefix>` | a mesh pipeline's root arguments and SGPRs |
| `AMERICAS_DEBUG_BUFFER=1` | 4 MiB at 0xFF00000000 the GPU sees; `debug: slot N:` lines (for probe variants) |
| `AMERICAS_SLOT_CHECK=1` | reports table entries naming freed view slots |
| `AMERICAS_SKIP_DRAWS=<text>,...` | mesh draws of pipelines whose description holds a text are skipped |
| `AMERICAS_LAZY_COPY_MB=<MiB>` | a ceiling for the lazy-pool copies in video memory (default: none) |
| `AMERICAS_BVH_BUILDER=1` | runs the console's ray-tracing structure builder (off: it hangs the GPU) |
| `AMERICAS_LIST_WAIT_MS`, `AMERICAS_WAIT_FORCE=0` | list-wait let-go time; the present's forced run of held work off |
| `AMERICAS_OUTPUT_SIZE=WxH` | the window's swap chain size (default 1280x720; the game still renders 4K) |

Others exist (`grep -rhoE "\"AMERICAS_[A-Z0-9_]+\"" src`); each is commented where it is read.

## 3. Map

**Our code** (`src\`): `runtime\` is `americas_rt.dll` (loader `process.*`, memory
`memory\title_memory.*`, HLE `hle\`, XGameRuntime `gdk\`, storage `storage\`, input, presenter
`present\`); `runtime\d3d12x\` is the D3D12.X layer: `device.cpp` (slot table), `list.cpp`
(recording, host lists, dispatch/draw/indirect, submission, diagnostics), `queue.cpp` (console
queues, held work, waits), `pipeline*.cpp` (console pipelines to host PSOs, the pipeline library,
prebuild), `bindings.cpp` (T#/S# to heap views, texture uploads, the binding table),
`gpu_memory.cpp` (the GPU's view of title memory: windows, the page table, the physical pool),
`host_resources.cpp` (render targets and depth). `shader\` is the translator (`translate.cpp`,
`stage_io.cpp`, `rdna2*`, our DXIL compiler in `shader\dxil\`). `tools\am-shaders` is the shader CLI
and service. Tests in `tests\` (`d3d12x_tests.cpp`, `translate_tests.cpp`, ...).

**Data** (`C:\Project Americas`): `build\release\bin` (binaries), `logs\`, `cache\shaders\pack`
(the console containers), `cache\shaders\dxil\rt6` (compiled programs, `<marker>.dxil` + `.src` key),
`cache\shaders\runtime` (containers and pipeline bundles the game hands over), `cache\d3d12`
(pipeline library, graphics recipes, `prebuild-skip.txt`, `compiler-crashes.txt`), `tools\` (RGA,
LLVM, zstd, the GDKX docs and headers), `americas.ini`.

**The references** (`ref\`, git-ignored; read only): several projects for this same game, all with
one layout: `crates\*-gpu` (D3D12 back end: queues, page tables, resources, the frame), `*-shader`
(RDNA to HLSL/DXIL), `*-hle` (console libraries), `*-pipeline` (PSOs), `*-formats` (textures,
tiling), `*-loader`, `*-game` (title-specific handling), and `docs\`. **The furthest** is the one
that ships a prebuilt release next to its source (the source folder has `AGENTS.md` and
`docs\TESTING-HANDOFF.md`); its docs say it runs the game in the world on this PC's GPU with 16 GB.
Start there: `grep -rn "<concept>" ref\<that folder>\crates` (for example `ExecuteIndirect`,
`page table`, `mesh`, `physical`, `CopyPageMappings`).

**The console SDK docs** (`tools\gdkx-docs`, `gdkx-headers`): read to match behaviour; never copy,
never name in what we produce, never run its executables.

## 4. State and next steps (replace this section every session)

*As of 2026-12-01 ~06:00.*

**Where the game is:** it boots, runs the menus by script, loads the world and starts the intro,
and **now runs in the world without losing the GPU** (run 1201-0357,
`logs\run-1201-0357-cmpswap32.txt`: script steps to 55, no device loss, no list stuck past 2 s).
The 3D world draws into the G-buffer (run 1201-0331: `target-07/09-2560x1440-f28.bmp` held the
characters, street, buildings and a crane; shadow depth maps full), but **the screen stays black**
(the presented image; the user sees nothing), and some meshes are stretched into spikes.

**Done this session (committed):**
* Every shader-visible heap slot starts as the null view (slots between the windows and the
  texture views held garbage; correct, but not the world-start fault).
* **64-bit image atomics** (MIMG DMASK 3; a cmpswap's 15): one 64-bit atomic on the texture's
  R32G32_UINT view (`kAtomic64Helpers`). They had been 32-bit atomics through that view: the
  world-start page faults (RGD named image_atomic_max on the 2560x1440 32_32 visibility target).
  458 programs recompiled (old DXIL in `cache\shaders\bench\atomic64-before`).
* **Helper lanes in the masks form's wave operations:** after that the GPU hung at the world's
  start (RGD, `logs\rgd\hang-atomic64-report.txt`: pixel program `3c6080d5…` spinning in a
  waterfall loop). In the masks form, EXEC began as `WaveActiveBallot(true)` and every compare
  mask was a host ballot, both without helper lanes, while `s_wqm` turned their bits on: a loop
  that picked a helper lane never took its bit off. The SDK's intrinsics page: the console's
  cross-lane operations include helper lanes once enabled. Masks-form pixel shaders now compile
  as `ps_6_7` with `[WaveOpsIncludeHelperLanes]`, and EXEC starts from coverage (`am_cov`). Our
  DXIL compiler takes the attribute (DXIL 1.7) and reads `SV_Coverage` with dx.op 91 (a signature
  element was refused by the validator). 508 programs recompiled (old DXIL in
  `cache\shaders\bench\helper-lanes-before`; 8 large ones not yet compiled). `am-shaders tsurvey 0`
  also writes `cache\shaders\masks-pixel.txt` (the 625 masks-form pixel programs).
* **A cmpswap's DMASK counts its compare value:** 3 is a 32-bit cmpswap, 15 a 64-bit one. The
  64-bit change above took DMASK-3 cmpswaps as 64-bit, so compute program `9c5180d5…` (a 3-group
  CAS loop on an image, dispatched between 16x16x16 volume passes) never matched and hung the GPU
  a minute into the world (RGD, `logs\rgd\later-loss.txt`: Dispatch(3,1,1) in progress, no page
  fault; Windows watchdog dump). Fixed; it was the only program with a 32-bit cmpswap (old DXIL
  in `cache\shaders\bench\cmpswap32-before`). Test `translate_image_atomic_cmpswap_widths`.

**Video memory, measured and fixed (runs 1201-0448, 1201-0457):** the memory line now also says
`lazy-pool copies: ...; other windows ...; page table ...` (gpu_memory.cpp `gpu_memory_counts`).
Run 0448: the lazy-pool copies held **5.9 GiB of video memory, only 2.3-2.5 GiB of it mapped by
the page table** (chunks of 64 MiB were copied whole when the GPU mapped any page of them). As they
grew, the textures went from 5.3 to 1.9 GiB (dropped at 95 % full every second). Now each lazy chunk
is a **reserved buffer with a 64 KiB tile behind only the pages page-table entries name** (counted
per page in `add_pending`; mapped/unmapped on the host queue in `update_tiles`, an unmap one flush
after the last entry went; tiles from 64 MiB heaps in video memory while DXGI's budget has room,
else system memory). Run 0457: lazy tiles 2.4 GiB (heaps 3.0 GiB), **textures alive 4.0 GiB, none
refused for the budget**, GPU local 13.7 of 14.6 GiB, no device loss (script step 30). The other
windows (title memory in place, system memory) are 4.3 GiB.

**The black screen is still there (runs 0457, 0508, 0517; `logs\run-1201-0517-gpu-copyresource.txt`,
79 targets).** Ruled out this session:
* **Skipped copies:** copies out of render targets made in a typed format (`R32G32B32A32_FLOAT`
  1x1 and 5x1, likely exposure readbacks) had no raw view and were left undone; texel copies
  now read such textures in their own format and put the values back into their bits (list.cpp
  `texel_view_kind`, float32/float16/unorm8/rgb10a2). `CopyResource` out of a texture the GPU
  writes was always skipped (12 a frame); it now runs on the GPU, host texture to host texture
  or as texel copies (copy.cpp `plan_resource_copy`). Both are real fixes; the lighting stayed
  black.
* **Exports and blend:** the pixel exports (16-bit compressed, en 0xF) unpack right; CB_BLEND
  factors, functions and bit fields match AMD's layout; the blend constant is passed on.
* **"Alpha only" was a red herring:** in run 0517 the HDR target `#e5c4` has RGB 0 and alpha
  mean 0 too (peak 3.4).

**What the frame shows (run 0517's targets):** the G-buffer has content (targets 05-10:
2560x1440 f28/f29 with colour), shadow maps are full, and `1x1 f2 #e20c` holds a value. The
full-resolution compute `10ae80d5…1f41fe03…` (`dispatch(320,180,1)`) is the **sky** (it lights
only pixels whose depth is 0) and adds ~0. **The lighting proper is the graphics draws into the
HDR target `#e5c4` that use depth-stencil `#cb10`** (two passes, `indirect(1)` many times; one also
writes `f42 #c3e4`, all zero). **`#cb10` is the console's format 118, `D16_UNORM_S8_UINT`** (SDK
header `d3d12_xs.h`: 118 D16_UNORM_S8_UINT, 119 R16_UNORM_X8_TYPELESS, 120
X16_TYPELESS_G8_UINT), made on the host as `D24_UNORM_S8_UINT` (formats.cpp), and **it is all
zero in the dump, and no pass draws depth into it before the lighting.** On the console depth and
stencil are memory planes that compute programs and copies can write (as 119/120 or R16/R8
views); our host depth texture has no UAV and title-memory writes never reach it. Lighting draws
whose stencil (or depth) test reads an unfilled `#cb10` draw nothing: the black image.
**Format size mismatch found:** the reference lays 118-120 out as two planes, 3 bytes a texel
(16-bit depth plane + 8-bit stencil plane); our `format_size` gives them 2 bytes (the depth plane
only), so `#cb10`'s title-memory layout and the views of its stencil plane are wrong too.

**Last session (06:00, built and tested, no run yet):** two log lines for step 1 below.
`d3d12x: SRV|UAV of depth texture #xxxx (WxH, format, flags) in format N` (views.cpp
`note_depth_view`, once per resource, kind and format) says whether the title reads or writes
`#cb10`'s planes through views: **a UAV of a depth texture goes nowhere today** (host_resources.cpp
drops `ALLOW_UNORDERED_ACCESS` from depth textures; the reference gives such textures colour
"twins", R16 for the depth plane and R8 for stencil, that the UAVs write, and a pass draws the
depth plane from its twin). `gpu: a pipeline drawing into a 16-bit depth with stencil: <pipeline>;
depth ... stencil ... DB_DEPTH_CONTROL ...` (pipeline.cpp, `describe_depth_state`) gives the light
passes' depth/stencil tests. **The user added this account to the event-tracing group**, so RGD
captures now name resources and give the VA timeline (PLAN, local tools).

**Next steps, in order:**
1. **Fill `#cb10` as the console does.** First one world run (no switches) and read the two
   log lines above for `#cb10` and the light pipelines (`173b8ba3abb14977`, `b2dc32054a02a83b`). Find what writes it (a compute pass or copy into its
   planes: views of the resource with formats 119/120 or R16/R8, `CopyTextureRegion` into it,
   or a depth-only pass whose description we drop) and the depth/stencil state of the two light
   passes (`DB_DEPTH_CONTROL`/`DB_STENCIL_CONTROL` in their register packets: the stencil func
   and reference). SDK docs first: the depth/stencil and HTILE pages (`tools\gdkx-docs`, grep
   `D16_UNORM_S8_UINT`, `stencil`, `htile`), then how the reference keeps title-memory planes and
   the host depth texture in step (its GPU back end: resources, and the depth state of draws). Fix
   `format_size` for 118-120 (two planes) with that.
2. Also check the lighting pass's inputs: which textures its programs read that were not made
   (the bindings log "not made now"); with them present the HDR target should light up.
3. The spiky meshes (vertex positions in some mesh programs).
4. **The lanes form's pixel shaders may have the same helper-lane loop:** `am_first_on` ballots
   without helper lanes; changing it recompiles ~11,400 programs: ask the user first.
5. As before: mesh dispatches over 65,535 groups (split them); the lazy copies' GPU write-back;
   the pipelines AMD's compiler crashes on (`cache\d3d12\compiler-crashes.txt`, new:
   `2b5625a5f4840473`, `ecf4a7c829a0fc77`); speed. **The user flags mesh program `c03180d5a211ff03`**
   (pixel programs `e08780d56869ff03` and `929980d5e939ff03`): "not made (AMD's compiler crashed on
   it in a prebuild; its draws are skipped)", used several times a frame: likely visible geometry
   missing. Lead: translate.cpp's `initial_exec` comment says c031/9299 crashed on
   `IsHelperLane` next to `WaveReadLaneAt` and builds in the coverage form; today's c031 HLSL has
   no IsHelperLane (lanes form, 356 KiB, 5 WaveReadLaneAt, 2 am_first_on). A crashed pipeline is
   listed in `cache\d3d12\compiler-crashes.txt` (by hash) and never retried, so its entry is
   likely stale: retry these pipelines (remove their entries or prebuild them again) before RGA.
6. **Rule changed by the user (2026-12-01): build for this PC first** (i7-7700K, RX 9060 XT RDNA4,
   no ReBAR): use every feature it has that gains speed (async compute queues, wave64, AMD paths,
   SM 6.7+) without fallbacks; other hardware later. Note here what each such path requires
   (masks-form pixel programs: SM 6.7).

**Research done, not acted on yet (2026-12-01; read the report before starting its work).**
Three reports, each ranked, each with files/functions, gain and risk. Each item is still a
proposal unless marked done here. Strike items off here as they land.
* [`docs\research\vram-and-amd-features.md`](research/vram-and-amd-features.md): video memory
  and this card's features (no resizable BAR here; SM 6.8, enhanced barriers, tiled resources
  tier 4, 8 compute + 8 copy queues).
  - Done: its #1 in another form (lazy copies are now sparse, tiles only under mapped pages).
  - Open: **#2, async compute and copy queues** (all six console queues run on one host queue
    today; phases A-E in its section 3). #3 textures placed in heaps, dropped by last use, no
    fixed caps. #4 upload rings, `CREATE_NOT_ZEROED`, batched barriers. #5 the GPU writes fence
    and memory values itself. #6-#14 (target aliasing, sparse texture mips, native FP16, residency
    priorities, SM 6.8 features, tile mappings for page mappings, GPU decompression, AGS).
  - Not measured yet: GPU busy time in the world.
* [`docs\research\ram-and-build-cleanup.md`](research/ram-and-build-cleanup.md): where commit
  and RAM go, and what can be removed.
  - Open, memory: **#8 the run's 32 GiB job cap counts video memory and will end long world runs:
    size it from the commit limit**. #1 stop locking whole private allocations (windows 9 and 12:
    3.2 GiB). #2 no system-memory lazy copies (open the chunk in place). #3 size the committed pool
    from the game's requests (not a fixed 1 GiB). #4 upload rings. #6 release freed pages. #7 the
    lazy pool on a sparse file. Fixed caps it lists: the texture budget (a quarter, and 95 % drops),
    `kLazyUploadBytes`, `kUploadBudget`, `kUploadPerSubmission`.
  - Open, build (part 2): unused `AMERICAS_*` switches, dead code, duplicates, build flags (its
    order of work, 2.4).
* [`docs\research\amd-compiler-crashes.md`](research/amd-compiler-crashes.md): the pipelines
  AMD's compiler crashes on, reproduced offline with RGA.
  - Found: 14 of 772 mesh pairs crash, and each time **the pixel program is the trigger**. Three
    causes: (A) masks-form pixel programs, 11 of them: a spurious "number or mask" conflict at a
    flow idiom sends them to the masks form; (B) 27 stale linked pixel variants (`<ps>~<ms>.dxil`,
    still with `isHelperLane`) the service never rechecks; (C) lanes-form pixel `43f3`,
    unfinished. 18 of the 23 entries in `compiler-crashes.txt` name DXIL that no longer exists.
  - Proposed, not made: resolve those conflicts by the reader's kind (translate.cpp `mask_step` /
    `mask_kinds`, up to 1,213 programs recompiled: ask first, rule 7); the service rechecks linked
    variants (translate_cmd.cpp); then remove `6f86/9299`, `c031/9299` from `prebuild-skip.txt`.
  - Still to do: the vertex-pipeline sweep (`8789/7e86`, `8fde80d5…`), compute `a2fc80d5…`, the
    27 linked variants in their pipelines, a prototype of the fix with its `pairtest.py`. Its
    scripts (`pairtest.py`, `rgatest.py`, `sweep.py`, ...) and repros are kept in
    `C:\Project Americas\research\amd-crashes\` (not in the repository: the repros come from
    the game's shaders).

**Tools:** the world frame is now described and dumped in full (no length limit; every target):
`AMERICAS_TRACE_FRAMES=<frame>` makes a later frame one too (run 0413 stopped before 2800). RGD captures a GPU hang even when the game's error is 0x887a0007 (reset); its output is
buffered until the end. Bulk Python scans of the bundles: a process pool over all cores (75 s for
568k files).

**Shader service:** stopped (start it when not testing: ~7,700 stale programs and 8 large ones).

**Installed diagnostic variants:** none.

## 5. Lessons (durable)

* **Shells:** PowerShell 5.1: no `&&`; `2>&1` on native programs makes red errors (use `cmd /c "... 2>nul"`);
  `env.ps1` sets `$ErrorActionPreference='Stop'`. The Bash tool's directory resets per call.
  **Never write code through a Bash heredoc** (`\n`, `\\` get mangled): use the Edit/Write tools,
  or a Python script written with Write.
* **Long waits:** use a Monitor with an until-loop or `timeout N tail -F log | grep -m1 <pattern>`;
  never poll with no-op calls.
* **Console GPU programs:** each starts with a 24-byte marker (`am-shaders` finds programs by it);
  decode by control flow, not linearly. Mesh programs are merged stages: 8 system SGPRs, the
  console's 8, then root parameters from s16; vertex/pixel from s8. The SDK docs' mesh pages say:
  thread n exports output slot n; the console compiler grows the group to the largest output
  array and moves other writes through groupshared memory; DispatchMesh's Y and Z are 1 and X may
  pass 65,535; an amplification shader is a compute pass whose payload address is patched into a
  mesh-shader register. Compute programs over 16 user
  dwords spill to a table at s0/s1. Register tables (FSSM record +0x28, count +0x38, 20-byte entries)
  name heaps (types 5/6) and parameters.
* **D3D12 traps that removed the device:** views of depth textures in color formats (stencil is
  plane 1), dual-source blending with more than one target blending, executing a list whose
  allocator was reset, root views read out of bounds (no bounds check: a page fault at no
  allocation). A lost device reads every fence as done.
* **Memory:** the game maps a 6.1 GiB physical pool and much more than it touches: commit on first
  touch, never eagerly. Pinning title memory for the GPU (OpenExistingHeapFromAddress windows) does
  not scale on 16 GB: shared GPU memory fills up. Video-memory copies or a reference-style mapping
  are the way.
* **AMD driver:** caches compiled pipelines per executable: only builds in `americas.exe` serve game
  runs (hence `--prebuild`). Its compiler crashes on some wave-masks programs and on
  `IsHelperLane` with wave reads; a crashed pipeline is listed and never retried.
* **The launcher never uses `thread_local`** (its TLS block is the title's); console objects never
  have C++ vtables (offset 0 is the console's); thread start/exit runs under the loader lock (no
  waits on our locks there).
* **Logging never blocks on the console** (its own thread since df13e5b): a console that stops
  reading froze whole runs before.

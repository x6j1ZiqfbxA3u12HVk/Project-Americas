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

*As of 2026-12-01 ~15:40 (the user asked for work through the night and day, across sessions).*

**Where the game is:** boots, menus by script, the world loads and runs without losing the GPU
(64-bit image atomics, helper lanes and 32-bit cmpswaps fixed earlier tonight; old DXIL of those
recompiles in `cache\shaders\bench\{atomic64,helper-lanes,cmpswap32}-before`). The G-buffer and
shadow maps draw. **The presented image now shows the sky and fog** (grey-blue, a horizon band;
run 1201-0616, `target-80-2560x1440-f24.bmp`) instead of black, but the **world's lighting is
still missing** (HDR target mostly 0, a lit horizon strip and some magenta garbage at the bottom).

**Done tonight (committed 520e5b6 and before):**
* **Depth with stencil as two planes** (layout.cpp `texture_layout`): the depth plane (4 bytes,
  formats 19-22 and 44-47; 2 bytes, 118-120), then the 8-bit stencil plane, each its own
  subresources (SDK texture-layout page: DEPTH and STENCIL planes). Test in
  `d3d12x_texture_layouts`.
* Copies take each subresource's element size; texel copies read a depth texture's plane through
  a shader view (`depth_plane_view`, kinds 6-9; 1- and 2-byte elements written masked);
  **CopyTextureRegion between two GPU-written textures runs host to host through a buffer**
  (`gpu_copy_host_region`). The main depth's depth plane (format 19) into an R32 texture is now
  copied every frame: that brought the sky/fog back.
* Diagnostics: views of depth textures, T#s and copies into depth memory, the depth state of
  pipelines drawing into a 16-bit depth with stencil (each distinct one once).
* Depth **twins** (`host_depth_twin`) and the **plane pass** (list.cpp `record_plane_pass`: twin
  to depth plane, depth = code x 0x37800080, when a twinned depth is bound as a target); XG
  `GetResourceLayout` with both planes; a registry of GPU-written textures by address
  (`gpu_texture_at`, `gpu_texture_covering`); diagnostics (texture UAVs, root views, T#s and
  copies into depth memory, views made before a depth texture; the indirect trace names draws
  that drew).

**The lighting, where it stands (runs 1201-1313..1526).** The world is lit in two ways per
128x128 tile (20x12 tiles): (1) light raster passes, one per material class (`AMERICAS_WATCH_DRAW`
shows the class in VS s10): 720 vertices x 1 instance when the class is on screen, 0 instances
otherwise (the per-class records at a table like `0xde9677ed0`, 16 bytes a class); the shared VS
`7c7580d5...` keeps a tile when its class bit is set in a 20x12 R32_UINT mask **and bit 0 of a
20x12 R8_UINT mask is clear**; (2) **compute lighting** for the tiles whose R8 bit 0 is set:
`2de780d5...` and `be0880d5...`, each an ExecuteIndirect dispatch.
* Both masks are written correctly (dumped: class bits like `0x20000081`; the R8 mask is 1 in
  every tile, 3 in some). So every world tile goes to the compute path.
* **The compute lighting runs with 0 groups** (`AMERICAS_WATCH_INDIRECT=2de780d5+be0880d5`:
  (0,1,1)): its group count (`26e680d5...`) reads tile count 0 from a 13-entry R32 buffer at
  `0xDE702EEB0`, which nothing writes. Its appender `2dcd80d5...` (320x180) handles **class 6
  only**: it goes on only for 16x16 tiles whose 160x90 class mask (`0x104EA90000`) has bit 6, and
  no sampled tile has it (bisect probe: every wave leaves at its first test). So this count may be
  right for the scene; `163680d5...` is the sibling for another class.
* **Open question: who should light the world tiles.** The 20x12 R8 mask has bit 0 in every
  tile, which keeps every light raster pass off them. A variant of the light VS ignoring that mask
  made the passes draw world tiles, but the light target still lit only a horizon band (rows
  ~470-569, run 1535), also with the depth test forced to "always". Next: find the writer of the
  R8 mask (a 20x12 R8_UINT UAV at about `0x104EA50000`) and what its bit 0 means; and why the
  light pixel shaders output 0 off the horizon band (their inputs: G-buffer, shadow maps, the
  `s[11]` scale).
* **Shadow maps (fixed, 2nd commit of the day):** the light shaders read the cascades and the
  point-light cubes through title-built T#s. Three faults: several depth textures sit at one
  address (768x768x6, 1024x1024x3, 2048x2048) and the lookup took whichever was placed last
  (`gpu_texture_at_sized` now takes the T#'s size); a depth texture's T# was bound to its colour
  twin, which only shaders write (the drawn shadow depth never reached it: reads now come from
  the depth texture, writes still go to the twin, `read_depth_itself`); and a 2D view of an array
  texture is invalid in D3D12 (array textures now get array views of slice 0). Not yet seen to
  light the world (the frame dumped in run 1547 was a transition frame with an empty G-buffer).
* Caveat: the final screenshots in these runs are the intro's credits over black; that sequence
  may be black by design for a while. Judge the lighting by the light target (f10) and the
  tone-mapped f24 targets of a frame whose G-buffer is filled, not by the screenshot alone.
* Fixed on the way (this commit): a title-built T# of a GPU-written texture in its own format and
  size binds that texture (it was made from stale title memory); GPU-written colour 2D textures
  are created **castable** to every format of their texel size (relaxed format casting,
  `CreateCommittedResource3`), so views in another format (R9G9B9E5 over the lighting's R32_UINT)
  read the texture itself instead of a copy that only refreshed after draws (never after compute
  writes). Arrays and 3D textures are left as before (castable ones gave the debug layer
  "ViewDimension incompatible" errors).
* Ray tracing stays a stand-in (every ray misses), so it does not darken the world.

**New diagnostics:** `AMERICAS_WATCH_WRITES=<hex>` (with `AMERICAS_DEBUG_BUFFER=1`): after every
GPU command the 64 bytes there are copied into the debug buffer; the commands after which they
changed are logged (0: the first watched ExecuteIndirect's arguments). `AMERICAS_WATCH_INDIRECT=
<text>+<text>` (with `AMERICAS_INDIRECT_TRACE=1`): every ExecuteIndirect of those pipelines with
its first record. `AMERICAS_WATCH_DRAW` also logs the watched ExecuteIndirects' argument
addresses. `AMERICAS_DUMP_TARGETS` also dumps every UAV texture of up to 512 texels with its raw
values. Probe variants this session were written with `am_atomic(2u, 0xFF00003FFFC0, 1u, 0u)` as a
slot counter (each invocation its own debug slot): see the scratchpad scripts' pattern.

**Next steps, in order:**
1. **Who lights the world tiles** (the open question just above): the R8 mask's writer and the
   light pixel shaders' zero output off the horizon band, on a frame whose G-buffer is filled.
2. The main depth (format 19, flags 0x1800006) also gets a UAV (view format 41, R32_FLOAT): a
   compute writes its depth plane. Not twinned yet; needs "written since" tracking.
3. The magenta garbage at the bottom of the HDR target, the spiky meshes.
4. Mesh program `c03180d5a211ff03` "not made", mesh dispatches over 65,535 groups, the lazy
   copies' GPU write-back, speed (see the research).
5. **The lanes form's pixel shaders may have the helper-lane loop too** (`am_first_on`): ~11,400
   recompiles: ask the user first.
6. **User rule (2026-12-01): build for this PC first** (i7-7700K, RX 9060 XT RDNA4, no ReBAR).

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

**Installed diagnostic variants:** none (all restored; originals of probed programs are
backed up only in the session scratchpad).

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

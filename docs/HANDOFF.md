# Handoff: Project Americas

Project Americas runs the Xbox Series build of Grand Theft Auto VI natively on Windows: the game's
x86-64 code runs in our process; we supply the console libraries (HLE), a D3D12.X layer on the
host's D3D12, and a shader translator (console RDNA 2 programs to HLSL, compiled to DXIL). Design:
[PLAN.md](PLAN.md). Everything before 2026-11-30 22:30 is in
[archive/HANDOFF-2026-11-24-to-11-30.md](archive/HANDOFF-2026-11-24-to-11-30.md): look things up
there with grep when needed, never append to it, never read it whole.

This file has five parts, kept in this order:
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
   Never copy code or text, never run either's executables. **Name them** (which reference
   repo, file and function; which SDK page) in notes, HANDOFF and commits, so the next agent can
   look it up (user, 2026-12-01: the old "never name them" rule is gone).
4. **Use the hardware fully; no invented caps.** Do not add fixed fractions or limits on memory,
   video memory, threads or time (like "40 % of the card") on your own. Size by what the system
   reports (DXGI's budget minus what is in use, the PC's commit limit, the core count) with only a
   small reserve, and make any limit a setting. Ask the user before adding a limit they would feel.
5. **Fix, do not hide.** Between runs, root-cause and fix what the last run skipped or failed
   (pipelines not made, draws/dispatches/copies skipped, storage failures). A guard that keeps a
   run alive is not a fix; diagnostic switches stay off by default.
6. **Bundle every game run (user, 2026-12-02: "90 % of the time we just wait on runs").** A run
   costs ~10 minutes, so each one must answer as much as it can: put in it every fix and
   diagnostic the current question needs **and those the next step needs if the first idea does
   not work** (the follow-up hypotheses' switches, logs, traces, dumps, samplers, a fix behind a
   switch), so a failed first idea does not cost another run. Before starting one, write down what
   it must answer and what you will do for each outcome. Read the log with
   `scriptsnalyze-run.py` and offline data first; never start a run to check one small thing.
   Stop it as soon as it has answered (the log is kept automatically). One game at a time. Never
   leave a game running at the end of a session.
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
    and the next steps, commit.** Delete what is no longer true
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
| Compile everything | `powershell -NoProfile -File scripts\prebuild.ps1` (`americas --compile`: shaders, compute, graphics and mesh pipelines in one program, live view; `-What all`: every program) |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` |
| Read a run log (seconds) | `python -I scripts\analyze-run.py <log> [more logs] [--from-frame 2100] [--sections threads,queues,timeline,pipelines,device,targets] [--full]`: threads (`sample:`, named, grouped by wait and lock), unmet waits and their writer chains, the `trace:` queue timeline, skipped draws and `gpu timing:`, DRED, target dumps; names need the map of the build that ran (`<log>.map` beside the log wins; it warns when the map does not match) |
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
never run its executables; name the page you used.

## 4. State and next steps (replace this section every session)

*As of 2026-12-02 ~04:20. Nothing runs. All code is committed and built (release); tests pass
(143). The user: no more test runs without a real change to measure (20 runs this session).*

### Where the game is
Boots, menus by script, world loads and runs without losing the GPU (run
`logs\run-1202-0211-fresh-pages-first.txt`). **The world shows on screen, very dark and flat**
(`logs\first-world-picture-1202-0135.png`). Since this session: **draws are no longer skipped**
(2 in that run, was ~3,000: pipelines the library holds are taken at once), and a GPU fault that
this exposed is fixed (lazy pages read before their upload).

### Do this next, in order
0. **The frame rate (world ~1 fps; Task Manager: 3D 0 %, compute 0 %, copy ~22 %).** What is
   known (runs 1202-0243 to 0347; read logs with `scripts\analyze-run.py <log>`):
   * **Fixed: the upkeep before each submission** (97c218c). A world frame's timeline (run 0315,
     `AMERICAS_TRACE_FRAMES`) spent 7.1 of 10.1 s there: a committed upload buffer per texture
     (559 ms for 647), releases on the submitting thread (up to 499 ms), lazy copies on one thread
     (500 ms). Now one upload buffer per upkeep, releases on a thread, copies on every worker:
     "begin" 0.19 ms, reclaim ~0. World frames are **still ~1 fps**: the upkeep was not the limit.
   * **What remains: waiting, not work.** In the world, CPU threads and the GPU are both mostly
     idle (sampler: no thread over 5 of 1,206 samples running). The four console compute queues
     hold lists whose memory-value waits (values like 2245 at 0xd8437f..., comparison 7 = GREATER_EQUAL,
     right per the SDK page `id3d12graphicscommandlist_wait32bitvaluex.md`) are written by
     graphics-queue lists **the game executes only after our hold breaks** (the present forcing
     held work, or the 2 s let-go `AMERICAS_LIST_WAIT_MS`). Behind each held list the compute
     queue has 3+ frames of later work and signals queued. The game does not wait on our fence
     events (no `SetEventOnCompletion` wait over 250 ms: queue.cpp logs them now); it most likely
     polls a fence's value in memory (`GetGpuAddressX`) for a compute queue's signal that is held
     behind that list: a cycle through the game's CPU that the console would not have.
     **Unresolved: what the console does differently.** Candidates to check in the code (not with
     runs): (a) value writes landing out of order (our `ValueWriter` writes bottom-of-pipe values on
     the CPU after the host fence; an older value landing after a newer one leaves 2244 over
     2245); (b) top-of-pipe writes (`Write32BitValueTopOfPipeX`) done late as bottom-of-pipe;
     (c) a console `Signal` or write that the console performs when the list is *executed*, which
     we only do when it is *submitted* (held lists submit nothing). The trace's per-list
     "value N recorded ... executed ... submitted" lines (list.cpp, the let-go log) are the data.
   * **Run 1202-0356 (`intake-bundle`, world+10 trace, sampler, dumps):** a game thread no longer
     waits for a busy console queue's lock (queue.cpp `intake`, committed): it was seen 8 times
     ("the title waits for its lock"), but **frames are still 2.5-4.2 s apart** (one gap of 86 s).
     Upkeep 6.6 s of 110 s traced. The sampler (`scriptsnalyze-run.py`, section 1): every thread
     mostly waits; the game's main thread spends 42 % in `game+0x56a0d`, which is
     `WaitForSingleObject(handle, INFINITE)` (an indirect call, edx = 0xFFFFFFFF; others at
     `game+0x22511f` / `0x221957f` call the import at 0x146793b20 the same way). **Next: name that
     handle**: `AMERICAS_TRACE_WAITS=200` is built for it (hle/wait_trace.cpp, untested in a run; if its
     lines do not appear the game's waits are routed elsewhere: check loader routes). Wrap the game's `WaitForSingleObject(Ex)` / `WaitForMultipleObjects(Ex)` in our
     loader's import resolution and log every wait over 200 ms with the handle and what we know of
     it (an event of a fence's `SetEventOnCompletion`, a storage completion, a semaphore, the
     game's own); the frame-rate cause is whatever the main thread waits for there.
   * **The rewrite the user asked for** (research `docs\research\vram-and-amd-features.md` item 2,
     phases A-E, and item 5): the console's queues on host queues (direct + one compute queue per
     console compute queue), console fence signals and memory-value writes done by the GPU
     (`WriteBufferImmediate` into title memory it sees, in list order), waits on the GPU
     (`ID3D12CommandQueue::Wait` on host fences) where the writer is submitted. Only safe once the
     cycle above is understood: a GPU wait on a value the game submits only later hangs the GPU.
   * Tools added this session: `AMERICAS_TRACE_FRAMES=world+N` (N frames after the world's frame:
     the world's frame number moves between runs), the title's long fence waits logged,
     `scripts\analyze-run.py` (threads, queue chains, timeline, skips, DRED, targets).
   * The in-game "compiling: compute pipelines N of M (0 new)" line counts pipelines made from the
     library, not compiles: rename it.
1. **Why the picture is so dark: the ray-traced indirect light is missing (likely cause, found
   2026-12-02).** Run 1202-0220 dumped a real world frame (`AMERICAS_TRACE_FRAMES=2260`; the
   automatic "world frame" dump catches loading frames, as in runs 0211 and 0148): G-buffer full,
   depth 33 %, HDR light target (0xdda540000) 70 % lit at mean ~0.0007, peaks 0.02-0.09; the tone
   map (pixel `1dd680d5…`, writes 2560x1440 f24) gives mean 0.08, max ~0.23; the 4K output the
   same. The reference explains it (ref\RAZDA4A-XEN-source\RAZDA4A-XEN-release-stage38-main,
   `ref\RAZDA4A-XEN-source\RAZDA4A-XEN-release-stage38-main\crates\victory-gpu\src\ambient.rs` and `lightprobe.rs`): the game lights its scene with
   indirect light from ray-traced screen probes; with the ray-tracing structure builder off (ours
   is off: `AMERICAS_BVH_BUILDER`, it hung the GPU; 26,334 dispatches skipped a run) the rays find
   nothing and `CS_ScreenProbes_TemporalResolve_*` leaves only the sky's light outdoors, black
   indoors. The reference puts a stand-in after that program (the light visible surfaces send
   out, averaged in 64x36 cells, as first-order harmonics at 160x90 points; `VICTORY_AMBIENT`).
   Its notes also say: exposure is fixed by the game in those scenes (-5.5,
   `PS_CalculateExposure`), and `ComputeLuxCompressionInfo` writes a light-scale factor to title
   memory each frame that the next frame's lighting reads. **Choose with the user:** make the
   console's structure builder run (real ray tracing; the RX 9060 XT has DXR) or a stand-in like
   the reference's (own code). SDK docs first (ray tracing pages under `tools\gdkx-docs`).
2. **Motion vectors** (target at 0x1051f10000, R16G16F): now one constant everywhere (-888.889,
   run 0211); was +-65504 before. A formula fed constant inputs (matrices or a position): find the
   writer among the G-buffer pipelines with 6 targets (`f29 f28 f28 f28 f34 f28`).
3. Light passes checked and right: classification into the D16S8 depth twin (classes 0-31, 65535
   sky), the plane pass (steps times 0x37800080, as the reference's `PLANE_STEPS`), viewports
   2560x1440 0..1, depth "equal", stencil off, the vertex program emits a rectangle per tile whose
   mask holds the class (`7c7580d5…`).
4. The compile's own list of what is built (user, 2026-12-02): keep a record of the state
   variants written to the library, count only the others as work, build them first; the board's
   time left is far too high now.
5. The rest of the 4,389 programs the position fix changed compile later with a full
   `prebuild.ps1` when the user is away (ask first: large).

### The ambient stand-in (2026-12-02, first version, on by default)
`AMERICAS_AMBIENT=<share>` (unset: 1; 0: off), list.cpp `record_ambient`: right after the screen
probes' resolve (`CS_ScreenProbes_TemporalResolve_*`, six markers in `ambient_after`; the world
runs `388080d5…`), the diffuse light it wrote (R9G9B9E5 in an R32_UINT image, descriptor at dword
176 of root parameter 1's table, 2560x1440, two images alternating) is raised to `share` times the
mean of its lit texels. First run (plain mean) changed little; the lit-texel mean is not yet seen
in a run (the log line `ambient stand-in: lit texels' mean` every 64 passes says its scale). The
reference's finer estimate: ref\RAZDA4A-XEN-source\RAZDA4A-XEN-release-stage38-main\crates\victory-gpu\src\ambient.rs.

### Fixed this session (2026-12-02, after the position fix)
* **Draws skipped while pipelines were made** (pipeline.cpp `console_host_pipeline` /
  `console_mesh_pipeline`): a pipeline the library holds is taken at once on the drawing thread
  (`set_library_only`), only misses are queued. Skipped draws log their pipeline once with the
  reason (`pipeline_wait_reason`).
* **GPU page fault in the world's first frames** (runs 0201, 0206): lazy pages that just got a tile
  were uploaded at most 96 MiB a submission and read before their upload (a reused tile holds
  another page's bytes). Fresh pages now all go in the submission that maps them
  (gpu_memory.cpp `take_lazy`, `record_lazy_copies` in chunk-sized upload buffers).

### The compile, changed 2026-12-02 (this session)
* `prebuild.ps1` starts it through `conhost.exe`: Windows 11 hands new consoles to a Windows
  Terminal tab, and that tab took 12 % of the CPU (a full thread) drawing the live board.
* The board redraws once a second only (progress.cpp `update`); items ending no longer redraw it.
* **All 8 threads busy:** pipelines that share a set of programs with one being built are set
  aside (`kBusy`, pipeline.cpp prebuild `handle`/`work`) and the slot takes the next item; CPU
  load went from 80 % to 100 %. `-What used` then took ~25 min: 0 failed.

### What the user asked for, in order (open)
1. ~~Fix every compile failure~~ done 2026-12-02.
2. **Dark screen: the world shows now, far too dark** (step 1 above).
3. ~~Compile only what a test uses~~ done (`--compile used`, used once: 0 failed).
4. Merge the shader service (`am-shaders serve`) into the compile code ("one compiler for
   everything"). Notes below.
5. Video memory: count the ~8 GiB not yet counted live, then free what should not stay.
6. Rule: **build for this PC first** (i7-7700K, RX 9060 XT RDNA4, 16 GB, no ReBAR).
7. Rule: **a fix must not recompile programs that were not failing; ask before any large
   recompile** (memory `no-mass-recompiles`).

### The dark world: cause and fix (2026-12-02)
* **Cause:** the translator never filled a pixel shader's system-value VGPRs. Per bit of
  `SPI_PS_INPUT_ADDR` (stage data E + 0x134, E = record + 0x54) the hardware places barycentrics
  (bits 0-6: 2,2,2,3,2,2,2 VGPRs), line stipple (7), position x y z w (8-11), front face (12),
  ancillary (13), sample coverage (14), fixed-point position (15) in the first VGPRs; ours were 0.
  The deferred light shaders find their pixel from v[pos x], v[pos y]: every pixel read G-buffer
  texel (0,0) (sky), so surfaces got no light. Proof: ring probe of light PS
  `ecfa80d57327ff03fd089623ff9c80d583c1ff0381b3c2ce` (run 1201-2351): 16 pixels across the screen,
  identical loads, load coordinates (0,0). The G-buffer shaders read position too: motion vectors
  overflowed (target at 0x1051f10000, +-65504).
* **Fix:** `NativeProgram::ps_input_addr` (console_program) -> `TranslateInput::ps_input_addr`;
  `ps_system_vgprs` (translate.cpp) finds the system VGPRs a program reads before writing them
  (address order); the entry fills them: position from `SV_Position` (x y z w), front face
  `SV_IsFrontFace` as 1.0/0, coverage, fixed-point position (x bits 0-15, y 16-31). Ancillary,
  line stipple and barycentric VGPRs stay 0 (v_interp reads attributes itself). Matches the
  reference: ref\VIctory-7900XTX-main crates\victory-shader\src\io.rs (PS_VGPRS) and
  emit\lower.rs (`Input::Position(c)` = SV_Position column c). 4,389 programs change (user
  approved); a full compile was stopped after ~340 of them for the `used` approach.
* Other facts: tile classification and masks work; light passes draw 720 vertices (240 tiles);
  dim float targets are now saved scaled to their peak (target_dump.cpp), so weak light shows;
  a 16-pixel dot grid in the sky is a separate small issue.

### `americas --compile used` (new, 2026-12-02)
* The runtime writes `cache\d3d12\used.txt` each run (started anew): `pipeline <recipe name>` for
  every graphics/mesh pipeline made (note_graphics_recipe), `compute <marker>` for every compute
  program dispatched (note_dispatched); each once, first-use order (`note_used`, host_pipeline.cpp).
* `--compile used` (runtime/compile.cpp): those pipelines only (AMERICAS_PREBUILD_ONLY list in
  `logs\compile-used-pipelines.txt`), those compute programs, and their programs (vs, ps, ms, linked
  `<ps>~<ms>`) via `precompile(..., only)`; priority = used.txt order. `prebuild.ps1 -What used`.
* Untested so far (built, tests pass). If the counts look wrong, check the "compile: used:" log line.

### Power cut (2026-12-01 ~23:50)
* Zero bytes in `dxil\rt6\wanted-first.txt` (150) and `d3d12\requests.txt` (102): cleaned (backups
  in the old session's scratchpad). All other cache list files were scanned: clean. Code now takes
  only 48-hex names from those lists (host_pipeline.cpp) and the dashboard prints control
  characters as '?' (progress.cpp `printable`); the zeros had made one fake "CS" failure and broke
  the dashboard rows ("failed: 1" repeated).

### Compile failures (fixed 2026-12-02)
* 3 D3D12 refusals (blending on integer targets): `legal_blend`.
* 12 AMD compiler crashes (cross-lane whole-quad masks used as EXEC): `s_wqm` of the entry mask or
  of a live mask is every lane on (`Ctx::entry_mask`, `Ctx::live_masks`). Only crashed pipelines'
  programs take that form (`dxil\rt6\current-form.txt`, written by the pipeline step; worker exit
  code 5 = one more round); others keep the older, equivalent form
  (`TranslateInput::entry_wqm_quad_reads`, `older_form_matches`). Reuse this pattern for any form
  change that is not a correctness fix for every program.

### The compile (`scripts\prebuild.ps1` = `americas --compile [all | used]`)
* Supervisor + worker (runtime/compile.cpp); shaders, compute, graphics, mesh together; one slot
  pool; worker exit codes 4 (AMD crash caught: new worker) and 5 (current-form.txt grew).
  `logs\compile.log` starts anew per worker. Pipelines are compiled because AMD's driver makes
  RDNA4 code per pipeline (programs + states); built beforehand they come from its cache.
* Display bug: "16 of 8 threads busy".

### Merging the shader service into the compile code: notes
* Both in `src\tools\am-shaders\translate_cmd.cpp`: `precompile` (~400 lines), `serve` (~700).
  Duplicated: mapping, linked programs, stale checks, by-source reuse, DXC, writing `.dxil`/`.src`,
  failures.tsv. Differences: serve writes via `.tmp` + rename, retries transient DXC errors, defers
  >1 MiB compiles when RAM is short, refuses dispatcher-form >1 MiB programs, records
  `guarded.txt`, adds `-o3` to large keys, can use our compiler (`AM_SHADERS_OURS`); precompile
  dedupes by source key and reports to core::Progress. **Demand mode compiles only missing
  programs, not stale ones** (a stale program a run uses keeps its old DXIL): fix when merging.
* Plan: one `ProgramCompiler` used by both; the service's console shows the core::Progress view.

### Other open items
* Lanes-form helper-lane waterfall (`am_first_on`): ~11,400 recompiles: ask first.
* Mesh dispatches over 65,535 groups; spiky meshes; lazy copies' write-back; speed.
* Masks-form pixel programs need SM 6.7 (`[WaveOpsIncludeHelperLanes]`).
* `AMERICAS_WATCH_TSHARP` by address logged nothing (those T#s bind by another path); reverted.
* Stale backup `dxil\rt6\235180d5...orig.dxil` (11-30) next to its real program: harmless.

### Research files (outside the repository)
`C:\Project Americas\research\amd-crashes\` (1201-shrink, 1202).

**Installed diagnostic variants:** none (the light PS probe was restored from its backup).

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
  runs (hence `--compile`). Its compiler crashes on some wave-masks programs, on
  `IsHelperLane` with wave reads, and on lane masks (EXEC) computed across lanes (quad reads,
  lane reads, ballots: the s_wqm crashes of 2026-12-02); a crashed pipeline is listed and is
  retried only when its DXIL changes.
* **Recompiles:** a change of form that keeps programs' meaning must not recompile programs that
  are not failing (user): give the old form an input flag the refresh accepts (section 4).
* **The launcher never uses `thread_local`** (its TLS block is the title's); console objects never
  have C++ vtables (offset 0 is the console's); thread start/exit runs under the loader lock (no
  waits on our locks there).
* **Logging never blocks on the console** (its own thread since df13e5b): a console that stops
  reading froze whole runs before.

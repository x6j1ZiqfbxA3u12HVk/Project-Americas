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

*As of 2026-12-02 ~00:20. A compile (`scripts\prebuild.ps1`) is running in its own window,
recompiling the 4,389 pixel programs the position fix changes; nothing else runs. The working tree
holds uncommitted code (listed under "Uncommitted"): build and commit it once the compile ends
(the running americas.exe locks the binaries).*

### Where the game is
Boots, menus by script, the world loads and runs without losing the GPU. G-buffer and shadow maps
draw. **The screen is dark; the cause is found and fixed in code (not yet seen in a run):** pixel
shaders never got their screen position (see "The dark world").

### What the user asked for, in order (open)
1. ~~Fix every compile failure~~ done 2026-12-02 (0 failures; one damaged list entry since, fixed).
2. **The black/dark screen: cause found, fix built, recompile running; then a short test run.**
3. **New (user, 2026-12-02): compile only what a test uses**, in the order the run uses it, instead
   of everything (see "Compile only what a run uses").
4. Merge the shader service (`am-shaders serve`) into the same compile code as `americas --compile`
   ("one compiler for everything"). Notes below.
5. Video memory: count the ~8 GiB of resources not yet counted live, then free what should not stay.
6. Rule from the user: **build for this PC first** (i7-7700K, RX 9060 XT RDNA4, 16 GB, no ReBAR).
7. **Rule from the user: a fix must not recompile programs that were not failing; ask before any
   large recompile** (memory `no-mass-recompiles`). They approved the 4,389 for the position fix.

### The dark world: found (2026-12-02)
* **Cause: the translator never filled a pixel shader's system-value VGPRs.** On the console the
  hardware puts, per bit of `SPI_PS_INPUT_ADDR` (stage data E + 0x134, E = record + 0x54), the
  barycentrics (bits 0-6: 2, 2, 2, 3, 2, 2, 2 VGPRs), line stipple (7), position x y z w (8-11),
  front face (12), ancillary (13), sample coverage (14), fixed-point position (15) into the first
  VGPRs. We left them 0. The deferred light pixel shaders take their pixel from v[pos x], v[pos y]:
  every pixel read G-buffer texel (0,0) (sky), so surfaces got no light. Proof: ring probe on light
  PS `ecfa80d57327ff03fd089623ff9c80d583c1ff0381b3c2ce` (run 1201-2351): 16 pixels across the
  screen, identical loads, load coordinates (0,0). The same bug makes motion vectors overflow
  (target 10, R16G16F at 0x1051f10000, +-65504 everywhere: the G-buffer shaders read position too).
* **Fix (uncommitted, built):** `NativeProgram::ps_input_addr` (console_program), copied into
  `TranslateInput::ps_input_addr`; `ps_system_vgprs` (translate.cpp) finds the system VGPRs a
  program reads before writing them (address order) and the entry fills them: position from
  `SV_Position` (x y z w as D3D gives them), front face `SV_IsFrontFace` as 1.0/0, coverage, fixed-
  point position (x bits 0-15, y 16-31); ancillary and line stipple stay 0, barycentric VGPRs stay
  0 (v_interp reads attributes itself). Same as the reference: ref\VIctory-7900XTX-main
  crates\victory-shader\src\io.rs (PS_VGPRS, ps_vgprs) and emit\lower.rs (`Input::Position(c)` is
  SV_Position column c; front face tested against 0). Only programs that read one change: 4,389.
* **Next:** when the compile ends, build, then one short run with `AMERICAS_DUMP_TARGETS=1`: the
  light target (2560x1440 RGBA16F, #… at 0xdda540000, "target-40" in run 2331) should be lit on
  surfaces, target 10 should hold small values. Dim float targets are now saved scaled to their
  peak (target_dump.cpp), so where light lands shows even when it is weak.
* Earlier facts still true: tile classification (dispatch 20x12) and its masks work; the per-class
  light passes draw 720 vertices (240 tiles x 2 triangles) with instance count 1 when a tile has
  their class (48 of 180 passes in run 2331); a 16-pixel dot grid shows in the sky (separate).

### Power cut (2026-12-01 ~23:50) and what it damaged
* `cache\shaders\dxil\rt6\wanted-first.txt` (150 zero bytes) and `cache\d3d12\requests.txt`
  (102): cleaned (zeros replaced by line breaks; backups in the session scratchpad). Every other
  list file in the cache was scanned: clean. The zeros read as one "program": the compute step
  failed it ("no DXIL"), and the zero bytes in its name broke the dashboard's rows (the "failed: 1"
  line repeated, cut after "CS").
* Code (uncommitted): the compute step takes only 48-hex-digit names from those lists
  (host_pipeline.cpp); the dashboard shows control characters as '?' (progress.cpp `printable`).

### Compile only what a run uses (user's request, to do next)
* Today `requests.txt` holds only first-time requests (note_request is called when a recipe is new),
  so it is no list of what a run uses. To do: the runtime writes every pipeline and program a run
  uses, in first-use order, to a per-run list (e.g. `cache\d3d12\used.txt`, started anew each run);
  `americas --compile used` (and `prebuild.ps1 -What used`) compiles the programs of those
  pipelines and those pipelines only, in that order (the compile already takes a name list:
  `AMERICAS_PREBUILD_ONLY` for graphics/mesh, a marker list for compute; the shader step needs a
  filter to those programs). The shader service in demand mode compiles only missing programs, not
  stale ones: a stale program the run uses would keep its old DXIL unless the compile takes it.

### Compile failures (fixed 2026-12-02)
* 3 D3D12 refusals (blending on integer targets): `legal_blend`, confirmed.
* 12 AMD compiler crashes (cross-lane whole-quad masks used as EXEC): `s_wqm` of the entry mask or
  of a live mask (copied from EXEC at the start, only ever cleared) is every lane on
  (`Ctx::entry_mask`, `Ctx::live_masks`). Only crashed pipelines' programs take that form:
  `dxil\rt6\current-form.txt` (written by the pipeline step for pipelines on the crash list; the
  compile then runs one more round, worker exit code 5); other programs keep DXIL from the older,
  equivalent form (`TranslateInput::entry_wqm_quad_reads`, `older_form_matches`). Use this pattern
  for any form change that is not a correctness fix for every program.

### The compile (`scripts\prebuild.ps1` = `americas --compile [all]`)
* Supervisor + worker (runtime/compile.cpp); shaders, compute, graphics and mesh pipelines run
  together (core/compile_state); one slot pool; order from `requests.txt`. Worker exit codes: 4 a
  caught AMD crash (new worker), 5 current-form.txt grew (one more round). `logs\compile.log` starts
  anew with each worker; failures in `logs\compile-failures.txt` (written when a step ends; DXC
  refusals also in `dxil\rt6\failures.tsv`, flushed at the end).
* Why pipelines are compiled too: AMD's driver turns DXIL into RDNA4 code per pipeline (programs +
  fixed states); built beforehand, the game finds them in the driver's cache (run 2322: ~1,750
  pipelines made in the world, 0 new, 0 failed). A changed program rebuilds its pipelines.
* Known display bug: "16 of 8 threads busy" (slot count shown wrong).

### Merging the shader service into the compile code: notes
* Both in `src\tools\am-shaders\translate_cmd.cpp`: `precompile` (~400 lines) and `serve` (~700).
  Duplicated: container mapping, linked programs, stale checks, by-source reuse, the DXC call,
  writing `.dxil`/`.src`, failures.tsv. They differ: serve writes through `.tmp` + rename, retries
  transient DXC errors, defers >1 MiB compiles when RAM is short, refuses dispatcher-form >1 MiB
  programs, records `guarded.txt`, adds `-o3` to large keys, can use our own compiler
  (`AM_SHADERS_OURS`); precompile dedupes by source key and reports to core::Progress.
* Plan: one `ProgramCompiler` used by both; the service's console shows the core::Progress view.

### Other open items
* Lanes-form helper-lane waterfall (`am_first_on`): changing it recompiles ~11,400 programs: ask.
* Mesh dispatches over 65,535 groups; the spiky meshes; the lazy copies' GPU write-back; speed.
* Masks-form pixel programs need SM 6.7 (`[WaveOpsIncludeHelperLanes]`).
* `AMERICAS_WATCH_TSHARP` by address was tried and logged nothing (those T#s bind by another
  path); the change was reverted.
* A stale backup `dxil\rt6\235180d5...orig.dxil` (11-30) sits next to its real program: harmless.

### Uncommitted (build and commit after the compile ends)
`src/shader/console_program.{h,cpp}`, `src/shader/translate.{h,cpp}`,
`src/tools/am-shaders/translate_cmd.cpp` (position fix), `src/runtime/d3d12x/host_pipeline.cpp`
(list names), `src/core/progress.cpp` (printable), `src/runtime/d3d12x/target_dump.cpp` (dim float
targets scaled). All but the last two were built and passed the tests (143).

### Research files (outside the repository)
`C:\Project Americas\research\amd-crashes\` (1201-shrink, 1202: wqm variants). Light-shader probes
in the session scratchpad (`lt\make_ps_probe5.py`: ring probe of the light PS's first loads).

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

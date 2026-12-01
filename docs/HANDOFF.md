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

*As of 2026-12-02. Nothing running; shader service stopped. The commit that follows this text
holds today's code.*

### Where the game is
Boots, menus by script, the world loads and runs without losing the GPU. The G-buffer and shadow
maps draw, but **the screen is dark**: the HDR lighting target stays almost black (see "The dark
world" below). Video memory runs full in the world (~13-14 GiB; textures dropped).
**The compile now makes everything: `scripts\prebuild.ps1` finished with 0 failures** (12,496
programs, every graphics, mesh and compute pipeline the game recorded).

### What the user asked for, in order (open)
1. ~~Fix every compile failure~~ **done today** (see "Compile failures: fixed").
2. **Next: the black/dark screen** (lighting). Needs game runs (one at a time, short, several
   things tested per run; stop a run as soon as its captures answer the question).
3. Merge the shader service (`am-shaders serve`, the window every game run opens) into the same
   compile code as `americas --compile` ("one compiler for everything"). Notes below.
4. Video memory: count the ~8 GiB of resources not yet counted live (gpu_memory.cpp windows and
   lazy-pool copies, device.cpp, list.cpp), then free what should not stay.
5. Rule from the user: **build for this PC first** (i7-7700K, RX 9060 XT RDNA4, 16 GB, no ReBAR):
   use its features for speed, fallbacks for other hardware later.

### Compile failures: fixed (all 15)
* **3 refused by D3D12** (graphics 5e1f/bdf2, acf0/b741, mesh f031/310f, blending on integer
  targets): `legal_blend` (fc58025) confirmed by today's compile; they build.
* **12 AMD compiler crashes** (mesh 14da/b2fc, 53cf/07c6, 53cf/081b, 5d05/246b, 60f3/185d,
  6f86/9299, 6f86/e087, c031/9299, c031/e087, d57b/43f3, d57b/a219; graphics 6aac/8aef): **fixed in
  the translator**, all build now.
  * Cause: whole-quad masks (`s_wqm`) computed across lanes and then used as the lane mask (EXEC).
    Every cross-lane form crashes amdxc64 on the full programs: QuadReadAcross, QuadReadLaneAt,
    WaveReadLaneAt, a ballot (tested on the full 9299~c031 program with
    `research\amd-crashes\1201-shrink\wqm_variants.py`; the shrunk 30-statement repro needed only
    the entry one, the full program needed all of them).
  * What the console does (GDKX "Xbox DXC intrinsics", cross-lane section: lanes "active on entry",
    `s_wqm` turns on the helper lanes of their quads): at entry `s_mov live, exec; s_wqm exec,
    exec`; at a discard `live &= ~killed; s_wqm tmp, live; exec = saved & tmp`. Stores and exports
    take EXEC with the live mask ("exact" mode), never the whole-quad mask.
  * The fix (translate.cpp, `Ctx::entry_mask`, `Ctx::live_masks`): in lanes-form pixel programs,
    `s_wqm` of the entry mask (straight-line start) or of a live mask (a register the start copies
    EXEC into and every later write only clears: `r &= x`, `r &= ~x`) is **every lane on**. D3D runs
    exactly the quads with a lane on at entry, so that is exact at entry; after discards it differs
    only for quads whose four pixels were all killed, which then store and export nothing.
* **Recompiles only where needed (user's rule, 2026-12-02):** a translator change that keeps a
  program's meaning must not recompile programs that were not failing (the first attempt marked
  ~4,500 pixel programs stale; stopped). Mechanism:
  * `TranslateInput::entry_wqm_quad_reads` gives the old form. The refresh (precompile pass 1,
    the linked-program check, and the service's stale scan) keeps DXIL whose key matches the old
    form (`older_form_matches` in translate_cmd.cpp).
  * `cache\shaders\dxil\rt6\current-form.txt` (`shader::kCurrentFormFile`) lists programs that must
    take today's form. The compile's pipeline step writes the programs of every pipeline that is on
    `compiler-crashes.txt` (`note_current_form`, pipeline.cpp); the worker then exits with code 5
    and the supervisor runs one more round, which compiles just those (today: 20 programs).
  * Use the same pattern (an input flag for the old form, accepted by the refresh) for any future
    form change that is not a correctness fix for every program.
* The compile's skip/crash lists: `cache\d3d12\compiler-crashes.txt` has 23 entries, all for DXIL
  that no longer exists (old forms); harmless. `prebuild-skip.txt` has none standing.

### The compile (`scripts\prebuild.ps1` = `americas --compile [all]`)
* Supervisor + worker process (runtime/compile.cpp). Shaders, compute, graphics and mesh pipelines
  run together (core/compile_state); one slot pool for DXC and AMD's driver; a free slot goes to
  the item the game asked for first (`cache\d3d12\requests.txt`).
* Worker exit codes: 4 = caught AMD compiler crash (the driver keeps its locks: a new worker goes
  on); 5 = current-form.txt grew (one more round). `logs\compile.log` starts anew with each worker
  (use `logs\compile-supervisor.log` for the rounds).
* Step 1 re-translates every wanted program and every linked `<ps>~<ms>` one and compiles only
  what changed (keys in `.src`; `same_source` accepts the service's `-o3` suffixes).
* Dashboard (core/progress), every failure with its reason in `logs\compile-failures.txt`.

### Merging the shader service into the compile code (item 3): notes for the work
* Both live in `src\tools\am-shaders\translate_cmd.cpp`: `precompile` (~400 lines, used by
  `americas --compile`) and `serve` (~700 lines, `am-shaders serve`, started by game runs via
  runtime/shader_service.cpp). They duplicate: container mapping, linked-program translation,
  stale checks, by-source reuse, the DXC call, writing `.dxil`/`.src`, failures.tsv.
* They differ (pick one behaviour each when merging): serve writes through `.tmp` + rename, retries
  transient DXC errors, defers >1 MiB compiles when RAM is short, refuses dispatcher-form >1 MiB
  programs (precompile compiles them), records `guarded.txt` (precompile does not, so serve later
  recompiles looping programs precompile made), adds `-o3` to large keys, can use our own compiler
  (`AM_SHADERS_OURS`). Precompile dedupes jobs by source key and reports to core::Progress.
* Plan: one `ProgramCompiler` (map, translate, key, compile one, write) used by both; precompile =
  queue of wanted + stale, run to the end; serve = the same queue fed by wanted-first.txt, forever;
  the service's console shows the same core::Progress dashboard.

### The dark world (next)
Full-frame target dumps (`AMERICAS_DUMP_TARGETS=1`, every target, no limits;
`AMERICAS_TRACE_FRAMES=<frame>` adds a later frame): G-buffer full, shadow maps full, HDR light
target nearly black, everything after it dark. Earlier notes: textures that were not made read as
black (video memory full); the light passes draw (masks checked); use ring probes (`n & 15`, not
first-N) when probing shaders. Check the lighting pass's inputs that were not made. 
**Last run** (`logs\run-1201-2322-wqm-fix-dark.txt`, 12 min, `AMERICAS_DUMP_TARGETS=1`, after
the crash fix):
* No lost device. In the world about 1,750 pipelines were made in the game (888 compute, 395
  graphics, 467 mesh): **0 new, 0 failed**, all from the compile's cache. The shader service
  compiled nothing (the game waited for no program).
* Draws skipped for "no host pipeline": 2,383 mesh + 539 others by the world frame (frame 2137),
  only 30 before it. No pipeline failed, so these are pipelines still loading from the driver's
  cache as the world appears; check that the count stops growing over later frames (the run was
  stopped at the dump). Making them before the world shows (at load) would remove it.
* The `gpu: DispatchMesh(...)` lines in the console are only the first 8 mesh draws, logged on
  purpose (list.cpp), not errors.
* Targets (the world frame renders at 2560x1440): G-buffer full (07, 09, 12); spiky meshes still
  visible. **HDR light target 38 (RGBA16F): 23.9% of pixels lit, means ~0.0002**, and the same
  ~24% coverage in every target after it (52, 53, 56, 59): only some tiles get light. **Target 10
  (2560x1440 R16G16_FLOAT, #071c at 0x1051f10000) holds +-65504 everywhere** (yellow/black in the
  image): a lighting input with overflowed values is a first suspect; find what writes and reads
  it (the frame description lists each pass's targets). Target 58 (160x90 RGBA16F) means ~16
  (exposure/luminance?).

### Other open items
* The lanes form's pixel programs may spin in a helper-lane waterfall (`am_first_on`): changing it
  recompiles ~11,400 programs: ask first (or use the old-form pattern above).
* Mesh dispatches over 65,535 groups (split them); the spiky meshes; the lazy copies' GPU
  write-back; speed (async compute etc., `docs\research\vram-and-amd-features.md`).
* Masks-form pixel programs need SM 6.7 (`[WaveOpsIncludeHelperLanes]`).

### Research files (outside the repository)
`C:\Project Americas\research\amd-crashes\1201-shrink\` (shrunk repro, shrink/feature/cut scripts,
`wqm_variants.py`: tries s_wqm forms against AMD's driver) and `...\1202\` (the full 9299~c031
HLSL in old and new form, the c031 mesh DXIL). One pipeline against the driver:
`AM_PIPELINE_MS=<ms.dxil> AM_PIPELINE_PS=<ps.dxil> am_tests.exe d3d12x_mesh_pipeline_from_files`.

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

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
   `scripts\analyze-run.py` and offline data first; never start a run to check one small thing.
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
| Game run | `powershell -NoProfile -File scripts\run-game.ps1 -Name <what it tests> [-Minutes 15] [-MemoryMiB 32768] [-Set AMERICAS_X=1,AMERICAS_Y=2] [-Menus] [-StopWhen <regex> [-StopCount N]] [-StopAtStorage 130000]`: **ends itself** at N log lines matching the regex, or at that many storage requests (default 130,000: well into the world, the user's limit), whichever comes first (`scripts\stop-run-when.ps1`). Always pass `-StopWhen` with the line the run is for |
| Stop a run | `Stop-Process -Name americas` (its log is kept anyway) |
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=storage:95000[,AMERICAS_DEBUG_BUFFER=1]` (the first world frame after 95,000 storage requests; menus and fades are skipped); at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `reload <marker prefix>` (after installing a variant's DXIL in the cache), `count <text>` (occlusion + statistics per matching draw), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay), `debug` (debug-buffer slots), `set NAME=VALUE`, `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `quit`. src\runtime\d3d12x\replay.cpp |
| Pictures by numbers | `python -I scripts\picture-stats.py <bmp> [...]` (mean, colourfulness, grey/dark/bright shares; look at a picture only when numbers cannot answer); `run-game.ps1 -CaptureAtStorage 60000,95000` takes pictures at storage counts |
| Lab program variants | `python -I scripts\lab-variant.py <48-digit marker> list \| scale <f> \| const <v> \| misses <a-b> [skip] \| zero <k> \| set <a-b> <v> \| clamp <max> \| ftz \| ident3d [k] \| probe3d <k> [z] \| restore`: a pixel program translated, its HLSL changed (output scaled, constant or clamped with NaNs to 0; image reads the binding table lacks read 1 at chosen sites; one site's image made missing; image reads at chosen sites return v), compiled with the SDK's dxc and installed over the cache's DXIL; then lab `reload <8 digits>`, `frame`, `frame`, `shot`. **Always `restore` before the run ends** |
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
| `AMERICAS_TRACE_WAITS=<ms>` | the title's kernel waits over that long, who released them and what that thread waited for before (`wait:`) |
| `AMERICAS_WATCH_LUX=1` | the light-scale factor program's output, constants and input |
| `AMERICAS_WATCH_PIXEL=<text>` | for draws whose pipeline description holds the text (a program's two marker words, e.g. `03ff2773239608fd` for the light PS `ecfa80d5…`): the PS user SGPRs and, per 32-bit table among them, each V# and its buffer's first floats |
| `AMERICAS_PIPELINE_WAIT_MS` | how long a draw waits for its pipeline being made (default 3000; 0: skipped at once, as before) |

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

*As of 2026-12-02 ~09:15. **A compile may still be running** (`scripts\prebuild.ps1 -What used`,
started 09:05 in its own window; see step 0). No game runs; the shader service is stopped. All code
is committed and built (release); tests pass (144). Runs this session: 1202-0642, 0658 (stencil),
0713 (UI frame), 0720, 0730, 0736, 0747, 0757, 0806 (live, colours), 0814, 0823 (gameplay lab), 0836
(lab at 95k), 0852 (stopped: pipelines being built in-game, see step 0). Installed diagnostic
variants: none (every lab variant was restored; checked byte for byte).*

### Do this first: check the compile (user's request)
0. The legacy-multiply fix (below) changed the translation of most programs. To avoid a mass
   recompile, the old form is accepted as equivalent (TranslateInput `legacy_mul_plain_zero`,
   translate_cmd.cpp `older_form_matches`) and only the programs in
   `cache\shaders\dxil\rt6\current-form.txt` take today's form: the 180 deferred-light pixel
   programs (they wrote the NaNs). They were compiled into the cache at 08:50 (`am-shaders
   translate`; their earlier DXIL is in `logs\lab\legacy-mul-fix\before\`), but their pipelines were
   not built, so run 0852 built ~138 graphics pipelines in-game at 12-17 s each and skipped light
   draws meanwhile (the user: "why did we not compile this beforehand??"). The prebuild started
   09:05 (`-What used`: 499 pipelines, 1,477 programs; its log said "145 sources to compile, 1147
   there already"). **Check:** no `americas.exe --compile` left running (Task Manager), the end of
   `logs\compile.log` / `logs\compile-supervisor.log` (no failures; `cache\d3d12\prebuild-skip.txt`
   for AMD crashes), and that every program in current-form.txt has DXIL from today's form:
   `americas --compile used` again must say "0 sources to compile" for them (or run
   `scripts\prebuild.ps1 -What used` once more: it only compiles what is still stale). Then one
   lab run (`AMERICAS_REPLAY=storage:95000`) must log no "draws skipped, no host pipeline" and the
   light target (stats 0xdda540000) ~250 NaN texels, not ~11,600. **Rule (memory
   prebuild-after-recompile): after recompiling programs, prebuild before the next run.**

### Runs and the frame lab (user, 2026-12-02)
Few, short runs. GPU experiments in the frame lab (section 2). New this session:
* `AMERICAS_REPLAY=storage:<N>`: the lab freezes on the first world frame after N storage
  requests. **Use `storage:95000`** (the user: ~95,000 is in the world, past the opening credits).
  `world+10` landed in the credits under UI every time.
* The lab only takes frames that draw the world (the tiled lighting's tile draws, VS words
  `03fe3564417dfff7`); menus, fades and loading screens are let go (`AMERICAS_REPLAY_ANY=1`: any).
* `resume <n>`: the title runs n frames and the lab captures again. Small n only (the game does ~1
  frame/s: `resume 300` let it run 5 minutes, the user was rightly annoyed).
* `stats <texts>` (numbers per target, NaN/infinite/negative counts, 1x1 values), `watch` on
  compute programs too, `reload` now also remakes compute programs (they were made once per
  process: compute variants silently ran the original before).
* **Judge pictures by numbers, not by looking** (the user: images cost too many tokens):
  `scripts\picture-stats.py <bmp>` (mean, colourfulness ~30-60 for a normal picture, grey/dark %).
  Look at one only when the numbers cannot answer.
* The lab's frame is not fully still: the game's update thread moves the camera a little between
  replays; a variant that writes NaNs or 65,504s leaves them in the frame's history (take a fresh
  frame with `resume 5`). Replay the same frame and measure the original first.

### Where the game is
Boots, menus by script, world runs. **The picture has colour now** (lab, gameplay frame at 122k:
colourfulness 71) **with two stand-ins on**: `AMERICAS_GRADING` (identity colour-grading table,
on by default) and `AMERICAS_AMBIENT=constant:1` (a constant indirect light; pass it with `-Set`;
default is the old share mode). Still too dark (live run 0806: mean ~9 of 255 in an interior; lab
frames 22-75), the sun's direct light mostly missing, spiky meshes. No audio (PLAN.md 5.8, M5).

### Fixed this session (all in the commits of 2026-12-02 06:30-09:15)
* **The deferred lights read no stencil** (the dark world's main cause): our T#s for views used
  format 0 for DXGI formats without a console code, so a depth view and a stencil view of one
  D32S8 texture had the same T#, the binding table (keyed by T#) lost one, and the lights' stencil
  read (material class and flags) read 0. `view_format_code` (bindings.cpp): 256 + the DXGI format.
  The depth test was never wrong: summed over all light draws the samples passed are the screen
  (3,686,399 of 3,686,400 in run 0642); most rejections are by design (one draw per class a tile).
* **Textures read as zeros** (~13,900 reads a run): misses of our own T#s are now made from the
  format in their code (`texture_from_descriptor`); census in run 0836: only the "AMDV" pseudo-T#
  and a few BC textures missed once remain.
* **NaNs in the light** (~11,600 texels a frame, peaks 65,504): the legacy multiply's zero test now
  treats a denormal as zero (exponent bits), as RDNA 2 flushes it and the reference does (victory
  `emit/lower.rs` `legacy_mul`, upstream `704d25eddb`). Lab (run 0836, the 7 classes of the frame
  with this form): 246 NaN texels, peak 7.0. See step 0 for which programs have it so far.
* **Grey picture: the colour-grading table** (the tone map PS `1dd680d5…` takes every colour
  through a 64x64x64 R16G16B16A16F table at 0xde9410000, built each frame by compute `90d680d5…`,
  dispatch(4,4,64), its T# at byte 32 of the table at user SGPR s5). Every texel held 0.2031, so
  every picture was one grey-blue. Stand-in: right after the builder, the table is overwritten with
  the identity (list.cpp `record_grading_standin`, `AMERICAS_GRADING=game` turns it off). Proven in
  the lab: the builder's own output reaches the table (a variant writing red turns it red), and
  forcing its step constant (1/63, correct in title memory) changes nothing: something inside the
  ~4,000-line builder loses the per-texel variation. A register-hash probe (scratch `early.py`)
  showed the texels still differ at HLSL lines 700-980 and mostly not at 3800; between them the
  program takes data-dependent branches (curve segments), probes there run for only some texels.
  Also a census fix side effect: see "Other open items".
* Earlier this session (still true): 3D SW_4KB_S textures from title memory, the plane pass,
  pixel system VGPRs from `SPI_PS_INPUT_ADDR`.

### Do this next, in order
1. Step 0 (the compile), then a lab run at storage:95000 with `stats` and `picture-stats.py`.
2. **Brightness / the sun.** Light target means ~0.01-0.02, HDR scene ~0.003-0.017, log-luminance
   target (320x180 R16F at 0xde91a0000) ~-12.5. In class PS `195280d5…` forcing reads 9-50 to 0 or
   1 changed nothing, the last reads (51-54: the indirect terms) raised it 13x. The sun's constants
   are present (s9 table +128, CB at 0xf3bf960: direction -0.69 -0.47 0.55, intensities ~33,000).
   Next: which passes write 0xdda540000 / 0x106d360000 besides the class draws (frame summary;
   0xdda540000 is also a compute UAV `#b6a0`: tiled compute lighting?), and what writes
   0x109c450000 (2560x1440, one 32-bit channel, read at the pixel by the class PSs: a screen shadow
   mask? set to 0 it doubled the light). The ~120 other light draws (VS `03ff5729ab54591b`,
   `03fe35553d466c5b`) cover only a few tiles. Exposure 1x1 at 0xde826f000: (0.5 -1 -1 0) at 122k.
3. **The colour-grading builder's real bug** (then turn the stand-in off): bisect inside
   `90d680d5…` with the hash probe, keeping to code every texel runs; compare its constant table
   (s5+0 V#, 376 bytes: -1.69897 … 1.68787, 0.0028799 0.02 4.8 4.8; s5+64 V# at 0x31d3ff50: 1/63,
   3 records) with what its loads read; check the v_log/v_exp/v_rcp forms against the reference.
4. **The legacy-multiply refresh for the rest** (ask the user first: most programs use it; 5.9
   million v_mul_legacy_f32 in the survey). With current-form.txt and the older-form check, a
   `prebuild.ps1 -What used` recompiles only listed programs; listing more (or removing the older
   form) recompiles them.
5. Frame rate (world frames 0.8-4.3 s apart): texture uploads under the bindings lock on the
   submitting thread (move the filling to the idle `UploadWorkers`), `FramePacer::wait` 18 %, the
   present running held queues 7 %. The queue rewrite (`docs\research\vram-and-amd-features.md`).
6. Motion vectors (0x1051790000, R16G16F): -888.889, ±65,504, NaNs and infinities.
7. Spiky meshes; the "AMDV" pseudo-T# (find which program reads a T# from 0x56444d4100's memory).

### Other open items
* The census fix made our own T# codes visible to `texture_from_descriptor`: a T# of a GPU-written
  3D volume in a castable format is now bound to the GPU's texture (add_texture); watch the census.
* Lanes-form helper-lane waterfall (`am_first_on`): ~11,400 recompiles: ask first.
* Mesh dispatches over 65,535 groups; lazy copies' write-back; masks-form PS need SM 6.7.
* User's list (open): merge the shader service into the compile code ("one compiler"); count the
  ~8 GiB of video memory not counted live; build for this PC first; no mass recompiles.

**Installed diagnostic variants:** none. **current-form.txt** holds 200 programs (20 from before,
180 light PSs added 2026-12-02).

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
* **The binding table keys images by their whole T#**, and we write the T#s of the title's views
  ourselves: two different views must never get the same words (a depth view and a stencil view
  with format 0 did, and the world was unlit for days). A shader's read of a missing image or
  sampler reads 0, silently: test with `lab-variant.py misses` before theorising.
* **Tiled deferred lighting rejects most samples by design** (each tile drawn once per class,
  depth "equal" picks the class): judge it by the samples passed summed over all its draws.

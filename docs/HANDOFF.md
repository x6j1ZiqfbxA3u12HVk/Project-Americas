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
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=world+10[,AMERICAS_DEBUG_BUFFER=1]`; at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `reload <marker prefix>` (after installing a variant's DXIL in the cache), `count <text>` (occlusion + statistics per matching draw), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay), `debug` (debug-buffer slots), `set NAME=VALUE`, `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `quit`. src\runtime\d3d12x\replay.cpp |
| Lab program variants | `python -I scripts\lab-variant.py <48-digit marker> list \| scale <f> \| const <v> \| misses <a-b> [skip] \| zero <k> \| set <a-b> <v> \| clamp <max> \| restore`: a pixel program translated, its HLSL changed (output scaled, constant or clamped with NaNs to 0; image reads the binding table lacks read 1 at chosen sites; one site's image made missing; image reads at chosen sites return v), compiled with the SDK's dxc and installed over the cache's DXIL; then lab `reload <8 digits>`, `frame`, `frame`, `shot`. **Always `restore` before the run ends** |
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

*As of 2026-12-02 ~07:45. Nothing runs (game and shader service stopped). All code is committed and
built (release); tests pass (144). Runs this session: 1202-0642 (lab-light-scale), 0658
(lab-stencil-view), 0713 (lab-colour: captured a UI frame, flat grey with black bars, ended), 0720
(lab-colour-2). Installed diagnostic variants: none (every lab variant was restored; the
originals of `ecfa80d5…`, `195280d5…`, `31dd80d5…` checked byte for byte against the cache).*

### Runs: few and short (user, 2026-12-02, angry: "the majority of time")
Every run ends itself (`-StopWhen` / `-StopAtStorage 130000`, section 2). **GPU experiments go
through the frame lab** (section 2): one run to the world (~5 min), then each experiment is a lab
command; program experiments with `scripts\lab-variant.py` (section 2). Lab limits: C++ changes need
a new run; switches read once at start keep their value; the frame's own history carries over
between replays (the exposure adapts: the picture's mean went 24 -> 33 over replays of one frame,
run 0658); **replays are not fully deterministic**: in run 0658 the camera view changed between
replays (shots `nostencil`, `fixed2`, `fixed-10` show three views), so A/B comparisons need shots
taken back to back and checked by eye. **A variant that writes NaNs or huge values poisons the
frame's history**: in run 0720 the light target's NaN count went 6,600 -> 400,000 after `set 52`
and 65,504s stayed after `set 7-8`, with the original program back; take a fresh frame with
`resume 5` after such a variant and measure the original again first (`stats`). `count` showed "VS runs 0" for light classes absent from
that frame (their indirect count is 0). Run 1202-0514 crashed at 9 min (the game's fixed pool at
0x148fe1078 full, assert at game+0x1fa88e4): not looked into.

### Where the game is
Boots, menus by script, world loads and runs without losing the GPU. **The direct light now
reaches the surfaces** (fixed this session, below), but the picture is still dark and colourless:
grey-blue fog and sky over grey shapes (`logs\lab\fixed-10-small.png`). **No audio** (hle\audio.cpp
has no XMA decoder, SHAPE mixer or WASAPI output yet: PLAN.md 5.8, M5).

### Fixed this session: the deferred lights read no stencil (the dark world's main cause)
* **The depth test was never the problem.** Last session's "99.6 % of the light passes' samples fail
  depth equal" was a misreading: the tiled lighting draws every tile once per material class it
  holds, and depth "equal" against the class plane keeps that class's pixels only. Summed over all
  60 light draws, the samples passed are the screen: 3,686,399 of 2560x1440 = 3,686,400 in run
  0642 (each pixel once), 2,468,079 (67 %, the rest sky) in 0658. The plane pass is right.
* **Found with lab variants (run 0642):** the two big light classes' pixel programs
  (`195280d5834fff0338b825ca6e2080d567fdff0300df98d5` = words `03ff4f83ca25b838`,
  `31dd80d5406bff037f1a52bb5c3780d5653fff037b22c74e` = `03ff6b40bb521a7f`): light x1000 raised the
  picture's mean 0.4 -> 8; "image reads the table lacks read 1" did the same; bisected over the 61
  image reads (`lab-variant.py misses`), only site 2 mattered: `am_load_2d` of the T# at table
  s8+1728 taking `.y`, the stencil of the D32S8 depth at 0x128c00000 (resource format 19). The
  reference says the same of these views: the lighting takes each pixel's material class and its
  "inside a room" bit from the stencil plane (victory `crates\victory-gpu\src\descriptor\host.rs`,
  the "shader view of a depth-stencil texture" note).
* **Cause:** we write the T#s of the title's views ourselves (bindings.cpp `bind_texture_view`) and
  the binding table keys images by the whole T#. `image_format` had no code for
  R32_FLOAT_X8X24_TYPELESS (21) or X32_TYPELESS_G8X24_UINT (22), so the depth view and the stencil
  view of one texture got the same T# (format 0), and one of them was lost: the stencil read got 0.
  **Fix:** `view_format_code` (bindings.cpp): formats without a console code get 256 + the DXGI
  format (the field has 9 bits; `texture_from_descriptor` never takes these). Run 0658 logs both
  views bound to the depth texture ("view 21" and "view 22"); the HDR light target 0xdda540000
  went from mean ~0.000-0.002 (all earlier runs) to 0.0127 0.0079 0.0023 with surfaces lit
  (`logs\lab\fixed-small.png`). Test `d3d12x_view_format_codes_distinct`. No recompile.
* The light PS's inputs, read in run 0642 (lab `watch 03ff2773239608fd` and a read of the frozen
  process's memory): its output is scaled by dword 1 of the buffer at table s8+672 = the lux
  factor's output `1 1 8 0.125` (factor 1, so no darkening there); its constant buffer (V# at
  s9+128) is at 0xf3bf960: screen size 2560 1440, sun direction (-0.69 -0.47 0.55), values like
  33,321 / 13,204 / 4,220 (sun intensities). The pixel probe skipped V#s under 0x10000000; it now
  takes any over 0x10000 and logs one line per V# (a log line holds 2,048 characters).

### Do this next, in order
1. **The colourless picture (user: "still not a single trace of colour").** Measured in run 0720
   (`stats 0x`, world frame 2001, a road): the HDR scene (2560x1440 f10 at 0x106d360000) mean
   0.0006 0.0007 0.0008; the light target (0xdda540000) mean ~0.0008 with 1,600-6,600 NaN texels
   and a few hot ones (peak 637-956); the log-luminance target (320x180 R16F at 0xde91a0000) mean
   -12.5 (2^-12.5); the final picture (R10G10B10A2 at 0x10995e0000) 0.11 0.11 0.13, flat (peaks
   0.21): fog/sky colour over a nearly unlit scene. 1x1 R32G32B32A32 at 0xde826f000 (exposure's):
   (1.84 0.88 0.80 0) in run 0720 and (46.3 5.53 5.53 0) in 0713 (46.3 = 2^5.53). Other NaN
   writers: motion vectors (0x1051790000: 42,592 NaN, 11,151 infinite) and a 160x90 f10 at
   0x1061f90000 (153 NaN, 12,197 negative).
   **Bisected in the big class PS `195280d5…`** (`lab-variant.py set`, measured with
   `stats 0xdda540000`; baseline 0.0008, stable over 3 replays): forcing image reads 9-14, 15-31
   or 36-50 to 1 or to 0 changed nothing; **sites 51-54 to 1 raised the light 13x** (0.0108): the
   last reads, the ambient/indirect terms (T#s at s8+4224: 256x256 R16G16B16A16F at 0xddcea0000;
   s8+1824 / s8+4032: the 2560x1440 screen-probe light images at 0xe22200000 / 0xe1cdd1000, the
   ones the ambient stand-in raises; s8+4288: 2560x1440 R10G10B10A2 at 0x1036740000). So the
   class PS's light is mostly its indirect part, and no single read in 9-50 gates a sun term.
   Not yet settled (results after `set 52` were poisoned, see the lab notes): site 5 (s8+3968,
   2560x1440 one 32-bit channel at 0x109c450000, read at the pixel: a screen shadow mask?) to 0
   doubled the light in a fresh frame (0.0002 -> 0.0004), to 1 did nothing. **Next:** (a) find where
   the sun is added: which passes write 0xdda540000 or 0x106d360000 besides the 60 class draws
   (the frame summary of a world frame; a `count` on a full-screen pass), and what writes
   0x109c450000; (b) the NaN writers (clamp variants: `lab-variant.py clamp`, then `resume 5`);
   (c) the fog/air share (`CS_AccumulateLocalLightInscatteringVolume`; the reference's notes: no
   rays, the probes give the sky's light everywhere, "a brown veil"); (d) the exposure (the
   reference measured a fixed -5.5: victory `crates\victory-gpu\src\lightprobe.rs`). Then the
   indirect stand-in (`AMERICAS_AMBIENT`, list.cpp `record_ambient`; the reference's finer one:
   `crates\victory-gpu\src\ambient.rs`; user's choice: a finer stand-in, not the console's
   structure builder).
2. **The frame rate (world frames 0.8-4.3 s apart).** The game's main threads wait at
   `game+0x56a0d` on a game lock (counter + semaphore pool: acquire `game+0x6180`, release
   `game+0x6380`) whose holder is in our layer ~1 s (`AMERICAS_TRACE_WAITS=200`,
   `scripts\analyze-run.py <log> --sections threads --full`): texture uploads 4.8 s of 42 s traced
   (filling upload buffers 2.6 s) under the bindings lock on the submitting thread. **Next:** fill
   the upload buffers on the `UploadWorkers` (7 threads, idle 98 %) without the bindings lock (pick
   under it, copy without it, record under it). Also `FramePacer::wait` (frame.cpp) 18 % of the
   render thread (read the SDK page on WaitFrameEventX/ScheduleFrameEventX first); the present
   running held queues 7 %; `bind_texture_view` waiting for the bindings lock 11 %. The game's
   update thread polls `WaitForSingleObject(h, 0)` + `Sleep(1)` (`game+0x23cf716`). Still open: the
   queue rewrite (`docs\research\vram-and-amd-features.md` item 2, phases A-E).
3. **Motion vectors** (target at 0x1051790000/0x1051f10000, R16G16F): one constant (-888.889) or
   +-65504 overflow. Find the writer among the G-buffer pipelines with 6 targets.
4. **Other formats without a console code** now get distinct T#s too (any view of the same memory
   in two such formats used to collide): watch the census (`textures shaders read but we never
   made`) for new misses. Its constant entry "buffer 1x1 at 0x56444d4100" (T# words start
   0x56444d41, "AMDV" in ASCII) is not a T#: find which program reads a T# from that memory.
5. Pipelines made while the game runs: a draw now waits up to `AMERICAS_PIPELINE_WAIT_MS` (3000)
   for its queued pipeline ("a draw waited N ms for its pipeline"): not yet seen in a run log.
6. The compile's own list of what is built (user): record the state variants written to the
   library, count only the others as work, build them first. The rest of the 4,389 programs the
   position fix changed: a full `prebuild.ps1` when the user is away (ask first: large).

### The ambient stand-in (first version, on by default)
`AMERICAS_AMBIENT=<share>` (unset: 1; 0: off), list.cpp `record_ambient`: after the screen probes'
resolve (`CS_ScreenProbes_TemporalResolve_*`, six markers in `ambient_after`), the diffuse light it
wrote (R9G9B9E5 in an R32_UINT image, descriptor at dword 176 of root parameter 1's table) is raised
to `share` times the mean of its lit texels (log line `ambient stand-in: lit texels' mean` every 64
passes). Judge it again now that the direct light arrives.

### Earlier facts still true
* The pixel system VGPRs (position, front face, coverage) are filled from `SPI_PS_INPUT_ADDR`
  (translate.cpp `ps_system_vgprs`; the reference: VIctory-7900XTX `crates\victory-shader\src\io.rs`).
* 3D textures in SW_4KB_S from title memory are made, laid out thick as addrlib's SW_4K_S3.
* The light-scale factor of `ComputeLuxCompressionInfo` (compute `ff6780d5b7fdfe03…`) is
  `s1 + (s0 - s1) * sqrt(saturate((lum - s2) / (s3 - s2)))`; constants high 256, low 1, floor 0.1,
  ceiling 300; it was 1 while the scene was unlit.
* Ruled out for the dark world: the ray instruction (answers "no hit", lit), skipped dispatches
  (only the structure builder's), shadow maps (drawn), jaxe's R9G9B9E5 black-light trap (ours
  aliases them).
* Video memory in the world: dedicated 12.8 of 16 GB, shared ~5-6 of 8 GB (Task Manager); measure
  with the `memory:` line and PIX/GPUView before blaming it.

### The compile (`scripts\prebuild.ps1` = `americas --compile [all | used]`)
* Supervisor + worker (runtime/compile.cpp); shaders, compute, graphics, mesh in one slot pool;
  started through `conhost.exe`; the board redraws once a second; pipelines sharing programs with
  one being built are set aside (`kBusy`) so all 8 threads work. Worker exit codes 4 (AMD crash
  caught) and 5 (current-form.txt grew). `--compile used` takes `cache\d3d12\used.txt` (written each
  run: `pipeline <recipe>` / `compute <marker>`, first-use order). Display bug: "16 of 8 threads".
* The in-game line "pipelines being made: ... (N from the library, K compiled now, F failed)"
  (core/progress.cpp).

### What the user asked for, in order (open)
1. ~~Fix every compile failure~~ done 2026-12-02.
2. **Dark screen: the world shows, too dark and colourless** (step 1 above; the main cause fixed).
3. ~~Compile only what a test uses~~ done.
4. Merge the shader service (`am-shaders serve`) into the compile code ("one compiler for
   everything"): both in `src\tools\am-shaders\translate_cmd.cpp` (`precompile` ~400 lines, `serve`
   ~700) with duplicated mapping, linked programs, stale checks, DXC and failures.tsv; serve writes
   via `.tmp` + rename, retries transient DXC errors, defers >1 MiB compiles when RAM is short,
   records `guarded.txt`; **demand mode compiles only missing programs, not stale ones**. Plan: one
   `ProgramCompiler` for both.
5. Video memory: count the ~8 GiB not yet counted live, then free what should not stay.
6. Rule: **build for this PC first** (i7-7700K, RX 9060 XT RDNA4, 16 GB, no ReBAR).
7. Rule: **a fix must not recompile programs that were not failing; ask before any large
   recompile** (memory `no-mass-recompiles`).

### Other open items
* Lanes-form helper-lane waterfall (`am_first_on`): ~11,400 recompiles: ask first.
* Mesh dispatches over 65,535 groups; spiky meshes; lazy copies' write-back; speed.
* Masks-form pixel programs need SM 6.7 (`[WaveOpsIncludeHelperLanes]`).
* Stale backup `dxil\rt6\235180d5...orig.dxil` (11-30) next to its real program: harmless.
* Research files outside the repository: `C:\Project Americas\research\amd-crashes\`.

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
* **The binding table keys images by their whole T#**, and we write the T#s of the title's views
  ourselves: two different views must never get the same words (a depth view and a stencil view
  with format 0 did, and the world was unlit for days). A shader's read of a missing image or
  sampler reads 0, silently: test with `lab-variant.py misses` before theorising.
* **Tiled deferred lighting rejects most samples by design** (each tile drawn once per class,
  depth "equal" picks the class): judge it by the samples passed summed over all its draws.

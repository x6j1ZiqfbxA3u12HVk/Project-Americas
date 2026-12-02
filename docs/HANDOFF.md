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
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=world+10[,AMERICAS_DEBUG_BUFFER=1]`; at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `reload <marker prefix>` (after installing a variant's DXIL in the cache), `count <text>` (occlusion + statistics per matching draw), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay), `debug` (debug-buffer slots), `set NAME=VALUE`, `resume`, `quit`. src\runtime\d3d12x\replay.cpp |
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

*As of 2026-12-02 ~06:30. Nothing runs (the shader service stopped). All code is committed and
built (release); tests pass (143). Runs this session: 1202-0416 (wait-chain), 0426
(live-hash-unlocked), 0435 (lux-factor-page), 0446, 0459, 0514, 0527 (lighting probes), 0554, 0603, 0613, 0620 (frame lab). Installed diagnostic variants: none (the light PS variant was restored).*

### Runs: few and short (user, 2026-12-02, angry: "the majority of time")
Every run ends itself (`-StopWhen` / `-StopAtStorage 130000`, section 2). **GPU experiments go
through the frame lab** (section 2): one run to the world, then each experiment is a lab command
(a replay of the world frame takes ~1.4 s: 1,398 ms of it our CPU translation, 30 ms the GPU;
run 1202-0554: 230 lists, 50,562 commands, the replayed picture is the world's). Built inside the
process, not to disk as the references' recorders (`ref\jaxe-main\docs\replay.md`): it needs no
copy of the GPU's memory. Limits: C++ changes still need a new run; switches read once at start
keep their value; the frame's own history (temporal targets) carries over between replays; the
memory-value waits between its lists are not held. The translation time (1.4 s for one frame's
lists, the GPU 30 ms) is also the frame rate's CPU side: measure it here.
Run 1202-0514 crashed at 9 min: the game's fixed pool at 0x148fe1078 full (assert at
game+0x1fa88e4, then a null read at game+0x5290e15); not seen before. Probably something the game
frees once the GPU is past it, piling up at ~1 fps; not looked into.

### Pipelines made while the game runs (user: "should have been compiled beforehand")
* The in-game line said "compiling: compute pipelines 1013 of 1014 (0 new)": those came from the
  pipeline library (no compile). It now reads "pipelines being made: ... (N from the library, K
  compiled now, F failed)" (core/progress.cpp).
* Variants not in the library (new state combinations: 2 mesh pipelines in run 0527) are compiled
  then; their draws were skipped meanwhile ("mesh draws skipped ... being made"). Now a draw waits
  for its queued pipeline up to `AMERICAS_PIPELINE_WAIT_MS` (3000 ms; pipeline.cpp host_pipeline,
  `made_signal`), logged "a draw waited N ms for its pipeline". Not tested in a run yet. Compiled
  variants are kept in the library, so the next run loads them.

### Where the game is
Boots, menus by script, world loads and runs without losing the GPU. The world shows, very dark
and flat (`logs\first-world-picture-1202-0135.png`). **No audio**: not the frame rate. The audio
hardware layer (hle\audio.cpp, AcpHal/XApu/XDsp) acknowledges commands but has no XMA decoder,
SHAPE mixer or WASAPI output yet (PLAN.md 5.8, milestone M5): every voice is silent.

### Do this next, in order
0. **The frame rate (world frames 0.8-4.3 s apart; were 2.5-4.2 s).** Found with the new wait
   chains (`AMERICAS_TRACE_WAITS=200`, hle\wait_trace.cpp: who released what a wait waited for,
   and what that thread waited for before, three links): the game's main threads (render thread
   and two others) wait at `game+0x56a0d` on **a game lock**: a counter + a pool of semaphores
   (`game+0x6180` acquire, `game+0x6380` release, the wait loop `game+0x569f0`, semaphores made at
   `game+0x166245a`). Its holder keeps it ~1 s ("waited 93 ms at game+0x56a0d, ending 1016 ms
   before the release"); the CPU and GPU are idle otherwise. While holding it, the holders are in
   **our layer** (run 0426, `scripts\analyze-run.py <log> --sections threads --full`):
   * the submissions' upkeep: 10.6 s of 42 s traced (run 0426; 4.8 of 34 s in 0416, the world's
     streaming varies): texture uploads 4.8 s (filling upload buffers 2.6 s), the table 0.54 s,
     misses 0.4 s, all under the bindings lock and on the submitting (title's) thread. **Next:**
     fill the upload buffers on the `UploadWorkers` (7 threads, idle 98 %) and without the
     bindings lock (pick under it, copy without it, record under it, as the live hash now does).
   * `FramePacer::wait` (frame.cpp) 18 % of the render thread: WaitFrameEventX for several event
     types a frame, each waiting up to one 33 ms interval. Check the SDK page on
     WaitFrameEventX/ScheduleFrameEventX (offsets) before changing it.
   * the present running what queues hold (`run_held_queues_for_present`) 7 %.
   * view creation waiting for the bindings lock (`bind_texture_view`): 28 % of a render thread in
     0416, 11 % in 0426 after the live-texture hashing left the lock (committed).
   * Also the game's update thread polls an event with `WaitForSingleObject(h, 0)` + `Sleep(1)`
     (`game+0x23cf716`, the handle at 0x14a210cf8): the game's own frame handshake.
   Fixed this session: the value writer takes each submission's writes under the submission order
   lock (writes could land out of order across threads); the bindings' live hash off the lock.
   Still open from before: the queue rewrite (research `docs\research\vram-and-amd-features.md`
   item 2, phases A-E): console queues on host queues, signals and memory-value writes done by the
   GPU in list order, waits on the GPU. The in-game "compiling: compute pipelines N of M (0 new)"
   line counts pipelines made from the library, not compiles: rename it.
1. **The dark picture.** Checked and ruled out this session: the light-scale factor of
   `ComputeLuxCompressionInfo_5b8554dd` (compute `ff6780d5b7fdfe03...`, container `71d4ef03...`;
   the Smooth form is container `0b9cab88...`) is written by the GPU straight into title memory the
   CPU shares (not a lazy-pool copy, so no CPU write re-uploads over it): run 0435,
   `AMERICAS_WATCH_LUX=1`. The program: `factor = s1 + (s0 - s1) * sqrt(saturate((lum - s2) /
   (s3 - s2)))` from the luminance image's texel (0,0), with its constants at byte 64 of a table;
   it stores factor, 1/factor, s10, 1/s10 (V# at byte 96 of its table at user dword s5). **Our
   values: factor 16 at the first frame, then 1 every frame.** Its constants (run 0446, the same
   switch): high 256, low 1, luminance floor 0.1, ceiling 300, last 8; its input is a 5x1
   R32G32B32A32 host texture at 0xde82bc000. So factor 1 = the scene's measured luminance is at or
   under 0.1, the bottom of the game's own range (daylight would be tens to hundreds). **The factor
   is a symptom, not the cause: the game measures an almost unlit scene.** Factor 1 is no
   compression; it darkens nothing.
   **The real lead: the direct light (the sun and lamps) is ~1000x too weak.** Run 0426's world
   frame dump: the HDR light target (f10, 0xdda540000) mean 0.0005, peak 0.016; the tone-mapped
   output a flat ~0.13 everywhere (sky and fog only: the user's screenshot shows silhouettes on a
   grey sky). The shadow maps (1024/2048 D16 at 0xe30.../0xe33...) do get content. A better
   ambient stand-in cannot fix this (it scales with the frame's own light). Next: follow the sun
   term through the deferred light pass (the plane pass and per-tile light PS `ecfa80d5...`, the
   light classes): its constants (sun colour/intensity in a constant buffer the CPU writes), the
   shadow lookup's result, and what it adds to 0xdda540000. Compare with the reference's notes on
   the light passes before guessing. Later: the ray-traced indirect light (structure builder off,
   `AMERICAS_BVH_BUILDER`); the reference's stand-in is `crates\victory-gpu\src\ambient.rs` (it
   reads `CS_CacheScreenSpaceRadiance`, compute `a7f080d58395...`, which our runs never dispatch:
   find why); ours (`AMERICAS_AMBIENT`) is a flat first version. User's choice (2026-12-02): a
   finer stand-in, not the console's builder, once the direct light is right.
   **Compared with the references (2026-12-02, user's request):** xcl-main (generic layer, no
   title-specific lighting code; its GPU reads title memory directly, `gpu/uma.rs`), victory
   (`ref\RAZDA4A-XEN-source\...`) and jaxe-main (same upstream as victory). Ruled out here: the
   ray instruction (ours answers "no hit", lit), skipped dispatches (only the structure builder's),
   shadow maps (drawn), the light-scale factor (above), and jaxe's black-light trap (R9G9B9E5
   views of the R32_UINT textures the lighting's compute writes, filled from unwritten title
   memory: jaxe `crates\jaxe-gpu\src\resource.rs` `alias_of`; ours aliases them, and our check
   "a texture from title memory over GPU texture" logs none). **Census of textures shaders read
   but we never made** (run 1202-0459, bindings.cpp `report_not_made`, every 5 s): no arrays or
   cubes; **four 3D volumes from title memory**: 33x33x33 R16G16B16A16_FLOAT at 0xbc5799000
   (read ~1,000 times / 5 s: a sky/cloud table or the colour-grading volume), 32^3 R8 (6 mips),
   32^3 R10G10B10A2, 128^3 BC5 (8 mips); all mode 5 (4 KiB S). **Done (run 1202-0514):** 3D
   textures in SW_4KB_S from title memory are made, laid out thick as addrlib's SW_4K_S3
   (`tools\downloads\addrlib-gfx10`: gfx10addrlib.cpp uses S3 for a 3D SW_4KB_S; the patterns
   NIBBLE01 29-33 / NIBBLE2 131-135; layout.cpp `texture_layout_thick`, bindings.cpp
   `offset_4k_s3`, CPU upload path); mips in the thick mip tail are left out (reads clamp to the
   smallest made). The census then shows no 3D misses. **The picture did not change** (HDR light
   mean 0.0002-0.0005): not the cause. Still missed: ~30 2D BC1/BC7 T#s once or twice each.
   **The light PS's inputs (run 1202-0527, `AMERICAS_WATCH_PIXEL=03ff2773239608fd`):** two 32-bit
   tables (user s8, and s9 which the program moves to s10 and zeroes s9). Table s8 holds V#s of
   structured buffers: +288 130 lights x 324 bytes (colours like 0.149 0.304 0.420, 0.369 0.528
   0.633), +256 1 x 20 (0.05, 8465.65: near and far), +32 64 x 64 (0.02 0.012 0.007 0.25 ...),
   +160 895,654 x 48 (unit vectors), +96 and +192 NaNs (memory not written yet or not floats).
   Table s9 was not dumped (its read failed): **next, the V# at s9+128 (the program's constant
   buffer, `s_load_dwordx4 s[80:83]` from s[10:11]+128) and its floats**: the sun's colour and
   intensity should be there. Check the probe reads 256 bytes there.
   **ROOT CAUSE FOUND (frame lab, run 1202-0620): the light passes' depth test "equal" fails for
   ~99.6 % of their pixels.** Lab `count 03fe3564417dfff7` (ordered replay): every light draw runs
   its 720 vertices (the game's own frames agree: AMERICAS_INDIRECT_TRACE, all "720 1 0, count
   1"), classes with tiles rasterize them and run the PS ~600,000 times, but only ~2,000 samples
   pass (e.g. 671,744 PS runs, 2,592 samples). `depth-always 03fe3564417dfff7` makes every PS
   run pass and light lands on the surfaces (picture mean 24 -> 38; logs\lab\base-vs-always.png).
   Clue for why: the light passes' depth (D16S8, host D24_UNORM_S8_UINT) holds 1.0 on 91 % of
   pixels and 0 on 9 % in a lab dump, not the plane values class x 0x37800080 (all tiny): the plane
   pass (list.cpp record_plane_pass, run at each SetRenderTargets that binds a depth with a twin)
   is overwritten after it (a depth clear between the bind and the draws?), writes nothing, or
   runs before the twin is written. **Next:** list the light list's commands between its
   SetRenderTargets and the light draws (clears, waits; the frame summary of a world frame, or a
   lab probe), and move the plane pass to just before the first draw that tests the depth after
   any clear/wait (or redo it after a depth clear). victory does the same pass
   (`crates\victory-gpu\src\host.rs` PLANE_STEPS) with D24 and says the floats match: rounding is
   not the first suspect. Then check in the lab: `count` (samples ~= PS runs) and `shot`.
   The earlier unordered replays gave "VS runs 0" for most light draws: an artifact, fixed (the
   lab now submits parts in the frame's order).
   **Frame lab session (run 1202-0603):** the light PS `ecfa80d5…`
   replaced by a variant writing a constant 50 to its light output (then also never discarding)
   changed **nothing** in the picture (mean difference 0.01 of 255): its pixels never reach the
   frame. Its maths and constants are therefore not (yet) the cause. Not decided: (a) no fragments
   at all for the light pipelines (depth "equal" against the plane pass, the stencil, the tile
   rectangles of the VSs 7c7580d5 = words `03fe3564417dfff7`, and the two others `03ff5729ab54591b`,
   `03fe35553d466c5b`), or (b) this PS covers a class with no pixels in that frame (254 pipelines
   draw with the HDR f10 target bound; each light class has its own PS). In the same replay's
   dump the main 2560x1440 depth (f20 at 0x128c00000) was 0 everywhere at the frame's end, the
   D16S8 class twin (f118) 91 % set. **Next lab run (needs C++ first):** per-draw pixel counts for
   the light pipelines in a replay (pipeline statistics, world_frame_recording() true during
   lab replays), a lab override "depth-always <text>" (pipelines whose description holds the text
   rebuilt with DepthFunc ALWAYS: light appears = the depth-equal test is what fails), and the
   pixel probe reading tables through the GPU's page mappings (gpu_bytes_at: the light PS's
   second table, at s9, is not readable by the CPU at its address: GPU-only pool mapping). Probe
   variants: translate with `am-shaders translate <marker> --raw <dir>`, edit the HLSL, compile
   with the Windows SDK's dxc (`-E main -T ps_6_6 -HV 2021 -O3`), back up the cache's .dxil,
   copy the variant over it, lab `reload <marker>`, `frame` twice (the first replay compiles it),
   then restore the original and `reload` again.
   **The world's colourless picture (user):** surfaces show no colour because no light reaches
   them; what shows is the grey-blue fog/sky (output mean 0.14 0.14 0.155) and black silhouettes. The upstream translator fixes victory lists
   (`docs\upstream-sync-analysis.md`: v_med3 with -0 and denormals, cube-face coordinates and
   v_mul_legacy_f32 flushing denormals, 64-bit compares on AMD, a loop to a no-output end is not a
   discard) are worth checking against ours, though none explains a uniform 1000x.
   **Video memory:** Task Manager in the world: dedicated 12.8 of 16 GB, shared ~5-6 of 8 GB, the
   3D engine ~0 %, a copy engine 13 %: over the budget the OS pages allocations between video and
   system memory (copy engine traffic, submissions waiting on residency). Measure with
   the `memory:` log line and PIX/GPUView before blaming it.
2. **Motion vectors** (target at 0x1051f10000, R16G16F): one constant everywhere (-888.889). Find
   the writer among the G-buffer pipelines with 6 targets (`f29 f28 f28 f28 f34 f28`).
3. Light passes checked and right: classification into the D16S8 depth twin, the plane pass,
   viewports, depth "equal", the per-tile rectangles (`7c7580d5…`).
4. The compile's own list of what is built (user): record the state variants written to the
   library, count only the others as work, build them first.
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

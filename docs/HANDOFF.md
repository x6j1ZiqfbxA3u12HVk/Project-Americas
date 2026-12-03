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
| Game run | `powershell -NoProfile -File scripts\run-game.ps1 -Name <what it tests> [-Minutes 15] [-MemoryMiB N (default: the commit Windows has free at start)] [-Set AMERICAS_X=1,AMERICAS_Y=2] [-Start \| -Menus] [-StopWhen <regex> [-StopCount N]] [-StopAtStorage 130000]`: **ends itself** at N log lines matching the regex, or at that many storage requests (default 130,000: well into the world, the user's limit), whichever comes first (`scripts\stop-run-when.ps1`). Always pass `-StopWhen` with the line the run is for. **Use `-Start`** (user, 2026-12-03): the game has a save, so the run presses A (Enter) until the intro video draws, then every 3 s until the world loads (35,000 storage requests; dialogs such as "error loading" take another press), then nothing. `-Menus`: no press at all; neither: the old menu script |
| Stop a run | `Stop-Process -Name americas` (its log is kept anyway) |
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=storage:95000[,AMERICAS_DEBUG_BUFFER=1]` (the first world frame after 95,000 storage requests; menus and fades are skipped); at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `reload <marker prefix>` (after installing a variant's DXIL in the cache), `count <text>` (occlusion + statistics per matching draw), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay), `debug` (debug-buffer slots), `set NAME=VALUE`, `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `quit`. src\runtime\d3d12x\replay.cpp |
| Pictures by numbers | `python -I scripts\picture-stats.py <bmp> [...]` (mean, colourfulness, grey/dark/bright shares; look at a picture only when numbers cannot answer); `run-game.ps1 -CaptureAtStorage 60000,95000` takes pictures at storage counts |
| Lab program variants | `python -I scripts\lab-variant.py <48-digit marker> list \| scale <f> \| const <v> \| misses <a-b> [skip] \| zero <k> \| set <a-b> <v> \| clamp <max> \| ftz \| ident3d [k] \| probe3d <k> [z] \| spinprobe [limit] \| current \| plainzero \| uniformwin \| restore` (compute programs too): a pixel program translated, its HLSL changed (output scaled, constant or clamped with NaNs to 0; image reads the binding table lacks read 1 at chosen sites; one site's image made missing; image reads at chosen sites return v), compiled with the SDK's dxc and installed over the cache's DXIL; then lab `reload <8 digits>`, `frame`, `frame`, `shot`. **Always `restore` before the run ends** |
| Shader service | A game run starts it in demand mode itself (only what the game asks for); do not start it by hand otherwise. By hand: `powershell -NoProfile -File scripts\shader-service.ps1` (demand mode) / `-Stop` / `-Status`; `-Everything` (the backlog: thousands of programs the game never asked for) **only when the user asks** (2026-12-03: compile only what is needed, the prebuilt `used` set) |
| Compile everything | `powershell -NoProfile -File scripts\prebuild.ps1` (`americas --compile`: shaders, compute, graphics and mesh pipelines in one program, live view; `-What all`: every program) |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` |
| Read a run log (seconds) | `python -I scripts\analyze-run.py <log> [more logs] [--from-frame 2100] [--sections threads,queues,timeline,pipelines,device,targets] [--full]`: threads (`sample:`, named, grouped by wait and lock), unmet waits and their writer chains, the `trace:` queue timeline, skipped draws and `gpu timing:`, DRED, target dumps; names need the map of the build that ran (`<log>.map` beside the log wins; it warns when the map does not match) |
| One program's HLSL/DXIL | `C:\Project Americas\build\release\bin\am-shaders.exe translate <48-digit marker> --raw <dir>` |
| Disassemble a program | `am-shaders.exe disasm <marker or container prefix> --raw <dir>` |

**Game runs** (`scripts\run-game.ps1`): a console window of its own (the user watches it), the
menu script to the world (`scripts-run\to-world.txt`), DRED on, a commit cap of what Windows has free to commit at start (the PC's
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
prebuild), the bindings (T#/S# to heap views; `bindings_internal.h` lists the parts:
`bindings.cpp` the table, samplers, misses and upkeep, `texture_make.cpp` textures from T#s and the
budget, `texture_uploads.cpp` detiling and upload buffers, `texture_watch.cpp` noticing changes,
`view_formats.cpp`), `gpu_memory.cpp` (the GPU's view of title memory: windows, the page table, the
physical pool), `host_resources.cpp` (render targets and depth), `memory_ledger.cpp` (every host GPU
allocation by kind; `AMERICAS_MEMORY_TRACE`). `shader\` is the translator (`translate.cpp`,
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
never run its executables; name the page you used. The public Xbox docs are also searchable by
meaning through the `xbox-docs` MCP server (`.mcp.json`, https://docs.xbox.com/mcp: tools
`search_xbox_game_development`, `query_docs_filesystem_xbox_game_development`; public pages only,
including the D3D12.X reference; the local SDK docs stay the primary source).

**New reference (2026-12-02): `ref\Xiaohu-Victory-Nvidia-v1.9.14`** (a VIctory fork for 12 GB NVIDIA
cards, `docs\findings.md`, `docs\fork-ray-tracing.md`, `FORK.md`). Worth reading for: device losses
that were page faults "in a texture made and shown in the last tenth of a second" (`VICTORY_SHOW_AFTER`:
a slot shows a new texture only after the submission with its upload finished,
`crates\victory-gpu\src\descriptor\host.rs`); texture eviction that keeps textures a table showed
recently (a texture drawn through a table every frame never asks again, so its last use looks old;
`resource.rs` `slot_evict`, off in their tuned profile); and **ray tracing**: the title's indirect
light and the shadows of its lamps and sun are ray traced in compute code with the hardware
instructions `image_bvh64_intersect_ray` / `image_bvh_intersect_ray` and a builder of 52 programs;
with `VICTORY_BVH_BUILDER=1` rooms get their indirect light (~40 ms a frame). Ours answers those
instructions "no hit" and our builder hangs the GPU: the way to the missing light.

## 4. State and next steps (replace this section every session)

*As of 2026-12-02 ~21:30 (step 0 below is the current state; the rest is from ~16:05; the user asked for work through the night and
day). No game or compile runs; the shader service is stopped. All code is committed and built
(release); tests pass (145). The cache is prebuilt for `-What used` (0 failed). Installed
diagnostic variants: none (every lab variant restored; lab-variant work folders hold copies
only). Runs this session: 1202-1010 to 1548 (lab runs at storage 95,000 and 122,000; live runs
reach 130,000 storage in ~4 minutes). The user decided (16:00): both GPU redesigns prototype
only; results below.*

### Runs and the frame lab
Few, short runs; GPU experiments in the frame lab (section 2). `AMERICAS_REPLAY=storage:95000`
lands on a night street, `storage:122000` on a day street (both world frames). Useful this session:
* `AMERICAS_SKIP_PROGRAMS=<marker prefix>` (a compute program's dispatches skipped) is read again
  twice a second: a run that hangs at a program reaches its frame with it skipped, then the lab's
  `set AMERICAS_SKIP_PROGRAMS=none` runs it again in the replays.
* `lab-variant.py <marker> spinprobe [limit]`: runaway guards lowered and the stops counted in
  `AMERICAS_DEBUG_BUFFER` slots (lab `debug`); `current` (today's translation without a recompile,
  for a translator change); `plainzero`; `probe3d` (a slice of a 3D table on screen). Compute
  variants compile as cs_6_6. A variant's pipeline takes ~20 s to build: wait for "compute pipeline
  for <marker> ... made" before the replay that should use it.
* `run-game.ps1` keeps the build's map beside the log (`<log>.map`), so `analyze-run.py` names the
  samples after later builds. `-CaptureAtStorage a,b` needs `powershell -Command "& ..."` (not `-File`).

### Where the game is
Boots, menus by script, world runs, no GPU hangs left in runs 1131-1147. **The game's own colour
grading is on** (the identity stand-in is off by default: `AMERICAS_GRADING=identity` brings it
back). Live run 1147 at 125,000 storage (day street): mean 49 44 35, colourfulness 36 with
`AMERICAS_AMBIENT=constant:1`. Night frames are very dark. Spiky meshes remain. No audio.
**Frame rate:** presents 0.66-1.6 s apart in the world (trace of run 1147).

### Fixed this session (commits 08a65e7, 4820b80)
* **Programs read their own code tables.** `s_getpc_b64` + a load reads constants stored after the
  instructions (translate.cpp `code_table`, `reads_own_code`: our PC is tagged `AM_CODE_HI`, the
  global and scalar address loads of such programs take the table where the address is tagged). The
  colour-grading builder `90d680d5…` read title memory near 0 for its tone curve: that was the flat
  grey table. A slice of its table now is a smooth graded ramp (lab 1138). Same as the reference's
  `code_dword` (RAZDA4A-XEN stage38, victory-shader `emit/lower.rs`). Only programs with such a
  getpc changed (~120 of the used ones).
* **The GPU hang at the world's first frame** (DEVICE_HUNG at compute `786280d5…`'s
  ExecuteIndirect, runs 1010-1111): once the deferred lights ran (their pipelines built at 09:05), the
  filter `786280d5` got real data, and its dispatcher form split a wave at its `s_barrier` (threads
  branched per thread on lane masks and reached the barrier on different passes). Branches on lane
  masks now take the wave's test in dispatcher-form programs with a barrier (`dispatch`,
  `CfgBlock::wave_cond`), as the console does. Code tables were first blamed: a bisect run with
  them off still hung.
* **Node splitting:** an irreducible CFG (a loop entered other than by its header) gets copies of
  the edge's target block until the structurer takes it (at most doubling the code); with a barrier
  its branches take the wave's test too. 20 of 2,682 compute programs were in the dispatcher form;
  the filter's DXIL shrank from 380 to 220 KiB.
* **Texture budget** (research vram-and-amd-features item 3, rule 4): no default cap of a quarter of
  video memory; room is made when a texture would not fit, or past 95 % of DXGI's budget once a
  second, dropping only what is needed, least recently used first (`drop_least_used`: last made,
  named by a T#, or written). Run 1118 went to 14.8 of 14.6 GiB briefly without trouble.

### Do this next, in order
1. **Decision for the user: the GPU's memory path (a full recompile).** ~400 ms of GPU time a world
   frame (lab), the GPU busy only 31-43 % live. RGA (`tools\rga-2.15`, `-s dx12 -c gfx1200
   --cs-blob <dxil> --rs-bin <rs>`; a root signature for our compute binding: RootFlags heap
   directly indexed, RootConstants 20 at b0, UAV u0, RootConstants 4 at b1, UAV u3) on the hottest
   programs: `bef880d5` 120 VGPRs (console 71), ISA 93 KB (console 20 KB), **243 waterfall loops**
   (`v_readfirstlane` + `v_cmpx_eq` + `s_and_not1_wrexec` + `s_cbranch_execnz`: one per memory
   access, because `am_load` reads the page table, then indexes the descriptor heap with a
   non-uniform index); `786280d5` 192 VGPRs, ISA 169 KB (console 18 KB); `868f80d5` 256 VGPRs and
   7 KB of scratch spills, ISA 343 KB (console 35 KB). The way out: one reserved (tiled) buffer over
   the title's GPU addresses, the console's page mappings as its tile mappings (research item 12;
   tiled resources tier 4 here, 47 address bits): every access one load at the address, no page
   table, no waterfall. It changes `kRuntimeBinding` (every program's prelude): every program
   recompiles (days). Ask the user before starting. Measured so far (lab, run 1314, frame at
   122k): `lab-variant.py <marker> uniformwin` (timing only: the first lane's window, no
   waterfall) on `bef880d5` took all 243 waterfalls and 12 % of its code out, and the frame's GPU
   time from ~660 to ~630 ms against `current` built the same way (noise ~±30 ms). Note: the
   SDK's dxc (lab-variant) makes these programs ~75 ms a frame slower than the service's build in
   the cache (575 ms): compare variants only with `current`.
   **The gap to the furthest reference** (RAZDA4A-XEN stage38 `docs\WAVE13-FPS.md`, written
   2026-11-28): ~31 fps native in the city on this same card (RX 9060 XT), CPU-bound, the GPU
   ~15 % busy, i.e. a few ms of GPU work a frame against our ~400-600 ms. Its memory path is like
   ours (a page directory, `lower.rs` `memory`: entry, then the host copy's view by number), so
   the page table is not the whole gap. Its translator emits DXIL itself and keeps SGPRs as wave
   values (uniform descriptors, no waterfall, a VGPR count near the console's); ours makes every
   SGPR a per-thread value ("lanes as threads", the user's rule: memory translate-not-emulate),
   which is where the registers (120-256 against 71-115) and the code size (4.5-10x) come from.
   **User's decision (2026-12-02): both redesigns prototype only** (lab, a few programs, no mass
   recompile; memory gpu-redesign-prototype-only). Prototype 1, wave-uniform scalars
   (`TranslateInput::uniform_scalars`, off; `AM_SHADERS_UNIFORM=1` on `am-shaders translate`,
   lab-variant `uniform`): lane-mask branches take the wave's test, scalar loads the first lane's
   address, every number-kind SGPR write is `WaveReadLaneFirst`. RGA, same compiler as `current`:
   **worse** (bef880d5 VGPRs 120 to 192, ISA 94 to 147 KB, waterfalls 243 to 274; 786280d5
   ISA 169 to 206 KB; 868f80d5 343 to 479 KB, scratch 7.3 to 8.7 KB). Why: in our per-thread
   structured form, inside a lane-mask `if` the compiler knows the lane is on and folds every
   `select(AM_ACT, ...)` away; with the wave's branches those guards stay (HLSL +4 %, ISA +56 %),
   and the waterfalls (vector memory) are untouched. With lanes as threads, per-lane branches
   are what keeps the vector code small. Not pursued further in this form. Prototype 2 (the
   memory path) is next: note that HLSL raw views reach 4 GiB from a binding (32-bit offsets) and
   the title's GPU addresses span ~70 GB, so even a tiled buffer needs a small descriptor array
   indexed by the address's high bits (a waterfall that in practice runs once). Its upper bound
   (lab-variant `flatmem`: no page table, one fixed view; RGA only, results wrong): bef880d5 ISA
   94 to 59 KB (-38 %), waterfalls 243 to 1; 786280d5 169 to 156 KB; 868f80d5 343 to 305 KB;
   registers unchanged (120/192/256, 868f80d5 still spills 7 KB). So the memory path pays off for
   memory-heavy programs, and the register pressure (the console's VGPRs plus a per-thread copy of
   each SGPR) is what limits the others: their occupancy is 4-6 waves a SIMD at best. Its own CPU list (section 3 of that file: `HEAP_RECHECK=0`, a pipeline
   wait budget, thread counts, in-place constants, GPU detile) is the next CPU-side reading.
2. **Frame rate, CPU side** (runs 1147, 1209: traces, samples, maps kept): ~100 submissions in
   2.7 s, upkeeps of 10-230 ms on the submitting thread. Since 1f70d70 (buffers not zeroed) the
   upkeep's `begin` is ~5 ms. What is left, run 1209: live hash 804 ms in all (max 205 ms),
   fill 440 ms (one of 146 ms for 2.2 MiB: ~15 MB/s), table (3-26 ms), page table (up to 22 ms),
   and ~200 ms not in any of the timed parts once. Since then (runs 1326-1522): the live hash
   is ~12 ms for its 160 MiB (memory speed) in run 1522; its spikes of 130-400 ms in other runs
   are not untouched pages (a test that skipped pages TitleMemory never committed skipped 672 KiB
   of 160 MiB, and spikes stayed: reverted), and spread over the upload workers it got slower
   (1,521 ms, reverted). The largest upkeeps now are streaming bursts: fill 211 ms for 227 MiB
   (CPU detiling ~1 GB/s: move detiling to the GPU, research item 3/"GPU detile"), `begin` 50-74
   ms for large upload buffers (a persistent upload ring, research item 4), arming write watches
   205 ms once, texture misses 22-43 ms. (Also tried and reverted: skipping ranges `VirtualQuery`
   calls uncommitted: views of one section disagree, the menu script went astray, run 1217.)
   A stale shader service from 11:38 ran beside runs until 15:20; run 1337 hung at start then
   (cause not known; stop the service before runs, rule 6). **Then (run 1624): upload and staging
   pools sized by DXGI's budget, at most two buffers a size** (no 256 MiB cap; all of the budget
   took the lazy pool's tiles' memory in run 1619): upkeeps 825 ms in all over the trace (max
   52 ms; was ~3 s, max 230-400 ms), presents 313 and 270 ms apart (were 0.7-1.6 s). The render thread waits 33 % in the game for fences (research items 2 and
   5). `SetFrameIntervalX(8235, 3, 0)`: per the SDK's frame-scheduling page the period (3) is how
   far the CPU may run ahead of the GPU (2 frames); our pacer ignores it (no throttle against the
   GPU), which costs nothing at today's frame rate.
3. **Brightness:** with the game's grading, dark scenes are near black. The exposure target (1x1
   R32G32B32A32F at 0xde826f000, (0.5 -1 -1 0)) is drawn by PS `b0b580d5e7b3ff03…` (pipeline
   blocks 918c2fa1…, words `03ffb3e7d7f2d5fe`): it loads one value (the averaged log luminance?),
   branches on constants, samples a curve with an S# it builds itself (s[12:15]). Next: a lab run
   with `AMERICAS_WATCH_PIXEL=03ffb3e7d7f2d5fe` (its constants), `stats 1x1`, and its inputs. Then
   the sun (step 2 of the last session: the screen shadow mask 0x109c450000, the class PSs' reads).
4. NaNs in the light target: 8,600-46,000 texels a frame in this session's lab frames (expected
   ~250 after the legacy-multiply fix): find the writer (the 180 light PSs have today's form).
0. **START HERE (state at ~21:30, 2026-12-02).** **The device is lost at ~95,000-96,000 storage
   requests in every live run** (runs 1624-2115), the same point of the world load, where the probe
   programs (`868f80d5…` and the family in `kSlicedPrograms`, plus `250a80d5…`) get real work (an
   indirect dispatch of 4,080 groups). DRED reports either a page fault (no allocation named, live
   or freed) or a hang, its stop point always in that family's chain. **Ruled out this session**
   (each with a run): the texture budget's drops as the cause (protection of re-asked textures and a
   2-frame release delay, run 2109: lost; textures dropped lately and asked again even over the
   budget, run 2115: none was ever asked again, lost); the probe program's own loops (capped at 300
   passes a thread, lab 2016: lost); barriers (it has none). **What fits:** with drops off (run 2038)
   video memory went over the budget, ~24,000 textures were refused, the probe programs read zeros
   and took 0.26 s a call, and no device was lost; with their textures present they take 4.4-5 s a
   call, sometimes more, and Windows resets the GPU when one packet runs past 8 s (TdrDelay). Our
   16 slices are in **one** host list (one packet). **Not settled:** the earlier indirect trace showed
   one group (1x1x1) past 8 s (a runaway?) while the cap at 300 passes did not help (slowness?).
   **Next, in order:** (1) per-group evidence: a lab frame with the work (storage:95000 with
   `AMERICAS_SKIP_PROGRAMS=<family>` to get there, then enable them; see the method in run 2026's
   steps: `set`, wait > 0.5 s, then `frame`), with `AMERICAS_GPU_TIMING` and the indirect trace, and a
   spinprobe variant that also writes each group's pass count to the debug buffer; (2) if it is
   slowness: submit each slice as its own packet (a host-list cut inside one console command; today
   parts are cut only between commands, `cut_at_wait`), and then the performance work (decision 1);
   if a runaway: the loop's exit (decode as in the notes below). Meanwhile live runs survive with
   the family skipped (`AMERICAS_SKIP_PROGRAMS=…;…`, `;` between prefixes).
   **Measured 21:20-21:30 (labs 2120, 2123; lab-variant `passprobe <cap>`, new: per-thread loop
   passes as a power-of-two histogram in the debug buffer, slot 0 the threads stopped at the cap):
   with only `868f80d5` of the family running, capped at 1,000 passes a thread, the replay took
   18.9 s and the device was lost; capped at **0** (every thread returns at its first loop: the
   program does nearly nothing) the device **was still lost** a few frames later (frame 2076, a
   reset, DRED empty).
   **Settled 21:38-22:00 by live bisection (`AMERICAS_SKIP_PROGRAMS`, each run to 130,000 storage
   or a lost device): the culprit is `868f80d5150bfe037433d66cbbfb80d5c867ff037def54ec` alone.**
   The 16 programs in DRED's chains (from 868f80d5's op to each stop point + 12, runs 1624-2120)
   all skipped: run 2140 reached 130,000, no lost device (the user saw the sky for the first time).
   Then: first 8 skipped (2144) survived; `250a80d5;6d7780d5;868f80d5;63fa80d5` skipped (2148)
   survived; `250a80d5;6d7780d5` skipped (2152) lost at 95,000; **only `868f80d5` skipped (2155)
   reached 130,000**. So lab 2123's "lost at cap 0" means the fault is in an access *outside* its
   loops (or before the first loop test), not slowness and not a runaway loop; DRED said page
   fault for it (lab 2026). **Next:** decode 868f80d5's memory accesses that run before/outside
   its loops (buffer loads/stores with computed addresses, scalar loads from descriptors, image
   ops on T#s built at run time) and check each against the console SDK docs and the reference
   (a missing bounds check / range in a buffer view, an address our translation computes wrongly);
   a lab `probe3d`-style variant that writes each access's address to the debug buffer instead of
   doing it. Until fixed, live runs survive with `AMERICAS_SKIP_PROGRAMS=868f80d5150bfe03`.
   Also seen in these runs: video memory stays at the budget (14.1 of 13.9 GiB) with thousands of
   textures "not made now" and "0 least recently used dropped": the budget no longer frees
   anything there (look at why `drop_least_used` finds nothing: protection, in-use marks).
   Stop-pattern slip: `[2-9][0-9.]* GiB on its way out` matches the "4" of "1.4 GiB"; use
   `" [3-9]\.[0-9] GiB on its way out| [1-9][0-9]\.[0-9] GiB on its way out"`.
   Note: "compute pipeline for X ... made" is logged only for builds over 2 s or failures, so its
   absence says nothing (probe-step waited on it in vain once).
   **Never again:** a release that waits for held lists without bound (run 2046 froze the PC:
   3.7 GiB never freed). Kept from this session (harmless, matching the new reference): textures
   the budget drops are released 2 frames later; one dropped within 60 s and asked again is made
   even over the budget and kept 60 s (`kProtectMs`); `AMERICAS_TEXTURE_DROPS=0` turns drops off.
   The lazy-pool write watch (spiky characters) is still untested.
5. **(Superseded by step 0: the lost devices are page faults after texture drops.)** Device lost at compute `868f80d5` (runs 1131, 1602, 1624): first read as a timeout. GPU
   timing (run 1624) logged single calls of 4.4-4.8 s; the device is lost when one runs longer
   (the indirect dispatch had 4,080 groups that time; in most frames its arguments are 0 groups).
   The program is one loop over nearly all its code (0x340-0x8688) with nested loops whose counts
   follow the scene's data (probe interpolation: a 4-entry index table, 2x2x2 corner offsets).
   Ours: 256 VGPRs, 7 KB of scratch spills a thread, 343 KB of ISA (console: 112 VGPRs, 35 KB);
   through our own compiler (AM_SHADERS_OURS=1) 5 KB of spills, the same otherwise. Its scalar
   code-table reads are off again (they read 0, as before 11:27; `reads_own_code`), but that was
   not the cause (run 1624 hung without). Ways out: make this program fast (registers: the same
   question as decision 1), or split large dispatches (a group offset in every compute program:
   a full recompile). Not a longer GPU timeout: `TdrDelay` is already 8 s on this PC (read
   2026-12-02), so those calls sometimes pass 8 s.
6. **Spiky meshes:** the characters' upper bodies (hair, tops) stretch into large black triangles
   (lab 1118 frame at 95k, lab 1548 frame 2001 at 95k + `resume 40`: two people on a grey street).
   `AMERICAS_SKIP_DRAWS` now covers all draws and is read again twice a second (lab `set`), but
   bisecting by it (texts like `7:`, a hash's last digit before its colon: `set` takes one word,
   no spaces) failed: skipping draws breaks what the frame carries between replays (exposure,
   history), so every later replay went dark. Bisect with one skip set per fresh capture (`resume
   5` between steps), or find the character's pipelines another way (the G-buffer targets of
   `dump`: target-08 f28 holds the spike at 187 against 127 around it).
7. Motion vectors (0x1051790000: -888.889, ±65,504, NaNs); the "AMDV" pseudo-T#.

### Other open items
* Structured-form programs with a barrier inside a loop of lane-mask branches would split a wave
  too (only the split ones take the wave's test now; changing all is a big recompile: ask first).
* Lanes-form helper-lane waterfall (`am_first_on`): ~11,400 recompiles: ask first.
* Mesh dispatches over 65,535 groups; lazy copies' write-back; masks-form PS need SM 6.7.
* The legacy-multiply refresh for the rest (ask the user first; current-form.txt).
* User's list (open): one compiler (service into the compile code); count the ~8 GiB of video
  memory not counted live; build for this PC first; no mass recompiles.

**Installed diagnostic variants:** none. **current-form.txt** holds 200 programs.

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
* **After reverting source, rebuild before the next run:** run 1239 ran a reverted change still in
  the DLL (git checkout does not relink) and cost a 30-minute run.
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

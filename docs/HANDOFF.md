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
   `features\graphics\newfeatures\ms\`), then how the references do it** (`ref\larp` first, then
   `ref\vodka`, the only two; git-ignored; section 3 says where). The SDK says what the console does; the reference shows
   one working way to do it on PC; neither is always right, so judge both. When neither answers,
   search for it; only then work it out ourselves (CLAUDE.md, principle 4). Read the whole feature
   in each (every file of the reference, every site in the title's code, found by scanning the
   image) and write the design down before writing code (user, 2026-12-09). Write in the notes
   what each says and whether we match. A smart method: implement it ourselves, our own code.
   Never copy code or text; never run the reference's executables (the SDK's tools: see below).
   **Name them** (which reference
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
   Ask the user before every game run (2026-12-09). Heavy jobs (long runs, prebuilds, bulk shader
   compiles) only when the user is away or agrees.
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
| Tests | `& "C:\Project Americas\build\release\bin\am_tests.exe" 2>$null` (PowerShell; all must pass; `am_tests.exe <name fragment>` runs some). `ctest --preset release` also runs the fixture loader |
| Game run | `powershell -NoProfile -File scripts\run-game.ps1 -Name <what it tests> [-Minutes 15] [-MemoryMiB N (default: the commit Windows has free at start)] [-Set AMERICAS_X=1,AMERICAS_Y=2] [-Start \| -Menus] [-StopWhen <regex> [-StopCount N]] [-StopAtStorage 130000] [-MemoryTrace]`: **ends itself** at N log lines matching the regex, or at that many storage requests (default 130,000: well into the world, the user's limit), whichever comes first (`scripts\stop-run-when.ps1`). Runs are in lifted mode (`AMERICAS_PROGRAMS=lifted` is added unless `-Set` names `AMERICAS_PROGRAMS`; 2026-12-09). Always pass `-StopWhen` with the line the run is for. **Use `-Start`** (user, 2026-12-03): the game has a save, so the run presses A (Enter) until the intro video draws, then every 3 s until the world loads (35,000 storage requests; dialogs such as "error loading" take another press), then nothing. `-Menus`: no press at all; neither: the old menu script |
| Stop a run | `Stop-Process -Name americas` (its log is kept anyway) |
| **Video memory by owner** (docs/notes/memory-plan.md, step 3) | `run-game.ps1 ... -MemoryTrace` (needs `-StopWhen` or `-StopAtStorage`): a Radeon Memory Visualizer trace of the run. `am-rmv --record` (build it once: `cmake --build --preset release --target am-rmv`) runs AMD's `RadeonDeveloperPanelCLI` in memory mode under a pseudo console; the game starts once tracing is on. If the game's window stays black and `.cli.txt` never shows `POSTDEVICEINIT`, AMD's driver is holding the game's device creation waiting for the tool's handshake (runs 220 and 224, 2 of 6 traced runs; minutes or for good): end the run and start it again. The trace is dumped while the game runs (the CLI saves nothing for a program that has closed): by the runtime at its first commit refused for the memory limit (`AMERICAS_RMV_TRACE`, set by `-MemoryTrace`; the refusing thread waits for the save), else by `stop-run-when.ps1` before it ends the game. Out: `logs\rmv\run-<stamp>-<Name>.rmv`, the CLI's words in `.cli.txt`, and `.txt`: the video memory at the dump by heap, by owner and usage (heaps left out, their placed resources counted), the allocations by what they hold, the largest allocations (with seconds before the dump) and resources by name. Read any trace again: `am-rmv <trace.rmv> [--top N] [--made-within S]` (S: also every allocation made in the trace's last S seconds, as a burst shows). A program's scratch per lane (the driver's scratch ring is 1024 waves x 64 lanes x the most any program used): `tools\rga-2.15\rga.exe -s dx12 -c gfx1200 --cs-blob <cache\shaders\lifted\M.dxil> --rs-bin <M.rs> --isa <out> -a <csv>` (SCRATCH_MEM). Open it in `RadeonMemoryVisualizer.exe` (in `tools\rdts\...`) for the timeline and the rest |
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=storage:95000[,AMERICAS_DEBUG_BUFFER=1]` (the first world frame after 95,000 storage requests; menus and fades are skipped); at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `upto <k> <texts>` (the matching targets zeroed, then a replay whose draws and dispatches past the k-th command in the GPU's order are left out, then `stats <texts>`; the answer gives the frame's command count and names the last operation run and the next: bisect k over it for which draw first writes bad values into a target), `region <x0> <y0> <x1> <y1>` / `region off` (fractions of a target: every later `stats` / `upto` line also gives that rectangle's means and NaN count; each lab command is one quoted argument of lab.ps1, e.g. `lab.ps1 "region 0.2 0.6 0.3 0.9" "stats 0x"`), `reload <marker prefix>` (after installing a variant's DXIL in the cache; then `frame`, wait ~6 s for the pipeline, `frame` again before measuring), `count <text>` (occlusion + statistics per matching draw; the log names the first 400: a narrower text, e.g. a blocks hash's last digit and colon `3:`, splits a frame's draws), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay: user SGPRs, each table's V#s with their first floats and T#s decoded; the text is in the pipeline's description, i.e. a block word such as `03ff671a670b9453`, not the program marker), `debug` (debug-buffer slots), `snapshots` (with `-Set AMERICAS_DESCRIBE_DRAWS=<text in the pipeline's description>` at the start: the GPU-side copies of what each described draw read, logs\describe\<text>-gpu-<n>-lab, beside its tables.txt), `set NAME=VALUE`, `profile [n]` (n replays, 10 by default, with the lab's thread stopped every millisecond and its whole stack kept: logs\lab\profile-<k>.txt, folded; `python -I scripts\profile.py <file> [--under <function text>]` names the frames through the linker map and gives the CPU time by function, self and inclusive; `set AMERICAS_CPU_TIMING=1` then `frame` gives it by command kind), `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `quit`. src\runtime\d3d12x\replay.cpp |
| Pictures by numbers | `python -I scripts\picture-stats.py <bmp> [...]` (mean, colourfulness, grey/dark/bright shares; look at a picture only when numbers cannot answer); `run-game.ps1 -CaptureAtStorage 60000,95000` takes pictures at storage counts (several counts: start it with `powershell -NoProfile -Command "& .\scripts\run-game.ps1 ... -CaptureAtStorage 60000,95000"`; `-File` passes `60000,95000` as one string and refuses it) |
| Lab program variants | `python -I scripts\lab-variant.py <48-digit marker> list \| scale <f> \| const <v> \| misses <a-b> [skip] \| zero <k> \| set <a-b> <v> \| clamp <max> \| ftz \| ident3d [k] \| probe3d <k> [z] \| spinprobe [limit] \| current \| plainzero \| uniformwin \| restore` (compute programs too): a pixel program translated, its HLSL changed (output scaled, constant or clamped with NaNs to 0; image reads the binding table lacks read 1 at chosen sites; one site's image made missing; image reads at chosen sites return v), compiled with the SDK's dxc and installed over the cache's DXIL; then lab `reload <8 digits>`, `frame`, `frame`, `shot`. **Always `restore` before the run ends** |
| Shader service | A game run starts it in demand mode itself (only what the game asks for); do not start it by hand otherwise. By hand: `powershell -NoProfile -File scripts\shader-service.ps1` (demand mode) / `-Stop` / `-Status`; `-Everything` (the backlog: thousands of programs the game never asked for) **only when the user asks** (2026-12-03: compile only what is needed, the prebuilt `used` set) |
| Compile everything | `powershell -NoProfile -File scripts\prebuild.ps1` (`americas --compile`: shaders, compute, graphics and mesh pipelines in one program, live view; `-What all`: every program; `-What used`: only what the last runs used, `cache\d3d12\used.txt`; `-What used -TodaysForm`: those programs in today's translation, `<marker> all` on `current-form.txt`, the rest keep their older equivalent form; **`-What lifted`** (lifted mode): every installed lifted compute program with each title root signature lifted runs used (`cache\d3d12\title-roots`), into the pipeline library, so the game loads instead of compiling them; **`-What lifted-used`** (after a re-lift, before the next run: only the compute programs runs dispatched, `used.txt`, so the run does not compile them; user, 2026-12-08: not the whole `-What lifted` set). Never beside a game run: both save the library, `run-game.ps1` and `prebuild.ps1` refuse) |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` |
| Read a run log (seconds) | `python -I scripts\analyze-run.py <log> [more logs] [--from-frame 2100] [--sections threads,queues,timeline,pipelines,device,targets] [--full]`: threads (`sample:`, named, grouped by wait and lock), unmet waits and their writer chains, the `trace:` queue timeline, skipped draws and `gpu timing:`, DRED, target dumps; names need the map of the build that ran (`<log>.map` beside the log wins; it warns when the map does not match) |
| One program's HLSL/DXIL | `C:\Project Americas\build\release\bin\am-shaders.exe translate <48-digit marker> --raw <dir>` |
| Disassemble a program | `am-shaders.exe disasm <marker or container prefix> --raw <dir>` |
| **Decompile** (docs/notes/decompile.md) | Lift: `am-shaders.exe lift <container hash prefix \| cs>` (console programs back to DXIL in `<cache>\shaders\lift`, `lift.tsv` says what stopped each). Proof: `python -I scripts\roundtrip.py` (every lifted program through the console compiler, `xbox-roundtrip.exe`: build it with `cmake --build --preset release --target xbox-roundtrip`; `roundtrip.tsv`, identical or the first differing dword; `--stage vs | ps` for graphics. Compiled programs are kept by the hash of their inputs and the tool in `<cache>\shaders\roundtrip`, shared by every run and worker: a run compiles only the programs whose DXIL changed; `--fresh` compiles all again). Working in batches (docs/notes/decompile.md): `python -I scripts\classes.py [--stage cs \| vs \| ps]` after a full run ranks the differing programs' classes (`classes.tsv`, name lists `classes\<class>.txt`); `am-shaders lift @<name list>` lifts a list; `python -I scripts\check.py [--stage] [--guard] <list> ... <dir>` lifts and round-trips lists against the last full run (gained, lost, first difference moved; `--guard` adds its identical programs); one full run ends each batch. Every difference and a distance: `python -I scripts\hunks.py [--stage] [--base <hunks.tsv>]` (all hunks of every differing program, classes ranked by the programs they alone keep from identical, `--show <program>` prints them; `--base` counts programs closer / further: judge a rule on an evaluation sample with check.py before the full run, docs/notes/decompile.md). Which DXIL order DXC made a program in: `python -I scripts\orders.py <program> [--span <n>] [--then <b:f:t>,...]` (every single move of one instruction in its block, or a commutative instruction's operands swapped, through the round trip: identical and closest variants; am-shaders' lab switch `AM_MOVE`). Lab: `python -I scripts\hlsl-guess.py <lift dir>\<name>.game.bin <guess.hlsl> ...` (HLSL guesses through the GDK's dxc and the round trip, side by side with the game's code). The GDK's dump of every container: `python -I scripts\xdump.py` (`cache\shaders\xdump`, `summary.tsv`). GDK tools only for understanding the compiler; never in the build |
| **Progress console** (user, 2026-12-07: they follow the work there, not in chat) | `start powershell -NoExit -ExecutionPolicy Bypass -File scripts\progress.ps1 [-FromStart] [<log> ...]`: follows `C:\Project Americas\logs\work.log` (or the logs given) in colour: every program lifted (`am-shaders lift`, a stderr line a program), every round trip (`roundtrip.py`, a stderr line a program: identical / different / compiled or from the cache), the summaries. Long decompile jobs send stdout and stderr there (`>> "C:\Project Americas\logs\work.log" 2>&1`); open the console when one starts |
| **Shader dashboard** (user, 2026-12-08: one page for every shader and pipeline; open it with every long shader job) | `start powershell -ArgumentList '-NoExit','-ExecutionPolicy','Bypass','-File','scripts\shaders-dashboard.ps1'` (it quotes the script's path, which has a space; `python -I scripts\shaders-dashboard.py --once`: one picture, no colours). Plain names (user): each kind of shader (compute, vertex, pixel, mesh, geometry = ES + GS) and those the game makes while playing (`<cache>\shaders\runtime\*.dxbc`, lifted into `lift-install\runtime`) through 1 Lifted (the newest full `lift.tsv` of that kind), 2 Installed (`<cache>\shaders\lifted`, mapped by the newest install table in `lift-install[\<stage>]`) and 3 Compiled (`lifted\compiled.tsv`); IN THE GAME: the running run's `run.log` or the newest run log (frame, files loaded, pipelines compiled and refused, the frame line `lifted pipelines: graphics N made, M refused; programs not lifted K`, skipped draws and dispatches); what works now (the lift in `work.log` with speed and time left, shader tools by process); the commonest refusals; the log's last lines. It draws on a screen of its own, cut to the window. Install a stage: `am-shaders.exe lift <stage> --install --raw "C:\Project Americas\cache\shaders\lift-install\<stage>" >> "C:\Project Americas\logs\work.log" 2>&1` (writes `<marker>.dxil` and its root signature `<marker>.rs`); root signatures for programs installed before: `am-shaders.exe install-rs <lift dir> [...]` (beside the very program that lift made) |

**Game runs** (`scripts\run-game.ps1`): a console window of its own (the user watches it), the
menu script to the world (`scripts-run\to-world.txt`), DRED on, a commit cap of what Windows has free to commit at start (the PC's
commit limit is 44.9 GiB: 24 GB RAM and a 21 GiB page file, measured 2026-12-09; other programs hold
~15-18 GiB of it), the console the game believes it runs on (Series S unless `-Set 'AMERICAS_CONSOLE=...'`
or `console =` in americas.ini says otherwise), the switches you pass, and the shader dashboard in a
window of its own unless it is open already (user, 2026-12-10: open beside every run). When it ends, the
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
| `AMERICAS_FIND_REMOVAL=1` | the removed reason read after every view, sampler, descriptor copy, tile mapping and submission: the first call that finds the device gone is logged with its arguments (`found removed`); DXGI_ERROR_INVALID_CALL there is AMD's driver refusing that call (0.7 us a call) |
| `AMERICAS_GPU_TIMING=1` | GPU time by program every 5 s (`gpu timing:`), any call over 250 ms; `=<text>[,<text>...]` instead of 1: also every call whose name holds a text, in each report (`(watched)`, the time a call; `no call of <text>`: it did not run), e.g. `AMERICAS_GPU_TIMING=24ea80d5` |
| `AMERICAS_SAMPLE=10` | every thread sampled every 4 ms; top places every 10 s (`sample:`) |
| `AMERICAS_TRACE_FRAMES=auto` | a millisecond timeline of 3 frames (`trace:`); `world+N`: N frames after the world's; `fps:N`: from the first 5-second window in the world at N frames a second or more |
| `AMERICAS_PIPELINE_STATS=1` | per host list of the world frame: mesh/vertex primitives, clipper in/out, pixels (`stats:`) |
| `AMERICAS_DUMP_TARGETS=1` | the world frame's render targets as `logs\target-*.bmp` |
| `AMERICAS_RT_VIEWS=empty` | every view of a ray-tracing structure shows the empty top level (an A/B of what the traces add) |
| `AMERICAS_INDIRECT_TRACE=1` | each ExecuteIndirect's record as the GPU ran it; summaries every 5 s |
| `AMERICAS_WATCH_PROGRAM=<marker prefix>` | a compute program's user data and the memory it points at |
| `AMERICAS_WATCH_MESH=<blocks prefix>` | a mesh pipeline's root arguments and SGPRs |
| `AMERICAS_DEBUG_BUFFER=1` | 4 MiB at 0xFF00000000 the GPU sees; `debug: slot N:` lines (for probe variants) |
| `AMERICAS_SLOT_CHECK=1` | reports table entries naming freed view slots |
| `AMERICAS_SKIP_DRAWS=<text>,...` | mesh draws of pipelines whose description holds a text are skipped |
| `AMERICAS_LAZY_COPY_MB=<MiB>` | a ceiling for the lazy-pool copies in video memory (default: none) |
| `AMERICAS_PAGE_CENSUS=1` | of the pages storage writes (to pages by number and to addresses, counted apart), 1 in 16 has the game's CPU views guarded after the write; the first access is counted (the game's code or ours, read or write), the game's by code address (`page census:`) |
| `AMERICAS_CARD_HOMES=0` | card pages off: pages storage writes stay in RAM, with the lazy copies (the A/B for memory-plan 2a; on by default where the card has GPU upload heaps, i.e. Resizable BAR) (`card pages:`) |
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

**The references** (`ref\`, git-ignored; read only): **`ref\larp` and `ref\vodka`, and only these
two** (user, 2026-12-12; every earlier one is retired, and notes naming them are history). Both run
this same game on PC, with one layout: `crates\larp-gpu` (D3D12 back end: queues, page tables,
resources, ray tracing in `rt.rs` and `bvh.rs`), `larp-shader` (RDNA to HLSL/DXIL), `larp-hle`
(console libraries), `larp-pipeline` (PSOs), `larp-formats` (textures, tiling), `larp-loader`,
`larp-game` (title-specific handling, the title's function addresses for 1.0.2.1 in `hooks.rs`),
and `docs\` (`architecture.md`, `environment-variables.md`).
1. **`ref\larp` (LarpCity)**: has an AMD build, so it matches this PC's card: look here first.
2. **`ref\vodka`**: a fork of larp for NVIDIA cards only (frame rate, VRAM stability, setup); its
   README says AMD cards crash in its shader compiler. Read it for its memory and frame-rate work,
   and judge what is NVIDIA-specific.
Start with `grep -rn "<concept>" ref\larp\crates` (for example `ExecuteIndirect`, `page table`,
`pool`, `bvh`, `CopyPageMappings`), then the same in `ref\vodka\crates`.

**The console SDK docs** (`tools\gdkx-docs`, `gdkx-headers`): read to match behaviour; never copy;
name the page you used. Its tools (the Xbox shader compiler, `newbe_xs`) may be run to understand
how HLSL becomes console code, never as part of our build or runtime (user, 2026-12-04). The public Xbox docs are also searchable by
meaning through the `xbox-docs` MCP server (`.mcp.json`, https://docs.xbox.com/mcp: tools
`search_xbox_game_development`, `query_docs_filesystem_xbox_game_development`; public pages only,
including the D3D12.X reference; the local SDK docs stay the primary source).

## 4. State and next steps (replace this section every session)

*As of 2026-12-07 night (12-04 to 12-07: the decompile; plan agreed with the user 2026-12-04). No game
run, lab or compile is running. All verified code is committed and built (release); tests pass
(150). Installed diagnostic variants: none. No game run since 12-04: the game items below are as
they were.*

### The decompile (current work; docs/notes/decompile.md, decompile-vs.md, decompile-ps.md)
The user's direction: lift the console compiler's code back to the DXIL it came from, proven
bit-identical by the console compiler's round trip (section 2, "Decompile"). Goal: every program
identical. One batched recompile of the game's shaders only with the user's OK.

**State (full lift and round trip of every stage, 2026-12-07; none of the earlier identical lost):**

| Stage | Programs | Lift | Round trip identical | Lift time (8 threads) |
|---|---|---|---|---|
| Compute | 2,682 | 2,462 (220 refused; 12-07: constant data after the code, block re-layout, wave32 / SDWA reads, atomic tails, udiv add form) | **283** (268 at the day's start; +2 if / else ties and compute derivatives, 12-07 night; +5 bools across if joins, x*(2^c+1) and urem, SV_GroupIndex, tables; +8 empty blocks, float merges, bools at outer joins, 12-07 evening) | ~370 s |
| Vertex | 2,191 | 2,054 (136 refused, 1 pc invalid) | **780** of 2,055 (1 compile failed) | 10 s |
| Pixel | 12,056 | 10,940 (1,114 refused, 2 pc invalid) | **1,274** of 10,942 (3 compile failed) | 235 s |

The full results are in `cache\shaders\lift`, `lift-vs`, `lift-ps` (`lift.tsv`, `roundtrip.tsv`,
`classes.tsv`, `classes\*.txt`).

**12-07:** the two workers (compute and pixel, vertex) were stopped and their work merged into
main; work goes on in one session (the user: no more parallel workers). Merged: pixel's batch 3
(decompile-ps.md), the vertex batch 3 rules that kept every identical program (outputs stored at
the return; unlike constants not a vector; decompile-vs.md). The vertex worker's untested if/else
patch was finished and merged later (see "If / else" below). New in the lifter:
24-bit multiplies (`xbox.MadU24` / `MulU24` where the factors are not known to fit; no new
identical program, the first differences lie earlier) and the loop hints the PC form's lift
learned carried to the console form's (`LiftLearned`: same output, checked on all 16,929 programs
with `AMERICAS_LIFT_SEPARATE=1`; a compute lift 446 s -> 290 s). New tools (section 2): the
round-trip cache, name lists (`lift @list`), largest first, `classes.py`, `check.py`, the
progress console.

**How to work (user, 2026-12-07: faster iterations, same end result):** take a class from the
last full run's `classes.py` tables, find its rule in the lab (`hlsl-guess.py`: what DXC writes),
change the lifter, `check.py --guard <class list>` (gained / lost against the full run), batch
several classes, then one full run of the stage (cache: only changed programs compile), commit.
A long job writes to `C:\Project Americas\logs\work.log`, which the progress console follows.

**Packed halves (12-07, two batches):** DXC packs `float16_t` vector arithmetic into Xbox calls on
`{half, half}` pairs (`xbox.V_PK_ADD_F16` and friends); the console form now does the same
(`packed_halves`, `insertvalue` in our IR): 8 more compute programs identical. Second batch
(decompile.md, "Findings 2026-12-07"): a vector operation's two pairs made step by step in
component order (`Module::permute`; 18a2c386, b3edfcf7 identical); halves through an if / else
and through loops as `phi half` (loops: hint `h`, packed programs only); DXC's `dxil-gvn-hoist`
modelled (`Module::hoist_common`: what both sides of an if compute alike goes above it; not where
a side holds a loop, whose skip edge the back end split). Vertex and pixel: every identical program
kept, their DXIL unchanged. Open in the packed family: group shared `half` arrays (f1216add's
three), the scalar order in 697c20c4's four.

**If / else (12-07, decompile.md "Findings 2026-12-07"):** the back end's else flip (`s_andn2
exec, saved, exec`, LLVM's SI_ELSE) is lifted as DXC's `br c, then, else` (`Lifter::begin_else`),
no longer as a second `if (!c)`. With `s_cbranch_execz` after the flip (scalar work may stand
between: run on both paths) the region is closed, the then side's end an edge to the join;
without it (a short else) it stays open until EXEC widens. Image addresses are checked for
division steps where they are read (as many as the dimension takes). Compute: 37 more programs
lift, 5 more identical, none lost; the "fewer `s_andn2`" class (1,084 programs) is gone.
Vertex 780 / 780 and pixel 1,274 / 1,274 kept (their DXIL unchanged).

**12-07 evening and night (commits 7ed791e .. bbb25f9; decompile.md, the entries from "bools at
outer joins" on):** bools across if joins and outer joins (`kept_bools`), waterfall indices,
float merges (`retype_floats`: i32 phis of extracted floats made f32), empty blocks (SI_ELSE else
blocks kept: `keep_block`), a reduced vector compare's operands as whole vectors, and tonight:
if / else ties (`Lifter::weighted`: `br (xor m, true), on, X` where branch weights tie),
derivatives in compute (stand-ins as in pixel programs: the back end then enters whole quad mode
like the game's 12), and `try_group` refusing lanes that read each other (made e06b8767's DXIL
invalid; probably the "open dominance bug" of pixel groups). Tried, not kept: texture coordinates
y before x (lost 35), pure values stopping at the first store (lost 23).

**Compute classes (full run 12-07 night, 2,179 differ; first differing instruction, game's | ours):**
1. `v_lshrrev_b32 | v_and_b32` (267): source order of a variable's values (lab8, f42e6029); two
   rules tried (decompile.md, "Order"). `scripts\orders.py` finds single moves that fix some
   (b422d94b y before x, f88189ee address before value): source choices, no rule yet.
2. `v_writelane_b32 | s_mul_i32` (247): scalar spills to lanes in large programs (register
   pressure). Leave for later.
3. `s_mov_b32 | s_waitcnt` (149), the setreg prologue pair (135): mixed causes, symptoms.
4. `v_lshl_add_u32 | v_mov_b32` / `s_mov_b32 | v_lshl_add_u32` (70): the game loads descriptor
   table entries later (0390372e), scheduling.
5. Descriptor load order (`s_load_dwordx8 0xc0 | 0x960`, 32). Lead, not confirmed: the console
   compiler sinks a texture load into the branch that uses it unless an `s_getpc` code-table read
   (side effects) follows it in the block; in 13f8426c the game's code has the table read after
   both texture loads, our IR before (`sink_to_uses` puts the table chain first as the fadd's
   operand 0). AM_MOVE cannot test it (it moves before `optimize` / `sink_to_uses`, which place
   the block again); next: a lab switch inside `sink_to_uses`.
6. Small ones: `s_add_i32 | s_sub_i32` (7, udiv steps' register order), `s_mov s, 0x10000 |
   s_mov s, 0` (6, constant order).

**Proposal needing the user's OK:** a per-program learned-move search (orders.py's single moves
kept as per-program hints) would make the source-order class identical without a rule; it is
a lookup table, not a decompile rule, so ask first.

**Other open items:** structured and constant buffers from the heap (202 compute programs
refused; **needs the user's decision**: take the stride from the game's descriptors at bind
time, or lift the console form only); ray tracing (64); the loop layouts and the smaller refusals
listed in decompile.md; vertex: 16-bit constant buffers (~60), setup copies, `s_cmp_gt|lt` to
re-measure (decompile-vs.md); pixel: decompile-ps.md's list.

### Game runs (as of 12-04; none since)
**The user (2026-12-04): no heavy test runs while they use the PC.** Cell labs capture at
`AMERICAS_REPLAY=storage:165000` (`storage:165000/300` when a run is slow).
* **Structure builder** (ray tracing, 8e90cca).
  * Done: all-or-none, thread-counted dispatches, fenced atomics.
  * 128f80d5's step-0 spin: the root arguments were cleared when the same root signature was set
    again. Fixed, not measured.
  * With the builder on, the picture got worse. Next: #1's bounds on packed structures and its
    unpack-once rule.
  * Builder runs make the PC unusable: run them only when the user is away and agrees.
* **Texture eviction** (6c5ed3e).
  * The memory line shows drops by cause and how many came back within 60 s.
  * ~2.4 GiB of video memory is not in the ledger: find who holds it.
  * Lazy-pool tiles only grow.
* **Next for runs, in order:**
  1. A normal run with the builder off (user away): check the root-signature change and read the
     drop counts.
  2. Builder work offline.
  3. Eviction.
  4. Spiky meshes.
* **Pending user decisions:**
  * A plain `prebuild.ps1` wanted 3,444 sources (stopped before compiling anything).
  * The whole-wave form for all 11,490 programs with sections.
* **Older open items** (details in this file's git history, bda607c and before): NaNs in the light
  target, fonts and menu bands, memory steps, the GPU memory path redesign (lab prototypes only),
  motion vectors, mesh dispatches over 65,535 groups.

**Installed diagnostic variants:** none. **current-form.txt** holds 200 programs.

## 5. Lessons (durable)

* **Shells:** PowerShell 5.1: no `&&`; `2>&1` on native programs makes red errors (use `cmd /c "... 2>nul"`);
  `env.ps1` sets `$ErrorActionPreference='Stop'`. The Bash tool's directory resets per call.
  In a Bash heredoc, quote the delimiter (`<<'EOF'`) so `\n` and `\\` reach the file as written.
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
* **Write watches and threads:** two threads writing one watched (read-only) page both fault; the
  first handler lets the watch go, so a handler that finds no watch must retry when the page is
  writable again, never pass the fault on (the 2026-12 "access violation writing" crashes).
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

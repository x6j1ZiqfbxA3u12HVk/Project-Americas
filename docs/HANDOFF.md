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
2. **One way to do each task: section 2.** Do not invent another way to build, run the game or
   prebuild. If a new procedure is needed, add it as a script in `scripts\`
   (versioned), list it in section 2, and use only that from then on. No new one-off `.cmd` files
   in `C:\Project Americas\tools` (the old ones are in `tools\retired`).
3. **Check the console SDK docs and the reference before guessing.** **Whenever a cause is not
   clear after one look, a fix did not work, or before any change to how the console's GPU,
   memory, queues, shaders or an API is modelled: first read the SDK docs' page on that feature
   (`tools\gdkx-docs`, `grep -rli "<feature>"`; e.g. mesh shaders are in
   `features\graphics\newfeatures\ms\`), then how the reference does it** (`ref\vodka`, the only
   one since 2026-12-15; git-ignored; section 3 says where). The SDK says what the console does; the reference shows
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
| Game run | `powershell -NoProfile -File scripts\run-game.ps1 -Name <what it tests> [-Minutes 15 (0: no time limit, for the user to watch; with -StopAtStorage 0)] [-MemoryMiB N (default: the commit Windows has free at start)] [-Set AMERICAS_X=1,AMERICAS_Y=2] [-Start \| -Menus] [-StopWhen <regex> [-StopCount N]] [-StopAtStorage 130000] [-MemoryTrace]`: **ends itself** at N log lines matching the regex, or at that many storage requests (default 130,000: well into the world, the user's limit), whichever comes first (`scripts\stop-run-when.ps1`). Runs run lifted programs only (the runtime has no translated mode since 2026-12-13). Always pass `-StopWhen` with the line the run is for. **Use `-Start`** (user, 2026-12-03): the game has a save, so the run presses A (Enter) until the intro video draws, then every 3 s until the world loads (35,000 storage requests; dialogs such as "error loading" take another press), then nothing. `-Menus`: no press at all; neither: the old menu script |
| Stop a run | `Stop-Process -Name americas` (its log is kept anyway) |
| **The benchmark** (a camera flight; docs/notes/benchmark-plan.md; user, 2026-12-17: free play is no baseline) | `powershell -NoProfile -File scripts\run-game.ps1 -Name bench-<what> -Minutes 15 -Start -Bench <route file>`: `AMERICAS_BENCH` (src\runtime\bench.h) hooks the title's script call and flies a scripted camera along the route 20 s after the player is in the world (clock 12:00, sunny, no wanted level, the player invincible and teleported per area); muted; the run ends at `bench: done`. Per area and in total: frames, mean fps, 1% and 0.1% lows, median, p99, p99.9 and max frame time, the process's CPU ms a frame, compiles while measured, and a verdict (`counts`, or why not) in the `bench: result {json}` line. The route is pengvin's format, read at run time (the user's copy: `ref\pengvin\config\routes\streets.txt`; nothing of it is copied into the repo). Compare changes by these numbers, never by free-play fps |
| **GPU time by pass** (docs/notes/cpu-plan.md, 2026-12-17) | `run-game.ps1 ... -Bench <route> -GpuProfile`: a Radeon GPU Profiler capture of one frame. The flight asks for it (`AMERICAS_RGP_PROFILE`, `<profile>.dump`) at the midpoint of the first area whose load ended quiet: fixed work, the area loaded. `am-rmv --record --mode profiling` runs AMD's `RadeonDeveloperPanelCLI` in profiling mode, the same way as `-MemoryTrace` (the same POSTDEVICEINIT caveat applies), and captures the next frame. Out: `logs\rgp\run-<stamp>-<Name>.rgp` and the CLI's words in `.cli.txt`. Open it in `RadeonGPUProfiler.exe` (in `tools\rdts\...`). Not with `-MemoryTrace` (one CLI at a time) |
| **Video memory by owner** (docs/notes/memory-plan.md, step 3) | `run-game.ps1 ... -MemoryTrace` (needs `-StopWhen` or `-StopAtStorage`): a Radeon Memory Visualizer trace of the run. `am-rmv --record` (build it once: `cmake --build --preset release --target am-rmv`) runs AMD's `RadeonDeveloperPanelCLI` in memory mode under a pseudo console; the game starts once tracing is on. If the game's window stays black and `.cli.txt` never shows `POSTDEVICEINIT`, AMD's driver is holding the game's device creation waiting for the tool's handshake (runs 220 and 224, 2 of 6 traced runs; minutes or for good): end the run and start it again. The trace is dumped while the game runs (the CLI saves nothing for a program that has closed): by the runtime at its first commit refused for the memory limit (`AMERICAS_RMV_TRACE`, set by `-MemoryTrace`; the refusing thread waits for the save), else by `stop-run-when.ps1` before it ends the game. Out: `logs\rmv\run-<stamp>-<Name>.rmv`, the CLI's words in `.cli.txt`, and `.txt`: the video memory at the dump by heap, by owner and usage (heaps left out, their placed resources counted), the allocations by what they hold, the largest allocations (with seconds before the dump) and resources by name. Read any trace again: `am-rmv <trace.rmv> [--top N] [--made-within S]` (S: also every allocation made in the trace's last S seconds, as a burst shows). A program's scratch per lane (the driver's scratch ring is 1024 waves x 64 lanes x the most any program used): `tools\rga-2.15\rga.exe -s dx12 -c gfx1200 --cs-blob <cache\shaders\lifted\M.dxil> --rs-bin <M.rs> --isa <out> -a <csv>` (SCRATCH_MEM). Open it in `RadeonMemoryVisualizer.exe` (in `tools\rdts\...`) for the timeline and the rest |
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=storage:95000[,AMERICAS_DEBUG_BUFFER=1]` (the first world frame after 95,000 storage requests; menus and fades are skipped), or press **F9** in any run's window (the freeze key, 2026-12-14: the next world frame is captured with no switch at the start; its picture as the game drew it is saved as logs\lab\frozen-<frame>.bmp, its targets in logs\lab\dump-live; F9 again, or `resume`, and the game goes on); at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `upto <k> <texts>` (the matching targets zeroed, then a replay whose draws and dispatches past the k-th command in the GPU's order are left out, then `stats <texts>`; the answer gives the frame's command count and names the last operation run and the next: bisect k over it for which draw first writes bad values into a target), `upto-time <k,...> [n]` (with `-Set AMERICAS_GPU_BUSY=1` at the start: n replays at each k of the comma-separated list, draws and dispatches past the k-th left out as `upto`, nothing zeroed or dumped; each `lab: upto-time` line gives the GPU busy ms: over a series of k, where the frame's GPU time goes), `taps <k,...> <texts>` (one replay of the whole frame, the matching targets copied right after each named command, numbered as `upto` counts: statistics and pictures in logs\lab\taps, several steps of a pass from one replay), `region <x0> <y0> <x1> <y1>` / `region off` (fractions of a target: every later `stats` / `upto` line also gives that rectangle's means and NaN count; each lab command is one quoted argument of lab.ps1, e.g. `lab.ps1 "region 0.2 0.6 0.3 0.9" "stats 0x"`), `reload <marker prefix>` (after installing a variant's DXIL in the cache; then `frame`, wait ~6 s for the pipeline, `frame` again before measuring), `count <text>` (occlusion + statistics per matching draw; the log names the first 400: a narrower text, e.g. a blocks hash's last digit and colon `3:`, splits a frame's draws), `depth-always <text>` / `depth-normal`, `debug` (debug-buffer slots), `snapshots` (with `-Set AMERICAS_DESCRIBE_DRAWS=<text in the pipeline's description>` at the start, or `set AMERICAS_DESCRIBE_DRAWS=<text>` then `frame` in the lab, which also writes the draw's tables; `<text>@<n>`: the n-th and next draws of the pipeline in the frame instead of the first two: the GPU-side copies of what each described draw read, logs\describe\<text>-gpu-<n>-lab, beside its tables.txt), `reupload` (every texture from title memory and every lazy-pool page of title memory uploaded again from the CPU's side over the next replays: a picture that changes after it had a stale copy), `peek <hex address> <bytes>` (title memory as the CPU's side holds it, to logs\lab\peek-<address>.bin; unreadable pages as zeros), `peek-gpu <hex address> <bytes>` (what the GPU reads there through each page's page-table entry, also at GPU-only addresses the title maps pool pages under, to logs\lab\peek-gpu-<address>.bin; the .txt beside it names each page's memory: the pool's page, or a lazy-pool page with its tile, dirty, home and GPU-written state), `save-texture <hex address>` (our host copies of the title texture there, each level they have read back as the GPU samples it, rows packed, to logs\lab\texture-<address>-<copy>-m<level>.bin; the log line gives each copy's size, format, levels made and its T#'s levels and clamp: beside `peek` and `peek-gpu`, a copy that differs from the title's bytes), `set NAME=VALUE`, `profile [n]` (n replays, 10 by default, with the lab's thread stopped every millisecond and its whole stack kept: logs\lab\profile-<k>.txt, folded; `python -I scripts\profile.py <file> [--under <function text>]` names the frames through the linker map and gives the CPU time by function, self and inclusive; `set AMERICAS_CPU_TIMING=1` then `frame` gives it by command kind), `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `count-live <texts> [n]` (`count` over the title's own frames: armed, the title runs n frames (1), and at the capture the draws recorded since are logged, the last 400 in recording order, the captured frame's last: what a frame drew as it ran, beside a replay's `count`), `quit`. src\runtime\d3d12x\replay.cpp |
| **A shader change's GPU time** (user, 2026-12-16: never judge a change by run fps: the scene and what is still compiling differ run to run) | a lab run (`run-game.ps1 -Name lab-ab -Minutes 0 -StopAtStorage 0 -Start -Mute -Set AMERICAS_REPLAY=storage:165000,AMERICAS_GPU_TIMING=1`), then, once the frame is captured, `powershell -NoProfile -File scripts\lab-ab.ps1 -Variant <dir> [-Replays 4]`: `<dir>` holds `<marker>.dxil` variants of installed lifted programs (an `am-shaders lift --raw` of them, each .pc.dxil copied to its 48-hex marker: the first 24 bytes of its .game.bin); the one frozen frame replayed with the installed programs and with the variants, the title's frame and each variant program's GPU ms a replay (the first replay of each side left out), the installed DXIL put back and reloaded at the end; then `lab.ps1 quit`. The report lists the top programs only: one under its cut has no value. **A change in our own GPU work** (barriers, copies, upkeep: what per-call timing cannot see): a lab run with `-Set AMERICAS_REPLAY=storage:165000,AMERICAS_GPU_BUSY=1` (no GPU timing), then `lab.ps1 "frame 5" "set <switch>=1" "frame 5" ...`: each `frame replayed` line ends with `the GPU busy <ms>` (the replay's submissions' GPU time, the gaps while the CPU translates left out); compare the sides' means, the first replay of each left out, and `shot` each side for a picture comparison. lab.ps1 returns after one `lab:` line per command: wait for all the `frame replayed` lines in run.log (e.g. `AMERICAS_INDIRECT_PER_CALL=1`: each ExecuteIndirect's argument copy and barrier where the call stands, against the batches) |
| Pictures by numbers | `python -I scripts\picture-stats.py <bmp> [...]` (mean, colourfulness, grey/dark/bright shares; look at a picture only when numbers cannot answer); `run-game.ps1 -CaptureAtStorage 60000,95000` takes pictures at storage counts (several counts: start it with `powershell -NoProfile -Command "& .\scripts\run-game.ps1 ... -CaptureAtStorage 60000,95000"`; `-File` passes `60000,95000` as one string and refuses it) |
| Prebuild (lifted pipelines) | `powershell -NoProfile -File scripts\prebuild.ps1` (`americas --compile lifted-used`, live view): after a re-lift, before the next run, the compute programs runs dispatched (the last run's `cache\d3d12\used.txt` first, then every run's `title-roots\pairs.txt`) into the pipeline library, so the run loads instead of compiling them; `-What lifted`: every installed lifted compute program with each title root signature runs used (`cache\d3d12\title-roots`; user, 2026-12-08: not after every re-lift). Then, either way, the lifted graphics and mesh pipelines runs made, from the recipes runs keep (`cache\d3d12\lifted-pipelines.bin`), with the programs installed now (2026-12-17: after the raw-CBV re-lift a run made 429 itself, a black intro and frames of 183 s). The translated prebuild, the shader service and lab-variant.py are gone (2026-12-13). Never beside a game run: both save the library, `run-game.ps1` and `prebuild.ps1` refuse |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` (a run's own map is its log's `.map`); add `--system` to name Windows' modules' frames too (d3d12.dll, D3D12Core.dll: Microsoft's public symbols, cached in `cache\symbols`) |
| Read a run log (seconds) | `python -I scripts\analyze-run.py <log> [more logs] [--from-frame 2100] [--sections threads,queues,timeline,pipelines,device,targets] [--full]`: threads (`sample:`, named, grouped by wait and lock), unmet waits and their writer chains, the `trace:` queue timeline, skipped draws and `gpu timing:`, DRED, target dumps; names need the map of the build that ran (`<log>.map` beside the log wins; it warns when the map does not match) |
| One program's HLSL/DXIL | `C:\Project Americas\build\release\bin\am-shaders.exe translate <48-digit marker> --raw <dir>` |
| Disassemble a program | `am-shaders.exe disasm <marker or container prefix> --raw <dir>` |
| **Decompile** (docs/notes/decompile.md) | Lift: `am-shaders.exe lift <container hash prefix \| cs>` (console programs back to DXIL in `<cache>\shaders\lift`, `lift.tsv` says what stopped each). Proof: `python -I scripts\roundtrip.py` (every lifted program through the console compiler, `xbox-roundtrip.exe`: build it with `cmake --build --preset release --target xbox-roundtrip`; `roundtrip.tsv`, identical or the first differing dword; `--stage vs | ps` for graphics. Compiled programs are kept by the hash of their inputs and the tool in `<cache>\shaders\roundtrip`, shared by every run and worker: a run compiles only the programs whose DXIL changed; `--fresh` compiles all again). Working in batches (docs/notes/decompile.md): `python -I scripts\classes.py [--stage cs \| vs \| ps]` after a full run ranks the differing programs' classes (`classes.tsv`, name lists `classes\<class>.txt`); `am-shaders lift @<name list>` lifts a list; `python -I scripts\check.py [--stage] [--guard] <list> ... <dir>` lifts and round-trips lists against the last full run (gained, lost, first difference moved; `--guard` adds its identical programs); one full run ends each batch. Every difference and a distance: `python -I scripts\hunks.py [--stage] [--base <hunks.tsv>]` (all hunks of every differing program, classes ranked by the programs they alone keep from identical, `--show <program>` prints them; `--base` counts programs closer / further: judge a rule on an evaluation sample with check.py before the full run, docs/notes/decompile.md). Which DXIL order DXC made a program in: `python -I scripts\orders.py <program> [--span <n>] [--then <b:f:t>,...]` (every single move of one instruction in its block, or a commutative instruction's operands swapped, through the round trip: identical and closest variants; am-shaders' lab switch `AM_MOVE`). Lab: `python -I scripts\hlsl-guess.py <lift dir>\<name>.game.bin <guess.hlsl> ...` (HLSL guesses through the GDK's dxc and the round trip, side by side with the game's code). The GDK's dump of every container: `python -I scripts\xdump.py` (`cache\shaders\xdump`, `summary.tsv`). GDK tools only for understanding the compiler; never in the build |
| **Progress console** (user, 2026-12-07: they follow the work there, not in chat) | `start powershell -NoExit -ExecutionPolicy Bypass -File scripts\progress.ps1 [-FromStart] [<log> ...]`: follows `C:\Project Americas\logs\work.log` (or the logs given) in colour: every program lifted (`am-shaders lift`, a stderr line a program), every round trip (`roundtrip.py`, a stderr line a program: identical / different / compiled or from the cache), the summaries. Long decompile jobs send stdout and stderr there (`>> "C:\Project Americas\logs\work.log" 2>&1`); open the console when one starts |
| **Shader dashboard** (user, 2026-12-08: one page for every shader and pipeline; open it with every long shader job) | `start powershell -ArgumentList '-NoExit','-ExecutionPolicy','Bypass','-File','scripts\shaders-dashboard.ps1'` (it quotes the script's path, which has a space; `python -I scripts\shaders-dashboard.py --once`: one picture, no colours). Plain names (user): each kind of shader (compute, vertex, pixel, mesh, geometry = ES + GS) and those the game makes while playing (`<cache>\shaders\runtime\*.dxbc`, lifted into `lift-install\runtime`) through 1 Lifted (the newest full `lift.tsv` of that kind), 2 Installed (`<cache>\shaders\lifted`, mapped by the newest install table in `lift-install[\<stage>]`) and 3 Compiled (`lifted\compiled.tsv`); IN THE GAME: the running run's `run.log` or the newest run log (frame, files loaded, pipelines compiled and refused, the frame line `lifted pipelines: graphics N made, M refused; programs not lifted K`, skipped draws and dispatches); what works now (the lift in `work.log` with speed and time left, shader tools by process); the commonest refusals; the log's last lines. It draws on a screen of its own, cut to the window. Install a stage: `am-shaders.exe lift <stage> --install --raw "C:\Project Americas\cache\shaders\lift-install\<stage>" >> "C:\Project Americas\logs\work.log" 2>&1` (writes `<marker>.dxil` and its root signature `<marker>.rs`); root signatures for programs installed before: `am-shaders.exe install-rs <lift dir> [...]` (beside the very program that lift made) |

**Game runs** (`scripts\run-game.ps1`): a console window of its own (the user watches it), the
menu script to the world (`scripts-run\to-world.txt`), DRED off (`-Dred` turns it on), no commit cap of its own (the runtime checks what Windows has left to commit at each of the title's commits; `-MemoryMiB` sets one; the PC's
commit limit is 37.8 GiB: 24 GB RAM and a 13.8 GiB page file on C:, measured 2026-12-14; other
programs hold ~11 GiB of it with Chrome, Discord and Steam closed), the console the game believes it runs on (Series S unless `-Set 'AMERICAS_CONSOLE=...'`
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
| `AMERICAS_D3D12_DRED=1` | `run-game.ps1 -Dred` (off by default since 2026-12-17: it names every command): a lost device names the list and operation |
| `AMERICAS_FIND_REMOVAL=1` | the removed reason read after every view, sampler, descriptor copy, tile mapping and submission: the first call that finds the device gone is logged with its arguments (`found removed`); DXGI_ERROR_INVALID_CALL there is AMD's driver refusing that call (0.7 us a call) |
| `AMERICAS_GPU_TIMING=1` | GPU time by program every 5 s (`gpu timing:`; the title's and ours, `ours: ...`, apart; per-call timestamps keep calls from overlapping, so totals run high), any call over 250 ms; `=<text>[,<text>...]` instead of 1: also every call whose name holds a text, in each report (`(watched)`, the time a call; `no call of <text>`: it did not run), e.g. `AMERICAS_GPU_TIMING=24ea80d5` |
| `AMERICAS_GPU_BUSY=1` | the GPU's busy share every 5 s (`gpu busy:`): each submission between two timestamps, no per-call cost; the honest answer to "GPU-bound or not" (run 1216-0618: 80-90% busy in the world) |
| `AMERICAS_SAMPLE=10` | every thread sampled every 4 ms; top places every 10 s (`sample:`; a wait is a thread stopped in a system call), and the running samples of all threads by function (`sample-running:`; `analyze-run.py --sections threads`: "Where the CPU runs", in cores) |
| `AMERICAS_TRACE_FRAMES=auto` | a millisecond timeline of 3 frames (`trace:`); `world+N`: N frames after the world's; `fps:N`: from the first 5-second window in the world at N frames a second or more |
| `AMERICAS_PIPELINE_STATS=1` | per host list of the world frame: mesh/vertex primitives, clipper in/out, pixels (`stats:`) |
| `AMERICAS_DUMP_TARGETS=1` | the world frame's render targets as `logs\target-*.bmp` |
| `AMERICAS_RT_VIEWS=empty` | every view of a ray-tracing structure shows the empty top level (an A/B of what the traces add) |
| `AMERICAS_INDIRECT_TRACE=1` | each ExecuteIndirect's record as the GPU ran it; summaries every 5 s |
| `AMERICAS_DEBUG_BUFFER=1` | 4 MiB at 0xFF00000000 the GPU sees; `debug: slot N:` lines (for probe variants) |
| `AMERICAS_XMA_DUMP=<dir>` | each XMA context's input buffer 0 the title enables, once per address and size: `<n>-<context>.ctx` (its 16 words) and `.xma` (the packets), to decode beside FFmpeg (docs/notes/audio.md). A path without spaces (`C:\PROJEC~1\logs\...`) |
| `AMERICAS_DSP_DUMP=<dir>` | each impulse response an XDSP stream is activated with, once per address and length: `dsp-<n>.bin`, the 28-byte activation parameters then the floats (docs/notes/audio.md, part 3) |
| `AMERICAS_SKIP_DRAWS=<text>,...` | draws (mesh and others) of pipelines whose description holds a text are skipped; read again twice a second, so the lab's `set` bisects a frame's draws; `<text>#<hex>` skips only its draws whose root constants hold that value (one draw of many: the offset a describe's "root constants" line gave) |
| `AMERICAS_DESCRIPTOR_MAKER=0` | the descriptor maker (native_views.cpp: the marked heap's slots made every millisecond on a thread of its own) pauses and the scans before submissions make every slot, as before 2026-12-14; read again twice a second, so the lab's `set` compares a scene's frame cost with and without it (docs/notes/frame-time.md, "The serial step") |
| `AMERICAS_TRACE_TEXEL_COPIES=1` | every texel copy (the game's GPU block compression: blocks written as texels, then copied into the compressed texture's memory) with its frame, source and the memory it changes (`gpu: texel copy`); read again twice a second (the lab's `set`) |
| `AMERICAS_BCPACK_CHECK=1` | every BCPack stream decoded again by the GDK's own `BCPack.dll` (devpctools\gen9) and compared with ours; the first 16 that differ named, counts by format every 2000 streams (`dstorage: BCPack check`) |
| `AMERICAS_LAZY_COPY_MB=<MiB>` | a ceiling for the lazy-pool copies in video memory (default: none) |
| `AMERICAS_PAGE_CENSUS=1` | of the pages storage writes (to pages by number and to addresses, counted apart), 1 in 16 has the game's CPU views guarded after the write; the first access is counted (the game's code or ours, read or write), the game's by code address (`page census:`) |
| `AMERICAS_MEMORY_OWNERS=1` | the memory owners line (a walk of the whole address space, 0.5-0.9 s of a core) every 60 s and at each GiB commit grows; without it only when a commit is refused for the memory limit (2026-12-18: it was 2% of the CPU in the stress flight). `AMERICAS_HEAP_SITES` and `AMERICAS_REGION_SITES` report through it |
| `AMERICAS_HEAP_SITES=1` | our C++ heap by allocation site in the memory owners line (a stack capture every 64 KiB: the frame rate falls to about 5 a second); name the frames with `scripts\symbolize.py` |
| `AMERICAS_REGION_SITES=1` | the memory owners' "rest" by who made it: every module's VirtualAlloc and heap calls go through ours (blocks of a MiB or more by maker, and one heap block sampled per MiB allocated, by module and site); `scripts\symbolize.py --system` names them |
| `AMERICAS_CARD_HOMES=0` | card pages off: pages storage writes stay in RAM, with the lazy copies (the A/B for memory-plan 2a; on by default where the card has GPU upload heaps, i.e. Resizable BAR) (`card pages:`) |
| `AMERICAS_LIST_WAIT_MS` | list-wait let-go time (a present waits in its queue behind the waits; nothing is forced) |
| `AMERICAS_MUTE=1` (`run-game.ps1 -Mute`) | the game's sound muted (its audio session; set either way at each start, so it never stays muted for a run without it). Test runs use it (user, 2026-12-14) |
| `AMERICAS_OUTPUT_SIZE=WxH` | the window's swap chain size (default 1280x720; the game still renders 4K) |
| `AMERICAS_TRACE_WAITS=<ms>` | the title's kernel waits over that long, who released them and what that thread waited for before (`wait:`) |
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

**Notes** (`docs\notes\`, the living designs and findings; one subject each, added to where they
are, never copied into a new note). History that no longer describes the code is in
`docs\archive\`, with its date in the name.
- `larp-comparison.md`: the review against the references and the plan by impact (start here).
- `memory-plan.md`: memory and video memory, step by step, with every run's numbers;
  `video-memory.md`: what our textures hold at the world.
- `frame-time.md`: where a frame's time goes.
- `picture-audit.md`: the runtime's faults in the picture, one section each;
  `series-s-picture.md`: the Series S picture and the upscaler.
- `lifted-runtime.md`: lifted programs bound natively; `descriptor-writes.md` and
  `slot-map.md`: the title's descriptor writes and the native heaps.
- `ray-tracing.md`: ray tracing on DXR.
- `gpu-resets-analysis.md`: what was in flight at the lost devices of 2026-12-03.
- The lift worker's: `decompile.md` (the method and rules) with `decompile-cs/ms/ps/rt/vs.md` (per
  stage), and `flatten.md`.

**Data** (`C:\Project Americas`): `build\release\bin` (binaries), `logs\`, `cache\shaders\pack`
(the console containers), `cache\shaders\dxil\rt6` (compiled programs, `<marker>.dxil` + `.src` key),
`cache\shaders\runtime` (containers and pipeline bundles the game hands over), `cache\d3d12`
(pipeline library, `used.txt`, `title-roots`, `lifted-pipelines.bin`, `prebuild-skip.txt`, `compiler-crashes.txt`), `tools\` (RGA,
LLVM, zstd, the GDKX docs and headers), `americas.ini`.

**The reference** (`ref\`, git-ignored; read only): **`ref\vodka` only** (user, 2026-12-15:
"only use Vodka now as the reference"; `ref\larp` and every earlier one are retired, and notes
naming them are history). It runs this same game on PC (begun as a fork of larp for NVIDIA cards:
judge what is NVIDIA- or Linux-specific), with the layout: `crates\larp-gpu` (D3D12 back end: queues, page tables,
resources, ray tracing in `rt.rs` and `bvh.rs`), `larp-shader` (RDNA to HLSL/DXIL), `larp-hle`
(console libraries), `larp-pipeline` (PSOs), `larp-formats` (textures, tiling), `larp-loader`,
`larp-game` (title-specific handling, the title's function addresses for 1.0.2.1 in `hooks.rs`),
and `docs\` (`architecture.md`, `environment-variables.md`).
Start with `grep -rn "<concept>" ref\vodka\crates` (for example `ExecuteIndirect`, `page table`,
`pool`, `bvh`, `CopyPageMappings`).

**The console SDK docs** (`tools\gdkx-docs`, `gdkx-headers`): read to match behaviour; never copy;
name the page you used. Its tools (the Xbox shader compiler, `newbe_xs`) may be run to understand
how HLSL becomes console code, never as part of our build or runtime (user, 2026-12-04). The public Xbox docs are also searchable by
meaning through the `xbox-docs` MCP server (`.mcp.json`, https://docs.xbox.com/mcp: tools
`search_xbox_game_development`, `query_docs_filesystem_xbox_game_development`; public pages only,
including the D3D12.X reference; the local SDK docs stay the primary source).

## 4. State and next steps

*Kept short (user, 2026-12-08: one agent does the work; this section is not rewritten each
session). The living state is in the notes named here. Section 4 as it stood on 2026-12-07 is in
[archive/HANDOFF-section4-2026-12-07.md](archive/HANDOFF-section4-2026-12-07.md).*

As of 2026-12-13:
- **The plan.** [notes/larp-comparison.md](notes/larp-comparison.md) is the review against the
  references and the plan by impact:
  1. the title's events instead of inference (title hooks);
  2. textures by those events;
  3. two host queues;
  4. descriptor tables by the title's fills;
  5. the translated mode out of the runtime;
  6. one video memory budget.
- **Memory.** [notes/memory-plan.md](notes/memory-plan.md), section 5 ("Stale copies"):
  - runs 247-249 end at the PC's commit cap;
  - the F: page file was never made (F: has too little free space for its fixed 64 GiB).
- **The picture.** [notes/picture-audit.md](notes/picture-audit.md), section 13: the squares are
  in the live lit image #4bd4; the suspects are the sun mask t71 and the tile flags t380.
- **Frame rate.** [notes/frame-time.md](notes/frame-time.md) has the measurements.
- **The decompile and the lifter** are the lift worker's: [notes/decompile.md](notes/decompile.md).
- **Runs.** The runtime runs lifted programs only; the translated mode is out of it (plan step 5,
  2026-12-13). The translator stays for the lift worker, `am-shaders`, the prebuild and the tests.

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
  sampler reads 0, silently: check that a missing image is the cause before theorising.
* **Tiled deferred lighting rejects most samples by design** (each tile drawn once per class,
  depth "equal" picks the class): judge it by the samples passed summed over all its draws.

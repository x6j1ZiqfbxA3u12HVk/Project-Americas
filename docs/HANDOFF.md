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

*As of 2026-12-03 ~08:45 (the session ran through the night of 12-02/12-03 while the user slept).
No game or compile runs. All code is committed and built (release); tests pass (149). Installed
diagnostic variants: none. Runs this session: 1203-0349 to 0823 (logs kept in `logs\`). The last
run, 0823 (the race fix, levels on demand by default, window parts on): no crash, no loss, no
D3D12 error to 130,000 requests; 1,179 watched writes retried; RAM 0.4 GiB free and GPU local
12.5 of 14.6 GiB at its end.*

**The user's priority (2026-12-03): the memory plan first** (`docs\notes\memory-plan.md`): clean,
traced infrastructure for host memory before chasing render bugs. Done in steps: the ledger, the
bindings split, then each step of the plan behind a switch, measured, then the default.

### Where the game is
`run-game.ps1 -Start` presses A until the intro video draws, then every 3 s until 35,000 storage
requests (an "error loading" dialog takes another press), then nothing: the save goes on to the
intro cutscene ("NINE MONTHS AGO", pale and dark shots with red lights), which runs past 185,000
requests (run 0755); the pictures at 100,000-160,000 are all that cutscene. No run since 0728 lost
the device or skipped a program (`868f80d5` runs: the 17-program skip list of the night before is
not needed; the colours were not lost to it). The world itself was not reached by script this
session: to see it, press through the cutscene (a `-Start` that keeps pressing would skip it).

### Done this session (commits 7d17073 to the last of the session)
* **Memory ledger** (`memory_ledger.h/.cpp`, 1aeec40): every host GPU allocation (textures,
  targets, target copies, buffers, upload/readback buffers, lazy tiles, windows, scratch) registers
  kind, size, memory (video or RAM), title address and reason; it leaves when D3D12 destroys the
  object. The frame memory line: alive, peak and made-in-all per kind, and the **largest reasons
  alive**. `AMERICAS_MEMORY_TRACE=1` logs every make and release, `=N` only objects of N MiB and up.
* **bindings.cpp split** (no behaviour change, 1aeec40): `bindings_internal.h` (types, `Bindings`
  with its methods declared), `bindings.cpp` (table, samplers, misses, upkeep, releases),
  `texture_make.cpp`, `texture_uploads.cpp`, `texture_watch.cpp`, `view_formats.cpp`.
* **The title's "access violation writing" crashes were ours** (fixed): two threads writing a page
  our write watch had made read-only both fault; the first fault's handler lets the watch go, and
  the second found no watch and fell through to the crash filter (`write_watch.cpp` `on_write`; the
  crash line's new memory description showed a committed read-write page of a lazy-pool view, run
  0815). Now a fault on a page that is writable again is retried. Test
  `write_watch_lets_simultaneous_writers_through` crashes the test process without the fix. This
  was the crash class of runs 1202-2210, 2230, 1203-0334, 0721, 0815 (writing 0x58...-0x5c...).
* **Levels on demand** (default since this session; `AMERICAS_LEVELS_ON_DEMAND=0` turns it off;
  memory-plan step 2): a texture
  whose title memory holds only its smaller levels is a reserved texture with a heap of its own from
  the first held level, mapped on the host queue at creation; the view clamps there
  (`ResourceMinLODClamp`); uploads skip the other levels; when the title holds a larger level the
  texture is dropped and made again. The held-levels census (memory line "held levels") found
  2.9-3.2 GiB of 4.9-5.3 GiB of copies in levels the title does not hold (run 0733; jaxe measured
  2.2-3.0 GB). Runs 0749/0755/0809: texture copies 1.5 GiB at 100,000 requests (was 4.9-5.3),
  GPU local 8.3 GiB (was 14.1); later the budget keeps more textures (20,379 in 3.4 GiB) instead of
  dropping them; 3.4-4.1 GiB of levels not made; no loss, no crash, no D3D12 error.
* **CPU-path uploads have their own allowance again** (64 MiB of title bytes an upkeep): counted
  with the GPU path's 256 MiB they made a 512 MiB upload buffer at every busy upkeep (in flight up
  to 528 MiB, run 0809; 130 MiB after, run 0815). Indirect-argument buffers start at 64 KiB
  instead of 1 MiB (403 of them took 606 MiB).
* **Upload pools let go under pressure** (`trim_pools_under_pressure`, as jaxe's `residency.rs`):
  idle upload buffers when Windows signals low memory or less RAM is free than they hold; staging
  buffers when video memory is over budget (run 0733: 1.5 GiB let go).
* **Window parts** (`AMERICAS_WINDOW_PARTS=1`, 0acae6a, prototype): `OpenExistingHeapFromAddress1`
  opens 64 MiB parts instead of locking whole allocations (2.15 + 1.14 GB locked before, VMMap run
  0402). RAM free in the menus 6.3 GiB instead of 2.8.
* Diagnostics: DRED names the draws a lost device stopped at (b921d9a); host pipelines named by
  their console programs (66c71b9); the loss report (time, fence, memory, the unfinished
  submissions' programs); upload counts **by path** every 5 s; crash reports say what is at the
  faulting address (free/reserved/committed, protection, allocation); buffers waiting for the
  release thread on the memory line.

### Measured (the ledger, runs 0721-0809)
At the world's load: targets 4.0 GiB (1,190; they do not alias: 3.9 GiB summed, 3.8 covered),
lazy-pool tiles 1.4 growing to 3.9 GiB, textures (with levels on demand) 1.5-3.4 GiB, windows
1.6-2.6 GiB locked RAM, upload buffers up to 1.1-2.1 GiB of RAM, indirect-argument buffers ~0.6
GiB (403 of them: one growing buffer per host list allocator, kept). RAM fell to 0.13-0.6 GiB free.
**Upload paths:** in the menus every texture upload is on the CPU (lazy-pool memory: the
background video, 2.6-2.8 GiB per 5 s); at the world's load ~1 GiB per 5 s on the CPU because
window parts open memory only for GPU work ("not mapped"); the GPU path (read and detile on the
GPU) is nearly unused.

### Next, in order
1. **Look at the world itself with levels on demand** (default now): the script's pictures are all
   the intro cutscene; nothing failed in five runs, but no textured street was seen.
2. **RAM** at the world: still 0.2-0.7 GiB free at times. The release thread does not lag (run
   0809: "buffers waiting for the release thread" ~0). What is left: windows (1.6-2.6 GiB locked
   with parts), the title's own pages, shared GPU memory when video memory is full.
3. **Lazy tiles hold textures twice** (3.9 GiB at 185,000): every page the title maps for the GPU
   gets a raw tile and the texture in it a detiled copy too (memory-plan.md).
4. **GPU upload path** (memory-plan step 3): lazy-pool textures need their page copies refreshed in
   the same upkeep before a GPU-path upload (today the live check queues them for the *next*
   upkeep, and `take_lazy` caps pages per upkeep: check the pages are clean, else the CPU path);
   "not mapped" textures need their part opened and the page table flushed before the upload.
5. **Fonts:** in the menu capture (01:22, "COULDN'T AUTOSAVE") the body text has only glyphs with
   ascenders or descenders (Y l f t h P i Q g b y p); the x-height ones (a e o u n r s c m w) are
   missing, the heading font is whole. Glyph packers sort by height: a later band of the atlas is
   missing or stale. Not a hashed texture missing a CPU write (that check found 0, run 0733), and
   no copy was "not done". Next: find the atlas (an R8/BC4 texture the text draws read) and dump
   our copy against title memory.
6. **Menu bands** (same capture): rows of the background mixed from different video frames; fits
   reading the video's lazy-pool memory while the decoder writes it (uploads at the upkeep, not at
   the title's fence).
7. **GPU losses** (runs 0349, 0402, 0640: pixel program `15de80d5…`'s data-driven loops, guarded at
   4,194,304 passes; run 0706: an ExecuteIndirect of compute `03ff2b70…`) all came with RAM at
   0.2-0.6 GiB free; none since the pool trim and levels on demand. A lower loop guard is a
   translator change (ask the user).

### Older open items (from 2026-12-02, still open)
* Decision for the user: the GPU memory path redesign (a full recompile; prototypes in the lab
  showed `flatmem` -38 % ISA on bef880d5); frame rate CPU side (upkeep, live hash); brightness
  (exposure target 0xde826f000, PS `b0b580d5…`); NaNs in the light target; spiky meshes (character
  upper bodies); motion vectors; ray tracing (BVH instructions answer "no hit"); structured-form
  barriers in lane-mask loops; mesh dispatches over 65,535 groups; the legacy-multiply refresh.
  Details in git history of this file (commit abd2fdc and before).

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

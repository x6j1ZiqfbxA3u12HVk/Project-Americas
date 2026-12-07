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
| **Frame lab** (GPU experiments without a run each) | start a run with `-StopAtStorage 0 -Set AMERICAS_REPLAY=storage:95000[,AMERICAS_DEBUG_BUFFER=1]` (the first world frame after 95,000 storage requests; menus and fades are skipped); at that frame the game freezes; then `powershell -NoProfile -File scripts\lab.ps1 <command> [...]`: `frame [n]` (the frame re-translated and submitted, ~1.4 s), `shot <name>` (logs\lab\<name>.bmp), `dump` (every target, logs\lab\dump-k), `stats <texts>` (one replay; only the statistics of targets whose label holds one of the comma-separated texts, e.g. `0xdda540000,1x1`: means and peaks of finite texels, NaN / infinite / negative counts, a 1x1 target's values; `stats 0x` = all, no pictures), `upto <k> <texts>` (the matching targets zeroed, then a replay of only the first k draws and dispatches, then `stats <texts>`; names the k-th operation and the next: bisect which draw first writes bad values into a target), `reload <marker prefix>` (after installing a variant's DXIL in the cache; then `frame`, wait ~6 s for the pipeline, `frame` again before measuring), `count <text>` (occlusion + statistics per matching draw), `depth-always <text>` / `depth-normal`, `watch <text>` (the pixel probe on the next replay: user SGPRs, each table's V#s with their first floats and T#s decoded; the text is in the pipeline's description, i.e. a block word such as `03ff671a670b9453`, not the program marker), `debug` (debug-buffer slots), `set NAME=VALUE`, `resume [n]` (with n: the title runs n frames, then the lab captures that frame: for a captured UI or fade frame, and after variants that left NaNs in the frame's history), `quit`. src\runtime\d3d12x\replay.cpp |
| Pictures by numbers | `python -I scripts\picture-stats.py <bmp> [...]` (mean, colourfulness, grey/dark/bright shares; look at a picture only when numbers cannot answer); `run-game.ps1 -CaptureAtStorage 60000,95000` takes pictures at storage counts |
| Lab program variants | `python -I scripts\lab-variant.py <48-digit marker> list \| scale <f> \| const <v> \| misses <a-b> [skip] \| zero <k> \| set <a-b> <v> \| clamp <max> \| ftz \| ident3d [k] \| probe3d <k> [z] \| spinprobe [limit] \| current \| plainzero \| uniformwin \| restore` (compute programs too): a pixel program translated, its HLSL changed (output scaled, constant or clamped with NaNs to 0; image reads the binding table lacks read 1 at chosen sites; one site's image made missing; image reads at chosen sites return v), compiled with the SDK's dxc and installed over the cache's DXIL; then lab `reload <8 digits>`, `frame`, `frame`, `shot`. **Always `restore` before the run ends** |
| Shader service | A game run starts it in demand mode itself (only what the game asks for); do not start it by hand otherwise. By hand: `powershell -NoProfile -File scripts\shader-service.ps1` (demand mode) / `-Stop` / `-Status`; `-Everything` (the backlog: thousands of programs the game never asked for) **only when the user asks** (2026-12-03: compile only what is needed, the prebuilt `used` set) |
| Compile everything | `powershell -NoProfile -File scripts\prebuild.ps1` (`americas --compile`: shaders, compute, graphics and mesh pipelines in one program, live view; `-What all`: every program; `-What used`: only what the last runs used, `cache\d3d12\used.txt`; `-What used -TodaysForm`: those programs in today's translation, `<marker> all` on `current-form.txt`, the rest keep their older equivalent form) |
| Stacks of a hung game | `python -I scripts\stacks.py <pid> "C:/Project Americas/build/release/bin/americas_rt.map"` |
| Name addresses in a log | `python -I scripts\symbolize.py "C:\Project Americas\build\release\bin\americas_rt.map" <file>` |
| Read a run log (seconds) | `python -I scripts\analyze-run.py <log> [more logs] [--from-frame 2100] [--sections threads,queues,timeline,pipelines,device,targets] [--full]`: threads (`sample:`, named, grouped by wait and lock), unmet waits and their writer chains, the `trace:` queue timeline, skipped draws and `gpu timing:`, DRED, target dumps; names need the map of the build that ran (`<log>.map` beside the log wins; it warns when the map does not match) |
| One program's HLSL/DXIL | `C:\Project Americas\build\release\bin\am-shaders.exe translate <48-digit marker> --raw <dir>` |
| Disassemble a program | `am-shaders.exe disasm <marker or container prefix> --raw <dir>` |
| **Decompile** (docs/notes/decompile.md) | Lift: `am-shaders.exe lift <container hash prefix \| cs>` (console programs back to DXIL in `<cache>\shaders\lift`, `lift.tsv` says what stopped each). Proof: `python -I scripts\roundtrip.py` (every lifted program through the console compiler, `xbox-roundtrip.exe`: build it with `cmake --build --preset release --target xbox-roundtrip`; `roundtrip.tsv`, identical or the first differing dword; `--stage vs | ps` for graphics. Compiled programs are kept by the hash of their inputs and the tool in `<cache>\shaders\roundtrip`, shared by every run and worker: a run compiles only the programs whose DXIL changed; `--fresh` compiles all again). Lab: `python -I scripts\hlsl-guess.py <lift dir>\<name>.game.bin <guess.hlsl> ...` (HLSL guesses through the GDK's dxc and the round trip, side by side with the game's code). The GDK's dump of every container: `python -I scripts\xdump.py` (`cache\shaders\xdump`, `summary.tsv`). GDK tools only for understanding the compiler; never in the build |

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

**The console SDK docs** (`tools\gdkx-docs`, `gdkx-headers`): read to match behaviour; never copy;
name the page you used. Its tools (the Xbox shader compiler, `newbe_xs`) may be run to understand
how HLSL becomes console code, never as part of our build or runtime (user, 2026-12-04). The public Xbox docs are also searchable by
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

*As of 2026-12-06 (12-04 to 12-06: the decompile, plan agreed with the user 2026-12-04, much of it
while the user was away). No game run, lab or compile is running. All code is committed and built
(release); tests pass (150). Installed diagnostic variants: none. No game run since 12-04: the game
items below are as they were.*

### The decompile (current work; docs/notes/decompile.md has every rule and finding)
The user's direction: lift the console compiler's code back to the DXIL it came from, proven
bit-identical by the console compiler's round trip (`am-shaders lift`, `scripts\roundtrip.py`;
section 2, "Decompile"). Easy programs first; no measuring of identical ones; one batched recompile
only with the user's OK. Compute only so far.

**State: 2,111 of 2,682 compute programs lift; 240 come back bit-identical (none lost; the 2 "pc invalid" fail in the round trip too: the open bug).** Lifted so far, besides the
earlier list (straight code, EXEC regions, uniform and divergent loops, waterfalls, LDS, wave ops,
buffers, images, division and sin/cos expansions, the atomic optimizer):
* blocks the back end placed after `s_endpgm`, moved back in front of their join
  (`relayout_tail`; the older if/else relayout is `relayout_once`). Both keep a map to the
  original offsets (`origin`), which the program's descriptor-load list is keyed by;
* halves: d16 typed loads / stores (F16 resources), scalar and packed f16 arithmetic and compares
  (GFX10's high-half rules), `v_pack_b32_f16`, 16-bit shifts;
* `static const` tables (scalar and vector loads from the code), signed division by a constant,
  `v_perm_b32` byte moves, `v_cvt_pk_u8_f32` (`__XB_PackF32ToU8`), DPP quad permutes (quad reads),
  WaveActiveCountBits (`s_bcnt1` of a mask), texture atomics, gathers and samples with constant
  offsets, VCC branches that differ between lanes (WaveActiveAnyTrue);
* the back end's tail merging undone: an access after a uniform join through a descriptor that
  differs by path (`SKind::Choice`, `split_access`), and a uniform jump into another path's
  straight tail inside an EXEC region (`tail_copy`, after a retry with `kDupHint`);
* a divergent loop's exit inside an if ending at the latch;
* the atomic optimizer of a value that differs between lanes (`WaveActiveSum` + a whole-wave
  `WavePrefixSum`, wave_scan): each thread's own atomic again;
* `XB_GatherLevel` (`image_gather4_l`: `xbox.GatherLevel*` in the console form; four
  `sampleLevel`s at the texel centres in the PC form) and `__XB_UBFE` / `__XB_IBFE` (DXIL
  Ubfe / Ibfe, a variable width);
* one `s_endpgm` several paths jump back to (no loop: a return); a flag tested after a join (a
  register holding other data on the paths the flag sends away: undef there); a constant
  buffer's array at a row a lane chooses (`buffer_load idxen` of a CBV: `cbufferLoadLegacy`);
  a uniform bool in every bit used as data; carry-out adds; 64-bit compares with 0.

**Tools for the next agent:**
* `am-shaders lift cs` lifts all compute programs into `cache\shaders\lift`. The round trip reads
  that folder, so do not lift there while it runs. `lift <hash prefix> --raw <dir>` lifts one
  program into a scratch folder.
* `python -I scripts\roundtrip.py [dir]` runs the round trip. A program compiled before with the
  same inputs comes from the cache (`cache\shaders\roundtrip`), so a run costs only the programs a
  change touched (all 2,154 compute programs compiled: about 80 minutes). Keep a copy of
  `roundtrip.tsv` before a change and compare after: no identical program may be lost.
* One program: `xbox-roundtrip.exe compute X.dxil X.rt.bin X.rs`, then compare from byte 24 on;
  llvm-mc (`tools\llvm-amdgpu-23.1.6`, `-mcpu=gfx1030`) disassembles both.
* `scripts\hlsl-guess.py` sends HLSL guesses through the GDK's dxc and the round trip, beside the
  game's code.
* `cache\shaders\xdump` holds the GDK's dumps (`dynamic/bound_descriptor_loads`, the disassembly).

**Next, by how many programs each stops (first thing met, 2,111 lift):**
1. Structured and constant buffers from the heap (202). The console code does not depend on the
   stride or size (lab), but the PC form needs the real one. **Needs the user's decision:** take
   it from the game's descriptors at bind time, or lift the console form only (for the round
   trip) and leave the PC form waiting.
2. Ray tracing (PSV kind 16, 64): RayQuery's traversal; large.
3. Loops and layouts: a loop entered under a partial EXEC (27: far-placed then-bodies reached by
   `s_cbranch_execz 2; s_branch N` and jumps back into them); `s_cbranch_execz` back to a loop's
   tail above its header (21: the back end rotated and duplicated the loop); EXEC widened to part
   of a region's skipped threads (16).
4. A `Buffer<T>` read with `s_buffer_load` (19): not what a uniform index gives in the lab
   (`buffer_load_format`); find the source form (a GDK intrinsic?).
5. The open bug in decompile.md (2 programs, "pc invalid": a handle used where it does not
   dominate). Smaller: undecodable instructions (12); division steps used by image loads (about 30);
   `image_sample_lz` with 16-bit data;
   16-bit LDS accesses (13: `ds_read_u16`, `ds_write_b16`); `s_cselect_b64` on an unknown
   condition (7); `v_movrels` / `v_movreld` (11: indexed register arrays); `s_abs_i32` (5).
6. Lifted programs that differ (about 1,850). Causes seen: the order of independent values and
   registers in larger programs (the layout rules); half dot products the game keeps packed
   (`v_pk_mul_f16` / `v_pk_fma_f16`) where ours come back scalar (try `__XB_V_PK_MUL_F16`,
   `__XB_V_PK_FMA_F16`, `__XB_V_DOT2_F32_F16` in the lab); a udiv and urem expanded twice; the
   game spilling to scratch where the round trip does not.
7. The `XB_GatherLevel` PC form is unchecked on the GPU (a level halfway between mips, the
   sampler's own LOD clamp); cubes have no PC form yet.

Then the other stages: pixel, vertex, and merged stages split back into one DX stage each.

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

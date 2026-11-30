# Handoff: Project Americas

Project Americas runs the Xbox Series build of Grand Theft Auto VI natively on Windows: the game's
x86-64 code runs in our process; we supply the console libraries (HLE), a D3D12.X layer on the
host's D3D12, and a shader translator (console RDNA 2 programs to HLSL, compiled to DXIL). Design:
[PLAN.md](PLAN.md). Everything before 2026-11-30 22:30 is in
[archive/HANDOFF-2026-11-24-to-11-30.md](archive/HANDOFF-2026-11-24-to-11-30.md): look things up
there with grep when needed, never append to it, never read it whole.

This file has five parts, kept in this order and short (under ~350 lines):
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
3. **Check the reference before guessing.** `ref\` (git-ignored) holds working references for this
   same game (section 3 says where things are). **Whenever a cause is not clear after one look, a
   fix did not work, or before any change to how the console's GPU, memory, queues or shaders are
   modelled: read how the furthest reference does it, first.** Write in the notes what it does
   and whether we match. A smart method there: implement it ourselves, our own code. Never copy
   code, never run its executables, never name the references in anything we produce (code,
   comments, commits, this file): say "the reference".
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
    and the next steps, commit.** This file stays under ~350 lines: delete what is no longer true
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
| Prebuild | `powershell -NoProfile -File scripts\prebuild.ps1 -What wanted` (compute, then graphics) or `-What graphics` |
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
never name in what we produce, never run its executables.

## 4. State and next steps (replace this section every session)

*As of 2026-11-30 ~23:00.*

**Where the game is:** it boots, runs the menus by script, loads the world (32 GiB cap; ~17 GiB
peak) and starts the intro cutscene; the 2D parts draw. The 3D world was black because the world's
mesh programs read their meshlet data through the game's own GPU page mappings onto the *lazy* part
of the physical page pool (7.6 GiB, committed on touch), which our GPU page table did not map.

**Since bde0b30 the lazy-pool pages the GPU maps have copies in video memory** (gpu_memory.cpp:
`lazy_window`, `take_lazy` + `record_lazy_copies` at each page-table flush, the lock released while
copying; as many as the card has room for, DXGI's budget less a 512 MiB reserve). Runs no longer
freeze (both freezes tonight were lock cycles, found with `scripts\stacks.py`). With the copies,
**the world's mesh programs now get real meshlet data and the device is lost at the world's first
frames**, in the world's first mesh lists (DRED: the GPU stopped at a direct `DispatchMesh`, op 42,
in lists of many in a row; the pipelines there have mesh program `03ff73111a9829d6`, pixel
`03fe193912de6ae1`, DispatchMesh(52,1,1)). Four runs tonight, each lost the device there:
* 2232: TDR in a DispatchMesh (with the old meshlet probe variant; restored since);
* 2246, 2252: page faults at **different addresses each run** (0x7fbf01000, 0xf86ff0e8000), far from
  every lazy-pool copy and every logged window: an address computed by the GPU, not a buffer of ours;
* 2308 (copies capped at 3 GiB, video memory not full): `0x887a0007` device reset, no breadcrumbs.
So it is **not video memory pressure**. Mesh programs reach memory only through bounds-checked views
(the page table's windows, the null view for unmapped pages) and the binding table (bounded
lookups), so a fault at a random address points at a descriptor taken from outside the valid range
(an image/buffer index that is garbage now that these programs run their real path), or a driver
fault on our DXIL.

**Video:** the intro video came out green in run 2226 (texture uploads read the lazy copies, which
the game's own CPU writes never reach). Fixed in bde0b30 (such textures are uploaded from title
memory itself): confirmed by the user (the video plays normally).

**Run 2311 (narrowed GPU validation of `03ff73111a9829d6`'s pipelines,
`logs\run-1130-2311-gbv-03ff7311.txt`):** no validation error at all, then `0x887a0007` with no
breadcrumbs. Right before it the driver itself was failing: compute pipelines refused with E_FAIL in
0 ms, `cannot open the allocation ... for the GPU` (OpenExistingHeapFromAddress), process commit
19 GiB with a 1.5 GiB working set (heavy paging on 16 GB). So two suspects remain, not yet told
apart: (a) the mesh programs' real path (bad descriptor indices), (b) the system running out of
memory/driver resources once the world's mesh work starts.

**Run 2321 (`logs\run-1130-2321-skip-mesh-draws.txt`, every console mesh draw skipped with the new
`AMERICAS_SKIP_DRAWS=GraphicsPipelineStateX`):** the device was still lost, later (ExecuteIndirect
#262,144, frame ~2537): a hang with a page fault at GPU 0x366ab10000 in a **compute** dispatch,
program `18af80d536edfe03` (265x1x1). So it is not the mesh programs alone: since the lazy-pool data
became visible to the GPU, world work of several kinds faults at addresses no buffer of ours covers.

**Found after that (gpu_memory.cpp `gpu_maps`):** the video fix (bde0b30) made
`gpu_sees()` answer no for lazy-pool copies, and the copy path (`gpu_reaches`, list.cpp) used it too:
console copies out of lazy pages then ran **on the CPU from stale title memory**, putting old bytes
over what GPU work had written (culling counts, indirect arguments: the kind of garbage that sends
programs to random addresses). Copies now ask `gpu_maps()` (lazy copies count) and run on the GPU;
texture uploads still ask `gpu_sees()`. Runs 2330 and 2333 after it (`logs\run-1130-2330-*`,
`-2333-reset-debug-layer.txt`) still lost the device during the load, but as **`0x887a0007` (device
reset) with no list of ours in flight and no debug-layer error at all**: the GPU was reset from
outside our work (another program's GPU work timing out: a browser video was playing; our video
memory use, 11-14 GiB, crowds the card). Runs ended `0x887a0006` (page faults) before the fix.

**With the GPU to itself (runs 2339, 2342):** `0x887a0006` page faults at random addresses
(0x9fb666ea9000, 0xe748bfe80000), DRED stopping at the same place every time: operation 32-33 of a
226-operation list, a direct `DispatchMesh`. **Cause found by reading the reference (997a20a):** our
mesh translation wrote each primitive's three vertex indices as they came; a primitive naming a
vertex past the declared count, or one no lane writes, has the host read a vertex nothing set. The
reference culls those. Now ours does too (`AM_MS_WRITTEN`), and lanes past the declared counts export
nothing (`AM_MS_PRIMS`, `AM_MS_VERTS`); test `translate_mesh_exports_stay_within_counts`. With zeros
in the meshlets (before the lazy copies) every index was 0, which is why it never showed.

**Next steps, in order:**
1. **Recompile the mesh programs** (every mesh program's text changed): first the 627 the runs used
   (the 48-digit markers in `cache\d3d12\graphics-recipes.bin` whose DXIL is a mesh program), then the
   rest when idle (the service finds them "from an older translation" by itself). Then
   `scripts\prebuild.ps1 -What graphics` (their pipelines change). Heavy: ask the user or do it
   while they are away.
2. Then a world run, `-Set AMERICAS_PIPELINE_STATS=1,AMERICAS_DUMP_TARGETS=1`: `stats:` lines and
   `target-*.bmp` show whether geometry reaches the G-buffer.
3. **What the reference does that we do not (rule 3), for the lazy copies:** it records which pages
   GPU work wrote, copies those writes back to title memory after the submission (its shadow copies'
   `gpu_writes`), and never re-uploads a GPU-written page from stale CPU memory. Our copies keep GPU
   writes only on the card. Port that idea (own code) once the world draws.
4. Then speed (1-3 fps): `AMERICAS_GPU_TIMING`, `AMERICAS_SAMPLE`.

**Installed diagnostic variants:** none (the meshlet probe of `235180d5…` was restored to the
original; the probe is kept in `cache\shaders\bench\235180d5…probe.dxil`).

**Other open items:** 6 mask-form mesh pipelines AMD's compiler crashes on (translate them as lanes
as threads; `cache\d3d12\prebuild-skip.txt`); the shader service's backlog (thousands of pixel
programs "from an older translation": run it when not testing); dropped textures past the VRAM
budget wait for the GPU; the console's ray-tracing structure builder (off).

## 5. Lessons (durable)

* **Shells:** PowerShell 5.1: no `&&`; `2>&1` on native programs makes red errors (use `cmd /c "... 2>nul"`);
  `env.ps1` sets `$ErrorActionPreference='Stop'`. The Bash tool's directory resets per call.
  **Never write code through a Bash heredoc** (`\n`, `\\` get mangled): use the Edit/Write tools,
  or a Python script written with Write.
* **Long waits:** use a Monitor with an until-loop or `timeout N tail -F log | grep -m1 <pattern>`;
  never poll with no-op calls.
* **Console GPU programs:** each starts with a 24-byte marker (`am-shaders` finds programs by it);
  decode by control flow, not linearly. Mesh programs are merged stages: 8 system SGPRs, the
  console's 8, then root parameters from s16; vertex/pixel from s8. Compute programs over 16 user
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
  runs (hence `--prebuild`). Its compiler crashes on some wave-masks programs and on
  `IsHelperLane` with wave reads; a crashed pipeline is listed and never retried.
* **The launcher never uses `thread_local`** (its TLS block is the title's); console objects never
  have C++ vtables (offset 0 is the console's); thread start/exit runs under the loader lock (no
  waits on our locks there).
* **Logging never blocks on the console** (its own thread since df13e5b): a console that stops
  reading froze whole runs before.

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

*As of 2026-12-01 ~23:45. Last commit fc58025. Nothing running; shader service stopped.*

### Where the game is
Boots, menus by script, the world loads and **runs without losing the GPU** (fixed today: 64-bit
image atomics, helper lanes in masks-form pixel programs, 32-bit cmpswap width). The G-buffer and
shadow maps draw, but **the screen is dark**: the HDR lighting target stays almost black (see
"The dark world" below). Video memory runs full in the world (~13-14 GiB; textures dropped).

### What the user asked for, in order (open)
1. **Fix every compile failure ("whatever it takes")** - in progress, see "Compile failures".
2. Then **the black/dark screen** (lighting).
3. Merge the shader service (`am-shaders serve`, the window every game run opens) into the same
   compile code as `americas --compile` ("one compiler for everything").
4. Video memory: count the ~8 GiB of resources not yet counted live (gpu_memory.cpp windows and
   lazy-pool copies, device.cpp, list.cpp), then free what should not stay.
5. Rule from the user: **build for this PC first** (i7-7700K, RX 9060 XT RDNA4, 16 GB, no ReBAR):
   use its features for speed, fallbacks for other hardware later.

### The compile (`scripts\prebuild.ps1` = `americas --compile [all]`), built today
* Supervisor + worker process (runtime/compile.cpp). Shaders, compute, graphics and mesh pipelines
  run **together** (core/compile_state): a pipeline is built as soon as its programs are compiled;
  one slot pool (a hardware thread each) for DXC and AMD's driver; a free slot goes to the item
  the game asked for first (`cache\d3d12\requests.txt`, written by runs from today on via
  `note_request`; empty until the next game run).
* Step 1 re-translates every wanted program and every linked `<ps>~<ms>` one and compiles only
  what changed (keys in `.src`; `same_source` accepts the service's `-o3` suffixes).
* Dashboard (core/progress): per kind done/total, new, built before, failed, time left; rows cut
  to the window width; "now", "last", failures. Every failure with its reason in
  `logs\compile-failures.txt`. Logs: `logs\compile.log`, `logs\compile-supervisor.log`.
* After a **caught AMD compiler crash the worker exits (code 4)** and the supervisor starts a new
  one: the driver keeps its locks after a crash and every later compile hung (that was the "hang").
* Skip lists: `cache\d3d12\compiler-crashes.txt` (exact pipeline hash, retried when the DXIL
  changes; backup of the old list `compiler-crashes.txt.bak-1201-2215`), `prebuild-skip.txt`
  (names + time, retried when its programs change).
* `run-game.ps1` may run beside a compile (only another game run blocks it).
* Deleted today (user's request): 35,667 unreferenced files (5.9 GiB) in `dxil\by-source`.
  AMD's `%LOCALAPPDATA%\AMD\DxcCache` (5.9 GB) is the driver's; left alone.

### Compile failures: 15 pipelines (32 with state variants) at the last full compile
* **3 refused by D3D12** (graphics 5e1f/bdf2, acf0/b741, mesh f031/310f): blending enabled on
  integer targets. **Fixed in `legal_blend` (fc58025), not yet confirmed by a compile.**
* **12 genuine AMD compiler crashes** (each crashed again alone): mesh 14da/b2fc, 53cf/07c6,
  53cf/081b, 5d05/246b, 60f3/185d, 6f86/9299, 6f86/e087, c031/9299, c031/e087, d57b/43f3,
  d57b/a219 (all with linked pixel programs `<ps>~<ms>`), and graphics 6aac/8aef.
* **What the mesh crashes need** (shrunk repro of 9299~c031, 6,672 statements -> 30): all of
  (1) our `s_wqm` translation `x | QuadReadAcrossX/Y/Diagonal(x)`, (2) EXEC started from
  `SV_Coverage` (`s[126] = 0u - uint(am_in.am_cov != 0u)`), (3) the `am_sload4` scalar loads.
  Remove any one and it builds. **Not the cause** (each tried): DXC -O0..-O3, our own goto-form
  DXIL, spin-guard `return`s (a one-exit guard like the reference's was tried), the deep early
  `AM_END(); return;`, GetAttributeAtVertex (every crashing pixel program uses it, but removing
  it does not help), discard, ballots, outputs. Simplifying only the entry `s_wqm` (to all ones)
  or only the later ones (s_wqm of the live mask after discards, `s[64] &= ~exec`) still crashes.
* **Next ideas, in order:** (a) start EXEC with every lane on (helper lanes live, as the
  reference counts them; D3D drops helper lanes' writes and exports), so `s_wqm` of the entry
  mask is the identity; (b) compute whole-quad masks without QuadReadAcross (e.g. from a ballot
  of the quad's lanes); (c) look at what the scalar loads do there (am_sload4 = raw loads through
  `ResourceDescriptorHeap`). Test each on the repro first, then on all 11, then graphics
  6aac/8aef separately (its pixel program 8aef has no GetAttributeAtVertex).
* **Repro and tools:** `C:\Project Americas\research\amd-crashes\1201-shrink\` (min9299.hlsl,
  the c031 mesh DXIL, shrink_crash.py, features.py, cutline.py). One pipeline against AMD's real
  driver: set `AM_PIPELINE_MS=<ms.dxil>`, `AM_PIPELINE_PS=<ps.dxil>`, run
  `am_tests.exe d3d12x_mesh_pipeline_from_files` (CRASH / ok, ~3-10 s; `AMERICAS_D3D12_DEBUG=1`
  gives D3D12's message for refusals). Linked HLSL: `am-shaders translate <ps48>~<ms48> --raw <dir>`.
  DXC: `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe -E main -T ps_6_6
  -HV 2021 -O3`. One item through the real compile path with the debug layer:
  `AMERICAS_COMPILE_WORKER=1 AMERICAS_COMPILE_ONE="mesh <ms16> / <ps16>" AMERICAS_D3D12_DEBUG=1
  americas.exe --compile` (overwrites logs\compile.log).
* The research report `docs\research\amd-compiler-crashes.md` has the earlier analysis (causes A
  and B are fixed: mask_kinds now resolves "number read" conflicts, 1,213 -> 429 masks-form
  programs; linked programs are rechecked).

### The dark world (after the compile work)
Full-frame target dumps (`AMERICAS_DUMP_TARGETS=1`, now every target, no limits;
`AMERICAS_TRACE_FRAMES=<frame>` adds a later frame): G-buffer full, shadow maps full, HDR light
target nearly black, everything after it dark. Earlier notes: textures that were not made read
as black (video memory full), the light passes draw (masks checked), use ring probes (not
first-N) when probing shaders. Check the lighting pass's inputs that were not made.

### Other open items
* The lanes form's pixel programs may spin in a helper-lane waterfall (`am_first_on`): changing
  it recompiles ~11,400 programs: ask first.
* Mesh dispatches over 65,535 groups (split them); the spiky meshes; the lazy copies' GPU
  write-back; speed (async compute etc., `docs\research\vram-and-amd-features.md`).
* Masks-form pixel programs need SM 6.7 (`[WaveOpsIncludeHelperLanes]`).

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
  runs (hence `--prebuild`). Its compiler crashes on some wave-masks programs and on
  `IsHelperLane` with wave reads; a crashed pipeline is listed and never retried.
* **The launcher never uses `thread_local`** (its TLS block is the title's); console objects never
  have C++ vtables (offset 0 is the console's); thread start/exit runs under the loader lock (no
  waits on our locks there).
* **Logging never blocks on the console** (its own thread since df13e5b): a console that stops
  reading froze whole runs before.

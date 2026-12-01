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
   Never copy code or text, never run either's executables, never name the references or the
   SDK in anything we produce (code, comments, commits, this file): say "the reference", "the
   SDK docs".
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

*As of 2026-12-01 ~02:20.*

**Where the game is:** it boots, runs the menus by script, loads the world and starts the intro;
2D and the intro video draw. The 3D world has never drawn: the GPU hangs at the world's start
(script steps 25-29) in every run.

**Done this session (committed):**
* Rule 3 and CLAUDE.md: read the SDK docs' page on a feature first, then the reference.
* Cleanup (~12.9 GB) of old translator versions, old DXIL, sources and archives (see PLAN).
* DRED names every Dispatch, ExecuteIndirect and DispatchMesh in its report, by the recording's
  debug name (`am list N`; DRED gives a reset list's address as 0 and kept no marker texts here).
* Lazy pool chunks the card's memory has no room for get their copy in system memory the GPU
  reads over the bus (a custom heap, sized by DXGI's shared budget) instead of reading zeros.
* Host textures are checked against the video memory budget DXGI reports before each is made
  (one that does not fit waits; the oldest go). Bursts went 1 GiB over the budget at the world's
  start before.

**What the runs of 2026-12-01 showed (logs `run-1201-*`):**
* Every loss is a GPU timeout (Windows live dumps `C:\Windows\LiveKernelReports\WATCHDOG\*.dmp`,
  bugcheck 0x141 in amdkmdag.sys, one per run; read with cdb, PLAN's WinDbg row). The PC's
  display freezes for seconds each time: runs only when the user is away.
* DRED stopped twice at mesh pipeline `41b870cd57471866` (mesh program `f40880d5…`, runs 0046,
  0126), with page faults at addresses no allocation ever had (`0x44a2a48000`, `0xdb33754fd000`:
  DRED lists none, live or freed). Once at an ExecuteIndirect (run 0119).
* Not the cause: video memory over budget (run 0119 held 2.5 GiB under it, still hung); the split
  program `24ea…` (skipped in run 0133, still hung); 41b8 alone (skipped in run 0052, the GPU hung
  later anyway, `0x887a0007`). With GPU-based validation on 41b8's lists (run 0059, debug layer on)
  there was no hang and no validation error, but the run was far slower.
* Checked and not a cause: texture view dimensions (title-memory textures are bound only as
  2D; the GPU's own 3D and cube textures get views of their kind); zeros from lazy chunks
  without a copy (run 0155 had none, still hung); 41b8's mesh program's image reads (a variant
  with them off, run 0146, still hung there); the wave size (AMD's compiler runs these mesh
  programs wave64: RGA's ISA, `s_and_saveexec_b64`, `exec_hi`; `[WaveSize]` is not allowed on
  mesh shaders). With 41b8's pixel program's images off (run 0158) the GPU hung earlier, at a
  barrier after another mesh pipeline, `29755f6e3c773fcc`, and a dispatch of `178680d5…`.
* So the hang moves between mesh pipelines and draws (earlier draws of 41b8 in the same list
  finish); DRED's arrow is only the first unfinished operation, later ones may be running.

* **RGD captured the hang (run 1201-0207, `logsgd\world-start.rgd`, report
  `logsgd\world-start.txt`):** a **page fault** at `0x6700bec000` (no resource there) in a
  mesh program's raw buffer loads (`buffer_load_b32/b64/b96/b128 ... offen`) whose descriptors
  come from our heap: page-table entry -> window index (0xFFFF when 0) -> `s_load_b128` of the
  heap slot at index*32. So a **window slot's descriptor points at memory that is gone**
  (a freed window buffer, or a slot holding something else). Pixel waves also faulted on
  image_load/image_atomic_max/image_sample_lz 3D in the same pipeline (PSO 0x6c58baf19d72db0).

* **The register parse (`logs\rgd\world-start-full.txt`, 350 MB, done) shows every descriptor the
  faulting waves hold is a valid window or texture** (bases 0x20d3c0000 the pool, 0x3e69c0000 the
  2.1 GiB window, lazy chunks, a 3D R8 80x45x64 and a 2560x1440 R32G32 target), all inside
  resources RGD lists; the odd-looking s[68:71] values are EXEC masks (register reuse). The
  fault VA 0x6700bec000 lies ~16x above every resource the run ever had (highest end
  0x6ed440000). So the faulting access used a descriptor no live wave still holds.
* **Found and changed (2026-12-01 ~02:20, built, unit tests pass, not yet run in the game):** our
  shader-visible heap (65,536 slots) wrote only slot 0, the windows (1 up), texture views (top
  down) and the null view; every slot between held whatever the memory held. A program that
  reaches an unwritten slot gets a garbage descriptor: loads at addresses no resource ever had,
  as in every run's fault. All slots now start as the null view (gpu_memory.cpp `start`).
* **Run 1201-0223 (`logs\run-1201-0223-null-heap.txt`) with that: still lost, same place** (DRED:
  DispatchMesh of mesh pipeline `b78ad45280868cde`, 8 groups; page fault at `0x52856a405000`,
  again an address no resource has). So unwritten heap slots were not the cause (the change
  stays: it is correct initialisation).

**Next steps, in order:**
1. The fault addresses are random and far above every resource: look for 64-bit addresses built
   in the mesh programs from title data and used without going through the page table (root
   views in the mesh root signature have no bounds check: the binding table u0 / any root UAV
   indexed by a title value), and at descriptors the CPU rewrites while the GPU may still read
   them (texture view slots reused by `allocate_view` while earlier work is in flight).
   Re-parse with registers (done for the 0207 capture, see above; for a new capture): `rgd.exe --parse logsgd\world-start.rgd -o <txt> --raw-gpr-data -e
   --all-disassembly --all-resources` (slow, ~minutes): the faulting waves' s[40:51] give the
   descriptor's base and which slot. Then find what freed or replaced that window's buffer
   (windows in gpu_memory.cpp; lazy chunk copies; windows over title allocations, e.g.
   "window 84 over the allocation at 0x100330000"). Run `toolsdts\...\scripts\AddUserToGroup.bat`
   as Administrator (ask the user) so RGD records resource names and the VA timeline.
2. Fix that lifetime; capture again with RGD (PLAN, local tools) to confirm.
3. Mesh dispatches over 65,535 groups: split into several dispatches with a group offset (we skip
   them now; the console runs them, SDK docs).
4. As before: the reference's GPU write-back for the lazy copies; the masks-form programs AMD's
   compiler crashes on (`cache\d3d12\compiler-crashes.txt`); speed.

**Shader service:** running, on demand (the game's requests); stop it for measured runs.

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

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

*As of 2026-12-01 ~19:05 (the user asked for work through the night and day, across sessions).*

**Where the game is:** boots, menus by script, the world loads and runs without losing the GPU
(64-bit image atomics, helper lanes and 32-bit cmpswaps fixed earlier tonight; old DXIL of those
recompiles in `cache\shaders\bench\{atomic64,helper-lanes,cmpswap32}-before`). The G-buffer and
shadow maps draw. **The presented image now shows the sky and fog** (grey-blue, a horizon band;
run 1201-0616, `target-80-2560x1440-f24.bmp`) instead of black, but the **world's lighting is
still missing** (HDR target mostly 0, a lit horizon strip and some magenta garbage at the bottom).

**Done tonight (committed 520e5b6 and before):**
* **Depth with stencil as two planes** (layout.cpp `texture_layout`): the depth plane (4 bytes,
  formats 19-22 and 44-47; 2 bytes, 118-120), then the 8-bit stencil plane, each its own
  subresources (SDK texture-layout page: DEPTH and STENCIL planes). Test in
  `d3d12x_texture_layouts`.
* Copies take each subresource's element size; texel copies read a depth texture's plane through
  a shader view (`depth_plane_view`, kinds 6-9; 1- and 2-byte elements written masked);
  **CopyTextureRegion between two GPU-written textures runs host to host through a buffer**
  (`gpu_copy_host_region`). The main depth's depth plane (format 19) into an R32 texture is now
  copied every frame: that brought the sky/fog back.
* Diagnostics: views of depth textures, T#s and copies into depth memory, the depth state of
  pipelines drawing into a 16-bit depth with stencil (each distinct one once).
* Depth **twins** (`host_depth_twin`) and the **plane pass** (list.cpp `record_plane_pass`: twin
  to depth plane, depth = code x 0x37800080, when a twinned depth is bound as a target); XG
  `GetResourceLayout` with both planes; a registry of GPU-written textures by address
  (`gpu_texture_at`, `gpu_texture_covering`); diagnostics (texture UAVs, root views, T#s and
  copies into depth memory, views made before a depth texture; the indirect trace names draws
  that drew).

**The lighting, where it stands (runs 1201-1752..1847).**
* **Fixed this evening:** a T# the title builds for a GPU-written texture before the GPU's first
  write to it now makes and binds that texture (it was made from title memory and kept: the
  lighting's R9G9B9E5 views of its R32_UINT results read zeros at every size); 1D GPU textures are
  2D textures of one row on the host (shaders use 2D T#s; the 4096x1 and 16x1 tables read zeros).
  After both, no texture is made from title memory over a GPU texture any more (log line
  "a texture from title memory over GPU texture" is the check), the light target went from ~10% to
  ~42% non-black and its peaks from 0.007 to ~1.0, and the tone-mapped 2560x1440 targets show
  depth/fog structure instead of a flat grey.
* **What the light passes do (settled with probes):** per material class two pipelines
  (variant 1 and 2) draw all 240 tiles; the VS keeps a tile when its class bit is set in the
  20x12 R32_UINT mask and the R8 mask's bit `(s23 >> 4) & 31` is clear. The R8 mask is 1 in every
  tile and 3 in some: variant 2 lights those tiles (variant-2 PS probes ran on world pixels with
  the right class depth). So the passes and masks work. The compute light passes
  (`2de780d5...`, `be0880d5...`) get 0 groups because no tile has class 6 in this scene.
* **Open: the world is still very dark.** The variant-2 light PS of class 7 output exactly 0 on
  sampled top-of-screen pixels, where its 8 G-buffer/depth loads all read 0 (sky?); a sample at
  (960,760) also read 0 from every G-buffer texture and depth 0 while the class plane said 7
  there. Those samples were taken BEFORE the two fixes above; redo them now. Its scale `s[11]`
  (first dwords of a buffer at table+672) is 1.0, not the cause.
* **The final 4K image works in late frames** (run 1922, ring probe): the upscale
  (`5c2f80d5...`, bicubic, its constants 2560/1440) samples the tone-mapped R10G10B10A2 target
  (about 0.19) and its 4K output is 98% non-black, a flat fog grey. Its zero reads seen earlier
  came from the first frames (loading), see the probe caveat. The scene inside the fog is too
  dark: the light target averages ~0.0004 (peaks 0.02-0.04) in world frames.
* **Probe caveat (important):** probes that keep the first N invocations (a counter that stops)
  record the loading frames, not the world. Use a ring (`slot = base + (n & 15)`) so the report
  shows the latest frames. The light-shader conclusions above taken with first-N probes (class 7
  variant 2 "outputs exactly 0", the top-row G-buffer zeros) may be from early frames too; the
  later lower-screen probe read real G-buffer values. Redo them with rings.
* **Samplers (fixed):** S#s whose host samplers are identical share one heap slot (the heap holds
  2,048; one slot per distinct S# words could fill it, after which new S#s were never added and
  their samples read 0). A full heap is logged.
* **The reference repos (ref/):** `VIctory-7900XTX-main` and its siblings (Rust) reach the game
  world; `VICL-main` (C++, added 2026-12-01) reaches the main menu only (its docs, 2026-12-01),
  so it has nothing yet for the world, lighting or post-processing.
* **The user's direction (2026-12-01 evening):** short runs only; stop a run as soon as the
  screenshots answer the question.
* Shadow maps, castable textures, depth T#s: as in the commits of the day (see git log).

**New diagnostics this evening:** `AMERICAS_WATCH_TEXTURE=<hex | WxHfF>` (with the debug
buffer): a GPU texture's first texels after every command; changes are told per list, but lists
run in parts that interleave, so the named command is only a hint. `AMERICAS_WATCH_TSHARP=WxHfF`:
how T#s of that size and format are bound. Skipped draws name their pipeline once
("draws skipped"). Script captures of 10-bit images are saved too. Probe pattern: a slot counter
`am_atomic(2u, 0xFF00003FFFC0, 1u, 0u)` and a position filter; scripts in the session scratchpad.

* **Pipelines at the world's start (fixed in part, c52dda0):** the world asks for ~1,000 new
  pipelines at once; they were made on 2 fixed threads each (graphics/mesh and compute), so
  4,000-6,000 mesh draws and ~600 draws were skipped while they queued, and the dumped world
  frame (about 30 frames in) was missing geometry. The makers now use every CPU thread (below
  normal priority). Also run `scripts\prebuild.ps1` after runs that noted new
  pipelines ("for the next prebuild"): the library then has them from the first frame. Judge a
  world frame only once "skipped so far" stops growing.
* **Texture uploads (measured, not changed yet):** the GPU already detiles textures from title
  memory it reads directly (`gpu_uploads_on`); per 5 s about 300 MB are new textures, 200-800 MB
  are marked by GPU writes or page mappings (streaming), 150-250 MB by the CPU's checksum "live
  check". Ideas: DirectStorage requests write straight into the destination texture (the
  destination is known at the request), and fewer checksum rounds. Measure the CPU cost first
  (`AMERICAS_SAMPLE=10`).

**Next steps, in order:**
1. **The dark world:** the light target averages ~0.0004. With ring probes, in one run: the
   variant-2 light PS's inputs and outputs at world pixels, its light-loop terms, and the fog
   pass's inputs (is the fog too dense, or the light too weak?).
2. Check the screenshots reach the world frames (the script's captures end before them in short
   runs: extend the script or capture later).
3. The main depth (format 19, flags 0x1800006) also gets a UAV (view format 41, R32_FLOAT): a
   compute writes its depth plane. Not twinned yet; needs "written since" tracking.
4. The magenta garbage at the bottom of the HDR target, the spiky meshes.
5. Mesh program `c03180d5a211ff03` "not made", mesh dispatches over 65,535 groups, the lazy
   copies' GPU write-back, speed (see the research).
6. **The lanes form's pixel shaders may have the helper-lane loop too** (`am_first_on`): ~11,400
   recompiles: ask the user first.
7. **User rule (2026-12-01): build for this PC first** (i7-7700K, RX 9060 XT RDNA4, no ReBAR).

**Research done, not acted on yet (2026-12-01; read the report before starting its work).**
Three reports, each ranked, each with files/functions, gain and risk. Each item is still a
proposal unless marked done here. Strike items off here as they land.
* [`docs\research\vram-and-amd-features.md`](research/vram-and-amd-features.md): video memory
  and this card's features (no resizable BAR here; SM 6.8, enhanced barriers, tiled resources
  tier 4, 8 compute + 8 copy queues).
  - Done: its #1 in another form (lazy copies are now sparse, tiles only under mapped pages).
  - Open: **#2, async compute and copy queues** (all six console queues run on one host queue
    today; phases A-E in its section 3). #3 textures placed in heaps, dropped by last use, no
    fixed caps. #4 upload rings, `CREATE_NOT_ZEROED`, batched barriers. #5 the GPU writes fence
    and memory values itself. #6-#14 (target aliasing, sparse texture mips, native FP16, residency
    priorities, SM 6.8 features, tile mappings for page mappings, GPU decompression, AGS).
  - Not measured yet: GPU busy time in the world.
* [`docs\research\ram-and-build-cleanup.md`](research/ram-and-build-cleanup.md): where commit
  and RAM go, and what can be removed.
  - Open, memory: **#8 the run's 32 GiB job cap counts video memory and will end long world runs:
    size it from the commit limit**. #1 stop locking whole private allocations (windows 9 and 12:
    3.2 GiB). #2 no system-memory lazy copies (open the chunk in place). #3 size the committed pool
    from the game's requests (not a fixed 1 GiB). #4 upload rings. #6 release freed pages. #7 the
    lazy pool on a sparse file. Fixed caps it lists: the texture budget (a quarter, and 95 % drops),
    `kLazyUploadBytes`, `kUploadBudget`, `kUploadPerSubmission`.
  - Open, build (part 2): unused `AMERICAS_*` switches, dead code, duplicates, build flags (its
    order of work, 2.4).
* [`docs\research\amd-compiler-crashes.md`](research/amd-compiler-crashes.md): the pipelines
  AMD's compiler crashes on, reproduced offline with RGA.
  - Found: 14 of 772 mesh pairs crash, and each time **the pixel program is the trigger**. Three
    causes: (A) masks-form pixel programs, 11 of them: a spurious "number or mask" conflict at a
    flow idiom sends them to the masks form; (B) 27 stale linked pixel variants (`<ps>~<ms>.dxil`,
    still with `isHelperLane`) the service never rechecks; (C) lanes-form pixel `43f3`,
    unfinished. 18 of the 23 entries in `compiler-crashes.txt` name DXIL that no longer exists.
  - **Done (ce1b87f, 2026-12-01 evening):** A: a conflict read as a number, not written in its
    block, is a number from the block's start (`mask_step` names the registers, `mask_kinds`
    forces them); masks-form programs 1,213 -> 429 (PS 626 -> 59), all 11 pixel programs now
    lanes. B: `americas --compile` re-translates every program and every linked one and compiles
    what changed (76 of 92 linked were stale); the service's stale scan includes linked ones.
  - **Where the failures stand (compile 1201-2215, clean crash list, 151b4ea):** 15 pipelines
    (32 with their state variants). The "8 refused" were recipes from before linking (fixed:
    the linked pixel program is used). The "hangs" were the driver's locks held after a caught
    crash (fixed: a new worker after each crash). Left: **12 genuine crashes** (each crashed again
    alone): mesh 14da/b2fc, 53cf/07c6, 53cf/081b, 5d05/246b, 60f3/185d, 6f86/9299, 6f86/e087,
    c031/9299, c031/e087, d57b/43f3, d57b/a219 (all `<ps>~<ms>` linked), graphics 6aac/8aef;
    **3 refused** (E_INVALIDARG): graphics 5e1f/bdf2, acf0/b741, mesh f031/310f (not looked at).
  - **Latest (2026-12-01 ~23:30, the user: "fix all the crashes, whatever it takes"):** the 3
    refusals were blending on integer targets (R32G32_UINT, R8_UINT): fixed in `legal_blend`
    (not yet confirmed by a compile). Our HLSL compiler now takes overloads (am_f4 & co.).
    The 11 mesh crashers all have pixel programs with GetAttributeAtVertex/SV_Barycentrics,
    but that is not the trigger. Shrinking 9299~c031 (scratchpad `shrink_crash.py`, then
    `features.py`, oracle `am_tests d3d12x_mesh_pipeline_from_files`): the crash needs ALL of
    **QuadReadAcross\* (our s_wqm), EXEC started from SV_Coverage, and the am_sload4 scalar
    loads**; removing any one builds. Not the cause: DXC -O0..-O3, our goto form, the spin
    guards, the deep return, GetAttributeAtVertex, discard, ballots. Simplifying only the entry
    s_wqm, or only the later ones (s_wqm of the live mask after discards), still crashes.
    **Next ideas:** start EXEC as all lanes (helpers live, as the reference does; D3D drops
    helper writes) so s_wqm needs no quad reads on the entry mask; or compute wqm without
    QuadReadAcross (quad ballot); test each on the shrunk repro, then on all 11; graphics
    6aac/8aef (no GetAttributeAtVertex) separately.
  - **c031/9299~c031, tried and ruled out:** the pixel program (lanes form, 1.2 MiB of HLSL,
    nesting 38) has **no loops**; spin guards as one exit (EXEC cleared + `break`, the
    reference's way) and removing its one deep early `AM_END(); return;` both still crash at the
    same address. Repro: `am-shaders translate <ps>~<ms> --raw <dir>` (linked names work now) and
    `<ms>` → DXIL; `AM_PIPELINE_MS` / `AM_PIPELINE_PS` + `am_tests d3d12x_mesh_pipeline_from_files`
    (about 10 s a try). **Next: ddmin/cutbisect it** with that test as the oracle (research
    scripts `cutbisect.py`, `ddmin.py`), then fix only what the trigger needs; the user wants a
    change confined to the failing programs, not a recompile of everything.
  - Still to do: the vertex-pipeline sweep (`8789/7e86`, `8fde80d5…`), compute `a2fc80d5…`. Its
    scripts (`pairtest.py`, `rgatest.py`, `sweep.py`, ...) and repros are kept in
    `C:\Project Americas\research\amd-crashes\` (not in the repository: the repros come from
    the game's shaders).

**Tools:** the world frame is now described and dumped in full (no length limit; every target):
`AMERICAS_TRACE_FRAMES=<frame>` makes a later frame one too (run 0413 stopped before 2800). RGD captures a GPU hang even when the game's error is 0x887a0007 (reset); its output is
buffered until the end. Bulk Python scans of the bundles: a process pool over all cores (75 s for
568k files).

**Compiling (2026-12-01 evening, commits 77b9f24..8c7d174):** `scripts\prebuild.ps1` runs
`americas --compile` (supervised worker; dashboard: done / new / built before / failed per kind,
every failure with its reason in `logs\compile-failures.txt`). Shaders, compute, graphics and mesh
pipelines run together (core/compile_state): a pipeline is built as soon as its programs are
compiled, in the order runs asked for things (`cache\d3d12\requests.txt`, written by runs from now
on), one slot pool for DXC and the driver. `prebuild-skip.txt` entries carry a time and are retried
once their programs change. AMD's compiler can also **hang** on a pipeline (seen 12+ minutes on
three old-DXIL ones): the supervisor does not catch hangs yet. Old compiles no program refers to
were deleted from `dxil\by-source` (35,667 files, 5.9 GiB; the user's request). AMD's own
`%LOCALAPPDATA%\AMD\DxcCache` (5.9 GB) is the driver's; left alone.

**Shader service:** stopped. `americas --compile` now also refreshes stale programs.

**Installed diagnostic variants:** none (all restored; originals of probed programs are
backed up only in the session scratchpad).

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

# AMD's shader compiler crashes on our pipelines (research, 2026-12-01)

Status: **partial** (stopped for usage). Mesh pipelines fully checked; vertex pipelines partly.
Tools, data and minimal repros: kept in `C:\Project Americas\research\amd-crashes\` (copied from the shared notes folder
`%APPDATA%\Claude\side-session-notes\local_144d1b0b-40a4-4539-bd8e-16e0f7fa3aa4\`) (`*.py`, `rs\`,
`pairs.tsv`, `mesh.tsv`, `gfx.tsv`, `amd-crash-repro\`). Nothing in `rt6`, `compiler-crashes.txt`
or `prebuild-skip.txt` was changed; no build, no game run.

## 1. Method (offline, no game)

* RGA 2.15's DX12 back end, `tools\rga-2.15\utils\dx12\dx12_backend.exe`, loads the installed
  `amdxc64.dll` (the same compiler the game uses). Exit code `0xC0000005` = the compiler crashed;
  other non-zero = refused. Calibrated: known-good `ee80/6123` builds, `085a/6343` crashes.
* Root signatures as `gpu_memory.cpp` builds them (`rs\mesh-rs.bin`, `rs\gfx-rs.bin`, from
  `dxc -T rootsig_1_1`); one `.gpso` per pair from `graphics-recipes.bin` (target formats, input
  layout): `recipes.py` writes `pairs.tsv` + `gpso\<id>.gpso` (1,399 unique program pairs: 772
  mesh, 627 vertex).
* `sweep.py results.tsv 3 mesh|graphics` builds every pair with today's DXIL from `rt6`.
* `pairtest.py <ms|vs .hlsl/.dxil> <ps .hlsl/.dxil> <gpso>`: HLSL is compiled like the service
  (RGA's DXC 1.8.2505, `-HV 2021 -O3`, `ms_6_6`, `ps_6_7` when `[WaveOpsIncludeHelperLanes]`);
  its DXIL matches ours byte for byte in size.
* `stub.py` (a program with its body cut, signature kept), `msfor.py` (a tiny mesh program whose
  outputs match a pixel program's `AmIn`: tests a pixel program without its partner),
  `cutbisect.py` (earliest `return;` cut that crashes), `ddmin.py` (removes statements while it
  still crashes), `variants.py` / `minvariants.py` (construct removals).
* `crashnames.py`: recomputes `compiler-crashes.txt` names (sha256 of kind, "translator 6 root 1",
  canonical states after `legal_blend`, mesh DXIL, pixel DXIL, as `make_host_mesh_pipeline`) for
  every mesh recipe with today's DXIL.

## 2. Results

**Mesh sweep (all 772 pairs): 750 build, 14 crash, 8 refused.** The 8 refused are D3D12 linkage
errors (mesh→pixel `TEXCOORD` component masks: `0324/9202`, `3e9d/7c8a`, `40d2/1060`, `4519/f111`,
`7773/78ce`, `9bb8/dc47`, `c031/9299` and `c031/e087` with the *unlinked* pixel program): not
compiler crashes; they are the prebuild's "FAILED in 0 s" lines (follow-up, section 5).

**In every crash the pixel program is the trigger:** every mesh program involved builds alone,
and a stubbed mesh program with the real pixel program still crashes (checked for 085a, d57b).
The HANDOFF's "mesh 085a / cf1d / 066e crash" is really their pixel programs.

| Pipeline (mesh / pixel) | Today | Pixel program form | Cause |
|---|---|---|---|
| 085a / 6343 | crash | masks | A |
| 066e / c69b | crash | masks | A |
| cf1d / 2f9d, cf1d / 8e87 | crash | masks | A |
| e92b / cf86 | crash | masks | A (live crash entry `ecf4`) |
| 14da / b2fc~14da | crash | masks | A |
| 5d05 / 246b~5d05 | crash | masks | A (live entry `6a5e`) |
| 60f3 / 185d~60f3 | crash | masks | A |
| 6f86 / e087~6f86 | crash | masks | A (live entry `2b56`) |
| c031 / e087~c031 | crash | masks | A (the one the user flagged) |
| d57b / a219~d57b | crash | masks | A (live entry `82b6`) |
| 6f86 / 9299~6f86 | crash | stale linked variant | B |
| c031 / 9299~c031 | crash | stale linked variant | B (the user's c031/9299) |
| d57b / 43f3~d57b | crash | **lanes** | C (live entry `c6ca`) |

Vertex sweep: stopped at 192/627 (180 build, 12 refused, 0 crash). Most vertex pairs are
refused in this harness with "mismatched hardware registers" (VS→PS linkage): the runtime makes
these with its own linking stage (`geometry_shader(...)` in pipeline.cpp), which the harness lacks,
so a vertex pair that fails here proves nothing. Only one masks-form pixel program (`8fde80d5…`)
is used by vertex pipelines. Graphics `8789/7e86` (skip list, id 349 in `pairs.tsv`) not reached.

### Stale entries

* `compiler-crashes.txt` (23 names): **5 still name a pipeline of today's recipes and DXIL**:
  `c6ca`→d57b/43f3~, `2b56`→6f86/e087~, `ecf4`→e92b/cf86, `6a5e`→5d05/246b~, `82b6`→d57b/a219~
  (all still crash, table above). **The other 18 name DXIL that no longer exists** (programs
  recompiled since): dead entries, harmless; those pipelines now carry new names and are tried
  again (the crash is caught by `guarded_make`, so a crash costs a skipped pipeline, not the game).
* `prebuild-skip.txt` (by marker, independent of DXIL): every mesh line still crashes today (085a,
  6f86/9299, cf1d×2, 066e, c031/9299, c031/e087). `graphics 8789/7e86` and compute `a2fc80d5…`
  (1.7 MiB DXIL) not tested yet.

## 3. Triggers

### A: masks-form pixel programs (11 programs)

Bisection + minimization of 6343 (`amd-crash-repro\p6343-min.hlsl`, `p6343sb-min.hlsl`):
* No single construct: the crash stays with every wave op, ballot, readlane, derivative, the
  helper-lane attribute, `discard` and `[loop]` stubbed out (also found by the 11-30 bisection).
* Minimal trigger 1: the structurer's nest of waterfall loops (`[loop] for(;;)` pairs, multi-level
  exits through `am_br`), **a `return` from inside the nest** (the spin guards
  `if (++am_spins > AM_SPIN_LIMIT) return;` plus one conditional return). Without the spin-guard
  returns or without that return: builds.
* Minimal trigger 2 (spin guards made `break`): the same nest with **one image sample** inside.
  Without the sample: builds.
* **In both, the same code with per-lane loop conditions builds** (EXEC from `am_cov` per lane
  instead of a ballot). The masks form makes every loop/branch condition a wave-uniform ballot
  test, and AMD's compiler crashes on deep nests of uniform multi-exit loops with a sample or a
  return in them. The lanes form's per-lane conditions avoid it.

Why these programs are in the masks form (`translate` prints the conflict): 6343
`v_cvt_f32_ubyte3` 0x4838 (s53), c69b/2f9d/8e87/cf86 `s_cmp_eq_u32`, b2fc/e087/246b/185d/a219
`s_and_b32` (32-bit op in wave64), mesh 085a/066e/cf1d/e92b `s_and_b32`. Read in the disassembly
(085a, 6343, c69b, b2fc), **all are the same compiler idiom**, a "flow" join:
```
s_or_b32 X ; s_cmp_lg_u32 X,0 ; s_cselect_b32 X,-1,0 ; v_mov_b32 vF, X ; s_branch next
next: v_cmp_eq_u32 vcc, -1, vF ; s_andn2_b64 (or s_and/s_xor) vcc, exec, vcc ; s_cbranch_vccnz SKIP
      <reads register R as a number; R was loaded on the path that set vF = -1>
```
The other edge into `next` (e.g. 085a `s_cbranch_vccnz` at 0x1ad0 → 0x1b58) arrives with R
still holding a saved mask (`s_cselect_b64 R, exec, 0`), but vF then makes the branch skip the
read. `mask_kinds` is path-insensitive, joins both kinds, and calls it a conflict. **The conflicts
are spurious**: the console code never reads R as a number on the mask path.

### B: stale linked pixel variants (2 crashes, 27 files)

`929980d5…~6f86…` and `~c031…` date from 11-29 23:10 and still contain `dx.op.isHelperLane`
(the old start that crashed AMD's compiler next to `WaveReadLaneAt`); plain 9299 was recompiled
11-30 16:26 in the coverage form. Cause: the service's stale scan (translate_cmd.cpp, the
`everything` thread over `where`) only walks own markers, never `<pixel>~<mesh>` files, so linked
variants are not recompiled after a translator change. `dxc -dumpbin` over all 91 linked files:
**27 still have `isHelperLane` where their plain program has the coverage form** (list:
`amd-crash-repro\linked-older.txt` is the broader "older than plain" list; the 27 were printed by
the dumpbin check, e.g. 5b1e~deee, 64dd~61d0, 7370~600b, 7c8a~3e9d, 9299~6f86, 9299~c031,
e725~ee80, f111~4519 …); one inverse case (plain `5902…` stale, linked fresh).

### C: lanes-form pixel 43f3 (1 program, not finished)

Today's translation of 43f3 crashes with a synthetic mesh partner too. Variants removing quad
reads, readlane, readfirstlane, ballots, coverage, derivatives, discard: all still crash.
Bisection: crashes once a `return` is placed under `if (scc)` where `scc = (s[4] == 0)` (a
wave-uniform scalar test) after the `s_wqm` quad-read block. Minimal repro
`amd-crash-repro\p43f3-min.hlsl` (with `ms-for-43f3.hlsl`): quad reads of EXEC, nested
`switch`/`am_br` exits, a uniform-condition `return`. Same family as A (uniform control flow with
an early return); not yet reduced further. The real program's own early-outs need checking.

## 4. What the SDK docs and the reference say

* SDK docs (shader compiler intrinsics and defines pages): the console compiler makes a loop for
  non-uniform resource access (the waterfall: `v_readfirstlane` the first active lane's
  descriptor, run the lanes that match, repeat); cross-lane ops include helper lanes once enabled
  (`s_wqm`); compiler-promoted scalars use `readfirstlane` (may be a helper lane).
* The reference: no wave-masks form at all. Kinds belong to SSA values (each write is a new
  value), masks joined at block entries become per-lane phis, a path-sensitive pass (decision
  diagrams over lane bits) decides which guards remain; waterfall loops are proven (readfirstlane
  → `v_cmp_eq` → access → `s_cbranch_execnz` back) and run once with each lane's own descriptor.

## 5. Proposed changes (not made)

1. **Resolve spurious kind conflicts instead of falling back to the masks form** (cause A).
   translate.cpp `mask_step` / `mask_kinds`, and the emitter where `c.mt = kinds` (before
   `mask_step`, ~line 4912). At a read where a register holds `kNum|kMask`, take the kind the
   *reader* expects: a number for non-bitwise SALU, 32-bit ops in wave64, scalar compares,
   addresses, VALU value operands; keep the conflict only where the reader is ambiguous (wave-width
   bitwise ops, EXEC writes). Narrow `kinds` to that before `c.mt` is taken so `Ctx::src` does not
   ballot it. Exact alternative: make the join path-sensitive for the flow idiom (track the flag
   VGPR's constant per incoming edge and drop the edge that skips the read). Risk: a conflict that
   is *not* the flow idiom would be misread; check first with a tool pass that every conflict site
   in all masks-form programs matches the idiom (add the register and pc to `mask_conflict()` and
   print it in `tsurvey`). Recompile: up to the 1,213 masks-form programs (`translation.json`:
   PS 626, CS 397, MS 179, VS 11), only those whose conflicts resolve. Fits the user's rule
   "translate, not emulate". Verify with `pairtest.py` on the 11 crashers before a recompile.
2. **Service: include linked variants in the stale scan** (cause B), translate_cmd.cpp: for each
   `<ps>~<ms>.dxil`, translate the pixel program linked to the mesh (as the service makes it)
   and compare keys. Until then, have the 27 stale linked files rebuilt (single programs; the main
   session's call, rule 7). Then remove `6f86/9299` and `c031/9299` from `prebuild-skip.txt`.
3. Cause C: after 1, reduce `p43f3-min.hlsl` further; a likely fix is the same as the spin-guard
   finding: avoid `return` under uniform conditions inside nested structured exits (e.g. exit
   through the `am_br` chain to one end), or make those tests per-lane. Undecided.
4. Cheap mitigation seen in trigger 1: spin guards as `break` (with a flag) instead of `return`
   removes one trigger, not the other: not a fix alone.
5. The 8 refused mesh pairs: pixel program unlinked (or stale linked) against packed mesh
   outputs; check `mesh_outputs_packed` vs the recipe's pixel name (separate follow-up).

## 6. Still to do

* Finish the vertex side: build each unique pixel program of vertex pipelines with `msfor.py`
  (needs its HLSL) or generate the partner from the DXIL's ISG1; test `8789/7e86` and `8fde80d5…`.
* Test compute `a2fc80d5…` (1.7 MiB; alone, much memory).
* Check the 27 stale linked variants in their pipelines (only 9299's two are known to crash;
  `ee80/e725~` builds).
* Prototype change 1 (needs a build; this session was not allowed to) and run `pairtest.py`.

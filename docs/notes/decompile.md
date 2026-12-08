# The decompile: console programs back to DXIL

The user's plan (2026-12-04): stop emulating the console GPU in our shaders and undo the console
compiler instead. Every console program becomes the DXIL it was compiled from (the same
behaviour, not the same text), and AMD's PC driver compiles that for RDNA 4 as it would a PC
release. Easy programs first. The proof is the console compiler itself: our DXIL, compiled by
it, must give back the game's program **bit for bit**; a program that does needs no lab measure.

## How the console compiles (what we undo)

GDKX page *Getting the most from Xbox shader compiler* (features\graphics\overviews\presentations
\xdd2024): two stages. The front end (`dxcompiler_xs.dll`, DXC) turns HLSL into DXIL, the same
as on PC. The back end, `newbe_xs.dll` ("new back end"), turns DXIL into RDNA 2 code. Its
strings show it is LLVM's AMDGPU back end (target `amdgcn-amd-xbox-gfx10`, `amdgpu-isel`), so
most of its patterns are public LLVM code. `xbsc_xs.dll` drives it (`XBSC_PipelineCompile`);
`sc_dll_xs.dll` is AMD's older compiler (`SC_BACKEND_NEWBE_FORCE/DISABLE/TRY`). On PC the AMD
driver is the back end. **Only the back end is undone: console code -> DXIL.**
Its version string is **LLVM 9.0.0** (2026-12-07): the scheduler (GCNSchedStrategy), the greedy
register allocator, SIInsertWaitcnts and the CFG structurizer of the public LLVM 9 sources say
why an order or a register comes out, before a lab guess. It keeps LLVM's options (`regalloc`,
`machine-scheduler`, `print-after-all`, `debug-only`) and writes or reads an options text between
`!XBOX-NEWBE-COMMAND-LINE-BEGIN` and `-END` (beside `!XBOX-COMPILATION-STATS-BEGIN`): how it is
passed in is not found yet (not in our round trip's output). Reverse engineering the GDK's
binaries is allowed (user, 2026-12-07); REA's whole-binary analysis of the 26 MB DLL did not end
in 30 minutes, so ask targeted questions of the code around an address its strings give
(Python's pefile and capstone, installed 12-07).

Every game program says `compiler: NB` (newbe) in the GDK's dump. The DXIL itself was stripped
(the container's DXIL part holds the bitcode "NOBC" and then the console data, `XDAT`); the
`HASH` part is the stripped DXIL's hash, and the program's first 24 bytes
(`v_nop_xbox_data` x2) hold it too: that is the "marker" am-shaders names programs by.

## Tools (lab only; the game build never uses them)

The user lifted the "never run the GDK's executables" rule for this (2026-12-04): its tools may
be run to understand how HLSL becomes console code; nothing of them is copied into the repo.

* Unpacked (from the GDKX zips on E:) in `C:\Project Americas\tools\gdkx-tools\Microsoft GDK\`:
  `bin\Scarlett\pixsc\` (the Xbox `dxc.exe`, `dxcompiler_xs.dll`, `newbe_xs.dll`, `xbsc_xs.dll`,
  `sc_dll_xs.dll`, `aco_xbox.dll`), and `261000\xbox\{bin,include,lib}\devpctools\gen9\` (the
  PC-side Direct3D 12.x device `d3d12_xs.dll` -> `xgs12_pc_xs.dll`, its header and import library).
* **The GDK's dump** of a container: `pixsc\dxc.exe -dumpbin <container> -Fc <out.txt>` prints each
  precompiled program: options (asic, compiler, pipeline), registers, `rsrc` words, the root
  signature layout it was compiled against, the resources it uses, the entry's name (Rockstar's,
  e.g. `ClearHistogramCS_1cc8f6ff_Wrapped`) and the code. `scripts\xdump.py` dumps all 25,889
  containers of `cache\shaders\pack` (gzip, `cache\shaders\xdump\`) with `summary.tsv`, one row
  per program: stage, hw stage, pipeline (GCN, NGG, COMPUTE), entry, wave, registers, code bytes,
  the dump's instruction counts.
* **The round trip**: `xbox-roundtrip.exe compute <dxil container> <out.bin> [<root signature>]`
  (`src\tools\xbox-roundtrip`, built only on request: `cmake --build --preset release --target
  xbox-roundtrip`). The documented offline path (GDKX pages `SerializeComputePipelineStateX`,
  *Graphics PSO overview*): the PC-side device creates the pipeline from our DXIL, serializes it,
  and the program's GPU instructions are written out. Checked: an HLSL test's DXIL gives the same
  code as `dxc`'s own precompile. (`dxc` itself precompiles only from HLSL: `-dumpbin` +
  `-setrootsignature` does not compile, and `-link` wants a root signature it cannot find.)

### Working in batches (the CPU is the limit; user, 2026-12-07)

The proof stays what it was: a batch ends with the full lift of the stage and the full round
trip, compared with the last full run (no identical program lost). Everything else only gets
there sooner; none of it changes a result.
* **The round trip's cache** (`scripts\roundtrip.py`, `cache\shaders\roundtrip`): the console
  compiler's output depends only on its inputs (a fresh compile of e68e4cd9 is byte-identical to
  the kept one), so it is kept by their hash and the tool's. A full run compiles only the
  programs whose DXIL the batch changed (pixel's batch 2: 37 of 2,154 compute programs); the
  identical guard after a merge costs nothing for programs it did not touch. Largest first.
* **Classes** (`scripts\classes.py`) after each full run: every differing program's kind
  (registers, operands, order, instructions), first differing instruction (`game's | ours`) and
  the instructions it has fewer or more of, ranked by programs, with a name list per class. A
  batch takes the largest classes. (The 24-bit multiplies were such a class: `v_mad_u32_u24`
  fewer, `v_mul_lo_u32` more, in 986 programs.)
* **Lab first**: a class's source form from an HLSL guess (`scripts\hlsl-guess.py`, the GDK's dxc
  for console intrinsics: `-Fc` shows the `xbox.*` call) before the lifter changes: seconds a guess.
* **Per-class checks** while working: `am-shaders lift @<list>` lifts only a list's programs (one
  process, all cores); `scripts\check.py <list> <dir>` lifts and round-trips them against the last
  full run, `--guard` with every identical program of it. Several fixes, then one full run.
* **Every difference, and a distance** (`scripts\hunks.py`, 2026-12-07): the first difference
  shows one layer per full run. hunks.py aligns the whole program (git's histogram diff on the
  opcodes: 40 s for all compute programs, difflib took minutes per large one) and lists every
  differing stretch; its table ranks classes by the programs a fix of the class alone would make
  identical, and `--show <program>` prints each hunk in context. A program's **distance** (the
  instructions in its hunks) scores a change on the programs it does not make identical:
  `--base <an earlier hunks.tsv>` counts closer / further. Most programs are far (1,793 of
  1,927 differing compute programs have six or more hunk classes; operand hunks there are
  mostly the alignment pairing different instructions of one opcode), so a rule is judged by
  gained / lost **and** closer / further: an **evaluation sample** (every program within distance
  20, 191, plus 300 random under 3,000 instructions) with the guard takes 4 to 12 minutes against
  a full run's 20 to 60. Two first results: a commutative operator's operands in the order made
  (5e99852d's `(y - 1) + (y + 1)`) lost identical programs and went further on 223, closer on 82
  (rejected: DXC's order is not the order made); the LDS fence (below) gained 1, closer 14,
  further 0 (kept). Two layout rules of 12-07 (`patches\layout-experiments-1207.patch`):
  instcombine's sinking into a successor block lost 1, closer 5, further 15; a variable used in
  another block kept where it was declared (f42e6029) gained 3, lost 7, closer 114, further 39:
  whether DXC has a value at its declaration or its first use is the source's choice (0e96362d
  computes `y` right before its compare, 59f370a3 both halves first), not seen in the DXIL.
* **Which order DXC made it in** (`scripts\orders.py`, 2026-12-07): for a program that differs by
  registers only (the value-order family) the search lifts it with every single move of one
  DXIL instruction within its block (am-shaders' lab switch `AM_MOVE=<block>:<from>:<to>`,
  positions counted in written instructions; refused across a dependency or a memory effect;
  `<block>:<i>:x` swaps a commutative instruction's operands), round-trips every distinct
  variant (20 s for a small program) and lists the identical ones. On the 18 register-only
  programs and the 5 siblings of 150139f9: one move makes 12 identical. The moves found:
  an LDS element's pointer made at its access (db814317 and six more: the GEP rule, kept,
  7 gained, none lost or further); `y = v >> 16` before x's `(v << k) & (0xffff << k)`
  (0233b296, 105122ec, f1f2d67f; but 0e96362d has the same code and the late order: the
  source's choice); a store value's multiply after the index (68463c1d); a texture value's
  `y * s` between the extracts (488cb2bc); `y << 4` before x's chain (93fad75a); and in the
  five siblings `a + b` after `x & 0xffffff` in `(a + b) + ((x & 0xffffff) << s)` (one move,
  4:4:5, in all five). No single move fixes 96ea3748 (span 30, operand swaps too).
  The search now lifts once: am-shaders reads every move list from `AM_MOVES_FILE` (one a line)
  and writes `<name>__<moves>.dxil` from one unfinished module (`Module::set_moves`); 8 s for
  96ea3748 instead of ~20 s. `orders.py --bin` and `check.py --bin` take another build tree, so
  a search can run while the release tree rebuilds.

## Calibration: the toolchain reproduces Rockstar's code

`ClearHistogramCS` (container `1c9515e7...`, 16x16 threads, wave64) written by hand as HLSL
(`Histogram[SV_GroupIndex] = 0` on `RWBuffer<uint4> : register(u17)`, root signature
`DescriptorTable(SRV(t0)), DescriptorTable(UAV(u17))`) and compiled with the GDK's `dxc` is
**identical** to the game's program: every code byte after the 24-byte hash, and the metadata
(wave64, 6 user SGPRs, group ids x and y, thread ids x and y). Today's GDK (10.0.26100.9661,
dxcompiler 1.8 - 2610) and its default options are what Rockstar's build used, as far as this
shows; the round trip is a valid proof.

## What the program's own data says (console_program.h)

Checked against the GDK's dump on 10,176 containers, 0 mismatches in 9.7 million root-layout
fields and 1.2 million used-resource fields:

* **Root layout** (record + 0x28, count + 0x38; 20-byte entries): root type (0 constants, 1 a
  64-bit root descriptor, 3 a table range, 4 a static sampler, 5 / 6 the resource / sampler heap),
  the range's place in its table (dwords; 8 per resource descriptor), user SGPRs, the range's first
  register, the first user-data dword, the root parameter (slot). The root signature it was
  compiled against, except each range's class (t, u, b) where nothing uses it.
* **Used resources** (record + 0x30, count + 0x3c; 20-byte entries): class (0 SRV, 1 sampler,
  2 CBV, 3 UAV), root type, place in the table, register, stride, descriptor size (4 or 8 dwords),
  first user-data dword, root parameter.

## Back-end patterns seen so far

| HLSL | console code |
|---|---|
| a table's descriptor | the table pointer is a 32-bit user SGPR: `s_mov_b32 s2, s5; s_mov_b32 s3, 0`, then `s_load_dwordx4/x8 s[..], s[2:3], <place * 4>` |
| `RWBuffer<T>` store | `buffer_store_format_xyzw v[..], vIndex, s[V#], 0 idxen` |
| `SV_GroupIndex` (16x16) | `v_lshl_add_u32 v4, v1, 4, v0` (thread ids x, y in v0, v1) |
| root CBV / UAV (64-bit address) | the address in two user SGPRs; the V# built around it (`s_mov_b32 s9, 0x11014fac` the fourth dword, `s_or_b32 s1, s5, ...` the stride bits) |
| `if (x < k)` | `v_cmpx_gt_u32 exec, ...; s_cbranch_execz` past the body |
| `fmul fast` (DXC's default) | `v_mul_legacy_f32` |
| `fmul` (no flags: `precise`) | `v_mul_f32` |
| `fmul fast` + `fadd fast`, or `mad()` (FMad, dx op 46) | `v_fma_f32` / `v_fmac_f32` (FMad assumed: it round-trips) |
| `fmul` + `fadd` without flags | `v_mad_f32` / `v_mac_f32` |
| `fadd` (fast or not: same code) | `v_add_f32` (lifted as fast: DXC's default) |
| `dot3` | `v_mul_legacy_f32` + `v_fmac_f32` x2 |
| `clamp` (Xbox `Med3_F32`, the median) | `v_med3_f32` |
| `saturate` | the `clamp` bit of a VOP3 |
| `pow` | `v_log_f32`, `v_mul_legacy_f32`, `v_exp_f32` |
| a ByteAddressBuffer `Store` of one dword each, adjacent | merged: `buffer_store_dwordx2..4`, the constants `v_mov`'d straight into VGPRs |
| one `Store2..4` / a vector store of constants | the constants put in SGPRs first (`s_mov_b32 s8, 0` ... `v_mov_b32 v0, s8`) |
| two stores to a structured buffer | not merged (0507a09e: a `dwordx2` of immediates was one store) |
| `for (k = 0; k < 5; k++)` with a store in it | **unrolled by the back end** (DXC keeps loops without `[unroll]`); each pass's index computed just before its store (842e2e9f) |
| the back end's own prologue | `s_setreg_imm32_b32 hwreg(FLAT_SCRATCH_LO/HI)` (785 programs) |
| f16 interpolation (PS) | rounding mode switches `s_setreg hwreg(MODE, 2, 2)` around it |

The front end's Xbox intrinsics (`xbox.*` functions in the DXIL, 278 of them: `Med3/Min3/Max3`,
`MulU24`, `UBFE`, `global_load_*`, `MakeHandle`, `Ballot64`, `MBCNT64`, packed f16, 64-bit integer
operations) are what Rockstar's HLSL or DXC's lowering asked for. The lift therefore writes two
forms of each program: the **console form** with the intrinsics (unvalidated, signed by us; only
for the round trip) and the **PC form** with each intrinsic lowered to standard DXIL of the same
result (`median(a, b, c) = max(min(a, b), min(max(a, b), c))`), validated by the PC validator.

## DXC's layout: what the back end's output depends on

The back end schedules, so the order of the DXIL it is given changes its code (a different load
order, other registers). The lifted DXIL has to be laid out as DXC writes it, not in the console
code's (scheduled) order. Found with `scripts\hlsl-guess.py` (guesses through the GDK's `dxc` and
the round trip) and kept in `Module::set_dxc_layout()`:

* **Handles**: every resource's `createHandleFromBinding` at the entry, UAVs first, then SRVs,
  then CBVs, each class from its last id down (= PSV0's order backwards).
* **Annotations**: a constant buffer's `annotateHandle` once, right after the handles (before the
  system values); a structured or typed buffer's once, at its first use (subscripts); a
  ByteAddressBuffer's at every method call. Never merged (our CSE keeps them).
* **Constant buffer rows**: one `cbufferLoadLegacy` per row until a store (DXC's loads are
  read-only calls; a store keeps two apart), **per type**: a row's float members are read by
  `cbufferLoadLegacy.f32`, the others by `.i32`, two functions DXC's GVN never merges. A row read
  both ways gets an f32 load where its first float member is read (`Module::retype_floats`): the
  back end then loads that member again in the block that reads it (`0x724` in the entry, `0x720`
  in the branch: a5096b26, 95982bea; the guess with `float scale; uint size;` is identical).
* **Order**: each value is computed just before its first use; a vector's extracts right after
  the call that makes it; operands in operand order (left to right), except a store's value
  before its address (14fbdec2: computing the address first swaps the two descriptor loads);
  loads go to their first use but never past a store.
  Tried 2026-12-07, neither kept (`C:\Project Americas\patches\layout-experiments-1207.patch`):
  (1) **instcombine's sink into a successor**, which DXC does (lab8 `limits.hlsl`: a value with
  one use, in a successor with no other predecessor, moves to that block's top; the sunk values
  in reverse source order, each chain in its order; cbuffer rows and buffer reads too; handles
  and system values never, they are made later): on the class `v_lshrrev_b32 | v_and_b32` plus
  the identical set it gained none and lost 8 (handles moved; excluded since, not re-measured).
  (2) **A variable (a value used in another block) kept with the block's tail values** in place
  of its first use: f42e6029's first difference moved from instruction 9 to 27 (lab8
  `yfirst2.hlsl`: DXC keeps `y = x >> 7; x &= 127` at the top, in source order), but on 569
  programs it gained none, moved 4 later, 3 earlier, and lost 6. The class mixes causes: classes.py
  compares opcodes without their encoding (14d14b74 differs first in `v_cmp_e32 vcc` against
  `v_cmp_e64 s0`, a compare result kept in VCC or not).
* **Vector operations**: DXC scalarizes a vector operation into one instruction per component,
  written one after another in component order, operation by operation (a5096b26's guess:
  `uitofp` x, y, z, then `fmul` x, y, z, `fadd` x, y, z, ...). The lift finds them as groups of
  like instructions, a lane each (`sink_to_uses`): seeded by a store's values (component order) or
  by the two operands, used once, of an instruction (a reduction such as `min(v.x, v.y)`), grown
  through the lanes' operands where those are like instructions (the same value in every lane is a
  scalar the operation shares). A group not seeded by a store needs evidence: a shared operand (an
  equal constant too) or the parts of one vector; else scalar code (`x * y + z * w`, written
  operand by operand) would be taken for one. A group moves as one unit, its operands before its
  first lane, by operand, then lane (a vector built of unlike parts, `uint2(p & 0xffff, p >> 16)`).
  Units are placed users first (each after every unit that reads it, the latest ready one first,
  the unmovable ones in their order), so lanes that lie apart in the console code come together;
  lanes that read each other leave the block without groups.
* **Math calls** (`dx.op.unary` / `binary` / `tertiary`: exp, log, saturate, FMad, ...) keep the
  console code's order; a group of them goes together where the last of its lanes is. Moved to
  their uses like operators they won 5 programs and lost 6: DXC's reassociation leaves operands
  in an order that does not say which one it computed first (1104715c's `10 / w - 1`, computed
  early), and a vector DXC made whole may be read as scalars only (bdd3f447's weights).
* **Types**: a load whose components are only used as floats is the `.f32` overload, a store of
  floats too, constants of their type (no `bitcast i32 K to float`): with the `.i32` forms the
  registers differ (72173f3a).
* **Commutative operators**: a constant on the right (LLVM's canonical form).
* **Blocks** in console code order (`Module::set_layout`; the lift branches only forward, so
  that order has dominators first), but for the if / else sides placement swapped (below). The
  console code's branches are DXC's: no if-conversion of the lift's branches into selects.
* **Branch polarity and layout** (lab5: one `[branch] if (cond) {A} else {B}` per condition,
  14 conditions, and lab4; `Lifter::branch`). How the back end makes code of `br c, T, F`:
  1. ISel jumps to the side that does not follow in the IR. Where T follows, it inverts the
     condition: `s_cmp` of the inverse predicate (`k == 5`: `s_cmp_lg k, 5; s_cbranch_scc1 B`),
     or `s_andn2 vcc, exec, m` for a bool kept as a lane mask. Where F follows, the predicate as
     it is (`s_cmp_eq; scc1 T`; `s_and vcc, exec, m`).
  2. Block placement then puts the likelier side first: LLVM's branch weights make `x == 0` and
     `x < 0` unlikely (and `x != 0`, `x > -1` likely); on a tie, the **true** side goes first.
     Where that swaps the IR's order it turns the branch round (scc1 to scc0, vccnz to vccz) and
     keeps the compare. So `s_cmp_lg k, 0; s_cbranch_scc0 X` is `br (k == 0), X, B` with X
     first in the IR (c1); `s_cmp_eq k, 5; s_cbranch_scc0 X` is `br (k == 5), B, X`, X first (c4).
  The lift reads it back: scc1 is `br !P, on, X` (P the s_cmp's predicate); scc0 is `br P, on,
  X` (`br (x == 0), X, on` where P is `x != 0`, so a lane mask may share the compare: e68e4cd9);
  `s_and` / `s_andn2 vcc, exec, m` with vccnz / vccz is a branch on m itself (`br m, X, on` for
  and + vccnz and andn2 + vccz, else `br m, on, X`), not on a new compare made in the branch's
  block. scc0 and vccz on an if / else (the way on ends in `s_branch J` past the target) put the
  target's side before the way on in the IR (`Lifter::unswap_ifs`). None of the 240 identical
  programs has a forward scc0 or vccz; about 1,000 differing ones do.
* **`[branch]`**: DXC writes `!dx.controlflow.hints !{distinct self, "dx.controlflow.hints", 1}`
  on the `br` of a `[branch] if`; with it the back end keeps small uniform ifs as branches,
  without it they become selects. The game's code has them as branches: the lift marks every
  forward conditional branch (`Module::set_branch_hints`; the bitcode writer's METADATA_KIND
  block and a METADATA_ATTACHMENT block per function, LLVM 3.7's records).
* **Flags**: `bool valid = false; if (..) valid = true; if (valid)` is an i1 phi; the back end
  keeps it in a VGPR as 0 / -1 (`v_mov 0`, `v_mov -1`, `v_cmpx_eq_u32 -1`). The lift sees i32
  phis of 0 / -1 read only by `icmp eq/ne` with 0 or -1 and makes them i1 again
  (`Module::bool_flags`). In e68e4cd9 this fixed the first difference that 819 programs shared
  (the game's `v_lshl_add_u32` against our `v_mov 0`).
* **A store wait before `s_barrier`**: `GroupMemoryBarrierWithGroupSync()` in a multi-wave group
  is `s_waitcnt lgkmcnt(0); s_waitcnt_vscnt null, 0; s_barrier`, so that `vscnt` wait is part
  of the sync, not a `DeviceMemoryBarrier()`; only where the `s_waitcnt` before it also waited
  vmcnt(0) was a device barrier there (lab3 bar*.hlsl: modes 3, 11 and 2 + 9 add vmcnt; SM 6.8's
  `Barrier()` crashes the GDK's dxc). 4 programs became identical with it.
* **Scalar compares** of two registers are written the other way round from the IR: `s_cmp_gt_u32
  cb, gid` is `icmp ult gid, cb` (02421fab); a constant stays on the right.
* **SV_DispatchThreadID** is `dx.op.threadId`; the back end expands it into `group id * group
  size + thread id` (`v_lshl_add_u32 v0, s7, 3, v0`). Read back as `threadId` (made at the entry
  in axis order, as DXC has it): with the explicit sum the order of the axes differs (02421fab).
* **Fences**: `s_waitcnt vmcnt(0) lgkmcnt(0)` + `s_waitcnt_vscnt null, 0` is
  `DeviceMemoryBarrier()` (DXIL barrier mode 2; `AllMemoryBarrier()`, 2 | 8, is the same code
  without group shared memory). `GroupMemoryBarrier()` (8) is only `lgkmcnt(0)`. Nothing else
  waits on stores (bf7a876d).
* **The front end's options**: the console front end (triple `dxil-ms-xb2`) puts its compile
  options in the DXIL part, under an `XDAT` index (kind 7 the program, kind 10 `xbop`: u32 count,
  then u32 key, u32 length, the value). The runtime compiles with those; the
  `!xbox.compiler.options` metadata is only a copy. `-D__XBOX_ENABLE_WAVE32=1` (gpu-overview.md,
  "Xbox shader compiler directive") is key 0x273 = "1": wave32 programs (the FSSM record's flag)
  get it (`shader::with_console_options`; bf7a876d). The game's own containers carry no `xbop`
  (their DXIL is a dummy), so other options would only show as differences.

## The lift (steps 2-4)

`am-shaders lift <hash prefix | cs>` (`src\shader\lift.cpp`, `src\tools\am-shaders\lift_cmd.cpp`)
lifts programs into `<cache>\shaders\lift`: `<name>.dxil` (the console form), `<name>.pc.dxil`
(the PC form, validated), `<name>.rs` (the root signature the game's root layout gives: each used
range at its register and place, unused ones in spaces from 1000), `<name>.game.bin` (the game's
program), and `lift.tsv` with what each program met that is not lifted yet. Resources come from
the container's PSV0 part (type, space, registers, kind), the root layout and used resources from
the program's own data. `python -I scripts\roundtrip.py` sends every lifted program through the
console compiler and compares (`roundtrip.tsv`).

2026-12-04: compute programs without branches, LDS or images: 40 of 2,682 lift; **39 come back
bit-identical**. The one left (842e2e9f, `CS_ClearVisVolume`) was a loop of five the back end
unrolled: the lift has to roll it back up (a guess with the loop is identical).

2026-12-05: **forward branches** (scalar branches and EXEC regions): 72 lift, **63 identical**.
The lift follows each thread (lanes are threads): EXEC narrowed (LLVM's SI_IF / SI_ELSE:
`s_and_saveexec`, `v_cmpx`, `s_xor exec`) is the thread's bit; the paths split at an
`s_cbranch_execz` (the threads left out jump to the region's end) or at the first vector
instruction under it (a region that ends at the EXEC write bringing them back, LLVM's
SI_END_CF: the new EXEC as the skipped threads see it, EXEC false and registers written since the
split unknown, is true). On the skip path the registers hold what they held at the split (LLVM's
code is right whether or not the wave skips). Where paths meet, registers that differ become
phis; a lane mask that differs only by the region's condition becomes the condition (the saved
EXEC and the else lanes fold away). Annotations and constant buffer rows are shared only where
the first dominates. Refused: `s_cbranch_execnz` under a partial EXEC, a branch into an open
region, `_d16` buffer forms (16-bit elements, two to a register: types not made yet).

Then (same day): root constants stay root constants (read where used, the row shared where it
dominates: a read on one path is not a value of that path); scalar spills to vector lanes
(`v_writelane_b32` / `v_readlane_b32` at a constant lane: each lane a register of its own, merged
at joins like registers); scalar loads from StructuredBuffer SRVs (the byte address is element *
stride + offset: the element is read back from the register offset's shift or multiply by the
stride, or a constant divided by it; up to four dwords within one element per load). **78 lift,
67 identical.**

2026-12-06: back-end expansions read back, and layout rules from the lab (three research
agents ran HLSL guesses through the round trip; their scratch work is not kept):
* **Integer division**: LLVM's AMDGPUTargetLowering::LowerUDIVREM (z =
  cvt_u32(rcp_iflag(cvt_f32(y)) times 0x4f7ffffe); z += mulhi(z, -y*z); q = mulhi(x, z); r = x - q*y;
  twice: where r >= y, q + 1 and r - y) is tagged step by step; the second select is the `udiv` / `urem` DXC wrote. A step used by
  anything else stops the lift. `v_rcp_iflag_f32` of an int's conversion is also HLSL's
  `1.0 / float(u)` (LLVM's rcp combine): a value of its own unless the 0x4f7ffffe scale follows.
* **sin / cos**: `v_sin_f32` / `v_cos_f32` of x in turns, reduced as t = x * (1/2pi), r = t -
  trunc(t) (an fma of x, a mad, or a subtraction); DXC's constant factor is folded into t's multiply
  (`sin(x * pi/180)`: x * 1/360; `sin(x * 2pi)`: no multiply): lifted as Sin / Cos of x times a float
  whose product with 1/2pi rounds to that factor.
* **Structured buffers at a byte offset the code made** (scalar and vector, no idxen): element *
  stride + c, c below the stride, added or or'ed (or: c below the stride's lowest set bit); the
  element from a shift or multiply by the stride; otherwise an offset inside one element (`sb[k].a[i]`,
  strides of 2044 / 2048): the constant's element and the register part plus the rest as the
  offset. A register-offset scalar load is one rawBufferLoad (the back end merges only constant
  addresses). `s_addk_i32` / `s_mulk_i32`.
* **Constant buffers at a register offset**: `(row << 4) | 4*component` (or +): the row index as DXC
  wrote it (`add idx, 49`; a struct's `mul idx, 3` then `add 6`); a row further on is `add x, c + j`
  from the index itself.
* **One return block**: DXC's function has one `ret`; the back end copies it to each path's end.
  With several `s_endpgm`, a block that is only an end (where a skipped if's threads go) is that
  return block, laid out last; other ends branch to it (9138c9e2 identical).
* **Compares keep constants on the right** (VOPC's second operand must be a VGPR, so the back end
  swaps a constant to the first; LLVM canonicalizes it back): b05ab128, cffbd121 identical.
* **The same arithmetic on every path into a join** (the back end copied DXC's one `shl x, 4` into
  each branch) is made once at the join, not a phi.
* `f16tof32` (`v_cvt_f32_f16`, DXIL legacyF16ToF32 131). VOP3 compares write their mask to the VDST
  bits (VOP3a has no SDST field: the lift read s0 for every one).

**88 lift, 77 identical** (11 left: 842e2e9f the loop; the order of loads inside a branch,
00dbce23, a144ec47 and others; to look at with the lab).

What stops the rest (first thing met, compute, 2026-12-06): SDWA forms (`v_xor_b32 ... sel:WORD_1`
and others) ~750; descriptors loaded at a register offset (`s_load_dwordx4` from a table at an
index: resource arrays) 467; images 580 (`image_load` 363, `image_sample_lz` 90,
`image_gather4_lz` 50, `image_store` 44, `image_sample_l` 35); LDS ~180; output modifiers 66; ray
tracing structures (PSV kind 16) 64; `_d16` buffer forms 46; loops (backward branches) a few dozen.

**Images** (same day, lifted): `image_load` = textureLoad (SRV mip `i32 0`, UAV mip undef),
`image_load_mip` with the mip, `image_store` = textureStore (4 values, mask 15; DXC repeats
scalars), `image_sample_lz`/`_l` = sampleLevel (constant 0 / the LOD; offsets 0 for the texture's
dimensions, undef past them), `image_gather4_lz` = textureGather (channel = log2 dmask); dmask
picks which components the result registers hold (`ResRet.f32`); a float array slice's
`v_rndne_f32` is folded back. Not yet: `_c` forms (compare samplers), `image_gather4_l` (the Xbox
GatherLevel intrinsics), cube coordinates (`v_cube*`), a16/d16, MSAA, samplers from the heap.
Component type and count do not show (kept f32x4 as typed buffers are); `glc` on a UAV load/store
is globallycoherent. **Static samplers**: their S# words are immediates in the code, decoded into
the root signature's D3D12_STATIC_SAMPLER_DESC (`LiftSampler`; word 0: address modes
[2:0][5:3][8:6], log2 anisotropy [11:9], compare func - 1 [14:12], reduction [30:29]; word 1:
min/max LOD u4.8; word 2: LOD bias s5.8 [13:0], mag/min filter [21:20][23:22], mip [27:26]; word
3 [31:30]: border colour): the round trip then makes the same words.
* **DXC's order around reads** (`set_dxc_layout`'s sink): an SRV read (an annotation without the
  UAV bit, not a constant buffer) may move past stores to its first use (stores cannot alias it);
  UAV reads stop at a store. An annotation used once moves with its read (DXC writes it at the
  use). sampleLevel and textureGather move like loads. A store clears the lift's shared
  annotations of everything but constant buffers.
* **Float selects**: `v_cndmask` of a float and a float or constant is DXC's `select float`, not an
  `i32` select between bitcasts (6a775c38); a compare's constant is a constant through its
  bitcast too (kept on the right).

**204 lift, 141 identical** (compute, 2026-12-06).

What stopped the rest at 141 / 204: SDWA forms 704; descriptors at a register offset 467 (heap
indexing); LDS ~200; samplers from the heap 93; output modifiers 84; the rest below.

**Descriptors from the heap** (2026-12-06, lifted; `ResourceDescriptorHeap[i]` /
`SamplerDescriptorHeap[i]`, SM 6.6): all 467 register-offset `s_load_dwordx4/x8` refusals were heap
indexing, none resource arrays (PSV0, the used-resource list and the root layout leave heap
resources out, apart from the two heap-pointer user SGPRs, root layout types 5 and 6). The load is
`s_load_dwordx4/x8 s[..], s[heap:heap+1], sOff` with the pointer's high half 0 (the back end may
reuse the other heap's SGPR for that 0: `s_mov` carries the heap kind); resource slots are 32
bytes (`s_lshl_b32 sOff, idx, 5`), sampler slots 16 (`<< 4`; `SamplerDescriptorHeap[K]` is an
immediate offset 16*K; no resource load uses an immediate). x8 is an image T#, x4 a buffer V# or a
sampler S#. Lifted as `createHandleFromHeap(218, idx, i1 sampler, i1 false)` +
`annotateHandle(216, h, props)` where the code uses it (a ByteAddressBuffer at each call, others
shared until a write, as bound ones; `Lifter::heap_load`, `use_heap`; 9e6396bd identical).
`NonUniformResourceIndex` is a waterfall loop in the console code (`v_readfirstlane`, `v_cmpx_eq_u32
exec`, ..., `s_cbranch_execnz` back): one handle with nonuniform true in DXIL (with loops; not yet).
Class and kind: the program's record lists some descriptor loads (`NativeProgram::descriptor_loads`:
u32 at record+0x70 = B in the payload; u64 0xDEADBEEFDEADBEEF, u32 list offset (B+0x18), u32 0, u32
list bytes, u32 7; 16-byte entries, not aligned: u32 code byte offset, u8 load type (1 table, 2
heap), u8 class (0 SRV, 1 UAV, 2 CBV, 3 sampler), u16 DXIL resource kind, u32 register, u32
space). The list leaves many loads out (no rule found: listed and unlisted ones feed the same
instructions), so an unlisted one takes its kind from its first use, as the listed ones show it
(all compute dumps): `s_buffer_load` a ByteAddressBuffer SRV; `buffer_load_dword*` without idxen
raw, with idxen structured; `_format_` with idxen typed; stores and atomics UAV; images by their dim;
the sampler heap a sampler. A structured buffer's stride and a constant buffer's size from the heap
are not in the code, and the console compiler does not read them (lab, 12-07: 11 programs give the
same code with 4 and 256); DXC writes the declared type's. The writer sets the least the accesses
through the handle need (`Module::size_heap_handles`: the furthest byte an access reaches, rounded
to 4; 16 bytes a row up to the last row read), so the PC form is valid; an access at an offset not
constant stays refused. 103 of the 202 programs refused for it lift (the rest stop later). An HLSL guess for 9e6396bd (`ByteAddressBuffer h =
ResourceDescriptorHeap[T71[R.w].heap]; h.Load(84)`) is identical, and so is the lift.

**SDWA** (2026-12-06, from a research agent's survey and patch): a source's `src_sel` BYTE_n /
WORD_n is DXC's shift and mask (`lshr x, 16`; `and x, 0xffff`; `and (lshr x, 8), 255`; sext: `ashr`),
`dst_sel` with UNUSED_PAD a shift or mask of the result (UNUSED_PRESERVE, 16-bit halves, refused);
SDWA compares write VCC or SDST (the SD bit). The game's HLSL behind the common forms: `x ^= x >>
16` (`v_xor_b32 ... src0_sel:WORD_1`), `float(u >> 16)` (`v_cvt_f32_u32 ... WORD_1`), `w & (u >>
16)`, `(uint(f) << 16) | (u & 0xffff)` (`dst_sel:WORD_1`). DPP forms (`row_mirror`, `dpp8`,
`row_shr`) are wave reductions (WaveActiveSum/BitOr...): not yet.

**Output modifiers**: `mul:2`, `mul:4`, `div:2` are DXC's `fmul fast x, 2.0 / 4.0 / 0.5` folded
into the instruction (before the clamp). **Whole quad mode**: programs that sample keep the
lanes live at the start (`s_mov_b32 s104, exec_lo; s_wqm_b32 exec_lo, exec_lo`); the back end's
readfirstlane is then `s_and_b32 s0, s104, exec_lo; s_ff1_i32_b32 s0, s0; v_readlane_b32 s0, v, s0`
(the first live lane running): lifted as readfirstlane (the value, or WaveReadLaneFirst where
lanes differ). **max3 / min3** are `max(max(a, b), c)` (AMDGPU's performMinMaxCombine), int `med3`
of constants lo <= hi is `min(max(x, lo), hi)` (clamp).

**Loops** (2026-12-06, uniform ones: the latch's condition is the same in every lane:
`s_branch`, `s_cbranch_scc0/1`, `s_cbranch_vccz/nz` on a uniform VCC, backwards). A pre-scan finds
the headers (where backward branches go). At a header a register the same on every entering path
is guessed to stay so; one that differs, or one the loop is known to change, is a variable each
entering path and the back edge write (`Module::variable`: phis in `finish()`). The latch checks
every guess: a register the loop changed is a phi, one whose lanes differ is marked so, one that
holds something else at the latch (a descriptor) is not held at the header; what is learned
(`LoopHints`, by header and register) makes `lift()` lift the program again (each attempt learns
more; the guesses only grow). Not yet: loops on EXEC (lanes leave one by one: `s_cbranch_execnz`
back), a loop entered by a jump to its latch's test (79: "a loop no path enters"), a header where
a region ends (114). 29ea1239, b196735f, c3121b85 (nested) identical.
* **Scalar compares** are written in the IR's order (29ea1239's exit test `icmp eq inc, n` is
  `s_cmp_eq_u32 inc, n`), except one whose SCC becomes a lane mask (`s_cselect_b64 s, exec, 0`):
  the back end selects that as a vector compare first (VOPC, the register second) and moves it to
  the scalar unit as it is, so its operands are the other way round (02421fab). Lifted in order;
  `vcmp_form` makes the swapped compare where the mask is made.
* **Values no user in the block reads** (loop invariants the back end keeps before the loop) stay
  in their order at the block's end (`set_dxc_layout`; b196735f).
* **Typed loads from a ByteAddressBuffer** (`tbuffer_load_format_*` offen; 940 programs met it
  first): the Xbox intrinsic `ByteAddressBuffer.XB_TypedLoad(2,3,4)(byteOffset, typemask)`
  (dxc-xbox-intrinsics.md, "Typed memory access intrinsics"), DXIL `%r = call
  %dx.types.ResRet.i32 @xbox.TypedLoad.i32(i32 138, handle, i32 byteOffset, i32 typemask)`
  (readonly; one call for every width: the components used say which). typemask = data format |
  numeric format << 4 (CI convention); the code holds RDNA's unified format. The game's five,
  checked through the console compiler: 24 `16_16_SNORM` = 0x15, 56 `8_8_8_8_UNORM` = 0x0A, 60
  `8_8_8_8_UINT` = 0x4A, 50 `2_10_10_10_UNORM` = 0x09, 69 `16_16_16_16_UINT` = 0x4C. The PC form
  loads the dwords and converts them as the format does.

**239 lift, 148 identical** (compute, 2026-12-06). The others that differ are mostly larger
programs where independent values or registers come in another order (lab work).

Then (same day, lab with the GDK's dxc):
* **f32tof16** is `v_cvt_f16_f32`, which leaves the high half undefined; DXIL's
  `legacyF32ToF16` (130) zero-extends, so the back end masks it (`v_and_b32 v, 0xffff, v`, or
  SDWA `src_sel:WORD_0` in a pack). Lifted as legacyF32ToF16 with those masks folded away; the
  pack `f32tof16(a) | (f32tof16(b) << 16)` is `or (shl b, 16), a` (b's cvt with SDWA
  `dst_sel:WORD_1`).
* `a*b + c` (fast), `mad()`, `1 - a*b`, `saturate(...)` of them are all `v_fma_f32` (plus clamp);
  `dot3` is `v_mul_legacy_f32` + `v_fmac_f32` x2. So `v_fma_legacy_f32` (143 programs, e.g.
  002cbeed: `v_mad_legacy_f32 v18, -v18, v23, 1.0 clamp` in the GDK's disassembly) comes from
  something else: dot2? lerp? an Xbox intrinsic? Not lifted yet.
* A loop header where an EXEC region ends: the paths meet in a block of their own (the loop's
  preheader, as LLVM's loops have one), then the header. These then stop at "a loop entered under a
  partial EXEC" (114).

**GetDimensions** (2026-12-06, lab `GetDimensions` in 15 forms through the GDK's dxc and the round
trip): DXIL `getDimensions(72, h, mip)` (mip `i32 0` for every texture, also without a mip
argument and for UAVs; undef for buffers). The back end expands it:
* a texture at mip 0 into scalar decoding of the T# (w0..w7 its dwords; base = `bfe(w3, 12, 4)`,
  BASE_LEVEL): width `((((w1 >> 30) | (w2 << 2)) & 0xffff) + 1) >> base`, height `(bfe(w2, 14, 16)
  + 1) >> base`, a Texture3D's depth `(w4 & 0xffff) + 1` (not shifted), a 2D array's size `(w4 &
  0xffff) + 1 - bfe(w4, 16, 13)`, levels `bfe(w3, 16, 4) + 1`. A float result is `sitofp` (DXC's
  form; `v_cvt_f32_i32`).
* a texture at any other mip (constant or not) into `image_get_resinfo` (not lifted yet).
* a buffer (typed, structured, raw) into the V#'s dword 2 itself (elements; bytes for a raw
  buffer); a structured buffer's stride is a constant.
Lifted (`Lifter::desc_word`, `dims_field`, `read_back_dims`): a texture descriptor's dword read as
data is a stand-in (`xor undef, k`); after every instruction a register made of one descriptor's
stand-ins (integer arithmetic only) is evaluated for six sets of random dwords and compared with
the formulas; a match is that member of one getDimensions call (one per descriptor until a write).
A value that holds a member inside (`s_bfe_u32 s48, s31, s48`, the field `base | 3 << 16`: the back
end folded `width & 7` into the expansion's last shift) is made again with the member. `s_bfe_u32`
with a variable offset (`o | width << 16`, o masked to 5 bits) is `(x >> o) & mask`. No stand-in may
be left once the module's dead code is gone (`lift()` checks). A heap descriptor the program's list
leaves out and GetDimensions reads before its first use gets a guessed kind (x8: Texture2D, x4:
ByteAddressBuffer); a later use that says otherwise is learned (`LoopHints`, `kHeapKindHint`) and the
program lifted again.
* **getDimensions goes to its first use**, past stores (it reads the descriptor, not memory): the
  lift makes it where the back end decoded the T#, often above a store DXC had it after
  (2a082263).
* **Conditions made of and / or** (`set_dxc_layout`): the leaf compares first, an inner tree's before
  the outer one's, each tree's in operand order; then the and / or, inner first. `all(id < d)`, a
  vector compare scalarized, is `x, y, z, and x y, and z (and x y)` after LLVM's reassociation
  (2a082263; the operand-order rule had z first), and `and x, y` stays x, y where the back end swapped
  the compares (0e96362d).

**250 lift, 165 identical** (compute, 2026-12-06; 17 more identical than before, none lost).

**Halves** (2026-12-06, lab with the GDK's dxc; `v_fma_mix_f32` is in 1,412 of the 2,682 compute
containers, f16 arithmetic in a few dozen): `min16float` is DXIL's `half` (min precision: shader
flag 0x20, LowPrecisionPresent), with `fptrunc` / `fpext` and half arithmetic (`fmul fast half`).
The back end computes it in f16 or folds the conversions into the mix forms:
* `v_cvt_f16_f32` is `fptrunc float to half` (or f32tof16, legacyF32ToF16, on the bits);
  `v_cvt_f32_f16` is `fpext` (or f16tof32, legacyF16ToF32).
* `v_fma_mix_f32 d, a, b, c`: each source f32, or f16 where op_sel_hi says so, from its low or high
  half (op_sel); neg_lo negates, neg_hi is abs. `min16float a * float y + z` is `fpext(a) * y + z`
  (op_sel_hi [0,1,0], the f32 operand first); `f16tof32(u) * f16tof32(v >> 16) + z` is mix with
  op_sel [1,0,0] (legacyF16ToF32 of `lshr v, 16`); `(float)(ha * hb)` is mix with c = 0.
* `v_fma_mixlo_f16`: `fptrunc` of the f32 result into the low half (`(min16float)(x * y)`); its
  f32tof16 is then only `and 0xffff`.
Lifted: a register a half went into holds the i32 its bits read as (f32tof16 of the half's
fpext, DXC's form) with the half beside it (`Lifter::halves`); a reader takes the one it needs (an
f16 source the half's fpext; data the i32) and the module's dead code removes the other. A mix
source with no half beside it is f16tof32 of the register (its high half: of `lshr x, 16`); the
operation an `fmul fast` where c is +0, else FMad (as `v_fma_f32`); clamp is saturate. Not yet: f16
arithmetic (`v_mul_f16` and others, rare), `v_fma_mixhi_f16`, packed `v_pk_*`.

**Also lifted** (same day, lab checked):
* `isnan` / `isinf` / `isfinite` are DXIL isSpecialFloat (IsNaN 8, IsInf 9, IsFinite 10); the back
  end's `v_cmp_class_f32` masks 3, 0x204, 0x1f8.
* `v_fmaak_f32` / `v_fmamk_f32` (a multiply-add with a literal: DXC's `fmul fast` + `fadd fast`
  with a constant) as FMad.
* **SampleCmpLevelZero** (`image_sample_c_lz`: the compare value is the first address register):
  DXIL `sampleCmpLevelZero` (65). Its sampler is a SamplerComparisonState: metadata sampler type 1,
  annotateHandle properties with bit 15 (0x800E), a COMPARISON filter in the root signature's
  static sampler (the S# has the compare function only). The declaration comes before the code is
  read: a compare sample learns it (`LoopHints`, `kSamplerCmpHint`) and the program is lifted again.
* Constants the back end makes from inline ones: `s_brev_b32 s, 1` (0x80000000, an S#'s last word),
  `s_not_b32` of a constant, `v_bfrev_b32` of a constant are constants (432 programs stopped at "an
  S# not made of immediate words" only for that).

**285 lift, 169 identical** (compute, 2026-12-06; none lost). Of the 35 newly lifted, 4 are
identical: the others are larger, and differ in order and registers (f3b7a0b9: the same
instructions, the two gathers' coordinates computed in another order).

**`v_fma_legacy_f32`** (the GDK's dumps call it `v_mad_legacy_f32`; 518 programs stopped at it) is
what the back end makes of `1 - saturate(a * b)`: `-a, b, 1.0 clamp` (a division `a / b` is
`a * rcp(b)`, a legacy multiply). The product's first operand is src0 unless it is a constant
(the constant goes to src0 and the negation to the other); `1 - saturate(-(a * b))` is the form
without a negation (lab: HLSL through the GDK's dxc and the round trip; `1 - saturate(x)` with
`x` a plain `fmul` gives it too, `saturate(1 - x)` does not). Lifted so (`Lifter::fma_legacy`); other forms (no clamp, 1 % of
them) as a fast multiply and add.

**Loops whose back edge's tail sits above the header** (LLVM's loop-top placement): `s_branch H2`,
then the tail [H, H2) that only the latches branch to (a phi's copy, EXEC for the next round,
loads), then the header H2 the way in jumps to. All 268 programs stopped at "a loop no path
enters" had it. H2 is the header; the tail is lifted at the latch, on the way back (a conditional
latch first splits: the tail's block between the latch and the way out). 6 more programs lift,
none identical yet (4aa33ae7: nested loops over one count N; the guard `N == 0` is one value both
loops' guards read, `s_cselect` once and `vccnz` twice. Keeping the jump's own condition for a
branch past a loop matched that form, but lost three programs whose guard is read once
(29ea1239), where the way on as the true side is DXC's. Open: a rule for the shared guard).

**303 lift, 174 identical** (compute, 2026-12-06; none lost against 169 of 285). Of the 129 that
differ: few in registers only, 22 the same instructions in another order, 38 by 8 instructions or
fewer, the rest by more.

**Against the old translator** (the 174 identical programs, all in the runtime's cache
`rt6\<marker>.dxil`, so all used by the game; DXIL instructions counted from `dxc -dumpbin`):
108,196 instructions old, 5,362 lifted (20x fewer; median 21x a program, up to 122x; 5 empty
programs equal); memory operations 9,122 to 757; branches 7,345 to 334. The old code is mostly bit
work and selects (descriptors read from memory and decoded, format decoding: 8ae8b9c4 has 62
heap handles and 62 raw loads, lifted 7 reads). Instruction counts, not GPU time: the driver's
compiler trims the old code and many of its branches are not taken. GPU timings are next (the
replay lab, when the user is away).

**Divergent loops, wave reductions, cubes and more** (2026-12-06, lab checked where noted):
* `s_bitset0_b32` / `s_bitset1_b32 d, n`: the back end's shrink of `and d, ~(1 << n)` /
  `or d, 1 << n` (it saves the literal); likewise `s_andn2` / `s_orn2` / `s_xnor` of an inline
  constant are the one operator on its complement.
* A uniform bool the back end keeps in every bit of an SGPR (`s_cselect s, -1, 0`), copied to a
  VGPR as data (`v_mov v, s`, read back by `v_cmp_eq_u32 -1, v`): `sext i1 to i32`.
* **Divergent loops** (the back end's form): `s6` holds the loop's lanes (EXEC at the entry); the
  latch narrows EXEC to the lanes leaving (`s_and_saveexec`), drops them (`s_andn2 s6, s6, exec`)
  and goes back while any is left (`s_cbranch_scc1` to a back-edge tail that starts
  `s_and exec, s2, s6`, so a lane whose bit is clear stays out). Per thread: back while its own bit
  of `s6` is set; the masks fold on each side of that branch (`Lifter::assume_all`). The tail's
  `s_and exec` is checked, so the rule applies only where the lanes leaving stay out.
* **HLSL `clamp`** on ints is the GDK's `__XB_Med3_I32` / `_U32` (`@xbox.Med3_I32(i32 13, ...)`,
  `_U32` 16; dxc-xbox-intrinsics.md), `min(max())` written out is IMax / IMin (lab). A clamp to
  constants stays IMax / IMin (identical already); other bounds the console form writes the call.
* **24-bit multiplies** (`v_mad_u32_u24`, `v_mul_u32_u24`: the low 24 bits of the two factors).
  The back end picks them itself only where known bits show both factors fit (AMDGPU's isU24);
  elsewhere the source asked: `__XB_MadU24(a, b, c)` / `__XB_MulU24(a, b)` (dxc-xbox-intrinsics.md;
  the GDK's dxc: `@xbox.MadU24(i32 22, a, b, c)`, `@xbox.MulU24(i32 28, a, b)`, scalar only, in the
  source's order; `MadI24` 21, `MulI24` 26, `MulI24Hi` 27, `MulU24Hi` 29; lab7). e68e4cd9's hash is
  one `__XB_MadU24(v.x, 12616645u, 1013904223u)` per component and `v.x = __XB_MadU24(v.y, v.z,
  v.x)` steps on full 32-bit values. Before this, 986 of 1,055 compute programs with 24-bit
  multiplies came back with fewer (30,294 gone, 28,905 `v_mul_lo_u32` more). `Lifter::mul24`: factors
  `fits_24` shows (a constant or mask of 24 bits, a shift right by 8 or more, below 65536, a
  thread's index in its group, a select of such) stay the plain multiply; others are the call
  (console form, a constant factor second) or the multiply of the factors masked to 24 bits (PC).
* **Wave reductions** (`WaveActiveBitOr` / `And` / `Xor`, `WaveActiveSum` / `Min` / `Max`): whole-wave
  mode (`s_or_saveexec s, -1`), the lanes left out given the op's identity (`v_cndmask`), DPP8,
  row_mirror and `v_permlanex16` butterflies, wave64 adding lane 32's half, `v_readlane 0`. One
  DXIL `waveActiveBit` (120) / `waveActiveOp` (119) of the value (lab: the GDK's dxc writes the
  plain DXIL ops; a uint sum is sop 1). `Lifter::wave_reduce`; the prefix form (row_shr) not yet.
* **Cube textures**: `v_cubeid` / `sc` / `tc` / `ma` are stand-ins the cube's sample reads the
  direction back from (face from cubeid, s and t made of cubesc / cubetc); the module's dead code
  removes them, and the lift fails if one is left.
* `v_madak_f32` / `v_madmk_f32`: an unfused multiply-add with a literal, as `v_mad_f32`.

**351 lift, 180 identical** (compute, 2026-12-06; none lost against 174 of 303).

**The big family through** (2026-12-06, same day; one family of ~300 large programs, 003dc965's,
stopped at one thing after another):
* **NonUniformResourceIndex** is the back end's waterfall loop: `readfirstlane s, vI`,
  `v_cmpx_eq exec, s, vI`, the descriptor's load and access, `s_andn2_wrexec r, r`,
  `s_cbranch_execnz` back. Per thread the body runs once with its own index: the head and latch
  are found before the walk (not loops), the index read as the lane's own, the heap handle
  non-uniform. A slot loaded again (each waterfall loads its own copy) is the same descriptor.
* A heap offset not made as `index << 5` here (a phi of the paths' shifts): the index is
  `offset >> 5` (correct; not yet the identical form).
* `v_alignbit_b32` with a constant: `(b >> c) | (a << (32 - c))` (a T#'s width field across
  dwords 1 and 2: GetDimensions reads it back).
* Cubes: `v_cubeid / sc / tc / ma` are the GDK's `__XB_Cube_ID / SC / TC / MA` (`@xbox.Cube_ID`
  17, `MA` 18, `SC` 19, `TC` 20; lab); the console form writes the call (read-none: gone where only
  a sample used it), the PC form the SDK's formula. A cube sample reads the direction back.
* Implicit-LOD `image_sample` in compute (SM 6.6 quad derivatives): DXIL `sample` (60), clamp
  undef, offsets 0 for the texture's dimensions, undef for a cube (lab). A compute module with
  derivatives declares validator 1.8 (1.6's per-stage masks refuse them; the GDK's dxc writes 1.8).
* Divisions whose 1 / y is `v_rcp_f32` (shared with DXC's own `1.0 / float(y)`) and whose
  refinement is scalar (`readfirstlane`, `s_mul_hi_u32`).
* Register reads: SBASE counts pairs, SRSRC / SSAMP quads (the division's tags were looked up on
  the wrong registers).
* `s_cmpk_<op>` compares with the 16-bit constant; `v_bfe_u32` with a variable offset and
  constant width (`(x >> o) & mask`) or offset 0 and variable width (`x & ((1 << w) - 1)`).
* Regions opened inside an outer one end where the outer ends (the back end widens EXEC once,
  with the outer's saved mask).
* Loop tails whose jump above goes elsewhere (code moved out of line): the header is the first
  target after the tail that a branch from outside the loop enters.
* `am-shaders lift` keeps a refused PC form's bitcode (`<name>.pc.bad.bc`; `dxc -dumpbin` reads it).

**681 lift, 181 identical** (compute, 2026-12-06; none lost against 180 of 351). The big family
lifts and validates (PC form) but differs from the game's code: 500 differ.

What stops the rest now (first thing met, compute): a branch into a region 151; LDS
(`ds_write2_b32` 137, `ds_write_b32` 106); a loop entered under a partial EXEC 121; a forward
`s_cbranch_scc0` on an SCC the lifter does not know 113; a16/d16 images 99; `s_setreg_imm32_b32`
hwreg 1 (the float mode) 94; a structured or constant buffer from the heap 88; `v_add_co_ci_u32`
85; `v_perm_b32` 70; `s_buffer_load_dwordx4` at a register offset across elements 68;
`ds_swizzle_b32` 64; ray tracing structures (PSV kind 16) 64.

**Memory, wave operations and the small ALU stops** (2026-12-06, same day):
* Buffer atomics (`buffer_atomic_<op>`, `cmpswap`): DXIL atomicBinOp (78) / atomicCompareExchange
  (79) on the resource's coordinates; GLC returns the old value.
* LDS: one `[lds_bytes / 4 x i32]` addrspace(3) array addressed by dword (DXC declares one per
  `groupshared` variable; the back end's layout is what the code shows). `ds_read / write` of 1-4
  dwords, `read2 / write2` (offsets in dwords, `st64` in 64s), LDS atomics as atomicrmw /
  cmpxchg. `s_barrier` is GroupMemoryBarrierWithGroupSync: barrier mode 9 (lab).
* `s_setreg_imm32_b32 hwreg(MODE, 2, 2), 0` before f16 work: the back end's own, no-op.
* Regions a jump from before their split goes around are joined where it lands.
* A udiv by a constant (LLVM's BuildUDIV): `mulhi(x, K) >> s` is `udiv x, d` with K = ceil(2^(32+s)
  / d) (the division's stand-ins; urem follows as `x - q * d`).
  When x is a constant too (a loop counter's first pass, folded into the phi), K is the larger of
  the two (2026-12-07).
* `v_bfi_b32 0x7fffffff, a, b` is `llvm.copysign.f32(a, b)`, which the GDK's dxc writes for
  `sign(x)` (with `select(x == 0, 0, ...)`; lab); the PC form its bits. `v_perm_b32` of bytes that
  stay in place: `(b & mb) | (a & ma)`.
* Lane operations (all lab-checked through the GDK): `mbcnt_lo(-1, 0)` [`mbcnt_hi(-1, .)`] is
  WaveGetLaneIndex (111); of a lane mask, WavePrefixCountBits (136; `__XB_MBCNT64(__XB_Ballot64)`
  compiles the same); `s_ff1 exec == lane` is WaveIsFirstLane (110); `ds_swizzle_b32` is
  `__XB_LaneSwizzle` (`@xbox.LaneSwizzle.<t>(53, v, offset)`; PC form QuadReadLaneAt / QuadReadAcross
  / WaveReadLaneAt); `v_readlane` at a constant lane that is no spill is WaveReadLaneAt.
* `v_add_co_ci_u32 0, u, c` / `v_subrev_co_ci_u32` are DXC's `add (zext c), u` / `sub u, (zext c)`.
* VCC written by scalar work is a plain register (the back end's when SGPRs run short).
* A break from a divergent loop: `s_andn2 sN, sN, exec`, `s_cbranch_scc0` to the exit; a thread
  leaves while its loop bit is clear.
* `am-shaders lift` writes the game's code (`<name>.game.bin`) for refused programs too.

* The atomic optimizer (AMDGPUAtomicOptimizer) of an add / sub of a uniform value at a uniform
  address: `if (WaveIsFirstLane()) old = atomic(countbits(EXEC) * v)`, the lane's result
  `readfirstlane(old) + WavePrefixCountBits(true) * v` (lab). Undone: no region (each thread's
  count is its one), the per-lane atomicBinOp's result read back. Structured atomics with no
  index are element 0. (The varying-value form, a wave scan, is not undone yet.)
* A heap slot loaded again reuses the descriptor only where the first load dominates.

**1187 lift, 208 identical** (compute, 2026-12-06; none lost against 187 of 849). No PC form is
refused by the validator.

What stops the rest now (first thing met, compute): a loop entered under a partial EXEC 142;
a16/d16 `image_load` 132; a structured or constant buffer from the heap 95;
`s_buffer_load_dwordx4` at a register offset across elements 78; a region still open where an
outer one ends 69 (after loop breaks); the varying-value atomic optimizer and `s_getpc_b64` jump
tables (mask high halves read as data) 63; ray tracing structures (PSV kind 16) 64;
`s_getpc_b64` 45; no `s_endpgm` (calls) 42; d16 buffer loads 61; a division's 1 / y used by
`s_mul_i32` 31.

**Layout, tables and packed addresses** (2026-12-06, same day):
* Lifter dword offsets count the program's 24-byte hash header (6 dwords); listings made with
  `dis.py` (which skips it) are 6 lower.
* An if's true side laid out after the false side's start: `P: s_branch B` over the else's EXEC
  flip H, the true side [B, J) ending `J: s_branch T`, T past the program's end a lone
  `s_branch H` (LLVM's block placement). The walk only goes forward (it took the jump back for a
  loop entered under a partial EXEC: 110 programs), so before the walk the true side is moved back
  to P, falling into H (`lift.cpp` relayout_once). The length stays (the removed branches are
  s_nop), branch offsets and s_getpc table addresses are recomputed; only clean cases move
  (nothing else enters or leaves the true side). Messages give the relaid offsets.
* NonUniformResourceIndex waterfalls are found before the loop-tail pass (which took a waterfall
  for a loop whose tail was laid out above it).
* `static const` arrays: DXC's `internal constant [N x T]`; the back end puts them after the code
  and reads them with `global_load_dword[xN]` at `s_getpc_b64` + offset (lab). Lifted as one
  constant i32 array per table start (a table ends at the next start or at the s_code_end padding).
* `image_load` with a16: the back end packs constant coordinates that fit 16 bits two to a
  register (lab: `Load(int3(0, 0, 0))`): the constant's halves.
* A break inside an if (`if (c) { ...; break; }`): the if ends at the break; the threads it
  skipped go on.
* VCC as data, `v_readlane` WaveReadLaneAt, the loop-break region fix: see above.

Heap structured / constant buffers (195 programs): the console code does not depend on the stride
or size (lab: strides 20, 36, 52 give the same code), but a PC driver may compute addresses from
the DXIL stride, so the PC form needs the real one: from the game's descriptors at bind time (to
decide), not guessed. Resource arrays indexed by a uniform value (`s_lshl_b64` of a sign-extended
index into a table, 112) are next.

**1275 lift, 209 identical** (compute, 2026-12-06; none lost against 208 of 1187).

**Halves, bytes and division forms** (2026-12-06, same day):
* `buffer_load_format_d16_*` / `buffer_store_format_d16_*` on a typed buffer: min16float elements,
  DXC's fptrunc of each loaded f32 (lab: `bufferLoad.f16` gives the same code) and fpext of each
  stored half; two halves to a register, low first.
* `v_pack_b32_f16` (two halves into a register), `v_pk_add_f16` / `v_pk_mul_f16` /
  `v_pk_fma_f16` (min16float2 arithmetic: op_sel picks the low result's source halves,
  op_sel_hi the high's; neg_lo / neg_hi).
* `v_lshrrev_b16` / `v_lshlrev_b16`: a shift of the low half that keeps the destination's high half
  (GFX10; lobomfz--victory-xmem `write_half` does the same). On f32tof16's bits (R11G11B10
  packing: `f32tof16(x) >> 5`) it is the plain 32-bit shift.
* The back end converts a y it knows is below 256 with `v_cvt_f32_ubyte0` (a mask, a shift by 24,
  umin / umax or a select of such): that is HLSL's float(y) of y itself. It writes -y as
  `~(y - 1)` where y is w + 1, and q * y as `v_mul_u32_u24` for such a y; the division steps take
  SDWA forms that read the step's register whole.
* Image addresses not in sequence (NSA) are read one field each when looking for a division's
  steps (it read a stale register next to the first address).
* d16 typed accesses mean min16float elements: `RWBuffer<min16float4>` gives DXIL component type
  F16 and `bufferStore.f16` / `bufferLoad.f16` (lab: identical; an f32 buffer stored from halves
  compiles to the non-d16 store). Resources are declared ahead, so a d16 access learns "F16"
  (kHalfHint) and the program is lifted again.
* `static const` tables read with scalar loads at a uniform index: `s_lshl_b64` of the index's
  sign extension, `s_add_u32` / `s_addc_u32` with the code address, `s_load_dword[xN]`; and in
  VGPRs (`v_lshlrev_b64`, VOP2 or VOP3 adds, `v_readfirstlane` into `s_load`). A loop whose tail
  sets the table address again reads it from the loop's register: the offsets' phi (each value
  the register gets is checked to be the same table's).
* Signed division by a constant (LLVM BuildSDIV): `mulhs(x, M)` (+ x), `ashr s`, plus the sign
  bit (of the quotient before or after the shift): sdiv x, d, d found by recomputing the magic.
* `s_flbit_i32_b32` is FirstbitHi (33); `sin` / `cos` of -x: the back end folds the sign into
  -1/2pi.
* `s_cbranch_vccnz` / `vccz` on a VCC the lifter cannot show uniform: WaveActiveAnyTrue of the
  bit (whether any running lane's is set; where the back end knew it uniform, the same).
  A VCC set to 0 or every lane (`s_mov_b32 vcc_lo, 0`) is a constant mask.
* `v_cvt_pk_u8_f32` is `__XB_PackF32ToU8(f, byte, u)` (GDK intrinsics page; lab: identical code):
  console form `xbox.PackF32ToU8` (61); PC form round to even, clamp to a byte, insert.
* A typed access with no index register is element 0 (`o[0] = ...`).
* Refusals that do not say where now carry the dword of the last instruction the walk met.
* A value set on some paths into a forward join and not on the others (a descriptor or nothing
  there): a phi with undef from those (LLVM's form of a variable set only in an if).
* `v_perm_b32` with a constant selector moving whole bytes: shifts, masks and ors grouped per
  source and shift (`(a << 8) | (b & 0xff)`, DXC's form of the byte packing).
* Typed atomics with no index register act on element 0; `image_store` with 16-bit constant
  addresses (a16); structured-buffer `s_buffer_load` spanning elements at a constant offset.

### Tail blocks, quads, halves and offsets (1793 lift; 237 identical of the 1738 round-tripped)

* **Blocks after the end.** LLVM's block placement puts a cold block (a switch case, an else)
  after the program's `s_endpgm`: one branch P in the body goes to it, and every way out of it
  is a branch to one join M after P. `relayout_tail()` moves it back in front of M (an
  `s_branch` over it where the code before M falls through), rewriting every branch and each
  `s_getpc_b64` + `s_add_u32` literal from a position map (the code and data after it may move
  by the dword). The forward-only walk then sees an ordinary if/else. 10 of the first 12 such
  programs lift.
* **DPP quad permutes.** `v_mov_b32` with a `quad_perm` control (all rows and banks) is HLSL's
  quad read: QuadReadLaneAt where all four lanes read one, QuadReadAcrossX / Y / Diagonal for
  the swaps (the GDK has no DPP intrinsic, so these come from HLSL; the round trip gives the same
  DPP moves back). `ds_swizzle_b32`'s quad mode shares the helper.
* **Scalar f16.** `v_add / sub / subrev / mul / max / min / fma / fmac / rcp_f16`,
  `v_exp / log / sqrt / rsq / fract_f16` and `v_cmp_*_f16` work on min16float halves (VOP3 op_sel
  or SDWA WORD_1 the high half; f16 inline constants and literals as half constants). The result
  goes into the low half with the high half kept (GFX10), or zero-padded (SDWA DWORD), or into the
  high half with the low half kept (SDWA WORD_1, UNUSED_PRESERVE). Packed `v_pk_max / min_f16`
  join add / mul / fma, and packed ops take f16 constants.
* **Offsets.** `image_gather4_lz_o`, `image_sample_lz_o`, `_l_o`, `_c_lz_o`: the first address
  register a constant of three 6-bit signed texel offsets (bits 0, 8, 16), HLSL's immediate
  offsets.
* `v_swap_b32` (the back end's register shuffle), `v_ffbh_u32` / `_i32` (FirstbitHi / SHi),
  `s_bfm_b32` / `v_bfm_b32` (`((1 << w) - 1) << o`).
* **WaveActiveCountBits.** `s_bcnt1_i32_b32 / _b64` of a lane mask (a compare's: v_cmp writes 0
  for lanes not running, so it is the ballot; of EXEC: the running lanes) is
  `waveAllOp` 135 (WaveAllBitCount) of the lane's bit.
* **Atomic optimizer, value in a VGPR.** The head may multiply the count by v with
  `v_mul_u32_u24` / `v_mul_lo_u32`, and the tail be one `v_mad_u32_u24 prefix, v, base`: the lane's
  own result (the count is 1 per thread, so the atomic's value is `1 * v`).
* **Texture atomics.** `image_atomic_<op>` (add, and, or, xor, s/umin, s/umax, swap, cmpswap) on
  an RWTexture: atomicBinOp / atomicCompareExchange at the texel's coordinates.
* **Offsets after a relayout.** The program's descriptor-load list is keyed by code offset; a
  relayout moves code, so the lifter keeps each dword's original offset (`origin`) and looks the
  list up by it (a moved heap load had found another load's record: "from the other heap than its
  class", "listed as from a table").

### Descriptors chosen by the path, tails merged into regions, scans, gathers at a level (2,111 lift)

* **Tail merging of accesses.** Lab (GDK dxc + round trip): the back end never sinks two
  accesses on its own (`if (c) A[id] = v; else B[id] = v;` keeps a store and an `s_endpgm` on each
  side), DXC refuses a resource chosen by a branch ("local resource not guaranteed to map to unique
  global resource"), and a resource array or heap index chosen by the branch gives one load at a
  register offset. So the game's one access after a join, with the descriptor loaded at a
  different constant offset on each path, is LLVM's tail merging after register allocation of
  two accesses that came out alike. Undone: at a uniform join, a descriptor register that holds a
  different descriptor on each path becomes a choice (`SKind::Choice`, with a phi of the path's
  number); an image, buffer or `s_buffer_load` access through a choice is lifted once per path
  (`split_access`: a branch on the path number, every choice of that join resolved to the path's
  descriptor) and the results joined.
* **Tails merged into a region** (was the largest stop after the heap buffers, 131 programs): a
  uniform `s_branch` from one path jumps to the last straight stretch of another path, which runs
  there inside an EXEC region it opened, up to the `s_mov exec, sN` that ends it (the cubic solver
  in 0a7ce145: the linear case's `t = |d| >= eps ? t : -1` jumps into the quadratic case's
  identical `v_cndmask`). The same tail merging. Undone: the refusal (`arrive`) records the target
  (`kDupHint`) and the program is lifted again; then the jump lifts its own copy of the stretch
  (`tail_copy`, straight code only) and goes to the EXEC restore, as a jump past the region does.
  The round trip merges the tails again. 126 of the 131 lift; 5 stop at loops entered under a
  partial EXEC.
* **A divergent loop's exit inside an if that ends at the latch** (`if (c) { x = 0; break; }` as
  the loop's last statement: the if's threads drop themselves from the loop's mask and EXEC is
  only restored by the back-edge tail): the ifs opened inside the loop join at the latch first.
* **A divergent loop on a break mask** (LLVM's SI_LOOP; 36 refused compute programs, 2026-12-07):
  `s_or sB, sC, sB` gathers the threads leaving (sB is 0 on the way in), `s_andn2 exec, exec, sB`
  drops them, `s_cbranch_execnz` goes back while any is left, `s_or exec, exec, sB` after the loop
  gives them back. Per thread: back while its EXEC bit is set; on the way out EXEC is true again
  (the masks there as they are where the bit is clear). The break mask, 0 on the way in and no
  lane on the way back, is the same register at the header (no phi). A region open around the
  whole loop stays open (inside it EXEC is true). With it, what the walk met next:
  - an if whose skipped threads come back by `s_or exec, exec, sD` with `sD = exec ^ saved` (no
    execz): on the skip path the region's condition is false, so sD is known (write_exec);
  - the instruction that makes an else (the flip, `s_or_saveexec`) counted its own changes (the
    restored masks, D2) as writes inside the else, so the skipped side lost them: a region now
    ignores the instruction that made it (`made_at`);
  - `v_writelane` (a spill) and `s_mov d, s` inside a region run for the whole wave: where the
    source held the same at the split, the skipped side has the slot / register too.
  35 of the 36 lift; 6f126182's is an if whose join the back end laid out above it.
* **Dead else** (4efd015d and 12 more): `s_and_saveexec s[2:3], s[0:1]` with s[0:1] a saved EXEC
  (every running thread in it), then the else's `s_andn2 exec, s[2:3], exec`: EXEC is empty and
  the `s_cbranch_execz` after it always jumps. Lifted as that jump; blocks only the dead code
  reaches end `unreachable`. Ours are shorter than the game's (its else is kept).
* **SCC kept** where the hardware keeps it: `s_ff1`, `s_flbit`, `s_brev` and `s_mov` to EXEC do
  not write SCC (the lifter forgot it after the first three and every EXEC write; `s_brev` was even
  modelled as setting it); after a waterfall SCC is 0 (the wave leaves when no lane is left;
  6477bea8 selects on it). Input modifiers on `v_cvt_f32_f16` and `v_sin` / `v_cos` are the same
  after the exact conversion: fabs / fneg of its result (14 programs). `v_mad_i32_i24` /
  `v_mul_i32_i24` are `xbox.MadI24` / `MulI24` (PC form: the low 24 bits sign-extended).
* **Blocks the back end moved** (the next refusal group, "a loop entered under a partial EXEC",
  37 programs): `v_cmpx; s_cbranch_execz 1; s_branch far` puts the then side at the program's end,
  and it jumps back up (6477bea8: chains of such blocks). The linear walk takes the join for a
  loop header. The relayout before the walk (`relayout_once`) already puts such a then side back;
  it missed a then side that jumps straight back (no trampoline past the end), trampolines whose
  `s_endpgm` earlier steps had moved away, and stopped after 64 steps (now: bounded by the
  code's size). Still refused (33): the code after a join jumping into the middle of a moved
  then side (270edd9c and 4 more), moved blocks into tail-merged code (15da2851), a `for`
  loop's condition copied into the latch tail, which jumps into the body (9f5259a0). These need
  a general reordering of the blocks (a CFG layout pass), not one more shape.
* **Two narrowings, one region** (179531c8 and 9 more): `v_cmpx a; s_mov sI, exec; v_cmpx b` with
  no vector work between makes one region on a && b; the inner end `s_mov exec, sI` gives EXEC
  `a`, part of the skipped threads. Where the region's condition implies the new EXEC (`implies`:
  a side of the and), the paths join and EXEC stays narrowed (the next vector work splits on
  it); in the join a mask true inside and implied by the condition keeps its skip-path value.
* Small ones: `s_abs_i32` (IMax(x, -x); SCC = D != 0), `v_xnor_b32`, `v_alignbyte_b32` (alignbit
  by whole bytes). Not yet: `ds_write_b16` / `ds_read_u16` (16-bit groupshared; the LDS model is
  dwords, a read-modify-write would race), `v_movrels` / `v_movreld` (registers by index), the
  integer division's variants (29: selects of the divisor, the atomic base), ray queries (64:
  PSV0 resource kind 16, RTAccelerationStructure).
  Full compute run (2026-12-07): 2,409 lifted (+25), 273 refused, 268 identical kept; hunk
  distance 3 closer, 2 further; vertex / pixel guard 1274 / 1274.
Full compute run with these (2026-12-07): 2,384 lifted (+82), 298 refused, 268 identical kept;
the hunk distance of 3 programs closer, 4 further; vertex / pixel guard 1274 / 1274.
* **The atomic optimizer of a value that differs between lanes** (26 programs): the whole-wave
  section's DPP reduction (`WaveActiveSum`, wave_reduce) feeds the first lane's atomic, and each
  lane's result is the first lane's plus a whole-wave **prefix sum**: `v_cndmask vT, 0, vX`, a copy,
  DPP `row_shr` 1, 2, 4, 8 adds, `v_permlanex16` under EXEC 0xffff0000, (wave64) lane 31's total
  added to the high half, then `v_sub vU, vU, vT` (exclusive): `WavePrefixSum(x)` (wave_scan).
  Undone like the uniform form: each thread adds its own x, and the tail `readfirstlane(old) +
  WavePrefixSum(x)` is the thread's own result. The dead `WaveActiveSum` goes. Two came back
  bit-identical.
* **`XB_GatherLevel`** (`image_gather4_l`, `_l_o`; dxc-xbox-extensions.md "gather-level"): a
  gather at a mip level, `xbox.GatherLevelRed/Green/Blue/Alpha.float` (ops 256-259; 260 is
  `XB_GatherLevel`, the same as Red), arguments as `textureGather`'s, the offsets undef without
  them, the level last. D3D has no gather at a level, so the **PC form** reads the footprint's four
  texels with `sampleLevel` at their centres, at the mip the level rounds to (Round_ne of
  max(level, 0)), through the same sampler (so its addressing and border apply), in the gather's
  order (x: (u0, v1), y: (u1, v1), z: (u1, v0), w: (u0, v0)); cubes are not lifted in the PC form
  yet. Not checked on the GPU yet: the rounding of a level halfway between mips, and the sampler's
  own LOD clamp.
* **Bit fields with a variable field.** `__XB_UBFE(width, offset, value)` / `__XB_IBFE` are DXIL's
  `Ubfe` / `Ibfe` (ops 52 / 51; lab), valid on PC too: `s_bfe` of `width << 16` (or that ORed
  with an offset) lifts to them. A field `offset | width << 16` with a constant width (an OR, or
  `s_bitset1` of the width's bits) stays `(x >> o) & mask`, now for any offset (the back end fused
  it only where it knew the offset's bits 16-22 clear, e.g. `(i % 4) * 8` of a counter it knows
  is not negative: a byte of a packed word).

* **One end several paths share.** The relayout leaves one `s_endpgm` that later paths jump back
  to (`s_branch` or `s_cbranch_execz` backwards): no loop. `s_branch` back to it ends the path
  (its open regions end with it, as at `s_endpgm`); `s_cbranch_execz` back to it ends the threads
  EXEC leaves out (they wait out the rest of the wave's code); a uniform `s_cbranch_scc` / `vcc`
  back to it, with no region open, is a return. All go to the one return block (22 programs that
  stopped as "a loop entered under a partial EXEC").
* **A flag tested after a join.** `found = false; if (c) { load ...; found = ...; } if (found) {
  use }`: on the path that skipped the loads the register holds other data (a descriptor word, one
  chosen by the path, a lane mask, the first lane's number), and that path never reaches the use
  (the flag sends it away). The merge's rule for a value on some paths and no data on the others
  (a phi with undef there) now takes those kinds too (46 programs that stopped as "sN read as data
  (kind 0)": none of them were the hand-written lane loops).
* **A constant buffer's array at a row a lane chooses** (`a[i]`, `b[i]` after it): `buffer_load
  idxen` of the CBV. The lab: the back end's V# for a root CBV gets a 16-byte stride (`s_bitset1
  s5, 20`), so the index is the row (`b[i]` after `float4 a[64]` is row `64 + i`) and the offset
  the place in it: `cbufferLoadLegacy(row + offset / 16)`, component `(offset % 16) / 4` (27 of 36
  programs; the rest stop later).

* **Smaller ones:** a uniform bool kept in every bit (`s_cselect s, -1, 0`) ANDed with a value is
  data (`c ? x : 0`), not lane-mask logic; `s_cselect_b32 s, 0, 6` is data too (the lane-mask
  select needs both sides masks or 0 / every lane); `v_add_co_u32` / `v_sub_co_u32` with the carry
  as a lane's bit; a 64-bit `v_cmp(x)_eq/ne_u64` against 0 is `(lo | hi) != 0`.
* **Open bug:** 8f3de9fb and c4478a23 lift with a handle annotation used in a block it does not
  dominate (the validator refuses the PC form: "pc invalid"; the console form goes to the round
  trip). An edge's recorded `from` block is not the real predecessor somewhere on the path through
  a flag tested twice (block 1558 branches again on the condition 1467 already took); find which
  construct records it.

Seen, not done yet: a `Buffer<T>` read with `s_buffer_load` (19; a uniform index into a typed
buffer gives `buffer_load_format` in the lab, so the source is something else); 16-bit LDS
accesses (`ds_read_u16`, `ds_write_b16`, 13: the LDS is modelled as dwords; check DXC's layout of
a 16-bit groupshared array first). The game's half dot products stay packed (`v_pk_mul_f16`, `v_pk_fma_f16`,
then the two halves added) where ours come back as scalar f16 (the DXIL was probably a half
`dot`); the game spilling to scratch where the round trip does not; a udiv and urem of the same
operands expanded twice where the game shares one expansion.

## The census (25,889 containers, the GDK's dump)

Programs by hardware stage (all 26,084 programs, `summary.tsv`), and those with no branch and no
LDS (the easy ones): PS 12,056 (1,821); PRS (primitive shader: NGG, vertex work) 8,765 (0); CS
2,682 (155); VS 2,191 (1,031; no NGG: `pipeline: GCN`); ES 195 and GS 195 (geometry shaders; 0).

## Plan (agreed with the user, 2026-12-04)

1. **Catalogue** the back end's patterns: the game's programs (dump, summary) and our own test
   compiles with the GDK's `dxc`.
2. **Lifter**: console code -> a clean program (real if/else and loops, uniform values as plain
   values, resources by what they are), keeping each resource and memory access as recorded intent
   (texture from table slot N, buffer address from constant M) so the PC binding is chosen last.
3. **DXIL** with our own writer (`shader\dxil\`), signed by DXC's assembler.
4. **Proof**: the round trip, bit for bit; the lab only for what cannot be.
5. Hot programs measured, then one batched recompile with the user's OK.

Easy programs first: straight-line compute (`summary.tsv`: hw CS, no conditional branch, a few
hundred bytes: `ClearHistogramCS`, `CS_CopyDepth`, `CS_ResetIndirectArgs`, ...).

## Open points

* Typed resources' element type (`RWBuffer<uint4>` or `<float4>`) does not show in the code (the
  format is in the descriptor): the round trip cannot tell, PC views need the right one.
* Merged stages (ES + GS, LS + HS) and NGG programs (PRS): split back into one DirectX stage each.
* Memory: buffers whose address is loaded from memory (16 % of V# uses in the survey); decided
  after the decompile, with the game-code chokepoints.
* Loops the back end unrolled: roll them back up (repeated stretches whose constants step by the
  same amount, the first pass with its zero term folded away).
* Where the layout rules are unsure (a `fadd` that was `precise`, operand order of intrinsics),
  a program can be lifted in a few layouts and the round trip picks the identical one.

## Findings 2026-12-07 (class tables of the full runs; each says whether it is in the lifter)

* **Packed halves are Xbox intrinsics in DXC's DXIL** (lab8 `h4.hlsl`, `h5.hlsl`, GDK dxc with
  `-enable-16bit-types`): the front end packs `float16_t` vector arithmetic itself into calls on
  `{half, half}` pairs, all `readnone`: `xbox.V_PK_ADD_F16` (219), `V_PK_MUL_F16` (220),
  `V_PK_MIN_F16` (223), `V_PK_MAX_F16` (224), `xbox.PackedFSub16` (333, also negation:
  `PackedFSub16({-0, -0}, r)`), `PackedFDiv16` (346); `mad` is a packed multiply then a packed
  add. Pairs are built with `insertvalue` (x, y | z, w) and read with `extractvalue`; a packed
  result feeds the next packed call as the pair. 3823becb (`half4 a - b`, two `v_pk_add_f16`
  with neg) comes out in the game's order only that way (`fsub` per half, our form, gives the
  pairs swapped). 33 compute programs have packed f16 ops (none in vertex or pixel). **In the
  lifter (console form, `Lifter::packed_halves`; `dxil::Op::Insert` for `insertvalue`):** a
  register a packed call wrote passes its pair on, other sources are built (low, high as op_sel
  picks), `a - b` (neg on src1 in both halves) is PackedFSub16(a, b), another negated source
  PackedFSub16({-0, -0}, x) first, `v_pk_fma_f16` a packed multiply then add (DXC's `mad`);
  halves negated differently stay scalar. 8 of the 33 became identical, none lost (3823becb,
  023ff4a4, 15ddb70a, 24dc3ed5, 5ac52a9c, 9f037fd4, d0626bc8, d9ee52e3).
* **Packed pairs in component order, step by step** (lab9 `pm1.hlsl`, `pm2.hlsl` on 18a2c386,
  `max(s * x, x)` of a `half4`): DXC makes a vector operation's pairs one step at a time, both
  pairs per step, the xy pair first: the operand pairs, then the calls, then the results'
  halves. The console's scheduler may emit zw first (18a2c386, b3edfcf7: the zw multiply, the
  xy multiply, the zw max, the xy max), and gives zw first back for DXC's order, xy first for
  ours. In the lifter: a packed instruction right after one of the same operation and modifiers
  that does not read its result pairs with it, and both are made again step by step, the one
  whose operands stand first in the function first (`Module::permute` reorders what was just
  made). A half the instruction converted itself (a scalar's f16tof32, made again for each)
  stands where its register's value does. 18a2c386 and b3edfcf7 became identical.
* **Halves through a join are `phi half`** (lab9 `br1.hlsl`: a `half4` multiplied on both sides
  of an if / else, four `phi half` after it, x, y, z, w). We joined the registers as i32 and
  repacked them (`v_pack_b32_f16`, `v_perm_b32` in 15 programs). In the lifter (`merge`): a
  register holding two known halves on every path joins as a phi of each half, its bits made
  again after them.
* **DXC hoists what both sides of an if compute alike** (`-Odump`: `dxil-gvn-hoist` runs after
  `gvn`; its source, DxilSimpleGVNHoist.cpp, read in `tools\downloads\dxc-src`). The packing
  pass runs much earlier (`replace-with-xbox-packed-op`, before mem2reg), so the pairs both
  sides build from a load made before the if are hoisted above it; built in each side, the
  back end packs them again there (697c20c4: a `v_pack_b32_f16` per pair on each side). The
  rule (our words): at a conditional branch whose two targets have no other way in, number the
  targets' pure instructions (then target, then else target) by operation, flags, types and
  operand numbers (commutative operands and compares sorted); in the else target's order, each
  number the then target has too, whose instructions all have the very same operands, moves
  (the then target's copy) to the end of the branching block, the copies replaced. Pure:
  operators, casts, compares, selects, GEPs, insert / extractvalue, readnone calls, and the
  readonly dx.ops the pass lists (cbufferLoadLegacy, Sample, SampleBias, SampleCmp,
  SampleCmpLevel, SampleCmpLevelZero, SampleGrad, TextureLoad, TextureGather(Cmp),
  GetDimensions, CheckAccessFullyMapped, CalculateLOD, the MS sample position and count);
  not SampleLevel, not buffer loads; annotateHandle does not exist yet then (each use's own).
  Blocks in postorder. `Module::hoist_common`, after `retype_floats`, before `sink_to_uses`.
  Not where either side's dominated region holds a loop: the back end splits a loop guard's
  skip edge into a block of its copies (a0c4da85: `tid.y << 2` there and before the loop), so
  the lift has two sides where DXC's guard went straight to the loop's exit (two ways in, no
  hoist); hoisting them moved six packed programs' first difference to the program's start.
  First full run with the pass (no loop rule): 942 programs' DXIL changed, 0 gained, 0 lost.
* **Halves a loop carries are `phi half` too** (f1216add, a `half4` sum over a loop: the game
  keeps x, y, z, w each in a register's low half and packs them with `v_pack_b32_f16` at the
  loop's top). In the lifter: a latch that finds a register changed whose low half is known
  there and at the header learns hint `h` (programs with packed halves only: elsewhere such a
  register may be DXC's uint of an f32tof16); the retry makes `phi half` variables of the low
  half and, where every entering path knows it, the high half; a back edge without them
  learns `p` (a plain phi). Open in this family (f1216add, 32eb40d7, 69925028): the game
  stores the halves to group shared memory packed (`v_pack_b32_f16`, `ds_write2_b32`: DXC's
  `half` stores merged), we store integer bits. DXC's form (lab9 `gs1.hlsl`, `groupshared
  float16_t4 gs[64]`): one global `[256 x half]` in address space 3, a `store half` / `load half`
  per component through `getelementptr` at `add i32 k, (mul i32 i, 4)` (left unfolded: the
  multi-dim-one-dim pass runs after the last instcombine), alignment 4 on even components and
  2 on odd. Needs an LDS model of the program's variables with their element types (ours is
  one i32 array of dwords).
* **697c20c4's family** (697c20c4, 7adf28fb, cd2473ae, e30009cd) now match in their packed part;
  they still differ in the scalar order of `(n & -((f >> 1) & 1)) + (f & 1)` (`s_bfe_u32` then
  `s_and_b32 f, 1` before the `s_sub_i32`); guesses with `?:`, `*` and either operand order
  (lab9 `br1`..`br5`) do not give the game's order either. Open.
* **`s_setreg_imm32_b32 hwreg(HW_REG_SHADER_FLAT_SCRATCH_LO/HI)`** at a pixel program's start
  (the GDK's dump names them so; 0 and 0x400) heads the largest pixel classes (about 3,000
  programs) but is a symptom: it appears in large programs (median 1,500 to 6,500 DXIL
  instructions) and on our side almost never in the same programs as on the game's (148 both,
  1,284 ours only, 1,769 the game's only); no scratch is used, flat input reads match exactly.
  Fix the programs' other differences; do not chase it.
* **Interpolation order** (pixel, `v_interp_p1 attr1.x | attr1.y` 273, `attr1.x | attr0.y` 294):
  0f878d16 loads row 2 `x, y` first in our DXIL (decompile-ps.md's rule) yet the back end
  interpolates `y` first, the game `x`. Open: the attribute-to-row mapping and a lab with a
  partner VS.
* **Large compute families**: `v_lshrrev_b32 | v_and_b32` (232) is mostly one family of 13,000 to
  16,000 instruction programs (377a9028, 00599c3a, 83e3bc9b): `p >> 16`, `p & 0xffff` of a loaded
  value inside a branch, merged by phis whose order differs (DXC's mem2reg puts each phi at the
  block's front: a block's phis in reverse declaration order, lab8 `phiA`..`phiD`).
* **If / else is SI_ELSE, not two ifs** (077f2d04; lab3 `ie1`, `ie2`): the back end lowers
  `br c, then, else` to `s_andn2 exec, saved, exec` where the then side ends (then usually
  `s_cbranch_execz` to the join, `s_or` / `s_mov exec, saved` there). We lifted the flip as a
  second `if (!c)` around the else, whose values joined with the then side's in phis; the back
  end kept a stale register (the loop counter) live through them, and the "fewer `s_andn2`"
  class followed (1,084 compute programs). In the lifter (`begin_else`, from a vertex worker's
  untested patch): a skipped if's threads arriving at the flip, or the flip while the then
  region is still open, make the else: the branch goes `c ? then : else`, the else starts from
  the skipped state (masks under `!c`), the then side's end jumps to the join. With
  `s_cbranch_execz` after the flip the region is closed (the then side's end is the join's
  skip edge): a uniform jump may arrive past the else, and the back end's tail merging shares
  one else body between two ifs (01680dd4); an open region refused 277 of 353 sampled
  programs. Scalar work between the flip and its branch (uniform loads, shifts: 654 programs)
  runs on both paths; a branch back to a shared `s_endpgm` closes at the end. Image addresses
  are checked for division steps where read (the operand table's width over-read v2 in
  3ffa2f4c's else). Full compute run: 2,187 lift (+37), 260 identical (+5), none lost.
  077f2d04's first difference moved from dword 12 to 115.
  A second form (07380fc0, 0e25c0c0, 03234ada): `s_and_saveexec D, c; s_xor D, exec, D` at the
  if, then at the then side's end `s_or_saveexec D2, D; [copies]; s_xor exec, exec, D2`, the else,
  `s_or exec, exec, D2` at the join. D is the skipped threads (known false under the then side),
  D2 all of them; copies between are the then side's (phi inputs). Both ways in are lifted
  (`or_else_at`, `begin_or_else`): a skipped if's threads arriving there (the then side ends in
  an execz to the `s_or_saveexec`), and the open region.
* **Unrolled loops come back unrolled again** (077f2d04's last loop: 25 iterations, the game
  unrolled by 5, step 5): we lift the five bodies, and the back end unrolls that loop (trip
  count 5) once more, by 2, ten bodies. The DXIL had one body (DXC does not unroll without
  `[unroll]`); the lift must re-roll it (LLVM's loop-reroll: N copies of one body whose
  induction uses are `i + k`, the step N) for the back end to unroll it as the game's did.
  Open. A proxy scan (a scalar counter stepping by a constant k > 1, compared with a multiple
  of k) finds 75 of 2,682 compute programs, most `5x2` (10 iterations by 5, often two loops).
* **A barrier in a group of one wave is only its wait** (lab10 `gb1`..`gb7` on 1ea99928, 8x8
  threads, wave64): the back end drops `GroupMemoryBarrierWithGroupSync`'s `s_barrier` when the
  group is one wave and keeps the fence's `s_waitcnt lgkmcnt(0)`; with no s_barrier to lift we
  lost the barrier (the game's wait after an `InterlockedMax` nothing reads). The `vmcnt(0)` +
  `s_waitcnt_vscnt` form is All / DeviceMemoryBarrier's. An `s_nop 0` near it is code alignment.
  In the lifter (the walk): an `s_waitcnt lgkmcnt(0)` with only LDS writes in flight since the
  last (nothing comes back: no scalar load, LDS read or returning atomic), no s_barrier after
  it, is a barrier: mode 9 in a one-wave group under a full EXEC, else 8 (the fence alone).
  Unknown where paths meet. Evaluation sample: 1 gained (5f2c314f), 14 closer, none further.
  Where paths meet the in-flight state is not known (the walk follows the code's order: in
  150139f9 and its four siblings the `if (tid == 0)` body, which writes the LDS, is laid out
  after the join it returns to). There the wait's neighbour decides: the back end waits right
  before the first instruction that needs a pending result, so an `lgkmcnt(0)` (no vmcnt) whose
  next instruction (past nops and waits) names no register any scalar load or LDS read of the
  program writes, in a program that writes the LDS, is the fence too. Not decided by it: a next
  instruction that is a branch, an EXEC write (the back end waits before control flow, for the
  other path: 320e886e), a scalar or LDS access, `s_sendmsg`, or names no register
  (`s_mov_b32 null, 0`). Descriptor fields count quads (SRSRC, SSAMP) and pairs (SMEM's SBASE).
  Without the barrier DXC forwards the body's LDS store to the join's load (a phi and an else in
  our code). Evaluation sample: 5 closer, none further; the siblings then differ by one register
  swap only (value order).
* **Separate groupshared arrays** (lab10 `ds1`..`ds5` on 29309965): the game reads `g[t]` and
  `g[t + 16]` with two `ds_read_b32` (offsets 64 and 0); one `[32 x i32]` (ours) merges them into
  `ds_read2_b32`; two `[16 x i32]` arrays give the game's reads (writes merge across arrays all
  the same: `ds_write2_b32`). The back end lays the arrays out in reverse order of first use
  (the array written first at the higher offset: ds5 identical; declaration order and names do
  not matter). A per-variable LDS model would split where two adjacent mergeable reads of one
  base were not merged (evidence of two arrays); about 10 to 20 compute programs show that form
  (184 have some LDS merge hunk, most following other differences). Open.
* **The constant data after the code** (2026-12-07, evening): 985 of the 2,682 compute programs
  end `s_endpgm; s_endpgm; <n>; <n data dwords>; s_endpgm` before the `s_code_end` padding: the
  DXIL's `static const` arrays, written by the back end whether the code reads them or not (918
  lifted ones had none in our round trip: the code had folded every read, e.g. 6057bf39's blur
  weights and offsets, and the writer dropped the unused global). The lifter now finds that block
  (`data_tables`), makes one `internal constant [N x i32]` per table start the code reads plus one
  for the data before the first, up front in address order, and keeps them in the console form
  (`Module::keep_global`; the PC form drops the unused ones: the validator refuses an unused
  internal global). A table the code reads now ends before the final `s_endpgm` (it took that
  dword in: n one too many, 0b1569b8). 6057bf39 and b1f40787 identical.
* **A bool kept in a VGPR across blocks** (a0f4005f): `v_cndmask_b32 v, 0, -1, c` at a path's end
  and `v_cmp_eq_u32 -1, v` after the join are DXC's `phi i1`. Where every path brings 0, -1 or
  such a select, the join is an i1 phi (the register reads `select(phi, -1, 0)`), and an eq / ne
  of that select against -1 / 0 is the bit itself. (An i32 phi of selects: the back end makes
  `v_bfe_i32` of the bit.) Only at an if's join (a skipped path and one other): at uniform joins
  or joins of more paths the source had an int (`int m = c ? -1 : 0`), and the rule everywhere
  took 10 large programs further (dc64c0aa 12,262 -> 17,397 hunk distance; joins only: 12,337).
* **`v_lshl_add_u32 x, c, x`** is DXC's `mul x, 2^c + 1` (f9892838's `x * 3`): written as shl
  and add, the back end merged the add with the next one into `v_add3_u32`. And `x - (x / d) * d`
  is DXC's `urem x, d` (87de3b1a's `x % 9`: the back end's expansion multiplies the quotient by 9
  with `v_lshl_add_u32 q, 3, q`; as a multiply and a subtract it went further).
* **A group of one thread reading v0** (300f1cf7, `[numthreads(1,1,1)]`, `if (index == 0)`):
  SV_GroupIndex. The console compiler folds SV_GroupThreadID.x to 0 in such a group (the whole
  if went), not the flattened index.
* **Refusals that were the lifter's reading** (same evening; 28 division-step and 33 partial-EXEC
  refusals, 40 lift now):
  - A lane mask in wave32 is one SGPR: `v_cndmask_b32 v2, v3, v2, s1` read s[1:2] (the operand
    table's width is wave64's) and found a division's z in s2 (`reads_tag`). SDWA sources are
    VSRC0 / VSRC1 with their S bits (the table's SRC fields read the wrong registers).
  - The walk and the pass before it stop at the constant data (its count and dwords decoded as
    code gave branch targets in it); the walk may end on a loop's back edge laid out after the
    last `s_endpgm` (every path ended).
  - The atomic optimizer's tail with v a power of two: `v_lshl_add_u32 prefix, c, base` (the
    running lanes' count shifted, `InterlockedAdd(x, 4, old)`); with v a value: the count times v
    is `1 * v` (each lane's count is 1).
  - `x / d` where the magic takes 33 bits (LLVM's BuildUDIV, IsAdd): t = mulhi(x, K);
    `(((x - t) >> 1) + t) >> (s - 1)` (2046564d's x / 25: the divisor found by checking the
    sequence's quotient on edge values). `(x / d) << k`: `mulhi << (k - s) & -(1 << k)`.
  - A 64-bit mask's high half remembers the bit: `v_mbcnt_hi` after the low half was written
    again (f1197d90).
  - **Block re-layout** (`relayout_rpo`, a fallback only where the walk refuses "a loop entered
    under a partial EXEC"): LLVM's block placement interleaves regions (78ea1c71: the
    `if (tid == 0)` body after the code it returns to, with that code's loop tail inside it).
    Every block goes after the blocks that reach it (a topological order of the CFG without its
    back edges, the original order where nothing says otherwise; a reverse post-order broke the
    loop-top tails the walk takes, so a tail laid out right above its header stays glued there).
    Branches are added or dropped where fall-throughs change; offsets and getpc literals
    recomputed. The choice carries from the PC lift to the console one (`LiftLearned::rpo`).
* **A bool kept at an inner join stays one at the outer joins** (152d7261, lost by the if-join
  narrowing and back): an `if` inside an `if` sets the flag; the inner join's `phi i1` flows into
  the outer join with constants from the other paths (four edges). The outer join takes it as
  `phi i1` too when one of its values is such a kept bool (`kept_bools`); the narrowing to two
  edges still holds for joins of constants and compares (dc64c0aa).
* **Waterfall indices are per lane** (setreg class, 00caf16c: the game's 19 waterfall loops, ours
  none): the index a waterfall reads (`v_readfirstlane sX, vI`) came from a buffer the lift
  judged uniform (its own analysis reads every SGPR value as uniform), so the heap handle had
  `nonUniformIndex` false and the back end read the first lane once. A descriptor loaded at a
  waterfall's index is NonUniformResourceIndex (`HeapDesc::waterfall`), whatever the lift's
  uniformity says: the back end's divergence analysis had judged it per lane.
* **Float merges of loaded members** (002cbeed: `float v = cb.m[i]` picked by a three-way switch
  on i): the lift merged the loaded words as `phi i32` and bitcast after; the back end then read
  the merged value back into an SGPR (`v_readfirstlane`) and compared in scalar registers, and
  its jump threading folded the second switch into the first. A `phi i32` only bitcast to f32,
  of constants and components a call returns, becomes `phi float` (`Module::retype_floats`); the
  switch region is then the game's to the instruction. Evaluation sample: 45 closer (-1,092
  instructions), 15 further (+336). The same for phis of computed floats (bitcast in): 128 closer,
  68 further, net worse; not kept.
* **Empty blocks** (`Module::remove_empty_blocks`): a block that only jumps on was removed only
  when it held nothing but its branch; blocks whose other entries were the lift's register reads
  and writes (forwarded, never written) stayed, so loop exits and uniform if / else sides with
  only the join's copies kept a block DXC's SimplifyCFG had removed (002cbeed: the back end then
  laid the copies out after the then side; the game's code has them right after the branch, the
  critical edge split there). Now every block whose only written instruction is its branch goes,
  but for an else side the lift opened after SI_ELSE's flip (`Module::keep_block`): DXC's IR had
  that block (2c380acc: `s_andn2 exec, saved, exec; v_mov v2, 1` twice, a flag set in empty
  elses; without the blocks the back end sets the flag before the if). Evaluation sample: 8
  gained, none lost, 120 closer, 32 further. And `(x & a) & b` where a's bits are all in b is
  `x & a` (instcombine; c7ce1dcb's 24-bit multiply mask on a 16-bit field).
* **SV_DispatchThreadID or the source's own sum** (bc522914, lab10 `sv*.hlsl`): the back end
  makes `dx.op.threadId` at the program's start whatever reads it (sv, sv2: either parameter
  order); a `gid.x * 128 + gtid.x` the source writes after a barrier is made there (sv3). So a
  `group id << k + thread id` the lift meets past the program's first block stays that sum
  (`Lifter::add`): 1 more identical, 14 closer, 2 further, on the `v_lshl_add_u32` classes.
* **A reduced vector compare's operands are whole vectors** (aab6ef71: `all(uint2(size) > id)`
  is `fptoui x, fptoui y, icmp x, icmp y, and`; the lift had each fptoui by its compare). The
  leaves of an and / or tree, like compares, seed a group per operand (`sink_to_uses`; evidence
  still needed). Evaluation sample: 1 gained, 17 closer, 5 further; vertex and pixel unchanged.
* **Order search on the nearest programs** (orders.py, 12-07 evening): single moves make
  b422d94b (a texture store's y `(v >> 8) & 4095` before x `v >> 20`) and f88189ee (a structured
  store's address `i + 2` before its value) identical; both against rules that hold elsewhere
  (texture coordinates y before x in general: 4 gained, 35 lost; 14fbdec2's value-first store).
  The source's choice again.
* **Tried, not kept (12-07 evening): pure values stop at the first store after them** (eb16d6c4:
  the game's three texture stores all after the mip arithmetic; ours interleaved, the arithmetic
  for the last store moved past the first two). For every value: 5 gained, 23 lost (2e7cac7b: a
  store's own address `i | 1` belongs right before it); for vector groups only: 1 lost, no gain.
* **Ties at an if / else (12-07 evening)**: `s_and vcc, exec, m; s_cbranch_vccnz X` with the way
  on an if's side (ending in `s_branch` past X) where LLVM's branch probabilities weigh nothing
  (`(x & 2^n) == 0`, an `and` of two compares: BranchProbabilityInfo's zero heuristic skips a
  single-bit mask) was `br m, X, on`, and a tie puts the true side X first (vccz). The game's
  code keeps the way on first: the IR was `br (xor m, true), on, X`, one compare for both
  branches (0f619b23, 230374f2, 15da2851, e8ba9d59 and 2 more). The compare inverted instead
  (`icmp ne`) is a second compare: the back end made `(x >> n) & 1 == 1` of it. `Lifter::weighted`.
* **Derivatives in compute**: the swizzle stand-ins (`ddx_coarse` / `ddy_coarse`, quad reads
  subtracted) now in compute too. `xbox.LaneSwizzle` does not make the back end enter whole quad
  mode; SM 6.6 compute derivatives do (`s_mov s, exec; s_wqm exec, exec` at the start). Every
  compute program in the game with a quad read has WQM; 12 lacked it in the round trip (100f2711).
* **Lanes that read each other are no group** (`sink_to_uses`' try_group): a group is laid out in
  lane order, so `[x * k, y * k, k]` put k after its users (e06b8767: invalid DXIL once the
  reduced-compare seed made that group). Likely the "open dominance bug" of pixel groups too.
* **Open lead, descriptor load order** (`s_load_dwordx8 0xc0 | 0x960`, 32 programs; 13f8426c):
  the game loads a texture's descriptor at the start and reads it right after another texture
  load; ours sinks both into the branch that uses the value. In the game's code an `s_getpc`
  code-table read (side effects: no load is sunk past it) follows both texture loads; in our IR
  the table chain comes first (operand 0 of the fadd that also reads the first texture). Not
  confirmed: AM_MOVE cannot test it (its moves apply before `optimize` and `sink_to_uses`, which
  place the block again); a test needs a switch in `sink_to_uses` itself.

**Order search (12-07 night, the user: "whatever it takes")**: where no rule finds the order DXC
wrote a program's instructions in, it is searched against the game's code:
`scripts\order-search.py` runs `orders.py` (every single move within a span, each variant through
the console's compiler) after the moves found so far, keeps the closest variant, and repeats until
identical or no move gets closer. Identical programs' moves go to `C:\Project Americas\cache\shaders\lift-moves.tsv` (game data, not in the
repository), which
`am-shaders lift` applies to the console form (`AMERICAS_LIFT_MOVES=0`: rules only). The order
does not change what a program computes. State: `cache\shaders\order-search\state.tsv`. First:
6ba1e5d9 identical with one move (1:19:20), in 5 s.

## Lifting everything (12-08; the user: every program lifts first, identity after)
Valid DXIL (the PC form validates) for every program is the gate; bit-identity comes back after.
Scratch all-stage lifts (no round trip): CS 2,470 / 2,682, VS 2,160 / 2,191, PS 11,753 + 47 /
12,056, MS 8,664 / 8,765 (mesh new); ES+GS (390) not yet.
* **Mesh programs** (`lift ms`): user data from s8; s3 = (flat id >> 6 or 5) << 24; v5 = group id
  x max(threads, vertices, primitives); the lane is `flat & (wave - 1)`. `s_sendmsg` GS_ALLOC_REQ
  (SIMM16 & 0xF == 9) takes M0 = prims << 12 | verts: `SetMeshOutputCounts`. The `v_cmpx` region
  that holds it runs for all lanes (its dummy `exp pos0` with no components skipped, its dummy
  `exp prim` an `emitIndices(0, 0, 0, 0)`). `exp prim`: `emitIndices(flat, the 9-bit fields at
  bits 0, 10, 20)`, zero where bit 31 is set. pos / param exports: `storeVertexOutput` at vertex
  = flat. DXC's limit: sum(element columns) x 4 x align32(max vertices) <= 32 KiB; where it does
  not fit the maxima are capped to the lane count and the counts UMin'd (71 programs still over:
  65-71 components at 128 vertices; to drop at pipeline creation the outputs the PS does not read).
* **Per-lane descriptors** (`vcopy`): `v_mov_b32 vN, sK` of a descriptor dword keeps the S
  (not a value); `v_readfirstlane` gives it back. A descriptor waterfall (`v_readfirstlane sK+j,
  vI+j` x 4 or 8, `v_cmp_eq_u64`, `s_and_saveexec`, the body, `s_xor exec` latch) is
  NonUniformResourceIndex of the heap index. Heap descriptors of one kind meeting at a join: one
  descriptor whose index is a phi.
* **Back-edge tails with a way out** (`lift_tail`): `for (...; ++i < n;)` checks the count in the
  tail laid out above the header; a uniform forward branch past the latch there is lifted as
  anywhere else (71 pixel programs).
* **Joins laid out before a way in** (`kJoinDomHint`): a branch back from code the "loop header"
  does not dominate is the back end's tail merge, no loop. The header's dominator is learned with
  that way counted and the program lifted again (values made on the other way no longer reused
  there: the 19 "annotateHandle does not dominate" invalid programs). A check that refused such
  branches instead lost 1,009 compute programs: these lift fine as joins with phis.
* **A shared body after an out-of-line block** (`relayout_tail_body`): a block past the program's
  end that leaves by `s_branch M1` into code [M1, M2) another path runs too, and by conditional
  jumps to M2, gets its own copy of [M1, M2) (as before LLVM's tail merge); relayout_tail then
  places it (47 pixel programs: `if (a) { if (c) body } else { if (d) body }`).
* Smaller: `s_cmp_eq/lg_u64`, 64-bit vector compares, any `quad_perm`, d16 image loads,
  `image_sample_d_cl`, 16-bit attributes through `v_interp_mov`, `v_lshlrev_b64` of any pair,
  `s_bitset1` on a root's high dword.
* **Cube SampleGrad**: the back end's face-space gradients of each 3D gradient G (lab, A =
  |ma(P)| / 2): dS = (A sc(G) - sc(P) ma(G) / 2) / (2 A^2), dT the same of tc. G is read back from
  its `v_cubesc` / `v_cubetc` in the addresses (`cube_dir`), the same direction in both.
* **A cube sample shared by two paths** (the face a phi of two `v_cubeid`s): the jumping path
  lifts its own copy of the stretch (`kDupHint`; `tail_copy` now also ends on an `s_branch`).
* **Static samplers chosen by a branch** (`split_sampler`): S# words that are phis of constants
  at one join (`if (c) s0 = 0x92; else s0 = 0`: wrap or clamp) split the access by the words'
  values, each side its own static sampler, joined after (DXC's sample in each side).
* **A copy of an unwritten VGPR** (`v_mov vD, vS`, vS written on no path: the register
  allocator's copy of a phi's undef) leaves vD unwritten: undef where paths meet.
* **A value on some paths, an address on others** (root / table / heap / code addresses): undef
  on those, as for descriptors' words.
* **ROV (POPS)**: SPI_SHADER_PGM_RSRC2_PS bit 25 (LOAD_COLLISION_WAVEID): the SGPR after the
  primitive mask holds the collision wave id; the back end waits for the overlapping waves
  (`s_setreg HW_REG_POPS_PACKER`, an `s_sleep` loop on `src_pops_exiting_wave_id`) and ends with
  `s_mov m0, 0` + `s_sendmsg MSG_ORDERED_PS_DONE`. Lifted: the wait and the end removed
  (`pops_unwait`), the id 0, every UAV rasterizer ordered (metadata isROV, properties bit 13).
* **f16**: a register holding a constant read as a half; `v_med3_f16` (`xbox.Med3_F16`, opcode
  300; PC: max(min(a, b), min(max(a, b), c))); abs / clamp / omod on f16 instructions; d16 on
  every sample (the f16 overload); `v_fma_mix*` op_sel bit 2 is src2's half.
* **Divergent loops (SCC form) inside an outer if**: the region stays open around the loop.
* **M0-indexed arrays** (`v_movrels_b32 vD, vS`: v[S + M0]; `v_movreld_b32 vD, x`: v[D + M0] = x):
  DXC's local array kept in VGPRs. The array runs from its base to the next array's base (every
  movrel base in the program); the last one as far as the others' stride, else over the registers
  written from its base. A read is a select chain over the elements, a write each element a
  select. M0 is a scalar value (`set_scalar` takes s124). The back end's loops around them are
  waterfalls: `readfirstlane sK, vI` + `v_cmp_eq_u32` + `s_and_saveexec` (dwords 1: the lane's
  own index) or `s_cmp_eq_u32 sX, sX` + `s_cselect sR, exec, 0` (dwords 0: once); per thread the
  body runs once (DescWaterfall). 31 of 32.
* **8- and 16-bit group shared** (`ds_write_b8/b16[_d16_hi]`, `ds_read_u8/i8/u16/i16[_d16[_hi]]`):
  into the dword array; a write clears its bits and sets them (two atomics, so lanes writing the
  dword's other half keep theirs); the LDS array rounded up to whole dwords (lds_byte_size 522).
  `ds_bpermute_b32`: WaveReadLaneAt((addr + offset) / 4). 17 of 17.
* **Mesh outputs past 32 KiB** (71): DXC's limit is rows x cols x 4 x align32(max vertices) over
  the vertex and primitive outputs (DxilValidation.cpp, ValidateEntrySignatures; a 16-bit element
  costs 4 bytes too); the console's is larger (the game's programs pack halves: fp16_pack2). The
  PC form leaves out, highest register first and only as many as it takes, outputs no pixel
  program it can pair with reads: `scripts\ms-unread.py` (a pixel program can pair where its
  GENERIC input link ids, the dump's usage_idx and usage_idx2, with their fp16_mode, are among
  the mesh program's) writes `cache\shaders\lift-ms-unread.tsv`. The console form keeps every
  output and the record's maxima. The runtime, which knows the pipeline's pixel program, should
  use that one's reads instead (not done yet). 71 of 71.
* **A loop's block above the loop, rejoining through a duplicated if** (`relayout_cross`, 43 pixel
  programs, "s_cbranch_execz in a loop's back-edge tail"): X = [T, U] is entered only by a branch
  back from the body, nothing falls into it, and it ends `U: s_branch M1` past that branch; its
  suffix (s_nop aside) is the same code as the instructions before M1 (LLVM's cross-jumping; all
  of X may be). X is cut to `s_branch Q` (Q: that copy's start) and moved in front of Q.
* **Rotated loops** (`relayout_rotate`, 12 compute): the way in ends `C; s_cbranch_X A; s_branch
  B` and the latch tail above the loop ends with the same C and a branch of the same condition
  (places compared past s_nop): the way in becomes `s_branch` to the tail's C, which is then the
  header (the tail's start only the latches').
* **Cube arrays** (TextureCubeArray: the hardware's 2D array, slice = face + 8 x index): the
  face and the index taken apart (fadd of v_cubeid and index x 8, FMad, or the face alone).
  `image_sample_o`; `image_get_lod` of an array (the coordinates without the slice).
* **Divisions**: bits of a quotient by a constant (`v_bfe_u32` / `s_bfe_u32` of the mulhi:
  (x / d) >> (offset - s) & mask); `-c - w` as the negation of y = w + c (the back end folded
  the constant). Open: a urem's refined step shared across an if / else (5 vertex programs).
* **64-bit and half wave reductions**: two v_cndmasks of one mask (low, high), DPP v_mov
  butterflies, `v_add_co_u32` + `v_add_co_ci_u32` (uint64_t sum) or `v_add_f64` / min / max
  (double), readlanes of both halves: waveActiveOp of i64 / double; `v_add_f16` / min / max:
  of half. `s_setreg` of MODE in the section skipped; copies of the partial results allowed.
  `v_cvt_f32_f64`, `v_cvt_i32_f64`, `v_cvt_u32_f64`.
* **ES and GS (geometry pipelines; 195 containers, each an ES + VS and a GS + copy VS)**: the
  merged ES-GS stage run as one vertex (ES, a DXIL vertex shader) or one primitive (GS, a DXIL
  geometry shader: triangles in, triangle strips out, the record's most vertices at stage data
  E + 0x284, its vertex dwords at E + 0x28c) an invocation, as the reference does
  (reterrydavis--revictory io.rs / native.rs `gs_patches`): the prologue's EXEC from s3 goes, the
  lane (mbcnt) and the ring offsets are 0, so the LDS ring addresses fold to constants
  (`fold`). Ring dword d is row d / 4, component d % 4 of the signature (ES: OSG1, GS: ISG1 for
  its input vertex k at dword k x 0x1000, OSG1 for its output vertex d / vertex dwords); each
  `s_sendmsg` GS emit stores the next output vertex and EmitStream(0), cut CutStream(0). The ES's
  vertex id is v5, its instance v8; its fetch call `s_swappc s[12:13]`; its jump to the GS half
  (`s_barrier`, `s_setpc`) goes. All 390 lift; the copy VS is not needed on the PC (the
  runtime's pipeline: ES lift as the VS, the GS lift as the GS; not wired yet).
* **A 2D array of cube faces**: a dim 5 sample whose slice is v_cubeid's but whose s, t are the
  program's own (not v_cubesc / tc over |ma| + 1.5) stays a 2D array sample.
* **Smaller compute forms (12-08)**: `v_readlane_b32` at a lane a uniform SGPR chooses is
  WaveReadLaneAt; a static const table's address made in scalars and moved to VGPRs (v_mov of the
  code address) takes the table stand-in; 16- and 8-bit table elements (`global_load_ushort` and
  kin) read their dword and shift; an `if` on a constant false mask the back end kept (EXEC empty,
  no s_cbranch_execz) is a region no thread runs; a `v_cndmask_b32` keeping a register no path
  wrote (an unset element of a local array) reads 0; a wave prefix sum of `cond ? x : 0` (`s_and
  sA, sM, sS` before the section's v_cndmask); a shared tail several paths jump back into
  (relayout_unshare: other branches between J and P into [B, J] go to the copy).
* **Two unsharing layouts**: the strict one (nothing past J branches back to B) is the first
  layout; the loose one (12-08's: branches between J and P into [B, J] go to the copy) only where
  the strict layout's lift fails, or its reverse post-order does (`LiftLearned::loose` carries the
  choice to the console form). Every program that lifted before keeps its old layout.
* **More forms (12-08, second batch)**: class mask 0x207 (!isfinite); clamp on packed f16
  (per-half saturate); 16-bit integer pairs (`v_pk_lshrrev_b16` and kin), 16-bit integer
  arithmetic and compares (`v_add_nc_u16`, `v_cmp_*_u16` with SDWA / op_sel halves); ordered
  64-bit compares (`v_cmp_lt_u64`: i64 of each pair); `s_lshl_b64` of any 64-bit uniform (the
  high half the crossing bits); f16 rounding (`v_trunc_f16` ...) and `v_sin_f16` / `v_cos_f16`
  (the f16 turns read back, else of turns * 2pi); the turns `t + trunc(-t)`; a bitfield insert
  into a never-written register (its kept bits 0); a division's refining compare made a mask
  (`s_cselect s, exec, 0` of its SCC); the atomic optimizer's count of a compare's lanes (per
  thread its bit) and its `v_mul_u32_u24` value (masked to 24 bits / `__XB_MulU24(v, 1)`);
  variable 16-bit image addresses (a16: the zero-extended half); a static table read just before
  its start (`tbl[i - 1]`: a negative base); tables two paths chose (`c ? tblA[i] : tblB[j]`,
  the load after the join: one array spanning them, the offset a phi; `v_readfirstlane` of a table
  element's address keeps it an address); a lane mask read as data (WaveActiveBallot .x / .y); a
  constant buffer at a byte offset not known to be whole rows (each dword's row and component);
  cube s, t through v_mad_f32's FMad of + 1.5 (an fma of + 0.5 stays a 2D array), FAbs pure in
  `same`; a wave reduction
  ending in `s_branch` into another's shared tail (relayout_wwm_tail copies the tail back).
* **Far branches** (the back end's long-branch expansion past 16 bits: `s_getpc_b64`, `s_add_u32`
  of a literal, `s_addc_u32`, `s_setpc_b64`) to an `s_endpgm`: `s_endpgm` in place (far_endpgm).
  In the second layout only, outside pixel programs (there it is a discard's end), with no scalar
  stores: `s_cbranch_execnz` over such a branch, and `s_cbranch_execz E; s_branch L; E: s_endpgm`,
  go (the end where no thread is left: no thread runs the rest). Far branches to a join are not
  lifted yet (35af8e6d, e5fbc632, 8ae931bd).
* Debug: `AMERICAS_LIFT_RELAID=<file>` writes the code as the lift sees it (after the relayouts,
  with each dword's origin) and prints the first layout's refusal where the reverse post-order
  layout is tried next.
* **The last resort's layout (12-08, lift-rest)**: tried only where every other layout fails (so
  no program that lifted changes). It starts from the strict code (the ends kept), adds
  `relayout_extra`, and turns on the walk's `last_resort` rules. Layout rules: a loop-body
  block laid out above the header, entered by one `s_branch` from below
  (`relayout_body_above`, e64e1a81); a block after the end that holds a loop, is entered from
  several places and leaves to the body (`relayout_tail_multi`, placed before its first exit:
  3c0cd32b, 8ab844de, 6f126182 and the rest of the "backward branch to no loop header" group);
  straight code that a switch case's else shares forward with another case's else
  (`relayout_unshare_forward`, copied where the code before B writes EXEC). Walk rule: a path
  that ended with `s_branch J` inside regions it opened sends those regions' skipped threads to
  J, as an s_cbranch_execz would (7b8b4e23).
* **Else flip reached by uniform jumps from inside the then side too**: those jumps join the
  then side's end first, in a block of their own (`Module::retarget`). The else then keeps the
  split's values and not a phi (this kept the division tags of the five VS programs, 2bc9bdfc).
* **Descriptor waterfalls**: `s_mov_b32 null, 0` among the compares, and compares interleaved
  with the readfirstlanes (50eb030f, e64e1a81).
* **Far branches** (`s_getpc`, `s_add_u32`/`s_sub_u32` lit, `s_addc`/`s_subb`, `s_setpc`) in
  the walk: forward is an s_branch; backward is a loop latch; a conditional branch right over
  one is the opposite branch to its target (35af8e6d, e5fbc632); over a backward one, a
  conditional latch, its target a loop header in the pre-pass too (8ae931bd).
* Debug: `AMERICAS_LIFT_RELAID=<f>` now writes each layout it tries (`<f>.1`, `.2`, ...) and
  the refusal of each; `AMERICAS_LIFT_EXTRA_TRACE=1` traces attempts and the extra steps.
* **More last-resort layout rules (12-08, lift-rest, second batch)**:
  - `relayout_body_above` also takes X *after* P: a loop's then side laid out past the latch,
    entered only by `P: s_branch T`, its end jumping back to the else's flip (31e6c3ec).
  - `relayout_tail_multi`: the tail no longer has to sit after the end. Every entry must be
    before its first exit M, and it is placed before M (with an `s_branch` over it where the
    code before M falls through).
  - `relayout_latch_turn` (run before the loose layout): `s_cbranch_scc0/1 A; s_branch B`, both
    backward, A < B. The branch to the nearer header B is the latch, so the pair becomes
    `s_cbranch_scc(opposite) B; s_branch A` (02eeb74f).
  - `relayout_unshare_backward`: `v_cmpx a` falls into T, and further down `v_cmpx b; s_branch T`.
    [T, U) is straight code that ends in an `s_branch` out (or at the next branch target). This
    is no loop: the back end merged two paths' tails. The backward branch takes its own copy of
    [T, U) and a branch to where it ends, so each path runs it under its own EXEC
    (255ca6d7, 26537c13).
  - Relayouts move `s_getpc` + `s_sub_u32` literals too: a backward far branch's target is
    pc − literal. Before this the literal was moved as if added, and 8ae931bd's far latch
    landed in the middle of an instruction.
* **Ballot words at a loop header (hint 'w')**: a register that holds a lane mask on the way
  in (Mask/MaskHi) and a data value at the latch (its word, read as data). Each way in then
  emits `WaveActiveBallot` of its mask at the end of its block (`open_end`/`close_end`), and the
  register becomes a Value phi. The hint is learned only where it is not already 'd' or 'w'.
  Ranking: h1 p2 w3 d4 u5. Reading a MaskHi as data uses bit = a − 1 (set_mask stores bit + 1).
* **The divergent loop's back edge keeps its lanes (5c6210ac)**: in the form
  `s_andn2 sN, sN, exec; s_cbranch_scc1` with tail `s_and exec, sA, sN`, sA is taken as true
  on the back edge where every write of sN in the loop is `s_andn2 sN, sN, exec`. Only running
  lanes leave. A lane in sN with sA clear would sit out with its bit never cleared, and the
  wave would loop for ever. This covers a break mid-loop (`if (c1) { if (c2) { ...; leave } }`
  then `s_and exec, sSaved, sN`), whose `if (sN)` region the lifter joins at the latch and
  where the saved sA became a phi.

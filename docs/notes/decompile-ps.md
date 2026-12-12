# The decompile of pixel programs

The compute decompile (docs/notes/decompile.md) extended to the hardware PS stage: the game's
12,056 pixel programs (`am-shaders lift ps`). Stage code is in `src/shader/lift_ps.cpp`
(`PsLift`); lift.cpp's core only calls into it (the hooks are listed at the end).

## The run 18 / 20 / 21 device loss: an inverted branch (2026-12-08)

The coordinator's case (main 57599c8, memory-plan.md "Native heaps and the hangs"): the GPU is
lost on one draw, PS 106080d5cbaffe03 (container 106d9aaf..._0) with MS 40d280d59fffff03, a
createHandleFromHeap index of ~100 million (~3 GiB past the host view heap).

**Cause (in the lifter, all stages): `s_andn2_b64 vcc, exec, vcc` + `s_cbranch_vccnz/vccz` lifted
the wrong way round.** ISel's branch on a bool kept as a lane mask m is `s_and vcc, exec, m`
(on m) or `s_andn2 vcc, exec, m` (on !m); the lifter records m (`vcc_of.kept`) to rebuild DXC's
`br m, ...`. It read m *after* writing the instruction's result to VCC, so where m is VCC itself
the recorded m was exec & !m = !m, and the branch went the other way. (`s_and vcc, exec, vcc`
gives m again: harmless.) Fixed: m is read before the write (lift.cpp, the lane-mask ops).

In 106d9aaf (game code at 0x3F2C..0x3FB8):
```
v59 = 0
if (s55 >= 0) { record = buffer(stride 100)[s55 + 2] (s[4:7], flags s31 ...); v59 = (s6 | s4) != 0 ? -1 : 0 }
v_cmp_eq_u32 vcc, -1, v59; s_andn2_b64 vcc, exec, vcc; s_cbranch_vccnz skip     // run only if v59 == -1
  ... if (s4 != 0) { if (!(s31 & 0x100000)) sample heap[s4] else unpack s4 } ...
  ... if (s6 != 0) { if (!(s31 & 0x400000)) sample heap[s6] else unpack s6 } ...
```
The lift had `br (v59 != -1), process, skip`: with no record (s55 < 0) it ran the block with the
record registers as they were from earlier code (the 0x18500000 descriptor word some paths write
into the same SGPRs, `undef` where no path wrote one, other variables' values), and sampled
heap[that]. Two such sites in this program (0x3FB8 and 0x5D08; the heap reads %5049, %4974,
%5600 and %7072, %7144, %7194, %7691 of the PC form). With the fix every heap index fed by an
undef or 0x18500000 is reached only on the edge where the record was loaded (the four other
record sites use the `s_xor vcc, -1; s_or; s_and vcc, exec` form and were right). The DXIL
changes only in those two compares (`icmp ne` -> `icmp eq`). That this is the run's fault is
the likely reading (stale index -> descriptor read past the heap); a run proves it.

**Reach:** 1,867 of 25,889 containers have the instruction (4,290 sites); lifted programs with it:
PS 1,200, MS 353, CS 130, VS 10, none identical before (the round trip compiles the inverted
compare). Every installed lifted program among them took the wrong side of those branches.
(Counted in the GDK's dump, `cache\shaders\xdump`, regex `s_andn2_b(64|32) vcc, exec, vcc`.)

undef-reach.py and the slice of each heap index are not path-sensitive: they list every undef
or large constant among a heap index's phi inputs (in 106d9aaf: 9 of 64 heap reads, before and
after the fix); whether such an input reaches the read is the branch guarding it, checked by
hand here against the game's code.

## The stage data (console_program.h)

After the 0x54-byte record (E = record + 0x54), as lobomfz--victory-xmem
`crates\victory-shader\src\native.rs` (`ps_io`, `patched_code`) documents it, checked against
the GDK's dump (`cache\shaders\xdump`):

| At | What |
|---|---|
| E + 0x24 | up to 32 inputs of 8 bytes: usage, signature register, component mask, the v_interp attribute, default value, second register of a packed pair, parameter slot, flags (bit 0 flat, 1 linear, 3 fp16, 4 two fp16 values a dword) |
| E + 0x124 | their count |
| E + 0x128 | SPI_SHADER_PGM_RSRC2_PS (not verified further) |
| E + 0x134 | SPI_PS_INPUT_ADDR |
| E + 0x138 | DB_SHADER_CONTROL |
| E + 0x148 | the export patches' size (dwords) |
| E + 0x14c | 8 patches of 404 bytes: u32 the place in the code (dwords; -1 none), then 10 slots of 10 dwords, one per color export format: ZERO, 32_R, 32_GR, 32_AR, FP16_ABGR, UNORM16, SNORM16, UINT16, SINT16, 32_ABGR |

## Exports and the render target formats

GDKX *Serialized & Derived Pipeline State Objects In-Depth* (graphics-pso-overview.md,
"Constraints on Derived Pipeline State Objects"): the pipeline's creation copies the patch slot
for each target's format into the code. The game's code holds the precompile's default, FP16_ABGR
(`v_cvt_pkrtz_f16_f32` + `exp mrtN ... compr`; rasbora's lab, docs/notes/decompile-vs.md: dxc's
precompile exports every target as packed f16, so R16G16B16A16_FLOAT gives the same code).

The lift copies slot 9 (32_ABGR) into its copy of the code first (`PsLift::patch_exports`), so
each export carries the four plain 32-bit values the DXIL stored; the console compiler then
writes them back in the form the round trip's target formats ask for. `am-shaders lift` writes
`<name>.rtv`: the format (DXGI number) whose slot is the code in place, per SV_Target index
(`rtv_formats`; FP16_ABGR -> 10, R16G16B16A16_FLOAT), which `roundtrip.py --stage ps` passes
as `--rtv`.

Render target N of the hardware (`exp mrtN`) is the N-th declared SV_Target by index, not
SV_TargetN: a program writing SV_Target0, 2 and 4 exports mrt0, 1, 2 (020de16a...).
`exp mrtz`: depth (SV_Depth, SV_DepthGreaterEqual, SV_DepthLessEqual) in x, stencil reference
(SV_StencilRef) in y, coverage (SV_Coverage) in z. `exp null` is the end of a program with no
color exports (or the exit of a discard).

## Inputs

SPI_PS_INPUT_ADDR (AMD's RDNA 2 register reference) places the system values in the first VGPRs,
one group per enabled bit: bits 0-6 the barycentrics (persp sample, center, centroid, pull model
(3), linear sample, center, centroid: 2, 2, 2, 3, 2, 2, 2 VGPRs), 7 line stipple, 8-11 position
x y z w, 12 front face, 13 ancillary, 14 sample coverage, 15 fixed-point position. The user SGPRs
come first; the primitive mask arrives in the SGPR after them (into m0 for v_interp).

The DXIL is DXIL's own: an input is `loadInput` of its signature element (PSV0's signature parts,
`read_psv0_signatures`: the same elements, rows, columns, interpolation modes and component types
dxc wrote), and the hardware's interpolation is what the compiler makes of it:

- `v_interp_p1_f32` + `v_interp_p2_f32` of attribute A channel C with barycentric pair B (bit
  {6, 2, 3, 0, 7, 4, 5} of DXIL's interpolation mode) -> `loadInput` of the element at A's row,
  column C; the element's interpolation mode must be the one B gives.
- `v_interp_mov_f32 P0` -> a constant (nointerpolation) element.
- `v_interp_p1ll_f16` + `v_interp_p2_f16` (VOP3; SRC0 = attribute | channel << 6 | high << 8) ->
  a min16float element (component type F16). Two halves of an attribute dword are two components;
  packed (flag bit 4) inputs follow the reference's layout (lobomfz--victory-xmem `lower.rs`,
  `packed_layout`, `half_input_partners`). `s_setreg MODE(2, 2) = 3` around them (f16 denormals)
  is the compiler's own.
- Position x y z w (bits 8-11) -> `loadInput` of SV_Position.

## Discard, helper lanes, derivatives

LLVM's AMDGPU back end lowers a kill (SI_KILL) as `s_andn2 live, live, cond; s_cbranch_scc0
exit`, the exit block being EXEC moves + `exp null off, off, off, off done vm` + `s_endpgm`: the
lift matches exactly that and emits `discard(cond)` (DXIL op 82). Helper lanes keep running
(whole quad mode, `s_wqm`) so derivatives stay defined; the live mask stays true for what follows.

Derivatives are quad reads (ds_swizzle in quad mode, DPP quad_perm) subtracted:

| Code | DXIL |
|---|---|
| [1,1,1,1] - [0,0,0,0] | DerivCoarseX (83) |
| [2,2,2,2] - [0,0,0,0] | DerivCoarseY (84) |
| [1,1,3,3] - [0,0,2,2] | DerivFineX (85) |
| [2,3,2,3] - [0,1,0,1] | DerivFineY (86) |

A quad read starts as a stand-in; when it is not consumed by a derivative the lift retries with a
hint there (lowered as a plain quad read, which the compute path already lifts).

Implicit-LOD sampling: `image_sample` (sample, 60), `_b` (sampleBias, 61), `_d` (sampleGrad,
63), `_c` (sampleCmp, 64), `image_get_lod` (calculateLOD, 81). GFX10's MIMG address order:
offset, bias, compare (a dword each), then the gradients, then the coordinates and lod; with A16
the gradients and the coordinates are packed two to a register, each group starting a register.

## Loops, EXEC and the code's layout (batch 2)

The console compiler's structurizer leaves shapes the compute path had not met (each change is in
lift.cpp, shared with compute):

- **A loop's body shared with code after it** (`relayout_unshare`): an unconditional `s_branch B`
  backwards at P, where [B, J] (J the first unconditional branch from B) is a block that also
  runs before P. The lift copies [B, J] in place of the branch (the copy's branches stay in the
  copy, branches from between J and P into [B, J] go to the copy, `s_getpc` literals are
  recomputed), so each copy has one predecessor chain. This gave most of the "loop entered under
  a partial EXEC" stops (757 -> 150).
- **`relayout_tail` with an early exit**: a back-edge tail placed after a discard's own
  `s_endpgm` takes the last `s_endpgm` before its target, not the first in the program.
- **`s_cbranch_execz` backwards into a tail that gives EXEC back** (`s_mov`/`s_or exec, sN` its
  first instruction): the loop's "no lane left" exit, read as a region split (398 + 149 -> 0
  as first stop).
- **Waterfall loops** skip `s_nop` and `s_mov_b32 null, 0` before their `v_readfirstlane`.
- **A mask's high half joined with a value** (`merge`): any `MaskHi` among the incoming states with
  a `Value` keeps a phi of the values (undef where a path had none), read as data only by a path
  that wrote one ("sN read as data kind 3": 364 -> 0).

## The 5c6210ac GPU hang: a break that dirtied the outer mask (2026-12-09)

The lift of PS `5c6210acd4224aa0139c9c10baaafa1c_0` (marker `7fa880d5…`) hung the GPU. Two loops
(blocks 1891/1914 and 6238/6261 of the PC form) passed their header's counter back unchanged from
one path, and from that same path the continue flag was constant true. The cause was in
`after_step`. The break inside the loop, `s_andn2_b64 s14, s14, exec` (drop the lanes that leave),
marked s14 as dirty in every open region. So the later `s_and_b64 exec, s16, s14` could not
close the outer `if (c1)` region, and the counter's `+6` advance stayed inside `if (c1)`: lanes
with c1 false went round forever. A mask-dropping `s_andn2 d, d, exec` now dirties only what it
wrote besides its own register (d, and d+1 in wave64). After the fix both loops reach the advance.

The fix changed no other program: a lift of all PS and VS with and without it differs only in
5c6210ac. `scripts\spin-loops.py` finds this loop shape (dxc -dumpbin per program, over all
cores). It finds 0 among the 14,247 new PS/VS forms. In the installed `cache\shaders\lifted`
(25,261 programs) it found only 7fa880d5, whose fixed form is now installed (0 after). 5c6210ac is
still not bit-identical (its first difference is elsewhere).

## 64-bit texture atomics

`image_atomic_* dmask 3` (two registers a value) is the Xbox extension
`RWTexture1D/2D/3D<uint2>.XB_AtomicOp64b(uint3 coord, uint64_t value, op | kind << 24)` (GDKX
*DXC Xbox extensions*, "RWTexture Atomics"); the game's PSV0 lists the texture without
`UsedByAtomic64`, so it was not SM 6.6's `RWTexture2D<uint64_t>`. The GDK's dxc (lab) writes
`%dx.types.ResRet.i64 @xbox.ImageAtomicOp64b(i32 186, handle, x, y, z, i64 value, i32 opcode)` on
a U32 x 2 texture (a `uint2` coordinate does not compile: the method takes `uint3`). The console
form writes exactly that (`kImageAtomicOp64b`); the PC form is SM 6.6's `atomicBinOp` on a
`uint64_t` texture, tagged for 64-bit atomics (DXC's `kDxilAtomic64UseTag`, metadata tag 3, which
the validator's PSV0 check needs). The texture's element type is learned (`kU64Hint`) and the
program lifted again. No compare-exchange exists for textures (`dmask 15` stays refused).

`v_rcp_iflag_f32` (LLVM's `performRcpCombine`: an rcp of a uint-to-float) outside a division is the
plain reciprocal; with `mul:4` it is DXC's `4.0 / float(y)` with the multiply folded into the
output modifier.

## Pixel system values

Lab (`scripts\hlsl-guess.py --stage ps precompile`):

- **Front face** (SPI_PS_INPUT_ADDR bit 12): dxc loads SV_IsFrontFace as `loadInput.i32` (U32) and
  `icmp eq %ff, 0` is `v_cmp(x)_eq_u32 0, v`: the register is that u32. The lift loads it there.
- **Sample index**: `dx.op.sampleIndex` (90) is `v_bfe_u32 ancillary, 8, 4` (bit 13's register,
  bits 8-11). The lift gives a constant-field `v_bfe_u32` of the ancillary to
  `PsLift::system_field`.
- **Coverage** (`dx.op.coverage`): a long expansion of the coverage register with the sample count
  from an SGPR and ancillary bits 2 and 4 (not lifted yet). The fixed-point position is not what
  an integer conversion of SV_Position reads (that is `v_cvt_i32_f32` of the position).

A refusal now names the system value read.

## Batch 3: fields, sizes, divisions, barycentrics

- **`s_bfe_u32` of a field ORed from two constants** (`s_or_b32 s6, 9, 0x90000` then `s_bfe_u32
  s11, s5, s6`): the field is that constant (the lifter does not fold constants elsewhere, so the
  s_bfe path does).
- **`image_get_resinfo`**: `GetDimensions` at a mip level in a register (at mip 0 the back end
  reads the descriptor: `dims_field`). Its four results are DXIL's `Dimensions` members in order
  (width, height, depth or array size, levels); the dmask picks which come back. Round trip: the
  same number of `image_get_resinfo` as the game's code in all 12 programs tried.
- **A division whose y fits a byte**: the back end converts y with `v_cvt_f32_ubyte0` (read as
  `uitofp(y & 0xff)`) and negates y itself (`s_not_b32 w` for y = w + 1). The `-y * z` step says
  which: the division's y is the unmasked one (`div_tags` of z rewritten there).
- **A loop entered under a narrowed EXEC with no skip** (`v_cmpx` then the loop, no
  `s_cbranch_execz`: a loop whose body the back end emptied, its counter left): the region opens
  at the loop, as an execz skip's would.
- **A loop-top tail after a discard's exit block**: the jump past the tail is the unconditional
  branch before the exit block (`exp null; s_endpgm`), which only branches enter.
- **Barycentrics an else arm reads after a then arm wrote their VGPRs**: the join's phi of the
  register has the hardware's barycentrics as one incoming value. The lanes a `v_interp` runs on
  hold the hardware's value (else the game's code would be wrong), so a phi (of a join or of a
  loop's header) with exactly one barycentric among its values is that barycentric for
  `v_interp` (`PsLift::joined`). A loop's phi web of the register can stay in the module after
  `v_interp` took the barycentrics; it is read by nothing else (`read_beyond_phis`), and the
  stand-ins are made of defined values (`xor 0, tag`) so that web validates (the console compiler
  drops it).

Still open from these classes: an out-of-line block that the back end tail-merged into the middle
of another path's region (0af5916c...: `s_cbranch_scc0` to a block after `s_endpgm` that jumps
back into the region at 1101 or past it): read as a loop under a partial EXEC.

## Quad reads reused (open)

The "quad permute 160 / 245" stops (007cd54a...) are fine derivatives the back end distributed
under fast math: `ddx_fine(a) * b` became `a[1,1,3,3] * b` and `- a[0,0,2,2] * b` in two fma
chains, so no `v_sub_f32` of the two reads exists. Lifting them needs the products found and
regrouped; not done.

## Batch 4: heap handles at their declaration, local arrays (2026-12-08)

**Heap handles** (`dxil::Module::hoist_heap_handles`, console form only). DXC writes one
createHandleFromHeap + annotateHandle where `T t = ResourceDescriptorHeap[i]` is declared, right
after the index (lab h1); the lifter made a handle at each use and shared it only where the first
dominates, so on uses in sibling branches the console back end loaded the descriptor once per path
(810 programs with more register-indexed descriptor loads than the game's). One copy of each pair
goes after its index's definition and cse() merges the rest. ByteAddressBuffers are left alone
(their annotateHandle is made at each access), and so is an index used with two resource kinds. On
the 810: descriptor-load counts equal to the game's in 425 (0 before), 407 closer / 160 further by
hunks, no identical program lost (guard 1,280/1,280; VS 780/780, CS 283/283).

**Local arrays** (`dxil::Module::index_arrays`, console form only). The class `v_cmp_eq_u32
vcc_lo, 1 | 3` (509 first differences): the game compares a dynamic index with 1, 2, 3 where ours
compared 3, 2, 1 (005ffbaf: a 2×2 dither, the pixel position picking one of four thresholds). The
lab (scratchpad d1/d2 guesses on 005ffbaf): `float d[4] = {v.x, v.y, v.z, v.w}; d[i]` is
identical to the game's code; DXC writes it as `alloca [4 x float]`, a store per element and a
non-inbounds gep at i, which the back end turns into compare 1 / select, compare 2 / select, ...
The element type decides the order: the same words in a `uint d[4]` read with asfloat give our
3, 2, 1. So a select chain `select(i == k, x_k, select(i == k-1, ...))` on 1 .. k (k >= 2, each
inner select used once, one i32 index) becomes that array: of floats when every use of the result
is a bitcast to float (those bitcasts then read the float load, and retype_floats makes the
buffer load an f32 one), else of the result's type. gep has an `inbounds` argument now (bitcode:
aux 1 = not inbounds). The class on its own: **347 identical gained, 0 lost**, 162 still
different (first difference earlier in 7, same in 155).

**A memory fault found on the way.** The first index_arrays sized its element list by the compared
constant before walking the chain: a compare with a large constant (`i == 0x7fffffff`) allocated
gigabytes, and a lift on a list reached 28.5 GB in seconds (likely the 17:23 machine reset, with a
prebuild beside it). A chain on 1 .. k is k selects in the block, so a k larger than the block's
position is no chain. The lift (`am-shaders lift`, lift_cmd.cpp) is gated by memory since: a worker
starts its next program only while the free physical memory the system reports covers the largest
footprint one lift has had so far (the process's private bytes over its running lifts); one lift
always runs. (The round trip was already gated so, memgate.py.)

**The batch's full run** (2026-12-09; `am-shaders lift ps` from build\lift-child, 12,056 lifted,
`roundtrip.py --stage ps`; kept as `roundtrip-b1.tsv` / `hunks-b1.tsv`): **1,629 identical**
(1,280 before: 349 gained, none lost), 10,426 different, 1 compile failed (the same one as
before, f7e37f5a: "Do not know how to load resource descriptor from arg"). Against hunks-b0:
4,136 programs closer, 1,670 further, 4,969 the same; distance 12,020,548 -> 11,711,877. Guards:
VS 780/780, CS 283/283. First differences left (classes.py): the FLAT_SCR setreg prologue
1,995 + 918 + 672 + 175 (register pressure, below), `s_waitcnt | s_mov_b64` 376, `s_mov_b32 s, 0
| s_mov_b32 s, s` 301, v_interp order 294 + 273, `s_load_dwordx4 | s_mov_b32` 251.

**The FLAT_SCR prologue** (`s_setreg_imm32_b32` against `s_mov_b64` at the start, ~3,700
programs) is not tied to any instruction or header field we found: it appears in wave64 programs
of 32 to 127 VGPRs about half the time on either side, so it follows the back end's register
pressure (scratch set up for possible spills). Left as a symptom: the programs' other differences
come first.

**The 3,877 "compile failed" of 17:27.** The round trip started right after the reset: 3,876 of
the 3,950 programs it compiled failed with nothing on stderr within 3 minutes; the same programs
compile again later (00017773: different from dword 37, as before). The cause is not proven:
xbox-roundtrip creates the GDK's PC-side D3D12.x device (d3d12_xs.dll; it compiles on the CPU and
submits no GPU work) through D3D12CreateDevice, most likely not ready yet after the reset, or the
processes were cut. Failures are not cached, so the next run compiles them again. Not used as a
baseline.

## The round trip

`roundtrip.py --stage ps` compiles `<name>.partner.dxil` + `<name>.dxil` through one graphics
pipeline (xbox-roundtrip graphics, docs/notes/decompile-vs.md) and compares `.ps.bin`. The
partner VS (`partner_vs`, written by `am-shaders lift` for every lifted PS) outputs the PS's
inputs exactly as PSV0 gives them (D3D12 links by register: linkage error #660 otherwise), each
written from SV_VertexID (its number added: no input layout), SV_Position added where the PS does not read it, the
rasterizer's own system values (primitive id, sample index, front face, coverage, view id,
barycentrics, shading rate) left out.

What the round trip showed (lab, 2026-12-07; `scripts\hlsl-guess.py --stage ps precompile` with a
guess of the same signature, and our partner / our PS swapped in and out):

- **The input loads' order changes the code.** dxc's signature lowering leaves every `loadInput`
  at the entry, the last signature element first, columns ascending (TEXCOORD0, COLOR1.w,
  COLOR0.xyzw for inputs COLOR0, COLOR1, TEXCOORD0); the console compiler's schedule (which
  attribute is interpolated first, and so the VGPRs) follows it. Loading each input where its
  v_interp is gave the same attributes in another order (0010f1a0..., then identical). The lift
  loads every component of every allocated input at the start in that order (`PsLift::begin`);
  the ones not read are dead.
- **dx.viewIdState.** dxc writes it (number of input scalars, of output scalars, each input
  scalar's output mask) and the validator turns it into PSV0's input-to-output table; the game's
  PSV0 has the table, so the lift reads it back (`read_psv0_signatures`, `LiftInfo::view_id_state`)
  and writes the metadata (`dxil::Module::set_view_id_state`). It did not change the code of the
  programs tried, but without it the container's table is all zero, unlike dxc's.
- The partner VS's values do not matter (each output component is the vertex id plus its number,
  so none are merged); a dxc-compiled VS with the same outputs gives the same PS code.

## Counts

Batch 1 (2026-12-07; `am-shaders lift ps`, 12,056 pixel programs): **8,133 lift** (8,131 validate
as the PC form; 2 "pc invalid": a descriptor index loaded on one path used after the join, e.g.
519f0719...), 3,923 refused. Round trip (`roundtrip.py --stage ps`), on every 20th lifted program
(407): **63 identical (15%)**, 343 different, 1 not compiled (the pc-invalid one). Big programs take
minutes each in the console compiler, so a full run is hours.

Batch 2 (2026-12-07, on main 923b1db): **9,683 lift** (the same 2 pc invalid), 2,371 refused. Round trip
of every 20th lifted program (485): **57 identical (12%)**, 428 different; the newly lifted are
mostly big programs with loops. All 63 identical in batch 1's sample are still identical. Gone as
first stops: s_cbranch_execz / execnz backwards (398 + 149), sN read as data kind 3 (364),
image_atomic_umax dmask 3 (376), the pixel system values (195, front face and sample index; no
program here stopped at coverage), v_rcp_iflag_f32 with an output modifier; a loop under a
partial EXEC 757 -> 150. Compute (2,682): 2,127 -> 2,154 lift, 37 lifted programs' DXIL changed,
none of them identical before or after (no identical program lost).

Batch 2's top stops: s_bfe_u32 with a variable field 505, image_get_resinfo 379, a division's 1/y
as an integer used by s_mul_i32 211, barycentrics the hardware did not give 206, a loop under a
partial EXEC 150, s_cbranch_scc1 in a back-edge tail 130, v_interp_p1 without p2 118, f32 interp of
a 16-bit attribute 94, quad permute 160 / 245 87 + 33, s_cmp_eq_u64 76.

Batch 1's top stops (refusals, by reason):

| Count | Stop |
|---:|---|
| 757 | a loop entered under a partial EXEC |
| 398 | s_cbranch_execz backwards (a loop on EXEC) |
| 367 | image_atomic_umax of dmask 3 |
| 292 | s_bfe_u32 with a variable field |
| 211 | a division's 1/y as an integer used by s_mul_i32 |
| 194 | image_get_resinfo |
| 185 | a pixel system value read (front face, sample index, coverage, fixed-point position) |
| 149 | s_cbranch_execnz backwards |
| 122 + 104 | s11 / s5 read as data |
| 118 | v_interp_p1_f32 without its p2 |
| 112 | s_cbranch_scc1 in a loop's back-edge tail |
| 108 + 105 | barycentrics the hardware did not give / read other than by v_interp (an else arm after a then arm that wrote the barycentric VGPRs: the join's phi hides them) |
| 94 | v_interp_*_f32 of a 16-bit attribute |
| 87 + 33 | ds_swizzle quad permute 160 / 245 (a fine derivative's quad read also used as a value) |

First differences of the 343 different (game | ours): scalar register choices at the start (`s_mov
sN, exec`, `s_mov sN, s9`: 136; whole-program allocation), scratch setup only in the game's (69:
big programs), v_interp order (55: the use order, not only the load order), resource loads'
order (~20), a dynamic vector index's compares in another order (005ffbaf...: our icmp 3, 2, 1
where the game's code compares 1, 2, 3).

tried and dropped: taking the value from before a joined region in a later region of only its
skipped threads (an else) changed 847 compute programs' DXIL and none of the barycentric stops.

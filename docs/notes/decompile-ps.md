# The decompile of pixel programs

The compute decompile (docs/notes/decompile.md) extended to the hardware PS stage: the game's
12,056 pixel programs (`am-shaders lift ps`). Stage code is in `src/shader/lift_ps.cpp`
(`PsLift`); lift.cpp's core only calls into it (the hooks are listed at the end).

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

Top stops (refusals, by reason):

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

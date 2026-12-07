# The decompile of vertex programs

The compute decompile (docs/notes/decompile.md) extended to the hardware VS stage: the game's
2,191 legacy vertex programs (`pipeline: GCN`, hw stage VS, DX stage VERTEX; no NGG). Merged
stages (ES + GS, LS + HS) and primitive shaders come later.

## The graphics round trip (xbox-roundtrip graphics)

GDKX pages read: *Serialized & Derived Pipeline State Objects In-Depth*
(features\graphics\graphics-pso-overview.md), `ID3D12Device::SerializeGraphicsPipelineStateX`,
`D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE` (d3d12_xs: PS, VS, GS, ES, HS, LS and **FS**, the
fetch shader), `D3D12_PIPELINE_STATE_FLAGS` (d3d12_xs: `D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG`
0x100000 forces an NGG VS), *Shader compiler* (tools-console\shadercompiler\shader-compiler.md,
"NGG Implementation") and *dxc Xbox defines* (`__XBOX_PRECOMPILE_VS_PS` is the default
precompile on Scarlett: a VS precompiled to feed a PS, legacy unless `__XBOX_PRECOMPILE_NGG`).

`xbox-roundtrip graphics <vs> <ps | -> <out prefix> [<root signature | ->] [options]` makes a
graphics pipeline on the GDK's PC-side device, serializes it and writes every hardware stage it
made (`.vs.bin`, `.ps.bin`, `.fs.bin`, `.gs.bin` ...; `.meta` beside each; `.packet` and
`.psometa`). Options: `--input` (auto: one 32-bit element per non-system input of the VS's ISG1,
slot 0, appended; none; or a list), `--rtv`, `--dsv`, `--topology`, `--ngg`, `--blend`, `--so`.
The device's error messages (OutputDebugString) are shown on stderr; it stops the process (exit
code 0x80000003) on an invalid pipeline. The message 0x73EC9EAF (an input element's format type
differs from the signature's, e.g. a min16float input, whose type is "unknown": "not an error,
since behavior is well defined") is filtered (`SetDebugErrorFilterX`).

Lab: `scripts\hlsl-guess.py --stage vs|ps [--rt "<options>"] precompile <guess.hlsl>` compiles a
guess with entries `vsmain` and `psmain` through one pipeline and compares the stage with **dxc's
own precompile** of it (the GDK's dxc precompiles as Rockstar's build did). `scripts\roundtrip.py
--stage vs` sends lifted VS programs through a pipeline with no PS. Both take `--tool` (a build
other than build\release).

**Which pipeline settings change the code** (lab, 2026-12-07; guesses through the GDK's dxc,
compared with dxc's precompile; "same" = bit-identical to the precompile):

| Setting | VS | PS |
|---|---|---|
| Input layout formats (32-bit, 16-bit float/unorm, 8-bit, R10G10B10A2; uint, sint, min16float inputs) | same: the **fetch shader** (FS, its own program) does the loads; the VS calls it (`s_swappc_b64 s[4:5], s[4:5]`) and finds attribute k in its VGPRs | - |
| Input slots, offsets, per-instance elements | same | - |
| No input layout where the VS has inputs | refused (D3D12 error #65) | - |
| Root signature ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT on a VS without inputs | same | - |
| Root signature ALLOW_STREAM_OUTPUT (without stream output) | same | - |
| Stream output | **changes** (scratch setup, the stream-out table from s0/s1, lane counts): the game's VS use none (`uses_streamout_table: 0` in all 2,191) | - |
| Topology point / line / triangle | same | - |
| `D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG` | **changes**: no VS, a primitive shader in the GS slot (1,320 bytes for a 320-byte VS) | - |
| No PS / a PS reading only some outputs / a VS writing outputs the PS lacks | same | same |
| PS input order other than the VS's output registers | refused (linkage error #660: D3D12 links by register) | - |
| SV_ClipDistance / SV_CullDistance outputs (`exp pos1`, 31 game VS) | same | same |
| Render target formats | same | **changes the exports**: dxc's precompile exports every target, integer ones too, as packed f16 (`v_cvt_pkrtz_f16_f32`, `exp mrtN ... compr`) with s_nop room for the patch; R16G16B16A16_FLOAT (or R8G8B8A8_UNORM, R16G16_UINT...) gives that form, a 32-bit format four 32-bit values |
| Depth format, depth writes (SV_Depth) | same | same |
| Blending (src alpha) | - | changes (a 32-bit float target with blending differs; not explored further) |

So the round trip's defaults reproduce the precompile: auto input layout, R16G16B16A16_FLOAT for
every target the PS writes, no depth unless the PS writes SV_Depth, triangles, legacy VS, no
stream output. `roundtrip.py --stage vs` uses no PS.

**What the game's VS programs are** (`cache\shaders\xdump`, the GDK's dump, all 2,191):
`uses_fetch_shader: 1` in 787 (an input layout: they call the fetch shader first), 0 in 1,404
(no inputs: vertex pulling from SV_VertexID / SV_InstanceID and buffers); no stream output, no
global table, no primitive id; `exp pos0` in all, `pos1` too in 31; branches in 1,160.

## The lift (`am-shaders lift vs`)

`am-shaders lift vs --raw "C:\Project Americas\cache\shaders\lift-vs"` lifts the legacy VS
programs (src/shader/lift_vs.cpp: the stage's interface; lift.cpp's core for the code). The
interface, all from the program's container and record:

- **Inputs**: the ISG1 signature. SV_VertexID is v0, SV_InstanceID v3 (as given: no base added).
  A VS with an input layout first calls the fetch shader (`s_swappc_b64 s[4:5], s[4:5]`, the
  lifter skips it); attribute k's components are then in the VGPRs the record's attribute map
  names (record + 0x78, 5-byte entries until a 0 type: type, register, mask, VGPR, components - 1).
  DXIL: loadInput of every input at the entry, the last row first, each row's columns in order
  (DXC's order). 16-bit inputs are not lifted yet.
- **Outputs**: `exp pos0` is SV_Position. `exp paramN` is parameter N. Clip and cull distances go
  out as pos1 / pos2 **and** as parameters (lab), so they count as parameters and the pos1-3
  exports are dropped. A VS with no parameters still exports a dummy param0 (0, 0, 0, 1). The
  back end fills unwritten components with 0 / 1.0 (0x3c00 for a half).
- **Parameters**: the record's output table (record + 0x11c, 6-byte entries until a 0 usage: usage
  (6), register, parameter, the register again, 0, flags: bit 0 fp16_mode, bit 1 fp16_pack2). Without
  packing, parameter N is the N-th register other than SV_Position's.
- **Packed halves** (447 game containers): `-D__XBOX_ENABLE_SIGNATURE_PACKING=1` (GDKX *Getting the
  most from the Xbox shader compiler*: "Pack two float16_t4 parameters into each float4 parameter")
  puts two 16-bit registers in one parameter. The GDK's dxc records it as console option 0x2a6
  ("1"); the lift writes that option (beside wave32's 0x273) into the container. The game's
  containers carry no options; the record's fp16_pack2 flag says which were packed. Lab
  (`hlsl-guess.py --dxc -enable-16bit-types -D __XBOX_ENABLE_SIGNATURE_PACKING=1`, t12-t15): halves
  two to a dword (component c in dword c / 2, the high half where c is odd); a register takes
  hi / 2 + 1 dwords; pairs form in register order among 16-bit registers of one interpolation
  mode, the first register's dwords then the second's; a register may be packed alone. The
  table names only a pair's first register; the lift gives each unnamed register to the nearest
  packed parameter before it.
- **Signature**: rows = registers, columns from the mask. Component types: 1 uint, 2 sint, 3 float,
  4 uint16, 5 sint16, 6 float16 (the game's halves are native: -enable-16bit-types, precision 0;
  min16float is type 6 with precision 1, and gives the same code). Interpolation as DXC writes a
  VS's: SV_Position 4, floats 2, integers 1. A float that shares a register with an integer is 1
  too, because DXC packs only elements of one mode into a register.

The core (lift.cpp) learnt along the way, for both stages:

- One heap index can be used as two kinds (a typed buffer on one path, a ByteAddressBuffer on
  another, after the back end hoisted the descriptor load). Each kind gets its own handle.
- v_fma_mixhi_f16, v_cvt_f16_f32 SDWA into one half with the other kept (UNUSED_PRESERVE), and
  16-bit image samples (d16: the f16 overload, two components to a register). The half a register
  holds survives `v_and_b32 0xffff` and `v_lshrrev_b32 16`.
- The layout pass (dxil.cpp set_dxc_layout) seeds a vector group from an output element's
  storeOutputs (its components in order), as it does from a buffer store's values.

Census (2026-12-07, 2,191 VS): lifted 2,051, pc invalid 1, refused 139. The refusals by count:
heap descriptor dword 3 read as data 30; 16-bit outputs from raw buffer dwords (two halves a
dword: 16-bit buffer loads, not lifted yet) 48; v_movrels_b32 14; v_sin range 11; division forms
17; scalar registers read as data 8; loops under a partial EXEC 2; the rest one each.

Round trip (`roundtrip.py --stage vs`, 2,052 lifted programs, about 75 minutes on all cores, so
background runs need the 2-hour limit): **identical 431**, different 1,620 (1,543 differ in
code, 77 come out shorter), compile failed 1 (1ac97ab9: a handle that does not dominate its use,
the open dominance bug of docs/notes/decompile.md). The coordinator's 240 identical compute
programs stay identical with these core changes.

### The code differences (batch 2)

The first difference by opcode sequence, registers left out (each program's listing up to the
end; llvm-mc stalls on 54 programs' trailing bytes, so the scan disassembles with a time limit).
The first differing instruction alone mostly shows register allocation, which is a symptom.
Two causes fixed:

- **`c - a * k`**: `v_fma_f32 a, -k, c` with a negative inline constant multiplier is DXC's
  `fsub fast(c, fmul fast(a, k))` (HLSL `1 - y * 2`), not FMad: lab f1-f3 on 4b2bc3f9 (`mad(y, -2,
  1)` differs, `1 - y * 2` is identical; the x lane's form does not matter). 130 programs
  (the class `v_fma_f32 | v_cndmask`), 127 now identical.
- **Output stores are not memory writes**: the layout pass held every read above the first
  `storeOutput` (its attribute is None, so it counted as a write). DXC loads a cbuffer row at its
  first use, in source order (lab e1-e4 on 16f436d3: rows 0 then 1; the stores' order and the
  outputs' member order do not change the code).

Round trip after both (2,052 lifted): **identical 779** (from 431), different 1,272, compile failed 1.
Two programs were lost (77702371, a3f3181e): with the old barrier their cbuffer rows were loaded
above the first output store in reverse order (3, 2, 1, 0), which matched; DXC's true place is
the source's, which neither rule knows. Compute (the 240) and the pixel sample (63) stay identical.

Open classes (count, first opcode pair game | ours): `s_mov_b32 | s_load_dwordx4` 230,
`s_or_b32 | s_load_dwordx4` 155, `s_cmp_gt_i32 | s_cmp_lt_i32` 129 (branch polarity: the
coordinator's branch() work), `s_or_b32 | s_mov_b32` 98, registers only 84, `s_mov_b32 |
s_mov_b64` 66, `s_waitcnt | exp` 66, `s_load_dwordx4 | s_mov_b32` 60, `v_mov_b32 | s_waitcnt` 54.
236 differing programs start with a lane-0 preamble (`if (SV_VertexID == 0)` stores cbuffer row
0's y, z, w at index x of a RWStructuredBuffer); its lift alone round-trips identically (lab p1),
so their differences are later in the program.

### Batch 3 (rasbora's last work, merged by the coordinator 2026-12-07)

- **Outputs at the return**: in a vertex program's block that ends in `ret`, every
  `dx.op.storeOutput` moves to just before the `ret`, in its order: DXC writes a VS's outputs at
  the end, from the entry's returned struct (lab a1 on c82ac5b6). `Module::sink_to_uses`.
- **Lanes with unlike constants are not a vector**: where every lane holds a different Int or
  Float constant at one operand (`id & -2`, `(id << 1) & 2`), the lanes are scalar parts of a
  vector built from them, each written in turn; the group growth leaves them apart (lab a1 / a3
  on c82ac5b6).
- Both checked against the 779 identical VS plus c82ac5b6: 780 of 780 identical (c82ac5b6
  gained). A third rule tried with them, placing instructions above runs of output stores, lost
  163 (616 identical in a full run) and was dropped.
- **Not merged: the if/else lift** (`C:\Project Americas\patches\rasbora-ifelse-untested.patch`).
  Where the console's else flip `s_andn2 exec, saved, exec` follows a then side, one `br c, then,
  else` with a single join instead of an if on c and a second if on !c (lab3 ie1 / ie2: the game's
  `s_andn2` form comes from a real `if (c) A else B`; two ifs give our `v_cmpx` and EXEC restore
  each). On 016f0c4a the else then matched the game's code. Untested on the VS family (about 150
  programs lack an `s_andn2_b64` against the game), on compute and on pixel programs, where its
  lift ended with no output (perhaps a crash). Verify before merging.
- Not started: **16-bit cbuffer values** (about 60 programs: the game reads the merged row's
  dword with `s_bfe_i32`, ours a separate dword load then `s_sext_i32_i16` / `s_ashr_i32`) and the
  **setup copies** (`s2 = s11` pair copies). The `s_cmp_gt_i32 | s_cmp_lt_i32` class (129) is to be
  measured again after 923b1db's branch polarity.

The references (ranking lobomfz--victory-xmem, reterrydavis--revictory, vesper-main) translate,
not round-trip: lobomfz--victory-xmem `crates\victory-shader\src\io.rs` (header) has the hardware
VS's inputs as vertex id v0, primitive id v2, instance id v3, and attribute channel k in its VGPR
+ k as the fetch shader loads it; `native.rs` (`VertexBufferTable`, `VertexOffset`) describes the
vertex-pulling VS: a vertex buffer table and the base vertex in s2 added to v0. They build host
PSOs from the game's pipelines, never a console pipeline.

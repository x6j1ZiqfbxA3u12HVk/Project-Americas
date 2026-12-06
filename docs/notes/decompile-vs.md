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

The references (ranking lobomfz--victory-xmem, reterrydavis--revictory, vesper-main) translate,
not round-trip: lobomfz--victory-xmem `crates\victory-shader\src\io.rs` (header) has the hardware
VS's inputs as vertex id v0, primitive id v2, instance id v3, and attribute channel k in its VGPR
+ k as the fetch shader loads it; `native.rs` (`VertexBufferTable`, `VertexOffset`) describes the
vertex-pulling VS: a vertex buffer table and the base vertex in s2 added to v0. They build host
PSOs from the game's pipelines, never a console pipeline.

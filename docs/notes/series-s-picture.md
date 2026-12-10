# The Series S picture (analysis, 2026-12-09)

The user saw the in-game picture "weird and glitched, with artifacts all over" after the runs
moved from a Series X to a Series S profile with the title's own upscaler. This note gathers the
sources before any change.

## What the switch changed

| Commit | Change |
| --- | --- |
| 28e2638 | The device type answers Series S (ConsoleMode 0x60). Until run 60 there was no answer, and the title sized itself as a Series X. |
| 4f68c69 | Both of the Series S's display planes are shown. Ray tracing is off; every other setting is the title's own (render size, its FidelityFX upscaler). |
| 6c1abb2 | The title's pick of FidelityFX (mode 7) is made mode 6, its own temporal upscaler (patch at +0x7e9414). `upscaler=fidelityfx` keeps the pick. |

## The title's pick (+0x7e93f0, read 2026-12-09)

- The function returns 7 (FidelityFX) only when both of these hold:
  - the console is a Series S: 0x140075140 caches whether 0x1455deb88's device type is 6
    (Lockhart);
  - an upscaler provider reports flag 0x40: 0x140876110 asks each provider (0x1407e93b0, by
    index) through its vtable slot 1, and the result is cached at 0x147b9846c.
- Otherwise it returns 6. Mode 6 on a Series S is therefore the title's own fallback when
  FidelityFX is not there, not a combination the console never runs.
- A Series X always gets 6.

## The GDK

- **Swizzle modes with pipe XOR** (the `_X` and `_T` modes, 16 and up) have patterns specific to
  the hardware configuration, Anaconda or Lockhart: "care must be taken when swizzling offline"
  (features\graphics\scarlett-tex-layouts.md; xg_swizzle_mode.md, Remarks).
- **XG** takes the hardware version (XG_HARDWARE_VERSION_XBOX_SCARLETT_LOCKHART = 4, ANACONDA = 5).
- **VAR blocks** are 128 KiB on Lockhart and 512 KiB on Anaconda.

## The reference (ref\lobomfz--victory-xmem)

- `crates\victory-formats\src\texture.rs`: `Pipes::SERIES_X` (32 pipes, 8 packers) and
  `Pipes::SERIES_S` (8 pipes, 4 packers). The XOR modes' patterns are generated per
  configuration (patterns.rs, from addrlib's tables).
- `crates\victory-gpu\src\console.rs` `pipes()`: the layouts of textures the title's CPU reads or
  writes follow the console profile. `resource.rs` `texture_layout` and the XG module
  (`victory-hle\src\modules\xg.rs`) both pass `console::current().pipes()`.
- `CONSOLE` defaults to series-x. Under series-s the title's upscaling goes from 720p to 1080p
  (docs\SETTINGS.md).

## Ours

- The uploads detile only SW_4KB_S (5), and its thick 3D form. Every other mode is read as rows
  (texture_uploads.cpp `fill_upload`, `texture_element_offset`).
- Mode 21 (4KB_S_X) is among the first textures made, in both the Series X runs (59, 60) and the
  Series S runs (61, 91). Whether any texture the title fills from its own memory is in an XOR
  mode is what run 93's census by swizzle mode measures.

## Measured

- Run 92's picture at 150k: the opening scene behind its cinematic bars, overexposed nearly to
  white and blurred. It is too early to judge.
- Run 93 takes pictures at 165k and 178k.
- Run 94 (DRED on, 12 minutes, no loss) took pictures at frames 1700, 2000 and 2300. Frame 2300
  is the prison cutscene: the far view through the window is right, but the textures close by
  are blocky checkerboards (left) and magenta noise (right), as swizzled bytes read as rows look.
- Run 94's census by swizzle mode (title memory the textures describe): 0 linear 1.3 GiB, 2
  (256B_D) 801 MiB, 5 (4KB_S) 3.7 GiB, 10 (64KB_D) 1.8 GiB, 21 (4KB_S_X) 13.5 MiB, 24 (64KB_Z_X)
  42 MiB, 25 (64KB_S_X) 44 MiB, 27 (64KB_R_X) 1.1 GiB. Only mode 5 was detiled: 2.6 GiB of the
  title's own textures (modes 2 and 10) were read as rows.
- 3D textures from title memory: 17x17x17 RGBA16F in mode 5 (thick), and 1x1x1 in mode 21.

## The detiler (design, 2026-12-10)

Sources: addrlib (AMD, MIT): gfx10SwizzlePattern.h (the tables) and gfx10addrlib.cpp
(GetSwizzlePatternInfo, HwlInitGlobalParams, ComputeSurfaceAddrFromCoordTiled,
ComputeSurfaceInfoMacroTiled, GetMaxNumMipsInTail, HwlIsThin/HwlIsThick). The reference's
texture.rs tests (`xor_addresses_follow_addrlib`, `hand_checked_xor_addresses`) state the same
address formula, and they give the hand-checked values the tests use.

- **Tables.** src\third_party\addrlib\gfx10SwizzlePattern.h is kept as AMD ships it, with its
  notice. The consoles' GPUs are RB+ (GFX10.3), so the `*_RBPLUS_PATINFO` tables apply.
  A pattern is NIBBLE01 (8 address bits) plus NIBBLE2/3/4 (4 bits each). Its first field counts
  the nibbles used: 1 for 256-byte blocks, 2 for 4 KiB, 3 for 64 KiB, 4 for VAR.
- **Row.** Non-XOR modes use row = elemLog2, so they are the same on every console. The XOR modes
  (16 and up) add m_colorBaseIndex = 5 × (log2 pipes + (log2 packers ≥ 2 ? 2·log2 packers − 2 : 0)):
  - Series S, 8 pipes and 4 packers: 25 ("8 pipes (4 PKRs)");
  - Series X, 32 pipes and 8 packers: 45 ("32 pipes (8 PKRs)").
- **Address of element (x, y, z)** in a mip, one sample: the mip's offset, plus the block index
  (row-major over the mip's pitch in blocks) shifted by the block's size log2, plus the pattern of
  (x, y, z).
  - z is the depth slice of a 3D texture, or the array slice of a 2D one: XOR patterns use it
    (Series X 64KB_R_X: slice 1 flips address bit 11).
  - In the mip tail: the tail block, at (x + tail_x, y + tail_y). Our tail coordinates already
    follow addrlib's.
  - The base swizzle (pipeBankXor) is 0, as the reference passes for every texture.
- **Thick.** 3D textures in the S and D modes are thick (HwlIsThick). Block shapes come from
  Block1K_3d grown by the block's size (ComputeThickBlockDimension). Tails hold at most 5 mips
  (4 KiB blocks) or 10 (64 KiB). layout.cpp did this for mode 5 only; it now covers every S and D
  mode of 4 KiB and 64 KiB blocks.
  - Known gap: addrlib keeps every mip's block-deep slab together (slab-major), while we keep each
    mip whole. The two agree for one mip or one slab, which is every 3D texture the game has made
    so far.
- **One function for every reader and writer of tiled title memory** (texture_element_offset, by
  swizzle.h):
  - CPU uploads (fill_upload);
  - the GPU upload program (the console's patterns as an HLSL table; mode 2 + pattern);
  - XG's ElementOffset, CopyIntoSubresource and CopyFromSubresource (CopyIntoSubresource wrote
    rows before);
  - the CPU region copies (copy.cpp: elements placed one by one when a side is swizzled);
  - the GPU texel copies into textures (the destination's pattern and corner in place of the
    pitches). Before, all of these used rows and only agreed with each other by chance.
- **Tests:**
  - every pattern places a block's elements once, on both consoles, 2D and 3D: 220 patterns;
  - mode 5's decoded tables equal the hand-written ones they replace;
  - the reference's hand-checked Series X 64KB_R_X addresses;
  - the console changes only the XOR modes;
  - whole textures (modes 2, 5, 6, 10, 21, 24-27; mips, tails, array slices; BC7; thick 3D) have
    no overlapping elements;
  - the GPU upload program detiles every element exactly as the C++ does (modes 2, 5, 10, 21, 25,
    27; array slice 1; a tail mip).

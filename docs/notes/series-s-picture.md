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

## Run 95 (2026-12-10 03:13, the detiler)

- Frames 1700, 2000 and 2300: no checkerboards and no noise; the papers' drawings are readable.
- Still wrong: the room is near black, while the papers and a poster above them are bright
  magenta. The exterior through the window is right. Magenta light on correctly decoded paper
  points at something the lighting reads, not at the papers' texture.
- No device loss in 12 minutes (DRED on).

## Channel selects (design, 2026-12-10)

- **The console.** Each T# names, for each of the four components a fetch returns, which of the
  format's channels it takes, or 0 or 1 (DST_SEL_X-W, dword 3 bits 0-11: 0 zero, 1 one, 4-7 X-W).
  D3D12X writes an SRV's Shader4ComponentMapping there. The GDK's d3d12xbox_shader_resource_view_desc_xs
  page says the mapping "routes memory for the return components in a shader after a memory
  fetch" (D3D12_SHADER_COMPONENT_MAPPING, Series consoles included).
- **The reference.** victory-xmem's srv_desc (descriptor/host.rs) gives the host the title's own
  view description for textures, mapping included; only buffer views are reset to the default
  ("the console has no component mapping").
- **Ours, before.**
  - Every view the bindings made had the default mapping (host_view_desc).
  - bind_texture_view wrote XYZW (ZYXW for B8G8R8A8) whatever the title's mapping was. The title's
    views reach it from CreateShaderResourceView, the console's slot 70 (create_view_x, the views
    of placed textures) and the UAV path.
  - texture_from_descriptor read ZYXW as B8G8R8A8 and ignored every other select.
  - So a T# with other selects read differently than on the console. For example, a one-channel
    texture the console expands to grey (X X X 1) read as red here, and an alpha-only one
    (0 0 0 X) read in red.
- **Design.**
  - One translation, tsharp_mapping. A select of channel X-W takes the component of the view's
    format that holds that channel:
    - B8G8R8A8 and B8G8R8X8 hold Z Y X W;
    - the stencil views (X24_TYPELESS_G8_UINT, X32_TYPELESS_G8X24_UINT) hold the console's 8-bit
      stencil, X, in component 1 and nothing else;
    - every other format holds X Y Z W;
    - our own T#s of formats without a console code (256 + DXGI) name the view format's components.
  - host_view_desc takes the T# and sets the view's mapping. It makes every SRV the bindings make
    from a T#: title-memory textures, the GPU's own, target copies, a depth read itself. UAVs have
    no mapping in D3D12.
  - bind_texture_view writes the title's mapping into the selects with the inverse (tsharp_selects).
    The title's API views and its own T#s then go through the one translation.
  - The default mapping writes the same words as before (XYZW, ZYXW for B8G8R8A8), so the binding
    table's keys do not change. A description without the always-set bit (a zeroed one, the UAV
    path's) counts as the default.
  - Census (run 96): each distinct non-identity select kind (selects, T# format, view format) is
    said once, and so is each distinct non-default mapping the title passes for a texture view,
    each with the count so far. If no kind turns up, the translation changes nothing and comes out
    again.
- **Tests:** d3d12x_channel_selects (the default's words, grey, alpha, swapped with alpha one, the
  B8G8R8A8 round trip, the console stencil) and the depth-view test (the console's stencil T#
  through the stencil view: component 1 in .y).

## Run 96 (2026-12-10 03:46, channel selects)

- **Census.** By the run's end, 6 views had selects other than their format's own order, and the
  title passed no non-default mapping through CreateShaderResourceView, slot 70 or the UAVs:
  - the title's 1280x720 stencil T# (format 5, 8-bit UINT, XYZW) through the stencil view
    X24_TYPELESS_G8_UINT, now (stencil, 0, 0, 1). Before, `.x` read the view's typeless depth part.
  - 5 T#s of image format 0 (IMG_FORMAT_INVALID: 4005x1, 101x1, 1277x720). texture_from_descriptor
    took format 0 for R32G32B32A32_UINT and made textures of whatever memory they named. It now
    refuses it, so they read zeros, as on the console.
- **Pictures.** The room is no longer black and the magenta papers are gone. The interior is now
  lit, but washed out, nearly white and blurred, in frames 1700, 2000 and 2300 alike. The lighting
  reads each pixel's material class and its "inside a room" bit from the stencil; through `.x`
  it read zeros before.
- **The device hung** after frame 2400 (0x887a0006): a mesh program's root view read past the
  mirror's segment (memory-plan.md, "Segments overlap by half").

## Run 97 (2026-12-10 04:02, the mirror's overlap, stream mesh pipelines, format-0 T#s refused)

- **Pictures.** Frames 1700, 2000 and 2300 are run 95's again: the room near black, the papers
  and the photos above them magenta, the exterior through the door right.
- **Run 96's light was garbage.** Its lit, washed-out room came from the 5 T#s of image format 0
  (one of them 1277x720 with selects ZYXW): made as R32G32B32A32_UINT over whatever memory they
  named and sampled as floats. Refused now (zeros, as the console's texture unit returns for
  IMG_FORMAT_INVALID), the room is dark again, so that was not the room's light.
- **The room's light is ray traced.** The 12 programs that never lift (`no lifted program`, all
  `image_bvh*_intersect_ray`) are the title's indirect light and its traced shadows
  (xdump summary.tsv): CS_ScreenProbes_TraceRays_*, CS_IrradianceCache_GatherVBuffer_*,
  CS_IrradianceCache_ShadowTrace_*, CS_RaytraceVBuffer_*, CS_Primary_GatherVBuffer_*,
  CS_GatherAlphaVBuffer_*, CS_RaytraceShadows_Mixed, CS_LaserLightShadowRaytracing and four
  CS_RTDistantShadowTrace*. The structures they trace are built by XboxBvhBuilder.dll's 52
  programs, none of them lifted either (`lift-install\runtime\lift.tsv`: all 52 refused at
  "s1 read as data", the console's spilled user data). With neither, screen probes and the
  irradiance cache gather no light indoors; the sky's light reaches only what sees the sky.
  title_settings.cpp already says these trace whatever the ray-tracing settings are.
- No device loss in 12 minutes; 6.1-6.7 frames a second.

## Run 102 (2026-12-10 06:09, the same build as run 101 on a Series X profile)

- **The question.** Do the artifacts come from the Series S profile? The user saw them start right
  after the switch from X to S, and they behaved differently with each upscaler.
- **What the user saw.** On a Series X profile the world is readable: "a few screen artifacts",
  no interior light either, "WAY better" than on Series S.
- **Speed.** 0.4 frames a second in the world, against about 7 on Series S. Every view and slot
  count runs far higher; X stays the reference picture, not the setting to play on.
- **Pictures.** The world loaded after frame 4000 (later than on S), so frames 1700-2600 show
  only the loading screen.
- **Render sizes from the targets the title made.** Both consoles upscale by 1.5:
  - Series S: 1280x720 to 1920x1080 (and 80x45, a sixteenth of the render size);
  - Series X: 2560x1440 to 3840x2160 (and 160x90).
- **Reading (the user's too).** The interior is dark on both, and the artifacts are the indirect
  light: the screen probes and irradiance cache trace rays, which nothing traces yet (run 97).
  Each probe covers a block of pixels, so at a quarter of X's pixels S shows the missing or stale
  probe light as larger blocks. Each upscaler then smears those blocks differently.
- **Next.** Ray tracing (ray-tracing.md) for both, then the pictures compared again.

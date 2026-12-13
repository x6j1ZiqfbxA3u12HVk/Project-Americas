# 868f80d5: why it loses the GPU (read-only analysis, 2026-12-03)

Program `868f80d5150bfe037433d66cbbfb80d5c867ff037def54ec` (CS, wave32, 8,752 dwords, console
VGPRs 112). Translated with `am-shaders translate --raw` (928 KiB HLSL, 272 KiB DXIL) and
disassembled with `am-shaders disasm --raw`. Logs read: runs 1202-2123, 1203-0051, 0059, 0102,
0108, 0225. Nothing was built or run; no cache files were touched.

## 0. Two corrections to what we believed

1. **DRED's stop point is inside 868f80d5 itself, not in a later program.** `dispatch()` in
   `list.cpp` runs a sliced program (`shader::kSlicedPrograms`) as **16** `ExecuteIndirect`s,
   but `execute_indirect()` calls `note_name(h.dred_name, 1, ...)` **once**. `report_dred()`
   (`present/host_gpu.cpp`) names the n-th ExecuteIndirect op after the n-th note. So op 742
   is called "868f80d5" and ops 743..757 (its slices 1..15) get the names of the programs after
   it. Re-read with that in mind:
   - 1203-0059: 868f80d5 at op 742, stopped at op 748, so **slice 6**
   - 1203-0102: 868f80d5 at op 744, stopped at op 750, so **slice 6**
   - 1203-0051: 868f80d5 at op 530, stopped at op 534, so **slice 4**

   Every page fault we have was taken while 868f80d5 was running, after 4 to 6 of its slices had
   finished. The "16 programs in DRED's chains" were mostly its own slices under other names.
   The indirect trace agrees: in 0059 only 868f80d5's call is "reached" (4080 1 1, count 1).
   Fix (diagnostics only): call `note_name` once per slice (e.g. "868f80d5 slice k").
2. **The cap-0 lab loss was a different failure.** Lab 1202-2123 (every thread returns at its
   first loop test) ended with `0x887a0007` (DEVICE_RESET) and an empty DRED. The live losses
   are `0x887a0006` (HUNG) with a DRED page fault. So that lab result does **not** show that the
   fault is in pre-loop code. The live bisection (2140-2155: only 868f80d5 skipped survives)
   stands.

## 1. Every memory access of the program, and how ours reaches memory

Counted in the disassembly: 54 + 32 + 54 + 10 + 5 `s_buffer_load` (1/2/4/8/16 dwords), 13 + 90
+ 46 `s_load` (1/4/8 dwords), 2 `buffer_load_format_x`, 4 `buffer_load_format_xyz`,
15 `image_load`, 28 `image_sample_lz`, 6 `image_sample_l`, 4 `image_sample_c_lz`,
7 `image_store`. There are no atomics, no LDS, no scratch on the console, and no dynamic
register indexing (`movrel`/`gpr_idx`: none; every `v[]`/`s[]` index in the HLSL is a constant).

**Before the first loop test** (0x000-0x340; HLSL lines 706-965):
- ~20 scalar loads of descriptor tables at `(s4, 0)` and `(s5, 0)` (+64..3232): V#s and T#s.
- `s_buffer_load`s through V# s[16:19], s[20:23], s[60:63]: constants.
- 1 `buffer_load_format_x` through V# s[8:11] at index `s0*s1*16 + group.x`: the group's
  probe-list entry.
- 6 `image_load`s at mip 0 (T#s at s4+1728/1760/2400 and s5+128/160/192/224), at pixel
  coordinates built from that entry: G-buffer-style reads.
- A code-table read: `s_getpc_b64` then `s_load_dword s11, s[14:15]` at
  PC + 0x8554 + 4*idx, where idx comes from a constant. Ours: PC = 588 with high word 0
  (`reads_own_code` is off for it), so it loads title memory at about 0x87A0 + 4*idx, or the
  null view. This reads **wrong data** (0 or unrelated bytes instead of the table after the
  code), but it cannot fault (see below).

**In its loops**: more scalar loads, typed buffer loads, 6 `am_load_3d`, 10 `am_sample_3d`,
4 `am_sample_cube` (two at a data-driven LOD, `v[90]` and `v[85]`: HLSL lines 4585 and 7889),
4 `am_cmp_lz_2d`, and 7 stores (5 `am_store_2d`, 2 `am_store_3d`) at the end.

**How our HLSL reaches memory:**

| Path | Bounds | Can it reach an unallocated GPU address? |
|---|---|---|
| Title memory (`am_load*`, `am_sload*`, `am_fmt_*`): page table (heap slot 0, raw SRV over all 16 Mi entries), then `ResourceDescriptorHeap[e >> 16]`, a raw UAV per window sized to its resource (`write_window_view`: `NumElements = size/4`) | Checked by the view. Past 40 bits it takes the last entry, which is never filled. Entry 0 is the null view (65535). | **No.** Windows are never closed during a run (only on reattach). Lazy chunks are reserved buffers: unmapped tiles read 0 (tier 2 and up). |
| `s_buffer_load` / `buffer_load_format` range | `s_buffer_load` ignores num_records (the console returns 0 past it). Typed loads check it (`lim`). | No: the address still goes through the page table, so a missing check reads other title bytes, not a fault. |
| u0 bindings table (root UAV, no bounds) | `am_bind_find`: `table + (h & (cap-1))*64` from the header. `am_bind_miss`: `n < Load(20)`. | No, given a consistent header (`build_bindings`). Grown tables are kept for good (`outgrown`) with their headers zeroed. |
| u3 split scratch | Not used (868f80d5 is not split). | No. |
| Image and sampler ops: `ResourceDescriptorHeap[im.srv / im.alt / im.uav]` from the table, typed by the **instruction's** dimension (`am_load_3d` uses `Texture3D`, `am_sample_cube` uses `TextureCube`, and so on) | Hardware coordinate checks only. Correct only if the descriptor in the slot is a valid view of a live resource **with the dimension and mip range the shader assumes**. | **Yes.** This is the only path left. |

What the SDK docs say: the console clamps or returns 0 out of range. That holds for buffers
(PIX's "Memory Violations" page: out-of-bounds *buffer* accesses are what the console reports
as violations) and for images within the T#'s own [base_level, last_level] and
[base_array, last_array]. A T# on the console always describes its real memory. The D3D12.X
`D3D12_TEX3D_SRV` / `D3D12_TEX2D_SRV` pages say a view's mips must lie in
[MostDetailedMip, MostDetailedMip + MipLevels - 1] **within the resource's own MipLevels**.

## 2. Candidates, ranked

What the faults look like: VAs 0x817739000, 0x81bcf9000 and 0x842b28000 lie between the
newest lazy-chunk windows. That is the region the host textures created at the same moment
also occupy. DRED matched **no** allocation there, live or recently freed. The losses need
real textures: with drops off and ~24,000 textures refused (run 2038), the program read zeros
and nothing was lost. And they happen only when 868f80d5 first gets real work (4,080 groups).

### 1 (best). Host-texture views built with the T#'s mip count, not the host texture's

`bindings.cpp`, `add_texture`, the `if (host)` branch (GPU-written textures: render targets,
volumes and cubes that compute writes). There `mips = max(resource.MipLevels, 1)` comes from
the **T#**. It is passed to `host_view_desc(..., v, mips, ...)` (which writes
`Texture2D = {0, mips, plane}`) and then copied into `Texture3D = {0, mips}`,
`TextureCube = {0, mips}` and `TextureCubeArray = {0, mips, ...}`. Nothing clamps it to
`host->GetDesc().MipLevels`. The two callers that bind a T# to "the GPU's own texture" at its
address (the same-format path and the castable path, ~lines 2385-2405) compare width, height,
format and dimension, but **not MipLevels**. The title aliases placed resources, and
`host_texture_at` returns the first texture at that address. So a mip-chained T# (for example
"3D 32x32x32, mips 0-5", which shows up in 868f80d5's runs) can get a view of a 1-mip target.

Such an SRV is invalid. The release runtime does not reject it. AMD's driver writes a
descriptor whose last level lies past the allocation, so a sample at LOD > 0 or a load at a
mip > 0 computes an address **past the end of the texture: an unallocated gap, which DRED
cannot name**. 868f80d5 does exactly that in its loops: cube samples at a data-driven LOD and
3D volume reads. That makes the fault data-dependent and tied to real textures, as observed.

The reference does it right: Xiaohu-Victory `crates/victory-gpu/src/tiles.rs` (`clamp` of
`MostDetailedMip`/`MipLevels` to the levels held) and `descriptor/host.rs` `from_base`.

**Fix** (runtime only, no shader recompile): in `add_texture`'s host branch, use
`min(T# mips, host->GetDesc().MipLevels)` (at least 1) for every view dimension. Also take the
T#'s base level into account (`MostDetailedMip`, clamped to the host's levels).

### 2. View dimension different from what the instruction assumes

The binding flags carry only array, UAV and class bits, not the view's dimension. In the host
branch, a 3D T# (kind 10) on a 2D host texture keeps a 2D view (`three_d` is false), and a cube
T# without a 6-slice host keeps a 2D view. In the title-memory branch a cube T# gets a 1-slice
2D texture and a `Texture2D` view. The shader then runs `Texture3D` / `TextureCube` /
`Texture2DArray` (`am_load_cube` uses `im.alt`) operations on that descriptor. This is
undefined on RDNA; with a 3D or cube address computation it can leave the resource.

**Fix** (runtime only): when T# kind 10/11 does not match the view's dimension, do not mark the
binding valid (no `kBindingValid`, so the shader reads 0 as it does for a missing image), and
log it once. Later, carry a dimension bit in `ImageBinding::flags` and check it in the helpers
(that one is a prelude change, so it needs a recompile: ask first).

### 3. `read_depth_itself` frees a slot the live table still names

`bindings.cpp` `read_depth_itself` calls `release_view_slot(ib.srv)` **at once**, then
`allocate_view_slot` can hand that slot to the next texture while lists already on the GPU (the
current table version) still read it by index. That is the reference's "slot shown while lists
already on the card read it" class (Xiaohu `descriptor/host.rs` `show_after` /
`show_new_later`). In-flight readers then see another texture, with another dimension or mip
count, which feeds cases 1 and 2. It is rare (depth twins only).

**Fix:** retire the old srv through `evicted` (version = `table_version + 1`, why 3), as
`bindings_forget_host` does.

### 4 (low). Driver scratch

Ours spills ~7.3 KB a thread (256 VGPRs). Scratch is a driver allocation that DRED cannot name.
But run 2038 ran the program with work and nothing was lost, and nothing else points at it.

### Ruled out

The title-memory path (page table and windows), the u0 table, u3, register arrays, and
title-memory texture lifetimes (all fenced through `evicted` / `reclaim`, with
`release_view` nulling the slot before the resource goes on `release_later`).

Related but separate: run 1203-0108 (whole family skipped) faulted at a **freed "bindings
upload"** in another 4080-group indirect program (03ff2b705df4e7c6). That is another lifetime
bug, or a reused VA. Worth its own look.

## 3. Cheap confirmation (one live run, no recompile)

`run-game.ps1 -Name 868f-debuglayer -Set AMERICAS_D3D12_DEBUG=1,AMERICAS_D3D12_GBV=868f80d5150bfe037433d66cbbfb80d5c867ff037def54ec,AMERICAS_SKIP_PROGRAMS=none -StopWhen "device was lost|CreateShaderResourceView|GPU-BASED VALIDATION|incompatible"`

(with the other 16 still skipped if wanted):
- The debug layer reports an invalid mip range or view dimension at `CreateShaderResourceView`
  for the T#s 868f80d5 binds. Candidate 1 or 2 confirmed. (Runs 1203-0225 and earlier debug
  runs had 868f80d5 skipped, so they never made those views.)
- GBV on this one program names a descriptor whose dimension does not match the HLSL type, or an
  out-of-range mip, and the instruction.

Then the fix run: apply the mip clamp and the dimension check, and run without skipping
868f80d5 to 130,000 storage. A run that goes past ~96,000 without a loss confirms it.
Also fix the DRED slice naming first, so a remaining loss names the right slice.

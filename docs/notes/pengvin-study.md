# What ref\pengvin does that we do not (2026-12-17)

The user's question: pengvin gets ~90 fps; why, especially in shaders and CPU use.

## The core: the console's GPU memory model, run natively on the card

pengvin runs on Linux with its own builds of the AMD driver stack (`patches\mesa.patch`, 9,696
lines on RADV, ACO and NIR; `patches\linux-pv\` on amdgpu). Three changes remove almost all of the
work our runtime does on the CPU:

1. **Title memory at the same GPU address as its CPU address** ("GPU VA == CPU VA",
   pengvin-gpu `d3d12x\heap.rs`). RADV gets an "identity" memory type
   (`memory_type_identity`, `buffer_alias_identity`, `identity_base = replay_address`), and
   `um.rs` places the title's memory in that space. A V#'s base address is therefore a valid GPU
   address as the console wrote it: no windows, no host buffer lookup, no page table for buffers.
2. **Shaders use the console's own descriptors** (`RADV.raw_desc`, a SPIR-V extension added to
   Mesa's `vtn_amd.c`). The translated program loads the V#, T# or S# from the title's heap (in
   identity memory, so the GPU reads it where the title wrote it) and hands those words to the
   hardware as they are. An RDNA card's descriptors have the console's (RDNA 2) layout; they are
   converted only where GFX11 and GFX12 differ (`CARD_FORMATS_GFX12`, `gfx11_buffer_format`).
   The instruction covers buffer load and store (also formatted and d16), image sample, fetch and
   store, atomics, and the scalar unit's `s_buffer_load` for uniform descriptors.
   - **So no descriptor is translated on the CPU at all:** no slot makes, no scans of the title's
     heaps, no maker thread, no shadows or aligned copies, no CBV size rules.
   - These are our biggest costs: run 1217-1758 spent ~170 s of CPU in 8 min making slots, 78 s
     in scans and 98 s in the maker, and the lookups waited 24.5 s on the memory lock.
3. **The shader compiler tuned for the translated code** (`patches\upstream\aco-*`, `nir-*`; the
   translator `pengvin-shader` emits SPIR-V from the GFX10 ISA with wave64 kept where the program
   relies on it).

**What this means for us:** the 90 fps comes from deleting the translation layer for descriptors
and memory, not from doing it faster. On Windows, AMD's D3D12 driver is closed. We cannot map
title memory at chosen GPU addresses, and HLSL has no way to hand raw descriptor words to the
hardware. AGS's shader extensions have no such intrinsic either. So the literal method is not
available to a D3D12 build.

## What we can take, on D3D12

- **A. Buffers by address in the program, not by a view per descriptor** (the closest D3D12 form
  of 1 and 2):
  - The lifted program reads the V# words from the title heap's GPU copy (already in title
    memory, which the GPU sees through our windows). It turns the base address into
    (window, offset) through the page table we already keep on the GPU, and loads from
    `ResourceDescriptorHeap[window]` as a raw buffer (SM 6.6).
  - The CPU then makes no buffer views, so no slot makes, scans or lookups for buffers: the ~130 s
    of buffer and V# makes in run 1217-1758.
  - The GPU pays one page-table read per access, scalar when the descriptor is uniform, which it
    usually is. Our GPU is ~50% busy while the CPU is saturated: the trade is in the right
    direction.
  - This is a lifter change, a re-lift and a prebuild. Prototype it in the frame lab on the
    hottest programs first and show the user the numbers ([[gpu-redesign-prototype-only]]).
  - Our 12-08 move to native bindings judged the GPU side alone. This keeps native bindings for
    textures and samplers, and moves only buffers to addresses.
- **B. Textures:** T#s still need host views on D3D12 (no raw T#). pengvin's top-level table, a
  hashed GPU table of keys to elements (`indexed_abi.rs`: TOP_LEVEL_ROWS, probing 8), shows how a
  program finds a host object by the title's words on the GPU. The same could map a T#'s address
  to its view index, made once per texture, with no per-slot makes.
- **C. Their benchmark** (camera flight): docs/notes/benchmark-plan.md.
- **D. Their measuring discipline:** every result says what it was measured with (cache warm or
  cold, settings, compiles in the window).

## Not taken

- Linux, Vulkan and driver patches: the project builds a native Windows (D3D12) port.

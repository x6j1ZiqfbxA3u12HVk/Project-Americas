#pragma once

// The title's per-frame constant ring on 256 bytes (2026-12-08).
//
// Every graphics and compute context of the title allocates from one pool of pages, top down; the
// constant buffers it makes for each draw (copied in, then a view of the copy put in the draw's
// table) and the small buffers a context binds itself come from it on 16 bytes. The console takes a
// constant buffer view on any 16 bytes; D3D12 only on 256 (made off 256, the device is removed),
// and a structured view only on its stride. Bound natively (lifted programs), most of the title's
// table CBVs were therefore null and some structured views too.
//
// Every allocation out of the ring goes through one of its two allocators in build 1.0.2.1
// (+0x4d9f400 graphics, +0x4e32440 compute: each a `jmp` to the next 16 bytes over 11 bytes of
// int3 padding, the asked alignment in r8d). Those 16 bytes become `cmp r8d, 100h ; jae ; mov r8d,
// 100h ; nop`, falling into the same code: any alignment under 256 is raised to 256, for every
// caller. (Until 2026-12-16 the patch went on the two entries that make the per-draw constant
// buffers, +0x4d9f3e0 and +0x4e32420, as ref\reterrydavis--revictory's constant_ring.rs and
// ref\vodka's constant_alignments place it; the ring's other callers, which reach the allocators
// directly, still made 11.8M constant buffer views off 256 bytes in run 1216-2058, each bound on a
// copy.) Each allocation is padded to 256 bytes out of the same ring (the title waits for a page
// when it has none free, as it does on the console).
//
// On: views are made natively, and D3D12 takes a constant buffer view at 256 bytes only.
// AMERICAS_TITLE_CBV_ALIGN=0: off.

#include <cstddef>
#include <cstdint>

namespace am::rt {

// Patches `base` (the mapped executable, not yet run) when this build's bytes are at both entries;
// logs and leaves the title as it is otherwise.
void install_constant_alignment(uint8_t* base, size_t size);

// The patch itself, for allocators of the shape above (each checked first; none changed when one
// differs). True when all were patched.
bool raise_ring_alignment(uint8_t* const* allocs, size_t count);

// The ring's base address (its pool's first byte), 0 before the title made it or in another title.
uint64_t title_constant_ring_base();
// Its bytes (its pages' count times their size), 0 likewise.
uint64_t title_constant_ring_size();

}  // namespace am::rt

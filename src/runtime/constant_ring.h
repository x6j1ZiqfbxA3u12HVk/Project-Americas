#pragma once

// The title's per-frame constant ring on 256 bytes (2026-12-08).
//
// Every graphics and compute context of the title allocates from one pool of pages, top down; the
// constant buffers it makes for each draw (copied in, then a view of the copy put in the draw's
// table) and the small buffers a context binds itself come from it on 16 bytes. The console takes a
// constant buffer view on any 16 bytes; D3D12 only on 256 (made off 256, the device is removed),
// and a structured view only on its stride. Bound natively (lifted mode), most of the title's
// table CBVs were therefore null and some structured views too.
//
// The ring's two allocation entries in build 1.0.2.1 (+0x4d9f3e0 graphics, +0x4e32420 compute:
// `push rsi ; sub rsp, 20h ; call alloc ; mov rcx, rax ; mov rsi, rax ; call count ; mov rax, rsi ;
// add rsp, 20h ; pop rsi ; ret`, the asked alignment in r8d) go to a copy of ours that first raises
// any alignment under 256 to 256. The six places that make the per-draw constant buffers all call
// these two. The places and the title's ring are described by ref\reterrydavis--revictory,
// crates\victory-loader\src\constant_ring.rs. Each allocation is padded to 256 bytes out of the
// same ring (the title waits for a page when it has none free, as it does on the console).
//
// AMERICAS_TITLE_CBV_ALIGN: `1` on, `0` off; by default on in lifted mode (AMERICAS_PROGRAMS=
// lifted), where views are made natively, and off otherwise (the translated programs read memory).

#include <cstddef>
#include <cstdint>

namespace am::rt {

// Patches `base` (the mapped executable, not yet run) when this build's bytes are at both entries;
// logs and leaves the title as it is otherwise.
void install_constant_alignment(uint8_t* base, size_t size);

// The patch itself, for entries of the shape above (each checked first; none changed when one
// differs): each goes to a copy of ours that raises r8d to 256 first. True when all were patched.
bool raise_ring_alignment(uint8_t* const* entries, size_t count);

}  // namespace am::rt

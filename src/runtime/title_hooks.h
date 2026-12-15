#pragma once

// The title's own functions, hooked where they tell us what the API does not (2026-12-13;
// docs/notes/larp-comparison.md, "Design: title hooks" and "Design: textures by the title's
// events").
//
// A detour puts a five-byte jump over a function's first whole instructions, to a relay in a page
// of ours within 2 GiB. The relay jumps to our hook; the instructions the jump displaced follow it
// (their RIP-relative displacements moved), then a jump back to the rest of the function, which is
// what the hook calls as the original. There is no instruction decoder: each function's first
// bytes are this build's (1.0.2.1), read in our own disassembly, and compared before anything is
// written, so another build is refused and never broken. The method and the function list are
// ref\larp's (larp-loader\src\detour.rs, larp-game\src\hooks.rs); each function was read again in
// llvm-objdump's disassembly of our copy of the executable before its hook was written.
//
// The hooks (install_title_hooks):
// - xmem_stream_free_single_chunk_q (+0x4f8eb60) and xmem_resource_map_release_q (+0x4f8ea40):
//   the streaming pager gives physical chunks back; the texture copies over them go
//   (bindings_title_memory_released);
// - tex_unlock (+0x4e8abe0): the end of the CPU's write window on a texture or buffer; it calls
//   the resource's Unmap (our slot 9), which reads the lock's range and mode (title_unlock_now);
// - tex_bink_writeback_frame_planes (+0x532f140): a video frame was decoded into its planes,
//   which the decoder writes through pointers of its own with no lock.
// - aud_spatial_init_q (+0x1e7f580): the title set up its output device through the host's
//   ISpatialAudioClient; logged with its result (hle::audio_output_set_up).
// - descriptor_table_fill (+0x4d9efd0) and cctx_descriptor_table_fill_impl (+0x4eec8e0): a draw's
//   or dispatch's table filled from its bindings' records; after the title's stores each slot is
//   copied on the host from its record's view (d3d12x::native_table_filled;
//   docs/notes/descriptor-fills.md, "The PC build's way").
// - tex_cpu_address_of_q (+0x4fd2940): the CPU's address of a texture's memory; the resource's
//   CPU reads are copied back from its host texture (d3d12x copy_back.h; vodka apps/larp
//   copyback.rs names it, read again in our disassembly).

#include <cstddef>
#include <cstdint>
#include <span>

namespace am::rt {

// Memory for stubs within a rel32 of every byte of [lowest, highest): `bytes`, read-write
// (the caller makes it executable once written). Null when none is free there.
uint8_t* alloc_near(uint64_t lowest, uint64_t highest, size_t bytes);

// A function of the title's to detour: its offset in the image, its first whole instructions
// (five bytes or more, at most 19; no relative jump, none a branch's target), and the offsets in
// them of the 32-bit displacements of RIP-relative operands and relative calls.
struct TitleFunction {
  const char* name;
  uint32_t rva;
  std::span<const uint8_t> entry;
  std::span<const uint8_t> rip_relative = {};
};

// Puts `hook` (the function's signature) in place of `f` in the image at `base` (`size` bytes,
// mapped, not yet run), and stores in `original` what to call for the function as it was, before
// the jump is written. False (logged, the image as it was) when the bytes are not this build's or
// no page near it is free.
bool detour(uint8_t* base, size_t size, const TitleFunction& f, const void* hook, void** original);

// The hooks above, in the executable at `base` (not yet run), each when its bytes are this
// build's.
void install_title_hooks(uint8_t* base, size_t size);

// Both table fills hooked (install_title_hooks): their six stores need no marks.
bool title_table_fills_hooked();

// The streaming pager's two windows over the same physical pages (the title's globals): an
// address in window A (the CPU's, which the pager's functions name) as the same byte in window B
// (the GPU's, which the title's views and our textures use). Other addresses as they are.
uint64_t title_gpu_address(uint64_t cpu);

// While the calling thread is inside tex_unlock: the lock's range (its pointer and size, as the
// title's CPU wrote it) and mode (1 read, 2 write, 3 read-write, 4 discard, 5 no-overwrite);
// null outside it.
struct TitleUnlock {
  uint64_t pointer = 0, size = 0;
  uint8_t mode = 0;
};
constexpr uint8_t kLockRead = 1;
const TitleUnlock* title_unlock_now();

}  // namespace am::rt

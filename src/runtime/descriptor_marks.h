#pragma once

// The title's descriptor-table writes, marked as they happen (2026-12-09).
//
// Lifted programs read the host heap behind the title's shader-visible view heap (native_views.h),
// so each slot the title writes there must be made on the host before the GPU reads it. The scan
// before each submission compared the whole title heap (1.2 million descriptors, 38 MiB) with what
// each slot was made from: 4-6 ms a submission, ~66 a second in the world, and the slots it found
// were mostly the title's constants between its tables (run 54: 60%), made null each time.
//
// Each draw's and dispatch's tables are filled by the title's own code, one 32-byte record at a
// time: two functions of build 1.0.2.1 (+0x4d9efd0 graphics, +0x4eec8e0 compute), three loops each,
// `and reg, 7FE0h ; vmovups ymm0, [record] ; vmovups [table + reg], ymm0`. Each of those six stores
// goes to a stub of ours that does the store, then marks the slot (a byte a slot) and its 4 KiB
// chunk (a byte a chunk) when the address lies in the marked heap, and jumps back; registers and
// flags are kept. The scan takes the marks instead of comparing. The stores and the method are
// described by ref\lobomfz--victory-xmem, crates\victory-loader\src\descriptor_sites.rs; the sites
// here were found again in this build with llvm-objdump, their bytes checked before any is changed.
//
// The frame allocator also copies whole tables in (run 84 found ~2,900 slots a second written
// without a mark, and lost the device on slots made from what they held before): +0x4d9f200 copies
// a table of 128 bytes with four stores (`vmovups [rbx+60h..rbx], ymm3..ymm0`), others with the
// title's memcpy. The last two of the four stores go to a stub that does them and marks the four
// slots. Named in the same file of the reference.
//
// The runtime's memcpy, memmove and memset (VCRUNTIME140.dll, the title's imports) write tables in
// too (runs 84 and 85 lost the device at 106k with the stores and copies above marked; run 86, the
// heap compared, ran on): the imports are bound to ours, which call them and mark what they wrote.
// The title's memcpy (+0x5f40560) is the import's thunk, so this covers its every caller. Named in
// ref\lobomfz--victory-xmem, crates\victory-gpu\src\port_descriptors.rs (`import`).
//
// d3d12_x.h's CreateConstantBufferView and CopyDescriptorsSimple, inlined at 11 sites, come to the
// device (its byte +0x18, device.cpp), whose view and copy calls mark through descriptors_written
// (docs/notes/descriptor-writes.md). A compare of the whole heap still runs once a second and counts
// the slots it finds written without a mark (the native line), so a writer the marks miss shows.

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace am::rt {

// Patches the six stores and the 128-byte copy of `base` (the mapped executable, not yet run) when
// this build's bytes are at all of them; logs and leaves the title as it is otherwise. Off with
// AMERICAS_DESCRIPTOR_MARKS=0.
void install_descriptor_marks(uint8_t* base, size_t size);

// The patch itself, for sites of the shapes above (each window checked first; none changed when one
// differs). `stores`: each site's store instruction. True when all were patched.
bool patch_descriptor_stores(uint8_t* const* stores, size_t count);

// The 128-byte copy above: `copy128` the last two of its four stores (`vmovups [rbx+20h], ymm1 ;
// vmovups [rbx], ymm0`, 9 bytes, checked first), marked as 128 bytes from rbx. True when patched.
bool patch_descriptor_copies(uint8_t* copy128);

// What the import `dll`!`name`, bound to `address`, is bound to: ours for VCRUNTIME140's memcpy,
// memmove and memset when the marks are wanted, `address` otherwise.
void* descriptor_marks_import(std::string_view dll, std::string_view name, void* address);

bool descriptor_marks_on();

// The heap the stores mark from now: `count` descriptors of 32 bytes at `address`. False when the
// marks are off or another heap is marked. Its maps are never freed (a title thread may be in a
// store).
bool descriptor_marks_heap(uint64_t address, uint32_t count);
void descriptor_marks_heap_gone(uint64_t address);

// Our own writes: the slots of [address, address + bytes) marked when they lie in the marked heap.
void descriptors_written(uint64_t address, uint64_t bytes);

// The marked heap's slots written since the last take (ascending), their marks cleared. False when
// `address` is not the marked heap.
bool take_marked_slots(uint64_t address, std::vector<uint32_t>& out);

// Who writes the marked heap without a mark (AMERICAS_DESCRIPTOR_WRITERS=1, a diagnostic): the page
// of `address` is read-only until its next write, whose instruction is counted; the counts are
// logged every 10 s ("descriptor writers:") from descriptor_writers_report.
void descriptor_writers_trap(uint64_t address);
// The slots (their addresses, `size` bytes each) a check found written without a mark: the faults
// since the last check that wrote one of them name its writer (the first table of the report).
void descriptor_writers_found(const uint64_t* addresses, size_t count, uint32_t size);
void descriptor_writers_report();

// descriptors_written for [address, address + bytes) as it goes out of scope (a view call's every
// return).
struct DescriptorsWritten {
  uint64_t address, bytes;
  ~DescriptorsWritten() { descriptors_written(address, bytes); }
};

}  // namespace am::rt

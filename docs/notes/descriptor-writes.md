# The title's descriptor writes, and how native heaps follow them (design, 2026-12-09)

Native bindings (lifted-runtime.md) keep a host descriptor heap behind each of the title's
shader-visible heaps, slot for slot. A host slot has to be made again whenever the title's slot
changes. This note lists every way the title writes a descriptor, from the three sources in
order, and the design that follows from them. The design was written before the code.

## 1. The GDK

- *Direct3D 12.x differences from PC* (`features\graphics\d3d12x\d3d12x-differences-from-pc.md`)
  lists "Direct manipulation of descriptors" among the console's extensions. The "Descriptor
  heaps" section says titles can create descriptors directly in shader-visible heaps.
- `D3D12XboxGetWritePointer` and `D3D12XboxGetCachedReadPointer`
  (`gc\reference\graphics\d3d12_x\functions\`) are inline functions in d3d12_x.h. The heap is
  write-combined memory, and the title writes it with its own code.
- `D3D12XBOX_PROCESS_DEBUG_FLAGS` (`...\enums\d3d12xbox_process_debug_flags.md`): the debug
  (validated) driver validates every parameter. A validated driver therefore needs the calls
  d3d12_x.h otherwise inlines.

What follows: the title writes descriptors in its own code, and no hook list can be proven
complete. A check of the heap against what was made stays as the safety net.

## 2. The reference (ref\lobomfz--victory-xmem)

- `crates\victory-gpu\src\device.rs`, `struct Device`: the device titles receive is laid out as
  their inlined code expects. It has `null_constant_buffer` at +0x10 and `out_of_line` at +0x18,
  and byte 0 of `out_of_line` is 1: "calls the title would otherwise inline come to the table".
  Its test asserts byte 0x18 is non-zero ("The title tests byte 0x18 before inlining a device
  call").
- `crates\victory-loader\src\descriptor_sites.rs`: the title's own writers it patches. These are
  six table-filling stores, `COPY_128` (the frame allocator's 128-byte copy) and `COPY_CALLS` (its
  memcpy calls).
- `crates\victory-gpu\src\port_descriptors.rs`: marks for those sites. `import()` hooks the
  title's `memcpy`, `memmove` and `memset`, and `faulted()` records writers that write-protected
  pages catch.
- `crates\victory-gpu\src\records.rs`, `round()`: the marks plus a rolling audit of `AUDIT` =
  8192 slots per round (`heap.audited` cursor). `descriptor.rs`, `begin_sync_heaps`: the rounds
  run on their own thread, at submissions and every 4 ms.
- `descriptor.rs`, `copy_simple`: compares first and copies only bytes that differ ("What is
  there already is never written").

## 3. The title (build 1.0.2.1, image offsets)

**Inlined device calls.** d3d12_x.h's CreateConstantBufferView and CopyDescriptorsSimple are
inlined at 11 sites. Each loads the device from the global at 0x148759d00, tests
`byte [device+0x18]`, and calls the device only when that byte is non-zero:

- CreateConstantBufferView, slot 17 (`call [vtable+0x88]`): +0x6ddf5, +0x247924f, +0x4d9f5dc,
  +0x4da8efd, +0x4e6d12d, +0x4eecd63. The inline path writes 16 bytes: the V#, with stride 16 and
  (size + 15) / 16 records. It leaves the slot's other 16 bytes as they were.
- CopyDescriptorsSimple(1, dest, src, 0), slot 24 (`call [vtable+0xc0]`): +0x4e31cea,
  +0x4fd2b7e, +0x4fd2c25, +0x4fd2c8e, +0x555eba6. The inline path is two 16-byte copies.

**Proof the list is complete.** A scan of all 348 `cmp byte [reg+0x18], 0` in the image for a
call through vtable+0x88..0xc0 within 160 bytes found these 11. The other three it found are
other objects: +0x31967f, +0x20dc097 and +0x3321930. Through the global, the title reads only the
vtable and byte +0x18: of the 85 references, 66 read the vtable, 11 test the byte, and 8 pass
the pointer on or store it.

**Our device.** `params[20]` starts at +8, so byte +0x18 is the low byte of
pOffchipTessellationBuffer, which is 0. Every one of the 11 sites therefore wrote inline. That
caused two problems:

- 4 of the copy sites needed code patches. Before those (runs 84, 85, 87), the marks missed the
  copies and the GPU hung at 106k-118k. The fifth, +0x555ebb4, was never patched: run 89 found
  582 slots it wrote without a mark.
- An inline CBV keeps the slot's words 4-7. When an earlier view left our native tag there
  (`kNativeTag`, words 4-6), the maker trusts the tag first, so the host slot gets the earlier
  view. Run 89 also counted 114,234 CBV slots read as the V# of their first 16 bytes because of
  other words after it.

**The title's own writers** (not d3d12_x.h):

- The six table-filling stores: graphics +0x4d9efd0 and compute +0x4eec8e0.
- The frame allocator's 128-byte copy at +0x4d9f25f (inline `vmovups`).
- `memcpy`: +0x5f40560 is the import thunk `jmp [0x146794358]`, VCRUNTIME140 `memcpy`, with
  19,525 callers. Binding the import covers them all, including the frame allocator's two calls
  that `kCopyCalls` patched (+0x4d9f386, +0x4d9f54c). Those call patches mark twice and are not
  needed.

**Data, not descriptors.** The frame allocator also places data in heap memory: free-list links
(+0x18849c, +0x2474afc, +0x4fb05b8), bookkeeping (+0x4e9b4e2), records of 72 bytes (+0x124a4f)
and 24 bytes (+0x3a1b9c0, +0x3a18377), matrices and instance data (+0x325bxxx) and floats
(+0x12a4c64). These are run 89's other writers of slots without a mark. A host slot made from them
is never read as a view.

**Our own writers.** `americas_rt.dll+0xcc9b1` is `write_shader_view`, 93 slots in run 89. Its
callers mark after the write (`DescriptorsWritten`), so a check that compares in between counts
the slot. That is a race of the count, not a missed writer: the mark follows and the slot is made
again.

## 4. Design

1. **The device sends the inlined calls out of line, as the reference does.** The device keeps
   byte +0x18 = 1 (`static_assert` on the offset). All 11 sites then call our slots 17 and 24,
   which already mark their slots. No code patch is needed for them, and the slot's every byte
   comes from us.
2. **CreateConstantBufferView writes the V# and zeroes words 4-7, with no native tag.** In a
   CBV range the maker reads only the V#'s address and size. A tag per CBV would cost a lock and
   a map entry each time the title makes one (frame CBVs recur at ring addresses; run 89 already
   knows 321,466 buffer views). The maker's path for title V#s already makes these: run 89 made
   1,032,382 of them.
3. **Removed, because the device or the import binding now covers them:** the four record-store
   patches (`kRecordSites`, `patch_descriptor_record_stores`, the 256-byte range stubs for them)
   and the two memcpy call patches (`kCopyCalls`, `marked_copy`).
4. **Kept:** the six table-filling stores, the 128-byte copy, and the CRT import binding.
5. **The safety net stays the once-a-second whole compare, not a rolling audit.** In run 89, the
   scans before submissions took 8,660 ms in 3,218 scans. Of that, 796 ms was comparing (151
   whole checks, about 5 ms each). The rest was making 6.48 million slots and looking up texture
   views (3,323 ms). A rolling audit would spread the same 5 ms a second over the submissions
   without lowering it, so it has no measured benefit yet. Revisit it when a frame's time is
   bounded by that spike.

## 5. Measured: run 90 (2026-12-09, same switches as run 89, to 165k)

- No device loss. The run ended itself at 165k storage requests.
- Writers of slots without a mark: the frame allocator's data writers, plus `write_shader_view`
  (21) and VCRUNTIME140's memcpy under our import wrapper (21). Both of those write before they
  mark. No d3d12_x.h site appears; run 89 had +0x555ebb9 (582) and +0x6de45 (7).
- "CBV slots read as the V# of their first 16 bytes" was 174,831 (run 89: 114,234). Its examples
  are floats (`5ac21c34 f1783527 00000000 d3c0423f ...`), the frame allocator's data in slots
  that CBV ranges name. The count does not measure stale CBVs, so it cannot show this change.
  The stale-tag case is covered by d3d12x_descriptor_sizes_and_heap_over_title_memory.
- Scans before submissions: 2,886 in 8,276 ms, 422 ms of it comparing (96 checks), 22.7 ms
  waiting for the lock. Run 89: 3,218 in 8,661 ms, 796 ms comparing, 4.4 ms waiting.
- Frames in the world: 1.4-2.5 a second (run 89: 0.5-1.4). Upkeep per submission was 19.8 ms
  (run 89: 33.5 ms), mostly because choosing uploads took 5.8 ms against 18.8 ms. That is not
  this change, so the gain is not attributed to it. The bind tables cost 72 us a bind (run 89: 65)
  and the lock wait 55 us (49).

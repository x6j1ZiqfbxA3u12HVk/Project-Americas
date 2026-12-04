# Descriptors by place: the slot map (design, 2026-12-04)

## Why
Every image and sampler lookup in a translated program hashes the descriptor's 8 (or 4) words and
probes the binding table twice (six 16-byte reads from a UAV, compares, a miss queue with an
atomic). The 2026-11-25 shortcut (9c7940b): a descriptor is a run-time value, so key views on its
contents. Measured 2026-12-04 (RGA gfx1200, today's form against variants, scratchpad
`intent_variants.py`):

| program | today | slot map + mark (chosen) | no lookup at all (bound) | contents-keyed, read-only table |
|---|---|---|---|---|
| 786280d5 | 170 KB, 192 VGPRs | 89 KB, 168 | 83 KB, 168 | 156 KB, 192 |
| ca8f80d5 | 490 KB, 126 VGPRs | 351 KB, 118 | 347 KB, 118 | 471 KB, 116 |

Knowing the numeric class and the array kind per site adds 0-9 % more; not worth a form of its own.

`am-shaders intent cache\d3d12\used.txt` (the used set, 2,100 programs): T# uses 83 % from a
table or heap root (45 % fixed place, 38 % place from scalars), 17 % through a loaded pointer;
S# 62 % constant, 37 % table; V# 79 % table or heap; per lane 0 %.

Both references bind by place: #1 (`victory-xmem`, `descriptor/host.rs`, `victory-shader/src/
resource.rs`) keeps a host heap in the title heap's order and indexes it at the title's descriptor
position; descriptors the title copies into its own memory go through a records table. #3
(`vesper`) traces descriptor provenance to heap indices or root views.

## Why a slot map and not a mirrored heap
#1 makes a host view for every title slot when it is written: on its Linux host a texture is
title memory. Here a texture is a host copy in video memory, made on first use and dropped by the
budget; views for all 1,245,184 slots of the title's heap would mean every texture the title ever
describes. So: one entry per title slot naming the views (srv, alt, uav, flags: the binding
table's entry), filled when a program first uses the slot, cleared when the texture goes.

## Programs (the slot form)
* A pre-pass (flow-insensitive, as `typed_vs`) finds the T# groups (MIMG SRSRC) and S# groups
  (SSAMP) whose every write is a scalar load covering the whole group from a base that holds a
  table or heap root's address (root types 3, 5, 6; copies and scalar arithmetic of them).
* After such a load: `am_tsl<g> = (uint(address) - heap start) >> 5` (samplers `>> 4` from the
  sampler heap's start). Heap starts come from the feedback header.
* At the site: `am_image_s(slot)`: a uniform read of the slot map (scalar cache), and the frame
  stored at the slot's mark. No miss branch: a mark on a slot whose entry is 0 is the miss. Out of
  range slots read 0 (null view) and their marks are dropped (D3D12 bounds).
* Other groups keep `am_image(words)` (the binding table).

## Runtime
* The title's shader-visible view heap and sampler heap get a slot map (16 B per view slot, 8 B
  per sampler slot) and marks (4 B per view slot), sized by the heap's count, at fixed shader heap
  slots next to the feedback view; their starts and counts in the feedback header.
* Writes: CreateShaderResourceView/UnorderedAccessView/ConstantBufferView/Sampler(X) and
  CopyDescriptors(Simple) into a shader-visible heap mark the slots dirty; at the next submission
  each dirty slot gets the binding table's entry for its words, or 0. Ordering is the title's: the
  update is queued before the lists recorded after the write.
* Marks: read back each frame; a marked slot with entry 0 is made (`add_from_descriptor` on the
  slot's words) and its entry written. Marks also feed the texture budget's last use.
* A marked slot whose words differ from those its entry was made from (a write we did not see) is
  made again and counted: the count says whether the title writes descriptors by hand.
* Texture drops clear the entries that name its views (a reverse index view -> slots).
* One shader-visible heap of each kind: another one bound while slot programs run is logged.

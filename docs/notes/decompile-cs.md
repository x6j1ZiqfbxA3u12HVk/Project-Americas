# The decompile of compute programs: correctness checks of single programs

The compute decompile's rules and classes are in docs/notes/decompile.md; this file holds checks
of single lifted compute programs against the game's code (what a run's fault pointed at).

## Run 25: e6be80d5 (container e63924b0, CS_BatchCullPreSkinnedMeshlets), 2026-12-08

The coordinator's case (main, memory-plan.md "Run 25"): run by ExecuteIndirect, page fault at heap
slot 11,671,808 (0xB21800). No `s_andn2 vcc, exec, vcc` in it. The installed
`lifted\e6be80d5....dxil` is byte-identical to a fresh lift from lift-rest 4cbbe33.

Every heap index of the PC form compared with the GDK's dump of the game's code (registers,
offsets, masks, branches). User SGPRs: s[4:5] the table holding t77's V# (+0x20), s6 / s7 / s8
the root constants the lift reads as cb0[0].y / .z / .w, s9 the heap's base, s10 the group id x.

| Lift | Game's code | |
|---|---|---|
| %14 = heap[cb0[0].y] (B, ByteAddressBuffer) | `s_lshl s0, s6, 5; s_load_dwordx4 s[56:59], s[66:67], s0` | same |
| t77 element 0 words 0, 1, 2 | `s_buffer_load_dwordx4 s[32:35]` at 0 of t77 | same |
| entry = B[w2 + groupId * 4] | `s_lshl s0, s10, 2; s_add s0, s34, s0; s_buffer_load_dword s0` | same |
| rec = w0 + (entry & 0xFFFF) * 24 | `s_and s1, s0, 0xffff; s_bfe_u32 s1, s1, 0..24; s_mul s46, s1, 24; s_add s32, s32, s46` | same |
| %32 = heap[B[rec] & 0xFFFFFF] | `s_and s1, s60, 0xffffff; s_lshl 5; s_load_dwordx4 s[52:55]` | same |
| (entry >> 16) << 4 \| 12, the umin(x & 127, tid) term, bit 1 picks the half | same instructions | same |
| B[rec + 12] (word w): bit 29 clear: x (8 or 4 by bit 28), else 12; offset + (w << 4 & 0x0ffffff0) + 32 | `v_cndmask v3, 12, s11`, `v_add3_u32 v1, v1, s70, 32` | same |
| bit 29 set: dwordx3 from heap[bits 24-25 == 0 ? .z : .w] | `s_and vcc, exec, s[0:1]; vccnz 0208; s_andn2 vcc, exec, s[10:11]; vccz 022C (s7) / s8` | same |
| bit 29 clear, bit 28 clear: dwordx2 from heap[same choice] | 0208: `s_cmp_eq s9, 0`; `vccz 0260 (s7)` / s8 | same |
| bit 29 clear, bit 28 set: dword from heap[same choice] | 0220: `vccz 02E4 (s7)` / s8 | same |

So the lift reads what the game's code reads, in every heap index. None of them is guarded: the
game trusts the record (word 0's low 24 bits) and the list entry at w2 + groupId * 4. A bad
index means bad data or more groups than the list has entries: the indirect arguments (the group
count), t77's element 0 (w0 / w2), the records in B, or cb0[0].y naming another buffer than on
the console. Out-of-range reads are no explanation by themselves: the console's `s_buffer_load`
returns 0 past the V#'s size, and the native views take the title's size (native_views.cpp,
`b.bytes`), so a read past the list's end gives 0 on both sides (then heap[record 0's index]).
Round trip: different from dword 13 of 1,152 (scheduling and registers; no result-changing
difference among the heap indices).

# The decompile of mesh programs (and the 2026-12-08 bit-identity task for PS and MS)

Status: work in progress, stopped 2026-12-08 for a PC shutdown (more RAM). Task: bit-identity
findings for the lifted PS and MS programs (coordinator task_131aa2618bde), lift-rest worktree.

## The mesh round trip (xbox-roundtrip mesh)

GDKX pages read: *Mesh Shader pipeline* (features\graphics\newfeatures\ms\ms-scarlett.md: mesh
exports, the compiler's fix-up for misaligned writes, amplification as compute), the
`SerializeGraphicsPipelineStateX` reference and `D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE`
(no MS member: PS, VS, GS, ES, HS, LS, FS). The GDK's dump says every game mesh program is hw
stage PRS (a primitive shader), pipeline NGG.

`xbox-roundtrip mesh <ms> <ps | -> <prefix> [<rs>] [--rtv ...]` makes the pipeline as D3D12 does
(a pipeline state stream: root signature, MS, PS, D3D12's default fixed-function state;
`ID3D12Device2::CreatePipelineState` on the GDK's PC-side device) and serializes it. The mesh
program comes back in the GS slot; it is written as `<prefix>.ms.bin` too. `roundtrip.py --stage
ms` sends every lifted mesh program through it without a pixel partner (as the vertex stage).
The reference (lobomfz--victory-xmem `crates\victory-shader`, `crates\victory-gpu\src\pipeline\
host.rs`) translates mesh programs to HLSL and never round-trips; nothing to compare there.

## Results so far (2026-12-08)

| Stage | Programs | Lift | Identical | Different | Compile failed |
|---|---|---|---|---|---|
| Pixel, 12-07 | 12,056 | 10,942 | 1,274 | 9,665 | 3 |
| Pixel, 12-08 (lifter aa0082e) | 12,056 | **12,056** | **1,280** (none lost) | 10,775 | 1 |
| Mesh, 12-07 | 8,765 | 6,478 (+71 pc invalid) | (no round trip) | | |
| Mesh, 12-08 (aa0082e) | 8,765 | **8,765** | 0 | 4,437 | 4,328 |

All 4,328 mesh failures are one error of the console back end: "Instruction does not dominate all
uses" at `F16toF32.trunc` values inserted into `<2 x half>` (the signature packing of fp16_pack2
outputs). The lift stores each half where its export was; the console compiler joins a packed
dword's two halves at the first store. Rule (dxil.cpp `sink_to_uses`, 12-08): a mesh block's
storeVertexOutput calls go to the block's end in their order (as the vertex rule "outputs at the
return") and are not memory writes. Checked on a sample (every 20th failure, 216, and every 40th
different program, 110; `check.py --stage ms --tool <lift-child bin>\xbox-roundtrip.exe`: the
release build's tool has no mesh mode and answers every program with its usage text): all 326
compile, first difference later in 211, earlier in none. Next: the full mesh run, then
hunks/classes for mesh.

## Batch 1 (2026-12-09): the back end's mesh epilogue and the thread index

Full mesh run on b123d4b (`am-shaders lift ms`, `roundtrip.py --stage ms --tool <lift-child
bin>\xbox-roundtrip.exe`; kept as `roundtrip-b0.tsv` / `hunks-b0.tsv`): **8,765 compile** (the
4,328 packed-half failures are gone with the output rule), 0 identical. First differences: game
`v_readfirstlane` | ours `s_bfe_u32` 5,459, `v_readfirstlane | v_mbcnt_lo` 986, ...; by hunks the
extra `v_lshlrev; ds_read_b32; s_waitcnt` of ours is in 8,733 programs.

**The epilogue** (lift.cpp `mesh_counts`, `export_`). The console compiler wraps the source's
SetMeshOutputCounts / EmitIndices in its own check: lane 0 sends the counts (M0 = prims << 12 |
verts) with 1 and 1 where a count is 0 or past the maxima; where they were bad it exports one
culled primitive (0x80000000) and an empty position; every primitive with an index at or past the
vertex count is culled (`select(i >= n, 0x80000000, i0 | i1 << 10 | i2 << 20)`), under a
`counts good` mask. The lift had written all of it into the DXIL, and the console compiler put its
check around it once more: the second time through LDS (the packed primitive written to
`tid * 4` before the request's barrier and read back after it). Now the counts' selects go back to
the source's counts, the flag is false from the request on (the registers holding it, word or
mask, are rewritten, so the exports' guards fold), the request's culled primitive is not emitted,
and a primitive's cull select goes back to its packed word, whose 10-bit fields are EmitIndices'
indices. On 000c62f8 the epilogue is then the game's instruction for instruction (registers
apart), and the LDS read and write are gone.

**The thread index** (dxil.cpp `fold_thread_fields`). The console gives a wave its index in the
group (s3 bits 24-27) and v_mbcnt the lane; the code builds the thread's index as wave * 64 +
lane, and the lift wrote that from SV_GroupIndex taken apart: `((i >> 6) & 15) << 6 + (i & 63)`.
That is i (a group has at most 1,024 threads), and DXC's program uses i: with the taken-apart form
the back end masked v0 with 0x3ff before its lane compares, the game's code compares v0 itself.
A value is followed as a field of i (shifts, low masks, add / or of fields that meet); one of all
10 bits in place is i. Every 10th mesh program (876): 585 closer, 176 further (distance 530,324
-> 524,335), first difference earlier in 22, later in 24.

**The batch's full run** (both rules; kept as `roundtrip-b1.tsv` / `hunks-b1.tsv`): 8,765
compile, still 0 identical; against hunks-b0 **7,417 closer, 1,261 further**, 87 the same,
distance 5,600,521 -> 5,341,729. Guards: PS 1,629/1,629, VS 780/780, CS 283/283. First
differences left: `v_readfirstlane | s_bfe_u32` 3,440 and `v_readfirstlane | v_mbcnt_lo` 1,267
(mostly the vector loads below: the game's first readfirstlane reads v5 earlier, ours later),
`s_mov_b32 | s_or_b32` 1,005, `v_mbcnt_hi | s_or_b32` 860.

**Open: vector loads of uniform words** (batch 2's scan: 219 programs, not the ~5,700 first
written here; that count was the `v_cmpx` class below). The game reads two words of
structured buffers (here `a[0].w[5]`, then `b[x].w[9]`) with `buffer_load_dword` + readfirstlane
where ours gets `s_buffer_load_dword`, while another word of the same buffer at the same index
(`b[x].w[1]`) is a scalar load in both. Lab (scratchpad m1.hlsl through dxc and `xbox-roundtrip
mesh`): a plain StructuredBuffer, a RWStructuredBuffer, WaveReadLaneFirst of the word, 16-bit
members (alignment) and dxc's own precompile all give scalar loads; `globallycoherent` gives the
vector loads but with `glc dlc`, which the game's do not have. The program writes no memory, so no
store makes them unsafe. Not found yet. Also not: a `uint3` member read for its `.x` (no
s_buffer_load_dwordx3; still scalar), the index through SV_GroupThreadID.y (folded early: scalar)
or `tid >> 6` (not folded: all three vector).

## Batch 2 (2026-12-09): outputs stored where they are computed

Classes over all programs (classes.tsv of the batch 1 run, by programs): the game's
`v_cmpx_gt_u32` where ours has `v_cmp_gt_u32` + `s_and_saveexec_b64` + `s_cselect_b64` (5,636
programs, two each), the game's `v_pack_b32_f16` where ours has `v_perm_b32` / `v_and_b32` /
`v_or_b32` (3,996), `s_add_i32` | `s_add_u32` (2,703).

**The output ifs** (dxil.cpp `mesh_outputs`, console form). The console compiler computes a mesh
program's outputs above its output request (`s_sendmsg MSG_GS_ALLOC_REQ`) and exports them after
it, under guards on the same counts, so the lift had `if (tid < n) x = ...; SetMeshOutputCounts;
if (tid < n) store x` (x through a phi). Lab (scratchpad lab\pa.hlsl, shapes A and B): the source's
shape A, `SetMeshOutputCounts(nv, np); if (tid < np) { compute; tris[tid] = ...; }`, compiles to
the game's `s_mov_b64 s, exec; v_cmpx_gt_u32 n, v0`; the lift's shape B to `v_cmp` +
`s_and_saveexec` and a block of its own around the packed primitive (`v_and_b32 0x3fffffff` under
`(128 < nv || 128 < np) != 1`), which the game has not. The pass takes each store block (`br c, E,
K`, E only output stores and what only they read) to the end of the earlier if on the same
condition (J, its join, read as that if's last block gives it), and the call, with the pure values
its counts need, to the end of the first such if's block. The conditions are the same modulo
WaveReadLaneFirst and operand order: the back end reads a count it cannot prove uniform with
`v_readfirstlane` and its guards compare that copy (`n' > tid`) where the source's if compares n
(`tid < n`; 00104e0e); the call gets the count without it (the back end reads it so again).

**The counts-good mask** (lift.cpp `mesh_counts`). Batch 1 rewrote the registers holding the back
end's `counts bad` flag; its negation, the exports' `counts good` mask made before the request
(`s_xor_b64 good, bad, -1`; 0024f914), stayed `icmp ne w, 1` and kept the guards' `and`. Now true.

**The halves** (`mesh_outputs` again). A 16-bit output read through J's phi was the packed dword
taken apart again (`fptrunc(f16tof32(w >> 16))`: lift_vs.cpp's halves cannot see through the phi);
with the store in the if, `w` is `f32tof16(fpext a) | f32tof16(fpext b) << 16` and the store takes
a or b. The back end joins the two halves of a packed dword at the first of their stores, so a
half whose value sink_to_uses put at the second store stopped it ("Instruction does not dominate
all uses", 94 of 259): both halves fold or neither, and sink_to_uses makes a second half's value
before the first half's store. On 00104e0e the game's 8 `v_pack_b32_f16` and 1 `v_perm_b32` are
ours too (were 0 and 9).

Sample (259 programs of the two classes): distance 92,852 -> 72,680, 246 closer, 13 further. The
further ones checked (7cdfa3bf, 02f00777, 38f00f47) have the game's structure now (38f00f47: 606
lines to the game's 603, the same v_cmpx, v_pack, v_perm and readfirstlane counts; was 643): the
hunks' alignment moves.

**`s_add_i32` against our `s_add_u32`** (lift.cpp `element_of`, shared with every stage). A
structured buffer read at `k * stride + (place in the element)` (`sb[k].a[i]`: `k * 96 + (i * 12 +
48)`, 0037331f) was one raw byte address, which the back end adds as `s_add_u32`. DXC writes
`rawBufferLoad(k, i * 12 + 48)`, and the back end makes that sum itself, as `s_add_i32`. Now
element_of also splits a sum where one side is the element times the stride (a multiply, or a
shift when the stride is a power of two). This is in the batch, and the guards pass (PS, VS, CS),
but its effect on the 2,703 programs is not measured yet: that comes from the full MS run below.

The full MS run of batch 2 is still to come (`am-shaders lift ms --raw cache\shaders\lift-ms`,
then roundtrip.py and hunks.py against hunks-b1.tsv). Never run it without `--raw`: the default
directory is `cache\shaders\lift`, the compute lift's, and on 2026-12-09 one such run wrote 8,765
MS programs there. They were removed and the CS lift.tsv was regenerated, and nothing was
installed.

## The two loss pipelines (runs 18 and 19)

Run 18: PS 106d9aaf... (marker 106080d5cbaffe03...), MS 6977166d... (40d280d59fffff03...).
Run 19: PS f8a6cb97... (2f9d80d5c56bfe03...), MS 975665c5... (cf1d80d5f155fe03..., the
`_Packed` variant; the log's "programs 2f9d80d5c56bfe03 cf1d80d5f155fe03").

- Run 18 PS: the prologue's heap arithmetic matches the console code (index = dword at
  `cb[0].y + 0, 4, ..., 32` of the raw buffer, descriptor at index x 32: `s_lshl 5` +
  `s_load_dwordx8`; samplers 75 and 82 = 0x4b0 / 16, 0x520 / 16; the stride-48 and stride-68
  reads). Round trip different from dword 7. Differences found: 10 more backward branches in ours
  (20 against 9; our DXIL has 11 loops), the game's hash constants (x 999983, + 1013904223,
  compare 2^24) where ours multiplies by 3125472906 and compares 2^24 - 1, 37 v_readfirstlane
  (values the game keeps in SGPRs). **A heap index can be undef or a large constant**:
  `%4552 = phi [%4502, ...]` where %4502 comes through phis holding undef and 407896064
  (0x18500000, a descriptor word the code writes into the same SGPRs), used as
  `if (x != 0) { if ((flags & 0x400000) == 0) sample heap[x] else unpack x as RGB }`. The lift's
  phis follow registers, not variables: if no such path reaches the sample, it is what the console
  does; if our CFG lets one reach it, the descriptor read is ~13 GB past the heap (a page fault at
  an address no allocation owns). Not decided yet.
- Run 19 PS: heap index = dword at `cb1[1].w` (s23), descriptor at x 32; guard bit
  `(x + 1) & 31` of the dword at +3600 (0xe10); then `min(uint(v * 63), 7) * 16` into the table:
  matches. Also 6 heap indices an undef reaches.
- Run 18 MS: the round trip compiles; the start matches (scheduling and registers only).
- Run 19 MS: does not compile in the console compiler (the packed-half class above), so the
  round trip cannot judge it yet. Its packed outputs are written as
  `legacyF16ToF32(word | word >> 16)` -> `fptrunc` -> `storeVertexOutput.f16` (same values).

## The PC form's count check (2026-12-13): the frame lab's losses at mesh dispatches

**What stopped.** The frame lab's losses in runs 183, 184, 186, 232-234 and 236 stopped at an
indirect mesh dispatch (DRED: ExecuteIndirect of type 10, at most 1, no count buffer, small
arguments), each time a different pipeline; in-game run 96 lost the device at one too. Run 236
(RGD crash mode): `DispatchMeshIndirectMulti` in progress, no page fault; MS 327a80d5
(MS_VS_TransformD_8f670aab_Wrapped) with PS f72880d5. Its counts are
`min(start + 2^k, limit) - start` times a grid from 7-bit fields, the limit read from a buffer
the GPU writes: a group past the limit asks for about 4 billion vertices. The console's own check
(above: 1 and 1 where a count is 0 or past the maxima, the exports under `counts good`) draws
nothing for it; the lift takes that check off (`mesh_checked`) on the understanding that the PC
compiler puts it back. The replay's start state differs from the frame's, so the lab reaches
such groups where the game rarely does.

**What the PC compiler does** (RGA 2.15, gfx1200, the installed driver's compiler; 327a80d5
and the 620 used mesh programs). Before `s_sendmsg MSG_GS_ALLOC_REQ` it handles only the zero case
(`verts * prims == 0`: M0 = 0); a count past the maxima goes into M0 as it is. The position export
is guarded by the allocated counts read back from LDS, the primitive export only by the program's
own `tid < prims`, and no primitive's indices are checked. The GDKX pages (ms-api-design,
ms-usage): the counts "must be less than or equal to" the output arrays' lengths and every write
"within the bounds declared by that call". ref\larp (lower.rs `emit_mesh_alloc`) clamps the
counts to the maxima, gives 0 and 0 for an empty or out-of-range request and guards the primitive
exports by index < count.

**First form, rejected.** The PC form kept the console's whole check. Over the 619 used programs
that compiled both ways: LDS a group 1,024 -> 3,186 bytes on average (all 619 up), VGPRs 34.6 ->
37.7 (up to +64), SGPRs 65.3 -> 70.8, code 4,971 -> 5,754 bytes. The exports' guards became
`good && tid < n`, so `mesh_outputs` no longer put the stores in the ifs that compute them.

**The form now** (dxil.cpp `mesh_count_guard`, PC form only: lift.cpp `mesh_counts` sets it with
the record's and the declared maxima). From the point where both counts are made, every read of a
count takes `bad ? 0 : count` (at most the declared maximum where the PC form declares fewer),
`bad` = either count 0 or past the record's maxima. Reads before that point keep the raw count:
it is the program's work as the console does it (0058061c reads its vertex count before its
primitive count is made). The request and every output store must come after that point. A
program that writes memory is refused: a failed group does no work but its stores on the console,
and its ifs here test the safe count. None of the 8,291 mesh programs does (no buffer or texture
stores, no atomics). So a group the console's check fails asks for nothing and stores nothing;
the compute ifs and the stores still test the same value, so `mesh_outputs` joins them as
before. The PC form also keeps the console's cull of a primitive with an index at or past the
vertex count (`export_`); the console form is as it was.

Measured (the 620 used mesh programs, RGA, old installed form against the new):

| | old | count check | first form |
|---|---|---|---|
| LDS a group (mean) | 1,024 | 1,024 (all the same) | 3,186 |
| VGPRs (mean) | 34.6 | 34.9 (at most +4) | 37.7 |
| SGPRs (mean) | 65.3 | 65.9 (at most +4) | 70.8 |
| code bytes (mean) | 4,966 | 5,129 (median +176) | 5,754 |

327a80d5's code: `v_cmp_eq 0` and `v_cmp_lt 0x80` of both counts, `v_cndmask 0`, readfirstlane,
then M0. All 8,765 mesh containers lift (8,694; the 71 below), none refused by the check, 0 loops
that can spin (`spin-loops.py`); the console forms of the 620 are byte-equal to the earlier lift.

**Installed** (2026-12-13, `am-shaders lift @<mesh containers> --install`): all 8,765, root
signatures unchanged; the old forms in `cache\shaders\lifted-before-meshguard-1213`. The 71
whose outputs pass 32 KiB: today's `lift-ms-unread.tsv` (1fc9214: a packed input pairs by its
first link id) leaves them over, and the installed forms (12-11) were lifted with the table before
it (`lift-ms-unread.old.tsv`). Lifted again with that table (`AMERICAS_LIFT_MS_UNREAD`): output
signatures equal to the installed ones in all 71, so they are installed so, with the check. The
one pair lift (858580d5 + 0e0980d5) again through `ms-pair.py`, which now uses main's release
lifter (it used the lift worker's `build\lift-child`).

**Run 237** (frame lab, the same switches as run 236, which hung at its first replay): frame 1476
captured (197 lists), then replayed 23 times (1, 1, 1, 10, 10), each done on the GPU in 217-1,320
ms. No loss, no failed pipeline. The changed mesh pipelines compiled in the game once: 32 draws
waited for theirs, 3.4 s in all.

**Run 238: one cause left.** Its sixth replay hung (0x887a0006) at an indirect mesh dispatch of
MS 5ff180d5 (MS_VS_TransformD_8f670aab, 327a80d5's family, with the check) and PS 984880d5
(PS_DeferredTextured_edc1bca3), the pipeline run 232 hung at too. Neither program has a loop or
a barrier. The counts are not the same across the group: where the record's flag (cbuffer word
>> 29) is not 0, a group's start is `base + tid / (W + 1)`, so every count read from it can
differ by lane. The hardware is asked for thread 0's (AMD's compiler sends wave 0's first lane,
as the console's back end does: `v_readfirstlane`), but each lane's stores test its own count
(`tid < n`; the console's exports test each wave's first-lane copy). A lane whose count is larger
stores past what was asked for; the primitive export has no other guard. The game's data never
makes the counts differ (its draws would hang the same way, and thousands run in every run);
the lab's replays start from buffers the last replay left.

**Thread 0's counts for every thread** (`mesh_count_guard`, after the check): `if (tid == 0)
lds = counts; barrier; counts = lds` at the point where both counts are made, and every later
read takes those. That is what the hardware is asked for, and in the game's data the same value
each lane had. ref\larp does the same where it cannot prove the counts uniform (`lds_slot`: 8
bytes of LDS and a group barrier). The barrier wants every thread through that point once: no way
from the entry to an end past it, none from it back to it (else the lift refuses; none of the
8,694 does). The broadcast is before the first compute if, so `mesh_outputs` still joins the
stores to it.

## Tools added (scripts\)

- `memgate.py`: the memory gate (while americas.exe runs, a job starts only when free physical
  memory covers its measured peak); `roundtrip.py` and `check.py` use it.
- `semantics.py --stage ps|ms`: per differing program, the result-bearing features compared
  without order and registers (heap, loop, offset, mask, memory, uniform). Pixel: 3,082 of 10,775
  "same", first category heap 2,727, loop 3,796, offset 299, mask 414, uniform 456. Noisy: the
  back end's forms differ (re-loaded descriptors, loops made divergent: the game's `s_cmp 8` loop
  became an EXEC loop in 109 programs; a `!= 0x1ffd` folded into a select in 0031262b).
- `undef-reach.py --stage ps|ms [--only list]`: where an undef (or a constant >= 2^20) of the PC
  form reaches a heap index, a buffer address, a branch or an output. Not yet run on all programs:
  next step (dxc per program; add the memory gate to it first).
- `spin-loops.py <out.tsv> <dir>...`: lifted programs with a loop that can spin forever (the
  5c6210ac hang; decompile-ps.md). Run it on a lift's --raw directory before installing.

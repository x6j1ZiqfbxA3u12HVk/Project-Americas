# HANDOFF section 4 as it stood on 2026-12-07 night

Moved out of HANDOFF.md on 2026-12-13, unchanged below. History: do not update.

## 4. State and next steps (replace this section every session)

*As of 2026-12-07 night (12-04 to 12-07: the decompile; plan agreed with the user 2026-12-04). No game
run, lab or compile is running. All verified code is committed and built (release); tests pass
(150). Installed diagnostic variants: none. No game run since 12-04: the game items below are as
they were.*

### The decompile (current work; docs/notes/decompile.md, decompile-vs.md, decompile-ps.md)
The user's direction: lift the console compiler's code back to the DXIL it came from, proven
bit-identical by the console compiler's round trip (section 2, "Decompile"). Goal: every program
identical. One batched recompile of the game's shaders only with the user's OK.

**State (full lift and round trip of every stage, 2026-12-07; none of the earlier identical lost):**

| Stage | Programs | Lift | Round trip identical | Lift time (8 threads) |
|---|---|---|---|---|
| Compute | 2,682 | 2,462 (220 refused; 12-07: constant data after the code, block re-layout, wave32 / SDWA reads, atomic tails, udiv add form) | **283** (268 at the day's start; +2 if / else ties and compute derivatives, 12-07 night; +5 bools across if joins, x*(2^c+1) and urem, SV_GroupIndex, tables; +8 empty blocks, float merges, bools at outer joins, 12-07 evening) | ~370 s |
| Vertex | 2,191 | 2,054 (136 refused, 1 pc invalid) | **780** of 2,055 (1 compile failed) | 10 s |
| Pixel | 12,056 | 10,940 (1,114 refused, 2 pc invalid) | **1,274** of 10,942 (3 compile failed) | 235 s |

The full results are in `cache\shaders\lift`, `lift-vs`, `lift-ps` (`lift.tsv`, `roundtrip.tsv`,
`classes.tsv`, `classes\*.txt`).

**12-07:** the two workers (compute and pixel, vertex) were stopped and their work merged into
main; work goes on in one session (the user: no more parallel workers). Merged: pixel's batch 3
(decompile-ps.md), the vertex batch 3 rules that kept every identical program (outputs stored at
the return; unlike constants not a vector; decompile-vs.md). The vertex worker's untested if/else
patch was finished and merged later (see "If / else" below). New in the lifter:
24-bit multiplies (`xbox.MadU24` / `MulU24` where the factors are not known to fit; no new
identical program, the first differences lie earlier) and the loop hints the PC form's lift
learned carried to the console form's (`LiftLearned`: same output, checked on all 16,929 programs
with `AMERICAS_LIFT_SEPARATE=1`; a compute lift 446 s -> 290 s). New tools (section 2): the
round-trip cache, name lists (`lift @list`), largest first, `classes.py`, `check.py`, the
progress console.

**How to work (user, 2026-12-07: faster iterations, same end result):** take a class from the
last full run's `classes.py` tables, find its rule in the lab (`hlsl-guess.py`: what DXC writes),
change the lifter, `check.py --guard <class list>` (gained / lost against the full run), batch
several classes, then one full run of the stage (cache: only changed programs compile), commit.
A long job writes to `C:\Project Americas\logs\work.log`, which the progress console follows.

**Packed halves (12-07, two batches):** DXC packs `float16_t` vector arithmetic into Xbox calls on
`{half, half}` pairs (`xbox.V_PK_ADD_F16` and friends); the console form now does the same
(`packed_halves`, `insertvalue` in our IR): 8 more compute programs identical. Second batch
(decompile.md, "Findings 2026-12-07"): a vector operation's two pairs made step by step in
component order (`Module::permute`; 18a2c386, b3edfcf7 identical); halves through an if / else
and through loops as `phi half` (loops: hint `h`, packed programs only); DXC's `dxil-gvn-hoist`
modelled (`Module::hoist_common`: what both sides of an if compute alike goes above it; not where
a side holds a loop, whose skip edge the back end split). Vertex and pixel: every identical program
kept, their DXIL unchanged. Open in the packed family: group shared `half` arrays (f1216add's
three), the scalar order in 697c20c4's four.

**If / else (12-07, decompile.md "Findings 2026-12-07"):** the back end's else flip (`s_andn2
exec, saved, exec`, LLVM's SI_ELSE) is lifted as DXC's `br c, then, else` (`Lifter::begin_else`),
no longer as a second `if (!c)`. With `s_cbranch_execz` after the flip (scalar work may stand
between: run on both paths) the region is closed, the then side's end an edge to the join;
without it (a short else) it stays open until EXEC widens. Image addresses are checked for
division steps where they are read (as many as the dimension takes). Compute: 37 more programs
lift, 5 more identical, none lost; the "fewer `s_andn2`" class (1,084 programs) is gone.
Vertex 780 / 780 and pixel 1,274 / 1,274 kept (their DXIL unchanged).

**12-07 evening and night (commits 7ed791e .. bbb25f9; decompile.md, the entries from "bools at
outer joins" on):** bools across if joins and outer joins (`kept_bools`), waterfall indices,
float merges (`retype_floats`: i32 phis of extracted floats made f32), empty blocks (SI_ELSE else
blocks kept: `keep_block`), a reduced vector compare's operands as whole vectors, and tonight:
if / else ties (`Lifter::weighted`: `br (xor m, true), on, X` where branch weights tie),
derivatives in compute (stand-ins as in pixel programs: the back end then enters whole quad mode
like the game's 12), and `try_group` refusing lanes that read each other (made e06b8767's DXIL
invalid; probably the "open dominance bug" of pixel groups). Tried, not kept: texture coordinates
y before x (lost 35), pure values stopping at the first store (lost 23).

**Compute classes (full run 12-07 night, 2,179 differ; first differing instruction, game's | ours):**
1. `v_lshrrev_b32 | v_and_b32` (267): source order of a variable's values (lab8, f42e6029); two
   rules tried (decompile.md, "Order"). `scripts\orders.py` finds single moves that fix some
   (b422d94b y before x, f88189ee address before value): source choices, no rule yet.
2. `v_writelane_b32 | s_mul_i32` (247): scalar spills to lanes in large programs (register
   pressure). Leave for later.
3. `s_mov_b32 | s_waitcnt` (149), the setreg prologue pair (135): mixed causes, symptoms.
4. `v_lshl_add_u32 | v_mov_b32` / `s_mov_b32 | v_lshl_add_u32` (70): the game loads descriptor
   table entries later (0390372e), scheduling.
5. Descriptor load order (`s_load_dwordx8 0xc0 | 0x960`, 32). Lead, not confirmed: the console
   compiler sinks a texture load into the branch that uses it unless an `s_getpc` code-table read
   (side effects) follows it in the block; in 13f8426c the game's code has the table read after
   both texture loads, our IR before (`sink_to_uses` puts the table chain first as the fadd's
   operand 0). AM_MOVE cannot test it (it moves before `optimize` / `sink_to_uses`, which place
   the block again); next: a lab switch inside `sink_to_uses`.
6. Small ones: `s_add_i32 | s_sub_i32` (7, udiv steps' register order), `s_mov s, 0x10000 |
   s_mov s, 0` (6, constant order).

**Proposal needing the user's OK:** a per-program learned-move search (orders.py's single moves
kept as per-program hints) would make the source-order class identical without a rule; it is
a lookup table, not a decompile rule, so ask first.

**Other open items:** structured and constant buffers from the heap (202 compute programs
refused; **needs the user's decision**: take the stride from the game's descriptors at bind
time, or lift the console form only); ray tracing (64); the loop layouts and the smaller refusals
listed in decompile.md; vertex: 16-bit constant buffers (~60), setup copies, `s_cmp_gt|lt` to
re-measure (decompile-vs.md); pixel: decompile-ps.md's list.

### Game runs (as of 12-04; none since)
**The user (2026-12-04): no heavy test runs while they use the PC.** Cell labs capture at
`AMERICAS_REPLAY=storage:165000` (`storage:165000/300` when a run is slow).
* **Structure builder** (ray tracing, 8e90cca).
  * Done: all-or-none, thread-counted dispatches, fenced atomics.
  * 128f80d5's step-0 spin: the root arguments were cleared when the same root signature was set
    again. Fixed, not measured.
  * With the builder on, the picture got worse. Next: #1's bounds on packed structures and its
    unpack-once rule.
  * Builder runs make the PC unusable: run them only when the user is away and agrees.
* **Texture eviction** (6c5ed3e).
  * The memory line shows drops by cause and how many came back within 60 s.
  * ~2.4 GiB of video memory is not in the ledger: find who holds it.
  * Lazy-pool tiles only grow.
* **Next for runs, in order:**
  1. A normal run with the builder off (user away): check the root-signature change and read the
     drop counts.
  2. Builder work offline.
  3. Eviction.
  4. Spiky meshes.
* **Pending user decisions:**
  * A plain `prebuild.ps1` wanted 3,444 sources (stopped before compiling anything).
  * The whole-wave form for all 11,490 programs with sections.
* **Older open items** (details in this file's git history, bda607c and before): NaNs in the light
  target, fonts and menu bands, memory steps, the GPU memory path redesign (lab prototypes only),
  motion vectors, mesh dispatches over 65,535 groups.

**Installed diagnostic variants:** none. **current-form.txt** holds 200 programs.


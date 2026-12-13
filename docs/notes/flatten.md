# Flattening control flow the PC's compiler cannot structurize (src/shader/dxil/flatten.cpp)

2026-12-11. The PC form only; the faithful lift is unchanged and stays the source.

## Why

24ea80d5 (CS_ScreenProbes_ActivateRays, container 8ae931bd53c18900a018c496d5a65df1) is, in the
console code itself, 78,806 disassembly lines with 9,997 `s_cbranch` and 1,890
`buffer_load_format_x`: the console's compiler unrolled a neighbour search into a decision tree,
one branch for each combination of bound tests and load results. The lift mirrors it: 10,922
blocks, one block joined from 1,930 edges, inside two loops (10,865 and 5,331 blocks).

AMD's D3D12 compiler (this PC; `am-shaders pso`) refused it:

| lift | bytes | result |
|---|---|---|
| faithful | 424,244 | E_OUTOFMEMORY after 550.5 s |
| every v_readfirstlane as WaveReadLaneFirst (all branches provably uniform) | 450,944 | E_OUTOFMEMORY after 874.0 s |

So branch uniformity is not the cause; the unstructured joins are. Rolling repeated steps back
into a loop does not apply: 9,108 of the 10,922 blocks' subgraphs are distinct (structural hash), and
only 11 back edges exist.

## What the references do

All four references (`ref\lobomfz--victory-xmem`, `ref\reterrydavis--revictory`,
`ref\vesper-main`, `ref\larp-main`; `crates/*-shader/src/structure.rs`) keep the control-flow
graph's shape. They only split irreducible loops. None rewrites control flow that the host
compiler cannot structurize.

## The rewrite

A level is a loop's body with its inner loops as single nodes, or the program outside every loop.
A level whose most joined node has at least `kJoinsToFlatten` incoming edges becomes one `if` per
node, nested by the level's dominator tree. The nodes are taken in reverse postorder, so every edge
goes forward. One variable `next` says which node a lane goes to:

    n0 (the header / the entry); next = where n0 went
    if (next == 1) { n1; next = ... }
    ...
    loop tail: next == continue ? back to n0 : to the exit `next` names

Each lane runs exactly the nodes it ran before, in the same order, and each node runs with the
same lanes. Before the rewrite, the values that cross blocks in such a level go through local
variables:
- Phis of its blocks, and of the blocks its loops exit to, are stored by each predecessor.
- Values used in another block are stored where they are made and loaded where they are used.
- Handles cannot be stored, so they are made again where they are used.

The PC's compiler turns the variables back into registers. Inner levels are rewritten first.

## The rule (measured)

Largest level join of every installed lift (25,310 programs, dxc -dumpbin of `cache\shaders\lifted`):
24ea80d5 has 1,942; the next is 32 (e19e80d5), then 28. Only 344 programs reach 16.
The largest on the low side compile (`am-shaders pso`): e19e80d5 (32) in 0.1 s, 0d9380d5 (28) in
1.7 s, 084980d5 (17,641 blocks, 27) in 24.8 s. `kJoinsToFlatten = 33`: above every join that is
measured to compile. Today it changes 24ea80d5 only. `AMERICAS_FLATTEN_JOINS=<n>` sets it for a lab
lift.

## Result, 24ea80d5

Both loops rewritten: 5,328 and 5,532 nodes. The lift is 1,155,608 bytes and 21,790 blocks.
`CreateComputePipelineState` S_OK in 508.7 s. GPU time per dispatch: from a run.

## Second form (2026-12-11 afternoon): nested by dominators

The first form had a flat chain, one `if` per node. In the world (run 196) it cost 52-58 ms a
dispatch, about 40% of all GPU time. Every lane passed all ~5,400 tests, and every value crossing
nodes (7,484 variables) was live at once. Now each node's `if` sits inside the region of the node
that dominates it, with its children in node order:

    n; if (next == c1) { c1 ...; if (next == g) {...} }; if (next == c2) { ... }

A lane tests only the children of the nodes it runs. A value reaches its uses as in the program,
because its uses are inside its node's region. Only the joins' phis, and the uses the new form no
longer dominates (found on the new dominator tree), go through variables: 2,238. Copying shared
subgraphs into a tree instead is no option: about 4e23 blocks for the outer loop and 6e11 for the
inner one.

Result: 855,236 bytes, 21,790 blocks; CreateComputePipelineState S_OK in 588.0 s, peak memory
10,305 MiB. Installed 14:49:19; GPU time from the next run.

RDNA4 code of the second form (RGA, gfx1201): 2,066,704 bytes of ISA (Xbox: 333,760), 256 of 256
VGPRs, 101 SGPRs, no spills, but 113,840 bytes of scratch per thread. The driver did not turn the
variables back into registers; they went to scratch. Flattening is the wrong road.

## The faithful program, and why AMD's compiler does not finish it (2026-12-11 evening)

revictory keeps the console program's control flow as it is (`structure.rs`: "the control-flow
graph keeps its shape"); its ActivateRays makes a pipeline and runs in 0.73 ms (`docs/card-time.md`).
Its emitter gives each critical edge a block of its own (`emit/lower.rs`, `exit`).

The shape AMD's structurizer meets there: one block joins 1,942 forward edges, and its one phi
takes the same value from all of them. The console compiler merged all the empty ends of the
decision tree's ifs into one block. Compiled HLSL has an end per if.

Two lab passes on the faithful lift, both measured with `am-shaders pso` and both removed again:

| lift | bytes, blocks | largest join | result |
|---|---|---|---|
| critical edges split (as revictory's emitter) | 473,832, 22,331 | 1,942 | process ended after 18.8 min, no pipeline |
| plus a join per dominator subtree (each if's own end back) | 491,260, 28,887 | 13 | E_OUTOFMEMORY after 2,718.6 s, peak 19,155 MiB |

So neither the critical edges nor the merged ends are the cause. Not branch uniformity either (see
the table at the top): in the console code the tree is almost all scalar branches (s_cbranch_scc
5,801, vccz/vccnz 4,186, execz 10; 1,989 v_readfirstlane), and in our DXIL only 14 of 10,010
conditions depend on a lane's own value through data.

This PC: 23.9 GB of memory, commit limit 44.9 GB. The compiler's need for this program is above
what this PC has; revictory's numbers are from a machine whose memory its notes do not give.

## RDNA4 code of the forms (RGA, gfx1201), 2026-12-11 evening

| form | ISA bytes | VGPRs | scratch a thread | scalar branches (scc) | lane branches (execz) |
|---|---|---|---|---|---|
| console (for scale) | 333,760 | 49 | 0 | 5,801 | 10 |
| installed (nested by dominators) | 2,066,704 | 256 | 113,840 | 35 | 13,144 |
| + every v_readfirstlane as WaveReadLaneFirst | 1,607,128 | 256 | 113,792 | 9,169 | 1,712 |
| + the variables made SSA values by the lifter (no allocas) | 1,682,836 | 256 | 115,024 | 9,144 | 1,758 |

WaveReadLaneFirst kept (lab switch `AMERICAS_FIRSTLANE=1`, lift.cpp) makes AMD's compiler see the tree's
branches as uniform, as they are on the console. But the scratch is not the variables: made SSA
values they still need it. It is the flattened form itself: a value made in one node and used in a
node it does not dominate is carried through every node between them, and thousands are live at
once. The console code keeps each value live only along its paths (49 VGPRs). The SSA variant was
taken out again (no gain).

The faithful program's shape (22,332 blocks): one outer loop holds 22,241 of them, a sampling loop
(a hash of the counter picks a candidate) that carries 5 values from one iteration to the next. Its
body is one decision tree of about 11,000 blocks, then an inner loop of about 11,000 blocks.

GPU time of the forms in the world (main worker): flat chain (run 196) 52-58 ms a dispatch; nested
by dominators (installed 14:49; runs 197, 198) 58-72 ms. revictory: 0.73 ms (the faithful shape).

## Design: 24ea80d5 in parts (proposal, 2026-12-11 evening)

Why parts: the faithful shape is the fast one (values live only along their paths: 49 VGPRs on the
console), but AMD's compiler does not finish it in one program on this PC (E_OUTOFMEMORY, 19 GB).
Flattening compiles but carries every crossing value through every node (256 VGPRs, 113 KB
scratch, 52-72 ms). Parts keep the faithful shape and give the compiler smaller programs.

The program: prologue P; outer loop L (header test `i < n`; carries i, n and 3 more values); its body
is tree T (about 11,000 blocks) then inner loop L2 with its own tree (about 11,000 blocks), then
the latch; then epilogue E (a loop over `tid + 32k <= 127` and the stores).

n is per thread: fptosi(max(saturated terms, 1 - x) * cb[31].y), and the body may set it to 0 or
another value. So no count the CPU knows bounds the iterations.

The parts, each its own compute program with the same group size and bindings plus one UAV, the
state buffer (per thread: the values live at its cut, as written by the program before it):
1. P: runs the prologue, writes the state at L's header.
2. T: one iteration's tree, from L's header to L2's preheader; a thread whose `i < n` failed does
   nothing.
3. L2 + latch: the inner loop and the latch, writes the state at L's header again.
4. E: the epilogue.
Parts 2 and 3 run once per iteration, alternating. The live values at each cut are found by the
lifter (liveness on the faithful program) and stored as dwords; their count is known when lifting.

Open, needs a decision before code:
- The repetition: the iteration count is known only on the GPU. Options: (a) ExecuteIndirect with a
  count the GPU writes (a small program takes the maximum n over the dispatch), one command
  signature with a root constant for the phase, parts 2 and 3 merged into one program that picks its
  half by that constant (then the compiler still sees both halves, but not inside one loop);
  needs UAV ordering between the commands. (b) A fixed number of rounds read from data the CPU
  has (cb[31].y and the factor's bound), with threads past their n doing nothing.
- Whether one half of the body (11,000 blocks of tree) compiles on this PC at all is not measured.
  First step: lift part 2 alone (lab) and compile it.

## Measured: the parts do not compile either (2026-12-11 night)

Lab cut (taken out again): the faithful program, WaveReadLaneFirst kept, cut at the inner loop.
Part 1 (one iteration up to the inner loop): 5,533 blocks, 37 values in, 25 out, 224,108 bytes.
Part 2 (the inner loop and the rest of the iteration): 5,339 blocks, 50 values in, 5 out, 217,592
bytes; it holds the 1,942-edge join, and all 4,929 of its branch conditions are uniform by data.

RGA, gfx1201: part 1 failed in the driver after 8 min ("failed to extract pipeline binary", with
part 2 compiling beside it); part 2 was still compiling after 60 min at 16 GB committed and was
stopped. So halving the program does not bring the compile within reach on this PC; the state a
cut would carry is small (under 60 dwords a thread), if a much finer cut is ever needed.

revictory, read again for what makes this program easy there: nothing in its code. It emits the
console's shape (structure.rs), splits critical edges (emit/lower.rs `exit`), reads every
v_readfirstlane as WaveReadLaneFirst (emit/valu.rs), and cleans up with exact passes only (dead
code, folding, reuse, branch facts, loads; victory-dxil bitcode/opt.rs). Its notes name a 9950X3D
machine (shader-status.md), and its ActivateRays time follows the data (0.12 ms alone, 0.73 ms in
the frame, 22-25 ms over the memory budget; card-time.md). The likely difference is the memory
the driver's compiler gets, not the program.

## 2026-12-11/12: faithful forms with fewer branches, no wave operations, uniform branches

Same program as the references: the BLAKE3 of our container 8ae931bd... (cache\shaders\pack) is
39f0e9aeb156a61c, revictory's ActivateRays (docs/card-time.md: RX 9070 XT, driver
32.0.32029.2010, 0.73 ms) and the one vesper limits to 512 loop iterations
(vesper-gpu shader_cache.rs OWN_LOOP_LIMITS). This PC has the same driver (RX 9060 XT), so the
difference is the DXIL. The console code itself has the two huge joins: label_50708 is the target
of 1,142 branches, label_2A068 of 1,062.

All RGA gfx1201, faithful shape (AMERICAS_FLATTEN_JOINS=4294967295), lab switches:

| form | result |
|---|---|
| uniform reads (FIRSTLANE) + no [branch] hints | 41 GB after 8 min, stopped |
| + branch facts (condbr 10,010 -> 5,727, blocks 10,923 -> 8,296) | failed in 4.5 min |
| facts + 33 dead ballots removed + no hints, no FIRSTLANE | failed in 4 min (> 15 GB) |
| that + every branch on the first lane's condition (wrong results, a probe) | failed in 7.5 min, ~24 GB |

The last one rules out divergence: with no divergent branch at all AMD's compiler still does not
finish, so it is the size and shape of the uniform graph (the 1,000-way joins inside the loop),
not structurisation of divergent regions. Branch facts and dead wave operations: correct (all of
nest40 lifts; 26 of 40 change with dead wave ops), kept as lab switches until a form compiles.

Memory, not shape, is the likely limit: with nothing compiling, Windows already has 15.8 GB of its
41.1 GB commit limit in use (24 GB RAM + the 17.5 GB page file on C:), which leaves the compiler
about 25 GB, the size at which the last three compiles ended ("failed to extract pipeline
binary"). The 64 GB page file set on F: (KINGSTON SA400 SSD, RAID bus) is in the registry
(PagingFiles, ExistingPageFiles) but Windows does not open it at boot: Win32_PageFileUsage lists
C: only, with no event saying why. Next: give the compiler more commit (a page file Windows does
open: on C:, which has 18 GB free, or F: added while running, which needs administrator rights),
then let one faithful compile run to its end and keep the pipeline.

ref\larp (the reference from 2026-12-12) on the same question: no rule for ActivateRays
(emit/by_hash: no 39f0e9aeb156a61c; shaders/replace: no replacement), so it runs larp's general
translation, which keeps the console's shape (structure.rs, as revictory's: SSA with a phi for every
live register at every join, ir.rs). Yet its docs say a pipeline worker adds about 0.5 GB while
compiling and 16 GB PCs compile the whole set (environment-variables.md LARP_PRELOAD_THREADS,
setup-and-quickstart.md). So the DXIL larp gives AMD's compiler for this program does not need
tens of GB, and ours does: the difference is in our DXIL, not in the machine. The console program
has 4,780 labels and 1,377 far jumps (s_getpc / s_setpc); our faithful form has 10,923 blocks, about
one per console block, so the lift does not duplicate code. Next: bisect our DXIL (control flow
alone, with the instructions between the branches taken out) to find what AMD's compiler spends
its memory on.

## 2026-12-12 evening: what AMD's compiler spends on, measured (main worker)

**larp proves nothing about this program.** When a compute pipeline fails, larp logs "host pipeline:
refused" and drops it (`crates/larp-gpu/src/pipeline/host.rs`, `BuildOutcome::Refused`); its
"0.5 GB a pipeline worker" is a general line of its docs. So it may never run ActivateRays on a
PC like this one, and "our DXIL is the difference" was not shown.

**Method.** The faithful lift (`AMERICAS_FLATTEN_JOINS=4294967295`, PC form) as text
(`dxc -dumpbin`), edited, and assembled again with `IDxcAssembler` (it parses LLVM text) plus
`IDxcValidator` (signs); then RGA 2.15 (`-s dx12 -c gfx1200`, the lift's `.rs`) with time and
peak private memory of `dx12_backend`. Lab scripts only (scratchpad), nothing installed.

**A family of smaller programs of the same kind:** each two-way branch inside a loop whose
successors are both in that loop's body becomes, with probability p, a jump to one of them;
unreachable blocks go, phis lose the edges that went. Same loops, same kind of tree.

| blocks | joins (edges into them) | compile | peak |
|---|---|---|---|
| 254 | 38 (94) | 1.1 s | 0.06 GB |
| 926 | 158 (600) | 15.5 s | 0.37 GB |
| 3,534 | 680 (3,099) | over 580 s, stopped | over 18 GB, rising |
| 10,923 (the program) | 2,300 (12,299) | E_OUTOFMEMORY (earlier: 19-41 GB) | |

From 926 to 3,534 blocks (3.8 times) the time grows more than 37 times and the memory more than
49 times: far faster than the square. The whole program is out of reach on any ordinary machine,
so a bigger page file is no answer.

**Probes at 926 blocks** (the same program changed one way; compile time and peak):

| probe | compile | peak |
|---|---|---|
| as it is | 15.5 s | 0.37 GB |
| no `dx.controlflow.hints` | 17.0 s | 0.43 GB |
| no loops (every back edge leaves its loop) | 12.2 s | 0.34 GB |
| one annotateHandle per resource in the entry | 14.7 s | 0.44 GB |
| the legacy multiply's zero test dropped | 14.9 s | 0.44 GB |
| **control flow only**: every instruction gone, each condition a constant-buffer load, one store a block | 17.9 s | 0.43 GB |
| control flow only, blocks in reverse postorder | 17.6 s | 0.44 GB |

So the cost is **the control-flow graph itself**: 2,300 joins taking 12,299 edges, unstructured.
Not the instructions, the values, the handles, the hints, the loops or the block order. Any form
AMD's compiler takes must be structured by us, at a size about linear in the program.

**Why the installed (flattened) form is slow.** Its RDNA4 code (RGA, `work\rt\rga24`): 56,171
`scratch_store_b32`, 50,344 `scratch_load_b32`, 13,144 `s_cbranch_execz`, 2,751
`s_and_saveexec`: every `next` test is a divergent branch, and the 2,238 values that cross nodes
(one variable each, as local memory, made SSA again by the driver) are spilled per lane. The
console runs the same paths in 49 VGPRs: its register allocation is already a valid colouring of
those values on every path.

**Flattening before SSA (a lab switch, measured and dropped).** The same rewrite on the lift's
variables before `build_ssa`, so our SSA construction places the phis in the new graph: 19,151
blocks, 46,033 phis, up to 2,170 in one block (the lift makes its variables per join and
register). RGA: 1,525 s, 16.08 GB, 116,448 bytes of scratch, 256 VGPRs. With the variables of one
console register and type merged into one (a key per register from the lift): up to 73 phis a
block, 875 s, 18.52 GB, 55,840 bytes of scratch, 256 VGPRs, 17,935 `s_cbranch_execz`. Its largest
live set by block is 302 values (117 phis, 39 handles, about 140 other values), where the faithful
form's is 158 (39 handles). Liveness computed on the flattened graph is the cause: a value made in
one node and read in a later one is live through every node between, on paths no lane takes. The
switch and the register keys were taken out again.

**Coloured variables (flatten.cpp step 1, 2026-12-12 night).** The flattened program keeps each
lane's order of blocks, so values never live at once on the program's own paths can share one
variable, as registers do. Step 1 now colours the crossing values on the original graph, before
the rewrite:
- what crosses: each phi of the flattened blocks as its incoming value (written at the end of each
  predecessor, read at the block's start, where it becomes the phi) and each value made there that
  another block reads, a phi's result too (written at the end of its block, read at the start of
  each reader);
- liveness by block over those (bit sets, to a fixed point), since a variable is only read at a
  block's start and written at its end;
- one palette per stored type (i1 as i32); lowest free colour in dominance order (a phi's incoming
  value: not the colours live into its block or out of its predecessors; a value: not those live
  out of its block); then every block's live-in and live-out sets are checked, and a clash takes a
  new colour;
- one variable (alloca) per colour.

A phi's incoming value and its result are two values. If they were one, a predecessor that also
goes elsewhere (a loop's latch going out) would overwrite the header's value before the exit reads
it: the lost copy of leaving SSA. The first version had this bug. The GPU test below gets 512 of
512 lanes wrong on it, and the fix gets 0.

24ea80d5: 7,482 crossing values in 85 variables (before: 2,238 variables, one per value). RGA
(gfx1200):

| form | compile | peak | scratch a lane | VGPRs | code |
|---|---|---|---|---|---|
| installed until now (nested by dominators, a variable per value) | 588 s (`am-shaders pso`) | 10.3 GB | 113,840 bytes | 256 | 2,066,704 bytes (gfx1201) |
| flattened before SSA, registers merged | 875 s | 18.52 GB | 55,840 bytes | 256 | |
| **coloured** | **125 s** | **6.66 GB** | **0** | **100** (103 SGPRs) | **743,572 bytes** |

The coloured code has 8,223 `s_cbranch_execz` (installed: 13,144). It has 60k vector and 79k
scalar instructions (installed: 118k and 130k) and no scratch instruction.

**The test.** `dxil_flatten_keeps_every_lanes_results` (tests/dxil_tests.cpp) checks the flatten
on 24 random programs and one hand-made one. The random programs have an outer loop holding an
inner loop, two-way branches and switches, breaks out of one loop or both, copies, and values of
each type a variable holds (i32, f32, i1, i64). The hand-made one holds the lost copy, which the
random programs did not reach. Each program is flattened at every join (`AMERICAS_FLATTEN_JOINS=2`)
and run on the GPU, unflattened, flattened and in the lift's PC form. Every lane is compared with a
CPU run: 75 programs, 50 flattened, 0 lanes wrong.

**In the game (runs 228-231, 2026-12-12 night).** The coloured 24ea80d5 is installed. The form it
replaces is kept in `cache\shaders\lifted-before-colour-1212`.
- Run 228 stopped at the start: the memory trace's known AMD stall in device creation (the title's
  watchdog after 600 s).
- Run 229 compiled the program inside the game. The driver's heaps grew to 7.4 GiB, the PC ran out
  of commit (548 MiB of RAM free) and the title crashed at frame 1521. So it is compiled before
  runs, as every lifted program is. It is now on `used.txt`, so `prebuild -What lifted-used`
  builds it: 58.9 s (the form it replaces: 588 s and 10.3 GB, or out of memory).
- Run 230 loaded it from the library (0.0 s) and reached 136,000 storage requests with no crash.
  Its memory trace has no compute scratch ring (run 225: 305 MiB).
- Run 231 (`AMERICAS_GPU_TIMING=24ea80d5`, which now also reports a named program): **0.06-0.08 ms
  a dispatch**, 12-18 dispatches every 5 s from about 104,000 requests on. The form it replaces
  took 52-75 ms a dispatch at the same rate (runs 197, 198), about 40% of all GPU time.

**Not yet compared in a frame.** A lab replay of the old form against the new one did not work out
(runs 232-235). One lab bug was found and fixed on the way: `reload` never forgot a lifted
program's pipeline (its key is `lifted <marker> <root>`), so the lab kept running the program it
had. A second `stats` in run 232 found no targets only because the device was already lost by then
(a lost device has no host textures), not a bug of its own.

A lab session also stalled the GPU sooner or later: lists stood still, then the device hung
(0x887a0006). The reports named no compute program only because lifted dispatches were never
noted (list.cpp `note_dispatched` now). DRED stopped at an indirect mesh dispatch in runs 183,
184, 186, 232, 233, 234 and 236. Two causes, both in mesh programs (decompile-ms.md, "The PC
form's count check"): a count past the maxima, which AMD's PC compiler sends to the hardware as it
is (run 237, with the check: 23 replays, no loss), and counts that differ across a group, where a
lane stored past what thread 0 asked for (run 238's sixth replay; now thread 0's counts for every
thread). Run 235 ended otherwise (0x887a0007, a reset whose DRED looked at no list): not explained
by this, open.

**Run 238, old against new.** The old form loaded from the library (it is there for the root
signature runs use, 5e237b57: `prebuild -What lifted-used` found it, 0.0 s) and ran in a replay
(279 ms in all). Its stats could not be taken: the next replay hung at a mesh dispatch (above),
before them. The new form's two stats replays differ from each other in 42 of 66 targets (the
frame's history moves each replay; largest relative change 0.375 on a 1280x720 target), so a
comparison has to beat that noise: stats new, new, old, old, new.

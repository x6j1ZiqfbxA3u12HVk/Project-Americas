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

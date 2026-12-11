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
node. The nodes are taken in reverse postorder, so every edge goes forward. One variable `next`
says which node a lane goes to:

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

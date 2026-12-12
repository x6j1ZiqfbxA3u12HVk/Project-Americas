# The decompile of the ray-tracing programs (2026-12-10)

The user (2026-12-09 evening): lift every program that is not lifted yet, ray tracing included,
with bit-identity only where it comes easily. Asked how lifted programs should reach title memory
by address, the user answered: "What would they use if they released it for PC?" That is the
host's DXR. The design of both halves is docs/notes/ray-tracing.md (runtime) and this note (lift).

## What is left

26,065 of 26,181 programs are lifted. All 116 that are not are ray tracing:

- **52 programs of the console's structure builder** (`cache\shaders\runtime\*.dxbc`,
  `rage\3rdparty\Microsoft\XboxBvhBuilder\...`): LoadTriangles, the sorts, PrefixSum*,
  ConstructBVH4, RefitBVH4, the rehydration and PT_* stages. **Not lifted.** The runtime serves
  the title's seven imports of XboxBvhBuilder.dll with host DXR builds, so these are never
  dispatched. (Facts kept for the record: their root signatures are larger than the user SGPRs,
  so s[0:1] points to a table in memory whose dword k is user data 16 + k; their containers carry
  the console front end's DXIL, triple `dxil-ms-xb2`; all 52 read and write memory by raw address
  through `xbox.global_*` intrinsics.)
- **64 trace programs** of the shader pack. They stop at `PSV0 resource kind 16` (a ray-tracing
  acceleration structure). Lifted to RayQuery, as below.

## The 64 trace programs (scan of 2026-12-10)

- **The structure's binding.** All are in a descriptor table (console root type 3, root parameter
  1, one 8-dword descriptor each), never a root SRV. All are in space 1: t353 (7 programs), t354
  (10), t355 (41), t356 (40), t357 (14), t383 (1). A program has one to three structures.
- **The walks.** 397 walks: loops (strongly connected blocks of the console code) that hold a node
  test. Each has one entry. All keep a stack in LDS (the ShortStack family of the GDK's
  XDXRStandaloneTraverse headers, rt-standalone.md). 319 walks use the 32-bit node test
  `image_bvh_intersect_ray` (two per walk: top level and bottom level); 78 use the 64-bit
  `image_bvh64_intersect_ray` (one per walk). 305 run a texture read inside the loop, probably an
  inline any-hit body (an alpha test); 92 do not. No walk stores to memory or exports.
- **After the walks.** 1,746 raw-address loads lie outside the walks, in 60 programs. Their field
  offsets are in the address arithmetic (for example `v_or_b32 v, 52, v`), not in the load's
  immediate. They are the reads of the committed hit's instance and triangle fields (ref\larp-main
  `sites.rs`: instance +48 id, +52 contribution, +112 index; triangle +48 geometry, +52/+56
  primitive).
- The headers themselves are not on this machine. The GDK pages name them, but only the GDK
  install ships them, so recognition works from the code.

## The PC form

- The kind-16 resource is declared as `RaytracingAccelerationStructure` at its register and
  space. The runtime puts the host structure's view in that table slot.
- Each walk becomes a RayQuery: TraceRayInline at the walk's entry with the ray (origin,
  direction, t max at the entry), flags, instance mask and t min that the walk's code applies. The
  values the code after the walk reads come from the query's getters. A walk with an any-hit body
  becomes a Proceed loop around the body (candidate getters in, CommitNonOpaqueTriangleHit where
  the body's decision commits).
- The console form is unchanged (it keeps the walk as the console code has it).

## How the walks are recognised (general, not a table of offsets)

ref\larp-main replaces the walks of 7 programs, each described by hand in a table of code offsets
(`sites\table.rs`), and checks the code against it. We have 64 programs and 397 walks of a few
shapes (the same header compiled), so the recognition is general:

1. **The lifter carries the walk literally**, with the node test and the loads by address as
   internal operations that only the next step reads (never emitted).
2. **An SSA pass over the lifted function** finds each loop that holds node tests. It classifies
   each value the loop leaves (the exit's phis) by its dataflow inside the loop:
   - the committed triangle's node pointer, read only as "hit or not" and as a base of field loads;
   - the committed t (t max shortened at each commit to numerator / denominator of the bottom
     test's result);
   - the barycentrics (I and J over the denominator);
   - the hit kind (0xFE / 0xFF from the denominator's sign and the instance's winding);
   - the iteration count.
   Loads by address after the loop, through a node pointer it leaves plus a constant, become the
   getters for that field. Flags, mask and t min are read from the walk's own tests: the
   instance mask test, the culling sign, the opaque test, the commit that ends the walk, and the
   t range of the triangle test.
3. **The loop is replaced**: TraceRayInline at the entry and the getters at the exit. An any-hit
   body is the pure slice inside the loop from candidate inputs to the commit decision (walks
   have no stores, so a slice is exact). It goes into a Proceed loop.
4. **Anything not classified stops the lift**, naming what it is: an unknown field, a value of the
   loop of unknown meaning, or a node pointer read otherwise. That lists every program needing
   something DXR has no getter for (a hit triangle's positions, instance user data), which the
   runtime asked about.

## What the first walk read showed (0002a729, 2026-12-10)

The lifted SSA of one walk (a ShortStack walk with the 64-bit test), read whole:

- **A state machine.** The header's phis are the walk's state; a state word (3: go on, 0: done,
  4: back to the top level, 8: instance) picks the next step. The walk leaves when it is not 3.
- **Structure layout** (as ref\larp-main `bvh.rs` and `sites.rs` give it): the header's +48 is the
  root pointer (read before the walk). A node pointer's low 3 bits are its kind (0-3 triangle k of
  a triangle node, 4/5 box, 6 instance, 7 procedural); the node is at `(pointer >> 3) << 6` past
  the structure's base. Instance +48: InstanceID | mask << 24; +52: contribution | flags << 24;
  +56: the bottom structure's root pointer; +60: its base; +64..+108: the world-to-object
  transform; +112: InstanceIndex. Triangle node +48: GeometryIndex << 8 | opaque bit; +52/+56: the
  PrimitiveIndex of triangle 0/1.
- **Flags, mask and t min are folded into compares.** The mask is `word0 >u 0x3FFFFFFF`
  (mask 0xC0); t min is `t < 0.0`; culling is the sign of `denominator x (instance flags)`;
  a commit sets the state to 0, which ends the walk (ACCEPT_FIRST_HIT_AND_END_SEARCH). The
  iteration limit of the GDK's SetMaxNumIterations shows as `count >u 65534`.
- **What the code after the walk reads** is small: 3 of the walk's 24 loop values. They are the
  committed t, the committed triangle pointer (`!= 0`: hit; `& 4`: procedural; so
  `0 / 1 / 2` is exactly CommittedStatus) and the iteration-limit flag.

Over the 57 programs that lift to the walks (243 walks): the code after a walk reads 1 to 32 of
its values. The walks' operations are few: integer and float arithmetic, min/max, fma, LDS
loads/stores/exchange (the stack), wave ballot/readlane/readfirst/all/any (the coherent
variant, 181 walks), the internal `am.rt` operations, and in the any-hit bodies heap handles, raw
buffer loads, sampleLevel, getDimensions and half conversions.

## Recognition by running the walk (the method)

Matching the folded compares by their form does not generalise: each flag, mask and variant
folds differently. Instead the pass **runs the walk's own SSA** (an interpreter over the walk's
blocks, one lane, LDS as an array) on small structures it lays out itself, and reads off what
the walk does:

- **Inputs, read from the SSA.** The ray (origin, direction, t max): the test's operands traced
  back through copies and selects to the header phis; their values on entry are the ray. The
  structure: the descriptor the walk's base comes from (`am.rt.desc`, a kind-16 resource).
  t min: the value outside the walk that the candidate t is compared with (or a constant).
- **Probes, by running it.** A structure of one instance over one triangle node, with chosen
  fields: the mask (instance mask bit k, for each k: committed or not), culling (denominator sign
  times the instance's cull-disable and counter-clockwise flags), opacity (geometry opaque bit,
  instance force-opaque / force-non-opaque: whether the body runs), accept-first-hit (two
  triangles: which t is committed), and the meaning of each value the code after the walk reads
  (a miss gives its value on entry; a hit with distinct t, I, J, denominator sign, instance and
  primitive fields shows which output holds which getter).
- **Loads after the walk** through a committed pointer: the probe knows the pointer it laid out,
  so the field is the load's address minus that node's address.
- **The any-hit body**: the single-entry single-exit part of the walk that holds the title's own
  reads (texture, buffers) and no node test or stack access. Its inputs from the walk are
  candidate values (classified by the same probes, at the body's entry), its effect the decision
  that feeds the commit. It moves into the Proceed loop unchanged.
- Whatever a probe cannot explain (an output that matches no getter, a field no getter gives, a
  walk the probe structure does not lead to a test) stops the lift and names it.

Then the walk is replaced: AllocateRayQuery / TraceRayInline before the entry, Proceed (a loop
round the body when there is one), the getters at the exit, the outputs forwarded to them.

## The sources, read whole (2026-12-10, afternoon)

**GDK** (features\graphics\newfeatures\raytracing, all nine pages):
- rt-hardware-design.md: the node test's 11 inputs (pointer, extent, origin, direction, inverse
  direction) and the 128-bit descriptor (base in 256-byte units in bits 39:0, box sorting bit 63,
  size, triangle return mode bit 120, type 8). Return mode 1, the title's: t numerator,
  denominator, I and J numerators; a hit is `t_num / t_denom < extent`. Kinds 0-3 a triangle of
  a node, 4/5 boxes, 6/7 reserved (XDXR: instance, procedural). XDXR keeps **two triangles per
  leaf** and puts its metadata in the rest of the node (the +48.. fields the walks read).
- rt-xdxr.md: XDXR's own extensions, `XDXR_GetCommitted/PendingHitTriangleVertexPositions` and
  the committed/pending leaf and instance node pointers. A walk that reads a triangle's vertices
  (+0..+44 of its node) after the walk is one of these; DXR 1.1 has no such getter (the
  coordinator's question 2: the probes' field loads will say if any program does).
- rt-standalone.md: XboxRayQuery, the iteration limit, InlineAHS / InlineIS (the bodies inside
  the walk), and that HT needs the candidate-type check in every body.
- rt-bvhbuilders.md: leaves hold up to two triangles (a "quad"), TAPU instance flags (Xbox only:
  the top levels of a bottom structure pulled into the top structure), k-DOP (build time only).
- Instance and geometry flags: D3D12's (cull disable, front counter-clockwise, force opaque /
  non-opaque; geometry opaque).

**Reference** (ref\larp-main: bvh.rs, emit\rayquery.rs, emit\intersect.rs, emit\sites.rs, the
comments of every site of emit\sites\table.rs): seven programs, 26 walks described by hand. What
they found agrees with the probes so far and adds:
- Flags met: FORCE_OPAQUE | ACCEPT_FIRST_HIT_AND_END_SEARCH (shadow rays), the same with
  CULL_BACK or CULL_FRONT, FORCE_NON_OPAQUE (gathers: the walk's opacity bits the constant 2,
  every triangle to the body), and no opacity flag with CULL_BACK (instance flags and the
  triangle's opaque bit decide, an opaque triangle commits without the body). Masks 0x40, 0x80,
  0x48, 0x58, 0xd5, 0xda, 0xff. t min 0, or a value from before the walk.
- **Bodies.** The body reads the candidate instance's +48 (ID), +52 (contribution), +60 (the
  bottom structure's base, used to address the triangle) and the triangle's +48 (geometry) and
  +52/+56 (primitive), and a title record at contribution + geometry index; it decides with a
  register that is all ones to commit; the walk then takes the candidate by a select (J). Bodies
  keep values of their own across candidates (the nearest t of rejected classes) that the code
  after the walk reads. A second body form, one block: keep the nearest front face's t, commit
  back faces (the kind from the denominator's sign XOR the instance's counter-clockwise bit).
- After a walk: the committed instance's +52, +60, +112 and the triangle's +48, +52/+56.

**What this changes in the method.** The probes must drive the body: the body's decision (the
value J's select tests) is forced to commit or to reject in a probe, and the probe of opacity is
whether the body is entered at all. The body's own state that outlives the walk is an output of
the Proceed loop (phis around it), not a getter. First measure (02ff7cf0, 18 walks): 12
commit the probe's triangle and 6 commit nothing, the same whether the body's reads give 0 or
1.0; why those 6 reject is the next thing to find (the body's decision from the record's flag
bits, or a test the probe structure does not meet).

## The fit pass (2026-12-10, worker)

`work\rt\pass.py` lifts the 64 programs with the report on all cores and tabulates each walk's
`RT fit` line or error (`walks.tsv`).

**Pass 2** (after the extent check and the `outside_reads` candidates): 56 programs reach the
walks, 242 walks; 136 fit. Errors: 74 "two values that act as ray flags", 29 "tests 0 of two
triangles", 3 "no D3D ray flags predict". Programs stopped before: 5 "s_cbranch_execnz under a
partial EXEC", 2 "s_cbranch_scc1 backwards", 1 "a walk whose node tests take no ray from its
entry".

**Candidate inputs from before the walk.** The two "flags" values of 02ff7cf0 walk 1 are `%66857`
(a phi before the walk: the title's flags word) and `%7670 = %66857 | 0x204` (`SKIP_PROCEDURAL |
ACCEPT_FIRST_HIT`), which the walk reads too. Dropping pure reads wholesale (`outside_roots` alone)
fails on `t min`: in 02ff7cf0 walk 1, `t min` is `%3872`, an `f32` `FMad` tree before the walk with
`1.0f / x` that evaluates to `NaN` when its five upstream roots default to 0, whereas `%3872` itself
is the scalar value the walk compares `t` against (and the value `TraceRayInline` must receive).
Instead (`WalkRun::outside_candidates`): keep each `outside_reads()` value that depends on at least
one title-made instruction (dropping pure functions of `am.rt.desc`, `am.rt.load`, wave operations
and `world.inputs`, which were all 1,386 "a run stopped" / "not D3D's ray flag" reports), add a
single integer title root feeding bitwise flag arithmetic (`%66857` through `%66857 | 0x204`), and
when two values act as ray flags and one is a pure function of the other (`depends_on`), keep the
root (`%66857`).

**Bodies that decide by facing (the 3 "no D3D ray flags predict" walks, 1c15e181 and 46e83e55).**
In 46e83e55 walk 3 (`FORCE_NON_OPAQUE`), the body commits front faces and rejects back faces. In
1c15e181 (`ACCEPT_FIRST_HIT_AND_END_SEARCH`, no opacity or cull flag), the body commits back-facing
non-opaque candidates without reaching the texture sample unless `INSTANCE_FLAG_TRIANGLE_CULL_DISABLE`
is set. Allowing the fitted body model to have separate `accepts_front` / `accepts_back` decisions
and requiring `o.body => Fate::AnyHit` (rather than `==`, since a body may return before reading a
resource) fits all three.

**The 29 "tests 0 of two triangles" walks (10186a17, 36eb6522, 3dda80c2, 62d2c63d, 666b0fff,
8ddb0dca, c7caa489).** All 29 use 32-bit `XDXRStandaloneTraverseHT` with a dynamic
`SetMaxNumIterations` limit from before the walk (e.g. `extract.3%926` in 36eb6522, defaulting to 0
in the probe). In 36eb6522, the two-triangle probe tested the box node `0x20100` and left in 20
steps without testing either child triangle because the inner BLAS loop has its own iteration-count
phi and `+ 1` add (`%31472 -> %21872 -> %31866 -> %31809`), which `ray_query.cpp` rejected when it
required every `+ 1` add to add directly to the outer entry phi. Recognising the full closed web of
phis and `+ 1` adds inside the walk from an entry phi that enters at 0, and recording every value in
that web in `counts`, forces the inner-loop limit compares too.

**Walks inside an outer shader loop (fe0caf5e, "no ray from its entry").** `fe0caf5e` traces inside
an outer shader loop, so Tarjan SCC over the whole function merges the outer loop and the walk into
one SCC whose entry is the outer loop header; the root-pointer load `%543` and ray setup `%537` lie
between the outer header and the walk's own header (`phi%2120`, `phi%2110`). When an SCC's single
entry is removed and every `am.rt.test*` of the SCC still lies in a cyclic sub-SCC, that entry is an
outer loop around the walk(s): peeling it yields the inner walk SCC (giving 243 walks across the 57
programs that lift to `ray_queries()`).

**Pass 3 and distinguishing commits from body state.** With those four fixes, 242 of 243 walks fit;
checking `acts_as_mask` per candidate (df39fe6e's mask `%3892` is a `select` over a buffer load
`%3869`) and testing `dyn_flags` from `c = 0` (f958d90a's flags word `%3421 = select(..., 0x20,
0xA0)` otherwise evaluates to `0xA0` at `outside = 0`) brings the fit to **243 / 243 walks, 0
errors, 0 unexplained title values**.

Inspecting the 47 `body = 0` walks in `walks.tsv` turned up two subtleties that `o.differ` alone
conflates:
1. The 24 one-block `FORCE_NON_OPAQUE` bodies (e.g. 36eb6522 walk 1, matching ref\larp-main
   `sites\table.rs` site 7) read no resource (`t.resources == 0`), keep the nearest front face's
   `t` in a state output, and commit back faces. Because `o.differ` is true on both facings,
   `o.differ` alone fits `flags = 0, body = 0`. Running the battery with two triangles (`t = 2` and
   `t = 3`) separates a commit from body state directly: a commit either ends traversal after one
   triangle (`ACCEPT_FIRST_HIT`) or shortens the second triangle test's `ray_extent` below the
   first's; `o.differ && !o.committed` (or `accepts_front != accepts_back`) proves an any-hit body
   ran even with zero resource reads.
2. Walks with no body (`!fit.body`) that commit non-opaque triangles (`accepts_front &&
   accepts_back`) had `FORCE_OPAQUE` (`0x1`) stripped by minimal-popcount tie-breaking (e.g.
   0002a729 fitted `0x14` instead of `0x15`). Where `!(dyn_pass & CULL_NON_OPAQUE)`, restoring
   `FORCE_OPAQUE` matches DXR's empty `Proceed` loop; where `dyn_pass & CULL_NON_OPAQUE` is used
   (f958d90a: `0x4 | (%3421 & 0xb3)`), `FORCE_OPAQUE` must not be added statically (it would
   override `CULL_NON_OPAQUE`), and `Proceed` commits non-opaque candidates instead.

## The replacement (2026-12-10, evening)

**Walks without a body (done; 3b6920fe, 641ecfc4 and 6247ee64 installed).**
- Before the walk: AllocateRayQuery(constant flags), then TraceRayInline with:
  - the structure's handle (the PC form's `am.rt.desc` carries it as a third operand; the
    walk's structure is the one its values from before it come from, since the node tests'
    own descriptor words are constants and the base travels in the pointers);
  - the flags (`flags | (word & pass)`), mask, t min and the ray found by the fit.
- Then a Proceed loop. It commits non-opaque triangles only where the flags may let them
  through.
- After the loop: each output's value after a commit and without one, found by probes. A select
  on CommittedStatus picks between the two:
  - committed getters (RayT, barycentrics, InstanceIndex / ID, GeometryIndex, PrimitiveIndex,
    contribution, FrontFace or the hit kind);
  - a node pointer read only as hit or not: a constant, or 0 without a hit; `& 4` compares
    agree because a triangle's pointer has bit 2 clear;
  - the iteration count: the probe's count, read only by the limit's compares;
  - its value on entry, or an input.
- The exit phis take the edge the walk leaves by on a hit and on a miss (both found by probes).
- A root pointer read from the header (+48) before the walk and tested only against 0 sees a root:
  - Console code skips the walk on an empty structure, as a miss.
  - The RayQuery misses on an empty structure by itself.
- Results agree with ref\larp-main's table for all three:
  - IrradianceCache_ShadowTrace: near walk FORCE_OPAQUE | ACCEPT_FIRST, mask 0x40; far walk adds
    CULL_FRONT on the second structure.
  - LaserLightShadowRaytracing: CULL_BACK | FORCE_OPAQUE, mask 0xd5, closest hit.

**Walks with an any-hit body (design; stateless bodies written, 2026-12-10 night).** 305 of the
397 walks. The body moves into the Proceed loop, unchanged except for its inputs:
1. *The body's blocks*:
   - The entry is the block a run visits when the candidate goes to the body (a non-opaque
     triangle, by the fit's rules) whose predecessor the same scene runs with the triangle
     opaque.
   - The body is every block reached from the entry before a block that opaque run visits too
     (where the body rejoins the walk), including branches the probe did not take.
   - Only taking the difference of the two runs' blocks is not enough: the runs also differ after
     the body (a second instance's blocks, the join's other side). That gave "two entries" and
     "two exits" on bd054a51 and 32d9d987.
   - One entry block, one exit edge back into the walk.
2. *Its inputs*: values it reads that the walk made, and its own `am.rt.load`s of the candidate's
   instance and triangle fields. Each is classified by probes taken when the body is entered:
   - candidate getters: CandidateTriangleRayT 199, CandidateTriangleBarycentrics 193,
     CandidateInstanceIndex 201, InstanceID 202, GeometryIndex 203, PrimitiveIndex 204,
     contribution 214, CandidateTriangleFrontFace 191;
   - the committed t (CommittedRayT);
   - values from before the walk;
   - the body's own state.
   Anything else stops the lift and names the value: Q2 / Q4 are answered by this, since a read
   of a triangle's vertices or of other structure memory has no getter.
3. *Its decision*: the value leaving the body that the walk's commit takes. It is found by forcing
   each value leaving the body and seeing which one flips the commit.
4. *Its state*: values leaving the body that the walk carries in its phis and the code after the
   walk reads (the nearest rejected t of some classes). These become phis of the Proceed loop:
   their value on entry, then the body's. After the loop the outputs read them.
5. *Emission*:
   - The body's blocks are moved (the walk is deleted) between the loop's candidate block
     (CandidateType triangle, the getters) and a join.
   - The join commits (CommitNonOpaqueTriangleHit) where the decision says so, then returns to
     Proceed.
   - The body's operands are rewritten in place: inputs become getters, state reads become the
     loop's phis.
   - Written (ray_query.cpp): Proceed → candidate (CandidateType == triangle) → `enter` (the
     inputs' candidate getters) → the body's blocks in place → `decide` (the body's exit edge
     retargeted) → CommitNonOpaqueTriangleHit or not → Proceed. Values from before the walk need
     nothing. After the walk's blocks are dropped, no live body instruction may read a value of
     the walk.
   - FORCE_NON_OPAQUE walks have no opaque run: there the body is told apart from the same scene
     with the triangle missed.
   - Not written yet: bodies with state (4.).
6. *What the probes need* (found on bd054a51, the distant-shadow alpha test):
   - The probes run one triangle: in the two-triangle scene a value's last value is the second
     triangle's (t + 1).
   - Body blocks the probes do not reach (their branches read the title's own data, which the
     probes leave 0) are reached by forcing the body's branches on a path to them.
   - A node word holding a getter in its low 24 bits (instance +48 ID | mask << 24, +52
     contribution | flags << 24) is that getter when the body reads it only below bit 24 (and with
     a mask, shifts on).
   - bd054a51's body: contribution + GeometryIndex index the title's material table (t340); flag
     32 selects an alpha test: InstanceID's fields index two more tables, a planar UV from the hit
     position (origin + RayT * direction), a texture sample, compared with the material's cutoff.

**Node reads after the walk (Q4).** Code after a walk can read the committed hit's nodes through
the pointers the walk leaves (bd054a51: contribution + geometry index into the material table, for
the shadow's translucency).
- Such a read is an `am.rt.load` at `((P >> 3) << 6) + base + offset`. P is a walk's pointer
  output, or phis of such outputs and 0.
- By the node's kind (the pointer's low bits on a hit) and the offset it is a committed getter:
  - instance +48 InstanceID, +52 contribution (both read only below bit 24), +112 InstanceIndex;
  - triangle +48 GeometryIndex << 8 (read only from bit 8 up), +52 (+56 for a pair's second)
    PrimitiveIndex.
- The getters are made after each walk's Proceed loop. P's phis are mirrored as phis of them: an
  edge from a walk comes from its block after the loop, 0 gives 0.
- The pointer arithmetic then dies. Any other read (a triangle's vertices, other structure memory)
  stays an `am.rt.load` and stops the lift; that is the answer to Q2 / Q4 per program.

## Completing the 57 programs reaching `ray_queries()` (2026-12-10, pass 11)

Running all 64 trace programs with replacement and DXIL validation enabled (`work\rt\pass11`) lifts
and validates 20 programs immediately (0002a729, 0b8e55dc, 232aa0c0, 3b375136, 3b6920fe, 6247ee64,
62d2c63d, 641ecfc4, 65f82768, 76647d72, 8aae05e2, 8d02ef34, a3605ad6, a902033a, bd054a51, c42f2303,
dbe233b5, e2d03525, f3985403, fe0caf5e), leaves 7 stopped earlier in `lift.cpp`, and separates the
other 37 into Q2/Q4 and six concrete gaps:

- **Q2 and Q4 (6 programs: 0683b22a, 10186a17, 32d9d987, 36eb6522, 3dda80c2, 8ddb0dca).** After the
  walks, all six read the committed triangle node at `+0, +4, +8` and `+60` (compressed quad vertex
  positions and control word, `XDXR_GetCommittedHitTriangleVertexPositions`) and the committed
  instance node at `+0..+40` (`ObjectToWorld3x4`). No other program of the 57 reads triangle
  vertices or unmapped structure fields. These six are held until the runtime's vertex-position
  buffer binding is ready.
- **Dynamic instance masks non-zero at `outside = 0` (the 24 `not D3D's ray flag 1` warnings on
  those 6 programs).** Their mask is `select(cbuf == 2, 0xC5, 0xD5)`, which evaluates to `0xD5` when
  `cbuf` defaults to 0, so the first probe hit triangles and recorded a static mask `0xD5`. Checking
  candidates at `c = 0` with `acts_as_mask(c)` even when the default run hits triangles finds
  `dyn_mask` cleanly.
- **Scratch VGPRs dead after the walks (1c15e181 and 6 programs failing "whose value on entry has
  no one source": 02ff7cf0, 22c58c77, 8dcd4849, a6a7c372, c2ba1d88, fe0ce5ea).** Clobbered
  traversal registers (box-sort words, raw `am.rt.test32` components, instance transform loads) can
  sit in phis between consecutive walks and only be read inside a later walk that is also replaced.
  Filtering outputs that only reach walks (`dead_after`) before `fit_walk` keeps them from flipping
  `o.differ` on culled triangles in 1c15e181, and forwarding them to `undef` on replacement cuts
  dangling edges from reachable phis into deleted walk blocks (which also kept pre-walk `am.rt.desc`
  instructions alive in 89333ec5, be09f61c and d11e7656).
- **Outputs read by phis below the walk's exit block (14 programs, including 46e83e55 and
  715c944b).** When a walk's single exit block has only the walk as predecessor, SSA places phis for
  its outputs (`BaryX`, `BaryY`, etc.) at a later join block rather than in `exits`. Forwarding every
  output still referenced after exit-phi rewriting (including by phis on non-walk incoming edges)
  rewrites those downstream phis and lets `remove_dead()` drop the old walk and dead body values.
- **Stateful any-hit bodies (`body_state_vars` in 46e83e55, 715c944b, etc.).** Body-carried state
  outputs whose update branch is not taken when probe buffer loads return 0 (such as 46e83e55's
  `InstanceID & 0x3FF` in block 51 and 715c944b's packed material state `%8428`) appear unchanged in
  the 6 output probes (`hit == Same`), and pure state updates at `body_exit_from` are not reached
  from `decision` alone. Discovering `StateVar`s (`sv.exit != kNone`) from `outputs` with
  `hit == Same || hit == Unknown` before slicing, and seeding every `sv.exit` into `work`, wires all
  state phis into the `Proceed` loop and rewrites their candidate inputs (forced-path probes reach
  untaken body branches).
- **`CommittedTriangleFrontFace()` inside an any-hit body (0accbcc7, 7dca0804, 8b86707e,
  e5e0cff7).** Their inline any-hit body tests `m_CommittedHitKind != 0xFE` (`XboxRayQuery`'s
  `!CommittedTriangleFrontFace()`), which is `0` before any commit, `0xFE` after a front-face
  commit, and `0xFF` after a back-face commit. Adding two two-triangle body probes in which a
  farther opaque front or back triangle (`kInstCullDisable`) commits before the nearer non-opaque
  candidate enters the body measures `{0, 0xFE, 0xFF}` directly and maps it to
  `select(CommittedStatus != 0, select(CommittedTriangleFrontFace, 0xFE, 0xFF), 0)`.
- **Boolean miss-continuation outputs (7a0f51cb, f958d90a) and duplicate structure handles
  (5f37ad2e).** An `i1` output that is constant across all hit probes and the two-triangle probe
  (`0` on hit, `1` on miss: the lane's active bit for the next cascade's ballot) has `hit = Const`.
  Structure selection keys `am.rt.desc` by its descriptor index operand rather than `annotateHandle`
  SSA value so two handle annotations of one structure (`5f37ad2e`, index 4) count as one.
- **The structure, by data flow in the runs (715c944b).** `WalkTrace::descs` used to be every
  `am.rt.desc` the runner evaluated. That includes a previous walk's structure, carried in the short
  stack's registers on entry (index 7 next to the real index 5). The runner now tracks, per value,
  the descriptor reads it is made from (through arithmetic, the selected operand, phis' taken edges
  and local slots; not through node memory). Only those reaching an executed node test's operands
  count.
- **Node kind reads (46e83e55).** `P & 7` that only addresses a pair's primitive-index word (which
  becomes the getter) is addressing, like `P >> 3`. The procedural bit `P & 4` may reach its
  compares through phis.
- **The hit record the body leaves at its exit (715c944b).** The body computes the record it
  commits: barycentrics from the raw node-test words, facing from the denominator's sign, the
  node. Code after the walk reads it. The exit-edge values now also seed the slice, as soft roots:
  mapped where they are a getter or state, otherwise left to die with the walk (the committed
  getters stand for them after it). The replacement's final check still refuses any body read of
  the walk that stays live.

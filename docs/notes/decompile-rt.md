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

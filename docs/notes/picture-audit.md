# The runtime's own faults in the picture (audit, 2026-12-10)

The user: "go through the code and check if any of your code (without the raytracing) is
fucking up something, cause the picture is really shitty". Known apart from this audit: the
indirect light and traced shadows need ray tracing (series-s-picture.md, run 97; the worker lifts
those programs). This note lists what the runtime itself does wrong, measured, with the fix or
its design.

## 1. The plane pass read a freed twin (fixed; run 108's hang)

- **What happened.** Run 108 lost the device at 197k storage requests (DXGI_ERROR_DEVICE_HUNG):
  a page fault at 0x290603642000, near none of our objects. The operation in flight was ours:
  "plane pass: depth from its twin".
- **Why.** The plane pass kept a shader view per depth twin in a map keyed by the twin's pointer,
  for good. forget_host_texture released a twin when the title released its depth texture.
  A twin made later at the freed one's address then found the old view, of freed memory.
  The view's slot also leaked.
- **Fix.** `plane_pass_forget` takes the view out of the map as its twin goes. Its slot is given
  back with the twin (`bindings_forget_host(twin, own_view)`), once no work recorded before can
  read it.
- **Run 109** (the fix): no device loss in 16 minutes, past run 108's point (350k storage
  requests).
- **The same pattern elsewhere.**
  - host_resources' rtvs/dsvs are cleaned on release.
  - The grading stand-in's views are only used under AMERICAS_GRADING=identity.
  - list.cpp `texel_view` holds a reference to its texture, so it cannot go stale. Instead it
    keeps every texture used as a texel copy's source alive for good, and refuses at 4096
    (an invented cap). Run 108 made no texel copies; it is fixed with the next change there.

## 2. Buffers in the title's GPU page heap are null (21 buffers, 169 MiB)

- **Measured (run 108's census).** Buffer views made null for want of a host buffer, by cause:

  | cause | SRV | UAV | CBV |
  |---|---|---|---|
  | past the title's addresses | 68,801 | 7,544 | 252,939 |
  | a page mapped by nothing | 84,927 | 6,535 | 198,239 |
  | committed-pool pages out of the pool's order | 218,500 | 5,244 | 2 |

  The first two are words no live buffer has: a V# past 40 bits, or over unmapped pages (stale
  descriptors). The third is real data: 21 distinct buffers, 169 MiB, e.g.:
  - 0xb15040000, 50 MiB;
  - eleven of 5,948,844 bytes;
  - one of 2,764,800 bytes.

  Shaders read zeros from them, and their UAVs' writes are lost.
- **Where they lie.** In one 1.8 GiB reservation at 0xb11300000:
  - It is backed by one allocation of 4,752 physical pages (297 MiB, flags 0x280:
    XMEM_GPU_OPTIMAL_BANDWIDTH_REQUIRED, GDK xmemallocatephysicalpages.md).
  - The title maps those pages one at a time (XMemMapPhysicalPagesScatter), first in order from
    0xb58c10000. It then remaps them as it places resources: a GPU page heap of its own, six
    times larger in addresses than in pages.
  - A buffer's pages come from the title's own free list, in any order: 1-6 breaks in 91 pages.
- **Why null.** The committed pool reaches the GPU through one window (a heap opened on the
  section's mirror view): only consecutive pool pages make one buffer view.
  - Tile mappings into an opened heap remove the device. The reference measured this
    (victory-xmem inplace.rs), and so did we (memory-plan.md, run 22).
  - The slots (place_fresh) put a fresh allocation's pages in the order of their first mapping.
    Pages the title maps again come in its own order.
- **The streamed pool already solves this:**
  - the mirror of the title's GPU addresses (reserved buffers) shows each page's tile, in any
    order;
  - the title's CPU writes reach the tiles through the watched views (watch_lazy_views);
  - the GPU's writes stay in the tiles.
- **Why these pages are in the committed pool.** 4cc3dce sent allocations without flag 0x100 there
  when the lazy pool had no GPU copies at all.
  - The other such allocation (185 MiB) holds the view heap. The GPU writes descriptors into it,
    which the native scan reads on the CPU, so it must stay CPU-coherent.
  - Whether the 297 MiB heap needs that is what run 109 measures: the mapping trace now gives the
    reservation's XMem flags, CPU protection and GPU access.
- **Run 109's answers.**
  - In the world the cause grew to 22 distinct buffers (1.2 GiB as their V#s state sizes):
    3,272,087 SRVs and 79,966 UAVs made null.
  - Both reservations let the CPU read and write: the 1.8 GiB heap has XMem flags 0x23, CPU
    protection 0x4 (PAGE_READWRITE) and GPU access 0x2000; the view heap's has 0x27, 0x4 and
    0x2000/0x1000. Nothing says the GPU's writes there are the GPU's alone, so the mirror (whose
    copies keep the GPU's writes from the CPU) is not the answer.
  - A heap over several views: OpenExistingHeapFromAddress1 refuses a range of two or three
    adjacent views of a committed section (E_INVALIDARG; one view alone opens). This was tested
    on the RX 9060 XT (scratch program, 2026-12-10). So no heap shows the title's addresses over
    out-of-order pages, and copies remain.
- **Design: gathered copies** (the reference's way, victory-xmem shadow.rs: host copies brought up
  to date from the pages the title wrote, written back after the work that wrote them).
  - **What.** A gathered range: page-aligned title addresses whose committed-pool pages are not in
    the pool's order, with one buffer of ours in video memory and the page runs it is gathered
    from. Ranges that overlap merge. Every view inside one (a run-local one too) uses its copy,
    so a UAV's writes are seen by the other views.
  - **Up to date.** Every view of its pages is write-watched (watch_view_writes). Before each
    submission that binds it, the upkeep's list copies the pages written since: by the CPU (the
    watch), by the GPU through other paths (native_title_written), all of them when it is new.
  - **Back.** After a submission that bound it as a UAV, its pages are copied back to the pool
    window at the end of that submission's work. The CPU and the textures read them once the
    fence passes, as before.
  - **Page-table changes.** The title maps pages in or out of the range: its runs are found again
    at the next use and every page copied. Write-backs are done by then: the title waits for the
    GPU before it remaps, as the console's page tables need.
  - **Cost to measure.** Bytes copied each way a submission, and the copies' video memory (bounded
    by the heap's 297 MiB of pages).
- **Runs 118-121: the streamed pool's mirror is the copy, and the design above is not needed.**
  - The streamed (lazy) pool already keeps copies of the title's pages in video memory. Its mirror
    shows each page at the title's address in any order, and the write watch keeps the CPU's
    writes in them. The GPU's writes stay in the copies, as in the reference (victory-xmem
    shadow.rs, `gpu_writes`): no write-back. Gathered copies would build a second copy system
    beside it.
  - The page heap's GPU writes: the ped vertex pools t276 and t277 (section 8) are written by the
    GPU. In run 118 (committed pool) t276's first 64 KiB held data on the CPU; in run 119 (lazy,
    no GPU entries, every view null) the same bytes were zero on the CPU.
  - Run 119 (`AMERICAS_LAZY_PAGES_MIB=297`, diagnosis) sent the allocation to the streamed pool,
    but its views became "a page mapped by nothing". The streamed pool gives GPU page-table
    entries only where the title maps pages for the GPU (map_gpu_pages, the queue's mapping),
    and the title maps the page heap with XMemMapPhysicalPagesScatter, on the CPU.
  - Run 120 adds that (title_memory `gpu_views_`, gpu_memory `on_view`): lazy pages of such an
    allocation get entries wherever the title maps them. Its loss was the ray-tracing program
    (section 4), not this.
- **The rule (to build once run 121 shows the shards gone).** What tells the page heap from the
  view heap, both 0x280:
  - The view heap (185 MiB) is mapped at once, in order, into a reservation of exactly its size
    (0x26ce0000, XMem flags 0x27: below 4 GiB). The slots follow its order, so the pool window
    shows it whole. The native scan reads the GPU's descriptors there on the CPU, so it must stay
    in the committed pool.
  - The page heap (297 MiB) is allocated at boot and first mapped during the world load, a page a
    call, into a reservation six times its size (0xb11300000, 1.8 GiB). A reservation larger than
    the allocation is where the title places resources by mapping its pages anywhere: no slot
    order can follow it.
  - So the choice is made at an allocation's first mapping, when every page is still fresh (no
    view, no contents): mapped into a reservation larger than itself, the allocation is shown to
    the GPU through the mirror. No flag of the GDK says this (XMem bit 2 is only "below 4 GiB",
    console_flags.h); it is the allocation's own layout.
  - How: the lazy pool's section (reserved, committed per page as it is touched) gets a page for
    every committed-pool page too. An allocation chosen so is backed by those pages instead of
    the committed section's: same page numbers for the title, the lazy pool's codes for the GPU
    (`gpu_view` entries). Its committed slots stay unused. They cost commit charge only, never
    RAM, being untouched pages of a section.
- **Measured and built (runs 122-124, 2026-12-10).**
  - With the 297 MiB allocation in the streamed pool (the diagnosis switch, run 123), the user saw
    the peds whole: no shards.
  - Built as the rule above: title_memory `mirrored_`, decided in `place_fresh` at the first
    mapping. A mirrored committed page `i` is the lazy section's page `i` (the lazy section is now
    the whole pool long, reserved), its slot `capacity_ + i - lazy_pages_`, slot kind 2. The
    switch and `gpu_views_` are gone. Test: `memory_gpu_pool_pages_in_a_larger_reservation_are_mirrored`.
  - The title makes only four physical-page allocations (run 123's log): 220 MiB 0x180, 297 MiB
    0x280, 185 MiB 0x280 and 3.9 GiB 0x380. The rule mirrors only the 297 MiB one; the 185 MiB
    view heap's reservation is its own size.
  - The smear and white haze that remain are section 4's (the GI programs still unlifted), not
    this. Run 124, without the switch, shows them the same.

## 3. Video memory is full, and much of it holds textures twice

- **Run 107:**
  - 13.9 of 14.5 GiB in use;
  - 30,830 textures dropped for the budget, 3,941 not made, 6,000 asked for again within a
    second.
- **Run 108 at its loss:** 14.1 of 14.5 GiB; 13,000 textures not made so far.
- **Texture memory (run 107):** 6.5 GiB on the card for 4.9 GiB of title memory. 5.2 GiB is
  textures over memory another texture covers:
  - inside a larger one: 34,983 (3.2 GiB);
  - partly over one: 16,304 (1.5 GiB);
  - the same range in another format: 2,592.

  Each is a texture of its own, filled from the same bytes.
- **Picture.** What is dropped or not made reads as missing or blurred (lower levels only)
  textures.
- **Next.** A census of how the inner ones lie in their outer one: at a level's start, at an
  array slice's, or elsewhere. Those at a level or slice can be views of the outer texture (an SRV
  with MostDetailedMip / FirstArraySlice) where the layout and format family agree, so the copy
  goes away. Read first how the reference keys textures over shared memory (victory-xmem
  resource.rs `alias_of`, `placed_inside_target`: it diagnoses these and does not share them).

- **And memory.** Run 109 ended at 16 minutes: process commit reached the room Windows had at
  the start (30.4 GiB), our commit check refused the title a page, and the title wrote to it
  (crash at +0x3d1e6a0). Video memory made 16.4 GiB of the 25.6 GiB committed (the card 15.2 GiB
  of a 14.4 GiB budget); RAM free 242 MiB. In the last 10 s the driver's part of video memory
  grew from 0.6 to 2.5 GiB (two private allocations of about 1 GiB). Texture copies of the same
  bytes are the largest thing in video memory we can remove.

## 4. The ray-traced lighting does not run (the main fault; the lift worker's)

**Run 111.** 17,417 dispatches were skipped in about 1,100 world frames (about 16 a frame). All
were of the 12 programs with no lifted form. Every one of them is ray tracing, refused by the
lifter at `PSV0 resource kind 16` (the acceleration structure):

- the GI: `CS_ScreenProbes_TraceRays_*`, `CS_IrradianceCache_ShadowTrace_*`,
  `CS_IrradianceCache_GatherVBuffer_*`, `CS_Primary_GatherVBuffer_*`, `CS_GatherAlphaVBuffer_*`,
  `CS_RaytraceVBuffer_*`;
- the shadows: `CS_RaytraceShadows_Mixed`, `CS_LaserLightShadowRaytracing`, four
  `CS_RTDistantShadowTrace*`.

The title runs them with its ray-tracing settings off (`rt_*_shadows=0`). They are not those
effects; they are the console's lighting.

What this does to the picture: their outputs are never written. The title's temporal passes still
read them and blend them into their history. Those textures lie in transient memory that other
passes of the frame use too, so what is read is another pass's leftovers. That is the repeating
patterns the user saw, the smear that builds up and fades slowly, and the white haze.

When it got worse: up to run 97 the leftovers were mostly zeros (a dark interior). Since the
shared texture memory (tile pool, memory reuse), they are other passes' data.

**The A/B.** Run 111 showed every structure view as the empty top level (`AMERICAS_RT_VIEWS=empty`,
a diagnosis switch in ray_tracing.cpp). Its frames are as washed out as run 104's and run 110's.
That fits: no program that reads the structures runs yet.

**Fix: lift them.** That is the lift worker's part (decompile-rt.md on lift-rest; message of
2026-12-10, 11:00). All 243 walks are recognised and fitted, but the RayQuery emission is not built
yet. The order:
1. the three shadow traces without an any-hit body (3b6920fe, 641ecfc4, 6247ee64), in a few hours;
2. the seven with any-hit bodies, later today or tonight;
3. fb8e97e0 and ee98fc5f, which the lifter still refuses (a backward `s_cbranch_scc1`).

The runtime half is built and has run since run 105: host DXR structures, their views, the
builder's imports.

## 5. The rasterizer state was not the title's (fixed, run 111)

Every pipeline was made with `CULL_NONE`, no depth bias and depth clip on. The console packet
holds the registers ahead of the render-state group (victory-xmem `header` agrees):

- PA_CL_CLIP_CNTL at base - 0x1C;
- PA_SU_SC_MODE_CNTL at base - 0x18;
- the polygon offset's clamp, scale and offset at base - 0xC, -8 and -4.

A census of 40,000 of the run's pipelines:

- culling: back 16,230, none 19,994, front 93;
- polygon offset on: about 1,850 (0.003 / 29.0 / 0, and 0 / 16.0 / 1.0 among them: AMD's scale is
  D3D12's slope × 16, the offset is in depth units);
- depth clip off: 1,263 (the shadow casters' pancaking);
- no wireframe, no depth bounds.

The fix: `pipeline.cpp` `rasterizer_of` gives D3D12 the title's cull mode, winding, bias (D16S8's
offset scaled to the host's D24) and depth clip. Derived pipelines (`create_derived_pipeline`
type 1) take the title's D3D12 description whole.

Effect: shadow maps get their bias (no acne) and pancaking; back faces are culled as on the
console. Run 111 logged no combination D3D12 cannot express.

**Color writes with the color block off (fixed for run 113).** CB_COLOR_CONTROL lies at
base - 0x3C (victory-xmem `header::CB_COLOR_CONTROL`, 0x7C).

In the same census:
- MODE normal: 34,518 (0xcc0010 and 0xcc0011);
- MODE 0, CB_DISABLE: 1,802 (0xcc0000), 1,333 of them with CB_TARGET_MASK 0xffffffff.

On the console those pipelines write no color. Here the mask alone was applied, so a depth-only
pass drew whatever its pixel program exports into the targets bound. `apply_target_mask` now
gives every target a write mask of 0 when the mode is 0. victory-xmem refuses every mode but
normal.

## 6. Occlusion queries were never counted (fixed, run 112)

Every occlusion query answered 1,048,576 samples (binary: visible): `collect_writes` wrote a fixed
value. The world frame has 38 Begin/End pairs and one resolve. Whatever the title hides by
query was never hidden (in RAGE, light coronas and the sun's glare use them).

Sources:
- GDK: query types 0 OCCLUSION and 1 BINARY_OCCLUSION; heap types 0 and 9 OCCLUSION_NO_SYNC
  (d3d12_xs.h). OCCLUSION_NO_SYNC only drops the sync between end and resolve.
- ref\larp-main `crates/larp-gpu/src/query.rs`: host queries in segments, one active at a time.

The design (list.cpp, `QuerySegments`, `QueryStep`):
- **Answers.** An occlusion heap (device.cpp) keeps an answer for each query.
- **Segments.** At each title Begin and End, the host query counting now ends. While title
  queries are open on the list, a new one begins. A host list closing (at a wait, Close, or
  submission) ends the segment; the next part's host list begins another.
- **Chunks.** Host queries come in chunks of 256 with a mapped read-back buffer. They are resolved
  as the host list closes and held by its allocator and by the steps that read them.
- **Steps.** The recording keeps steps by command index: begun (the answer is 0), counted (the
  segment's count is added to every query open during it) and resolved (the answers are stored,
  binary as 0 or 1). `collect_writes` places each step among the part's value writes, so the
  steps land on the value writer's thread in GPU order.
- **Census.** `frame N: occlusion queries: begun, counted in segments (most open at once),
  resolved (with samples)`.

**Run 112 (11:03, the only change).** By frame 1800:
- 8,952 queries begun, counted in 17,633 segments;
- at most 2 open at once: the title nests them;
- 661,740 answers resolved, 3,193 of them with samples.

So nearly every query the title asks is hidden, and every one used to answer "visible". The white
haze is gone (frame 2000 against run 111's): the yard, the tower and the buildings show sharp
through the cell's window. The user: "now it works waaay better". Left in that frame: the dark
interior (section 4), magenta and purple patches on the ground outside, and an orange smear in the
foreground at the left.

## 7. Checked, not at fault

- The 433k failed "cube" asks are float constants read as a T#'s type bits: null, as the
  console's.
- The detiler (run 95) and channel selects (runs 96-97): right in the pictures.
- Levels on demand: 30,067 textures made from a held level, 10.3 GiB not made. That is streaming,
  not a fault.
- Textures the GPU writes, read in another format at the same address: one texture or a castable
  view (texture_make.cpp). Textures placed inside a GPU-written one (22 kinds logged in run 107:
  640x360 at offsets in 1280x720 targets, 256x64 inside 80x46x68) read title memory, which the
  GPU never wrote. The title reuses that memory for other targets later; whether these reads matter
  is open.

- The presenter's planes: premultiplied alpha (GDK hardware-overlays.md), drawn ONE /
  INV_SRC_ALPHA, plane 0 then plane 1 over black, as the GDK describes.
- Depth: reads go to the depth texture, writes to its twin; copies run on the host GPU in the
  list's order.
- Barriers: the title's become a global UAV barrier, and textures are transitioned at use.

## 8. Shards: characters and close objects drawn as huge triangles (run 115's lab)

Run 114's pictures showed Lu at the window as orange shards. The frame lab (run 115,
storage 163,000, frame 2567: a cutscene close-up, 204 lists, 3,887 draws and dispatches) found:

- **The G-buffer is full of them.** Albedo (1280x720 f29) is skin-coloured triangles across the
  screen; the motion vectors (f34) read means of -744 pixels, peaks 4,960.
- **The draws that make them** (lab `count`, every console pipeline's draw, 1,002, counted in 16
  groups by the last digit of the pipeline's blocks hash, since a count logs 400 lines):
  - the ped draws, PS_DeferredPedTexturedNC / MS_VS_PedTransformPreSkinD (blocks
    45c273241431b3f1): 272 triangles in, 10 rasterized, 114,981 pixels: 11,500 pixels a
    triangle;
  - MS_VS_Transform_eb34a03f with PS_AlphaPrepass and PS_Textured_Eight (blocks
    c255d92bf2627ec6, 2a988a387a8bca1b): 504 in, 64 rasterized, 330,623 pixels.
  Garbage vertex positions: most triangles leave the screen or face away, the rest span it.
- **What they read.** The lifted ped mesh program (c4f080d5) reads its vertices through bound
  tables: raw buffers t276 and t277, structured buffers of strides 68 and 48. It reads one typed
  buffer from the heap, in a branch. A raw view off 16 bytes, or a structured one off its stride,
  is made on a shadow (native_views.cpp `Native::Shadow`: an aligned copy).
- **Shadows went stale inside a list.** A shadow was copied in a list at its first bind, and copied
  again only after the list's own memory copies (`native_title_written`). A dispatch writing the
  same bytes later in the list (skinning, the GPU-driven passes' instance data) was not seen: the
  draws after it read the bytes from before. Run 114 copied shadows 56,651 times in lists.

The fix (run 116): the GDK's barrier contract. A title barrier (Barrier, ResourceBarrier) or
pipeline sync makes every earlier write seen by later reads; at each, the list's shadows go stale
(`native_shadows_stale`: an epoch per list), and each is copied again at its next bind. This
covers every writer the runtime cannot see: dispatches and draws, UAVs bound or taken from the
heap (one of 400 sampled lifted programs, PS_TexturedDeferred_62941270, writes a heap UAV). The
census adds "N of them again after a barrier in the same list".

Still open, both measured by sampling the lifted programs:
- **Shadows read through the heap.** 98 of 400 lifted programs read buffers from the heap
  (SM 6.6 indexing), not by a table: no bind names their slots, so their shadows are copied only
  before submissions, when the title's bytes' checksum changed. The CPU's checksum does not
  follow the GPU's writes, nor their order.
- **Typed reads of the title's own V#s.** The lifter reads `buffer_load_format` (indexed) as a
  TypedBuffer by element (lift.cpp `mubuf`). A V# the title wrote itself is made by its stride
  (structured) or as raw, its format field not read (native_views.cpp `make_slot`): a typed load
  through a structured descriptor.

Run 115 ended at 13 minutes in the lab: the title wrote through a null pointer at
game+0x23cf683 while its render thread stood still.

Runs 116-118 (the barrier fix in; the user: "only civilians are wrong"):
- **Still shards, and they differ per replay.** Run 117's lab (frame 1846, Lu at the window)
  replayed the same frame twice: 31% of the final pixels differ, the albedo 13.7%, the other
  G-buffer layers about 12.7%. Lu's spikes change shape each time.
- **Not a race inside a list.** With `AMERICAS_DISPATCH_BARRIERS=1` (a barrier after every
  dispatch) the shards and the differences stay.
- **The ped draws vary, the others do not.** `count c4f080d5618dff03` twice: draws 2-8 are equal
  each time; draw 0 (Lu, 272 triangles) rasterized 163 triangles and 260,442 pixels once, 44 and
  219,410 the other time. The positions change, not the meshlet count.
- **Skipping the other programs.** Skipping MS_VS_Transform_eb34a03f removes the window's outdoor
  view, not the shards. Skipping c4f080d5 removes some of them; other ped programs draw the rest.
- **The ped vertex pool is a null view.** Run 118's `AMERICAS_DESCRIBE_DRAWS=c4f080d5618dff03`
  and lab `snapshots`:
  - t277, the raw pool at 0xb15040000 (52,428,800 bytes), is "host: none (a null view)". It is
    section 2's 50 MiB buffer, out of the committed pool's order.
  - t276 (0xb18240000, 26 MiB, starting where t277 ends) is reachable.
  - In every ped instance snapshotted (8, 9, 10), the t8 word at byte 84 selects t277
    (0x41041342, 0x4100662c, 0x41016be9: bits 24-25 = 1, bit 30 set).
  - b500 word 0 is 0x0, so bit 28 is clear: the heap typed-meshlet branch is unused, and the
    typed-read item above is not the cause here.
- **Not explained yet.** A null pool reads zeros, which would collapse a ped to a point rather
  than spike it. So the shards also read something reachable that varies: likely data the GPU
  writes into the same page heap (skinning output, secondary motion), whose UAV writes are lost
  when their views are null too.

Run 119 measures section 2's question directly: `AMERICAS_LAZY_PAGES_MIB=297` (diagnosis,
title_memory.cpp) sends the 297 MiB page heap to the streamed pool, whose mirror shows every page
at its own address. If the shards go and the frame replays the same, the null page-heap views are
the cause; the CPU-coherence cost (the GPU's writes stay in the copies) is measured in the same
run.

Run 118 lost the device 3 minutes in (frame about 2583): a page fault at 0x3f800000 (1.0f as an
address) in an ExecuteIndirect of CS_IrradianceCache_ShadowTrace_WithFar (686180d54d11ff03).
Before it: "a heap of lazy-pool tiles in video memory not made" and 16 ExecuteIndirects with no
argument buffer. Not yet looked at.

## 9. The haze: typed buffers read through raw views (2026-12-13, run 240's lab)

Run 240's picture is washed out. The 1x1 exposure target (f2) reads 0.0028 / -8.45 / -7.49.
(Corrected by run 241: that is not over-exposure. Run 241, with the fix below, reads 0.0035 /
-8.16 / -8.16, an ordinary multiplier for physically based light levels: it darkens. The haze is
lighter in run 241 but still there, and its cause is not the exposure.) The whole exposure chain
runs through typed buffers (PSV0 of the installed lifted programs):
- ComputeSceneHistogramCS (cd7d80d5bae3): `buffer_atomic_add` into u17, a RWBuffer;
- ComputeAverageLuminanceFromHistogramCS (c89b80d5ba35): `buffer_load_format_x` from u17,
  `buffer_store_format_xyzw` into u20;
- PS_CalculateExposure (3bb580d5): u8, a RWBuffer.

The item left open in section 8 is the cause. A V# the title writes itself was made as a raw view
(stride 0) or a structured one; its format (word 3 bits 12-18, RDNA 2's unified buffer format) was
never read. A typed load through such a view reads zeros on AMD, and a typed store writes nothing.
The title's V#s look like D3D12X's own (run 240's sample `0x31016fac` in word 3: selects X Y Z W,
format 22 = 32_FLOAT, out-of-bounds mode 3), so a buffer the title reads raw and one it reads
typed carry the same kind of words: only the program says which.

**The fix (built 2026-12-13, not yet run).**
- `mark_ranges` (root_signature.cpp, formerly `mark_structures`) marks each register a lifted
  program declares SRVTyped or UAVTyped of kind TypedBuffer in its range's `typed` list. These are
  marks, not split ranges, so a VS and PS pair whose ranges are the same still merges; a merge
  unions them, and the host root signature's key includes them.
- Their slots are made as two new make types, kRangeTypedSrv and kRangeTypedUav
  (`range_make_type(r, j)`).
- `make_title_typed` (native_views.cpp) makes a typed view in the V#'s own format:
  - **format:** `title_buffer_format`, all 78 unified formats to DXGI. The scaled formats, the
    11_11_10 and 10_10_10_2 orders, and snorm/sint 2_10_10_10 have no DXGI format: those slots
    are made null and counted.
  - **size:** elements are the V#'s records with a stride, bytes without one.
  - **selects:** an SRV's component mapping. A UAV has no mapping, so non-identity selects on a
    UAV are counted.
  - **alignment:** an offset off the element is placed (`host_aligned_buffer_at`) or shadowed,
    as structured views are.
- R32G32B32 has no typed UAV, so those slots are made null and counted.
- Views of ours read typed while raw or structured are counted ("made as it was").
- On AMD the view's format does the conversion and the handle's declared type (the lift declares
  F32) only names the 32 bits, as on the console. The UAV path's R32_FLOAT as R32_UINT, kept for
  atomics, moves the same bits.

**Reach.** 5,919 of the 25,317 installed lifted programs declare typed buffers (5,301 typed SRVs,
2,147 typed UAVs). Every one of them that reads a title-written V# read zeros until now.

**What the next run counts** (frame summary's native line):
- typed views made from the title's V#s, the first 6 logged with their format and stride;
- V#s whose stride is not the format's element: the console steps by the stride, a D3D12 typed
  view by the element; the stride-0 case reads element 0 at every index on the console;
- formats with no DXGI typed format;
- non-identity selects on UAVs;
- raw or structured views of ours read typed;
- words that are no buffer.

**Not covered.** Typed buffers a program reads through the heap (SM 6.6 indexing: the ped mesh
program's typed-meshlet branch, section 8) are in no range: their slots are made as the scan
decides (SRV). That needs the lift to say which heap reads are typed.

**Run 241's census.**
- 6 distinct raw or structured views of ours were read typed (12,874 slot makes).
- A probe on this card (scratch typedprobe, 2026-12-13; dword k holds k + 0.5) shows what a
  typed read gets through each view:

| view in a `Buffer<float4>` slot | element i reads |
|---|---|
| R32_FLOAT | (i + 0.5, 0, 0, 1) |
| raw | (0.5, 0.5, 0.5, 0.5) at every i: stride 0 |
| structured, stride 4 / 16 | the dword at i x stride, in all four channels |

  The V# our views encode for the console (views.cpp: 32_FLOAT, stride 0 raw, else the stride)
  reads the same X on the console. Only Y-W differ (the console gives 0, 0, 1). So these slots
  stay as made. A typed R32 view would step by 4 bytes, where the console steps by the stride.
- 935 typed views were made from title V#s (format 22 → R32_FLOAT, stride 0).
- 417 slots were made null for format 0. Their words are floats (constants among the
  descriptors), not V#s.

**The console's strided typed views.** The GDK's D3D12_BUFFER_SRV_FLAGS / _UAV_FLAGS pages have
a third flag, D3D12XBOX_BUFFER_*_FLAG_STRIDED_TYPED (2): a typed view of a known format whose
elements are StructureByteStride apart. The page also says "NumElements becomes offset in bytes".
- The views made this as a structured view. A typed read then got 32 bits at the stride: wrong
  for every format that is not 32-bit.
- Now (`write_buffer_view`, the one place all three view calls encode buffers):
  - a stride equal to the format's element (or 0) is a typed view in the format;
  - another stride has no D3D12 form and stays a view of the stride.
- Each new format and stride is logged with FirstElement, NumElements and the buffer's size, to
  see whether the title uses the flag and which field the page means.
- ref\larp has no handling of the flag.

## 10. The black squares are hair tiles missing (run 237's picture)

(Superseded by run 241's lab: the blocks are 8x8 tiles of the lit picture, section 11. The hair
chain below was read, not measured.)

Run 237's shot (`logs\lab\run237.bmp`, Lucia's back): the dark mass below her neck is her hair,
with lighter blocks across it, and a ladder of dark stripes along her right shoulder. The blocks
are tiles of the tiled hair pass that are missing or wrong, not black pixels. The tiled hair chain:
1. CS_VisHair (18af80d5 / 0e6380d5): a 64-bit atomic max into u10, a Tex2D.
2. CS_HairTileReset (01ad80d5): structured u24.
3. CS_HairTileClassify (f24180d5): t237 and the lists in u24. Its lifted DXIL was checked against
   the console code.
4. CS_HairTileArgSetup (7e9380d58959): t238 into u25, raw.
5. VS_TiledHairBlur (9d1080d5 / 0ce080d5): t16 and t239, structured.
6. PS_HairCopy (793580d5): t234.

None of them reads a typed buffer. UAV clears are not involved either: the title made no
ClearUnorderedAccessView call in run 240 (0 done, 0 skipped), even though list.cpp `clear_uav`
does skip texture clears.

Next: a lab capture in a scene with hair. Then `count 9d1080d5` and `count 793580d5` (the tile
draws' vertex and pixel counts per class), and stats of the hair targets after each pass
(`upto`).

## 11. The blocks: compute lanes in another order than the console's (run 241's lab, fixed)

**What run 241 showed.** Frame 2046 (Jason seated, dusk). The shot has bright orange 8 px blocks
along his jumpsuit's legs and rims on his arms.
- The G-buffer targets (05 f29, 06-08 f28) are clean. The blocks first appear in the lit HDR
  target (21, 1280x720 f10, #9498).
- Edges in that target sit on multiples of 8 px: summed gradients at x mod 8 = 0 are 2.3 times
  the mean, the other phases 0.75-0.86.
- The tiled lighting is not the grid:
  - VS_TiledLighting (7c7580d5) draws 128 px tiles, 60 a draw, each with 180 vertex runs.
  - Its tiles test class bits (t85, t86) and the tile's sun amount (t87: mode 1 > 0, mode 2 == 0).
  - The class depth (0x37800080 steps) selects the pixels.
- The lighting pixel programs take the sun's visibility from a screen mask: t71, squared, with
  the 16 px tile flags of t380 (bit 14: filter with the neighbours by depth). The sun's term is
  made only where that mask is above 0.
- That mask comes from:
  - CS_GenerateShadowMasks_Checkerboard_NoHair (163680d5): numthreads(4, 8), wave32, one 8x8
    screen tile a group, whole-quad mode, 7 quad reads, 17 lane reads, 13 ballots;
  - then CS_DenoiseShadowMaskLDSPacked (be0880d5): 8x8, LDS, quad reads.

**The cause, measured on this PC.** A console wave holds a group's threads in rows: lane
= x + X y. A quad is four lanes of a row; the code (s_wqm, v0 and v1 read directly) shows no
remap. The GDK says the same: Xfest 2022 GR06 sends developers who want 2x2 compute quads to
remap the thread index themselves. D3D12 makes a 2D group's quads 2x2, and AMD's driver places
its lanes so, even without quad reads. A probe of one group (scratch quadprobe, this session) gives:

| numthreads | lanes of threads 0-7 | QuadReadAcrossY of (0,0) | WaveReadLaneAt(5) |
|---|---|---|---|
| 4 x 8 | 0 1 4 5 2 3 6 7 | (0,1) | thread (3,0) |
| 32 x 1, x = i % 4, y = i / 4 | 0-7 | (2,0), the console's | thread (1,1), the console's |

So every lifted compute program with a group more than one row deep reads the wrong lanes:
- across Y and the diagonal read another thread;
- lane reads, lane indices, ballot bits, prefixes and first lanes name other threads;
- a compute program's derivatives and implicit-LOD samples come from other neighbours.

In the shadow mask that is the checkerboard's fill and the scalarised loops; in the depth
pyramids, mip chains and min/max dilates it is the 2x2 reductions.

**The fix (lift.cpp, 2026-12-13).**
- In the PC form, a compute program of more than one row whose finished code has any wave or quad
  operation, a derivative, or an implicit-LOD sample is lifted again: `kLinearLanesHint`.
- The group is declared as one row of X·Y·Z threads. x, y and z are made from the flat index, and
  SV_DispatchThreadID is made as group id times size plus that.
- A one-row group with quads needs a multiple of 4 threads; the one 9x9 program
  (CS_SurfacePrimitivesOptimized: a first-lane read and WaveActiveAnyTrue) keeps its shape.
- The console form is unchanged.
- The runtime takes a compute pipeline's group size from the console program
  (COMPUTE_NUM_THREAD in the deserialized packet at +12 and +16, or the container's program
  record), not the DXIL. Dispatches counted in threads keep the console's grid.

Test `dxil_one_row_group_keeps_the_consoles_lanes`: one row gives 0 of 160 values unlike the
console's; the 4 x 8 group gives 112.

**Reach.**
- 869 installed lifted compute programs are more than one row deep. 341 are now one row and
  installed (`cache\shaders\lifted-before-lanes-1213` keeps the old files).
- 155 of those 341 are in runs' used set, among them:
  - the depth pyramids (InitDepthPyramid3x3, DepthPyramid4);
  - the mip chains (Texture2DMipmap2/3/4);
  - MinMaxDilate 1x1/3x3/5x5, ComputeMinMax, DOF2TileClassificationDownsample8x8;
  - both shadow-mask programs, the shadow denoise;
  - TemporalResolve2 FrameStatistics.
- The other 518 lift to the same bytes as before. 10 differ by unrelated lifter changes and were
  left as they were.

**Next run:** the blocks and the sun's shadow edges on the legs; the depth pyramid's users
(occlusion: objects popping); mip chains (blurred or wrong distant textures).

## 12. The squares: the hair blur's vertex count, a ballot counted by one lane (run 242, fixed)

**Run 242** (lab at storage:115000, frame 1731, the "nine months ago" cutscene card; `resume 315`
to frame 2046, Jason at the cell's window at dusk). Frame 2046 is a different moment than in
run 241, where the cutscene was still playing.
- The lit target (22, #5b48) has no 8 px grid: phases 0.92-1.10 in x and y.
- 16x16 squares remain at the hair's edge (neck, shoulders):
  - flat colour where the hair elsewhere has its dither;
  - aligned on 16 px (x 336-352, y 384-400);
  - already in the G-buffer targets (03 f29, 05, 06, 08 f28), so written before the lighting.

**The lane fix (section 11) on the same frame.** An A/B in the lab:
- the old 4x8 / 8x8 forms of the shadow mask and its denoise reloaded, a dump, the new ones, a dump;
- the lit targets differ in 0.58% of pixels by more than 16 (mostly the hair);
- two replays with the same programs differ in 0.24%;
- barriers after every dispatch (`set AMERICAS_DISPATCH_BARRIERS=1`): 0.48%, the squares still
  there and moving between replays.

So this frame's squares were neither the shadow mask's lanes nor a missing compute barrier. The
section 11 fix stays: it is the console's semantics, measured on the probe.

**The chain.** VS_TiledHairBlur (9d1080d5) with PS_HairCopy (793580d5) is one indirect draw.
- Its vertex program draws one 16x16 tile per 6 vertices, at t239[vertex / 6] (x | y << 16).
- CS_ResetBlurArgs (5bd680d5) sets the draw's arguments to (0, 1, 0, 0).
- CS_GenBlurArgs (fa1e80d5, 8x8, one thread a tile of t236 ≥ 0.5) appends each blurred tile:
  `count = WaveActiveCountBits(b)`; `if (WaveIsFirstLane()) old = InterlockedAdd(args.vertices,
  count * 6)`; each lane with b writes its tile at `ReadFirstLane(old) / 6 + WavePrefixCountBits(b)`.
- The console code (`am-shaders disasm d2abf928992f4275`):
  - makes the ballot once at the full EXEC (`v_cmp_le_f32` 0.5, `s_and_b64 s0, vcc, exec`);
  - narrows EXEC to the first lane (`v_cmpx_eq_i32` lane, ff1);
  - counts the scalar mask there: `s_bcnt1_i32_b64 s0, s0`, `v_mul_u32_u24` 6.
- The lift made the count where the console reads it, inside `if (WaveIsFirstLane())`. There
  WaveActiveCountBits sees one lane: each wave added at most one tile's 6 vertices while all its
  tiles were written.
- `count` in the lab: the draw ran 60 vertex runs and 20 primitives, so 10 of the tiles were
  blurred. Waves' bases overlapped, so which tiles were drawn changed with the waves' order:
  squares that move between replays.

**The fix (lift.cpp, `over_mask_lanes`).** A mask register now keeps the DXIL block it was made
in (`S::blk`: `set_mask`; a join's or loop header's new mask, that block). Every wave operation
on a mask's bit is made at the end of that block, over the lanes that ran there:
- the ballot read as data;
- `s_bcnt1` (count);
- `v_mbcnt` (prefix count);
- the VCC branches' any-true.

The block must dominate the reading block; else (or not known) the operation is made where it
is read, as before. It moves only where fewer lanes run than where the mask was made: a region
split at or after the mask's block is still open, or its skip edge waits at a join ahead
(`region_since`). After the join the same lanes run again, so the operation stays where the
console reads it. Without that test 585 programs changed (53 used), mostly reductions moved over
joins with the same lanes, which is equivalent and only churn. Both forms are lifted so.
GenBlurArgs' PC form now counts before the branch. A prefix count (`mbcnt`) is not shared
between its two halves: each carries its own division tag (24c3f871, 9dcc2d66 refused without
that).

**What it changed (measured).** Every compute program was lifted again (2673 lifted; 9 refused, as
before: ray queries, `s_cbranch_execnz` under a partial EXEC). The pixel, vertex and mesh programs
lifted again are the 5985 installed ones whose SFI0 asks for wave operations: only those can
change. A program that differs from its installed form was lifted once more with the lifter before
the fix, so that the fix's own changes stand apart from earlier lifter changes (736 compute and 4023
graphics programs differ only by those, and stay as installed):
- 55 compute programs (21 in the used set), among them GenBlurArgs;
- 1 pixel program (246b80d5).

Most are counts of EXEC (`waveAllOp(135, true)`): the console saves EXEC at the start and counts it
inside a branch, and the lift counted the branch's lanes (701980d5, 246b80d5, a07780d5). The 56
were installed; their old files are in cache\shaders\lifted-before-masks-1213. Prebuilt
(`-What lifted-used`) with 0 failed.

**Run 243 (the lab, measured).** Run 243c's lab was captured at storage:178000 (frame 2452: Lucia
in the yard at dusk). Both forms of GenBlurArgs ran on the same frame (`reload fa1e80d5`, two
frames, `count 9d1080d5`):

| GenBlurArgs | VS runs | primitives | tiles blurred |
|---|---|---|---|
| before | 66 | 22 | 11 |
| fixed | 3600 (3660, 4932 on other replays) | 1200 | 600 |

The hair is now blurred along its whole edge.

**Squares that remain.** Two other kinds of squares are in the same shots with the hair blur
skipped (`set AMERICAS_SKIP_DRAWS=9d1080d5`), so they come from other passes:
- Bright orange chips on the shoulder's sunlit edge. They are 16 px blocks cut by the silhouette.
  The G-buffer targets are clean; the chips first appear in the lit target (22, f10, #07e0):
  sun on whole 16 px tiles of a shadowed shoulder. The sun term's 16 px tile flags (t380, see
  section 11) are the first suspect. Run 242's shot has the same chips.
- Light blocks at the hair's top-left, in the upscaler's 1920x1080 target (37).

An `upto` bisect on the chip (region 592,527-610,544 of target 22) read 0 for every prefix short
of the whole frame (38465 commands). The one command left out at 38464 is the frame's last, a
`dispatch(1,1,1)` (blocks f3fd9827722854fd), which cannot draw 16 px sun tiles. More likely the
lighting writes the title memory under #07e0 through other host textures of it (the run counts
34157 textures describing memory another one describes), and #07e0 is brought up to date only
later, so no prefix shows the writes in it. To check before the next bisect: which textures the
lighting binds over #07e0's memory, and whether `upto` must bring them together before its stats.

**Run 243 itself ended at the memory limit.** Its lab `resume` crashed at frame ~1706 (game+0x465a75
reading a reserved page of a mapped view, as run 216). The run's cap is what Windows had free to
commit at its start: 24.4 GiB, against 26.6 GiB for run 242. Process commit was 19.0 GiB, of it
video memory about 11 GiB (WDDM charges the evictable allocations to commit), and title pages
4.6 GiB. This PC's commit limit is 37.8 GiB, and with no game running about 11.6 GiB of it is
committed. The page file settings name F:\pagefile.sys at a fixed 64 GiB, but F: has 57 GiB free
and the file does not exist; only C:'s (14 GiB, C: has 10 GiB free) is in use.

**The lab's dump crashed in run 243b** (americas_rt dump_frame_targets): the 16-bit depth targets
(format 55) were read 4 bytes a texel, past the end of their copy on the last rows. Run 242's
depth means were two texels read as RGBA8. A texel's size now comes from the copy's footprint (the
resource's row over its width), and a view's format is decoded only where its texel is that size;
D16 and R16_UNORM are read as depth.

## 13. The squares in the lit image: live frames only (runs 244-248)

**Where they are.** The live frame's lit image #4bd4 (1280x720, f10, at 0x9d9b40000) has the
squares. In one of them they are white 16 px blocks that form a "2" glyph, and a black block of
about 128x128 at the bottom right, all on the 16 px grid. The upscaler's draw (CreatePipelineState
VS 3332268145b6, PS a1888654bdb0) only carries them over: a textured quad that samples t255
(#4bd4) into the 1920x1080 target.

**Lab replays of the same frame do not show them.** Exposure, history and motion vectors are not
the live frame's in a replay, so whatever is wrong only live disappears there. Run 244's first
"replay with squares" was the live frame: its shot was taken before any replay. So the lab now
keeps the live frame (replay.cpp):
- `logs\lab\dump-live`: every target of the frame as it ran, written at capture before any
  replay;
- `logs\lab\commands.txt`: the frame's commands in the GPU's order (list.cpp
  `write_frame_commands`):
  - targets bound, pipelines (compute ones with their program);
  - draws, dispatches, ExecuteIndirect with their arguments;
  - clears, copies, waits, writes, barriers and syncs;
- `texture <address>`: a title texture is added to the dumps, and kept over `resume` captures;
- `upto <k> <texts>` saves its pictures in `lab\upto-<k>`; `count` takes texts separated by commas.

**Ruled out (measured in the labs).**
- *The cutscene's tile blur pass.* It has five steps:
  1. a classification draw (80x45, 16ff80d5/b2bd80d5);
  2. CS_ResetBlurArgs (5bd680d5);
  3. CS_GenBlurArgs (fa1e80d5, 10x6 groups);
  4. the blur, an indirect draw (1f2f80d5/0ce080d5) into #5dbc;
  5. the composite, an indirect draw (9d1080d5/793580d5) of #5dbc into the upscaled target.

  The title has a barrier between every step. The tiles it blurs match the classification:
  769 of 777 composited tiles in the live frame, and the counts agree within each replay (936,
  777). The zero tests read what they should: #5dbc 19.2% covered, #30e8 unchanged at 97.3%.
- *The tiled lighting's geometry.* List 131 writes #4bd4 by ExecuteIndirect draws of 630380d5
  and the class pixel programs (arguments at 0x1b481d60c00 +0x0-0x580; VS 7c7580d5, 47fc80d5,
  40b080d5). All 180 draws have the same geometry: 180 vertex runs, 120 primitives. Which
  pixels each class lights comes from stencil and depth: 790,711 pixel runs for 921,600 pixels.
- *The classification.* e73780d5 (80x45 groups, 16 px tiles, a max in LDS) is lifted with
  WaveSize 64 and its barrier. a53080d5 reduces it 10x6.

**Suspects: per-tile inputs of the lighting that hold old tiles in live frames.**
- t71, the 16 px sun shadow mask. In run 248's frame it is at 0xb25d60000. The shadow compute
  163680d5 and its denoise be0880d5 make it: the denoise writes 0xb475e0000 and 0xb471e0000 in
  turn.
- t380, the tile flags: a typed buffer view (format 42) at 0xa0631fe00, 58,368 bytes.

A tile left from an earlier camera cut would look like this. Next: `texture b25d60000` and
`resume 1` in a lab, so that dump-live holds the live mask beside #4bd4's squares.

## 14. The squares: T#s of the GPU's transient textures read from title memory (2026-12-14)

**The user's lead.** The game computes the pixels, then puts them in the wrong place within the
squares. Not the pixels' layout: the squares are whole 16 px tiles of the lit image whose per-tile
input is not what the GPU drew this frame.

**What the logs show.**
- Run 248's lab descriptions (`logs\describe\630380d51a67ff03-0\tables.txt`) decode the lighting's
  t71 T# (`00d6250b 000010c0 3fc1b380 ac0fb091`): a 1280x720 8_UNORM texture at 0xb25d60000. Its
  type is 2D, its swizzle mode 27.
- The shadow-mask passes write other memory: 163680d5 and be0880d5 write 2048x1824 R8_UINT
  textures at 0xb471e0000 and 0xb475e0000 (u43, u44). The 1280x720 R8 mask the lighting reads is
  drawn by list 110 into a 1280x720 R8_UNORM target (#f140 in run 247b's commands:
  ClearRenderTargetView, then an ExecuteIndirect of af0a80d5/cb5880d5 with the depth). In runs
  245 and 247b, 163680d5 did not run at all.
- Run 259 logged nine kinds of "a texture from title memory over GPU texture". All of them lie
  inside the memory of a 1024x1024 R32G8X24 depth texture (#7890, at 0xb591b0000), where the
  title also places UAV textures:
  - 1280x720 R8_UNORM at 0xb595c0000 and 0xb5959c000;
  - 1280x720 RGBA16F, 640x360 R32F, and a 64x64x64 RGBA16F volume at 0xb595c0000 and
    0xb5962c000;
  - a 1280x720 depth target at 0xb595c0000 ("our T# of a depth plane's view ... whose target's
    view went").

  This is the title's frame graph: a frame's transient textures placed over each other's memory.
  Only 10 of its resources were released in the whole run, so the placed resources persist, and
  the bytes at an address belong to whichever texture drew last.

**The cause.** A T# is bound once, when first made, and kept by its words.
- texture_make binds the GPU's own texture only if it has a host texture at that moment. A host
  texture is made when the GPU first draws into or binds the target (or by the size-at-address
  lookup, if the title's resource of that size is already placed).
- A T# made before then is made from title memory and stays so. The GPU never writes title memory,
  so it reads zeros, or whatever the memory held before.
- `host_texture_at` took the first host texture at the address, whatever its shape. With several
  aliased targets at one address, a T# of the R8 mask could be compared with the depth target or
  the RGBA16F one, and fall back to title memory.

The lighting samples its sun mask only in the tiles t380 marks as mixed. A mask read from title
memory therefore shows as whole 16 px tiles: black where the memory holds zeros, white or shaped
(the "2") where it holds earlier bytes.

**What the reference does.** In `ref\larp` (resource.rs `TARGETS_AT`, `alias_of`, texture.rs
`alias`), the title's GPU-written textures are kept in a table by address, the latest made there.
A view the title placed in their memory is matched to them at each use, by the same size, levels,
layers and texel width.

**The fix (host_resources.cpp, texture_make.cpp).**
- `host_texture_at(address, desc, like)` takes the host texture at the address shaped like the T#
  (`gpu_texture_serves`: the same size, dimension and format, or texels of one width; one sample;
  colour). The latest made wins a tie. Without `like`, the latest made (larp's `TARGETS_AT`).
- Test `d3d12x_gpu_texture_serves_by_shape`.
- Tried and removed: dropping, at each frame's end, the copies from title memory at the address of
  a GPU texture just given its host texture. In run 260 it never fired: the size-at-address lookup
  before the make (`gpu_texture_at_sized`) already gives the GPU's texture its host texture when a
  T# comes first.
- The "texture from title memory over GPU texture" line now gives the T#'s words.

**Run 260 (run-1214-0220-run260-gpu-texture-aliases).**
- Run 259's nine kinds inside the depth texture #7890 are gone: those T#s now bind the GPU's
  textures. Three other kinds came: two 256x64 R16G16 T#s inside an 80x46x68 volume (at +0x4c700
  and +0x4da00), and a 128x128 R9G9B9E5 volume T# of depth 1254 at 0xa17417000 over the GPU's
  128x128x8 R32_UINT volume.
- That volume T# (our own words: image format 256 + 67) cost the run its frame rate. It was made
  from title memory, 78.5 MiB, and detiled on the CPU (thick 3D) every frame, because writes
  anywhere in its 78.5 MiB marked it changed. From ~113k requests the run fell from 4-5 frames a
  second (runs 258 and 259: 3-5) to 1. A depth of 1254 slices of 64 KiB is no texture the title
  made. Larp notes that the title rewrites texture SRVs' level ranges itself
  (`desc_rewrite_texture_srv_mip_range`), and that a volume's depth sits in the half-word such a
  rewrite shifts. Next: the line's words tell which field holds 1253.
- The squares remain (script-3 at 178k: the sunlit blocks on Lucia's shoulder, 16 px tiles of the
  1280x720 lit image). So the T#s inside #7890 were not their cause.

## 15. The squares are tiles the live lighting leaves undrawn (runs 261-262, 2026-12-14)

**Run 261's lab (run-1214-0234-run261-lab-squares; frames 1534, 1536, 1538 live and replayed).**
- Frame 1534: squares already in the G-buffer. 16 px tiles of dithered dark hair-like pixels on a
  bald head (albedo f29, f28; the class plane f118 green), the depth clean. The hair's R32G32_UINT
  visibility target holds noise over the whole head.
- Frame 1536: black rectangles on the skirt in the lit image only; the G-buffer clean. Its replay
  has no blocks on the skirt, but unresolved dithered hair on Lucia, smooth in the live frame.
- Frame 1538 (a camera cut), live against its replay, target by target:
  - G-buffer, depth, the class plane f118 and the masks differ in at most 1.2% of their texels;
  - the lit target #0284 (f10) in 52.6%, the lighting's R32_UINT target #5900 (f42) in 61%, and
    everything after them.

  The live lit target holds, below row ~512 and in rectangles, the earlier camera's view (a white
  building with a flag); the replay holds the prison yard. The lighting does not clear its
  target, so the live tile draws left those tiles unwritten.
- `set AMERICAS_DISPATCH_BARRIERS=1` and `resume 1`: frame 1538 again with the black lower part
  and rectangles. Missing barriers between dispatches are not the cause.
- Saved: `logs\lab\r261-dump-live-1534`, `-1536`, `-1538`, `r261-commands-1534/1536/1538.txt`,
  `dump-1` (1538's replay).

**Ruled out.**
- Target copies: none made.
- Lists' waits let go: none.
- Waits forced at a present (run 262, run-1214-0248-run262-forced-waits, a counter in
  `run_held_queues_for_present`): one in the whole run, at its end.
- Two host targets of one shape at an address: only the R16 shadow atlases alias.
- The lighting's 10x6 class textures (t85-t87, at 0xb47d60000, 0xb47d50000, 0xb47d40000): host
  textures the GPU writes (a53080d5, a max of 8x8 tiles of e73780d5's 80x45 classes), not title
  memory.

**What the lighting reads that the targets do not show.** List 137: 180 ExecuteIndirect draws of
at most one DrawInstanced each, two pixel programs per record. 90 records of 16 bytes at
0x0-0x590 of the buffer object 0x16802ea8f00, which the GPU writes. The vertex program 7c7580d5
(words 03fe3564417dfff7, two other vertex programs 47fc80d5 and 40b080d5) places one quad per
instance. The stencil (the class plane) picks the pixels. A tile list or record one frame old
would draw last frame's tiles of each class: the tiles whose class is new this frame stay
unwritten. At a camera cut that is most of the picture, as in 1538. The hair's tile pipeline
(list 77: 01ad80d5, f24180d5, 7e9380d5, then the ExecuteIndirect resolves with arguments at
0x16802ea7740) would show the same thing in the G-buffer: hair resolved in last frame's tiles, as
in 1534.

Run 262's pictures (script-1..3, frames 1840, 1904, 1960) still have the blocks.

## 16. The squares: targets read through the heaps while still in their draw states (runs 263-265, fixed)

**Run 263's lab (run-1214-0622-run263-lab-lighting-inputs).**
- Frame 1600: the live lit image has pink checker blocks and black blocks on the shoulders. The
  first replay has other squares, replays 2 and 3 none (they differ only where the hair moved).
  - The lighting draw's buffer inputs (GPU snapshots, `AMERICAS_DESCRIBE_DRAWS`, live instance 144
    against replay 146) are equal except t23 (73 bytes), t55 (24) and the b5 shadow (4).
- Frame 1602: hair tile blocks live and in both replays, other ones each time. Between the
  replays, depth (f20) and the hair's visibility target (f17) differ only along strand edges, the
  albedo (f29) in whole 8-16 px blocks: what the hair's tile computes write, not what they read.
- Frame 1604, a camera cut: the live lit image holds the old view in blocks, replays 2 and 4 the
  prison yard. Replays pick the same tiles (class 630380d5: 152 primitives rasterized, 76 tiles).
  The 10x6 class textures at the frame's end are equal live and replayed.
- Saved: `logs\describe\r263-live-143/144`, `logs\lab\r263-dump-live-1602`, `-1604`,
  `r263-commands-1602/1604.txt`.

**Run 264's lab (run-1214-0640-run264-lab-count-live).** The lab's new `count-live <texts> [n]`
arms the counts over the title's own frames. Frame 2111, the lighting's three vertex programs: 180
draws, 170 without samples, live and replayed alike, but the tiles drawn differ by class (primitives
rasterized, live against replay): 374f80d5 96/84, 31dd80d5 92/96, 37e180d5 8/12, b3aa80d5 16/20,
375280d5 20/24, eb1b80d5 12/16. Live frames draw other tiles than their own replays: the
classification reads something other than what its replay reads. Saved: `r264-dump-live-2111`,
`r264-commands-2111.txt`. That frame's albedo (f29) also has a face of random-coloured 4x4 blocks.

**The cause.** In our host lists a render target or depth stays in RENDER_TARGET or DEPTH_WRITE
from its bind or clear until the next OMSetRenderTargets or the list's close. Lifted programs reach
textures through the heaps, where the list assumes COMMON, and the title's barriers became one UAV
barrier. D3D12 makes a target's writes visible to shaders only by a transition. On AMD a clear is
a fast clear (metadata) until a transition resolves it, and draws stay compressed. So a compute
that reads a target after the title's barrier read its memory as the frame before left it. In
frame 1604, 14 lists clear a target and run a compute before any rebind. Among them is list 80:
the 80x45 R8_UINT hair tile mask, cleared, then read by the 8 class computes. Replays come out
clean because the memory there holds this frame's own results from the live frame.

**The fix (list.cpp).** At each of the title's barriers and pipeline syncs, every texture the list
moved out of COMMON returns to it (`states_to_common`, the list's close too). The bound targets
return to their states before the next draw (`restate_targets`, from the targets `kSetRenderTargets`
bound).
- ref\larp (`crates/larp-gpu/src/barriers.rs`) passes the title's barrier groups themselves, with
  their layouts.
- Ours moves every texture the list left out of COMMON, named in the barrier or not.

**Run 265 (run-1214-0648-run265-barrier-states; captures at 130k, 150k, 165k, 178k storage).**
- No squares in any capture, the hair resolved (Lucia's at full size, two views).
- The restaurant (150k) has whole faces where run 264 had the checkered one. Not proven the same
  cause; watched for.
- Frames a second in the world (the 5-second lines): 4-5, the longest frame 575-1037 ms, as run
  262 (3-5, 517-1355 ms). The game is CPU-bound, so the extra transitions cost nothing measurable.

## 17. Faces of coloured blocks (runs 264-276)

**What is seen.** In some runs one person's face carries scattered blocks of saturated colour:
the waitress in the restaurant (runs 264, 266, 267, 269, 272) or an inmate in the yard (270).
In other runs the same faces are whole (265, 271). Seen at 3840x2160 (run 272, 170k), the
patches follow the face's texture mapping: slanted with the surface, stretched along the neck, all
of one size in texture space. They are single blocks of a block-compressed texture with random
endpoints, among correct blocks. Replays of a frame keep them, so the texture's contents are wrong,
not the draw.

**Where (lab bisects of the albedo, f29).**
- Run 267 frame 1683: command 11367, a mesh draw of the skin (mesh program 40d280d59fffff03,
  pixel program 106080d5cbaffe03, container 106d9aaf...), its fifth instance.
- Run 269 frame 1814: command 11377, the first instance. The skin's tables are the same for every
  draw. A person's textures come from the 39.8 MB descriptor heap by indices in a constant buffer
  (`logs\describe\40d280d59fffff03@1-1`).
- The pixel program samples with plain `image_sample` and samplers it builds from constants
  (trilinear, MIN_LOD 0, MAX_LOD 12): nothing in it clamps a texture's mips.

**Ruled out.**
- Stale copies of title memory. The lab's `reupload` changed nothing in the face's region:
  - run 269: 38,233 textures (4.3 GiB) uploaded again, means 0.578/0.360/0.380 before and
    0.581/0.363/0.383 after;
  - run 270: every lazy-pool page too (61,686), means 0.331/0.290/0.257 both times.
- Our BCPack decoder: `AMERICAS_BCPACK_CHECK=1` decodes every stream again with the GDK's
  `BCPack.dll` (`BCPackDecompress`) and compares. In run 271 all 5,994 streams were identical,
  none failed (BC1 5,305, BC3 2, BC5 116, BC6 6, BC7 571). That run's faces were whole, though.
- Our copies' GPU writes undone by a later upload from the CPU's side of a lazy-pool page:
  - run 272 counted such pages (a flag per page set by our memory, texel and fill copies, checked
    when a page is marked for upload);
  - none in the whole run, with the blocks on the waitress's face.
- The refused `D:\decorations\...` lookups: D: is a dev kit's scratch partition (GDK docs);
  retail consoles have none.

**The game's own block compression.** `AMERICAS_TRACE_TEXEL_COPIES=1` logs each copy (run 273):
- 256 copies from 330x330 R32G32_UINT block textures (BC1), at frame 1863;
- per person, two 256x256 and one 128x128 R32G32B32A32_UINT sources (1024 and 512 BC textures
  of 16-byte blocks): frames 1874, 2115, 2127, 2216;
- small ones (32x32, 1x1 mip tails) throughout.

The destinations' layout is the mip tail first, mip 0 last, as `layout.h` models it.

**The face's own textures (run 274, frame 1701).** The waitress's face was random blocks
throughout (albedo region 0.32-0.40 x 0.16-0.40). With `AMERICAS_BCPACK_CHECK=1` on, about 4,000
streams were decoded again and none differed. The face is the first skin draw (command 10114,
instance 0: 48.8% of the region lit before it, 88.9% after).
- `describe 40d280d59fffff03@0` logs root constants `p4: 0x0 0x3523350`.
- The pixel program reads nine heap indices from `t36` (a raw buffer in the physical page pool)
  at the byte offset in the second dword. They are 0x8bbe 0x2dab 0x2da7 0x8b93 0x8b86 0x20 0x8b94
  0x8b91 0x8b71.
- Five of the person's textures are 1024-wide BC1/BC5:
  - BC1 at 0x79a595000;
  - BC1 sRGB at 0x799595000 (the albedo);
  - BC5 at 0x591490000;
  - BC1 at 0x733d95000 and 0x739195000.

  Each ends on a 64 KiB boundary: the mip tail comes first, mip 0 last.
- No texel copy wrote them, so they are streamed.
- None of their addresses has a CPU view. The title maps pool pages under them with
  `CopyPageMappingsBatchX`, so `peek` reads nothing there.

**Shop windows (run 275, frame 1898).** Outside the payday loan store, the windows show bands of
garbage colour. They are drawn by indirect draws (pipeline 9feb62d6, programs 006680d5c605fe03 and
5fd480d53133ff03). `upto` counts no ExecuteIndirect, so bisecting by it gave unstable numbers.

**Reading what the GPU sees.**
- The first `peek-gpu` read each page through `host_buffer_at`, which finds the mirror's segments.
  The mirror maps only pages that views read (`want_va`), so 24 of 40 sampled page-mapped texture
  pages read zeros while their pool pages held data.
- The upload programs read title memory through the page-table entries (window and page). So
  `peek-gpu` now reads each page by its entry (`host_page_entry_at`) and names what backs it: the
  pool's page, or a lazy-pool page with its tile, dirty, home and GPU-written state.
- The CPU's side of a mapped page is `peek` at the pool address that the mapping trace
  (`AMERICAS_TRACE_MAPS=1`) logs for it.

**Run 276 (lab, frame 2430: a cashier's face, whole).** The skin draw's textures were read both
ways. All 56 pages are lazy-pool pages:
- 28 have no tile and read zeros on the GPU, though their pool pages hold the data;
- 12 are homed on the card;
- 16 have tiles in video memory. That is by design for textures: tiles are given on demand
(`tiles_on_demand`), only to pages a host view reads (`want_lazy` from `window_by_table`). A
streamed texture is made from title memory as the CPU holds it (`gpu_bytes_at`, the staged path)
or, once every page has a tile, from the lazy copies on the GPU (`take_lazy_for_upload`). The
pages with tiles read the same on both sides.

**A gap that this shows: our own GPU work through the page table.** Four helper programs read or
write title memory through the page table, not through views:
- the memory copy and fill (`record_memory_copy`, the title's `CopyBufferRegion` and fills);
- the texel copy (`record_texel_copy`, the game's GPU block compression into its BC textures);
- the UAV clear (`clear_uav`);
- the indirect-argument copy (`copy_indirect_arguments`).

`gpu_maps` asks only whether an entry exists, not whether a tile does, and none of them asks for
tiles. A lazy page under one of them without a tile reads zeros and drops writes (an unmapped tile
of a reserved buffer). So a copy into such a page is lost on both sides: the GPU dropped it and
the CPU's side never had it. The texture over it is then made from what the pool page held
before, often another texture's blocks.

**Design.** Each of these helpers asks for tiles under the lazy pages of the ranges it reaches
when it is recorded (`want_gpu_pages`, as `window_by_table` does for views). The submission's
upkeep flushes the page table ahead of the title's lists. That flush maps the tiles and uploads
the pages' bytes from the CPU's side before the helper runs (`update_tiles`, `mark_lazy` fresh).
The textures over a destination are then uploaded again from the lazy copies, which hold the
helper's writes (`notify_title_write`, the GPU path). The tiles are kept while the title maps the
pages. The frame line counts the helper ranges that reached pages without a tile when recorded,
so a run shows how often this happened.

**Runs 277-278 (that fix).** The fix is real:
- 121 helper ranges (175 pages) in run 277, and 141 (229 pages) in run 278, reached pages without a
  tile. Before the fix those writes were dropped.
- Frame rate after 140k storage: 3.51/s, against run 272's 3.6/s.

It is not the face's cause, though: in run 278 the waitress's face was still random blocks
(frames 1881 and ~1950).

**Run 280 (lab at storage 125,000, frame 1964 in the restaurant).** Lucia's face in the albedo is
dark and blocky; her neck is whole. A wall poster shows random blocks. The frame has four skin
draws (ExecuteIndirect, so `upto` cannot split them; `describe @n` takes them one at a time).
- Draw 0 is Lucia. Her albedo is 0x8b6f, BC1 sRGB 1024² at 0x791695000, its mip 0 the last
  0x80000 bytes (0x7916c0000-0x791740000).
- Her texture bytes are right on both sides. Detiled, 0x8b6f is a correct face and 0x8bc4 a correct
  face mask, the same through the page table (`peek-gpu`) and on the CPU's side (`peek`).
- No texel copy wrote them. The map trace shows the title streaming mip 0:
  - frame 1844: 11 pages mapped;
  - frame 1855: all 11 to null, then to pool pages 16475 on;
  - frame 1936: the top 8 pages (mip 0) to null;
  - frame 1943: those 8 to pool pages 53317 and 53139-53145.
- `peek-gpu` named its pages: the first 3 (the mip tail and mips 1-2) are lazy-pool pages without
  a tile; the 8 of mip 0 are homed on the card.
- `reupload` made the face whole. That proves the host texture was stale while title memory was
  right. The lab's `peek` of the pool pages had touched the card pages first, though. The fault
  handler brought them back to RAM, so the reupload read them there.
- Draw 1, an older man, has a face mask whose mip 0 lies under other textures (0x12496, BC5
  512x1024 at 0x7d1a50000). At his distance the GPU samples mip 2 or smaller, so it is not seen.
- Pitfall: describe folders keep heap snapshots from earlier runs. `facetex.py` now takes the heap
  that `tables.txt` names.

**The cause: a texture over card pages and untiled lazy pages has no side that holds all of it.**
The upkeep chooses how to upload a texture:
- *The GPU path through the page table* (`gpu_sees`) needs every page seen: not lazy, or homed on
  the card.
- *The GPU path from the lazy copies* (`take_lazy_for_upload`) needs a tile under every lazy page.
- *Otherwise the staged path*, which copies title memory as the CPU holds it (`read_gpu`). There a
  card-homed page has no RAM page and reads as zeros (`no_ram_page`). Its bytes are on the card
  alone (memory plan 2a).

Lucia's albedo fits none of the first two. Its untiled pages fail both GPU paths, so it goes
staged, and mip 0 reads as zeros: black blocks (BC1 all-zero blocks). The memory plan's rule was
that "the storage write that homed it notifies the texture, which is uploaded again through the
page table". For this texture that second upload takes the staged path again. Nothing gives the
untiled pages tiles either, because tiles come only when a host view reads a page. So the copy stays
wrong until the title streams the texture again. The frame line's "upload reads on the CPU over pages
with no RAM page (zeros)" was 2.3 GiB by frame 1958, 0.6 GiB of it after frame 1936.

**Design.**
- `take_lazy_for_upload` walks all of a texture's entries. If it finds untiled lazy pages and also a
  card-homed page, it asks for tiles under the untiled pages (`want_lazy`). It then reports that
  the tiles are coming.
- The next submission's page-table flush maps those tiles and uploads their bytes (`update_tiles`,
  fresh). It runs before that submission's upkeep, so the texture then takes the GPU path from the
  lazy copies.
- The tiles stay while the title maps the pages, as a view's do. Only textures over card pages ask
  for them. Every other texture keeps the staged path, so video memory is not spent on the pages
  of all streamed textures.
- A texture that is not new waits one submission and keeps its old copy (deferred).
- A new texture is uploaded now. Its non-card pages are right and its card pages zero. It is
  marked whole again, so the next submission uploads it from the GPU path.
- Measured in the frame line:
  - the textures that waited, and the pages they asked tiles for;
  - of the zeros read on the CPU's side, how many bytes were card pages. After the fix only new
    textures should read any.
- Pages our own GPU copies wrote since their upload (`gpu_wrote`) hold their bytes on the GPU alone
  too. The staged path would read the CPU's stale side there, so they count as card pages do.

**Run 281 (that fix, pictures at frames 1786-1844).** Lucia's face is whole in every picture.
- 5,391 uploads waited for tiles, asking for 17,543 pages.
- The waitress's face (frame 1844) is still random coloured blocks. That is not zeros, so it is
  another fault.
- But 1.8 GiB of the 2.0 GiB of zeros read on the CPU's side were still card pages.

**Run 282 (lab at storage 125,000, frame 2509: Lucia in the car).** Two findings.
- *The rest of the card-page zeros: levels on demand.* 10,819 textures were copies from a held
  level. The upkeep judged their path over the whole texture. Their larger levels are the
  title's to stream and often unmapped, so `gpu_maps` failed and every such copy went staged,
  reading its card pages as zeros.
  - Fix: the paths are judged over `copied_range`, the bytes the copy holds and the upload reads.
- *Patches in triangle clusters on Lucia's face.* In the albedo there is a black wedge on the
  forehead, a lighter area around it, black at the right temple and the ear, and a dark band on
  the jaw. Their edges are straight, along the mesh.
  - The albedo is right on the CPU's side (0x8dd9 detiled: a whole face). Its pages are all lazy
    without a tile, so it goes staged from those bytes.
  - `reupload` changed nothing.
  - The four masks and the normal map read whole through the page table. The two 256² textures
    are tiling detail.
  - The mesh's own data (the root view at 0x59b190000, 16 tiled pages) is identical on both sides.
  - `AMERICAS_SKIP_DRAWS` tells which draw makes them. Skipping the eye, teeth and hair-base
    materials leaves the patches. Skipping the skin draw (40d280d5) removes them with the skin.
    So the skin draw itself shades those clusters wrong. The cause is still open, in the mesh
    program, its per-meshlet data or the buffers t291/t292 (26 and 52 MB at 0xb18240000 and
    0xb15040000).

**Run 283 (both fixes, pictures at frames 2143-2218).** Lucia is whole. Card-page zeros are
807 MiB of 991 MiB by frame 2218, about half of before. The waitress is still noise.

## 18. Lit only in squares: the sun shadow's tile lists lose tiles (run 284's lab, 2026-12-14)

**The picture.** Run 283, frame 1955 (user's screenshot): Lucia in the prison yard at sunset is
dark except for orange squares. The same in run 284's lab at storage 112,000, frame 1900: the
foreground figure's shoulder is black but for a few lit 16x16 squares. The user pointed at
ref\larp's issue 24 (a water mosaic: tiles take slots on a list, and the fake 64-lane waves
wrote into each other's slots, so tiles that lost theirs were never painted). It is the same
kind of fault, in another place.

**Bisect (lab `upto`, commands in GPU order).**
- The first command that lights the region in the lit target (#594c, 1280x720) is 35851, the
  translucency material draw (PS 602480d5).
- Its t71 (0xb25d60000, R8 1280x720) is the sun's screen-space shadow mask (white = lit). On the
  shoulder it is black but for the same few white 16 px squares.
- The first command writing the mask is 32865: CS_ShadowRenderTiledCascades (1c5d80d5) by
  indirect dispatch. It works on 16x16 tiles from a list (u17 at 0xa0631fe00, entries
  `x | y << 8 | flags << 16`), with each list's start and count in t242.

**The lists (snapshot of the dispatch's views, `snapshots`).**
- 25 lists, 2,006 entries, 852 distinct tiles.
- Lists 0, 2 and 3 have no repeats. Every other list with entries has exact repeats: list 5
  holds 643 entries but 141 tiles (one tile 28 times), and list 4 holds 352 entries but 90
  tiles.
- Most of the shoulder's tiles are in no list at all, so the mask there keeps its clear (dark).
  The few that are listed come out lit.

**The chain** (names from the GDK's dump, `cache\shaders\xdump\summary.tsv`):
- CS_ShadowTileClassify (2a8b80d5) writes a flags word per tile;
- CS_CalcRasterClassificationListCounts (b43380d5) counts each list;
- CS_WriteRasterClassificationResults (9c0b80d5, 1,024 threads, wave64) writes the entries.

**The cause: a local array cut to 4 elements by the lifter.** The list writer loops over the 25
lists. In each, a lane's rank among its wave's lanes in that list (`v_mbcnt`) goes into
`v[5 + M0]` (`v_movreld_b32 v5, v37`, M0 = the list). A second loop reads it back with
`v_movrels_b32 v1, v5` to place the entry. So the array is v5-v29.
- The lifter gave the array the registers written from its base before the loop, which were
  v5-v8 (`movrel_extent`).
- Lists 4-24 therefore read list 0's rank. Lanes of one wave wrote the same slot, the other
  slots kept old entries (the repeats), and the tiles that lost their slot were never shaded.
- CS_WriteRTClassificationResults (dce880d5) is its RT twin, with the same array.

**What else the old sizing broke.** 37 console programs use v_movrel*, all lifted. The sizing
guessed an array's length from the next array's base, else the other arrays' stride, else the
registers already written.
- Bases one apart are one array read at three offsets: MS_VS_OctaSLOD v18/v19/v20, SLODWind
  v27/v28/v29, CS_RaytracingResolve v23/24/25 and v60/61/62. The guess made those arrays one
  element long.
- The array's real length is not in the code. The hardware indexes the program's whole VGPR
  allocation, and ref\larp's lowering takes "the encoded register up to the program's VGPR
  count".

**Design (the PC form; the console form keeps its sizing for the round trip, whose local array
must be the length the code was compiled from).**
- An indexed read or write covers every register from its base to the program's last VGPR
  (`p.vgprs`). Indexes the program never makes select nothing, so no result changes.
- A write's select over a register outside the array hides that register's value. In
  9c0b80d5 that is v38, the lane index a `v_cmpx_eq` (WaveIsFirstLane) reads right after the
  write. A register the code reads after the write as the value it held is live across the
  write, and the compiler keeps a live value out of an indexed write's reach. So the array ends
  below it. That end is learned as a hint by the write's place (`kMovrelEndHint`, from
  `movrel_hides`), and the program is lifted again.
- An element no path held before a loop that fills the array (v9-v29 here) is a partial write
  over undef. The loop carries it: the latch learns 'p' (`movrel_from_undef`), and `enter_loop`
  makes its phi from undef. Before, such elements were set whole each iteration and held the
  last list's rank.
- The 37 programs were lifted again and installed (`cache\shaders\lift-movrel-1214`), then
  prebuilt. 9c0b80d5 now keeps and reads the ranks of all 25 lists.
- Size by DXIL bytes: the texture compressors grew 35-107% (not in frame 1900). In the frame,
  GenerateDiffusionHierarchy_Downscale grew 63%, the bloom filters 31%, ShadowTileBalanceRTCost
  16%, and the rest 0-9%. GPU time is measured in run 285 (`AMERICAS_GPU_TIMING`).
- *Run 285 (the user played it, 2026-12-14, 12:00-12:31).* 9c0b80d5 takes 0.015-0.023 ms a
  call (10-27 calls in 5 s), fd6280d5 0.016-0.023 ms. In the world the GPU is busy 2.3-3.2 s of
  each 5 s at 5-8 frames a second. The prison's corridor and the cell are lit whole.
  - After frame 7200 the device was lost (0x887a0006, hung): DRED stopped the list at its
    53rd operation, an ExecuteIndirect dispatch (arguments 414 1 1) of the compute program
    686180d54d11ff03 (blocks c890eff2b3fb910e). Every pipeline made after the loss was refused.
    Before it, nothing was refused and no program was missing.
  - The user saw two faults: a copy-like right part of the picture (frame ~6110, the corridor;
    also in the cell; section 19), and faces with coloured blocks on the head and neck
    (section 17's noise).

## 19. The right part of the picture as another view (run 285, the user's screenshot)

**The picture.** Frame 6110, the corridor (the user's screenshot, a 1821x1097 capture of a
screen region that starts inside the window's title).
- *The right sixth.* A vertical edge runs from the ceiling to the floor at x 1540 of the
  1819-pixel client area (0.847 of the width). Left of it, an even fog hides the corridor.
  Right of it, a ceiling light, a cell's bars and a person's head are drawn sharply under
  little fog. Brightened, the edge is straight and the same at every height, which no part of
  the scene makes.
- *A bright strip below the picture.* Its 22 bottom rows have a mean of 79-94, against 10-14
  just above. A 1-pixel grey line runs the full width between them, as a window's edge does,
  and the capture also cuts off the left of the window's title. So the strip is the screen
  beneath the window, not ours.
  - Our side cannot draw one: the swap chain is the plane's size, stretched to the client area
    (DXGI_SCALING_STRETCH). The composite clears black and draws both planes over the whole
    display (run 285: plane 0 1920x1080 and plane 1 3840x2160, both at 0 0 1 1).
- Run 285's lab pictures are not the same fault. In r285-b (frame 2958, Lucia at a window),
  the right third is blurred over near geometry, as depth of field does. r285-2268 and
  r285-2358 have a cutscene's 120-row bars at the top and bottom, and no such edge.

**What can draw a straight edge at a fixed column (to tell apart in a lab capture).**
- The fog's volume or its scattering pass not reaching the right columns: a dispatch, or a
  tile list (as in section 18), short of the screen's width. The scene behind would show
  unfogged there. The transmission volumetrics are tiled (names from the GDK's dump), and all
  four programs are lifted as wave64 (`WaveSize=64` in their DXIL):
  - CS_TransmissionVolumetrics_GenerateTiles (0da280d5) appends tiles a wave at a time:
    `s_bcnt1` of a ballot, one lane's `buffer_atomic_add`, `v_mbcnt` for each lane's slot;
  - CS_TransmissionVolumetrics_ClearTiles (ad7680d5);
  - CS_TransmissionVolumetrics_Tiled (880880d5) does heavy cross-lane work: 84 DPP operands,
    62 `v_readlane`, 28 `v_permlanex16`;
  - CS_TransmissionVolumetricsTemporal_Tiled (d55480d5) blends with the last frame. It is
    followed by PS_FogCompositeTemporal (867280d5).
- A temporal pass (the fog's accumulation, or the upscaler's history) that keeps the right
  part from an older frame. That would be an older camera, which the user's "duplicates the
  image" fits.
- Run 285's views counters list T#s the bindings made no view of: 3D 22,133 and cube 1,007,439
  (null views). In run 10, most such T#s were 1x1 3D and cube ones, which no texture is made of
  yet (`no_image` in `native_views.cpp`); run 285's are not broken down. A fog volume among them would read zeros, but the fog would
  then be missing everywhere, not on one side.

**Procedure.** A lab capture where it shows (the cell, `AMERICAS_REPLAY=storage:165000`):
- `shot`;
- `region 0.86 0 1 1` against `region 0.6 0 0.84 1`, and `stats` on the final targets;
- then `upto` over the commands, for the first one after which the two regions differ: the
  pass that leaves the right part as it was.
- The user said it shows "sometimes", so a capture may miss it; the frame is checked first.

**Run 286 (lab at storage 165,000, then `resume` steps).** Four captures, the camera still:
- frame 1434 (a cutscene) and frame 1835 (Lucia at the window over the yard): out-of-focus near
  geometry on the right, no edge;
- frame 2435 (a red-lit cell block): a light shaft that looked cut off when brightened. Its
  column profile falls smoothly (R 32.1 to 28.2 over x 1860-2660), with no step;
- frame 3335 (a dark corridor): no column steps the same way down the picture. The last 6
  columns differ from their neighbours in 89% of rows (the picture's right border).
- Small steps every 128 columns (mean 0.3 levels at x = 84 mod 128, median 0.06) are a tile
  seam, far below what the user saw.
- Horizontal smears left of Lucia's shoulder at frame 3335 are a history smear (seen in the
  replay too).

The fault did not show with the camera still. Next time it is seen, the run log's storage count
at that moment gives the `AMERICAS_REPLAY` point for a lab capture there.

## 20. The guard's striped face: views of a streamed texture's held levels (run 1746, 2026-12-14)

**The picture.** The user froze run 1746 with F9 at frame 2459 (the prison, a guard in front of
cell B35). The guard's face has pink vertical stripes on the jaw and coloured blocks above the
brow. His forearm and hand are coloured blocks, and so is the arm of the woman at the left edge.
The albedo target (`dump-live\target-04`, f29) already holds them, so the skin draw's texture
reads are wrong, not its lighting. The lab's `reupload` changed nothing, so no copy was stale.

**The skin draws.** The frame has 7 skin draws (mesh program 40d280d59fffff03, ExecuteIndirect;
commands 8152-8200). `describe 40d280d59fffff03@0, @2, @4, @6` gave each draw's root constants. The
second one is the byte offset in t36 of the nine heap indices its pixel program reads, as in
section 17. Six of the seven draws' textures are 16 KiB apart. Each person's BC1 albedo, BC5
normal map and BC1 mask sits in a 16 KiB slot, and the next texture starts right after it.
- The descriptor heap (39.8 MB, run 1746's `heap-33110000.bin`) names 27,288 texture addresses.
  For six of the seven albedos the next one starts 0x4000 bytes later.
- A 256x256 BC1 in SW_4KB_S needs 44 KiB: the tail (mips 2-6, 4 KiB), mip 1 (8 KiB), mip 0
  (32 KiB). Only the tail and mip 1 fit in the 16 KiB. A 1024x1024 BC1 needs 684 KiB, and only its
  levels from 3 on fit.
- Read through the page table (`peek-gpu`), the larger levels' bytes are other textures':
  - draw 3's 1024x1024 albedo at 0x6e32bc000: its mip 0 is a mosaic of other textures;
  - draw 4's 256x256 albedo at 0x796284000: a normal map's bytes. As BC1 sRGB they read pink and
    purple, the stripes on the face.

So the title holds only these textures' smaller levels (its texture streamer's resident set).
Its T# still names the whole chain: BASE_LEVEL 0, LAST_LEVEL 8, MIN_LOD 0. On the console nothing
in the pixel program clamps its reads (plain `image_sample`, a sampler from the heap's slot 75),
so the clamp must come with the view.

**The cause: our T# drops the view's levels and clamp.** These T#s are ours, made in
`bind_texture_view` when the title calls `CreateShaderResourceView`:
- word 2 has bit 31 set;
- word 5 holds only MAX_MIP;
- words 6 and 7 are zero.

For a texture in title memory, `bind_texture_view` wrote BASE_LEVEL 0 and LAST_LEVEL mips-1 and
no MIN_LOD, whatever the view said. The GDK's `D3D12_TEX2D_SRV` (every dimension's SRV struct)
has `MostDetailedMip`, `MipLevels` and `ResourceMinLODClamp` ("Specifying 3.0f means that you can
access mipmap levels from 3.0f to MipCount - 1"). The RDNA 2 T# holds them as BASE_LEVEL and
LAST_LEVEL (dword 3) and MIN_LOD (dword 1, bits 8-19, unsigned 4.8). Both ways of making the host
view dropped them as well:
- `host_view_desc` writes `{0, mips, plane, 0}`;
- `texture_from_descriptor` refused a T# with a BASE_LEVEL past 0.

ref\larp passes the title's view description whole to its host view (larp-gpu `descriptor.rs`,
`normalize_placed_desc` keeps MostDetailedMip, MipLevels and ResourceMinLODClamp). Levels on
demand (`first_held_level`) guessed the held levels from memory: a level counts as held when its
pages are mapped and it ends before the next texture we know of. That guess fails when the next
texture is not made yet, as for the BC7 at +0x4000 after draw 1's albedo. The texture is then
made whole, and nothing makes it smaller later, because only growth is checked.

**Design.**
- `bind_texture_view` writes every levelled view's MostDetailedMip and MipLevels as BASE_LEVEL
  and LAST_LEVEL, and its ResourceMinLODClamp as MIN_LOD. MAX_MIP stays the whole chain.
  Before, this was done for GPU-written textures only.
- `texture_from_descriptor` takes a T# of any BASE_LEVEL. The texture is the whole chain:
  MAX_MIP or LAST_LEVEL, whichever is larger, plus 1, within the chain its size has.
- `tsharp_levels(words, mips)` reads base, count and clamp back. `make_title_texture` and the
  GPU-written path of `add_texture` make the host view from them (MostDetailedMip, MipLevels and
  ResourceMinLODClamp, for 2D, arrays, cubes and 3D).
- Levels on demand make no memory before `tsharp_first_level`: the view's base level, or its
  clamp's whole level when that is later. This applies when a texture is made, in its budget
  estimate (`copy_bytes`) and when it grows. The memory guess stays for the levels the title has
  not streamed in yet.
- A view of other levels has other words, so it gets its own copy. The old copy's slot is then
  overwritten, and the budget drops copies no slot names first (`native_view_refs`).
- A census (`note_title_levels`) logs the title's views that start past level 0, name fewer
  levels or clamp: the first 24, then every 20,000th, with counts. It shows how the title asks.
- Test: `d3d12x_views_keep_their_levels_and_clamp`.

## 21. Shiny cell clothing: mips placed past the texture (run play-face-hunt-2, 2026-12-14)

**The picture.** The user froze the play run with F9 at frame 2202 (a prison cell, Yolanda). The
inmates' orange clothes shine like metal. In the G-buffer the clothes are black in the base
colour target (04, f29) and orange in the specular target (06): the cloth draws wrote metalness 1.
The lab's `reupload` changed nothing. The same shine shows in earlier captures (frozen-2459, s4),
so it predates the upload rules of this session.

**The cloth draws.** Pipeline b0d50d396a5c0c62: mesh program 777380d5f70dfe03 and pixel program
78ce80d549cbff03, drawn by ExecuteIndirect. In the pixel program the metalness is the material's
constant (t262 at cb4(space1).reg1.w + layer x 16 + 24) or a texture's z when flag bit 16 is set;
for draws @0 and @1 every layer is the constant 0.0. That value is then blended toward t265.x by a
weight read from t264 or t266. So metalness 1 can only come from t265 or the weight's texture.
- t265 is a BC7 2048x128 of 6 mips at 0x5c5879000; t264 is its twin at 0x5c58d8000, 0x5f000
  later. The lab's `save-texture` state line showed both copies made from level 5 only, though
  their T#s name levels 0-5, and every level past the next copy (`x`): our layout put mip 0 at
  +0x5f000, mip 1 at +0x9f000, up to mip 5 at +0xbd000. The texture's own size is 0x5f000.
- A BC1 strip of the same shape at 0x5c5cf0000 was laid out right: levels 0-5, the tail first,
  0x30000 in all.

**The cause.** `texture_layout_one` places a tiled mipmapped chain with the tail model, smallest
first: the tail (if any) at 0, then the mips upward, mip 0 last. A second loop, meant for the
other layouts (linear, 3D, MSAA, 256-byte blocks), ran whenever `first_tail_mip == mips`, that is
whenever no mip fits the tail. A 2048x128 BC7 has 16x16-element 4 KiB blocks; its mip 5 is 16x1
elements, wider than the tail's 8, so no mip is in the tail. The second loop then placed the
chain again, largest first, starting at the end of the first placement. Every level read
0x5f000 bytes or more past the texture, from the next textures' bytes.

addrlib (`ComputeSurfaceInfoMacroTiled` and the Gfx10 swizzle path) places the mips of a tiled
chain smallest first whether or not a tail exists; ref\larp does the same (larp-formats
`texture.rs`, `tiled`). The title agrees: it places these strips 0x5f000 apart, exactly the
smallest-first size.

**How many.** In frame 2202's heaps 920 of 25,274 distinct BC textures had this shape, mostly
512x512 and 1024x1024 BC1/BC1-sRGB of 3 mips, 45 BC7 512x512 of 3 mips, and the 2048x128 strips.
The waitress's "random coloured blocks" (section 17) may be the same cause: to be checked.

**The fix.** The tail model's branch marks the chain placed, and the second loop runs only when
it did not (`placed`). Test: `d3d12x_texture_layouts` checks the BC7 2048x128 chain (size
0x5f000, mip 5 at 0, mip 4 at 0x1000, mip 1 at 0xf000, mip 0 at 0x1f000) and its BC1 twin (tail at
0, mip 0 at 0x10000, 0x30000 in all). The user confirmed the fix in the lab run cloth-layout-fix.

**Open.** larp also places linear and 256-byte-block mipmapped chains smallest first; our second
loop places them largest first. No picture shows it wrong yet; to be checked against a title
texture of that kind before it is changed.

## 22. Ghosts of another shot: presents ran the frame past the title's CPU gate (runs play-hunt-3/4, 2026-12-14)

**Status (later the same day): the queued present is kept, but it was not the ghost's cause.**
It is the console's form of a present (the GDK's PresentX: a present is queued behind its queue's
work and waits), and with it no present forced held work through (run queued-present-2: none in
3,400 frames; play-hunt-6 had them every few frames). The ghost stayed: frame 2220 of that run held
it, and its lab replay held it too, so it is not timing: section 24. (It was taken out for a while as a suspect for the GPU losses; those were the view
cache and the slots made at the fill: descriptor-fills.md.)

**The picture.** In cutscenes the picture often holds a second, blurred picture of another camera
shot: a giant dark head and shoulders over the cell, ceiling lights from another angle, the
waitress twice (frame 1792), Lucia missing with blurred background in her place (frame 2202 of
play-face-hunt-2), square cuts in her hair (2742). The G-buffer of those frames is clean.

**Where.** The ghost comes in with the depth of field's half-size layer (640x360 RGBA16F, #2de4
in frame 1792, target 44 in 2742). Frame 1792: the full-screen draw 33962 (programs
e6d580d5/bb3380d5) writes it from t78, a 640x360 R32 texture at 0xb75a70000 that dispatch 33820
(program 88a280d5, u12) writes earlier in the frame. In the live frame the layer held a close-up of
the waitress from the shot before; in every replay of the same frame it held this shot. The
pipelines were made long before, so nothing was skipped.

**The cause.** At each present `run_held_queues_for_present` ran what the queues still held,
passing unmet waits ("a present ran what its queues held"). The new log names them: every few
frames one list on the graphics queue, part 1 of 2, held at a memory wait for the title's frame
number (0x98437fe08, fe40, ff40: reference = frame + 3), and the value usually arrived a moment
later ("now" equal to the reference in most lines). ref\larp's queue.rs describes the same wait:
the title's CPU gate. A write-back job of the title stores the gate word; nothing on the title's
CPU waits for that job before the present of the same frame is posted. The gated half of the
list runs on data that job writes, so passed early it ran on the previous frame's: at a camera
cut, the previous shot. larp keeps the same pass at a present and calls it a shortcut; it writes
the faithful form: "a present held in the queue behind the wait and made by another thread once
the queue reaches it".

The GDK's PresentX page: "Returns S_OK if the specified swap resources have been successfully
queued for presentation", and without D3D12XBOX_PRESENT_FLAG_DO_NOT_WAIT it waits while "one or
more of the specified ppResources ... are currently displayed or queued for presentation". A
present is an operation of its queue, behind the queue's work and its waits.

**Design.**
- A present is a queue op (`kPresent`) of the queue it is called on. The title's thread queues
  it and returns; it runs at once when the queue holds nothing (as before), else on the held
  queues' thread when the queue reaches it, after the parts gathered before it are submitted.
- Its planes are copied when queued (parameters, resources, source rectangles, placement).
- PresentX waits while a present still queued names one of its resources (the console's wait
  without DO_NOT_WAIT). That bounds how far the title runs ahead: its swap resources.
- Nothing is forced at a present any more (`run_held_queues_for_present`, `force_front`,
  `AMERICAS_WAIT_FORCE` go). A wait never met is still let go by the queues' own timers (a list's
  memory wait after 2 s, a fence wait after 10 s, both logged).
- The frame lab stops the title in PresentX. While a capture is due, the title's thread waits for
  its present to run, then enters the lab as before (the lab's order of steps is unchanged:
  picture, frame counted, lab, frame ended).

## 23. Two host textures for one title address (frozen frames 2482 and 2641, 2026-12-14)

**Seen.** In frozen frame 2482 the depth of field's layer at 0xb7fcf0000 was drawn into host
texture #e544 while the compute pass that reads it (76ba80d5c2fdff03, t80) read the same address
through #f8b2; in frame 2641 again (#85d8 drawn, #19d8 read, at 0xb55780000). `host_texture` keys
host textures by console resource object and `host_texture_at` takes the latest made at an
address, so two objects over one placement would give two textures (ref\larp's `alias_of` in
crates/larp-gpu/src/resource.rs keeps one per placement of a shape).

**Not the ghost.** The lab's replay of frame 2641 reads #19d8 too and is clean (section 22). And
no two objects of that shape were ever alive over the address at once: the aliasing line at a host
texture's creation never named a 640x360 pair (only the shadow maps' atlases, shaped otherwise),
and sharing one texture between same-shaped objects, built and run, never found a pair. How the
reader comes to name another texture than the writer is still open. Two diagnostics stay: the
aliasing line with both shapes in full, and "a read at ... finds two host textures equally fit".

## 24. Ghosts and trails in the depth of field's layer (run queued-present-2, 2026-12-14)

**The picture.** Frame 2220: the cutscene's "sorry about that" shot holds a large dark head and a
second row of ceiling lights from the shot before. Frame 3463: Lucia walks past the window and a
darker copy of her trails just behind her (the user: "traces behind Lucia").

**Where.** In both, the depth of field's half-size layer (640x360 RGBA16F at 0xb55780000, drawn by
pipeline 6a8bc52300d71e9d, programs e6d580d5/bb3380d5) already holds the second picture, and so
does its input t78 (640x360 R32_UINT at 0xb75a70000), which compute 88a280d59c99fe03 writes earlier
in the frame (u12). Its other input t76 (0xb73810000) shows only the windows. The lab's replay of
the frozen frame holds the ghost too (frame 2220): it comes from what the frame reads, not from the
order work ran in.

**Not the history (frame 5733, 2026-12-15).** The history 88a280d5 reads, t131 (640x360 R32_UINT
at 0x9da2c0000), is only read in the frame (zeroed in the lab, a whole replay leaves it zero). With
it zeroed, the layer still holds the dark head-shaped shape behind Lucia; 0.5% of its pixels
change, at her hair's edge. That shape is drawn from the frame's own inputs. In that frame it may be
her real shadow (the lamp in front of her on the right, the shape on the wall behind her on the
left). The cutscene's ghosts (2220, 2641: lights and a head of another shot) cannot be: next, in a
frozen ghost frame, each of 88a280d5's inputs zeroed in turn (t130 colour 0x9d9b40000, t132
0xb48de0000, t133 depth 0x122e00000, t135 0xb55e50000) to find the one that carries the other shot.
(The dump labels' #ids name the title's resource objects, the texture story's our host textures: the
two do not compare.)

## Not yet looked at

- Render state: blend, depth and stencil states, render-target formats.
- sRGB images written through their UNORM twin (texture_make.cpp, the UAV of an sRGB view):
  whether the console converts on stores to sRGB images (GDK first).
- Shadow edges dithered in coarse dots (run 265's 150k capture, the pink shirt's shaded half).
- The lighting's t83: a 3D T# (160x90, depth 13) at 0xb48160000 over a 2D 160x90 R32_UINT host
  texture, which `add_texture` views as 2D.

## Seen once

- **Run 113, first start (11:20).** The title crashed in the menus at 17,000 storage requests:
  - an assert at 0x140003bf4 was stepped over;
  - then game+0x50c1aa6 read 0xffffffffffffffff (rax 0; the stack is a recursive walk through
    +0x2943f6, +0xf23c6, +0x4f835c9 and +0x516115c).

  Neither had appeared in any run before. The same build's next start (113b, 11:22) ran into the
  world. A race in the title's boot; watched for.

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

## Not yet looked at

- Render state: blend, depth and stencil states, render-target formats.
- sRGB images written through their UNORM twin (texture_make.cpp, the UAV of an sRGB view):
  whether the console converts on stores to sRGB images (GDK first).

## Seen once

- **Run 113, first start (11:20).** The title crashed in the menus at 17,000 storage requests:
  - an assert at 0x140003bf4 was stepped over;
  - then game+0x50c1aa6 read 0xffffffffffffffff (rax 0; the stack is a recursive walk through
    +0x2943f6, +0xf23c6, +0x4f835c9 and +0x516115c).

  Neither had appeared in any run before. The same build's next start (113b, 11:22) ran into the
  world. A race in the title's boot; watched for.

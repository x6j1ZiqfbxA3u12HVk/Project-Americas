# What a reattach loses (the black picture after a recovery)

Read-only analysis of the real resets in runs 1203-0250 and 1203-0259 (2026-12-03). No run was
started for it.

## The picture after a recovery is drawn, but from lost state

- Run 0250, first device lost at frame ~1510 (0x887a0007). On the new device (generation 1) the
  title draws whole frames again (frame 1800: 204 lists, 46,909 commands, 1,734 compute pipelines
  made, none refused; GPU local back at 13.8 GiB). The presenter shows the GPU's texture of the
  plane from line 3570 on. Yet frames 1700 and 1850 are exactly 0 (picture-stats: mean 0.0 0.0
  0.0, dark 100%). So the work runs; what it reads is gone.
- A reattach makes everything again from **title memory**. Two kinds of state live only on the
  GPU and are not in title memory:
  1. **Host textures of GPU-written resources** (`host_texture`, host_resources.cpp): made empty
     on the new device. At frame 1500 of 0259: targets 1,190 (4.0 GiB). Textures the title
     writes once (at start or rarely) never come back: the grading table at 0xde9410000
     (64x64x64, "grading stand-in: no writable 3D host texture" after each reattach), the
     ambient texture at 0xe1cdd1000 ("ambient stand-in: no host texture"), and the 3D textures
     readers then make from title memory instead ("a texture from title memory over GPU
     texture #0ec4 ... host texture there: no", 64x64x64 and 64x64x32, format 10).
  2. **Lazy-pool pages** (gpu_memory.cpp, `rebuild`): their VRAM copies are made again and every
     mapped page is uploaded from CPU memory, which never saw the GPU's own writes there. At
     frame 1500 of 0259: 2.7 GiB of tiles in video memory, 670 MiB in system memory. Values a GPU
     program writes each frame for the next (the light-scale factor of
     ComputeLuxCompressionInfo, `watch_gpu_output`, the old dark-picture lead) restart from the
     CPU's stale bytes.
- Copies show the same change: "CopyResource from memory the GPU writes" skipped 0 before the
  loss, 120 by frame 1800, 299 by 2100; copies done in title memory 23 at frame 1500, 8,349 at
  1800, 24,429 at 2400 (sources whose host texture is not there any more).

## Why a full snapshot is not the answer here

GPU-only state at frame 1500 is about 7.4 GiB (4.0 GiB targets, 2.7 + 0.7 GiB lazy pool). The PC
has 15.9 GiB of RAM and the process already commits 23.5 GiB there (paging). A periodic copy of
all of it to system memory would cost as much RAM again and several GiB of transfers each time.

## Options (for the user to choose)

1. **Prevent the resets** (first): see gpu-resets-analysis.md. Every reset so far came with
   video memory at or over its budget and RAM short (15.9 GiB); some were engine timeouts on our
   work, the others resets from video-memory paging with our device a bystander. A recovery
   only matters when they happen.
2. **Keep a copy of the state the title writes once**: GPU-written textures and lazy pages that
   are not written again for a while after their last write, copied to system memory once (not
   every frame), restored at a reattach before the title's next frame. Needs a way to know a
   texture or page was not written again: bindless writes are not visible per dispatch, so this
   needs either a per-page written bit in the translated stores (a translator change, a mass
   recompile) or a content check on the GPU (a hash of each candidate every few seconds).
3. **Accept a degraded picture** after a recovery: the game keeps running and saves work, but
   the picture stays black until a restart.

## Diagnostics added (3f7b092, f497554)

- Each reattach step's time ("host work drained", "forget step N done", "the new device made in").
- Where the shown frame comes from, when it changes ("present: frames shown from ...").
- The driver's own reasons for refused pipelines and bindings buffers (run 0259's third device
  refused 345 pipelines, buffers and lists with Close E_OUTOFMEMORY while its removed reason was
  S_OK; the log had said E_FAIL).
- Local and shared video memory at the new device and 10 s on.

# The title's barriers on the host (2026-12-16): tried, measured, not worth it

## Why

Run 1216-0618 (AMERICAS_GPU_BUSY=1): in the world the GPU is busy 80-90% of the time at 10-13 fps,
so the frame is bound by the GPU's work. The title records about 840 `Barrier` calls a frame
(enhanced barrier groups, console slot 146), and each one was forwarded as one global legacy UAV
barrier. On AMD's hardware that drains every shader stage and flushes the caches each time,
whatever the title's barrier waited for.

## Sources

- GDKX docs, `features/graphics/overviews/enhanced-barriers.md`: SyncBefore decides which stage is
  drained (COMPUTE_SHADING: CS only; RENDER_TARGET: the colour back end; EXECUTE_INDIRECT: the
  micro engine). Access decides cache write-backs and invalidations. Layout decides compression,
  for textures only. Buffer barriers take the whole buffer (Offset 0). Split barriers become
  immediate barriers in the console's driver.
- Reference `ref\vodka`, `crates/larp-gpu/src/barriers.rs` and `list.rs` `barrier_groups`: the
  title's call is `(count, groups)`, PC `D3D12_BARRIER_GROUP`s holding texture (type 1) and buffer
  (type 2) records with PC sync, access and layout values. It passes each buffer record as a global
  barrier with its four values (a title buffer has no single host resource), drops records that
  order nothing (a NONE sync), and turns texture records into texture barriers on its host
  textures.

## Design

1. **Capture.** At record time the call's groups (16 bytes each), then each group's records (40
   bytes a buffer record, 64 a texture record), go into the command's data. The pointers are the
   title's and live only during the call.
2. **Forward.** Every record becomes one global enhanced barrier, all in one `Barrier` call:
   - SyncBefore and AccessBefore are the title's. They name what the GPU must finish, and this is
     where the saving is.
   - SyncAfter and AccessAfter are the title's widened by our own readers of title memory that the
     title cannot name: the indirect arguments' copy (compute, unordered access), the shadow copies
     (copy, copy source) and the lifted programs' raw views (shader resource, unordered access).
     Widening the "after" side only blocks later work; it drains nothing.
   - A record with SyncBefore or SyncAfter NONE orders nothing and is dropped. A split barrier's
     begin is made immediate and its end is dropped, as the console's driver does.
3. **Textures** keep today's legacy handling (states_to_common: the list's textures return to
   COMMON) in this step, so layouts do not change. Their records still give their sync and access
   as global barriers.
4. **Fallback.** A call with no captured records (a capture that faulted) keeps the global UAV
   barrier.

## Measure

Compare AMERICAS_GPU_BUSY and fps against run 1216-0618 (unplayed, 5 minutes), with no new device
losses and the picture unchanged.

## What happened

- **Run 1216-0634 (the design above):** most of the frame's GPU work was lost. GPU busy fell to
  5-8% from 80-90%, and the user saw hardly any picture, with everything blinking. A third of the
  records were dropped as ordering nothing. These were the title's texture deactivations
  (SyncAfter NONE, layout to UNDEFINED) and activations with DISCARD (SyncBefore NONE): it aliases
  textures in memory. Reverted.
- **Run 1216-1109 (AMERICAS_BARRIER_STATS, a diagnostic since removed):** 42,508 calls in 5 s
  (~850 a frame), 74 kinds of record. Nearly all name SyncBefore and SyncAfter ALL_SHADING
  (0x1000):
  - buffers UAV to UAV: 32,227
  - textures UAV to SHADER_RESOURCE: 26,914
  - textures UAV to UAV: 21,240
  - textures SHADER_RESOURCE to UAV: 17,934
  - and so on

  Only a few thousand name a narrower stage: RENDER_TARGET 0x40, COMPUTE 0x80, COPY 0x200,
  EXECUTE_INDIRECT 0x800.

## Conclusion

The title's own barriers already wait for every shader stage. Passing their syncs exactly would
drain what the global UAV barrier drains, so there is no saving to be had. The global UAV barrier
stays. What remains of the barriers' cost lies elsewhere: our own barriers around indirect calls
and shadow copies, and the legacy texture transitions of states_to_common.

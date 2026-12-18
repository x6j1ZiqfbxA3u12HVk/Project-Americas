# Submit: what runs between the game's ExecuteCommandLists and the GPU

Every submission runs this upkeep first, one at a time under one lock (list.cpp `submit_pieces`).
The GPU waits for it; run 1217-2337 measured about 22 ms a submission.

```mermaid
flowchart TD
  exec["Game submits lists<br/>queue.cpp"] --> pieces["list.cpp submit_pieces<br/>title copies, value writes"]
  pieces --> lock{{"order lock<br/>one submission at a time"}}
  lock --> scan["native_views.cpp make_written<br/>slots the game wrote: views made,<br/>T#s asked of the textures"]
  scan --> upkeep["upkeep_for_submission"]
  upkeep --> table["gpu_memory.cpp page table<br/>lazy-pool copies; tile calls planned"]
  table -->|calls| mapper["TileMapper thread + queue<br/>UpdateTileMappings"]
  mapper -->|fence| gpu
  upkeep --> uploads["bindings.cpp end_upkeep<br/>changed textures uploaded"]
  table --> gpu["GPU: upkeep list, then the game's lists"]
  uploads --> gpu
  gpu --> back["copy_back.cpp<br/>GPU-written textures back to title memory"]

  stream["Game streaming<br/>releases, rewrites memory"] -->|release| keep["texture_make.cpp drop_released<br/>copies kept 60 s, marked released"]
  stream -->|writes| uploads
  keep -->|view names it again| uploads
  keep -->|unnamed 60 s| gone["dropped"]
```

Where the time went (run 1217-2337, per submission): scans 7.7 ms (most of it textures made
again after the game released their memory), page table 7.4 ms, uploads 4.7 ms.

Run 1218-0207 (after the lookup cache and the ray-tracing lock fix): scans 4.5 ms, upkeep 3.3 ms;
in the busiest parts tile calls 7.9 ms, now on the tile mapper's own queue and thread (the host
queue waits on its fence where the calls were).

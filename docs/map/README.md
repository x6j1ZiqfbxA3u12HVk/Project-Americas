# The map

How Project Americas runs the Xbox build, one system per page: a title, a few words per box,
arrows for where things go. Start here when debugging; each box names its file.

| Page | System |
|---|---|
| [bindings.md](bindings.md) | How a draw's textures and buffers reach the GPU |
| [submit.md](submit.md) | What runs between the game's submit and the GPU |

The whole, in one line:

```mermaid
flowchart LR
  exe["game_scarlett_master.exe<br/>Xbox x64 code, run as is"] -->|imports| rt["americas_rt.dll<br/>the console's APIs on Windows"]
  rt -->|D3D12.X calls| d3d["src/runtime/d3d12x<br/>D3D12 on the PC"]
  rt -->|DirectStorage, XMem| io["storage, memory<br/>files to title memory"]
  d3d -->|lifted programs| gpu["GPU"]
  shaders["src/shader<br/>console programs lifted to DXIL"] -->|cache\shaders\lifted| d3d
```

# Bindings: how a draw's textures and buffers reach the GPU

On the console a descriptor is 32 bytes of title memory the GPU reads as it is. On the PC the
GPU reads D3D12 views in a host heap, so every slot the title's GPU heap holds has a host twin.

```mermaid
flowchart TD
  subgraph title["The game (its own code)"]
    create["Creates a view<br/>CreateShaderResourceView..."]
    fill["Fills a draw's table<br/>copies 32-byte descriptors"]
    vsharp["Writes buffer descriptors itself<br/>per-draw constants"]
    bind["Sets tables, draws"]
  end

  subgraph rt["americas_rt.dll"]
    views["views.cpp<br/>writes the descriptor words"]
    make["native_views.cpp make_slot<br/>host view made in the CPU twin"]
    copy["native_views.cpp native_table_filled<br/>record's view copied to the table slot"]
    scan["native_views.cpp scans, maker<br/>slots the title wrote, made at submit"]
    list["list.cpp bind_lifted<br/>host heaps, root signature, tables"]
  end

  heap[("Host heaps<br/>CPU twin + shader-visible<br/>slot i = title slot i")]
  prog["Lifted program<br/>cache\shaders\lifted\*.dxil"]
  gpu["GPU"]

  create --> views --> make --> heap
  fill -->|title_hooks.cpp table_filled| copy --> heap
  vsharp --> scan --> make
  bind --> list --> prog
  heap --> prog --> gpu
```

Costs (run 1217-2337): the table copies were 163 million entries, about 4 s of CPU in every 5;
buffer views made from the title's own descriptors were about 40 million.

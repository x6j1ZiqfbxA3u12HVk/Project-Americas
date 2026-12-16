add_library(am_runtime STATIC
  console.cpp
  constant_ring.cpp
  descriptor_marks.cpp
  cpu_compat.cpp
  host_patch.cpp
  image.cpp
  log.cpp
  script.cpp
  process.cpp
  stubs.cpp
  title_config.cpp
  title_hooks.cpp
  title_settings.cpp
  tls.cpp
  files/console_paths.cpp
  gdk/catalog.cpp
  gdk/game_save.cpp
  gdk/offline.cpp
  gdk/runtime.cpp
  gdk/task_queue.cpp
  gdk/task_queue_api.cpp
  memory/console_flags.cpp
  storage/dstorage.cpp
  memory/default_alloc.cpp
  memory/heap_counts.cpp
  memory/region_sites.cpp
  memory/title_memory.cpp
  memory/write_watch.cpp
  hle/audio.cpp
  hle/audio_output.cpp
  hle/malloc_trace.cpp
  hle/wait_trace.cpp
  hle/audio_streams.cpp
  hle/d3d12x.cpp
  hle/fidelityfx.cpp
  hle/bvh_builder.cpp
  d3d12x/bindings.cpp
  d3d12x/native_views.cpp
  d3d12x/feedback.cpp
  d3d12x/copy.cpp
  d3d12x/copy_back.cpp
  d3d12x/target_dump.cpp
  d3d12x/texture_make.cpp
  d3d12x/texture_pool.cpp
  d3d12x/texture_uploads.cpp
  d3d12x/texture_watch.cpp
  d3d12x/replay.cpp
  d3d12x/descriptor_heap.cpp
  d3d12x/device.cpp
  d3d12x/dxgi.cpp
  d3d12x/formats.cpp
  d3d12x/frame.cpp
  d3d12x/gpu_memory.cpp
  d3d12x/host_allocators.cpp
  d3d12x/host_pipeline.cpp
  d3d12x/pipeline_recipes.cpp
  d3d12x/host_resources.cpp
  d3d12x/layout.cpp
  d3d12x/swizzle.cpp
  d3d12x/list.cpp
  d3d12x/memory_ledger.cpp
  d3d12x/memory_owners.cpp
  d3d12x/object.cpp
  d3d12x/pipeline.cpp
  d3d12x/pipeline_cache.cpp
  d3d12x/present.cpp
  d3d12x/queue.cpp
  d3d12x/ray_tracing.cpp
  d3d12x/resource.cpp
  d3d12x/root_signature.cpp
  d3d12x/view_formats.cpp
  d3d12x/views.cpp
  d3d12x/xg.cpp
  hle/files.cpp
  present/host_gpu.cpp
  present/removal_watch.cpp
  present/presenter.cpp
  present/window.cpp
  input/game_input.cpp
  hle/identity.cpp
  hle/network.cpp
  hle/registry.cpp
  hle/system.cpp
  hle/xmem.cpp
  compile.cpp)
target_link_libraries(am_runtime PUBLIC am_core am_pe am_loader am_x86 am_formats am_shader PRIVATE am_audio opus am_shader_build am_host ws2_32 winhttp d3d12 dxgi dxguid psapi gdi32)

# The runtime proper, loaded by americas.exe.
# runtime_new.cpp: this DLL's operator new and delete, counted (memory/heap_counts.h).
add_library(americas_rt SHARED rt_main.cpp runtime_new.cpp)
target_link_libraries(americas_rt PRIVATE am_runtime am_host am_tls_1 am_tls_2 am_tls_3 am_tls_4)
# A map file beside the DLL: crash and hang reports give its addresses as americas_rt.dll+offset.
target_link_options(americas_rt PRIVATE /MAP)

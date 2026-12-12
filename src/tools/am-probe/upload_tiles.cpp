// am-probe --upload-tiles: can a reserved buffer's 64 KiB tiles lie in CPU-writable video memory
// (a D3D12_HEAP_TYPE_GPU_UPLOAD heap, Resizable BAR), so the CPU writes a page's bytes straight
// into the card and the GPU reads them through the reserved buffer? The lazy pool's chunks are
// such buffers (src/runtime/d3d12x/gpu_memory.cpp); memory-plan step 2 asks whether storage can
// write streamed pages into them with no copy. The GPU-upload-heaps spec does not say whether
// tiles may be mapped there, so this measures it: tiles mapped in reverse order, bytes written by
// the CPU read by the GPU through the buffer, a GPU write read back by the CPU through the heap,
// the CPU's write and read speeds, and what the heap costs in the process's commit.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <smmintrin.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/text.h"

namespace am::probe {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kTile = 64 * 1024;
constexpr UINT kTiles = 1024;  // 64 MiB
constexpr uint64_t kBytes = kTiles * kTile;

uint64_t private_commit() {
  PROCESS_MEMORY_COUNTERS_EX c{};
  c.cb = sizeof c;
  return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c), sizeof c) ? c.PrivateUsage : 0;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// The 32-bit word at byte `at` of heap tile `tile` as the CPU writes it.
uint32_t pattern(uint64_t tile, uint64_t at) { return static_cast<uint32_t>(tile * 0x9E3779B1u ^ (at / 4) * 2654435761u); }

struct Gpu {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  uint64_t value = 0;
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  bool run() {  // closes, submits and waits for `list`, then opens it again
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), ++value);
    fence->SetEventOnCompletion(value, event);
    WaitForSingleObject(event, INFINITE);
    allocator->Reset();
    list->Reset(allocator.Get(), nullptr);
    return device->GetDeviceRemovedReason() == S_OK;
  }
};

ComPtr<ID3D12Resource> buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, uint64_t bytes, D3D12_RESOURCE_STATES state) {
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = type;
  const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> r;
  device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r));
  return r;
}

}  // namespace

int probe_upload_tiles() {
  std::printf("Reserved-buffer tiles in CPU-writable video memory (GPU upload heaps)\n\n");
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)))) {
    std::printf("  no adapter\n");
    return 1;
  }
  DXGI_ADAPTER_DESC1 ad{};
  adapter->GetDesc1(&ad);
  Gpu g;
  if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)))) {
    std::printf("  no Direct3D 12 device on %s\n", narrow(ad.Description).c_str());
    return 1;
  }
  std::printf("  adapter: %s\n", narrow(ad.Description).c_str());
  D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
  g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof opts);
  const bool has16 = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16));
  std::printf("  tiled resources tier %d; GPU upload heaps %s\n", opts.TiledResourcesTier,
              !has16 ? "unknown" : o16.GPUUploadHeapSupported ? "yes" : "no");
  if (!has16 || !o16.GPUUploadHeapSupported) return 1;

  const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
      FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator))) ||
      FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator.Get(), nullptr, IID_PPV_ARGS(&g.list))) ||
      FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) {
    std::printf("  no queue, list or fence\n");
    return 1;
  }

  // The heap, and a placed buffer over all of it for the CPU's pointer.
  const uint64_t commit0 = private_commit();
  D3D12_HEAP_DESC hd{};
  hd.SizeInBytes = kBytes;
  hd.Properties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
  ComPtr<ID3D12Heap> heap;
  HRESULT hr = g.device->CreateHeap(&hd, IID_PPV_ARGS(&heap));
  std::printf("  a GPU upload heap of %s: %s (0x%08lx)\n", format_bytes(kBytes).c_str(), SUCCEEDED(hr) ? "made" : "refused",
              static_cast<unsigned long>(hr));
  if (FAILED(hr)) return 1;
  const D3D12_RESOURCE_DESC whole{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  ComPtr<ID3D12Resource> placed;
  uint8_t* cpu = nullptr;
  hr = g.device->CreatePlacedResource(heap.Get(), 0, &whole, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed));
  if (SUCCEEDED(hr)) hr = placed->Map(0, nullptr, reinterpret_cast<void**>(&cpu));
  std::printf("  a placed buffer over it, mapped for the CPU: %s (0x%08lx)\n", SUCCEEDED(hr) ? "yes" : "no", static_cast<unsigned long>(hr));
  if (FAILED(hr)) return 1;
  const uint64_t commit1 = private_commit();

  // The CPU writes every tile (from RAM, as storage would), timed.
  std::vector<uint32_t> source(kBytes / 4);
  for (uint64_t t = 0; t < kTiles; ++t) {
    for (uint64_t at = 0; at < kTile; at += 4) source[(t * kTile + at) / 4] = pattern(t, at);
  }
  auto t0 = std::chrono::steady_clock::now();
  std::memcpy(cpu, source.data(), kBytes);
  const double write_s = seconds_since(t0);

  // A reserved buffer of twice the heap's size: tile k of its first half on heap tile
  // kTiles - 1 - k, the second half unmapped.
  const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 2 * kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> reserved;
  hr = g.device->CreateReservedResource(&rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&reserved));
  if (FAILED(hr)) {
    std::printf("  no reserved buffer (0x%08lx)\n", static_cast<unsigned long>(hr));
    return 1;
  }
  std::vector<D3D12_TILED_RESOURCE_COORDINATE> at(kTiles);
  std::vector<UINT> offsets(kTiles), ones(kTiles, 1u);
  for (UINT k = 0; k < kTiles; ++k) {
    at[k] = {k, 0, 0, 0};
    offsets[k] = kTiles - 1 - k;
  }
  g.queue->UpdateTileMappings(reserved.Get(), kTiles, at.data(), nullptr, heap.Get(), kTiles, nullptr, offsets.data(), ones.data(),
                              D3D12_TILE_MAPPING_FLAG_NONE);
  hr = g.device->GetDeviceRemovedReason();
  std::printf("  its tiles mapped onto the heap (reverse order): %s (device 0x%08lx)\n", hr == S_OK ? "accepted" : "device lost",
              static_cast<unsigned long>(hr));
  if (hr != S_OK) return 1;

  // The GPU reads the reserved buffer (both halves) into a readback buffer.
  ComPtr<ID3D12Resource> readback = buffer(g.device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * kBytes, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12Resource> upload = buffer(g.device.Get(), D3D12_HEAP_TYPE_UPLOAD, kTile, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!readback || !upload) {
    std::printf("  no readback or upload buffer\n");
    return 1;
  }
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {reserved.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
  g.list->ResourceBarrier(1, &b);
  g.list->CopyBufferRegion(readback.Get(), 0, reserved.Get(), 0, 2 * kBytes);
  b.Transition = {reserved.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
  g.list->ResourceBarrier(1, &b);
  if (!g.run()) {
    std::printf("  the GPU's read of the reserved buffer lost the device (0x%08lx)\n",
                static_cast<unsigned long>(g.device->GetDeviceRemovedReason()));
    return 1;
  }
  const uint32_t* rb = nullptr;
  const D3D12_RANGE all{0, static_cast<SIZE_T>(2 * kBytes)};
  readback->Map(0, &all, reinterpret_cast<void**>(const_cast<uint32_t**>(&rb)));
  uint64_t wrong = 0, nonzero_unmapped = 0;
  for (uint64_t k = 0; k < kTiles; ++k) {
    const uint64_t tile = kTiles - 1 - k;
    for (uint64_t o = 0; o < kTile; o += 4) wrong += rb[(k * kTile + o) / 4] != pattern(tile, o);
  }
  for (uint64_t w = kBytes / 4; w < 2 * kBytes / 4; ++w) nonzero_unmapped += rb[w] != 0;
  readback->Unmap(0, nullptr);
  std::printf("  the GPU read the CPU's bytes through the reserved buffer: %s (%llu of %llu words wrong); unmapped tiles read %s\n",
              wrong ? "NO" : "yes", static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(kBytes / 4),
              nonzero_unmapped ? "non-zero" : "zeros");

  // The GPU writes tile 5 of the reserved buffer; the CPU reads it in the heap (tile kTiles - 6).
  uint32_t* up = nullptr;
  upload->Map(0, nullptr, reinterpret_cast<void**>(&up));
  for (uint64_t o = 0; o < kTile; o += 4) up[o / 4] = ~pattern(5, o);
  upload->Unmap(0, nullptr);
  b.Transition = {reserved.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
  g.list->ResourceBarrier(1, &b);
  g.list->CopyBufferRegion(reserved.Get(), 5 * kTile, upload.Get(), 0, kTile);
  b.Transition = {reserved.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
  g.list->ResourceBarrier(1, &b);
  if (!g.run()) {
    std::printf("  the GPU's write lost the device\n");
    return 1;
  }
  uint64_t gpu_wrong = 0;
  const auto* seen = reinterpret_cast<const uint32_t*>(cpu + (kTiles - 6) * kTile);
  for (uint64_t o = 0; o < kTile; o += 4) gpu_wrong += seen[o / 4] != ~pattern(5, o);
  std::printf("  the CPU reads a GPU write in the heap: %s (%llu words wrong)\n", gpu_wrong ? "NO" : "yes",
              static_cast<unsigned long long>(gpu_wrong));

  // The CPU's read speed of the heap (a fault's fill would read a page so), timed.
  t0 = std::chrono::steady_clock::now();
  std::memcpy(source.data(), cpu, kBytes);
  const double read_s = seconds_since(t0);
  t0 = std::chrono::steady_clock::now();
  std::memcpy(source.data(), cpu, kTile);
  const double page_s = seconds_since(t0);
  // Streaming loads (MOVNTDQA), the instruction made for reading write-combined memory.
  t0 = std::chrono::steady_clock::now();
  {
    const auto* from = reinterpret_cast<__m128i*>(cpu);
    auto* to = reinterpret_cast<__m128i*>(source.data());
    for (uint64_t k = 0; k < kBytes / 16; k += 4) {
      const __m128i a = _mm_stream_load_si128(from + k), b2 = _mm_stream_load_si128(from + k + 1);
      const __m128i c = _mm_stream_load_si128(from + k + 2), d = _mm_stream_load_si128(from + k + 3);
      _mm_store_si128(to + k, a);
      _mm_store_si128(to + k + 1, b2);
      _mm_store_si128(to + k + 2, c);
      _mm_store_si128(to + k + 3, d);
    }
  }
  const double stream_s = seconds_since(t0);
  uint64_t stream_wrong = 0;
  for (uint64_t k = 0; k < kTiles; ++k) {
    if (k == kTiles - 6) continue;  // the GPU's write
    for (uint64_t o = 0; o < kTile; o += 4) stream_wrong += source[(k * kTile + o) / 4] != pattern(k, o);
  }
  std::printf("  CPU writes %.1f GB/s into it, reads %.2f GB/s from it (one page: %.0f us), %.2f GB/s with streaming loads (%s)\n",
              kBytes / write_s / 1e9, kBytes / read_s / 1e9, page_s * 1e6, kBytes / stream_s / 1e9, stream_wrong ? "WRONG bytes" : "bytes right");
  std::printf("  the process's commit for the heap: %s more (heap of %s)\n",
              format_bytes(commit1 > commit0 ? commit1 - commit0 : 0).c_str(), format_bytes(kBytes).c_str());
  ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
  if (SUCCEEDED(adapter.As(&a3))) {
    a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
    a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
    std::printf("  this process's video memory now: local %s, shared %s\n", format_bytes(local.CurrentUsage).c_str(),
                format_bytes(shared.CurrentUsage).c_str());
  }
  return wrong || gpu_wrong ? 1 : 0;
}

}  // namespace am::probe

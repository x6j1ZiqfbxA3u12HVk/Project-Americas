#include "runtime/d3d12x/bindings_internal.h"

namespace am::rt::d3d12x {

uint64_t cpu_timing_start();  // list.cpp: AMERICAS_CPU_TIMING (0: off)

namespace binding {

// The title's memory may be bad: a fault leaves zeros.
bool read_guarded(const void* from, void* to, size_t size) {
  __try {
    std::memcpy(to, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(to, 0, size);
    return false;
  }
}

// Title memory as the GPU sees it (gpu_bytes_at: through the GPU's own page mappings); bytes it
// cannot read are zero.
bool read_gpu(uint64_t address, void* to, uint64_t size) {
  bool ok = true;
  auto* out = static_cast<uint8_t*>(to);
  while (size) {
    uint64_t run = 0;
    const void* from = gpu_bytes_at(address, &run);
    const uint64_t n = std::min(size, std::max<uint64_t>(run, 1));
    if (from) {
      ok = read_guarded(from, out, n) && ok;
    } else {
      std::memset(out, 0, n);
    }
    address += n;
    out += n;
    size -= n;
  }
  return ok;
}

// GFX10's SW_4KB_S ("standard") tiling, the mode nearly every texture of the game uses: 4 KiB
// tiles, row by row across the surface; inside a tile the address bits interleave the element's
// x and y bits by element size (from AMD's address library patterns; 'z' is a byte within the
// element). 1 to 16-byte elements; BC formats count 4x4 blocks as elements.
//
// The patterns below derive from AMD's address library (addrlib, gfx10SwizzlePattern.h),
// Copyright (c) 2007-2024 Advanced Micro Devices, Inc. All Rights Reserved. Used under the MIT
// licence: permission is granted free of charge to use, copy, modify, merge, publish and
// distribute, provided this notice is included; the software is provided "as is", without
// warranty of any kind.
constexpr uint32_t kSw4kS = 5;
constexpr const char* kPattern4kS[5] = {
    "x0x1x2x3y0y1y2y3y4x4y5x5",  // 1 byte
    "z0x0x1x2y0y1y2x3y3x4y4x5",  // 2 bytes
    "z0z1x0x1y0y1y2x2y3x3y4x4",  // 4 bytes
    "z0z1z2x0y0y1x1x2y2x3y3x4",  // 8 bytes
    "z0z1z2z3y0y1x0x1y2x2y3x3",  // 16 bytes
};

// SW_4KB_S on a 3D texture: the thick SW_4K_S3 patterns (gfx10SwizzlePattern.h NIBBLE01 29-33,
// NIBBLE2 131-135; the same with and without RB+), by element size; '-' bits are the byte within
// the element. Blocks of 16x16x16 (1 byte) to 4x8x8 (16 bytes) elements (layout.cpp).
constexpr const char* kPattern4kS3[5] = {
    "x0x1z0y0z1y1x2z2y2x3z3y3",  // 1 byte
    "--x0z0y0z1y1x1z2y2x2z3y3",  // 2 bytes
    "----x0y0z0y1x1z1y2x2z2y3",  // 4 bytes
    "------x0z0y0x1z1y1x2z2y2",  // 8 bytes
    "--------z0y0x0z1y1x1z2y2",  // 16 bytes
};

// The byte offset of element (x, y, z) in a thick 3D mip `pitch` elements wide and `rows` high
// (both whole blocks): blocks in x, then y, then z order.
uint64_t offset_4k_s3(int log2_bytes, uint32_t x, uint32_t y, uint32_t z, uint32_t pitch, uint32_t rows) {
  const char* pat = kPattern4kS3[log2_bytes];
  uint32_t in_block = 0, xbits = 0, ybits = 0, zbits = 0;
  for (int bit = 0; bit < 12; ++bit) {
    const char axis = pat[2 * bit];
    if (axis == '-') continue;
    const uint32_t n = static_cast<uint32_t>(pat[2 * bit + 1] - '0');
    const uint32_t v = axis == 'x' ? x : axis == 'y' ? y : z;
    in_block |= ((v >> n) & 1u) << bit;
    uint32_t& bits = axis == 'x' ? xbits : axis == 'y' ? ybits : zbits;
    bits = std::max(bits, n + 1);
  }
  const uint32_t bw = 1u << xbits, bh = 1u << ybits, bd = 1u << zbits;
  const uint64_t across = (pitch + bw - 1) / bw, down = (rows + bh - 1) / bh;
  return (((uint64_t{z / bd} * down + y / bh) * across + x / bw) << 12) + in_block;
}

int element_log2(uint32_t bytes) {
  for (int k = 0; k < 5; ++k) {
    if (bytes == (1u << k)) return k;
  }
  return -1;
}

// The byte offset of element (x, y) in a surface `pitch` elements wide.
uint64_t offset_4k_s(int log2_bytes, uint32_t x, uint32_t y, uint32_t pitch) {
  const char* pat = kPattern4kS[log2_bytes];
  uint32_t in_tile = 0, xbits = 0, ybits = 0;
  for (int bit = 0; bit < 12; ++bit) {
    const char axis = pat[2 * bit];
    const int n = pat[2 * bit + 1] - '0';
    if (axis == 'x') {
      in_tile |= ((x >> n) & 1u) << bit;
      xbits = std::max<uint32_t>(xbits, n + 1);
    } else if (axis == 'y') {
      in_tile |= ((y >> n) & 1u) << bit;
      ybits = std::max<uint32_t>(ybits, n + 1);
    }
  }
  const uint32_t tile_w = 1u << xbits, tile_h = 1u << ybits;
  const uint64_t tiles_per_row = (pitch + tile_w - 1) / tile_w;
  return ((uint64_t{y / tile_h} * tiles_per_row + x / tile_w) << 12) + in_tile;
}

// Texture uploads on the GPU: a compute program reads a subresource from title memory (through
// the page table, as translated programs do) and writes it in the host's row order into a staging
// buffer, which is then copied into the texture. The CPU neither reads nor detiles the bytes, and
// the GPU reads them when the upload runs, after the work submitted before it.
// am_user[0]: source (lo, hi), destination offset, destination row pitch; am_user[1]: width,
// rows, element bytes | log2 of them << 8 | mode << 16, source pitch; am_user[2]: the corner in
// the source (x | y << 16), source slice pitch, destination slice pitch, dwords a row. Modes: 0
// rows of bytes (width and pitch in bytes; slices by z), 1 SW_4KB_S (pitch in elements), 2 rows
// of elements (pitch in elements: a mip tail kept linear).
// `staged`: the source is an offset into a raw copy of the bytes (am_src, the upkeep's upload
// buffer: Upload::staged), not title memory.
std::string upload_texels_hlsl(bool staged) {
  std::string pat = "static const uint am_pat[60] = {", tw = "static const uint am_tw[5] = {", th = "static const uint am_th[5] = {";
  for (int lg = 0; lg < 5; ++lg) {
    uint32_t xbits = 0, ybits = 0;
    for (int bit = 0; bit < 12; ++bit) {
      const char axis = kPattern4kS[lg][2 * bit];
      const uint32_t n = static_cast<uint32_t>(kPattern4kS[lg][2 * bit + 1] - '0');
      const uint32_t code = axis == 'x' ? (16u | n) : axis == 'y' ? (32u | n) : 0u;
      if (axis == 'x') xbits = std::max(xbits, n + 1);
      if (axis == 'y') ybits = std::max(ybits, n + 1);
      pat += std::to_string(code) + "u,";
    }
    tw += std::to_string(1u << xbits) + "u,";
    th += std::to_string(1u << ybits) + "u,";
  }
  pat.back() = '}';
  tw.back() = '}';
  th.back() = '}';
  const std::string head = staged ? std::string(R"(
cbuffer am_args : register(b0) { uint4 am_user[3]; };
ByteAddressBuffer am_src : register(t0);
RWByteAddressBuffer am_dst : register(u0);
uint64_t am_u64(uint lo, uint hi) { return (uint64_t(hi) << 32) | uint64_t(lo); }
uint am_load(uint64_t a) { return am_src.Load(uint(a) & ~3u); }
)")
                                  : shader::runtime_prelude() + "RWByteAddressBuffer am_dst : register(u3);\n";
  return head + pat + ";\n" + tw + ";\n" + th + ";\n" + R"(
uint64_t am_tiled(uint lg, uint x, uint y, uint pitch) {
  uint in_tile = 0u;
  for (uint b = 0u; b < 12u; ++b) {
    const uint c = am_pat[lg * 12u + b];
    const uint v = (c & 16u) != 0u ? x : y;
    if ((c & 48u) != 0u) in_tile |= ((v >> (c & 15u)) & 1u) << b;
  }
  const uint tw = am_tw[lg], th = am_th[lg];
  return ((uint64_t(y / th) * ((pitch + tw - 1u) / tw) + x / tw) << 12) + in_tile;
}
uint64_t am_texel_at(uint mode, uint lg, uint x, uint y, uint pitch, uint eb) {
  if (mode == 0u) return uint64_t(y) * pitch + x;
  if (mode == 1u) return am_tiled(lg, x, y, pitch);
  return (uint64_t(y) * pitch + x) * eb;
}
[numthreads(64, 1, 1)]
void am_upload_texels(uint3 id : SV_DispatchThreadID) {
  const uint width = am_user[1].x, rows = am_user[1].y, f = am_user[1].z, pitch = am_user[1].w;
  if (id.x >= am_user[2].w || id.y >= rows) return;
  const uint eb = f & 0xFFu, lg = (f >> 8) & 0xFFu, mode = f >> 16;
  const uint tx = am_user[2].x & 0xFFFFu, ty = am_user[2].x >> 16;
  const uint64_t src = am_u64(am_user[0].x, am_user[0].y) + uint64_t(id.z) * am_user[2].y;
  const uint bx = id.x * 4u;
  uint v = 0u;
  if (eb >= 4u) {
    const uint x = bx / eb;
    v = am_load(src + am_texel_at(mode, lg, x + tx, id.y + ty, pitch, eb) + (bx - x * eb));
  } else {
    const uint64_t first = src + am_texel_at(mode, lg, bx + tx, id.y + ty, pitch, eb);
    if (mode == 0u && bx + 4u <= width && (first & 3u) == 0u) {
      v = am_load(first);
    } else {
      for (uint b = 0u; b < 4u; ++b) {
        const uint x = (bx + b) / eb;
        if (x >= width) break;
        const uint64_t at = src + am_texel_at(mode, lg, x + tx, id.y + ty, pitch, eb) + ((bx + b) - x * eb);
        v |= ((am_load(at & ~uint64_t(3)) >> (uint(at & 3u) * 8u)) & 0xFFu) << (b * 8u);
      }
    }
  }
  am_dst.Store(am_user[0].z + id.z * am_user[2].z + id.y * am_user[0].w + bx, v);
}
)";
}

ID3D12PipelineState* upload_texels_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = translated_split_root_signature();
    if (!gpu || !root) return nullptr;
    const host::CompileResult r = host::compile_hlsl(upload_texels_hlsl(false), "am_upload_texels", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the texture upload program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    if (present::gpu_generation() == 0) logf("gpu: textures are uploaded on the GPU");
    return pso;
  });
}

ID3D12RootSignature* upload_staged_root() {
  static present::OncePerDevice<ID3D12RootSignature*> once;
  return once.get([]() -> ID3D12RootSignature* {
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    D3D12_ROOT_PARAMETER1 params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 12};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // the raw bytes, t0
    params[1].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;  // the staging buffer, u0
    params[2].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1 = {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    ID3D12RootSignature* root = nullptr;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &blob, &errors)) ||
        FAILED(gpu->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
      logf("gpu: no root signature for staged texture uploads");
      return nullptr;
    }
    return root;
  });
}

ID3D12PipelineState* upload_staged_pipeline() {
  static present::OncePerDevice<ID3D12PipelineState*> once;
  return once.get([]() -> ID3D12PipelineState* {
    present::HostGpu* gpu = present::host_gpu();
    ID3D12RootSignature* root = upload_staged_root();
    if (!gpu || !root) return nullptr;
    const host::CompileResult r = host::compile_hlsl(upload_texels_hlsl(true), "am_upload_texels", "cs_6_6");
    if (!r.ok) {
      logf("gpu: the staged texture upload program does not compile: %s", r.messages.substr(0, 300).c_str());
      return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {r.dxil.data(), r.dxil.size()};
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(gpu->device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    if (present::gpu_generation() == 0) logf("gpu: textures the GPU does not see are copied as they lie and detiled on the GPU");
    return pso;
  });
}

// AMERICAS_CPU_UPLOADS=1 (diagnosis): textures read and detiled on the CPU, as before.
bool gpu_uploads_on() {
  static const bool on = GetEnvironmentVariableA("AMERICAS_CPU_UPLOADS", nullptr, 0) == 0;
  return on && upload_texels_pipeline();
}

// Threads that fill texture uploads with the upkeep's (Bindings::fill_uploads), made once at device
// creation (start_upload_workers) and kept: a thread made later, under the bindings' lock, runs the
// title's thread-start code (its TLS callbacks and DLL entry points, process.cpp on_thread), which
// waited for a title lock whose holder waited for ours: a game run froze in the menus so.
struct UploadWorkers {
  std::mutex runs;  // held by run() for its whole job
  std::mutex lock;
  std::condition_variable wake, done;
  std::function<void(size_t)> job;
  size_t count = 0, generation = 0, workers = 0, picked = 0, busy = 0;
  std::atomic<size_t> next{0};

  void start() {
    std::lock_guard g(lock);
    if (workers) return;
    // Every hardware thread but the caller's: these copies are on the submission's critical path
    // (half the threads, a fixed fraction, left the world's uploads to 4 of 8).
    workers = std::max<unsigned>(std::thread::hardware_concurrency(), 2) - 1;
    for (size_t k = 0; k < workers; ++k) {
      std::thread([this] {
        size_t seen = 0;
        for (;;) {
          std::function<void(size_t)> work;
          size_t items = 0;
          {
            std::unique_lock g(lock);
            wake.wait(g, [&] { return generation != seen; });
            seen = generation;
            work = job;
            items = count;
            ++picked;
            ++busy;
          }
          for (size_t i; (i = next.fetch_add(1)) < items;) work(i);
          std::lock_guard g(lock);
          --busy;
          done.notify_all();
        }
      }).detach();
    }
  }

  // Runs f(0) ... f(n - 1) on the workers and this thread; returns once every worker has taken this
  // job and finished it (so none takes it late), all done.
  // One job at a time: a second caller waits for the first's (its job and count would be
  // overwritten under the workers; the heap scans' texture asks run here too, native_views.cpp).
  void run(size_t n, const std::function<void(size_t)>& f) {
    std::lock_guard one(runs);
    {
      std::lock_guard g(lock);
      if (!workers) {
        for (size_t i = 0; i < n; ++i) f(i);
        return;
      }
      job = f;
      count = n;
      picked = 0;
      next.store(0);
      ++generation;
    }
    wake.notify_all();
    for (size_t i; (i = next.fetch_add(1)) < n;) f(i);
    std::unique_lock g(lock);
    done.wait(g, [&] { return picked == workers && busy == 0; });
  }
};

UploadWorkers& upload_workers() {
  static UploadWorkers* const w = new UploadWorkers;
  return *w;
}

ComPtr<ID3D12Resource> Bindings::upload_buffer(uint64_t size) {
  uint64_t rounded = uint64_t{64} << 10;
  while (rounded < size) rounded <<= 1;
  if (auto it = upload_pool.find(rounded); it != upload_pool.end()) {
    ComPtr<ID3D12Resource> r = std::move(it->second.resource);
    upload_pool.erase(it);
    upload_pool_bytes -= rounded;
    return r;
  }
  return buffer(rounded, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, true);
}

ComPtr<ID3D12Resource> Bindings::ring_buffer(Ring& ring, uint64_t size, bool cpu_written, ComPtr<ID3D12Heap>& heap, uint64_t& end) {
  constexpr uint64_t kAlign = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  const uint64_t need = (std::max<uint64_t>(size, 1) + kAlign - 1) / kAlign * kAlign;
  // Where it fits: after the newest span, else from the start (wrapping) before the oldest.
  uint64_t at = UINT64_MAX;
  if (ring.heap) {
    if (ring.spans.empty()) {
      ring.head = 0;
      if (need <= ring.size) at = 0;
    } else {
      const uint64_t tail = ring.spans.front().start;
      if (ring.head > tail) {  // (equal: full)
        if (ring.size - ring.head >= need) {
          at = ring.head;
        } else if (tail >= need) {
          at = 0;
        }
      } else if (ring.head < tail && tail - ring.head >= need) {
        at = ring.head;
      }
    }
  }
  if (at == UINT64_MAX) {
    // Outgrown (or none yet): a new heap twice what it had or what this upkeep needs. The old one
    // stays with the buffers placed in it until the GPU is past them.
    uint64_t grow = std::max<uint64_t>(ring.size * 2, need * 2);
    uint64_t rounded = kAlign;
    while (rounded < grow) rounded <<= 1;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = rounded;
    hd.Properties.Type = cpu_written ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = kAlign;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    ComPtr<ID3D12Heap> made;
    if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&made)))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("bindings: no %s ring of %s (the device refused it)", cpu_written ? "upload" : "staging", format_bytes(rounded).c_str());
      }
      return nullptr;
    }
    ledger_track(cpu_written ? MemoryKind::Upload : MemoryKind::Buffer, made.Get(), rounded, 0, cpu_written ? "the upkeeps' upload ring" : "the upkeeps' staging ring");
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("bindings: the upkeeps' %s ring: %s (was %s; an upkeep asked %s)", cpu_written ? "upload" : "staging", format_bytes(rounded).c_str(),
           format_bytes(ring.size).c_str(), format_bytes(need).c_str());
    }
    ring.heap = std::move(made);
    ring.size = rounded;
    ring.head = 0;
    ring.spans.clear();  // the old heap's spans end with their buffers
    at = 0;
  }
  D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, need, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                         cpu_written ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  ComPtr<ID3D12Resource> r;
  if (FAILED(device->CreatePlacedResource(ring.heap.Get(), at, &bd, cpu_written ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
                                          nullptr, IID_PPV_ARGS(&r)))) {
    return nullptr;
  }
  ring.spans.push_back({at, at + need, false});
  ring.head = at + need;
  heap = ring.heap;
  end = at + need;
  return r;
}

void Bindings::ring_done(Ring& ring, const ID3D12Heap* heap, uint64_t end) {
  if (ring.heap.Get() != heap) return;  // an outgrown heap's: it goes with its buffers
  for (Ring::Span& s : ring.spans) {
    if (s.end == end && !s.done) {
      s.done = true;
      break;
    }
  }
  while (!ring.spans.empty() && ring.spans.front().done) ring.spans.pop_front();
  if (ring.spans.empty()) ring.idle_since = GetTickCount64();
}

ComPtr<ID3D12Resource> Bindings::staging_buffer(uint64_t size) {
  uint64_t rounded = uint64_t{64} << 10;
  while (rounded < size) rounded <<= 1;
  if (auto it = staging_pool.find(rounded); it != staging_pool.end()) {
    ComPtr<ID3D12Resource> r = std::move(it->second.resource);
    staging_pool.erase(it);
    staging_pool_bytes -= rounded;
    return r;
  }
  return buffer(rounded, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
}

bool Bindings::within_budget(DXGI_MEMORY_SEGMENT_GROUP group) {
  static const uint64_t reserve = [] {
    char text[16] = {};
    const uint64_t mb = GetEnvironmentVariableA("AMERICAS_POOL_RESERVE_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 256;
    return mb << 20;
  }();
  present::HostGpu* gpu = present::host_gpu();
  Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO info{};
  if (!gpu || !gpu->adapter || FAILED(gpu->adapter.As(&a3)) || FAILED(a3->QueryVideoMemoryInfo(0, group, &info)) || !info.Budget) {
    return false;
  }
  return info.CurrentUsage + reserve <= info.Budget;
}

bool Bindings::ram_room(uint64_t bytes) {
  static const uint64_t reserve = [] {
    char text[16] = {};
    const uint64_t mb = GetEnvironmentVariableA("AMERICAS_POOL_RESERVE_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 256;
    return mb << 20;
  }();
  // Windows' own low-memory signal too (its threshold, not ours).
  static const HANDLE low = CreateMemoryResourceNotification(LowMemoryResourceNotification);
  BOOL is_low = FALSE;
  if (low && QueryMemoryResourceNotification(low, &is_low) && is_low) return false;
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof ram;
  return GlobalMemoryStatusEx(&ram) && ram.ullAvailPhys >= reserve + bytes;
}

void Bindings::recycle(ComPtr<ID3D12Resource>& r) {
  if (!r) return;
  const D3D12_RESOURCE_DESC d = r->GetDesc();
  D3D12_HEAP_PROPERTIES hp{};
  if (FAILED(r->GetHeapProperties(&hp, nullptr))) return;
  const uint64_t w = d.Width;
  if (w < (uint64_t{64} << 10) || (w & (w - 1))) return;
  if (hp.Type == D3D12_HEAP_TYPE_DEFAULT && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
    if (!within_budget(DXGI_MEMORY_SEGMENT_GROUP_LOCAL)) {
      staging_pool.clear();
      staging_pool_bytes = 0;
      return;
    }
    if (staging_pool.count(w) >= kKeptPerSize) return;
    staging_pool.emplace(w, Pooled{std::move(r), GetTickCount64()});
    staging_pool_bytes += w;
    return;
  }
  if (hp.Type != D3D12_HEAP_TYPE_UPLOAD) return;
  if (!within_budget(DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL) || !ram_room(w)) {
    upload_pool.clear();
    upload_pool_bytes = 0;
    return;
  }
  if (upload_pool.count(w) >= kKeptPerSize) return;
  upload_pool.emplace(w, Pooled{std::move(r), GetTickCount64()});
  upload_pool_bytes += w;
}

void Bindings::trim_pools_under_pressure(std::vector<ComPtr<ID3D12Resource>>& dead) {
  // An idle ring (no span in flight for kPoolIdleMs) while its memory is short: let go; the next
  // upkeep that uploads makes one of what it needs.
  {
    const uint64_t now = GetTickCount64();
    const auto idle_ring = [&](Ring& ring, bool short_now) {
      if (ring.heap && ring.spans.empty() && now - ring.idle_since >= kPoolIdleMs && short_now) ring = {};
    };
    if (upload_ring.heap || staging_ring.heap) {
      MEMORYSTATUSEX ram{};
      ram.dwLength = sizeof ram;
      const bool ram_short = GlobalMemoryStatusEx(&ram) && ram.ullAvailPhys < upload_ring.size;
      idle_ring(upload_ring, ram_short || !within_budget(DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL));
      idle_ring(staging_ring, !within_budget(DXGI_MEMORY_SEGMENT_GROUP_LOCAL));
    }
  }
  if (!upload_pool_bytes && !staging_pool_bytes) return;
  // Idle too long: let go (kPoolIdleMs).
  const uint64_t now = GetTickCount64();
  const auto idle = [&](std::multimap<uint64_t, Pooled>& pool, uint64_t& bytes) {
    for (auto it = pool.begin(); it != pool.end();) {
      if (now - it->second.idle_since < kPoolIdleMs) {
        ++it;
        continue;
      }
      bytes -= it->first;
      dead.push_back(std::move(it->second.resource));
      it = pool.erase(it);
    }
  };
  idle(upload_pool, upload_pool_bytes);
  idle(staging_pool, staging_pool_bytes);
  if (!upload_pool_bytes && !staging_pool_bytes) return;
  static const HANDLE low = CreateMemoryResourceNotification(LowMemoryResourceNotification);
  BOOL is_low = FALSE;
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof ram;
  if (!GlobalMemoryStatusEx(&ram)) return;
  const bool ram_short = (low && QueryMemoryResourceNotification(low, &is_low) && is_low) || ram.ullAvailPhys < upload_pool_bytes;
  const bool vram_short = !within_budget(DXGI_MEMORY_SEGMENT_GROUP_LOCAL);
  if ((!ram_short || !upload_pool_bytes) && (!vram_short || !staging_pool_bytes)) return;
  static int told = 0;
  if (told++ < 16) {
    logf("bindings: memory is short (RAM %s free%s): idle upload buffers %s and staging buffers %s let go", format_bytes(ram.ullAvailPhys).c_str(),
         vram_short ? ", video memory over its budget" : "", format_bytes(ram_short ? upload_pool_bytes : 0).c_str(),
         format_bytes(vram_short ? staging_pool_bytes : 0).c_str());
  }
  if (ram_short) {
    for (auto& [size, r] : upload_pool) dead.push_back(std::move(r.resource));
    upload_pool.clear();
    upload_pool_bytes = 0;
  }
  if (vram_short) {
    for (auto& [size, r] : staging_pool) dead.push_back(std::move(r.resource));
    staging_pool.clear();
    staging_pool_bytes = 0;
  }
}

bool Bindings::begin_upload(Texture& t, Upload& u, bool gpu, uint64_t* staging_end, uint64_t* cpu_end, bool staged) {
  t.dirty = false;
  // Watched before it is read: a write from here on is seen.
  static const bool watch = GetEnvironmentVariableA("AMERICAS_NO_WRITE_WATCH", nullptr, 0) == 0;
  LARGE_INTEGER w0{}, w1{};
  const bool traced = frame_traced();
  const bool timed = cpu_timing_start() != 0;  // AMERICAS_CPU_TIMING: the watches' share of the choice
  if (traced || timed) QueryPerformanceCounter(&w0);
  t.watch_ranges.clear();
  t.watched = watch && gpu_write_ranges(t.address, t.size, t.watch_ranges) &&
              std::all_of(t.watch_ranges.begin(), t.watch_ranges.end(),
                          [](const auto& r) { return mem::watch_writes(r.first, r.second - r.first); });
  if (traced || timed) QueryPerformanceCounter(&w1);
  if (timed) watch_ticks += static_cast<uint64_t>(w1.QuadPart - w0.QuadPart);
  if (traced) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    begin_watch_ms += 1000.0 * static_cast<double>(w1.QuadPart - w0.QuadPart) / static_cast<double>(f.QuadPart);
  }
  t.checksum = 0;
  u.hash = !t.watched;
  u.t = &t;
  u.subs = static_cast<UINT>(t.layout.subresources.size());
  u.fp.resize(u.subs);
  u.rows.resize(u.subs);
  u.row_bytes.resize(u.subs);
  UINT64 total = 0;
  const D3D12_RESOURCE_DESC hd = t.resource->GetDesc();
  if (gpu) {
    // The subresources over the dirty range, each placed after the last in the staging buffer.
    const uint64_t lo = t.dirty_lo, hi = std::min(t.dirty_hi, t.size);
    uint64_t at = *staging_end;
    if (staged) u.src.assign(u.subs, 0);
    for (UINT k = 0; k < u.subs; ++k) {
      const SubresourceLayout& sl = t.layout.subresources[k];
      const uint64_t span = sl.in_tail ? t.layout.block_bytes : std::max<uint64_t>(sl.size, 1);
      if (!(sl.offset < hi && lo < sl.offset + span) || k < t.first_level) continue;
      UINT64 one = 0;
      at = align_up(at, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
      device->GetCopyableFootprints(&hd, k, 1, at, &u.fp[k], &u.rows[k], &u.row_bytes[k], &one);
      at += one;
      u.which.push_back(k);
      if (staged) {
        // Its bytes as they lie, once for the levels that share them (the mip tail's block).
        const auto same = std::find_if(u.raw.begin(), u.raw.end(), [&](const Upload::RawSpan& r) { return r.from == sl.offset && r.size == span; });
        if (same != u.raw.end()) {
          u.src[k] = same->to;
        } else {
          u.src[k] = align_up(*cpu_end, 256);
          u.raw.push_back({sl.offset, u.src[k], span});
          *cpu_end = u.src[k] + span;
        }
      }
    }
    t.dirty_lo = 0;
    t.dirty_hi = UINT64_MAX;
    *staging_end = at;
    u.gpu = true;
    u.staged = staged;
    u.shared = staged;  // its raw bytes in the upkeep's one upload buffer
    return true;
  }
  if (cpu_end) {
    const uint64_t base = align_up(*cpu_end, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    device->GetCopyableFootprints(&hd, 0, u.subs, base, u.fp.data(), u.rows.data(), u.row_bytes.data(), &total);
    uint64_t end = base;
    for (UINT k = 0; k < u.subs; ++k) {
      const auto& f = u.fp[k];
      end = std::max<uint64_t>(end, f.Offset + uint64_t{f.Footprint.RowPitch} * u.rows[k] * std::max<UINT>(f.Footprint.Depth, 1));
    }
    *cpu_end = end;
    u.shared = true;
    return true;
  }
  device->GetCopyableFootprints(&hd, 0, u.subs, 0, u.fp.data(), u.rows.data(), u.row_bytes.data(), &total);
  u.up = upload_buffer(total);
  if (!u.up || FAILED(u.up->Map(0, nullptr, reinterpret_cast<void**>(&u.p)))) {
    u.up.Reset();
    return false;
  }
  return true;
}

void Bindings::fill_upload(Upload& u) {
  const Texture& t = *u.t;
  if (u.hash) u.t->checksum = checksum_of(t.address, t.size);
  if (u.staged) {
    for (const Upload::RawSpan& r : u.raw) read_gpu(t.address + r.from, u.p + r.to, r.size);
    return;
  }
  if (u.gpu) return;
  uint8_t* const p = u.p;
  const auto& fp = u.fp;
  const auto& rows = u.rows;
  const auto& row_bytes = u.row_bytes;
  const int log2_bytes = element_log2(t.layout.element_bytes);
  const bool detile = t.layout.swizzle_mode == kSw4kS && log2_bytes >= 0;
  std::vector<uint8_t> tiled;
  for (UINT k = t.first_level; k < u.subs; ++k) {  // levels on demand: none before the first with memory
    const SubresourceLayout& s = t.layout.subresources[k];
    const uint64_t bytes = std::min<uint64_t>(row_bytes[k], s.row_pitch);
    if (t.layout.thick && log2_bytes >= 0) {
      // A thick 3D mip: its blocks, then each element from its place in its 3D block.
      const uint64_t size = s.size;
      tiled.resize(size);
      read_gpu(t.address + s.offset, tiled.data(), size);
      const uint32_t eb = t.layout.element_bytes, pitch = s.row_pitch / eb;
      for (UINT z = 0; z < fp[k].Footprint.Depth && z < s.depth; ++z) {
        for (UINT y = 0; y < rows[k] && y < s.rows; ++y) {
          uint8_t* row = p + fp[k].Offset + (uint64_t{z} * rows[k] + y) * fp[k].Footprint.RowPitch;
          for (uint32_t x = 0; x < s.width_elements && (x + 1) * eb <= row_bytes[k]; ++x) {
            const uint64_t at = offset_4k_s3(log2_bytes, x, y, z, pitch, s.padded_rows);
            if (at + eb <= size) std::memcpy(row + uint64_t{x} * eb, tiled.data() + at, eb);
          }
        }
      }
      continue;
    }
    if (s.in_tail && fp[k].Footprint.Depth == 1) {
      // In the mip tail: the tail block, the mip from (tail_x, tail_y) of it (in the 4 KiB
      // standard order, or row by row in the block for the modes we keep linear).
      const uint64_t size = t.layout.block_bytes;
      tiled.resize(size);
      read_gpu(t.address + s.offset, tiled.data(), size);
      const uint32_t eb = t.layout.element_bytes, pitch = t.layout.block_width;
      for (UINT y = 0; y < rows[k] && y < s.rows; ++y) {
        uint8_t* row = p + fp[k].Offset + uint64_t{y} * fp[k].Footprint.RowPitch;
        for (uint32_t x = 0; x < s.width_elements && (x + 1) * eb <= row_bytes[k]; ++x) {
          const uint32_t ex = s.tail_x + x, ey = s.tail_y + y;
          const uint64_t at = detile ? offset_4k_s(log2_bytes, ex, ey, pitch) : (uint64_t{ey} * pitch + ex) * eb;
          if (at + eb <= size) std::memcpy(row + uint64_t{x} * eb, tiled.data() + at, eb);
        }
      }
      continue;
    }
    if (detile && fp[k].Footprint.Depth == 1) {
      // The subresource's tiles, then each element from its place in its 4 KiB tile.
      const uint64_t size = uint64_t{s.row_pitch} * s.padded_rows;
      tiled.resize(size);
      read_gpu(t.address + s.offset, tiled.data(), size);
      const uint32_t eb = t.layout.element_bytes, pitch = s.row_pitch / eb;
      for (UINT y = 0; y < rows[k] && y < s.rows; ++y) {
        uint8_t* row = p + fp[k].Offset + uint64_t{y} * fp[k].Footprint.RowPitch;
        for (uint32_t x = 0; x < s.width_elements && (x + 1) * eb <= row_bytes[k]; ++x) {
          const uint64_t at = offset_4k_s(log2_bytes, x, y, pitch);
          if (at + eb <= size) std::memcpy(row + uint64_t{x} * eb, tiled.data() + at, eb);
        }
      }
      continue;
    }
    for (UINT z = 0; z < fp[k].Footprint.Depth; ++z) {
      for (UINT y = 0; y < rows[k] && y < s.rows; ++y) {
        const uint64_t from = t.address + s.offset + (uint64_t{z} * s.padded_rows + y) * s.row_pitch;
        read_gpu(from, p + fp[k].Offset + (uint64_t{z} * rows[k] + y) * fp[k].Footprint.RowPitch, bytes);
      }
    }
  }
}

void Bindings::end_upload(ID3D12GraphicsCommandList* list, Upload& u) {
  if (!u.up || u.gpu) return;  // (a staged one's copies are record_gpu_uploads')
  if (!u.shared) u.up->Unmap(0, nullptr);
  Texture& t = *u.t;
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
  list->ResourceBarrier(1, &b);
  for (UINT k = t.first_level; k < u.subs; ++k) {
    D3D12_TEXTURE_COPY_LOCATION dst{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = k;
    D3D12_TEXTURE_COPY_LOCATION src{u.up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = u.fp[k];
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  list->ResourceBarrier(1, &b);
  if (u.shared) {
    u.up.Reset();  // the upkeep retires the shared buffer once
    return;
  }
  const uint64_t up_bytes = u.up->GetDesc().Width;
  retired.push_back({kPending, recording, std::move(u.up), up_bytes});
}

void Bindings::probe_r32(const Texture& t) {
  static const bool on = GetEnvironmentVariableA("AMERICAS_PROBE_R32", nullptr, 0) != 0;
  if (!on || t.desc.Format != DXGI_FORMAT_R32_FLOAT || t.size > (256u << 10) || t.layout.subresources.empty()) return;
  const uint32_t n = ++probed[t.address];
  if (n > 6 && n % 50) return;
  const SubresourceLayout& s = t.layout.subresources[0];
  const uint32_t w = static_cast<uint32_t>(t.desc.Width), h = t.desc.Height;
  if (!w || !h || s.row_pitch < w * 4u) return;
  std::vector<float> row(w);
  float lo = 1e30f, hi = -1e30f;
  uint64_t zero_count = 0, nans = 0;
  double sum = 0;
  for (uint32_t y = 0; y < h && y < s.rows; ++y) {
    if (!read_gpu(t.address + s.offset + uint64_t{y} * s.row_pitch, row.data(), uint64_t{w} * 4)) return;
    for (const float v : row) {
      if (v != v) {
        ++nans;
        continue;
      }
      lo = std::min(lo, v);
      hi = std::max(hi, v);
      zero_count += v == 0.0f;
      sum += v;
    }
  }
  logf("probe: R32F %ux%u (%u mips, mode %u) at 0x%s, upload %u: mip 0 min %g max %g mean %g, %llu of %u zero, %llu NaN", w, h,
       t.desc.MipLevels, t.layout.swizzle_mode, hex(t.address).c_str(), n, lo, hi, sum / std::max<double>(1.0, double(w) * h),
       static_cast<unsigned long long>(zero_count), w * h, static_cast<unsigned long long>(nans));
}

void Bindings::record_gpu_uploads(ID3D12GraphicsCommandList* list, std::vector<Upload>& uploads, ID3D12Resource* staging, ID3D12Resource* raw) {
  // The staging buffer is placed in the upkeeps' ring over memory earlier buffers had: an
  // aliasing barrier first, then its state.
  D3D12_RESOURCE_BARRIER sb[2] = {};
  sb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  sb[0].Aliasing = {nullptr, staging};
  sb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  sb[1].Transition = {staging, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
  list->ResourceBarrier(2, sb);
  bool through_table = false, from_raw = false;
  for (const Upload& u : uploads) {
    through_table = through_table || (u.gpu && !u.staged && !u.which.empty());
    from_raw = from_raw || (u.gpu && u.staged && !u.which.empty());
  }
  // Those reading title memory through the page table first, then the staged ones from `raw`.
  std::vector<D3D12_RESOURCE_BARRIER> to_copy, back;
  for (const bool staged : {false, true}) {
    if (staged ? !from_raw : !through_table) continue;
    if (staged) {
      list->SetComputeRootSignature(upload_staged_root());
      list->SetComputeRootShaderResourceView(1, raw->GetGPUVirtualAddress());
      list->SetComputeRootUnorderedAccessView(2, staging->GetGPUVirtualAddress());
      list->SetPipelineState(upload_staged_pipeline());
    } else {
      // Our own sampler heap, not sampler_heap(): the upkeep holds the bindings' lock here, and
      // sampler_heap() takes it the first time a device asks (lifted draws never ask before this,
      // so the second lock threw resource_deadlock_would_occur in the first lifted run).
      ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), samplers.Get()};
      list->SetDescriptorHeaps(2, heaps);
      list->SetComputeRootSignature(translated_split_root_signature());
      list->SetComputeRootUnorderedAccessView(1, table->GetGPUVirtualAddress());
      list->SetComputeRootUnorderedAccessView(2, staging->GetGPUVirtualAddress());
      list->SetPipelineState(upload_texels_pipeline());
    }
    for (const Upload& u : uploads) {
      if (!u.gpu || u.which.empty() || u.staged != staged) continue;
      const Texture& t = *u.t;
      probe_r32(t);
      const int lg = element_log2(t.layout.element_bytes);
      const bool detile = t.layout.swizzle_mode == kSw4kS && lg >= 0;
      for (const UINT k : u.which) {
        const SubresourceLayout& s = t.layout.subresources[k];
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = u.fp[k];
        const uint32_t eb = t.layout.element_bytes;
        uint32_t mode = 0, width = 0, pitch = 0, corner = 0, depth = 1;
        const uint32_t rows = std::min<uint32_t>(u.rows[k], s.rows);
        uint32_t element = 1;
        if (s.in_tail && fp.Footprint.Depth == 1) {
          mode = detile ? 1 : 2;
          element = eb;
          width = static_cast<uint32_t>(std::min<uint64_t>(s.width_elements, u.row_bytes[k] / std::max(eb, 1u)));
          pitch = t.layout.block_width;
          corner = (s.tail_x & 0xFFFF) | (s.tail_y << 16);
        } else if (detile && fp.Footprint.Depth == 1) {
          mode = 1;
          element = eb;
          width = static_cast<uint32_t>(std::min<uint64_t>(s.width_elements, u.row_bytes[k] / std::max(eb, 1u)));
          pitch = s.row_pitch / eb;
        } else {
          width = static_cast<uint32_t>(std::min<uint64_t>(u.row_bytes[k], s.row_pitch));
          pitch = s.row_pitch;
          depth = fp.Footprint.Depth;
        }
        if (!width || !rows) continue;
        const uint32_t row_dwords = static_cast<uint32_t>((uint64_t{width} * element + 3) / 4);
        const uint64_t src = staged ? u.src[k] : t.address + s.offset;
        const uint32_t user[12] = {static_cast<uint32_t>(src), static_cast<uint32_t>(src >> 32), static_cast<uint32_t>(fp.Offset),
                                   fp.Footprint.RowPitch, width, rows, element | (static_cast<uint32_t>(std::max(lg, 0)) << 8) | (mode << 16), pitch,
                                   corner, static_cast<uint32_t>(uint64_t{s.row_pitch} * s.padded_rows),
                                   u.rows[k] * fp.Footprint.RowPitch, row_dwords};
        list->SetComputeRoot32BitConstants(0, 12, user, 0);
        list->Dispatch((row_dwords + 63) / 64, rows, depth);
      }
      D3D12_RESOURCE_BARRIER b{};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
      to_copy.push_back(b);
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      back.push_back(b);
    }
  }
  sb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  sb[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  to_copy.push_back(sb[1]);
  list->ResourceBarrier(static_cast<UINT>(to_copy.size()), to_copy.data());
  for (const Upload& u : uploads) {
    if (!u.gpu) continue;
    for (const UINT k : u.which) {
      D3D12_TEXTURE_COPY_LOCATION dst{u.t->resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      dst.SubresourceIndex = k;
      D3D12_TEXTURE_COPY_LOCATION src{staging, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      src.PlacedFootprint = u.fp[k];
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
  }
  if (!back.empty()) list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
}

void Bindings::fill_uploads(std::vector<Upload>& uploads) {
  const size_t n = uploads.size();
  if (n <= 1) {
    for (Upload& u : uploads) fill_upload(u);
    return;
  }
  upload_workers().run(n, [&](size_t i) { fill_upload(uploads[i]); });  // made once (UploadWorkers)
}

}  // namespace binding

using namespace binding;

uint64_t texture_element_offset(const TextureLayout& l, uint32_t subresource, uint32_t x, uint32_t y) {
  if (subresource >= l.subresources.size()) return 0;
  const SubresourceLayout& s = l.subresources[subresource];
  const int log2_bytes = element_log2(l.element_bytes);
  const bool swizzled = l.swizzle_mode == kSw4kS && log2_bytes >= 0;
  if (s.in_tail) {
    const uint32_t ex = s.tail_x + x, ey = s.tail_y + y;
    return s.offset + (swizzled ? offset_4k_s(log2_bytes, ex, ey, l.block_width) : (uint64_t{ey} * l.block_width + ex) * l.element_bytes);
  }
  if (swizzled) return s.offset + offset_4k_s(log2_bytes, x, y, s.row_pitch / l.element_bytes);
  return s.offset + uint64_t{y} * s.row_pitch + uint64_t{x} * l.element_bytes;
}

void start_upload_workers() { upload_workers().start(); }
void run_on_upload_workers(size_t n, const std::function<void(size_t)>& f) { upload_workers().run(n, f); }

}  // namespace am::rt::d3d12x

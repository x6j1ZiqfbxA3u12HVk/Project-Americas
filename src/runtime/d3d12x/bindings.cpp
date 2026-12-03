#include "runtime/d3d12x/bindings.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <set>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/text.h"
#include "host/dxc_compile.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/formats.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/log.h"
#include "runtime/memory/write_watch.h"
#include "runtime/present/host_gpu.h"
#include "shader/image_bindings.h"
#include "shader/translate.h"

namespace am::rt::d3d12x {

extern std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> g_table_address;
struct TitleWrite {
  uint64_t address, end;
  bool live;
};
extern std::mutex g_title_writes_lock;
extern std::vector<TitleWrite> g_title_writes;
extern std::mutex g_copied_targets_lock;
extern std::vector<ID3D12Resource*> g_copied_targets;
namespace {

std::atomic<uint64_t> g_drop_epoch{0};  // bindings_drop_epoch

using Microsoft::WRL::ComPtr;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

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
std::string upload_texels_hlsl() {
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
  return shader::runtime_prelude() + pat + ";\n" + tw + ";\n" + th + ";\n" + R"(
RWByteAddressBuffer am_dst : register(u3);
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
    const host::CompileResult r = host::compile_hlsl(upload_texels_hlsl(), "am_upload_texels", "cs_6_6");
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

// AMERICAS_CPU_UPLOADS=1 (diagnosis): textures read and detiled on the CPU, as before.
bool gpu_uploads_on() {
  static const bool on = GetEnvironmentVariableA("AMERICAS_CPU_UPLOADS", nullptr, 0) == 0;
  return on && upload_texels_pipeline();
}

// The texture watcher's rounds (see Bindings::watch): a texture that changed is checked every
// round for kLiveRounds rounds after; a new one for kNewRounds (the title often fills it after
// making its view, which is when it was first uploaded).
constexpr uint32_t kLiveRounds = 600, kNewRounds = 200;

// What marked a texture for upload: made, a copy or load into its memory on the CPU (title writes
// we see), a GPU write or page mapping there, a CPU write to its watched memory, a changed checksum
// at a submission (live), the watcher's changed checksum.
enum : uint8_t { kWhyMade, kWhyCopy, kWhyGpuWrite, kWhyWatched, kWhyLive, kWhyWatcher, kWhyCount };
constexpr const char* kWhyNames[kWhyCount] = {"made", "copy/load", "GPU write/map", "watched write", "live check", "watcher"};

struct Texture {
  uint64_t address = 0, size = 0;
  // (census) The title's LOD clamp in the T# it was made for (MIN_LOD, 4.8 fixed point, as
  // levels) and the bytes of our copy's levels below it, which no sample reaches.
  uint32_t clamp_level = 0;
  uint64_t below_clamp = 0;
  D3D12_RESOURCE_DESC desc{};
  TextureLayout layout;
  ComPtr<ID3D12Resource> resource;
  bool dirty = true;
  // What of it changed since its upload, as bytes from its start: [dirty_lo, dirty_hi). Title
  // writes mark their range; everything else marks the whole. Only the subresources there are
  // uploaded again (on the GPU path).
  uint64_t dirty_lo = 0, dirty_hi = UINT64_MAX;
  void mark_whole() {
    dirty = true;
    dirty_lo = 0;
    dirty_hi = UINT64_MAX;
  }
  void mark_range(uint64_t from, uint64_t to) {  // title addresses
    const uint64_t lo = from > address ? from - address : 0, hi = std::min(to - address, size);
    if (!dirty) {
      dirty_lo = lo;
      dirty_hi = hi;
    } else {
      dirty_lo = std::min(dirty_lo, lo);
      dirty_hi = std::max(dirty_hi, hi);
    }
    dirty = true;
  }
  uint8_t why = 0;               // what last marked it dirty (kWhy*): the upload statistics
  uint32_t uploads_lately = 0;   // uploads since the last statistics line
  uint64_t checksum = 0;  // of its bytes in title memory when last uploaded
  // Rounds in a row that found it unchanged since it last changed; kLiveRounds and under: live,
  // checked every round.
  uint32_t quiet = kLiveRounds - kNewRounds;
  // Its memory is watched for writes (mem::watch_writes) since its last upload: neither hashed
  // nor checked; a write marks it at the next submission. Watched where the title's CPU writes
  // its bytes (gpu_write_ranges), when all of that is private read-write memory; textures in
  // physical pages (the GPU's own mappings place those) are hashed instead.
  bool watched = false;
  std::vector<std::pair<uint64_t, uint64_t>> watch_ranges;
  uint32_t view = 0;  // its view slot (the table's srv index)
  // The frame (Bindings::frames) it was last made, named again by a T# (a view of it, a miss) or
  // written: the budget drops the least recently used first (drop_least_used).
  uint64_t last_use = 0;
  // Made again within kProtectMs of being dropped (a shader still read it: a texture read through
  // the table every frame is never named again, so its last_use looks old although it is on
  // screen): the budget does not drop it before this tick (GetTickCount64). As the reference's
  // `slot_evict` (ref\Xiaohu-Victory-Nvidia-v1.9.14, resource.rs PROTECT_MS).
  uint64_t protect_until = 0;
};
constexpr uint64_t kProtectMs = 60000;

// A quick checksum of title memory (0 when it cannot be read). Not every write to a texture's
// memory passes through a path we see (the CPU, DirectStorage into physical pages), so the
// textures are checked against their memory from time to time.
// Four lanes, so it runs at memory speed rather than at one multiply's latency a word.
uint64_t checksum_span(uint64_t h, const uint64_t* p, uint64_t words) {
  constexpr uint64_t kOdd = 0x9E3779B97F4A7C15ull;
  uint64_t a = h, b = h ^ 0x6A09E667F3BCC909ull, c = h ^ 0xBB67AE8584CAA73Bull, d = h ^ 0x3C6EF372FE94F82Bull;
  __try {
    uint64_t k = 0;
    for (; k + 4 <= words; k += 4) {
      a = _rotl64((a ^ p[k]) * kOdd, 29);
      b = _rotl64((b ^ p[k + 1]) * kOdd, 29);
      c = _rotl64((c ^ p[k + 2]) * kOdd, 29);
      d = _rotl64((d ^ p[k + 3]) * kOdd, 29);
    }
    for (; k < words; ++k) a = _rotl64((a ^ p[k]) * kOdd, 29);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
  h = (a ^ _rotl64(b, 17) ^ _rotl64(c, 31) ^ _rotl64(d, 47)) * kOdd;
  h ^= h >> 29;
  return h ? h : 1;  // 0 means unreadable
}

uint64_t checksum_of(uint64_t address, uint64_t size) {
  uint64_t h = 0x9E3779B97F4A7C15ull;
  for (uint64_t at = address, end = address + size / 8 * 8; at < end;) {
    uint64_t run = 0;
    const void* from = gpu_bytes_at(at, &run);
    const uint64_t n = std::min(end - at, std::max<uint64_t>(run, 8)) / 8 * 8;
    if (from) h = checksum_span(h, static_cast<const uint64_t*>(from), n / 8);
    if (!h) return 0;
    h += n;
    at += n;
  }
  return h;
}

// RDNA 2's sampler descriptor to D3D12's.
D3D12_SAMPLER_DESC sampler_from(const uint32_t w[4], bool& compare) {
  static const D3D12_TEXTURE_ADDRESS_MODE kModes[8] = {
      D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
  D3D12_SAMPLER_DESC d{};
  d.AddressU = kModes[w[0] & 7];
  d.AddressV = kModes[(w[0] >> 3) & 7];
  d.AddressW = kModes[(w[0] >> 6) & 7];
  const uint32_t aniso = (w[0] >> 9) & 7, func = (w[0] >> 12) & 7;
  compare = func != 0;
  const uint32_t mag = (w[2] >> 20) & 3, min = (w[2] >> 22) & 3, mip = (w[2] >> 26) & 3;
  const bool anisotropic = mag >= 2 || min >= 2;
  if (anisotropic && aniso) {
    d.Filter = compare ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
    d.MaxAnisotropy = 1u << std::min<uint32_t>(aniso, 4);
  } else {
    const bool lin_mag = (mag & 1) != 0, lin_min = (min & 1) != 0, lin_mip = mip == 2;
    const int f = (lin_min ? 0x10 : 0) | (lin_mag ? 0x4 : 0) | (lin_mip ? 0x1 : 0);
    d.Filter = static_cast<D3D12_FILTER>(f | (compare ? 0x80 : 0));
    d.MaxAnisotropy = 1;
  }
  d.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(func + 1);  // the same order, D3D12's from 1
  d.MinLOD = static_cast<float>(w[1] & 0xFFF) / 256.0f;
  d.MaxLOD = static_cast<float>((w[1] >> 12) & 0xFFF) / 256.0f;
  if (mip == 0) d.MaxLOD = d.MinLOD;  // no mipmapping: the base level
  const int32_t bias = static_cast<int32_t>((w[2] & 0x3FFF) << 18) >> 18;  // s6.8 in 14 bits
  d.MipLODBias = static_cast<float>(bias) / 256.0f;
  const uint32_t border = w[3] >> 30;
  const float black_opaque[4] = {0, 0, 0, 1}, black[4] = {0, 0, 0, 0}, white[4] = {1, 1, 1, 1};
  std::memcpy(d.BorderColor, border == 0 ? black_opaque : border == 2 ? white : black, sizeof d.BorderColor);
  return d;
}

struct Bindings;
void add_texture(Bindings* b, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                 const uint32_t words[8], ID3D12Resource* host, const TextureLayout& layout);
// A depth texture's binding made on its twin: its reads from the depth texture itself.
void read_depth_itself(Bindings* b, shader::ImageBinding& ib, const void* console_depth, const D3D12_SHADER_RESOURCE_VIEW_DESC& view);
// Every T# made (diagnosis: which ones a depth texture's memory had before it, bindings_report_views_in).
struct TSharpSeen {
  uint64_t address;
  uint32_t width, height, format, view_format, type;
  bool host;
};
std::mutex g_tsharps_lock;
std::vector<TSharpSeen> g_tsharps;
bool texture_from_descriptor(const uint32_t words[8], D3D12_RESOURCE_DESC& desc, uint64_t& address);

// Threads that fill texture uploads with the upkeep's (Bindings::fill_uploads), made once at device
// creation (start_upload_workers) and kept: a thread made later, under the bindings' lock, runs the
// title's thread-start code (its TLS callbacks and DLL entry points, process.cpp on_thread), which
// waited for a title lock whose holder waited for ours: a game run froze in the menus so.
struct UploadWorkers {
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
  void run(size_t n, const std::function<void(size_t)>& f) {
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

void forget_bindings();  // a reattach (Bindings::forget)

struct Bindings {
  std::mutex lock;
  bool started = false, usable = false;
  bool lost = false;  // a reattach forgot the host objects (forget): made again at the next ready()
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12DescriptorHeap> samplers;
  UINT sampler_step = 0, next_sampler = 0;
  std::vector<shader::ImageBinding> images;
  std::vector<shader::SamplerBinding> sampler_bindings;
  std::vector<Texture> textures;
  // Copies of render targets in another format (see target_has_copies).
  struct TargetCopy {
    ComPtr<ID3D12Resource> target, copy;
    uint32_t view = 0;  // the copy's view slot (its image's srv)
  };
  std::vector<TargetCopy> target_copies;
  bool table_dirty = true;
  ComPtr<ID3D12Resource> table, upload, readback, header_upload;
  uint64_t table_bytes = 0;
  uint32_t misses_at = 0, misses_capacity = 0;
  // The misses' readback: recorded into a list, then submitted (with the fence value after it).
  enum class Readback { idle, recorded, in_flight } readback_state = Readback::idle;
  uint64_t readback_fence = 0;
  // Buffers the GPU may still read (uploads), each with the fence value after the lists that use
  // them; kPending until those lists are submitted.
  static constexpr uint64_t kPending = UINT64_MAX;
  struct Retired {
    uint64_t fence;
    const void* list;  // the list that reads it
    ComPtr<ID3D12Resource> resource;
    uint64_t bytes = 0;  // its size (upload memory in flight)
  };
  static constexpr uint64_t kUploadBudget = uint64_t{512} << 20;
  uint64_t uploads_deferred = 0;
  std::vector<Retired> retired;
  // Upload buffers the GPU is done with, by size (powers of two from 64 KiB), to be used again:
  // making one per texture upload (a committed resource each) cost more than the upload itself.
  // Kept while their memory is within DXGI's budget (recycle).
  std::multimap<uint64_t, ComPtr<ID3D12Resource>> upload_pool;
  uint64_t upload_pool_bytes = 0;

  ComPtr<ID3D12Resource> upload_buffer(uint64_t size) {
    uint64_t rounded = uint64_t{64} << 10;
    while (rounded < size) rounded <<= 1;
    if (auto it = upload_pool.find(rounded); it != upload_pool.end()) {
      ComPtr<ID3D12Resource> r = std::move(it->second);
      upload_pool.erase(it);
      upload_pool_bytes -= rounded;
      return r;
    }
    return buffer(rounded, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, true);
  }

  // The GPU uploads' staging buffers (video memory the upload program writes), pooled the same way.
  std::multimap<uint64_t, ComPtr<ID3D12Resource>> staging_pool;
  uint64_t staging_pool_bytes = 0;
  ComPtr<ID3D12Resource> staging_buffer(uint64_t size) {
    uint64_t rounded = uint64_t{64} << 10;
    while (rounded < size) rounded <<= 1;
    if (auto it = staging_pool.find(rounded); it != staging_pool.end()) {
      ComPtr<ID3D12Resource> r = std::move(it->second);
      staging_pool.erase(it);
      staging_pool_bytes -= rounded;
      return r;
    }
    return buffer(rounded, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, true);
  }

  // Whether the memory segment (local: staging buffers; non-local: upload buffers) is within
  // DXGI's budget, less a small reserve (AMERICAS_POOL_RESERVE_MB, 256 by default): the pools
  // keep what the GPU is done with while it is, and let go of all of it when it is not.
  // (Before 2026-12-02: at most 256 MiB a pool, a fixed cap: a burst's 256 MiB upload buffer was
  // made again for each burst, 50-74 ms of an upkeep, run 1202-1522; HANDOFF rule 4.)
  static bool within_budget(DXGI_MEMORY_SEGMENT_GROUP group) {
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
  // Whether the PC's free RAM, as Windows reports it, has room for keeping `bytes` more than the
  // same reserve. Upload buffers are system memory: DXGI's shared budget (half the RAM) is not
  // what runs out on this PC (15.9 GiB), RAM is (run 1203-0336: 0.4-1.6 GiB free, 1.5 GiB of it
  // in upload buffers, the device reset there with no work of ours stalled).
  static bool ram_room(uint64_t bytes) {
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
  // A retired buffer the GPU is done with: kept for upload_buffer / staging_buffer, at most two of
  // a size (what the upkeeps use again: a burst's buffer, and the one before it), while its memory
  // is within budget (within_budget); else released with the rest of its pool. Keeping all of it
  // up to the budget took the memory the lazy pool's tiles needed ("no room for more lazy-pool
  // tiles", run 1202-1619).
  static constexpr size_t kKeptPerSize = 2;
  void recycle(ComPtr<ID3D12Resource>& r) {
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
      staging_pool.emplace(w, std::move(r));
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
    upload_pool.emplace(w, std::move(r));
    upload_pool_bytes += w;
  }
  // The table's versions. Each upload of it is one, made by the upkeep ahead of a submission
  // (upkeep_for_submission), so the GPU runs them in order and its table only moves forward.
  // (Uploaded inside the title's lists instead, a list recorded earlier and submitted later put
  // an older table back over a newer one: views of textures freed since, a GPU page fault.)
  uint64_t table_version = 0;  // the newest uploaded
  uint64_t version_done = 0;   // the newest the GPU has run
  struct VersionUpload {
    uint64_t version, fence;
    const void* list;
  };
  std::vector<VersionUpload> version_uploads;
  // Outgrown tables: lists recorded before the growth bind them (their root UAV is the address)
  // and may run any time later, so they are kept, their headers emptied by the upkeep that grew
  // the table (every lookup misses, no miss is queued).
  std::vector<ComPtr<ID3D12Resource>> outgrown;
  size_t outgrown_emptied = 0;  // outgrown[0, this) are emptied
  ComPtr<ID3D12Resource> zeros;  // an upload buffer of zeroed headers
  static constexpr uint64_t kFirstTableBytes = uint64_t{4} << 20;
  // Textures dropped (from the table, or the title's own released): their resource and view slot
  // go once the GPU has run a table without them (`version`), and is past a fence signalled 3
  // frames later, once no held queue keeps a list that began before the drop (render targets are
  // bound in lists directly; held lists are submitted late, seconds behind their waits).
  struct Evicted {
    uint64_t frame = 0, fence = 0;
    uint64_t epoch = 0;  // the drop epoch it was dropped in
    ComPtr<ID3D12Resource> resource;
    uint32_t view = 0;
    uint64_t version = 0;  // the first table version without it (0: it was in none)
    uint64_t address = 0;  // what it was (for a slot check's report): its title address
    uint32_t why = 0;      // 1 overlapped by a new texture, 2 the budget, 3 its console resource gone, 4 a target's copy
    uint64_t bytes = 0;    // its memory (the budget check counts what is on its way out)
  };
  std::vector<Evicted> evicted;
  // When the budget last dropped a texture at each title address (a texture made there again
  // within kProtectMs is kept), and how many came back that way.
  std::unordered_map<uint64_t, uint64_t> dropped_at;
  uint64_t remade_after_drop = 0;
  uint64_t remade_over_budget = 0;  // of those, made although over the budget
  // Slots given back, by slot: what they held (AMERICAS_SLOT_CHECK's reports).
  struct Released {
    uint64_t address = 0, dropped = 0, released = 0;  // frames
    uint32_t why = 0;
  };
  std::unordered_map<uint32_t, Released> released;
  // AMERICAS_SLOT_CHECK=1 (diagnosis): the table carries the heap's slots in use (view_slot_bits),
  // its header's word 7 their place; programs built with slot guards check a texture's views
  // against them and report a freed one (miss kind 5).
  static bool slot_check() {
    static const bool on = GetEnvironmentVariableA("AMERICAS_SLOT_CHECK", nullptr, 0) != 0;
    return on;
  }
  uint64_t slots_uploaded = UINT64_MAX;  // the slot bits' generation in the table
  // The host textures the images' views view, by the image's srv slot (textures the GPU writes;
  // bindings_forget_host).
  std::map<uint32_t, ID3D12Resource*> host_views;
  uint64_t frames = 0, evictions = 0;
  uint64_t made_since_check = 0, budget_drops = 0, budget_refusals = 0;  // the video memory budget (add_texture)
  const void* recording = nullptr;  // the list being flushed into
  const void* readback_list = nullptr;

  bool start() {
    started = true;
    if (!make_device_objects()) return false;
    usable = true;
    present::on_gpu_reattach(10, &forget_bindings);
    std::thread([this] { watch(); }).detach();
    return true;
  }
  bool make_device_objects() {
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return false;
    device = gpu->device;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&samplers)))) return false;
    sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    return true;
  }

  // A reattach, under the lock (no GpuUse scope open): every host object here was made on the
  // lost device and is let go. Textures are made again from title memory as shaders miss them
  // (their T#s come back through the misses, as at the start), samplers the same way, the table
  // at its next use; their view slots went with the GPU memory's heap (it forgets after us).
  void forget() {
    samplers.Reset();
    sampler_slots.clear();
    next_sampler = 0;
    sampler_bindings.clear();
    images.clear();
    textures.clear();
    target_copies.clear();
    host_views.clear();
    table.Reset();
    upload.Reset();
    readback.Reset();
    header_upload.Reset();
    outgrown.clear();
    outgrown_emptied = 0;
    zeros.Reset();
    table_bytes = 0;
    misses_at = misses_capacity = 0;
    readback_state = Readback::idle;
    readback_fence = 0;
    readback_list = nullptr;
    retired.clear();
    upload_pool.clear();
    upload_pool_bytes = 0;
    staging_pool.clear();
    staging_pool_bytes = 0;
    version_uploads.clear();
    version_done = table_version;
    evicted.clear();
    released.clear();
    upload_lists.clear();
    live_picks.clear();
    held_gpu_writes.clear();
    table_dirty = true;
    slots_uploaded = UINT64_MAX;
    recording = nullptr;
    device.Reset();
    g_table_address.store(0, std::memory_order_release);
    usable = false;
    lost = true;
  }
  // The first ready() after the reattach: the device objects again.
  void renew() {
    lost = false;
    usable = make_device_objects();
    logf("bindings: %s on the new device (textures come back as shaders ask for them)", usable ? "made again" : "NOT made again");
  }

  // `fresh`: every byte is written before it is read (upload and staging buffers): not zeroed
  // (CREATE_NOT_ZEROED). Zeroed, a 128 MiB upload buffer cost ~90 ms of an upkeep on the
  // submitting thread (run 1202-1200: "begin 92 ms" of 139; research vram-and-amd-features item 4).
  ComPtr<ID3D12Resource> buffer(uint64_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                                bool fresh = false) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ComPtr<ID3D12Resource> r;
    const HRESULT made = device->CreateCommittedResource(&hp, fresh ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED : D3D12_HEAP_FLAG_NONE, &bd,
                                                         state, nullptr, IID_PPV_ARGS(&r));
    if (r) count_host_memory(HostMemoryKind::Buffer, r.Get());
    if (!r) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("gpu: no %s buffer of %s for the bindings (0x%08lx; the device's removed reason 0x%08lx)",
             type == D3D12_HEAP_TYPE_UPLOAD ? "upload" : "GPU", format_bytes(size).c_str(), static_cast<unsigned long>(made),
             static_cast<unsigned long>(device->GetDeviceRemovedReason()));
      }
    }
    if (r) r->SetName(type == D3D12_HEAP_TYPE_UPLOAD ? L"bindings upload" : type == D3D12_HEAP_TYPE_READBACK ? L"bindings readback" : L"bindings table");
    return r;
  }

  void add_sampler(const uint32_t w[4]) {
    for (const auto& s : sampler_bindings) {
      if (std::equal(s.words, s.words + 4, w)) return;
    }
    bool compare = false;
    const D3D12_SAMPLER_DESC d = sampler_from(w, compare);
    // S#s whose host samplers are the same share one heap slot (the title's S# words differ in
    // fields the host does not take; one slot each filled the 2,048-slot heap, and every sample
    // through an S# not added after that read zeros: the final upscale's input among them).
    uint32_t index = UINT32_MAX;
    for (const auto& [desc, slot] : sampler_slots) {
      if (std::memcmp(&desc, &d, sizeof d) == 0) {
        index = slot;
        break;
      }
    }
    if (index == UINT32_MAX) {
      if (next_sampler >= 2048) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 4) logf("gpu: the sampler heap is full (2,048 distinct samplers): an S# not added");
        return;
      }
      D3D12_CPU_DESCRIPTOR_HANDLE h = samplers->GetCPUDescriptorHandleForHeapStart();
      h.ptr += SIZE_T{next_sampler} * sampler_step;
      device->CreateSampler(&d, h);
      index = next_sampler++;
      sampler_slots.emplace_back(d, index);
    }
    shader::SamplerBinding b;
    std::copy(w, w + 4, b.words);
    b.index = index;
    b.flags = compare ? shader::kSamplerCompare : 0u;
    sampler_bindings.push_back(b);
    table_dirty = true;
  }
  std::vector<std::pair<D3D12_SAMPLER_DESC, uint32_t>> sampler_slots;  // the host samplers made, by heap slot

  // Reads the misses the GPU queued last time: samplers are added; unknown images are counted.
  // The T#s shaders used that no texture was made for (they read zeros): how many times each was
  // seen missing. Every 5 s a census by kind (type, first mip, slices), with examples: only plain
  // 2D textures of one slice from mip 0 are made from title memory (texture_from_descriptor);
  // arrays, cubes, 3D textures and views from a later mip are not (the dark world, 2026-12-02).
  std::map<std::array<uint32_t, 8>, uint64_t> not_made;
  uint64_t not_made_logged_at = 0;
  int not_made_lines = 0;
  void report_not_made() {
    const uint64_t now = GetTickCount64();
    if (not_made.empty() || now - not_made_logged_at < 5000 || not_made_lines >= 40) return;
    not_made_logged_at = now;
    ++not_made_lines;
    static const char* const kTypes[16] = {"buffer", "?1", "?2", "?3", "?4", "?5", "?6", "?7",
                                           "1D", "2D", "3D", "cube", "1D array", "2D array", "2D MSAA", "2D MSAA array"};
    std::map<std::string, std::pair<uint64_t, uint64_t>> kinds;  // kind -> (distinct T#s, times missed)
    for (const auto& [w, n] : not_made) {
      const uint32_t type = w[3] >> 28, base = (w[3] >> 12) & 15;
      const uint32_t slices = (w[4] & 0x1FFF) + 1;
      const std::string kind = std::string(kTypes[type]) + (base ? ", from mip " + std::to_string(base) : "") +
                               (type != 10 && slices > 1 ? ", " + std::to_string(slices) + " slices" : "");
      auto& k = kinds[kind];
      ++k.first;
      k.second += n;
    }
    std::string text;
    for (const auto& [kind, c] : kinds) text += " [" + kind + ": " + std::to_string(c.first) + " T#s, missed " + std::to_string(c.second) + "x]";
    logf("gpu: textures shaders read but we never made (they read zeros), %zu T#s:%s", not_made.size(), text.c_str());
    // The most missed, decoded.
    std::vector<std::pair<uint64_t, const std::array<uint32_t, 8>*>> most;
    for (const auto& [w, n] : not_made) most.push_back({n, &w});
    std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t k = 0; k < most.size() && k < (not_made_lines <= 2 ? 24u : 8u); ++k) {
      const auto& w = *most[k].second;
      const uint64_t address = (uint64_t{w[0]} | (uint64_t{w[1] & 0xFF} << 32)) << 8;
      logf("gpu:   not made: %s %ux%u x%u, format %u, mips %u-%u, mode %u, at 0x%llx: missed %llux (T# %08x %08x %08x %08x %08x %08x %08x %08x)",
           kTypes[w[3] >> 28], ((((w[2] & 0x3FFF) << 2) | (w[1] >> 30)) + 1), ((w[2] >> 14) & 0xFFFF) + 1, (w[4] & 0x1FFF) + 1,
           (w[1] >> 20) & 0x1FF, (w[3] >> 12) & 15, (w[3] >> 16) & 15, (w[3] >> 20) & 31, static_cast<unsigned long long>(address),
           static_cast<unsigned long long>(most[k].first), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
  }

  void take_misses() {
    if (readback_state != Readback::in_flight || !present::host_gpu()->done(readback_fence)) return;
    readback_state = Readback::idle;
    const uint8_t* p = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) return;
    uint32_t written = 0;
    std::memcpy(&written, p + 24, 4);
    written = std::min(written, misses_capacity);
    static std::atomic<int> unknown_images{0};
    for (uint32_t k = 0; k < written; ++k) {
      uint32_t r[12];
      std::memcpy(r, p + 32 + size_t{k} * 48, sizeof r);
      // An all-zero T# is the console's null texture (reads give zero, as ours do): not a miss.
      const bool null_image = r[0] == 1 && !(r[4] | r[5] | r[6] | r[7] | r[8] | r[9] | r[10] | r[11]);
      if (r[0] == 2) add_sampler(r + 4);
      else if (null_image) {
      } else if (r[0] == 1 && add_from_descriptor(r + 4)) {
      } else if (r[0] == 3 || r[0] == 4) {
        // A program built with lookup guards (diagnosis) found a view or sampler index past its
        // heap in the table's entry for this T# or S# (entry: srv, alt, uav, flags).
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
          logf("gpu: GUARD: a %s lookup gave an index past its heap: T# %08x %08x %08x %08x, entry %u %u %u flags %08x",
               r[0] == 3 ? "texture" : "sampler", r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]);
        }
      } else if (r[0] == 5) {
        // A program built with slot guards found the entry for this T# naming a view slot not in
        // use (AMERICAS_SLOT_CHECK): what the slot held last.
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
          std::string last;
          for (const uint32_t s : {r[8], r[9], r[10]}) {
            auto it = released.find(s);
            if (it == released.end()) continue;
            last += " slot " + std::to_string(s) + " held the texture at 0x" + hex(it->second.address) + " (dropped at frame " +
                    std::to_string(it->second.dropped) + " for reason " + std::to_string(it->second.why) + ", given back at frame " +
                    std::to_string(it->second.released) + ");";
          }
          logf("gpu: GUARD: a freed view slot in the entry of T# %08x %08x %08x %08x: srv %u alt %u uav %u flags %08x (frame %llu);%s",
               r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], static_cast<unsigned long long>(frames),
               last.empty() ? " never given back before" : last.c_str());
        }
      } else if (r[0] == 1) {
        if (unknown_images.fetch_add(1) < 8) {
          logf("gpu: a shader used a texture we did not make (T# %08x %08x %08x %08x %08x %08x %08x %08x)", r[4], r[5], r[6], r[7],
               r[8], r[9], r[10], r[11]);
        }
        std::array<uint32_t, 8> key;
        std::copy(r + 4, r + 12, key.begin());
        ++not_made[key];
      }
    }
    report_not_made();
    D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
  }

  // A texture the title described itself (it wrote the T# into memory, no view call of ours):
  // made from the descriptor's own fields.
  bool add_from_descriptor(const uint32_t words[8]) {
    for (const auto& i : images) {
      if (std::equal(i.words, i.words + 8, words)) return true;
    }
    {
      // A T# into a depth texture's planes (the title writes or reads them through descriptors
      // it builds itself): said once per T#, with what it describes.
      const uint64_t at = (uint64_t{words[0]} | (uint64_t{words[1] & 0xFF} << 32)) << 8;
      uint64_t base = 0;
      if (const void* depth = host_depth_covering(at, &base)) {
        static std::mutex seen_lock;
        static std::set<std::array<uint32_t, 8>> seen;
        std::array<uint32_t, 8> key{};
        std::copy(words, words + 8, key.begin());
        std::lock_guard g(seen_lock);
        if (seen.size() < 64 && seen.insert(key).second) {
          logf("gpu: a title T# into depth texture #%04llx (at 0x%llx): +0x%llx, type %u, image format %u, %ux%u, mode %u: %08x %08x %08x %08x %08x "
               "%08x %08x %08x",
               static_cast<unsigned long long>((reinterpret_cast<uint64_t>(depth) >> 4) & 0xFFFF), static_cast<unsigned long long>(base),
               static_cast<unsigned long long>(at - base), words[3] >> 28, (words[1] >> 20) & 0x1FF,
               ((((words[2] & 0x3FFF) << 2) | (words[1] >> 30)) + 1), ((words[2] >> 14) & 0xFFFF) + 1, (words[3] >> 20) & 31, words[0],
               words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
        }
      }
    }
    D3D12_RESOURCE_DESC desc{};
    uint64_t address = 0;
    TextureLayout layout;
    if (!texture_from_descriptor(words, desc, address) || !texture_layout(desc, layout)) return false;
    // A thick volume's mips in its tail are not laid out: the texture has the mips above it (reads
    // of smaller mips clamp to the smallest made).
    if (layout.thick && layout.mips < desc.MipLevels) desc.MipLevels = static_cast<UINT16>(layout.mips);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = desc.Format;
    // A T# of a depth texture's depth plane (its memory's start, the plane's size): its colour
    // twin, which shaders write (the lighting's material classes into its D16S8) and the plane
    // pass (list.cpp) draws into the depth texture. Made from title memory instead, the writes
    // were dropped and the light passes, testing "equal" against the plane, drew nothing.
    // Of several textures the title placed at this memory (shadow maps of different sizes), the
    // one of the T#'s size.
    if (const void* gpu = gpu_texture_at_sized(address, desc.Width, desc.Height)) {
      D3D12_RESOURCE_DESC rd{};
      if (resource_memory(gpu, &rd, nullptr) && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && rd.Width == desc.Width &&
          rd.Height == desc.Height) {
        if (ID3D12Resource* twin = host_depth_twin(gpu)) {
          const size_t before = images.size();
          add_texture(this, desc, view, address, words, twin, layout);
          // Its reads (loads and samples) from the depth texture itself: what draws wrote there
          // (shadow maps are drawn, never written by shaders: read through the twin they were
          // empty and everything nearer than the shadows' end was dark). Writes stay on the twin,
          // which the plane pass draws into the depth texture before it is drawn into again.
          if (images.size() > before) read_depth_itself(this, images.back(), gpu, view);
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
            logf("gpu: a title T# of depth texture #%04llx's plane (%llux%u, format %u as %u): its twin%s",
                 static_cast<unsigned long long>((reinterpret_cast<uint64_t>(gpu) >> 4) & 0xFFFF), static_cast<unsigned long long>(desc.Width),
                 desc.Height, rd.Format, desc.Format, images.size() > before ? "" : " (not bound)");
          }
          return images.size() > before;
        }
      }
    }
    const size_t before = images.size();
    add_texture(this, desc, view, address, words, nullptr, layout);
    static std::atomic<int> told{0};
    if (images.size() > before && told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("gpu: texture from the title's own descriptor: %llux%u, %u mips, format %u, mode %u, at 0x%s",
           static_cast<unsigned long long>(desc.Width), desc.Height, desc.MipLevels, desc.Format, layout.swizzle_mode,
           hex(address).c_str());
    }
    return images.size() > before;
  }

  // A texture's upload in three steps: begin_upload (under the lock: watched, its upload buffer
  // mapped), fill_upload (its bytes read and detiled into that buffer: no shared state, so the
  // textures of an upkeep are filled in parallel), end_upload (under the lock: the copies recorded).
  struct Upload {
    Texture* t = nullptr;
    ComPtr<ID3D12Resource> up;
    uint8_t* p = nullptr;
    UINT subs = 0;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp;
    std::vector<UINT> rows;
    std::vector<UINT64> row_bytes;
    bool hash = false;  // not watched: its checksum is taken while it is read
    bool gpu = false;   // read and detiled on the GPU into the upkeep's staging buffer (fp's offsets)
    bool shared = false;  // in the upkeep's one upload buffer (fp's offsets): mapped and retired once, not by this upload
    std::vector<UINT> which;  // gpu: the subresources uploaded (those over the dirty range)
  };

  // gpu: its footprints placed in the upkeep's staging buffer from *staging_end on (moved past
  // them), no upload buffer of its own.
  // cpu_end: its footprints placed in the upkeep's one upload buffer from *cpu_end on (moved past
  // them), made and mapped once for all (a committed buffer an upload cost ~0.9 ms each: 559 ms of
  // one world upkeep for 647 textures, run 1202-0315).
  // The upkeep's time in begin_upload arming write watches (traced frames: the "begin" split).
  double begin_watch_ms = 0.0;
  bool begin_upload(Texture& t, Upload& u, bool gpu = false, uint64_t* staging_end = nullptr, uint64_t* cpu_end = nullptr) {
    t.dirty = false;
    // Watched before it is read: a write from here on is seen.
    static const bool watch = GetEnvironmentVariableA("AMERICAS_NO_WRITE_WATCH", nullptr, 0) == 0;
    LARGE_INTEGER w0{}, w1{};
    const bool traced = frame_traced();
    if (traced) QueryPerformanceCounter(&w0);
    t.watch_ranges.clear();
    t.watched = watch && gpu_write_ranges(t.address, t.size, t.watch_ranges) &&
                std::all_of(t.watch_ranges.begin(), t.watch_ranges.end(),
                            [](const auto& r) { return mem::watch_writes(r.first, r.second - r.first); });
    if (traced) {
      QueryPerformanceCounter(&w1);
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
      for (UINT k = 0; k < u.subs; ++k) {
        const SubresourceLayout& sl = t.layout.subresources[k];
        const uint64_t span = sl.in_tail ? t.layout.block_bytes : std::max<uint64_t>(sl.size, 1);
        if (!(sl.offset < hi && lo < sl.offset + span)) continue;
        UINT64 one = 0;
        at = align_up(at, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        device->GetCopyableFootprints(&hd, k, 1, at, &u.fp[k], &u.rows[k], &u.row_bytes[k], &one);
        at += one;
        u.which.push_back(k);
      }
      t.dirty_lo = 0;
      t.dirty_hi = UINT64_MAX;
      *staging_end = at;
      u.gpu = true;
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

  static void fill_upload(Upload& u) {
    const Texture& t = *u.t;
    if (u.hash) u.t->checksum = checksum_of(t.address, t.size);
    if (u.gpu) return;
    uint8_t* const p = u.p;
    const auto& fp = u.fp;
    const auto& rows = u.rows;
    const auto& row_bytes = u.row_bytes;
    const int log2_bytes = element_log2(t.layout.element_bytes);
    const bool detile = t.layout.swizzle_mode == kSw4kS && log2_bytes >= 0;
    std::vector<uint8_t> tiled;
    for (UINT k = 0; k < u.subs; ++k) {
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

  void end_upload(ID3D12GraphicsCommandList* list, Upload& u) {
    if (!u.up) return;
    if (!u.shared) u.up->Unmap(0, nullptr);
    Texture& t = *u.t;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {t.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    for (UINT k = 0; k < u.subs; ++k) {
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

  // AMERICAS_PROBE_R32=1 (diagnosis): a small R32_FLOAT texture's first mip as title memory holds
  // it when it is uploaded (the game's CPU-made occlusion depth pyramids are such textures): the
  // range of its values and how many are 0, logged for its first uploads. Linear layouts only.
  std::map<uint64_t, uint32_t> probed;
  void probe_r32(const Texture& t) {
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

  // The uploads read on the GPU (Upload::gpu), recorded into the upkeep list: each subresource
  // detiled into `staging` by the upload program, then the staging buffer copied into the textures.
  void record_gpu_uploads(ID3D12GraphicsCommandList* list, std::vector<Upload>& uploads, ID3D12Resource* staging) {
    ID3D12DescriptorHeap* heaps[] = {translated_shader_heap(), sampler_heap()};
    list->SetDescriptorHeaps(2, heaps);
    D3D12_RESOURCE_BARRIER sb{};
    sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    sb.Transition = {staging, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &sb);
    list->SetComputeRootSignature(translated_split_root_signature());
    list->SetComputeRootUnorderedAccessView(1, table->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, staging->GetGPUVirtualAddress());
    list->SetPipelineState(upload_texels_pipeline());
    std::vector<D3D12_RESOURCE_BARRIER> to_copy, back;
    for (const Upload& u : uploads) {
      if (!u.gpu || u.which.empty()) continue;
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
        const uint64_t src = t.address + s.offset;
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
    sb.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    sb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy.push_back(sb);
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

  // Fills the uploads, several threads at once (the CPU's other cores were idle while one thread
  // detiled up to 64 MiB a submission, 100-230 ms in the world).
  static void fill_uploads(std::vector<Upload>& uploads) {
    const size_t n = uploads.size();
    if (n <= 1) {
      for (Upload& u : uploads) fill_upload(u);
      return;
    }
    upload_workers().run(n, [&](size_t i) { fill_upload(uploads[i]); });  // made once (UploadWorkers)
  }

  // Textures whose memory changed since their upload are uploaded again. Live ones (new, or
  // changed lately: video frames, glyph atlases) are checked at every submission, right before
  // the title's lists run (check_live), so what the title wrote before submitting is what they
  // read. The others are checked by the watcher, a thread of its own: each round hashes up to
  // kRoundBytes of them in turn with the lock released, then sleeps a little; the whole set
  // (420 MiB in the menus) goes by in about 200 ms. A texture it finds changed turns live.
  static constexpr uint64_t kRoundBytes = 48ull << 20;
  size_t next_check = 0;
  struct Watched {
    size_t index;
    uint64_t address, size, checksum, now;
  };

  void watch() {
    std::vector<Watched> round;
    for (;;) {
      round.clear();
      {
        std::lock_guard g(lock);
        const size_t count = textures.size();
        uint64_t budget = kRoundBytes;
        for (size_t n = 0; n < count && budget; ++n) {
          const size_t i = next_check++ % count;
          const Texture& t = textures[i];
          if (t.dirty || t.watched || !t.resource || t.quiet <= kLiveRounds) continue;
          budget -= std::min(t.size, budget);
          round.push_back({i, t.address, t.size, t.checksum, 0});
        }
      }
      for (Watched& w : round) w.now = checksum_of(w.address, w.size);
      {
        std::lock_guard g(lock);
        for (const Watched& w : round) {
          // Textures may have been dropped meanwhile: the index must still name this one.
          if (w.index >= textures.size() || textures[w.index].address != w.address || textures[w.index].size != w.size) continue;
          Texture& t = textures[w.index];
          if (t.dirty || t.watched || t.checksum != w.checksum) continue;  // uploaded again meanwhile
          if (w.now != w.checksum) {
            t.mark_whole();
            t.why = kWhyWatcher;
            t.quiet = 0;
          }
        }
      }
      Sleep(round.empty() ? 50 : 12);
    }
  }

  // At a submission, under the lock: watched textures the title wrote, and live ones whose
  // memory changed, are marked.
  std::vector<std::pair<uint64_t, uint64_t>> written_ranges;
  void check_live() {
    // Watched textures the title wrote.
    written_ranges.clear();
    mem::take_written(written_ranges);
    for (const auto& [first, end] : written_ranges) {
      lazy_pool_range_written(first, end - first);  // the GPU's copies of lazy-pool pages there too
      for (Texture& t : textures) {
        if (t.watched && std::any_of(t.watch_ranges.begin(), t.watch_ranges.end(),
                                     [&](const auto& r) { return r.first < end && first < r.second; })) {
          t.watched = false;
          t.mark_whole();
          t.why = kWhyWatched;
        }
      }
    }
    // At most kLiveBytes hashed a submission, the textures taken in turn: in the world thousands
    // are new (live) at once, and hashing them all at every submission, under the lock, held each
    // submission (and the storage threads' writes, which wait for the lock) for seconds: a frame
    // every 4-6 s with the GPU idle.
    //
    // The live textures' checksums, taken by pick_live and hashed without the lock
    // (upkeep_for_submission): a texture changed or dropped meanwhile is left for a later check.
    for (const Watched& w : live_picks) {
      if (w.index >= textures.size() || textures[w.index].address != w.address || textures[w.index].size != w.size) continue;
      Texture& t = textures[w.index];
      if (t.dirty || t.watched || !t.resource || t.checksum != w.checksum) continue;
      if (w.now != w.checksum) {
        t.mark_whole();
        t.why = kWhyLive;
        t.quiet = 0;
      } else {
        ++t.quiet;
      }
    }
    live_picks.clear();
  }

  // Under the lock, before the upkeep: the live textures to hash at this submission (hashed
  // without the lock, then applied by check_live). Hashed under it, up to 160 MiB a submission
  // held the lock ~4 ms each time, and the title's threads making views waited for it (a game
  // render thread 28 % in bind_texture_view's lock, run 1202-0416).
  //
  // First the hot ones: changed at one of their last kHotChecks checks (a video's planes, a
  // glyph atlas being filled), every one of them at every submission, up to kHotBytes. Taken
  // in turn with the rest, a video's frame buffers (9 planes, 36 MiB, in turn with hundreds of
  // new textures while the world loads) were often seen changed only after the frame drew
  // them: a buffer showed the frame it held three frames before, the picture stepping back and
  // forth.
  std::vector<Watched> live_picks;
  void pick_live(std::vector<Watched>& picks) {
    picks.clear();
    const size_t n = textures.size();
    uint64_t hot_budget = kHotBytes;
    for (size_t i = 0; i < n; ++i) {
      const Texture& t = textures[i];
      if (t.dirty || t.watched || !t.resource || t.quiet >= kHotChecks || t.size > hot_budget) continue;
      hot_budget -= t.size;
      picks.push_back({i, t.address, t.size, t.checksum, 0});
    }
    uint64_t budget = kLiveBytes;
    size_t visited = 0;
    for (; visited < n && budget; ++visited) {
      const size_t i = (live_next + visited) % n;
      const Texture& t = textures[i];
      if (t.dirty || t.watched || !t.resource || t.quiet > kLiveRounds || t.quiet < kHotChecks) continue;
      budget -= std::min(t.size, budget);
      picks.push_back({i, t.address, t.size, t.checksum, 0});
    }
    live_next = n ? (live_next + visited) % n : 0;
  }
  void set_live_picks(std::vector<Watched>&& picks) { live_picks = std::move(picks); }
  // Uploads by what marked them (kWhy*), logged every 5 s with the textures uploaded most.
  uint64_t why_uploads[kWhyCount] = {}, why_bytes[kWhyCount] = {};
  uint64_t why_logged_at = 0;
  int why_lines = 0;
  void log_upload_reasons() {
    const uint64_t now = GetTickCount64();
    if (!why_logged_at) why_logged_at = now;
    if (now - why_logged_at < 5000) return;
    why_logged_at = now;
    uint64_t total = 0;
    for (uint64_t n : why_uploads) total += n;
    if (total && why_lines++ < 40) {
      std::string line;
      for (int k = 0; k < kWhyCount; ++k) {
        if (why_uploads[k]) line += std::string(line.empty() ? "" : ", ") + kWhyNames[k] + " " + std::to_string(why_uploads[k]) + " (" + format_bytes(why_bytes[k]) + ")";
      }
      logf("bindings: uploads in 5 s by what marked them: %s; %zu textures", line.c_str(), textures.size());
      std::vector<const Texture*> most;
      for (const Texture& t : textures) {
        if (t.uploads_lately >= 3) most.push_back(&t);
      }
      std::sort(most.begin(), most.end(), [](const Texture* a, const Texture* b) { return a->uploads_lately * a->size > b->uploads_lately * b->size; });
      for (size_t k = 0; k < most.size() && k < 10; ++k) {
        const Texture& t = *most[k];
        logf("bindings:   0x%llx %s %llux%llu fmt %u mips %u: %u uploads, last by %s%s", static_cast<unsigned long long>(t.address),
             format_bytes(t.size).c_str(), static_cast<unsigned long long>(t.desc.Width), static_cast<unsigned long long>(t.desc.Height),
             static_cast<unsigned>(t.desc.Format), static_cast<unsigned>(t.desc.MipLevels), t.uploads_lately, kWhyNames[t.why],
             t.watched ? ", watched" : "");
      }
    }
    for (Texture& t : textures) t.uploads_lately = 0;
    std::fill(std::begin(why_uploads), std::end(why_uploads), 0);
    std::fill(std::begin(why_bytes), std::end(why_bytes), 0);
  }
  static constexpr uint64_t kLiveBytes = uint64_t{32} << 20;
  static constexpr uint32_t kHotChecks = 8;
  static constexpr uint64_t kHotBytes = uint64_t{128} << 20;
  static constexpr uint64_t kUploadPerSubmission = uint64_t{64} << 20;
  static constexpr uint64_t kGpuUploadPerSubmission = uint64_t{256} << 20;
  size_t live_next = 0;

  // The uploads' own lists, run ahead of the title's in the same submission; each reused once
  // the GPU is past it.
  struct UploadList {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t fence = kPending;
  };
  std::vector<UploadList> upload_lists;

  // Resources the GPU is done with, released on a thread of their own: releasing a committed
  // resource takes ~0.2 ms in the driver, and the upkeep released thousands on the submitting
  // thread (reclaim 193-499 ms of a world upkeep, run 1202-0315).
  static void release_later(std::vector<ComPtr<ID3D12Resource>>&& dead) {
    if (dead.empty()) return;
    static std::mutex lock;
    static std::condition_variable wake;
    static std::vector<ComPtr<ID3D12Resource>> queue;
    static std::once_flag started;
    std::call_once(started, [] {
      std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
          std::vector<ComPtr<ID3D12Resource>> now;
          {
            std::unique_lock g(lock);
            wake.wait(g, [] { return !queue.empty(); });
            now.swap(queue);
          }
          now.clear();  // the releases, off the submitting thread
        }
      }).detach();
    });
    {
      std::lock_guard g(lock);
      for (auto& r : dead) queue.push_back(std::move(r));
    }
    wake.notify_one();
  }

  // Lets go of the buffers the GPU is done with; logs the ones waiting as they grow.
  void reclaim() {
    present::HostGpu* gpu = present::host_gpu();
    std::vector<ComPtr<ID3D12Resource>> dead;
    std::erase_if(retired, [this, gpu, &dead](Retired& r) {
      if (r.fence == kPending || !gpu->done(r.fence)) return false;
      recycle(r.resource);
      if (r.resource) dead.push_back(std::move(r.resource));  // not kept for reuse: released on its own thread
      return true;
    });
    std::erase_if(version_uploads, [this, gpu](const VersionUpload& v) {
      if (v.fence == kPending || !gpu->done(v.fence)) return false;
      version_done = std::max(version_done, v.version);
      return true;
    });
    const uint64_t oldest_held = oldest_held_list_epoch();
    uint64_t signalled = 0;
    for (auto it = evicted.begin(); it != evicted.end();) {
      // The title's textures (overlapped, or over the budget) are reached only through the binding
      // table: once the GPU has run a table version without one, no work it runs later finds it
      // (upkeeps run in submission order, so tables only move forward), and the fence covers the
      // work in flight. Render targets and their copies are also named by lists directly (copies):
      // those wait 3 frames and for held lists recorded before the drop as well. (Waiting 3 frames
      // for every texture held ~12,000 dropped ones at the world load, frames seconds apart there,
      // and ran the process into its memory cap.)
      const bool by_table_only = it->why == 1 || it->why == 2;
      // No frame wait for those: at the world load frames are seconds apart, and a 2-frame wait
      // (tried 2026-12-02) kept ~600 MiB "on its way out" while the budget refused new textures
      // (it counts what is leaving) and video memory spilled into shared memory until the run's
      // commit cap (run 1202-2243). The lost devices it was meant for were 868f80d5 running past
      // the GPU timeout (5 s a call), not releases. Never a wait for held lists without bound
      // either (run 1202-2046: 3.7 GiB never freed, the driver hung).
      const bool unnamed = by_table_only || (frames >= it->frame + 3 && oldest_held > it->epoch);
      if (!it->fence && version_done >= it->version && unnamed) {
        if (!signalled) signalled = gpu->signal();  // one fence for all that go now
        it->fence = signalled;
      }
      if (it->fence && gpu->done(it->fence)) {
        if (it->view) {
          release_view_slot(it->view);
          if (slot_check()) released[it->view] = {it->address, it->frame, frames, it->why};
        }
        if (it->resource) dead.push_back(std::move(it->resource));
        it = evicted.erase(it);
      } else {
        ++it;
      }
    }
    static size_t told = 64;
    if (retired.size() >= told) {
      uint64_t bytes = 0, pending = 0;
      for (const Retired& r : retired) {
        bytes += r.resource ? r.resource->GetDesc().Width : 0;
        pending += r.fence == kPending;
      }
      logf("bindings: %zu buffers waiting for the GPU (%llu MiB, %llu not yet submitted)", retired.size(),
           static_cast<unsigned long long>(bytes >> 20), static_cast<unsigned long long>(pending));
      told *= 2;
    }
    release_later(std::move(dead));
  }

  // The upkeep list of a submission, open (begin_upkeep), then filled and closed (end_upkeep):
  // the page table's changes go in between, under the GPU memory's lock and not ours.
  ID3D12GraphicsCommandList* begin_upkeep() {
    if (!usable) return nullptr;
    present::HostGpu* gpu = present::host_gpu();
    UploadList* u = nullptr;
    for (UploadList& c : upload_lists) {
      if (c.fence != kPending && gpu->done(c.fence)) {
        u = &c;
        break;
      }
    }
    if (u) {
      if (FAILED(u->allocator->Reset()) || FAILED(u->list->Reset(u->allocator.Get(), nullptr))) return nullptr;
    } else {
      UploadList c;
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c.allocator))) ||
          FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.allocator.Get(), nullptr, IID_PPV_ARGS(&c.list)))) {
        return nullptr;
      }
      c.list->SetName(L"upkeep: page table, texture uploads, bindings");
      upload_lists.push_back(std::move(c));
      u = &upload_lists.back();
    }
    u->fence = kPending;
    return u->list.Get();
  }

  ID3D12CommandList* end_upkeep(ID3D12GraphicsCommandList* list) {
    UploadList* u = nullptr;
    for (UploadList& c : upload_lists) {
      if (c.list.Get() == list) u = &c;
    }
    if (!u) return nullptr;
    const bool traced = frame_traced();
    LARGE_INTEGER t[8] = {};
    if (traced) QueryPerformanceCounter(&t[0]);
    reclaim();
    if (traced) QueryPerformanceCounter(&t[1]);
    apply_title_writes();
    if (traced) QueryPerformanceCounter(&t[2]);
    const size_t textures_before = textures.size();
    take_misses();  // textures they add are uploaded below, and in the table
    if (traced) QueryPerformanceCounter(&t[3]);
    check_live();
    if (traced) QueryPerformanceCounter(&t[4]);
    recording = list;
    // Upload memory (system memory, one buffer an upload) waiting for the GPU is bounded: past
    // kUploadBudget the remaining textures stay dirty for a later submission. Unbounded, it
    // reached gigabytes while the GPU was busy, and the process's commit with it.
    // AMERICAS_UPLOAD_BUDGET_MB: another budget (diagnosis runs that need the shared memory).
    static const uint64_t budget = [] {
      char text[16] = {};
      const uint64_t mb = GetEnvironmentVariableA("AMERICAS_UPLOAD_BUDGET_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) : 0;
      return mb ? mb << 20 : kUploadBudget;
    }();
    uint64_t in_flight = 0;
    for (const Retired& r : retired) in_flight += r.bytes;
    size_t deferred = 0;
    // And at most kUploadPerSubmission of them in one upkeep: each is read and detiled on the CPU
    // under the lock, and the submission waits for it.
    // On the GPU (gpu_uploads_on) the CPU only takes checksums: kGpuUploadPerSubmission.
    uint64_t this_upkeep = 0, staging_end = 0, cpu_end = 0;
    size_t uploaded = 0;
    std::vector<Upload> uploads;
    const bool on_gpu = gpu_uploads_on() && table;
    const uint64_t per_upkeep = on_gpu ? kGpuUploadPerSubmission : kUploadPerSubmission;
    for (Texture& tex : textures) {
      if (!tex.dirty || !tex.resource) continue;
      if (in_flight >= budget || this_upkeep >= per_upkeep) {
        ++deferred;
        continue;
      }
      Upload& up = uploads.emplace_back();
      const uint64_t staging_before = staging_end, cpu_before = cpu_end;
      if (!begin_upload(tex, up, on_gpu && !tex.layout.thick && gpu_sees(tex.address, tex.size), &staging_end, &cpu_end)) {
        uploads.pop_back();
        continue;
      }
      this_upkeep += tex.size;
      in_flight += up.gpu ? staging_end - staging_before : cpu_end - cpu_before;
      ++uploaded;
      why_uploads[tex.why] += 1;
      why_bytes[tex.why] += tex.size;
      ++tex.uploads_lately;
    }
    log_upload_reasons();
    // The upkeep's one upload buffer for the uploads read on the CPU, mapped once.
    ComPtr<ID3D12Resource> shared;
    if (cpu_end) {
      uint8_t* mapped = nullptr;
      shared = upload_buffer(cpu_end);
      if (!shared || FAILED(shared->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) {
        shared.Reset();
        for (Upload& each : uploads) {
          if (each.shared) each.t->mark_whole();  // tried again at the next upkeep
        }
        std::erase_if(uploads, [](const Upload& each) { return each.shared; });
      } else {
        for (Upload& each : uploads) {
          if (!each.shared) continue;
          each.up = shared;
          each.p = mapped;
        }
      }
    }
    LARGE_INTEGER u0{}, u1{};
    if (traced) QueryPerformanceCounter(&u0);
    fill_uploads(uploads);
    if (traced) QueryPerformanceCounter(&u1);
    if (staging_end) {
      ComPtr<ID3D12Resource> staging = staging_buffer(staging_end);
      if (staging) {
        record_gpu_uploads(list, uploads, staging.Get());
        const uint64_t bytes = staging->GetDesc().Width;
        retired.push_back({kPending, recording, std::move(staging), bytes});
      } else {
        for (Upload& each : uploads) {
          if (each.gpu) each.t->mark_whole();  // tried again at the next upkeep
        }
      }
    }
    for (Upload& each : uploads) end_upload(list, each);
    if (shared) {
      shared->Unmap(0, nullptr);
      const uint64_t bytes = shared->GetDesc().Width;
      retired.push_back({kPending, recording, std::move(shared), bytes});
    }
    if (traced) QueryPerformanceCounter(&t[5]);
    if (deferred) {
      ++uploads_deferred;
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("bindings: %zu texture uploads wait for the GPU (%s of uploads in flight)", deferred, format_bytes(in_flight).c_str());
      }
    }
    flush(list);  // the table after the textures it views, or the misses' readback
    if (traced) {
      QueryPerformanceCounter(&t[6]);
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      const auto ms = [&](int a, int b) { return 1000.0 * static_cast<double>(t[b].QuadPart - t[a].QuadPart) / static_cast<double>(f.QuadPart); };
      const auto span = [&](const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
        return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
      };
      trace_frame_event("upkeep: reclaim %.3f ms, title writes %.3f, misses %.3f (%zu textures made), live check %.3f, uploads %.3f (%zu, %s; %zu wait; "
                        "begin %.3f (write watches %.3f), fill %.3f, record %.3f), table %.3f",
                        ms(0, 1), ms(1, 2), ms(2, 3), textures.size() - std::min(textures.size(), textures_before), ms(3, 4), ms(4, 5), uploaded,
                        format_bytes(this_upkeep).c_str(), deferred, span(t[4], u0), begin_watch_ms, span(u0, u1), span(u1, t[5]), ms(5, 6));
      begin_watch_ms = 0.0;
    }
    if (FAILED(list->Close())) {
      u->fence = 0;  // reusable; what was recorded into it is redone at the next upkeep
      table_dirty = true;
      if (readback_state == Readback::recorded && readback_list == list) readback_state = Readback::idle;
      return nullptr;
    }
    return list;
  }

  // The title writes noted since the last upkeep (notify_title_write): the textures there are
  // uploaded again. Textures sorted by address are searched for each write.
  // Writes the GPU makes (live: its copies, page mappings) are noted when recorded, before the
  // GPU has run them; uploaded at once, a texture was read before the write and again after it
  // (3-4 uploads a texture while the world loads). They are applied at the upkeep after next,
  // whose submission follows the one that runs them.
  std::vector<TitleWrite> held_gpu_writes;
  void apply_title_writes() {
    std::vector<TitleWrite> writes, later;
    {
      std::lock_guard g(g_title_writes_lock);
      writes.swap(g_title_writes);
    }
    for (TitleWrite& w : writes) {
      if (w.live) later.push_back(w);
    }
    std::erase_if(writes, [](const TitleWrite& w) { return w.live; });
    writes.insert(writes.end(), held_gpu_writes.begin(), held_gpu_writes.end());
    held_gpu_writes.swap(later);
    if (writes.empty() || textures.empty()) return;
    std::vector<std::pair<uint64_t, Texture*>> by_end;  // (end, texture), sorted by end
    by_end.reserve(textures.size());
    for (Texture& t : textures) by_end.emplace_back(t.address + t.size, &t);
    std::sort(by_end.begin(), by_end.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    uint64_t largest = 0;
    for (const Texture& t : textures) largest = std::max(largest, t.size);
    for (const TitleWrite& w : writes) {
      // Textures ending after the write starts, and starting before it ends (none starts more than
      // `largest` before its end).
      auto it = std::upper_bound(by_end.begin(), by_end.end(), w.address, [](uint64_t a, const auto& e) { return a < e.first; });
      for (; it != by_end.end(); ++it) {
        Texture& t = *it->second;
        if (it->first >= w.end + largest) break;
        if (t.address < w.end && w.address < t.address + t.size) {
          t.mark_range(w.address, w.end);
          t.last_use = frames;
          t.why = w.live ? kWhyGpuWrite : kWhyCopy;
          if (w.live) t.quiet = 0;
        }
      }
    }
  }

  // The table, made or grown to hold `bytes` (lists bind it as they record, so it exists from
  // the first). An outgrown one is kept and emptied (flush).
  bool ensure_table(uint64_t bytes) {
    if (table && table_bytes >= bytes) return true;
    const uint64_t size = std::max({bytes, table_bytes * 2, kFirstTableBytes});
    ComPtr<ID3D12Resource> grown = buffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!grown) return false;  // the old table stays (and stays dirty): tried again at the next flush
    if (table) {
      outgrown.push_back(table);
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("bindings: the table grows to %s at GPU 0x%llx", format_bytes(size).c_str(),
             static_cast<unsigned long long>(grown->GetGPUVirtualAddress()));
      }
    }
    table = std::move(grown);  // committed: zeroed, every lookup misses until the first upload
    table_bytes = size;
    g_table_address.store(table->GetGPUVirtualAddress(), std::memory_order_release);
    return true;
  }

  // The table's upkeep, recorded into `list` (the upkeep ahead of a submission; tests call it on
  // their own lists): the misses' readback, then the table when it changed (one version more).
  // The readback comes first, whether or not the table changes: there is one upkeep a submission
  // and the table changes at nearly every one while the game loads, so read only when it did not,
  // the misses were never read and the textures shaders asked for (the UI's text) never made.
  void flush(ID3D12GraphicsCommandList* list) {
    if (!usable) return;
    // Freed once the GPU has run the lists that read them.
    reclaim();
    recording = list;
    take_misses();
    std::vector<uint32_t> slot_bits;
    uint64_t slot_generation = 0;
    if (slot_check()) {
      view_slot_bits(slot_bits, &slot_generation);
      if (!slot_bits.empty() && slot_generation != slots_uploaded) table_dirty = true;
    }
    if (table && misses_capacity && readback_state == Readback::idle) read_misses(list, !table_dirty);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    if (table_dirty) {
      std::vector<uint32_t> words = shader::build_bindings(images, sampler_bindings, 256);
      if (words.empty()) return;
      if (!slot_bits.empty()) {
        words[7] = static_cast<uint32_t>(words.size() * 4);  // the slot bits' place (header word 7)
        words.insert(words.end(), slot_bits.begin(), slot_bits.end());
        slots_uploaded = slot_generation;
      }
      const uint64_t bytes = words.size() * 4;
      if (!ensure_table(bytes)) return;
      ComPtr<ID3D12Resource> up = upload_buffer(bytes);
      void* p = nullptr;
      if (!up || FAILED(up->Map(0, nullptr, &p))) return;
      std::memcpy(p, words.data(), bytes);
      up->Unmap(0, nullptr);
      // Outgrown tables lose their header (32 bytes): lists bound to them find nothing.
      constexpr uint64_t kHeaderBytes = 32;
      if (outgrown_emptied < outgrown.size() && !zeros) {
        zeros = buffer(kHeaderBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        void* z = nullptr;
        if (zeros && SUCCEEDED(zeros->Map(0, nullptr, &z))) {
          std::memset(z, 0, kHeaderBytes);
          zeros->Unmap(0, nullptr);
        } else {
          zeros.Reset();
        }
      }
      for (; zeros && outgrown_emptied < outgrown.size(); ++outgrown_emptied) {
        ID3D12Resource* old = outgrown[outgrown_emptied].Get();
        b.Transition = {old, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(old, 0, zeros.Get(), 0, kHeaderBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
      }
      misses_at = words[4];
      misses_capacity = words[5];
      b.Transition = {table.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
      list->ResourceBarrier(1, &b);
      list->CopyBufferRegion(table.Get(), 0, up.Get(), 0, bytes);
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      list->ResourceBarrier(1, &b);
      const uint64_t up_bytes = up->GetDesc().Width;
      retired.push_back({kPending, recording, std::move(up), up_bytes});
      version_uploads.push_back({++table_version, kPending, recording});
      table_dirty = false;
    }
  }

  // The misses the GPU queued so far go to the readback buffer; with `reset`, the count starts
  // again at 0 (a table upload after it starts it again anyway).
  void read_misses(ID3D12GraphicsCommandList* list, bool reset) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    const uint64_t miss_bytes = uint64_t{misses_capacity} * 48;
    if (!readback) readback = buffer(32 + miss_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    if (!readback) return;
    if (!header_upload) {
      header_upload = buffer(4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
      void* p = nullptr;
      if (!header_upload || FAILED(header_upload->Map(0, nullptr, &p))) {
        header_upload.Reset();
        return;
      }
      std::memset(p, 0, 4);
      header_upload->Unmap(0, nullptr);
    }
    b.Transition = {table.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(readback.Get(), 0, table.Get(), 0, 32);
    list->CopyBufferRegion(readback.Get(), 32, table.Get(), misses_at, miss_bytes);
    if (reset) {
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      list->ResourceBarrier(1, &b);
      list->CopyBufferRegion(table.Get(), 24, header_upload.Get(), 0, 4);
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    } else {
      b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1, &b);
    readback_state = Readback::recorded;
    readback_list = list;
  }
};

Bindings& bindings() {
  static Bindings* const b = new Bindings;
  return *b;
}

Bindings* ready() {
  Bindings& b = bindings();
  if (!b.started) b.start();
  else if (b.lost && !present::gpu_lost()) b.renew();
  return b.usable ? &b : nullptr;
}

void forget_bindings() {
  std::lock_guard g(bindings().lock);
  bindings().forget();
}

}  // namespace

// A texture view the host accepts, from the title's (host.h).
// A typeless colour format's member a view reads it as when the view names no type of its own:
// float, or unorm for the 8- and 10-bit families (D3D12 takes no typeless shader view; the
// title's views of these were refused, and shaders read zeros through them).
DXGI_FORMAT typed_member(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS: return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS: return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
  }
}

// The typeless group a format belongs to (D3D12 casts a view only within its resource's group);
// a format of no group is its own.
uint32_t format_family(DXGI_FORMAT f) {
  static constexpr std::pair<uint32_t, uint32_t> kGroups[] = {
      {1, 4}, {5, 8}, {9, 14}, {15, 18}, {19, 22}, {23, 25}, {27, 32}, {33, 38}, {39, 43}, {44, 47}, {48, 52}, {53, 59},
      {60, 64}, {70, 72}, {73, 75}, {76, 78}, {79, 81}, {82, 84}, {94, 96}, {97, 99}};
  const uint32_t n = static_cast<uint32_t>(f);
  for (const auto& [first, last] : kGroups) {
    if (n >= first && n <= last) return first;
  }
  if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
  if (f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8X8_TYPELESS;
  return n;
}

// What a texture of `f` is read as when the view asked for doesn't fit it: its depth (a depth
// format's or its typeless group's), else its typed member.
DXGI_FORMAT readable_format(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return typed_member(f);
  }
}

bool host_view_desc(ID3D12Device* device, DXGI_FORMAT resource_format, D3D12_SHADER_RESOURCE_VIEW_DESC& v, UINT mips,
                    uint32_t& image_flags) {
  resource_format = static_cast<DXGI_FORMAT>(host_format(resource_format));  // the console's own formats: the host's
  DXGI_FORMAT f = static_cast<DXGI_FORMAT>(host_format(v.Format ? v.Format : resource_format));
  UINT plane = 0;
  image_flags = shader::kImageFloat;
  // A depth texture: its depth in the one format the host reads that plane as, whatever the view
  // says (the console's 16-bit depth is 24-bit here); an 8-bit view is of its stencil (the
  // console's own plane), read on plane 1 as unsigned integers. D3D12 takes no other view of it.
  DXGI_FORMAT depth_view = DXGI_FORMAT_UNKNOWN, stencil_view = DXGI_FORMAT_UNKNOWN;
  switch (resource_format) {
    case DXGI_FORMAT_D32_FLOAT: depth_view = DXGI_FORMAT_R32_FLOAT; break;
    case DXGI_FORMAT_D16_UNORM: depth_view = DXGI_FORMAT_R16_UNORM; break;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
      depth_view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      stencil_view = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
      break;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
      depth_view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
      stencil_view = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
      break;
    default: break;
  }
  if (depth_view) {
    switch (f) {
      case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
      case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
      case DXGI_FORMAT_R8_TYPELESS:
      case DXGI_FORMAT_R8_UINT:
      case DXGI_FORMAT_R8_SINT:
      case DXGI_FORMAT_R8_UNORM:
      case DXGI_FORMAT_R8_SNORM:
        if (!stencil_view) {
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            logf("gpu: no stencil view (format %u) of depth texture format %u: it has no stencil", f, resource_format);
          }
          return false;
        }
        f = stencil_view;
        plane = 1;
        image_flags = shader::kImageUint;
        break;
      default: f = depth_view; break;
    }
  } else {
    // Another texture: depth formats in its views as their readable twins.
    switch (f) {
      case DXGI_FORMAT_D32_FLOAT:
      case DXGI_FORMAT_R32_TYPELESS: f = DXGI_FORMAT_R32_FLOAT; break;
      case DXGI_FORMAT_D16_UNORM:
      case DXGI_FORMAT_R16_TYPELESS: f = DXGI_FORMAT_R16_UNORM; break;
      default: f = typed_member(f); break;
    }
  }
  // A view D3D12 cannot cast from the texture's format is an invalid call that removes the device
  // (run 1203-0225: a T# of a depth with stencil, R32_FLOAT_X8X24, on the 32-bit depth texture
  // the title placed at the same memory, R32_TYPELESS). It reads the texture's own format.
  if (resource_format && format_family(f) != format_family(resource_format)) {
    const DXGI_FORMAT own = readable_format(resource_format);
    const bool stencil = plane == 1 || f == DXGI_FORMAT_X24_TYPELESS_G8_UINT || f == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a shader view of format %u on a texture of format %u: %s", f, resource_format,
           stencil ? "a stencil view of a texture without one, not made" : ("read as " + std::to_string(own)).c_str());
    }
    if (stencil || format_family(own) != format_family(resource_format)) return false;
    f = own;
  }
  D3D12_FEATURE_DATA_FORMAT_SUPPORT support{f, {}, {}};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
      !(support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: no shader view of format %u (texture format %u): not one the host reads", f, resource_format);
    }
    return false;
  }
  v.Format = f;
  v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  v.Texture2D = {0, mips, plane, 0.0f};
  return true;
}

uint32_t image_format(uint32_t dxgi) {
  switch (typed_member(static_cast<DXGI_FORMAT>(dxgi))) {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8_SNORM: return 2;
    case DXGI_FORMAT_R8_UINT: return 5;
    case DXGI_FORMAT_R16_UNORM: return 7;
    case DXGI_FORMAT_R16_FLOAT: return 13;
    case DXGI_FORMAT_R8G8_UNORM: return 14;
    case DXGI_FORMAT_R32_UINT: return 20;
    case DXGI_FORMAT_R32_FLOAT: return 22;
    case DXGI_FORMAT_R16G16_FLOAT: return 29;
    case DXGI_FORMAT_R11G11B10_FLOAT: return 36;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 50;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: return 56;
    case DXGI_FORMAT_R32G32_FLOAT: return 64;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 71;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 77;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 130;
    case DXGI_FORMAT_BC1_UNORM: return 169;
    case DXGI_FORMAT_BC1_UNORM_SRGB: return 170;
    case DXGI_FORMAT_BC2_UNORM: return 171;
    case DXGI_FORMAT_BC2_UNORM_SRGB: return 172;
    case DXGI_FORMAT_BC3_UNORM: return 173;
    case DXGI_FORMAT_BC3_UNORM_SRGB: return 174;
    case DXGI_FORMAT_BC4_UNORM: return 175;
    case DXGI_FORMAT_BC4_SNORM: return 176;
    case DXGI_FORMAT_BC5_UNORM: return 177;
    case DXGI_FORMAT_BC5_SNORM: return 178;
    case DXGI_FORMAT_BC6H_UF16: return 179;
    case DXGI_FORMAT_BC6H_SF16: return 180;
    case DXGI_FORMAT_BC7_UNORM: return 181;
    case DXGI_FORMAT_BC7_UNORM_SRGB: return 182;
    default: return 0;
  }
}

// The format field of a T# we write for a view: the console's image format, or for a format
// without one, 256 + the DXGI format (the field has 9 bits; the console's codes are under 256,
// and texture_from_descriptor never takes these). The binding table keys images by their whole
// T#: with 0 for every such format, a depth-stencil texture's depth view (R32_FLOAT_X8X24) and
// stencil view (X32_TYPELESS_G8X24_UINT) had the same T#, one of them was lost, and the
// deferred lights' read of the stencil plane (each pixel's material class and flags, `.y`) got
// zeros: no light reached any surface (frame lab, run 1202-0642).
uint32_t view_format_code(uint32_t dxgi) {
  const uint32_t code = image_format(dxgi);
  return code ? code : 256u + (dxgi & 0xFFu);
}

namespace {

// The texture an RDNA 2 image descriptor (T#) describes, from its first mip: 2D of one slice, or 3D
// in SW_4KB_S (a thick layout, layout.cpp; depth in dword 4 minus 1). The census of textures not
// made (report_not_made) found the world reading four such volumes from title memory as zeros.
bool texture_from_descriptor(const uint32_t w[8], D3D12_RESOURCE_DESC& desc, uint64_t& address) {
  const uint32_t type = w[3] >> 28, base_level = (w[3] >> 12) & 15, last_level = (w[3] >> 16) & 15;
  const uint32_t image = (w[1] >> 20) & 0x1FF, mode = (w[3] >> 20) & 31, depth = w[4] & 0x1FFF;
  const bool volume = type == 10 && mode == 5;
  if ((type != 9 && !volume) || base_level || (depth && !volume)) return false;  // arrays, cubes, other volumes: later
  address = (uint64_t{w[0]} | (uint64_t{w[1] & 0xFF} << 32)) << 8;
  const uint32_t width = (((w[2] & 0x3FFF) << 2) | (w[1] >> 30)) + 1, height = ((w[2] >> 14) & 0xFFFF) + 1;
  // The DXGI format with this image format; channels swapped (z y x w) means B8G8R8A8.
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  // One of our own T#s (view_format_code: 256 + the DXGI format, for a format without a console
  // code) whose view the table lacks: its format is known exactly. Taken as not made, they read
  // zeros: ~13,900 reads a run (run 1202-0823: the deferred lights' 1x1 R8G8B8A8_UINT, A8_UNORM
  // masks, the R9G9B9E5 views of two 3D R32_UINT volumes the GPU writes).
  if (image >= 256) format = static_cast<DXGI_FORMAT>(image - 256);
  for (uint32_t f = 1; f < 120 && !format; ++f) {
    const DXGI_FORMAT d = static_cast<DXGI_FORMAT>(f);
    if (typed_member(d) == d && image_format(f) == image) format = d;  // a typed format, not its typeless family's
  }
  if (!format || !address || !width || !height) return false;
  const bool swapped = (w[3] & 0xFFF) == (6u | (5u << 3) | (4u << 6) | (7u << 9));
  if (swapped && format == DXGI_FORMAT_R8G8B8A8_UNORM) format = DXGI_FORMAT_B8G8R8A8_UNORM;
  if (swapped && format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  desc = {};
  desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = static_cast<UINT16>(volume ? depth + 1 : 1);
  desc.MipLevels = static_cast<UINT16>(last_level + 1);
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(kLayoutSwizzleFlag | mode);
  return true;
}

}  // namespace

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

void bind_texture_view(const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                       uint32_t words[8], ID3D12Resource* host) {
  std::memset(words, 0, 32);
  const uint32_t format = view.Format ? view.Format : resource.Format;
  const uint32_t mips = std::max<uint32_t>(resource.MipLevels, 1);
  const uint32_t width = static_cast<uint32_t>(resource.Width), height = resource.Height;
  TextureLayout layout;
  if (!texture_layout(resource, layout)) return;
  // The T#: address >> 8, format, size, channel order (B8G8R8A8 reads its channels swapped), the
  // whole mip chain, the swizzle mode, the view's type. Cube and 3D views keep their own type (11,
  // 10): only 2D views are bound so far, and a 2D view read by a cube or 3D instruction (as a
  // TextureCube or Texture3D) is undefined. On the development PC's AMD GPU it read faces past the
  // end of a one-face texture: a page fault at the world's start, at an address no allocation
  // covers. Such T#s are not in the table and never made from title memory
  // (texture_from_descriptor takes 2D only): shaders read zeros there until cubes are done.
  // 1D and array views stay 2D: read through 2D views, as the table's flags say, they are safe.
  const uint32_t type = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY ? 11u
                        : view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D || resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 10u
                                                                                                                                         : 9u;
  const bool bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  words[0] = static_cast<uint32_t>(address >> 8);
  words[1] = static_cast<uint32_t>(address >> 40) & 0xFF;
  words[1] |= (view_format_code(format) & 0x1FF) << 20;
  words[1] |= ((width - 1) & 3) << 30;
  words[2] = ((width - 1) >> 2) & 0x3FFF;
  words[2] |= ((height - 1) & 0xFFFF) << 14;
  words[2] |= 1u << 31;  // resource level
  const uint32_t sel = bgra ? (6u | (5u << 3) | (4u << 6) | (7u << 9)) : (4u | (5u << 3) | (6u << 6) | (7u << 9));
  words[3] = sel | ((mips - 1) << 16) | ((layout.swizzle_mode & 31) << 20) | (type << 28);
  words[5] = ((mips - 1) & 15) << 4;
  if (type == 10) words[4] = (std::max<uint32_t>(resource.DepthOrArraySize, 1) - 1) & 0x1FFF;  // a 3D texture's depth
  // Bound: 2D views, and the 3D and cube textures the GPU writes (their host textures are of
  // their own kind: views of that kind, below). 3D and cube textures in title memory are not
  // made yet (their uploads go by slice and face).
  const D3D12_RESOURCE_DESC hd = host ? host->GetDesc() : D3D12_RESOURCE_DESC{};
  const bool host_3d = host && type == 10 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const bool host_cube = host && type == 11 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && hd.DepthOrArraySize >= 6 &&
                         hd.DepthOrArraySize % 6 == 0;
  if (!host_3d && !host_cube && (type != 9 || resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource.DepthOrArraySize != 1)) {
    return;
  }

  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  if (!b) return;
  add_texture(b, resource, view, address, words, host, layout);
}

namespace {

// Under the bindings' lock: the table entry for `words`, with its host texture (or `host`'s own).
// Drops the least recently used textures (Texture::last_use; the oldest made first among equals)
// until `bytes` are freed, never one used this frame. Their memory is freed once the GPU is past
// them (reclaim); a shader that still uses one asks for it again. The count dropped.
size_t drop_least_used(Bindings* b, uint64_t bytes) {
  // AMERICAS_TEXTURE_DROPS=0 (diagnosis): none dropped (a texture that does not fit is still not
  // made). Every lost device of runs 1202-1624 to 2006 was a GPU page fault shortly after a batch
  // of these drops; this tells whether they are the cause.
  static const bool off = [] {
    char text[8] = {};
    return GetEnvironmentVariableA("AMERICAS_TEXTURE_DROPS", text, sizeof text) && text[0] == '0';
  }();
  if (off) return 0;
  std::vector<size_t> order(b->textures.size());
  for (size_t k = 0; k < order.size(); ++k) order[k] = k;
  std::stable_sort(order.begin(), order.end(), [b](size_t x, size_t y) { return b->textures[x].last_use < b->textures[y].last_use; });
  std::vector<bool> gone(b->textures.size(), false);
  uint64_t freed = 0;
  size_t drop = 0;
  for (const size_t k : order) {
    if (freed >= bytes) break;
    Texture& old = b->textures[k];
    if (old.last_use >= b->frames) break;  // the rest are in use now
    if (old.protect_until > GetTickCount64()) continue;  // came back after a drop: in use
    const uint32_t view_index = old.view;
    std::erase_if(b->images, [view_index](const shader::ImageBinding& i) { return i.srv == view_index; });
    if (b->dropped_at.size() > 65536) {  // past the protection time they say nothing
      const uint64_t now = GetTickCount64();
      std::erase_if(b->dropped_at, [now](const auto& d) { return now - d.second >= kProtectMs; });
    }
    b->dropped_at[old.address] = GetTickCount64();
    b->evicted.push_back({b->frames, 0, g_drop_epoch.load(), std::move(old.resource), view_index, b->table_version + 1, old.address, 2, old.size});
    freed += old.size;
    gone[k] = true;
    ++drop;
  }
  if (drop) {
    ++g_drop_epoch;
    size_t k = 0;
    std::erase_if(b->textures, [&](const Texture&) { return gone[k++]; });
    b->budget_drops += drop;
    b->table_dirty = true;
  }
  return drop;
}

void add_texture(Bindings* b, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                 const uint32_t words[8], ID3D12Resource* host, const TextureLayout& layout) {
  const uint32_t format = view.Format ? view.Format : resource.Format;
  const uint32_t mips = std::max<uint32_t>(resource.MipLevels, 1);
  const uint32_t width = static_cast<uint32_t>(resource.Width), height = resource.Height;
  // The same view again: kept, unless this one is writable and that one is not (a depth
  // texture's T#, made first by a read view, then by the UAV that binds its twin: the console's
  // T# is the same for both).
  // AMERICAS_WATCH_TSHARP=<width>x<height>f<format> (diagnosis): how T#s of that size and format
  // are bound (the host texture given, the GPU textures at their address).
  {
    static const std::string watch = [] {
      char text[64] = {};
      return GetEnvironmentVariableA("AMERICAS_WATCH_TSHARP", text, sizeof text) ? std::string(text) : std::string();
    }();
    if (!watch.empty() && watch == std::to_string(width) + "x" + std::to_string(height) + "f" + std::to_string(format)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
        const void* gpu = gpu_texture_at_sized(address, width, height);
        const void* any = gpu_texture_at(address);
        D3D12_RESOURCE_DESC gd{};
        if (gpu) resource_memory(gpu, &gd, nullptr);
        logf("gpu: watched T# at 0x%llx (%ux%u format %u, type %u, mode %u): host %p; GPU texture of its size #%04llx (format %u, flags 0x%x, its host %p), "
             "latest there #%04llx; words %08x %08x %08x %08x",
             static_cast<unsigned long long>(address), width, height, format, words[3] >> 28, (words[3] >> 20) & 31, static_cast<void*>(host),
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(gpu) >> 4) & 0xFFFF), gd.Format, gd.Flags,
             static_cast<void*>(gpu ? host_texture(gpu, false) : nullptr), static_cast<unsigned long long>((reinterpret_cast<uint64_t>(any) >> 4) & 0xFFFF),
             words[0], words[1], words[2], words[3]);
      }
    }
  }
  const bool writable = host && (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  for (auto it = b->images.begin(); it != b->images.end(); ++it) {
    if (!std::equal(it->words, it->words + 8, words)) continue;
    if (!writable || (it->flags & shader::kImageHasUav)) {
      // Named again (a view made of it, or a miss): in use.
      for (Texture& t : b->textures) {
        if (t.view == it->srv) {
          t.last_use = b->frames;
          break;
        }
      }
      return;
    }
    b->images.erase(it);  // its views stay allocated (rare)
    b->table_dirty = true;
    break;
  }
  // Every T# made, by its memory (bindings_report_views_in lists those made before a depth
  // texture came to their memory); one inside a depth texture's memory is said when made.
  {
    std::lock_guard g(g_tsharps_lock);
    if (g_tsharps.size() < 400000) {
      g_tsharps.push_back({address, width, height, static_cast<uint32_t>(resource.Format), format, words[3] >> 28, host != nullptr});
    }
    uint64_t base = 0;
    if (const void* gd = gpu_texture_covering(address, &base)) {
      D3D12_RESOURCE_DESC rd{};
      static std::atomic<int> told{0};
      if (resource_memory(gd, &rd, nullptr) && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && gd != nullptr &&
          told.fetch_add(1, std::memory_order_relaxed) < 48) {
        logf("gpu: a T# inside depth texture #%04llx (%llux%u format %u) +0x%llx: %ux%u format %u (view %u), type %u, host %s",
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(gd) >> 4) & 0xFFFF), static_cast<unsigned long long>(rd.Width),
             rd.Height, rd.Format, static_cast<unsigned long long>(address - base), width, height, resource.Format, format, words[3] >> 28,
             host ? "yes" : "no");
      }
    }
  }
  // Every T# into a depth texture's memory (its depth plane at the start), however it came: said
  // once a T# (which texture it is bound to: the depth texture's own, its twin, or a copy).
  if (const void* g = gpu_texture_at(address)) {
    D3D12_RESOURCE_DESC rd{};
    if (resource_memory(g, &rd, nullptr) && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 64) {
        logf("gpu: a T# into depth texture #%04llx (%llux%u format %u): %ux%u format %u (view %u), type %u, to %s",
             static_cast<unsigned long long>((reinterpret_cast<uint64_t>(g) >> 4) & 0xFFFF), static_cast<unsigned long long>(rd.Width), rd.Height,
             rd.Format, width, height, resource.Format, format, words[3] >> 28,
             !host ? "a texture from title memory" : (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? "the depth texture" : "a colour texture");
      }
    }
  }
  if (host) {
    // A texture the GPU renders into: its own view, no copy from title memory.
    if (host->GetDesc().SampleDesc.Count > 1) return;  // multisampled: a view of its own kind, not yet
    // Its mips as the host texture has them: a T# may name more (the title placed textures of
    // other shapes at this memory), and a view past the texture's mips reads past its memory (a
    // page fault in a gap of the GPU's address space; the "sole" analysis of 868f80d5, 2026-12-03).
    const UINT host_mips = std::max<UINT>(host->GetDesc().MipLevels, 1u);
    const UINT view_mips = std::min<UINT>(mips, host_mips);
    if (view_mips < mips) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 24) {
        logf("gpu: a T# of %u mips over a host texture of %u (%llux%u format %u, type %u, at 0x%llx): its view takes %u", mips, host_mips,
             static_cast<unsigned long long>(host->GetDesc().Width), host->GetDesc().Height, host->GetDesc().Format, words[3] >> 28,
             static_cast<unsigned long long>(address), view_mips);
      }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE slot{};
    const uint32_t index = allocate_view_slot(&slot);
    if (!index) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
    uint32_t image_flags = 0;
    if (!host_view_desc(b->device.Get(), host->GetDesc().Format, v, view_mips, image_flags)) {
      release_view_slot(index);  // a view the host takes none of: the slot is free again
      return;
    }
    // A 3D texture or a cube (its T#'s type, a host texture of that kind): views of its own kind,
    // as the shaders' image helpers read them (a 3D view to sample, load and store; a cube view
    // to sample, a 2D array of its faces to load and store). A 2D view of either, read by a 3D or
    // cube instruction, is undefined.
    const D3D12_RESOURCE_DESC hd = host->GetDesc();
    const uint32_t kind = words[3] >> 28;
    const bool three_d = kind == 10 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const bool cube = kind == 11 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && hd.DepthOrArraySize >= 6 &&
                      hd.DepthOrArraySize % 6 == 0;
    const UINT slices = hd.DepthOrArraySize;
    // A 2D T# of a texture of several slices (a shadow map's cascades, its faces read one by one):
    // its first slice through an array view (D3D12 takes no 2D view of an array; the shaders'
    // 2D reads give an array view slice 0).
    const bool array2d = !three_d && !cube && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && slices > 1;
    if (array2d) {
      const UINT plane = v.Texture2D.PlaneSlice;
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      v.Texture2DArray = {0, view_mips, 0, 1, plane, 0.0f};
      image_flags |= shader::kImageArray;
    }
    if (three_d) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      v.Texture3D = {0, view_mips, 0.0f};
    } else if (cube && slices == 6) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      v.TextureCube = {0, view_mips, 0.0f};
    } else if (cube) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
      v.TextureCubeArray = {0, view_mips, 0, slices / 6, 0.0f};
      image_flags |= shader::kImageArray;
    }
    b->device->CreateShaderResourceView(host, &v, slot);
    shader::ImageBinding ib;
    std::copy(words, words + 8, ib.words);
    ib.srv = ib.alt = index;
    if (cube) {
      D3D12_CPU_DESCRIPTOR_HANDLE alt_slot{};
      const uint32_t alt = allocate_view_slot(&alt_slot);
      if (!alt) {
        release_view_slot(index);
        return;
      }
      D3D12_SHADER_RESOURCE_VIEW_DESC a = v;
      a.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      a.Texture2DArray = {0, view_mips, 0, slices, 0, 0.0f};
      b->device->CreateShaderResourceView(host, &a, alt_slot);
      ib.alt = alt;
    }
    ib.flags = image_flags;
    // A texture shaders write: a writable view of its first mip too (typed stores need a format
    // the device stores; sRGB views write through their UNORM twin).
    if (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
      DXGI_FORMAT f = v.Format;
      if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) f = DXGI_FORMAT_R8G8B8A8_UNORM;
      if (f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) f = DXGI_FORMAT_B8G8R8A8_UNORM;
      D3D12_FEATURE_DATA_FORMAT_SUPPORT support{f, {}, {}};
      D3D12_CPU_DESCRIPTOR_HANDLE uav_slot{};
      if (SUCCEEDED(b->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
          (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        if (const uint32_t uav = allocate_view_slot(&uav_slot)) {
          D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
          u.Format = f;
          u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
          if (three_d) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            u.Texture3D = {0, 0, UINT_MAX};  // every depth slice of the first mip
          } else if (cube) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            u.Texture2DArray = {0, 0, slices, 0};  // every face
          } else if (array2d) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            u.Texture2DArray = {0, 0, 1, 0};  // its first slice, as the srv
          }
          b->device->CreateUnorderedAccessView(host, nullptr, &u, uav_slot);
          ib.uav = uav;
          ib.flags |= shader::kImageHasUav;
        }
      }
    }
    b->host_views[index] = host;
    b->images.push_back(ib);
    b->table_dirty = true;
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 16) {
      logf("gpu: texture %ux%u, format %u, at 0x%s: the GPU's own (a render target): view %u", width, height, format,
           hex(address).c_str(), index);
    }
    return;
  }
  // The memory of a render target, viewed in another format of the same size: a texture of that
  // format, which the target is copied into after each pass that draws into it (the GPU never
  // writes title memory, and viewing the target itself in that format is not allowed).
  // A GPU-written colour texture of this size there whose host texture is not made yet (it is
  // made when the GPU first writes it; this read came first): made now, so the read and the later
  // writes share it. Made from title memory instead, the binding (kept by its T#) read zeros for
  // good: the lighting's R9G9B9E5 views of the R32_UINT textures its compute writes.
  if (const void* gpu = gpu_texture_at_sized(address, resource.Width, resource.Height)) {
    D3D12_RESOURCE_DESC gd{};
    if (resource_memory(gpu, &gd, nullptr) && !(gd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !host_texture(gpu, false) &&
        (gd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D || gd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)) {
      host_texture(gpu, true);
    }
  }
  D3D12_RESOURCE_DESC target_desc{};
  if (ID3D12Resource* target = host_texture_at(address, &target_desc)) {
    const D3D12_RESOURCE_DESC td = target->GetDesc();
    // The GPU's own texture there, in its own format and size (a T# the title built itself, or
    // one whose words differ from the view's): that texture. Made from title memory instead, it
    // held what was there before the GPU wrote it (zeros): the tiled lighting's per-tile class
    // masks, written by compute, read by the light passes' vertex shaders.
    if (td.Width == resource.Width && td.Height == resource.Height && td.SampleDesc.Count == 1 && td.Format == resource.Format &&
        td.Dimension == resource.Dimension && !(td.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
        logf("gpu: a title T# of the GPU's own texture %ux%u, format %u, at 0x%s: bound to it", width, height, format, hex(address).c_str());
      }
      add_texture(b, resource, view, address, words, target, layout);
      return;
    }
    const FormatSize a = format_size(td.Format), c = format_size(resource.Format);
    // Made castable to the formats of its texel size: viewed in the title's format directly (no
    // copy, which went stale when compute shaders wrote the texture: the lighting's R32_UINT
    // results, read as R9G9B9E5).
    if (td.Width == resource.Width && td.Height == resource.Height && td.SampleDesc.Count == 1 && a.bytes && a.bytes == c.bytes &&
        a.block == 1 && c.block == 1 && !(td.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        host_texture_castable(target, host_format(resource.Format))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
        logf("gpu: texture %ux%u, format %u, at 0x%s: the GPU's own (format %u), viewed in that format", width, height, resource.Format,
             hex(address).c_str(), td.Format);
      }
      add_texture(b, resource, view, address, words, target, layout);
      return;
    }
    // Not of a depth target: D3D12 copies depth only into depth of its own format. 2D only (the
    // copy is a 2D texture).
    if (td.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        td.Width == resource.Width && td.Height == resource.Height && td.SampleDesc.Count == 1 && a.bytes && a.bytes == c.bytes &&
        a.block == 1 && c.block == 1 && td.Format != resource.Format && !(td.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
      D3D12_RESOURCE_DESC cd{};
      cd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      cd.Width = width;
      cd.Height = height;
      cd.DepthOrArraySize = 1;
      cd.MipLevels = 1;
      cd.Format = resource.Format;
      cd.SampleDesc.Count = 1;
      D3D12_HEAP_PROPERTIES chp{};
      chp.Type = D3D12_HEAP_TYPE_DEFAULT;
      ComPtr<ID3D12Resource> copy;
      if (FAILED(b->device->CreateCommittedResource(&chp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&copy)))) {
        return;
      }
      copy->SetName(widen("copy of a target, format " + std::to_string(resource.Format) + " at 0x" + hex(address)).c_str());
      count_host_memory(HostMemoryKind::TargetCopy, copy.Get());
      D3D12_CPU_DESCRIPTOR_HANDLE slot{};
      const uint32_t index = allocate_view_slot(&slot);
      if (!index) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
      uint32_t image_flags = 0;
      if (!host_view_desc(b->device.Get(), resource.Format, v, 1, image_flags)) {
        release_view_slot(index);
        return;
      }
      b->device->CreateShaderResourceView(copy.Get(), &v, slot);
      shader::ImageBinding ib;
      std::copy(words, words + 8, ib.words);
      ib.srv = ib.alt = index;
      ib.flags = image_flags;
      b->images.push_back(ib);
      b->target_copies.push_back({target, std::move(copy), index});
      {
        std::lock_guard copied(g_copied_targets_lock);
        g_copied_targets.push_back(target);
      }
      b->table_dirty = true;
      logf("gpu: texture %ux%u, format %u, at 0x%s: a copy of the render target there (format %u): view %u", width, height,
           resource.Format, hex(address).c_str(), td.Format, index);
      return;
    }
  }
  // (diagnosis) A texture made from title memory where the GPU writes a texture: its reads miss
  // what the GPU wrote. Each kind said once.
  {
    uint64_t base = 0;
    if (const void* gpu = gpu_texture_covering(address, &base)) {
      D3D12_RESOURCE_DESC gd{};
      static std::mutex told_lock;
      static std::set<std::string> told;
      if (resource_memory(gpu, &gd, nullptr)) {
        const std::string kind = std::to_string(width) + "x" + std::to_string(height) + "f" + std::to_string(format) + " in " +
                                 std::to_string(gd.Width) + "x" + std::to_string(gd.Height) + "x" + std::to_string(gd.DepthOrArraySize) + "f" +
                                 std::to_string(gd.Format) + " +" + std::to_string(address - base);
        std::lock_guard g(told_lock);
        if (told.size() < 96 && told.insert(kind).second) {
          logf("gpu: a texture from title memory over GPU texture #%04llx: %ux%u format %u (T# type %u) at 0x%llx, inside %llux%u x%u format %u "
               "flags 0x%x at +0x%llx; host texture there: %s",
               static_cast<unsigned long long>((reinterpret_cast<uint64_t>(gpu) >> 4) & 0xFFFF), width, height, format, words[3] >> 28,
               static_cast<unsigned long long>(address), static_cast<unsigned long long>(gd.Width), gd.Height, gd.DepthOrArraySize, gd.Format,
               gd.Flags, static_cast<unsigned long long>(address - base), host_texture(gpu, false) ? "yes" : "no");
        }
      }
    }
  }
  // AMERICAS_SKIP_TEXTURE=<width>x<height>f<format> (diagnosis): title-memory textures of that
  // size and format are not made, so shaders read zeros from them (the GPU culling's occlusion
  // pyramids, 128x72f41, to tell whether their test culls the world).
  {
    static const std::string skip = [] {
      char text[64] = {};
      return GetEnvironmentVariableA("AMERICAS_SKIP_TEXTURE", text, sizeof text) ? std::string(text) : std::string();
    }();
    if (!skip.empty() && skip == std::to_string(width) + "x" + std::to_string(height) + "f" + std::to_string(resource.Format)) return;
  }
  // The card's memory as DXGI reports it, before every texture: one that does not fit in the
  // budget is not made now (a shader that uses it asks again), and the oldest textures go to make
  // room (their memory is freed once the GPU is past them; what is already on its way out counts).
  // Checked only every 32 textures and once a second, bursts at the world's start went 1 GiB over
  // the budget within a frame, and the device was lost there in every run that went over it.
  {
    present::HostGpu* gpu = present::host_gpu();
    Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (gpu && gpu->adapter && SUCCEEDED(gpu->adapter.As(&a3)) &&
        SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) && local.Budget &&
        local.CurrentUsage + layout.size > local.Budget) {
      uint64_t leaving = 0;
      // What is on its way out, by why (1-2: reached only through the table; else named by lists)
      // and by what it waits for: the table version, the frames/held lists, or its fence.
      uint64_t by_table = 0, by_lists = 0, wait_version = 0, wait_named = 0, wait_fence = 0;
      for (const auto& e : b->evicted) {
        if (!e.resource) continue;
        leaving += e.bytes;
        (e.why == 1 || e.why == 2 ? by_table : by_lists) += e.bytes;
        (e.fence ? wait_fence : b->version_done < e.version ? wait_version : wait_named) += e.bytes;
      }
      const uint64_t over = local.CurrentUsage + layout.size - local.Budget;
      const size_t drop = leaving < over ? drop_least_used(b, over - leaving) : 0;
      // One the budget dropped within kProtectMs and a shader asks for again is in use (read
      // through the table every frame, so its last_use looked old): made now anyway, the room
      // taken from others, and kept (protect_until). Refused, the probe programs read zeros
      // for good and their data-driven loops ran for seconds: the device timed out or page
      // faulted (runs 1202-1624 to 2109; with drops off, run 2038, 868f80d5 took 0.26 s a call
      // instead of 4.4-5 s).
      const auto dropped = b->dropped_at.find(address);
      const bool in_use = dropped != b->dropped_at.end() && GetTickCount64() - dropped->second < kProtectMs;
      if (in_use) {
        const uint64_t n = ++b->remade_over_budget;
        if (n <= 4 || n % 500 == 0) {
          logf("bindings: video memory %s of %s: a %s texture dropped lately and asked for again is made anyway (%llu so far)",
               format_bytes(local.CurrentUsage).c_str(), format_bytes(local.Budget).c_str(), format_bytes(layout.size).c_str(),
               static_cast<unsigned long long>(n));
        }
      } else {
        const uint64_t n = ++b->budget_refusals;
        if (n <= 8 || n % 1000 == 0) {
          logf("bindings: video memory %s of %s: a %s texture not made now (%llu so far), %zu least recently used dropped, %s on its way out",
               format_bytes(local.CurrentUsage).c_str(), format_bytes(local.Budget).c_str(), format_bytes(layout.size).c_str(),
               static_cast<unsigned long long>(n), drop, format_bytes(leaving).c_str());
          logf("bindings: on its way out: %s through the table, %s named by lists; waiting for the table version %s, frames or held lists %s, "
               "the fence %s (table version %llu done of %llu, frame %llu, oldest held list epoch %llu)",
               format_bytes(by_table).c_str(), format_bytes(by_lists).c_str(), format_bytes(wait_version).c_str(),
               format_bytes(wait_named).c_str(), format_bytes(wait_fence).c_str(), static_cast<unsigned long long>(b->version_done),
               static_cast<unsigned long long>(b->table_version), static_cast<unsigned long long>(b->frames),
               static_cast<unsigned long long>(oldest_held_list_epoch()));
        }
        return;
      }
    }
  }
  // Room ahead of the card's budget: with the GPU's local memory past 95 % of DXGI's budget (other
  // allocations, the targets and the lazy copies, come without this check), at most once a
  // second, the least recently used textures go until it is back under (drop_least_used).
  // AMERICAS_TEXTURE_BUDGET_MB (a setting, none by default): our textures' bytes kept under it.
  // (Before 2026-12-02: a quarter of the budget for textures by default, and the oldest tenth of
  // them dropped each time: 7,152 drops of textures in use by run 1202-1010's world, each made
  // and uploaded again; research\vram-and-amd-features.md item 3, HANDOFF rule 4.)
  if (++b->made_since_check >= 32) {
    b->made_since_check = 0;
    present::HostGpu* gpu = present::host_gpu();
    Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    static const uint64_t asked = [] {
      char text[16] = {};
      return GetEnvironmentVariableA("AMERICAS_TEXTURE_BUDGET_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) << 20 : 0ull;
    }();
    static uint64_t last_drop = 0;
    const uint64_t now = GetTickCount64();
    uint64_t need = 0;
    if (asked) {
      uint64_t texture_bytes = 0;
      for (const Texture& t : b->textures) texture_bytes += t.size;
      if (texture_bytes > asked) need = texture_bytes - asked;
    }
    if (gpu && SUCCEEDED(gpu->adapter.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
        local.CurrentUsage > local.Budget / 20 * 19 && now - last_drop >= 1000) {
      uint64_t leaving = 0;
      for (const auto& e : b->evicted) {
        if (e.resource) leaving += e.bytes;
      }
      const uint64_t over = local.CurrentUsage - local.Budget / 20 * 19;
      if (over > leaving) need = std::max(need, over - leaving);
      last_drop = now;
    }
    if (need) {
      const size_t drop = drop_least_used(b, need);
      static std::atomic<int> told{0};
      if (drop && told.fetch_add(1, std::memory_order_relaxed) < 8) {
        logf("bindings: video memory %s of %s: %zu least recently used textures dropped (%s needed)", format_bytes(local.CurrentUsage).c_str(),
             format_bytes(local.Budget).c_str(), drop, format_bytes(need).c_str());
      }
    }
  }
  // Textures the new one's memory overlaps, unless they start where it starts (the same
  // texture viewed with another mip count or format: dropping those made them replace each other
  // over and over), and only when their memory was written since their upload (dirty): the title
  // has put something else there, they are dropped. Overlapping textures whose memory did not
  // change are both the title's (views of one image at other places, aliased resources): dropping
  // those too, they replaced each other without end in the world (70,000 drops in minutes, each
  // made and uploaded again). The budget above bounds what is kept.
  static std::atomic<int> told_overlap{0};
  for (auto it = b->textures.begin(); it != b->textures.end();) {
    const bool overlaps = address < it->address + it->size && it->address < address + layout.size;
    if (!overlaps || it->address == address || !it->dirty) {
      if (overlaps && it->address != address && told_overlap.fetch_add(1, std::memory_order_relaxed) < 12) {
        logf("bindings: texture %ux%u format %u at 0x%s (%s) overlaps one %llux%u format %u at 0x%s (%s), unchanged: both kept", width,
             height, resource.Format, hex(address).c_str(), format_bytes(layout.size).c_str(),
             static_cast<unsigned long long>(it->desc.Width), it->desc.Height, it->desc.Format, hex(it->address).c_str(),
             format_bytes(it->size).c_str());
      }
      ++it;
      continue;
    }
    const uint32_t view_index = it->view;
    std::erase_if(b->images, [view_index](const shader::ImageBinding& i) { return i.srv == view_index; });
    b->evicted.push_back({b->frames, 0, g_drop_epoch.load(), std::move(it->resource), view_index, b->table_version + 1, it->address, 1, it->size});
    ++g_drop_epoch;
    ++b->evictions;
    it = b->textures.erase(it);
    b->table_dirty = true;
  }
  Texture t;
  t.address = address;
  t.size = layout.size;
  t.layout = layout;
  t.desc = resource;
  const bool volume = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  D3D12_RESOURCE_DESC hd{};
  hd.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  hd.Width = width;
  hd.Height = height;
  hd.DepthOrArraySize = volume ? resource.DepthOrArraySize : 1;
  hd.MipLevels = static_cast<UINT16>(mips);
  hd.Format = static_cast<DXGI_FORMAT>(host_format(resource.Format));
  hd.SampleDesc.Count = 1;
  D3D12_HEAP_PROPERTIES hp{};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  if (FAILED(b->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &hd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&t.resource)))) {
    return;
  }
  t.resource->SetName(widen("texture " + std::to_string(width) + "x" + std::to_string(height) + " from 0x" + hex(address)).c_str());
  count_host_memory(HostMemoryKind::Texture, t.resource.Get());
  t.clamp_level = std::min<uint32_t>(((words[1] >> 8) & 0xFFF) >> 8, mips - 1);  // whole levels under MIN_LOD
  if (t.clamp_level) {
    D3D12_RESOURCE_DESC kept_desc = hd;
    kept_desc.Width = std::max<UINT64>(1, hd.Width >> t.clamp_level);
    kept_desc.Height = std::max<UINT>(1, hd.Height >> t.clamp_level);
    if (volume) kept_desc.DepthOrArraySize = static_cast<UINT16>(std::max(1, hd.DepthOrArraySize >> t.clamp_level));
    kept_desc.MipLevels = static_cast<UINT16>(mips - t.clamp_level);
    const uint64_t all = b->device->GetResourceAllocationInfo(0, 1, &hd).SizeInBytes;
    const uint64_t kept = b->device->GetResourceAllocationInfo(0, 1, &kept_desc).SizeInBytes;
    if (all != UINT64_MAX && kept != UINT64_MAX && all > kept) t.below_clamp = all - kept;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE slot{};
  const uint32_t index = allocate_view_slot(&slot);
  if (!index) return;
  D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
  uint32_t image_flags = 0;
  if (!host_view_desc(b->device.Get(), resource.Format, v, mips, image_flags)) {
    release_view_slot(index);
    return;
  }
  if (volume) {
    // The shaders read a 3D T# through a 3D view (translate.cpp's image helpers).
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    v.Texture3D = {0, mips, 0.0f};
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("gpu: a 3D texture from title memory: %ux%ux%u, %u mips, format %u, at 0x%s (thick, %ux%ux%u blocks)", width, height,
           resource.DepthOrArraySize, mips, format, hex(address).c_str(), layout.block_width, layout.block_height, layout.block_depth);
    }
  }
  b->device->CreateShaderResourceView(t.resource.Get(), &v, slot);
  shader::ImageBinding ib;
  std::copy(words, words + 8, ib.words);
  ib.srv = ib.alt = index;
  ib.flags = image_flags;
  b->images.push_back(ib);
  t.view = index;
  t.last_use = b->frames;
  if (auto d = b->dropped_at.find(address); d != b->dropped_at.end()) {
    const uint64_t now = GetTickCount64();
    if (now - d->second < kProtectMs) {
      t.protect_until = now + kProtectMs;
      const uint64_t n = ++b->remade_after_drop;
      if (n <= 4 || n % 500 == 0) {
        logf("bindings: a texture dropped %llu ms ago was asked for again (%llu so far): kept for %llu s", static_cast<unsigned long long>(now - d->second),
             static_cast<unsigned long long>(n), static_cast<unsigned long long>(kProtectMs / 1000));
      }
    }
    b->dropped_at.erase(d);
  }
  b->textures.push_back(std::move(t));
  b->table_dirty = true;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 200) {
    logf("gpu: texture %ux%u, %u mips, format %u, mode %u, at 0x%s: view %u", width, height, mips, format, layout.swizzle_mode,
         hex(address).c_str(), index);
  }
}

void read_depth_itself(Bindings* b, shader::ImageBinding& ib, const void* console_depth, const D3D12_SHADER_RESOURCE_VIEW_DESC& view) {
  ID3D12Resource* depth = host_texture(console_depth, false);
  if (!depth) return;
  const D3D12_RESOURCE_DESC dd = depth->GetDesc();
  if (dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.SampleDesc.Count > 1) return;
  D3D12_CPU_DESCRIPTOR_HANDLE slot{};
  const uint32_t index = allocate_view_slot(&slot);
  if (!index) return;
  D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
  uint32_t image_flags = 0;
  if (!host_view_desc(b->device.Get(), dd.Format, v, 1, image_flags)) {
    release_view_slot(index);
    return;
  }
  if (dd.DepthOrArraySize > 1) {  // its first slice, as the twin's views (add_texture)
    const UINT plane = v.Texture2D.PlaneSlice;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray = {0, 1, 0, 1, plane, 0.0f};
    image_flags |= shader::kImageArray;
  }
  b->device->CreateShaderResourceView(depth, &v, slot);
  // The twin's read view goes; its writable view stays. The binding goes with the twin
  // (bindings_forget_host: the depth texture and its twin are released together).
  ID3D12Resource* twin = nullptr;
  if (auto it = b->host_views.find(ib.srv); it != b->host_views.end()) {
    twin = it->second;
    b->host_views.erase(it);
  }
  release_view_slot(ib.srv);
  ib.srv = ib.alt = index;
  ib.flags = (ib.flags & (shader::kImageHasUav | shader::kImageArray)) | image_flags;  // loads read the srv
  if (twin) b->host_views[index] = twin;
  b->table_dirty = true;
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("gpu: a title T# of depth texture #%04llx (%llux%u x%u): reads from the depth texture, writes to its twin",
         static_cast<unsigned long long>((reinterpret_cast<uint64_t>(console_depth) >> 4) & 0xFFFF), static_cast<unsigned long long>(dd.Width),
         dd.Height, dd.DepthOrArraySize);
  }
}

}  // namespace

void bindings_report_views_in(uint64_t at, uint64_t size, const char* what) {
  std::lock_guard g(g_tsharps_lock);
  int told = 0;
  for (const TSharpSeen& t : g_tsharps) {
    if (t.address < at || t.address >= at + size || told >= 16) continue;
    ++told;
    logf("gpu: a T# made before %s came to its memory: +0x%llx, %ux%u format %u (view %u), type %u, host %s", what,
         static_cast<unsigned long long>(t.address - at), t.width, t.height, t.format, t.view_format, t.type, t.host ? "yes" : "no");
  }
}

// Title writes are noted here and applied by the next upkeep (apply_title_writes, under the
// bindings' lock): the storage threads write thousands of times a second, and each waited for
// that lock (which the upkeep holds while it uploads) to look through every texture.
std::mutex g_title_writes_lock;
std::vector<TitleWrite> g_title_writes;

void notify_title_write(uint64_t address, uint64_t size, bool live) {
  if (!live) lazy_pool_range_written(address, size);  // their video memory copies (gpu_memory.cpp)
  std::lock_guard g(g_title_writes_lock);
  if (!g_title_writes.empty()) {
    TitleWrite& last = g_title_writes.back();
    if (last.live == live && address <= last.end && last.address <= address + size) {  // touches the last one: merged
      last.address = std::min(last.address, address);
      last.end = std::max(last.end, address + size);
      return;
    }
  }
  g_title_writes.push_back({address, address + size, live});
}

// The targets that have copies, apart from the bindings' lock: lists ask at every change of
// targets, and the upkeep holds that lock while it uploads textures. Copies are never removed.
std::mutex g_copied_targets_lock;
std::vector<ID3D12Resource*> g_copied_targets;

bool target_has_copies(ID3D12Resource* target) {
  std::lock_guard g(g_copied_targets_lock);
  return std::find(g_copied_targets.begin(), g_copied_targets.end(), target) != g_copied_targets.end();
}

void copy_target(ID3D12GraphicsCommandList* list, ID3D12Resource* target) {
  std::lock_guard g(bindings().lock);
  for (const auto& c : bindings().target_copies) {
    if (c.target.Get() != target) continue;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {c.copy.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{c.copy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
  }
}

void flush_bindings(ID3D12GraphicsCommandList* list) {
  std::lock_guard g(bindings().lock);
  if (Bindings* b = ready()) b->flush(list);
}

ID3D12CommandList* upkeep_for_submission() {
  ID3D12GraphicsCommandList* list = nullptr;
  {
    std::lock_guard g(bindings().lock);
    Bindings* b = ready();
    if (!b || !(list = b->begin_upkeep())) return nullptr;
  }
  LARGE_INTEGER t0{}, t1{}, t2{};
  const bool traced = frame_traced();
  if (traced) QueryPerformanceCounter(&t0);
  flush_page_table(list);  // the GPU memory's lock, not ours (ours comes first where both are held)
  if (traced) QueryPerformanceCounter(&t2);
  // The live textures' checksums, without the lock (applied in end_upkeep's check_live).
  static std::vector<Bindings::Watched> picks;  // the upkeep runs under submit_pieces' order lock: one at a time
  {
    std::lock_guard g(bindings().lock);
    Bindings* b = ready();
    if (b) b->pick_live(picks);
  }
  for (Bindings::Watched& w : picks) w.now = checksum_of(w.address, w.size);
  if (traced) {
    QueryPerformanceCounter(&t1);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const auto ms = [&](LARGE_INTEGER a, LARGE_INTEGER b) { return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart); };
    uint64_t bytes = 0;
    for (const Bindings::Watched& w : picks) bytes += w.size;
    trace_frame_event("upkeep: page table %.3f ms, live hash %.3f ms (%zu textures, %s; without the bindings' lock)", ms(t0, t2), ms(t2, t1),
                      picks.size(), format_bytes(bytes).c_str());
  }
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  if (!b) return nullptr;
  b->set_live_picks(std::move(picks));
  picks = {};
  return b->end_upkeep(list);
}

void bindings_submitted(uint64_t fence_value, const void* list) {
  std::lock_guard g(bindings().lock);
  Bindings& b = bindings();
  for (auto& u : b.upload_lists) {
    if (u.fence == Bindings::kPending && u.list.Get() == list) u.fence = fence_value;
  }
  for (auto& r : b.retired) {
    if (r.fence == Bindings::kPending && r.list == list) r.fence = fence_value;
  }
  for (auto& v : b.version_uploads) {
    if (v.fence == Bindings::kPending && v.list == list) v.fence = fence_value;
  }
  if (b.readback_state == Bindings::Readback::recorded && b.readback_list == list) {
    b.readback_state = Bindings::Readback::in_flight;
    b.readback_fence = fence_value;
  }
}

// The table's address, kept apart from the lock: every draw and dispatch a list records asks for
// it, and the upkeep holds the lock while it uploads textures (the recording threads waited for it
// most of a world frame). The table only changes when it grows (ensure_table), rarely.
std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> g_table_address{0};

D3D12_GPU_VIRTUAL_ADDRESS bindings_table() {
  if (const D3D12_GPU_VIRTUAL_ADDRESS at = g_table_address.load(std::memory_order_acquire)) return at;
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  return b && b->ensure_table(0) ? b->table->GetGPUVirtualAddress() : 0;
}

size_t bindings_sampler_count() {
  std::lock_guard g(bindings().lock);
  return bindings().sampler_bindings.size();
}

ID3D12DescriptorHeap* sampler_heap() {
  // Made once per device (a reattach makes another: Bindings::renew).
  static std::atomic<ID3D12DescriptorHeap*> made{nullptr};
  static std::atomic<uint32_t> made_for{0};  // its device generation + 1
  const uint32_t now = present::gpu_generation() + 1;
  if (made_for.load(std::memory_order_acquire) == now) {
    if (ID3D12DescriptorHeap* h = made.load(std::memory_order_acquire)) return h;
  }
  std::lock_guard g(bindings().lock);
  Bindings* b = ready();
  ID3D12DescriptorHeap* h = b ? b->samplers.Get() : nullptr;
  if (h) {
    made.store(h, std::memory_order_release);
    made_for.store(now, std::memory_order_release);
  }
  return h;
}

namespace {
std::atomic<uint64_t> g_host_bytes[static_cast<int>(HostMemoryKind::Count)];
std::atomic<uint64_t> g_host_count[static_cast<int>(HostMemoryKind::Count)];
std::atomic<int64_t> g_live_bytes[static_cast<int>(HostMemoryKind::Count)];
std::atomic<int64_t> g_live_count[static_cast<int>(HostMemoryKind::Count)];

// Held by a resource as private data: D3D12 releases it when the resource is destroyed, and its
// bytes then leave the live count.
class LiveTracker final : public IUnknown {
 public:
  LiveTracker(int kind, int64_t bytes) : kind_(kind), bytes_(bytes) {
    g_live_bytes[kind_] += bytes_;
    ++g_live_count[kind_];
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id == __uuidof(IUnknown)) {
      *out = static_cast<IUnknown*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --refs_;
    if (n == 0) {
      g_live_bytes[kind_] -= bytes_;
      --g_live_count[kind_];
      delete this;
    }
    return n;
  }

 private:
  std::atomic<ULONG> refs_{1};
  int kind_;
  int64_t bytes_;
};
// {6f3b9a52-0c41-4d7e-9a1d-3e5f0b7c2a91}
constexpr GUID kLiveTrackerGuid = {0x6f3b9a52, 0x0c41, 0x4d7e, {0x9a, 0x1d, 0x3e, 0x5f, 0x0b, 0x7c, 0x2a, 0x91}};
}  // namespace

void count_host_memory(HostMemoryKind kind, ID3D12Resource* resource) {
  if (!resource) return;
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  if (FAILED(resource->GetDevice(IID_PPV_ARGS(&device)))) return;
  const D3D12_RESOURCE_DESC d = resource->GetDesc();
  const D3D12_RESOURCE_ALLOCATION_INFO a = device->GetResourceAllocationInfo(0, 1, &d);
  g_host_bytes[static_cast<int>(kind)] += a.SizeInBytes;
  ++g_host_count[static_cast<int>(kind)];
  // Live: until the resource is destroyed (the tracker goes with it).
  auto* t = new LiveTracker(static_cast<int>(kind), static_cast<int64_t>(a.SizeInBytes));
  resource->SetPrivateDataInterface(kLiveTrackerGuid, t);  // holds its own reference
  t->Release();
}

uint64_t bindings_drop_epoch() { return g_drop_epoch.load(); }

void bindings_forget_host(Microsoft::WRL::ComPtr<ID3D12Resource> host) {
  if (!host) return;
  std::lock_guard g(bindings().lock);
  Bindings& b = bindings();
  ID3D12Resource* t = host.Get();
  std::vector<uint32_t> slots;
  std::erase_if(b.images, [&](const shader::ImageBinding& i) {
    auto it = b.host_views.find(i.srv);
    if (it == b.host_views.end() || it->second != t) return false;
    slots.push_back(i.srv);
    if (i.alt && i.alt != i.srv) slots.push_back(i.alt);  // a cube's view of its faces
    if ((i.flags & shader::kImageHasUav) && i.uav) slots.push_back(i.uav);
    b.host_views.erase(it);
    return true;
  });
  // Its copies in other formats go with it (they were kept for good, the target too).
  std::vector<std::pair<ComPtr<ID3D12Resource>, uint32_t>> copies;
  std::erase_if(b.target_copies, [&](Bindings::TargetCopy& c) {
    if (c.target.Get() != t) return false;
    const uint32_t view = c.view;
    std::erase_if(b.images, [view](const shader::ImageBinding& i) { return i.srv == view; });
    copies.emplace_back(std::move(c.copy), view);
    return true;
  });
  // The texture and its views go together, once no work recorded before now can read them.
  const uint64_t epoch = g_drop_epoch.load();
  if (!copies.empty()) {
    for (auto& [copy, view] : copies) b.evicted.push_back({b.frames, 0, epoch, std::move(copy), view, b.table_version + 1, 0, 4});
    b.table_dirty = true;
  }
  const uint64_t version = slots.empty() ? 0 : b.table_version + 1;  // in the table: until a table without it has run
  b.evicted.push_back({b.frames, 0, epoch, std::move(host), slots.empty() ? 0u : slots[0], version, 0, 3});
  for (size_t k = 1; k < slots.size(); ++k) b.evicted.push_back({b.frames, 0, epoch, nullptr, slots[k], version, 0, 3});
  ++g_drop_epoch;
  if (!slots.empty()) b.table_dirty = true;
}

void start_upload_workers() { upload_workers().start(); }
void run_on_upload_workers(size_t n, const std::function<void(size_t)>& f) { upload_workers().run(n, f); }

void bindings_frame_ended() {
  std::lock_guard g(bindings().lock);
  ++bindings().frames;
}

std::string host_memory_counts() {
  static const char* const kNames[] = {"textures", "targets", "target copies", "buffers"};
  std::string text;
  {
    std::lock_guard g(bindings().lock);
    uint64_t in_flight = 0;
    for (const auto& r : bindings().retired) in_flight += r.bytes;
    text = "textures alive " + std::to_string(bindings().textures.size()) + ", dropped " + std::to_string(bindings().evictions) +
           " (for the budget " + std::to_string(bindings().budget_drops) + ", not made for it " + std::to_string(bindings().budget_refusals) + ")" +
           " (" + std::to_string(bindings().evicted.size()) + " not yet released), uploads in flight " + format_bytes(in_flight) +
           " (deferred " + std::to_string(bindings().uploads_deferred) + " times); ";
    uint64_t clamped = 0, below = 0;
    for (const Texture& t : bindings().textures) {
      clamped += t.clamp_level != 0;
      below += t.below_clamp;
    }
    text += "textures with a LOD clamp " + std::to_string(clamped) + " (" + format_bytes(below) + " in levels under it); ";
  }
  // What is alive now (resources not yet destroyed), then running totals of what was ever made.
  text += "alive: ";
  for (int k = 0; k < static_cast<int>(HostMemoryKind::Count); ++k) {
    text += (k ? ", " : "") + std::string(kNames[k]) + " " + std::to_string(g_live_count[k].load()) + " (" +
            format_bytes(static_cast<uint64_t>(std::max<int64_t>(g_live_bytes[k].load(), 0))) + ")";
  }
  text += "; " + host_target_cover();
  if (const std::string more = gpu_memory_counts(); !more.empty()) text += "; " + more;
  text += "; made in all: ";
  for (int k = 0; k < static_cast<int>(HostMemoryKind::Count); ++k) {
    text += (k ? ", " : "") + std::string(kNames[k]) + " " + std::to_string(g_host_count[k].load()) + " (" + format_bytes(g_host_bytes[k].load()) + ")";
  }
  return text;
}

}  // namespace am::rt::d3d12x

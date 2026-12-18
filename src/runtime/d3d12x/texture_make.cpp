#include "runtime/d3d12x/bindings_internal.h"
#include "runtime/present/removal_watch.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/hle/xmem.h"
#include "runtime/memory/title_memory.h"

#include <tuple>
#include <unordered_set>

namespace am::rt::d3d12x {

namespace binding {

// A depth format, or a view-only format of a depth texture's plane (X32_TYPELESS_G8X24_UINT and
// the like): D3D12 makes a texture of one without the depth flag, but any view of it removes the
// device (0x887a0001: run 56, a 2560x1440 texture of format 22 from title memory, measured again
// 2026-12-09). The console's own 16-bit depth formats: title_texture_format.
bool depth_plane_format(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D16_UNORM:
      return true;
    default:
      return false;
  }
}

// The texture an RDNA 2 image descriptor (T#) describes, its whole chain (its view's levels:
// tsharp_levels): 2D of one slice; 3D
// (depth in dword 4 minus 1; SW_4KB_S is thick, layout.cpp); a cube or 2D array (type 11 or 13) of
// the slices up to its last (tsharp_slices). The census of textures not made (report_not_made)
// found the world reading four volumes from title memory as zeros; cubes, arrays and 3D textures
// in other modes were turned away until 2026-12-09, read as zeros and asked for again every scan.
bool texture_from_descriptor(const uint32_t w[8], D3D12_RESOURCE_DESC& desc, uint64_t& address) {
  const uint32_t type = w[3] >> 28, last_level = (w[3] >> 16) & 15;
  const uint32_t image = (w[1] >> 20) & 0x1FF, mode = (w[3] >> 20) & 31, depth = w[4] & 0x1FFF;
  const bool volume = type == 10;
  const bool layered = type == 11 || type == 13;
  if ((type != 9 && !volume && !layered) || (type == 9 && depth)) return false;
  // Image format 0 is GFX10's IMG_FORMAT_INVALID: the console's fetch reads nothing, and so does a
  // T# we make no texture of. The search below took it for the first DXGI format without a console
  // code (R32G32B32A32_UINT) and made textures of whatever memory such words named (run 96's
  // census: 4005x1, 101x1, 1277x720).
  if (image == 0) return false;
  // A layered T#'s slices: up to its last (its first may be past 0: a view of later slices).
  const uint32_t layers = layered ? (w[4] & 0xFFFF) + 1 : 1;
  if (layered && (layers > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || (type == 11 && layers % 6))) return false;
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
  // Words that are no T# (a slot the title never wrote, or wrote with something else), which D3D12
  // refuses to make (run 37's debug layer: formats 247 and 248, a 3D texture 4045 wide, all ones at
  // 0xff0000000000 taken for a 16 GiB 65536x65536): past D3D12's sizes, or a format no DXGI format
  // has (191, A4B4G4R4, is the last).
  if (format > 191) return false;
  // A depth or depth-plane format (depth_plane_format): only our own T#s have one (256 + the
  // format: bind_texture_view's, of the title's stencil and depth views of its depth targets, which
  // find their target's view by their words). One asked for here lost that view (its target went);
  // the title's own T#s of depth planes have colour formats (R16_UNORM of a D16 target: its twin,
  // below). No texture.
  if (depth_plane_format(format)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: our T# of a depth plane's view (format %u at 0x%llx, %ux%u) whose target's view went: no texture", static_cast<uint32_t>(format),
           static_cast<unsigned long long>(address), width, height);
    }
    return false;
  }
  if (volume ? width > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION || height > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
                   depth + 1 > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION
             : width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
    return false;
  }
  const bool swapped = (w[3] & 0xFFF) == (6u | (5u << 3) | (4u << 6) | (7u << 9));
  if (swapped && format == DXGI_FORMAT_R8G8B8A8_UNORM) format = DXGI_FORMAT_B8G8R8A8_UNORM;
  if (swapped && format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  desc = {};
  desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = static_cast<UINT16>(volume ? depth + 1 : layers);
  // The texture's whole chain: MAX_MIP (dword 5, bits 4-7), of which the view names BASE_LEVEL to
  // LAST_LEVEL (tsharp_levels), within the chain its size has. A view of the held levels of a
  // streamed texture names a later base level than the chain's first, or clamps its reads
  // (MIN_LOD); the texture is the same whatever the view names.
  const uint32_t largest = std::max({width, height, volume ? depth + 1 : 1u});
  uint32_t chain = 1;
  while (chain < 16 && (largest >> chain)) ++chain;
  desc.MipLevels = static_cast<UINT16>(std::min(std::max(last_level, (w[5] >> 4) & 15) + 1, chain));
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(kLayoutSwizzleFlag | mode);
  return true;
}

TSharpLevels tsharp_levels(const uint32_t w[8], uint32_t mips) {
  const uint32_t top = std::max<uint32_t>(mips, 1) - 1;
  TSharpLevels l;
  l.base = std::min<uint32_t>((w[3] >> 12) & 15, top);
  l.count = std::min<uint32_t>(std::max<uint32_t>((w[3] >> 16) & 15, l.base), top) - l.base + 1;
  l.min_lod = static_cast<float>((w[1] >> 8) & 0xFFF) / 256.0f;
  return l;
}

uint32_t tsharp_first_level(const uint32_t w[8], uint32_t mips) {
  const TSharpLevels l = tsharp_levels(w, mips);
  return std::min<uint32_t>(std::max<uint32_t>(l.base, static_cast<uint32_t>(l.min_lod)), std::max<uint32_t>(mips, 1) - 1);
}

namespace {

// The slices a layered T# (a cube, type 11, or a 2D array, type 13) names of a texture of `slices`:
// GFX10's DEPTH (dword 4, bits 0-15) is its last slice and BASE_ARRAY (bits 16-28) its first, as
// lift.cpp's array-size formula reads them. The SDK's texture layouts: an array is its slices' mip
// chains end to end, a cube a 2D array of 6 (layout.cpp lays out each slice's chain so).
struct TSlices {
  uint32_t first = 0, count = 1;
};
TSlices tsharp_slices(const uint32_t words[8], uint32_t slices) {
  const uint32_t last = std::min<uint32_t>(words[4] & 0xFFFF, slices ? slices - 1 : 0);
  const uint32_t first = std::min<uint32_t>((words[4] >> 16) & 0x1FFF, last);
  return {first, last - first + 1};
}

// A layered T#'s view of its slices: a cube's 6 faces from slice 0 as a TextureCube, other cubes
// as a TextureCubeArray, a 2D array as a Texture2DArray, as lifted programs declare them (lift.cpp:
// dim 3 a TextureCube, a cube array's sample a TextureCubeArray, dim 5 a Texture2DArray).
void layered_view(const uint32_t words[8], uint32_t slices, UINT mips, D3D12_SHADER_RESOURCE_VIEW_DESC& v, uint32_t& image_flags,
                  UINT first_mip = 0) {
  const TSlices s = tsharp_slices(words, slices);
  const UINT plane = v.Texture2D.PlaneSlice;
  if ((words[3] >> 28) == 11 && s.first % 6 == 0 && s.count % 6 == 0) {
    if (s.first == 0 && s.count == 6) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      v.TextureCube = {first_mip, mips, 0.0f};
    } else {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
      v.TextureCubeArray = {first_mip, mips, s.first, s.count / 6, 0.0f};
      image_flags |= shader::kImageArray;
    }
    return;
  }
  v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  v.Texture2DArray = {first_mip, mips, s.first, s.count, plane, 0.0f};
  image_flags |= shader::kImageArray;
}

// A view's ResourceMinLODClamp: each levelled dimension of the GDK's D3D12_SHADER_RESOURCE_VIEW_DESC
// has its own, at its own place in the union; others none (0).
float view_min_lod_clamp(const D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
  switch (v.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: return v.Texture1D.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: return v.Texture1DArray.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURE2D: return v.Texture2D.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return v.Texture2DArray.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURE3D: return v.Texture3D.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: return v.TextureCube.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return v.TextureCubeArray.ResourceMinLODClamp;
    default: return 0.0f;
  }
}

void set_view_min_lod_clamp(D3D12_SHADER_RESOURCE_VIEW_DESC& v, float clamp) {
  switch (v.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: v.Texture1D.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: v.Texture1DArray.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURE2D: v.Texture2D.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: v.Texture2DArray.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D: v.Texture3D.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: v.TextureCube.ResourceMinLODClamp = clamp; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: v.TextureCubeArray.ResourceMinLODClamp = clamp; break;
    default: break;
  }
}

}  // namespace

// Under the bindings' lock.
// Drops textures until `bytes` are freed, never one named in the last kIdleFrames frames or
// protected after coming back from a drop. First those of whose copy the title holds nothing any
// more (copy_held: the title streamed them out or reused the pages: no correct shader samples them;
// a texture made from a held level is judged by the levels its copy has, not its whole chain),
// then those no slot of the title's descriptor heaps names (native_view_refs: the game's own record
// of what it binds; it let them go by overwriting those slots), and only then those it still names;
// the least recently used first in each (Texture::last_use; the oldest made first among equals).
// last_use alone is a weak signal: a texture the GPU samples every frame through a slot that does
// not change is named again only on a view made, so it looks old (run 55: 21,154 of 30,660
// textures dropped for the budget were made again within 60 s). Their memory is freed once the GPU is past them (reclaim); a shader that
// still uses one asks for it again. The count dropped.
bool droppable(const Bindings* b, const Texture& t, uint64_t now) { return t.last_use + kIdleFrames <= b->frames && t.protect_until <= now; }
// The video memory drop_least_used could free now (every texture it may drop).
uint64_t droppable_bytes(const Bindings* b) {
  const uint64_t now = GetTickCount64();
  uint64_t bytes = 0;
  for (const Texture& t : b->textures) {
    if (droppable(b, t, now)) bytes += t.host_bytes ? t.host_bytes : t.size;
  }
  return bytes;
}
// Under the bindings' lock. Drops the textures `picked` (index, rank: as drop_least_used ranks them,
// 0 its copy no longer held, 1 named in no title heap, 2 named; from drop_given_away, 3 its memory
// unmapped by the game; from drop_released, 4 its memory released by the game; each once) in one
// pass. Their memory is freed once the GPU is past them (reclaim). The count dropped.
size_t drop_picked(Bindings* b, const std::vector<std::pair<size_t, int>>& picked) {
  if (picked.empty()) return 0;
  const uint64_t now = GetTickCount64();
  // The images of the textures dropped go in one pass at the end: a pass per texture walked every
  // image for each (run 35: 19,099 textures dropped at once, of 20,679).
  std::unordered_set<uint32_t> views_gone;
  size_t drop = 0;
  for (const auto& [index, rank] : picked) {
    Texture& old = b->textures[index];
    const uint32_t view_index = old.view;
    views_gone.insert(view_index);
    if (b->dropped_at.size() > 65536) {  // past the protection time they say nothing
      std::erase_if(b->dropped_at, [now](const auto& d) { return now - d.second >= kProtectMs; });
    }
    b->dropped_at[old.address] = now;
    static constexpr Bindings::DropCause kCause[] = {Bindings::kDropUnmapped, Bindings::kDropBudget, Bindings::kDropBudget,
                                                     Bindings::kDropGivenAway, Bindings::kDropReleased};
    b->note_gone(old.address, kCause[rank]);
    b->budget_drops_named += rank == 2;
    const uint64_t vram = old.host_bytes ? old.host_bytes : old.size;  // what our copy takes (levels on demand: less)
    b->evicted.push_back({b->frames, 0, g_drop_epoch.load(), std::move(old.resource), view_index, b->version_without(), old.address, 2, vram});
    // Its other T#s' views go with it (Texture::shared), released after the GPU as its own.
    for (const Texture::SharedView& v : old.shared) {
      views_gone.insert(v.view);
      b->evicted.push_back({b->frames, 0, g_drop_epoch.load(), nullptr, v.view, b->version_without(), old.address, 2, 0});
    }
    ++drop;
  }
  b->images.erase_if([&views_gone](const shader::ImageBinding& i) { return views_gone.count(i.srv) != 0; });
  ++g_drop_epoch;
  for (const uint32_t view : views_gone) {
    if (const auto it = b->by_view.find(view); it != b->by_view.end()) b->erase_texture(it->second);
  }
  b->table_dirty = true;
  return drop;
}
size_t drop_least_used(Bindings* b, uint64_t bytes) {
  // AMERICAS_TEXTURE_DROPS=0 (diagnosis): none dropped (a texture that does not fit is still not
  // made). Every lost device of runs 1202-1624 to 2006 was a GPU page fault shortly after a batch
  // of these drops; this tells whether they are the cause.
  static const bool off = [] {
    char text[8] = {};
    return GetEnvironmentVariableA("AMERICAS_TEXTURE_DROPS", text, sizeof text) && text[0] == '0';
  }();
  if (off) return 0;
  const uint64_t now = GetTickCount64();
  struct Candidate {
    size_t index;
    int rank;  // 0: its copy no longer held (copy_held), 1: named in no title heap, 2: named
    uint64_t last_use;
  };
  std::vector<Candidate> order;
  order.reserve(b->textures.size());
  size_t ranked[3] = {};
  for (size_t k = 0; k < b->textures.size(); ++k) {
    const Texture& t = b->textures[k];
    if (!droppable(b, t, now)) continue;
    const int rank = t.released_event > t.named_event || !copy_held(t) ? 0 : named_slots(t) == 0 ? 1 : 2;
    ++ranked[rank];
    order.push_back({k, rank, t.last_use});
  }
  std::stable_sort(order.begin(), order.end(), [](const Candidate& x, const Candidate& y) {
    return x.rank != y.rank ? x.rank < y.rank : x.last_use < y.last_use;
  });
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("bindings: %s to free: %zu of %zu textures idle %llu frames or more: %zu whose copy the title holds nothing of, %zu named in "
         "no title heap, %zu still named",
         format_bytes(bytes).c_str(), order.size(), b->textures.size(), static_cast<unsigned long long>(kIdleFrames), ranked[0], ranked[1],
         ranked[2]);
  }
  std::vector<std::pair<size_t, int>> picked;
  uint64_t freed = 0;
  for (const Candidate& c : order) {
    if (freed >= bytes) break;
    const Texture& t = b->textures[c.index];
    freed += t.host_bytes ? t.host_bytes : t.size;
    picked.emplace_back(c.index, c.rank);
  }
  const size_t drop = drop_picked(b, picked);
  b->budget_drops += drop;
  return drop;
}

// The safety net for texture copies (bindings_internal.h; docs/notes/memory-plan.md, "The plan
// (2026-12-11)"). The commit room: on AMD's driver a byte of video memory costs a byte of the
// process's commit like RAM (memory_owners.cpp), and every physical page the game holds must still
// find commit when it is touched (run 59: our textures took the commit that was left, the game's
// next page was refused and it crashed). The card's room: DXGI's budget does not subtract what other
// processes hold (video-memory.md, run 91). No share kept ahead: run 197's margin (the most the rest
// grew in a frame, 2.2 GiB) dropped 44,718 copies, 43% of them asked for again within 60 s.
TextureRoom texture_room() {
  TextureRoom r;
  present::HostGpu* gpu = present::host_gpu();
  Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
  DXGI_QUERY_VIDEO_MEMORY_INFO local{};
  if (!gpu || !gpu->adapter || FAILED(gpu->adapter.As(&a3)) || FAILED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
      !local.Budget) {
    return r;
  }
  r.used = local.CurrentUsage;
  r.budget = local.Budget;
  // The title's budget left is the title's (hle::title_budget_left): the commit it may still take
  // is not ours to fill, or its next allocation is refused while our copies sit in that room
  // (runs 247-253 ended so, the net never having fired).
  r.title_left = hle::title_budget_left();
  const int64_t room = mem::title_memory().commit_room();
  r.commit = room == INT64_MAX ? UINT64_MAX
                               : static_cast<uint64_t>(std::max<int64_t>(static_cast<int64_t>(r.used) + room - static_cast<int64_t>(r.title_left), 0));
  r.card = UINT64_MAX;
  if (present::card_memory(r.card_size, r.card_resident)) r.card = r.used + (r.card_size > r.card_resident ? r.card_size - r.card_resident : 0);
  r.limit = std::max<uint64_t>(std::min({r.budget, r.commit, r.card}), 1);
  return r;
}

// Under the bindings' lock, at each frame's end: our copies follow the game. A texture whose GPU
// pages the game changed (gone_views) goes once no frame in flight can use it (droppable) when the
// game holds nothing of its memory any more: on the console that texture no longer exists, as the
// game's streaming let it go within its own Series S budget. One still held stays (it reads what the
// memory holds, as the console's would; the write watch uploads it again). Whether a descriptor heap
// names it says nothing: the game keeps texture descriptors in plain memory too (run 198: of 50,465
// copies dropped for naming in no heap, 42% were asked for again within 60 s). Before, these copies
// stayed until the card was full (run 195: 1.7 GiB whose memory was gone).
void drop_given_away(Bindings* b) {
  if (b->gone_views.empty()) return;
  const uint64_t now = GetTickCount64();
  std::vector<std::pair<size_t, int>> picked;
  uint64_t bytes = 0;
  for (auto it = b->gone_views.begin(); it != b->gone_views.end();) {
    const auto at = b->by_view.find(*it);
    if (at == b->by_view.end()) {  // gone already
      it = b->gone_views.erase(it);
      continue;
    }
    const Texture& t = b->textures[at->second];
    if (!droppable(b, t, now)) {  // in use these frames: judged again later
      ++it;
      continue;
    }
    if (!copy_held(t)) {
      picked.emplace_back(at->second, 3);
      bytes += t.host_bytes ? t.host_bytes : t.size;
    }
    it = b->gone_views.erase(it);
  }
  const size_t n = drop_picked(b, picked);
  b->gone_drops += n;
  b->gone_bytes += bytes;
}

// Under the bindings' lock, at each frame's end: the title released the memory these copies were
// made from (the streaming pager's chunks, title_hooks.h). On the console nothing reads that memory
// as these textures any more until the title makes a view of it again: a copy made or named by a
// view after the release (a later event) is left as it is. The others are kept, marked released:
// dropped at once (run 248's rule until 2026-12-18), 62% of them were made again within 60 s (run
// 1218-0000: 96,589 of 156,765), each a new texture, its tiles, its view slot and the scans' ask of
// its T# (443,561 asks, 148 s). Kept, the view that names one again finds it (and reads its bytes
// again, as for any view made again); a released copy no slot names uploads nothing (end_upkeep's
// unnamed wait). Those no view names within kReleasedKeepMs are dropped (expire_released); the
// budget drops released ones first (drop_least_used).
void drop_released(Bindings* b) {
  std::vector<ReleasedRange> released;
  {
    std::lock_guard q(g_released_lock);
    released.swap(g_released);
  }
  if (released.empty()) return;
  const uint64_t now = GetTickCount64();
  uint64_t bytes = 0;
  for (const ReleasedRange& r : released) {
    b->each_texture_over(r.address, r.end, [&](size_t k) {
      Texture& t = b->textures[k];
      if (t.named_event >= r.event || t.released_event > t.named_event) return;
      t.released_event = r.event;
      b->released_kept.push_back({t.view, r.event, now});
      ++b->released_kept_count;
      bytes += t.host_bytes ? t.host_bytes : t.size;
    });
  }
  b->released_bytes += bytes;
}

// Under the bindings' lock, at each frame's end: kept released copies no view named again within
// kReleasedKeepMs are dropped (as drop_released did at once before).
void expire_released(Bindings* b) {
  const uint64_t now = GetTickCount64();
  std::vector<std::pair<size_t, int>> picked;
  std::unordered_set<size_t> taken;
  while (!b->released_kept.empty() && now - b->released_kept.front().tick >= kReleasedKeepMs) {
    const Bindings::ReleasedKept kept = b->released_kept.front();
    b->released_kept.pop_front();
    const uint32_t view = kept.view;
    const auto it = b->by_view.find(view);
    if (it == b->by_view.end()) continue;  // gone meanwhile
    const Texture& t = b->textures[it->second];
    if (t.released_event != kept.event || t.released_event <= t.named_event) continue;  // named again, or another texture or release since
    if (!droppable(b, t, now) || !taken.insert(it->second).second) continue;
    picked.emplace_back(it->second, 4);
  }
  b->released_expired += drop_picked(b, picked);
}

namespace {

// What drain_chunks gave back (or, dry, would).
struct Drained {
  size_t chunks = 0;        // set draining
  uint64_t bytes = 0;       // their bytes
  size_t moving = 0;        // their textures in use, to move
  uint64_t moving_bytes = 0;
  size_t moved = 0;         // of those, moved
  size_t going = 0;         // their idle textures, to drop
  size_t dropped = 0;       // of those, dropped
  size_t pinned = 0;        // chunks a texture in use that cannot move keeps
  uint64_t pinned_free = 0;  // their free bytes
  // The textures in use that cannot move, by why (is_movable): placed, an array, 3D, another
  // layout; with their video memory. What keeps the pool's free tiles from going back.
  size_t unmovable[4] = {};
  uint64_t unmovable_bytes[4] = {};
};

// Under the bindings' lock: pool chunks given back whole, as the reference's draining blocks do
// (ref\lobomfz--victory-xmem pool.rs, resource.rs `let_go_idle`), the emptiest first, until `need`
// bytes of chunks or `most` chunks. A chunk qualifies when no texture in use pins it (one that
// cannot move: a placed texture, an array) and its textures in use fit in the free tiles of the
// chunks that stay with `slack` bytes of them still free. Those move there (move_textures), the
// idle ones are dropped; the chunk goes once the GPU is past them (pool_drain). `dry`: counted only.
Drained drain_chunks(Bindings* b, const std::vector<PoolChunk>& chunks, uint64_t need, uint64_t slack, size_t most, bool dry) {
  Drained d;
  // Each chunk's textures, and whether one of them is in use and cannot move (then the chunk
  // stays); those in use that can move go to tiles of other chunks.
  struct Use {
    std::vector<size_t> textures;
    bool pinned = false;  // a texture in use that cannot move
    uint64_t moving = 0;  // the video memory of those in use that move
  };
  std::unordered_map<const void*, Use> by_heap;
  const uint64_t now = GetTickCount64();
  const auto in_use = [&](const Texture& t) {
    // Named these frames, or named by a slot of the game's descriptor heaps (a shader may index it
    // any time; last_use does not see reads through a slot that does not change: run 200 gave back
    // chunks of textures idle 4 frames by last_use, and 96% of them were asked for again within 60 s).
    return !droppable(b, t, now) || named_slots(t) != 0;
  };
  for (size_t k = 0; k < b->textures.size(); ++k) {
    const Texture& t = b->textures[k];
    if (t.heaps.empty() || !t.resource) continue;
    const bool used = in_use(t);
    const bool movable = used && is_movable(t);
    if (used && !movable) {
      const D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
      const int why = rd.Layout != D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ? 0
                      : rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D   ? 2
                      : rd.DepthOrArraySize > 1                               ? 1
                                                                              : 3;
      ++d.unmovable[why];
      d.unmovable_bytes[why] += t.host_bytes;
    }
    for (const void* h : t.heaps) {
      Use& u = by_heap[h];
      u.textures.push_back(k);
      u.pinned |= used && !movable;
      u.moving += movable ? t.host_bytes : 0;
    }
  }
  // Room to move into: the free tiles of the chunks that stay.
  uint64_t room_left = 0;
  std::vector<const PoolChunk*> order;
  for (const PoolChunk& c : chunks) {
    if (c.draining) continue;
    room_left += c.free;
    const auto it = by_heap.find(c.heap);
    if (it == by_heap.end() || c.free >= c.bytes) continue;
    if (it->second.pinned) {
      ++d.pinned;
      d.pinned_free += c.free;
      continue;
    }
    order.push_back(&c);
  }
  std::sort(order.begin(), order.end(), [](const PoolChunk* x, const PoolChunk* y) { return x->bytes - x->free < y->bytes - y->free; });
  std::vector<const void*> draining;
  std::unordered_set<size_t> going, moving;
  for (const PoolChunk* c : order) {
    if (!need || draining.size() >= most) break;
    const Use& u = by_heap[c->heap];
    if (room_left < c->free + u.moving + slack) continue;  // its textures in use would not fit elsewhere
    room_left -= c->free + u.moving;
    draining.push_back(c->heap);
    d.bytes += c->bytes;
    for (const size_t k : u.textures) (in_use(b->textures[k]) ? moving : going).insert(k);
    need = need > c->bytes ? need - c->bytes : 0;
  }
  d.chunks = draining.size();
  d.moving = moving.size();
  d.going = going.size();
  for (const size_t k : moving) d.moving_bytes += b->textures[k].host_bytes;
  if (dry || draining.empty()) return d;
  pool_drain(draining);  // first: the moves take no tiles there
  d.moved = move_textures(b, std::vector<size_t>(moving.begin(), moving.end()));
  std::vector<std::pair<size_t, int>> picked;
  for (const size_t k : going) picked.emplace_back(k, copy_held(b->textures[k]) ? 1 : 0);
  std::sort(picked.begin(), picked.end());
  d.dropped = drop_picked(b, picked);
  return d;
}

}  // namespace

// For the memory line: what keeping the pool's free tiles to one chunk would give back now (no rule
// does yet: docs/notes/memory-plan.md section 7). A chunk goes back only whole, and textures dropped
// elsewhere leave free tiles scattered over the chunks (run 253: 1.2 GiB of 5.1 GiB at its end).
std::string pool_compaction_census(Bindings* b) {
  const std::vector<PoolChunk> chunks = pool_chunks();
  const Drained d = drain_chunks(b, chunks, UINT64_MAX, kPoolChunkBytes, SIZE_MAX, true);
  return "the pool's free tiles kept to a chunk would give back " + std::to_string(d.chunks) + " chunks (" + format_bytes(d.bytes) +
         "), moving " + std::to_string(d.moving) + " textures in use (" + format_bytes(d.moving_bytes) + "), dropping " + std::to_string(d.going) +
         " idle ones; chunks pinned by a texture in use that cannot move " + std::to_string(d.pinned) + " (" + format_bytes(d.pinned_free) +
         " free in them; textures in use that cannot move: placed " + std::to_string(d.unmovable[0]) + " (" + format_bytes(d.unmovable_bytes[0]) +
         "), arrays " + std::to_string(d.unmovable[1]) + " (" + format_bytes(d.unmovable_bytes[1]) + "), 3D " + std::to_string(d.unmovable[2]) +
         " (" + format_bytes(d.unmovable_bytes[2]) + "), other " + std::to_string(d.unmovable[3]) + " (" + format_bytes(d.unmovable_bytes[3]) + "))";
}

// Under the bindings' lock, at each frame's end: the safety net, should our usage pass the limit
// (copies following the game keep it from firing; the memory line counts it as "the budget").
// Usage is DXGI's, free tiles of the pool included: they are the card's memory as much as any, and
// run 199 went 1.1 GiB over the budget while usage less them looked under it. Free tiles go back
// only with their whole chunk, so the net gives chunks back whole, as the reference's draining
// blocks do (ref\lobomfz--victory-xmem pool.rs, resource.rs `let_go_idle`): chunks whose textures
// are all idle and named by no slot of the game's heaps, the emptiest first, are set draining (pool_drain: new tiles go elsewhere) and their
// textures dropped; each chunk goes once the GPU is past them. Chunks draining already count as on
// their way. Only when no such chunk is left, the least recently used copies go (drop_least_used).
// Every frame: targets and ray-tracing builds come without asking. AMERICAS_TEXTURE_BUDGET_MB (a
// setting, none by default): our textures' bytes kept under it. (Before 2026-12-02: a quarter of
// the budget for textures and the oldest tenth dropped each time: 7,152 drops of textures in use by
// run 1202-1010's world; docs\archive\research-vram-and-amd-features-2026-12-01.md item 3, HANDOFF rule 4.)
void look_at_room(Bindings* b) {
  const TextureRoom room = texture_room();
  if (!room.limit) return;
  static const uint64_t asked = [] {
    char text[16] = {};
    return GetEnvironmentVariableA("AMERICAS_TEXTURE_BUDGET_MB", text, sizeof text) ? std::strtoull(text, nullptr, 10) << 20 : 0ull;
  }();
  uint64_t lru = 0;  // bytes for drop_least_used
  if (asked) {
    uint64_t texture_bytes = 0;
    for (const Texture& t : b->textures) texture_bytes += t.size;
    if (texture_bytes > asked) lru = texture_bytes - asked;
  }
  if (room.used > room.limit) {
    const std::vector<PoolChunk> chunks = pool_chunks();
    uint64_t coming_back = 0;
    for (const PoolChunk& c : chunks) coming_back += c.draining ? c.bytes : 0;
    uint64_t need = room.used - room.limit > coming_back ? room.used - room.limit - coming_back : 0;
    if (need) {
      const Drained d = drain_chunks(b, chunks, need, 0, SIZE_MAX, false);
      b->budget_drops += d.dropped;
      b->chunks_drained += d.chunks;
      if (d.chunks) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
          logf("bindings: video memory %s of %s: %zu pool chunks given back whole (%zu textures in use in them moved of %zu, %zu idle ones dropped)",
               format_bytes(room.used).c_str(), format_bytes(room.limit).c_str(), d.chunks, d.moved, d.moving, d.dropped);
        }
      }
      need = need > d.bytes ? need - d.bytes : 0;
      lru = std::max(lru, need);
    }
  }
  if (!lru) return;
  const size_t drop = drop_least_used(b, lru);
  static std::atomic<int> told{0};
  if (drop && told.fetch_add(1, std::memory_order_relaxed) < 8) {
    logf("bindings: video memory %s of %s: %zu least recently used textures dropped (%s needed)", format_bytes(room.used).c_str(),
         format_bytes(room.limit).c_str(), drop, format_bytes(lru).c_str());
  }
}

std::string texture_room_line() {
  const TextureRoom r = texture_room();
  if (!r.limit) return "the textures' limit not known";
  const auto bound = [](uint64_t v) { return v == UINT64_MAX ? std::string("none") : format_bytes(v); };
  return "the textures' limit " + format_bytes(r.limit) + " (the least of: DXGI's budget " + bound(r.budget) + ", the card's room " +
         bound(r.card) + ", the commit room " + bound(r.commit) + " with the title's budget left " + format_bytes(r.title_left) +
         " kept for it), our usage " + format_bytes(r.used) + "; the card " +
         format_bytes(r.card_resident) + " resident of " + format_bytes(r.card_size) + " for every process";
}

bool title_committed(uint64_t at, uint64_t size) {
  for (const uint64_t end = at + size; at < end;) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    at = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
  }
  return true;
}

// Whether the title holds any of [at, at + size): a page the GPU maps, or committed memory.
bool title_holds_any(uint64_t at, uint64_t size) {
  constexpr uint64_t kPage = 64 * 1024;
  for (uint64_t page = at & ~(kPage - 1); page < at + size; page += kPage) {
    if (gpu_maps(std::max(page, at), 1)) return true;
  }
  for (const uint64_t end = at + size; at < end;) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof mbi)) return false;
    if (mbi.State == MEM_COMMIT) return true;
    at = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
  }
  return false;
}

uint32_t first_held_level(uint64_t address, const TextureLayout& l, uint64_t next_start) {
  if (l.planes != 1 || l.layers != 1 || l.subresources.size() < l.mips) return 0;
  for (uint32_t m = 0; m < l.mips; ++m) {
    const SubresourceLayout& s = l.subresources[m];
    const uint64_t at = address + s.offset, size = s.in_tail ? l.block_bytes : s.size;
    if (at + size <= next_start && (gpu_maps(at, size) || title_committed(at, size))) return m;
  }
  return l.mips;
}

bool copy_held(const Texture& t) {
  const TextureLayout& l = t.layout;
  if (l.planes != 1 || l.layers != 1 || l.mips < 2 || l.subresources.size() < l.mips) {
    return gpu_maps(t.address, t.size) || title_committed(t.address, t.size);
  }
  // Smallest first: the level a texture keeps longest. The page table for each, then the smallest's
  // commit (one query a texture: the memory line asks this of every texture).
  const auto range = [&](uint32_t m) {
    const SubresourceLayout& s = l.subresources[m];
    return std::pair<uint64_t, uint64_t>{t.address + s.offset, s.in_tail ? l.block_bytes : s.size};
  };
  const uint32_t first = std::min(t.first_level, l.mips - 1);
  for (uint32_t m = l.mips; m-- > first;) {
    const auto [at, size] = range(m);
    if (gpu_maps(at, size)) return true;
  }
  const auto [at, size] = range(l.mips - 1);
  return title_committed(at, size);
}

// The video memory a texture's copy takes as add_texture makes it: from its first held level on
// with levels on demand (a 2D texture of several levels; none before the first its T#'s view
// reads), else all of it.
uint64_t copy_bytes(const Bindings* b, const D3D12_RESOURCE_DESC& resource, uint64_t address, const TextureLayout& layout, uint32_t mips,
                    const uint32_t words[8]) {
  if (!levels_on_demand() || resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D || mips <= 1 || layout.subresources.size() < mips) {
    return layout.size;
  }
  const uint32_t first =
      std::min(std::max(first_held_level(address, layout, b->next_texture_after(address)), tsharp_first_level(words, mips)), mips - 1);
  if (!first) return layout.size;
  uint64_t bytes = 0;
  bool tail = false;
  for (uint32_t m = first; m < mips; ++m) {
    const SubresourceLayout& s = layout.subresources[m];
    if (s.in_tail) {
      tail = true;
    } else {
      bytes += s.size;
    }
  }
  return std::min(layout.size, bytes + (tail ? layout.block_bytes : 0));
}

// On by default since 2026-12-03 (runs 0749-0809: 2.4-4.1 GiB of levels not made, nothing
// failed); AMERICAS_LEVELS_ON_DEMAND=0 makes every copy whole as before.
bool levels_on_demand() {
  static const bool on = [] {
    char v[8] = {};
    const bool off = GetEnvironmentVariableA("AMERICAS_LEVELS_ON_DEMAND", v, sizeof v) && v[0] == '0';
    logf("bindings: levels on demand (AMERICAS_LEVELS_ON_DEMAND): %s", off ? "off: every copy has all its levels"
                                                                          : "on: textures get memory only from their first held level");
    return !off;
  }();
  return on;
}

DXGI_FORMAT texel_write_format(DXGI_FORMAT f) {
  switch (format_size(f).bytes) {
    case 1: return DXGI_FORMAT_R8_UINT;
    case 2: return DXGI_FORMAT_R16_UINT;
    case 4: return DXGI_FORMAT_R32_UINT;
    case 8: return DXGI_FORMAT_R32G32_UINT;
    case 16: return DXGI_FORMAT_R32G32B32A32_UINT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

bool title_texture_writable(ID3D12Device* device, DXGI_FORMAT f, std::vector<DXGI_FORMAT>* casts) {
  // Per format, whether the upload program can write it and the formats its views may be cast to:
  // worked out once for every format (asked at each texture made: the walk over the formats was
  // 1.4% of the CPU's running samples in the stress flight, run 1218-0504).
  struct Writable {
    bool ok = false;
    std::vector<DXGI_FORMAT> casts;
  };
  static const std::vector<Writable> table = [] {
    const auto typeless = [](uint32_t n) {
      switch (n) {
        case 1: case 5: case 9: case 15: case 19: case 23: case 27: case 33: case 39: case 44: case 48: case 53: case 60: case 70:
        case 73: case 76: case 79: case 82: case 90: case 92: case 94: case 97: return true;
        default: return false;
      }
    };
    // Depth formats and the depth-with-stencil families take no unordered access (their views are
    // of planes).
    const auto depth = [](uint32_t n) {
      const uint32_t family = format_family(static_cast<DXGI_FORMAT>(n));
      return n == DXGI_FORMAT_D32_FLOAT || n == DXGI_FORMAT_D16_UNORM || family == DXGI_FORMAT_R32G8X24_TYPELESS || family == DXGI_FORMAT_R24G8_TYPELESS;
    };
    std::vector<Writable> t(DXGI_FORMAT_B4G4R4A4_UNORM + 1);
    for (uint32_t k = 1; k <= DXGI_FORMAT_B4G4R4A4_UNORM; ++k) {
      const DXGI_FORMAT f = static_cast<DXGI_FORMAT>(k);
      // Formats of one element a texel (block-compressed: a block of 4x4); not the packed pairs
      // (R8G8_B8G8, G8R8_G8B8) nor R1.
      const FormatSize size = format_size(f);
      const bool compressed = (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) || (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB);
      const bool elements = compressed ? size.block == 4 : size.block == 1 && f != DXGI_FORMAT_R8G8_B8G8_UNORM && f != DXGI_FORMAT_G8R8_G8B8_UNORM;
      const DXGI_FORMAT as = texel_write_format(f);
      if (as == DXGI_FORMAT_UNKNOWN || !elements || depth(k)) continue;
      Writable& w = t[k];
      w.ok = true;
      if (as != f) w.casts.push_back(as);
      for (uint32_t n = 1; n <= DXGI_FORMAT_B4G4R4A4_UNORM; ++n) {
        if (n == k || n == static_cast<uint32_t>(as) || typeless(n) || depth(n)) continue;
        if (format_family(static_cast<DXGI_FORMAT>(n)) == format_family(f)) w.casts.push_back(static_cast<DXGI_FORMAT>(n));
      }
    }
    return t;
  }();
  if (f <= DXGI_FORMAT_UNKNOWN || f > DXGI_FORMAT_B4G4R4A4_UNORM || !table[f].ok || !relaxed_format_casting(device)) return false;
  if (casts) *casts = table[f].casts;
  return true;
}

namespace {

// How a title texture is made (make_texture).
enum class Made { kPlaced, kReserved, kCommitted };

// A title texture of `d`: placed at `offset` of `heap`, reserved, or committed in video memory.
// One the upload program can write (title_texture_writable, and `writable`) is made with unordered
// access and its castable list by ID3D12Device10's calls; if the device refuses that, as before
// (uploaded on the CPU then). Its size and alignment: texture_allocation.
HRESULT make_texture(ID3D12Device* device, Made how, D3D12_RESOURCE_DESC d, ID3D12Heap* heap, uint64_t offset, bool writable,
                     ComPtr<ID3D12Resource>& out) {
  d.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  std::vector<DXGI_FORMAT> casts;
  ComPtr<ID3D12Device10> d10;
  if (writable && title_texture_writable(device, d.Format, &casts) && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d10)))) {
    D3D12_RESOURCE_DESC w = d;
    w.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_DESC1 w1{w.Dimension, w.Alignment, w.Width, w.Height, w.DepthOrArraySize, w.MipLevels, w.Format, w.SampleDesc, w.Layout,
                                  w.Flags, {}};
    const UINT32 n = static_cast<UINT32>(casts.size());
    const DXGI_FORMAT* list = casts.empty() ? nullptr : casts.data();
    HRESULT hr = E_FAIL;
    switch (how) {
      case Made::kPlaced:
        hr = d10->CreatePlacedResource2(heap, offset, &w1, D3D12_BARRIER_LAYOUT_COMMON, nullptr, n, list, IID_PPV_ARGS(&out));
        break;
      case Made::kReserved:
        hr = d10->CreateReservedResource2(&w, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, n, list, IID_PPV_ARGS(&out));
        break;
      case Made::kCommitted: {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hr = d10->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &w1, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, n, list, IID_PPV_ARGS(&out));
        break;
      }
    }
    if (SUCCEEDED(hr)) return hr;
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      logf("gpu: a title texture %llux%u format %u not made for the upload program to write (0x%08lx): made as before, uploaded on the CPU",
           static_cast<unsigned long long>(d.Width), d.Height, d.Format, static_cast<unsigned long>(hr));
    }
  }
  switch (how) {
    case Made::kPlaced: return device->CreatePlacedResource(heap, offset, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    case Made::kReserved: return device->CreateReservedResource(&d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    case Made::kCommitted: {
      D3D12_HEAP_PROPERTIES hp{};
      hp.Type = D3D12_HEAP_TYPE_DEFAULT;
      return device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    }
  }
  return E_FAIL;
}

// The size and alignment a title texture of `d` takes as make_texture makes it (with its castable
// list, GetResourceAllocationInfo3, when the upload program can write it).
D3D12_RESOURCE_ALLOCATION_INFO texture_allocation(ID3D12Device* device, const D3D12_RESOURCE_DESC& d) {
  std::vector<DXGI_FORMAT> casts;
  ComPtr<ID3D12Device12> d12;
  if (title_texture_writable(device, d.Format, &casts) && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d12)))) {
    const D3D12_RESOURCE_DESC1 w1{d.Dimension, d.Alignment, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.Format, d.SampleDesc, d.Layout,
                                  d.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, {}};
    const UINT32 n = static_cast<UINT32>(casts.size());
    const DXGI_FORMAT* const lists[] = {casts.empty() ? nullptr : casts.data()};
    return d12->GetResourceAllocationInfo3(0, 1, &w1, &n, lists, nullptr);
  }
  return device->GetResourceAllocationInfo(0, 1, &d);
}

// {3d1c4a7e-52b8-4f0e-8c61-9a2e7d0b5f13}: a reserved texture's heap, held by the texture.
constexpr GUID kLevelsHeapGuid = {0x3d1c4a7e, 0x52b8, 0x4f0e, {0x8c, 0x61, 0x9a, 0x2e, 0x7d, 0x0b, 0x5f, 0x13}};
// The heap of the levels from `from` on that arrived later (map_more_levels): one GUID each (a
// texture's first level only moves down, so each is set once).
GUID more_levels_guid(uint32_t from) {
  GUID g = kLevelsHeapGuid;
  g.Data2 = static_cast<unsigned short>(0x8000u | from);
  return g;
}

// Tiles of a reserved texture to map: a whole standard level (`width` x `height` tiles a slice of
// it), or its packed levels (`width` the packed tiles, `height` 1: their coordinate is the tile's
// index).
struct TileRegion {
  UINT subresource, tiles, width, height;
};

// The regions of reserved texture `r` from level `from` up to `to` (standard levels; the packed
// levels too when `packed`), by GetResourceTiling.
std::vector<TileRegion> tile_regions(ID3D12Device* device, ID3D12Resource* r, uint32_t from, uint32_t to, bool packed, UINT& tiles) {
  const D3D12_RESOURCE_DESC d = r->GetDesc();
  UINT total = 0, count = d.MipLevels;
  D3D12_PACKED_MIP_INFO info{};
  D3D12_TILE_SHAPE shape{};
  std::vector<D3D12_SUBRESOURCE_TILING> tilings(count);
  device->GetResourceTiling(r, &total, &info, &shape, &count, 0, tilings.data());
  std::vector<TileRegion> regions;
  tiles = 0;
  for (UINT m = from; m < to && m < info.NumStandardMips && m < count; ++m) {
    const D3D12_SUBRESOURCE_TILING& t = tilings[m];
    const UINT n = t.WidthInTiles * t.HeightInTiles * t.DepthInTiles;
    if (!n) continue;
    regions.push_back({m, n, t.WidthInTiles, t.HeightInTiles});
    tiles += n;
  }
  if (packed && info.NumPackedMips && info.NumTilesForPackedMips) {  // the smallest levels share tiles
    regions.push_back({info.NumStandardMips, info.NumTilesForPackedMips, info.NumTilesForPackedMips, 1});
    tiles += info.NumTilesForPackedMips;
  }
  return regions;
}

// Maps `regions` of reserved texture `r` (`tiles` in all) onto tiles of the pool (pool_take: runs
// of any of its heaps), one UpdateTileMappings per heap on the host queue now, and keeps them with
// the texture under `guid`; `heaps` (when given) gets the pool chunks used. False when the pool has
// no room.
bool map_pool_tiles(ID3D12Device* device, present::HostGpu* gpu, ID3D12Resource* r, const std::vector<TileRegion>& regions, UINT tiles,
                    PoolGrow grow, const GUID& guid, const char* what, std::vector<const void*>* heaps) {
  std::vector<PoolRun> runs;
  const ComPtr<IUnknown> holder = pool_take(device, tiles, false, grow, runs);
  if (!holder) return false;
  // The regions' tiles in order, cut where a run of the pool ends: each piece a region (from its
  // tile's coordinate, linear) and a range of the same length.
  struct Mapping {
    ID3D12Heap* heap;
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> at;
    std::vector<D3D12_TILE_REGION_SIZE> size;
    std::vector<UINT> starts, counts;
  };
  std::vector<Mapping> mappings;
  size_t region = 0;
  UINT into = 0;  // tiles of `region` already placed
  for (const PoolRun& run : runs) {
    auto it = std::find_if(mappings.begin(), mappings.end(), [&](const Mapping& m) { return m.heap == run.heap; });
    if (it == mappings.end()) it = mappings.insert(mappings.end(), Mapping{run.heap, {}, {}, {}, {}});
    UINT first = run.first, left = run.count;
    while (left && region < regions.size()) {
      const TileRegion& g = regions[region];
      const UINT n = std::min(left, g.tiles - into);
      it->at.push_back({into % g.width, (into / g.width) % g.height, into / (g.width * g.height), g.subresource});
      it->size.push_back({n, FALSE, 0, 0, 0});
      it->starts.push_back(first);
      it->counts.push_back(n);
      first += n;
      left -= n;
      into += n;
      if (into == g.tiles) {
        ++region;
        into = 0;
      }
    }
  }
  for (const Mapping& m : mappings) {
    const UINT n = static_cast<UINT>(m.at.size());
    gpu->queue->UpdateTileMappings(r, n, m.at.data(), m.size.data(), m.heap, n, nullptr, m.starts.data(), m.counts.data(),
                                   D3D12_TILE_MAPPING_FLAG_NONE);
    present::check_queue_removed(gpu->queue.Get(), what, [&] {
      return present::describe_tiles(r, n, m.at.data(), m.size.data(), m.heap, n, nullptr, m.starts.data(), m.counts.data());
    });
  }
  r->SetPrivateDataInterface(guid, holder.Get());
  if (heaps) {
    for (const PoolRun& run : runs) {
      if (std::find(heaps->begin(), heaps->end(), static_cast<const void*>(run.heap)) == heaps->end()) heaps->push_back(run.heap);
    }
  }
  return true;
}

// A reserved texture of `desc` (every level, so level numbers and sizes are the title's) with
// tiles of the pool under the levels from `first` on, mapped on the host queue now: the queue runs
// it before any upload of the texture, which is recorded later (one direct queue runs all our
// work). Levels before `first` have no memory: reads give zeros, writes are dropped (tiled
// resources tier 2 and up), and the view clamps to `first`. The heap goes with the texture.
// One slice (a 2D texture or a volume: GetResourceTiling's levels are the first slice's).
// Null when the format cannot be tiled, the pool has no room or the device refuses.
ComPtr<ID3D12Resource> make_from_level(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, uint32_t first, bool urgent, uint64_t& bytes,
                                       std::vector<const void*>* heaps) {
  present::HostGpu* gpu = present::host_gpu();
  D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{desc.Format, {}, {}};
  if (!gpu || FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_TILED)) {
    return nullptr;
  }
  D3D12_RESOURCE_DESC d = desc;
  d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  d.Alignment = 0;
  ComPtr<ID3D12Resource> r;
  if (FAILED(make_texture(device, Made::kReserved, d, nullptr, 0, true, r))) return nullptr;
  UINT tiles = 0;
  const std::vector<TileRegion> regions = tile_regions(device, r.Get(), first, d.MipLevels, true, tiles);
  if (!tiles) return nullptr;
  if (!map_pool_tiles(device, gpu, r.Get(), regions, tiles, urgent ? PoolGrow::kUrgent : PoolGrow::kYes, kLevelsHeapGuid,
                      "UpdateTileMappings (a texture's held levels)", heaps)) {
    return nullptr;
  }
  bytes = uint64_t{tiles} * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
  return r;
}

}  // namespace

bool map_more_levels(ID3D12Device* device, ID3D12Resource* r, uint32_t from, uint32_t first_now, uint64_t address, uint64_t& bytes,
                     std::vector<const void*>* heaps) {
  bytes = 0;
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || !device || !r || from >= first_now) return false;
  // The standard levels among them (the packed ones, the smallest, were mapped with the first).
  UINT tiles = 0;
  const std::vector<TileRegion> regions = tile_regions(device, r, from, first_now, false, tiles);
  if (!tiles) return true;  // packed levels only: there already
  (void)address;
  if (!map_pool_tiles(device, gpu, r, regions, tiles, PoolGrow::kYes, more_levels_guid(from), "UpdateTileMappings (a texture's larger levels)", heaps)) {
    return false;
  }
  bytes = uint64_t{tiles} * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
  return true;
}

bool is_movable(const Texture& t) {
  if (!t.resource || t.heaps.empty()) return false;
  const D3D12_RESOURCE_DESC d = t.resource->GetDesc();
  return d.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE && d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1;
}

size_t move_textures(Bindings* b, const std::vector<size_t>& ks) {
  present::HostGpu* gpu = present::host_gpu();
  ID3D12Device* const device = b->device.Get();
  if (!gpu || !device || ks.empty()) return 0;
  Bindings::MoveList* m = nullptr;
  for (Bindings::MoveList& c : b->move_lists) {
    if (gpu->done(c.fence)) {
      m = &c;
      break;
    }
  }
  if (m) {
    if (FAILED(m->allocator->Reset()) || FAILED(m->list->Reset(m->allocator.Get(), nullptr))) return 0;
  } else {
    Bindings::MoveList c;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&c.allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.allocator.Get(), nullptr, IID_PPV_ARGS(&c.list)))) {
      return 0;
    }
    c.list->SetName(L"textures moved out of draining pool chunks");
    b->move_lists.push_back(std::move(c));
    m = &b->move_lists.back();
  }
  struct Move {
    size_t k;
    ComPtr<ID3D12Resource> twin;
    std::vector<TileRegion> regions;
    std::vector<const void*> heaps;
    uint64_t bytes;
  };
  std::vector<Move> moves;
  for (const size_t k : ks) {
    Texture& t = b->textures[k];
    if (!is_movable(t)) continue;
    // Made as the texture was: writable by the upload program if it is.
    const D3D12_RESOURCE_DESC d = t.resource->GetDesc();
    ComPtr<ID3D12Resource> twin;
    if (FAILED(make_texture(device, Made::kReserved, d, nullptr, 0, (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0, twin))) break;
    UINT tiles = 0;
    std::vector<TileRegion> regions = tile_regions(device, twin.Get(), t.first_level, d.MipLevels, true, tiles);
    if (!tiles) continue;
    std::vector<const void*> heaps;
    if (!map_pool_tiles(device, gpu, twin.Get(), regions, tiles, PoolGrow::kMove, kLevelsHeapGuid, "UpdateTileMappings (a texture moved)", &heaps)) {
      break;  // no tiles outside the draining chunks: the rest stay
    }
    // Both in the common state between submissions (textures decay to it): promoted by the copy.
    m->list->CopyResource(twin.Get(), t.resource.Get());
    moves.push_back({k, std::move(twin), std::move(regions), std::move(heaps), uint64_t{tiles} * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES});
  }
  m->list->Close();
  if (moves.empty()) {
    m->fence = 0;
    return 0;
  }
  ID3D12CommandList* const lists[] = {m->list.Get()};
  m->fence = gpu->submit_then(1, lists, [&](ID3D12CommandQueue* queue) {
    for (const Move& v : moves) {
      ID3D12Resource* const r = b->textures[v.k].resource.Get();
      for (const TileRegion& g : v.regions) {
        const D3D12_TILED_RESOURCE_COORDINATE at{0, 0, 0, g.subresource};
        const D3D12_TILE_REGION_SIZE size{g.tiles, FALSE, 0, 0, 0};
        queue->CopyTileMappings(r, &at, v.twin.Get(), &at, &size, D3D12_TILE_MAPPING_FLAG_NONE);
      }
    }
  });
  present::check_queue_removed(gpu->queue.Get(), "CopyTileMappings (textures moved)", [&] { return std::to_string(moves.size()) + " textures"; });
  for (Move& v : moves) {
    Texture& t = b->textures[v.k];
    ID3D12Resource* const r = t.resource.Get();
    // The old tiles' holders (the first levels', each later level's): let go behind the lists that
    // may still read them; the texture holds the twin's from now on.
    auto old = std::make_shared<std::vector<ComPtr<IUnknown>>>();
    const auto take_holder = [&](ID3D12Object* o, const GUID& g) {
      IUnknown* u = nullptr;
      UINT n = sizeof u;
      if (SUCCEEDED(o->GetPrivateData(g, &n, &u)) && u) {
        ComPtr<IUnknown> h;
        h.Attach(u);
        return h;
      }
      return ComPtr<IUnknown>();
    };
    if (ComPtr<IUnknown> h = take_holder(r, kLevelsHeapGuid)) old->push_back(std::move(h));
    for (uint32_t level = 0, mips = r->GetDesc().MipLevels; level < mips; ++level) {
      const GUID g = more_levels_guid(level);
      if (ComPtr<IUnknown> h = take_holder(r, g)) {
        old->push_back(std::move(h));
        r->SetPrivateDataInterface(g, nullptr);
      }
    }
    const ComPtr<IUnknown> now = take_holder(v.twin.Get(), kLevelsHeapGuid);
    r->SetPrivateDataInterface(kLevelsHeapGuid, now.Get());
    old->push_back(std::move(v.twin));  // (its mappings name the new tiles, which the texture holds now)
    bindings_release_after_lists(std::shared_ptr<void>(old, old.get()));
    t.heaps = std::move(v.heaps);
    ++b->moved_textures;
    b->moved_bytes += v.bytes;
  }
  return moves.size();
}

void write_title_view(ID3D12Device* device, ID3D12Resource* resource, D3D12_SHADER_RESOURCE_VIEW_DESC v, uint32_t first_level, uint32_t index,
                      D3D12_CPU_DESCRIPTOR_HANDLE slot) {
  if (first_level && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
    v.Texture2D.ResourceMinLODClamp = std::max(v.Texture2D.ResourceMinLODClamp, static_cast<float>(first_level));
  } else if (first_level && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
    v.Texture2DArray.ResourceMinLODClamp = std::max(v.Texture2DArray.ResourceMinLODClamp, static_cast<float>(first_level));
  }
  device->CreateShaderResourceView(resource, &v, slot);
  present::check_removed(device, "CreateShaderResourceView", [&] { return present::describe_srv(resource, &v); });
  twin_srv(index, resource, &v);
}

D3D12_RESOURCE_DESC title_host_desc(const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, const uint32_t words[8]) {
  const bool volume = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  // A cube's or 2D array's T# (type 11 or 13): a texture of all the slices (each slice's mip chain
  // after the last, layout.cpp), viewed as the T# names them (layered_view).
  const uint32_t kind = words[3] >> 28;
  const bool layered = !volume && (kind == 11 || kind == 13);
  const uint32_t slices = layered ? std::max<uint32_t>(resource.DepthOrArraySize, 1) : 1;
  D3D12_RESOURCE_DESC hd{};
  hd.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  hd.Width = resource.Width;
  hd.Height = resource.Height;
  hd.DepthOrArraySize = static_cast<UINT16>(volume ? resource.DepthOrArraySize : slices);
  hd.MipLevels = static_cast<UINT16>(std::max<uint32_t>(resource.MipLevels, 1));
  hd.Format = static_cast<DXGI_FORMAT>(title_texture_format(title_texture_plane(resource.Format, view.Format) == 1 ? 120u : resource.Format));
  hd.SampleDesc.Count = 1;
  return hd;
}

bool title_view_desc(ID3D12Device* device, const D3D12_RESOURCE_DESC& hd, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, const uint32_t words[8],
                     uint64_t address, const TextureLayout& layout, D3D12_SHADER_RESOURCE_VIEW_DESC* out, uint32_t* image_flags) {
  *image_flags = 0;
  const uint32_t format = view.Format ? view.Format : hd.Format;
  const uint32_t mips = std::max<uint32_t>(hd.MipLevels, 1);
  const uint32_t width = static_cast<uint32_t>(hd.Width), height = hd.Height;
  const bool volume = hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const uint32_t kind = words[3] >> 28;
  const bool layered = !volume && (kind == 11 || kind == 13);
  const uint32_t slices = layered ? std::max<uint32_t>(hd.DepthOrArraySize, 1) : 1;
  D3D12_SHADER_RESOURCE_VIEW_DESC& v = *out;
  v = view;
  if (v.Format) v.Format = static_cast<DXGI_FORMAT>(title_texture_format(v.Format));  // as the texture's (title_texture_format)
  // The levels the T# names and the clamp of its reads (the title's view: tsharp_levels).
  const TSharpLevels levels = tsharp_levels(words, mips);
  if (!host_view_desc(device, hd.Format, words, v, levels.count, *image_flags)) return false;
  v.Texture2D.MostDetailedMip = levels.base;
  if (volume) {
    // The shaders read a 3D T# through a 3D view (translate.cpp's image helpers).
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    v.Texture3D = {levels.base, levels.count, 0.0f};
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
      logf("gpu: a 3D texture from title memory: %ux%ux%u, %u mips, format %u, mode %u, at 0x%s (%s, %ux%ux%u blocks)", width, height,
           hd.DepthOrArraySize, mips, format, layout.swizzle_mode, hex(address).c_str(), layout.thick ? "thick" : "thin", layout.block_width,
           layout.block_height, layout.block_depth);
    }
  } else if (layered) {
    layered_view(words, slices, levels.count, v, *image_flags, levels.base);
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
      const TSlices sl = tsharp_slices(words, slices);
      logf("gpu: a %s from title memory: %ux%u, %u slices (viewed %u from %u), %u mips, format %u, mode %u, at 0x%s", kind == 11 ? "cube" : "2D array",
           width, height, slices, sl.count, sl.first, mips, format, layout.swizzle_mode, hex(address).c_str());
    }
  }
  set_view_min_lod_clamp(v, levels.min_lod);
  return true;
}

namespace {

struct MadeTexture {
  ComPtr<ID3D12Resource> resource;
  uint32_t view = 0, image_flags = 0, first_level = 0;
  uint64_t host_bytes = 0, full_bytes = 0;
  D3D12_SHADER_RESOURCE_VIEW_DESC view_desc{};  // before the first level's clamp
  std::vector<const void*> heaps;               // the pool chunks its tiles lie in
};

// A texture from title memory and its view slot: D3D12's calls and the levels' memory queries
// only, no state of the bindings (add_texture makes it with their lock let go). `next`: where the
// next texture starts (levels on demand). `urgent`: dropped lately and asked for again (it may take
// the textures' urgent room). No resource when it cannot be made.
MadeTexture make_title_texture(ID3D12Device* device, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view,
                               uint64_t address, const uint32_t words[8], const TextureLayout& layout, uint64_t next, bool urgent) {
  MadeTexture m;
  if (!device) return m;
  const uint32_t mips = std::max<uint32_t>(resource.MipLevels, 1);
  const uint32_t width = static_cast<uint32_t>(resource.Width), height = resource.Height;
  const bool volume = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const uint32_t kind = words[3] >> 28;
  const bool layered = !volume && (kind == 11 || kind == 13);
  const D3D12_RESOURCE_DESC hd = title_host_desc(resource, view, words);
  if (const uint64_t all = texture_allocation(device, hd).SizeInBytes; all != UINT64_MAX) m.full_bytes = all;
  // Levels on demand: memory only from the first level the title holds (the smallest level when
  // it holds none yet: made again when it does, end_upkeep), and none before the first its T#'s
  // view reads (the held levels of a streamed texture: the larger ones' memory is the next
  // texture's).
  if (levels_on_demand() && !volume && !layered && mips > 1) {  // (held levels are one slice's)
    const uint32_t first = std::min(std::max(first_held_level(address, layout, next), tsharp_first_level(words, mips)), mips - 1);
    uint64_t bytes = 0;
    if (first && (m.resource = make_from_level(device, hd, first, urgent, bytes, &m.heaps))) {
      m.first_level = first;
      m.host_bytes = bytes;
    }
  }
  const PoolGrow grow = urgent ? PoolGrow::kUrgent : PoolGrow::kYes;
  const D3D12_RESOURCE_ALLOCATION_INFO info = texture_allocation(device, hd);
  const bool tile_or_more =
      info.SizeInBytes != UINT64_MAX && info.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT && info.SizeInBytes >= info.Alignment;
  if (!m.resource && tile_or_more) {
    // A tile or more (64 KiB placement): in the pool, where it takes its size (committed, the
    // driver gave it 256 KiB at least, texture_pool.cpp). Placed in one run of the pool's chunks;
    // a one-slice texture when no chunk has such a run is a reserved texture from level 0 instead,
    // its tiles anywhere in the pool (which grows only by what it lacks). A layered one may grow
    // the pool for its run.
    std::vector<PoolRun> runs;
    const uint32_t tiles = static_cast<uint32_t>((info.SizeInBytes + info.Alignment - 1) / info.Alignment);
    if (const ComPtr<IUnknown> holder = pool_take(device, tiles, true, layered ? grow : PoolGrow::kNo, runs); holder && runs.size() == 1) {
      if (SUCCEEDED(make_texture(device, Made::kPlaced, hd, runs[0].heap, uint64_t{runs[0].first} * info.Alignment, true, m.resource))) {
        m.resource->SetPrivateDataInterface(kLevelsHeapGuid, holder.Get());
        m.host_bytes = uint64_t{tiles} * info.Alignment;
        m.heaps = {runs[0].heap};
      }
    }
    uint64_t bytes = 0;
    if (!m.resource && !layered && (m.resource = make_from_level(device, hd, 0, urgent, bytes, &m.heaps))) m.host_bytes = bytes;
  }
  if (!m.resource) {
    // Smaller than a tile (the driver packs those: a 16 KiB texture took 16 KiB), a layered one
    // the pool has no room for, or a format that cannot be tiled: committed, within the textures'
    // limit too.
    if (const TextureRoom room = texture_room(); room.limit && m.full_bytes > (urgent ? room.urgent_left() : room.left())) return {};
    if (FAILED(make_texture(device, Made::kCommitted, hd, nullptr, 0, true, m.resource))) return {};
    ledger_track(MemoryKind::Texture, m.resource.Get(), 0, address, "a title texture");
    m.host_bytes = m.full_bytes;
  }
  m.resource->SetName(widen("texture " + std::to_string(width) + "x" + std::to_string(height) + " from 0x" + hex(address) +
                            (m.first_level ? " from level " + std::to_string(m.first_level) : std::string())).c_str());
  D3D12_CPU_DESCRIPTOR_HANDLE slot{};
  const uint32_t index = allocate_view_slot(&slot);
  if (!index) return {};
  D3D12_SHADER_RESOURCE_VIEW_DESC v{};
  if (!title_view_desc(device, hd, view, words, address, layout, &v, &m.image_flags)) {
    release_unused_view_slot(index);
    return {};
  }
  write_title_view(device, m.resource.Get(), v, m.first_level, index, slot);
  m.view = index;
  m.view_desc = v;
  return m;
}

}  // namespace

namespace {

// Under the bindings' lock: a title-memory T# with no image of its own, viewing a copy made already
// for another T# of the same texture (docs/notes/memory-plan.md section 10). That copy serves when
// it has the host description this T# would be made with (title_host_desc), the same layout, and
// the same bytes in a format the T#'s view may read: the same host format, or both formats the
// title's own (title_texture_format converts neither) of one element size, the copy cast to the
// view's. Copies are kept by T#, so each other T# of a texture (other levels: "levels 5-5, the
// other's 0-5") made a copy of its own: run live-commit, 72,000 by frame 3300, 816 MiB of them
// alive over the very range and format of another. True: the T# has its view and image.
bool share_copy(Bindings* b, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                const uint32_t words[8], const TextureLayout& layout) {
  if (!b->device) return false;
  const D3D12_RESOURCE_DESC hd = title_host_desc(resource, view, words);
  const auto same_layout = [&layout](const TextureLayout& o) {
    return o.size == layout.size && o.swizzle_mode == layout.swizzle_mode && o.element_bytes == layout.element_bytes &&
           o.element_texels == layout.element_texels && o.mips == layout.mips && o.layers == layout.layers && o.planes == layout.planes &&
           o.thick == layout.thick && o.first_tail_mip == layout.first_tail_mip && o.subresources.size() == layout.subresources.size();
  };
  const auto own_format = [](DXGI_FORMAT f) { return title_texture_format(static_cast<uint32_t>(f)) == static_cast<uint32_t>(f); };
  for (auto [it, end] = b->by_address.equal_range(address); it != end; ++it) {
    const uint32_t k = it->second;
    Texture& t = b->textures[k];
    if (!t.resource || !same_layout(t.layout)) continue;
    const D3D12_RESOURCE_DESC od = t.resource->GetDesc();
    if (od.Dimension != hd.Dimension || od.Width != hd.Width || od.Height != hd.Height || od.DepthOrArraySize != hd.DepthOrArraySize ||
        od.MipLevels != hd.MipLevels) {
      continue;
    }
    const bool same_format = od.Format == hd.Format;
    if (!same_format) {
      const FormatSize a = format_size(od.Format), c = format_size(hd.Format);
      if (!own_format(resource.Format) || !own_format(t.desc.Format) || !a.bytes || a.bytes != c.bytes || a.block != c.block) continue;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    uint32_t flags = 0;
    if (!title_view_desc(b->device.Get(), hd, view, words, address, layout, &v, &flags)) return false;
    // Of the same host description, the view is one a copy made for this T# would take; else the
    // copy must cast to it: made by make_texture with its castable list (title_texture_writable's,
    // the copy then has unordered access), and the view's format in that list.
    if (!same_format && v.Format != od.Format) {
      std::vector<DXGI_FORMAT> casts;
      if (!(od.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || !title_texture_writable(b->device.Get(), od.Format, &casts) ||
          std::find(casts.begin(), casts.end(), v.Format) == casts.end()) {
        continue;
      }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE slot{};
    const uint32_t index = allocate_view_slot(&slot);
    if (!index) return false;
    write_title_view(b->device.Get(), t.resource.Get(), v, t.first_level, index, slot);
    Texture::SharedView sv;
    std::copy(words, words + 8, sv.words);
    sv.view = index;
    sv.flags = flags;
    sv.view_desc = v;
    t.shared.push_back(sv);
    b->by_view[index] = k;
    shader::ImageBinding ib;
    std::copy(words, words + 8, ib.words);
    ib.srv = ib.alt = index;
    ib.flags = flags;
    b->images.push_back(ib);
    // A view the title made of that memory as this texture: in use, and its bytes read again, as
    // for a view made again (add_texture); this upkeep also gives the copy the larger levels this
    // T# reads, should the title hold them (end_upkeep, first_read_level).
    t.last_use = b->frames;
    if (t.released_event > t.named_event) ++b->released_renamed;
    t.named_event = g_texture_events.fetch_add(1, std::memory_order_relaxed) + 1;
    t.mark_whole();
    t.why = kWhyView;
    b->note_made(address);
    ++b->shared_views_made;
    b->table_dirty = true;
    return true;
  }
  return false;
}

}  // namespace

void add_texture(Bindings* b, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                 const uint32_t words[8], ID3D12Resource* host, const TextureLayout& all_planes, std::unique_lock<std::mutex>* held) {
  const uint32_t format = view.Format ? view.Format : resource.Format;
  // From title memory, the console's 16-bit depth with stencil: the plane its view reads, the one
  // plane the texture has (title_texture_plane).
  const int title_plane = host ? -1 : title_texture_plane(static_cast<uint32_t>(resource.Format), view.Format);
  const TextureLayout one_plane = title_plane >= 0 ? layout_plane(all_planes, static_cast<uint32_t>(title_plane)) : TextureLayout{};
  const TextureLayout& layout = title_plane >= 0 ? one_plane : all_planes;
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
  if (const shader::ImageBinding* it = b->images.find(words)) {
    if (!writable || (it->flags & shader::kImageHasUav)) {
      // A view made of it again: in use, and (a copy from title memory) the title has made that
      // memory this texture again, so its bytes are read again (larp-gpu texevents.rs `placed`:
      // the same description at the same place is filled again).
      if (Texture* t = b->texture_of_view(it->srv)) {
        t->last_use = b->frames;
        if (t->released_event > t->named_event) ++b->released_renamed;
        t->named_event = g_texture_events.fetch_add(1, std::memory_order_relaxed) + 1;
        if (!host) {
          t->mark_whole();
          t->why = kWhyView;
        }
      }
      return;
    }
    b->images.erase(it);  // its views stay allocated (rare)
    b->table_dirty = true;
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
    // The levels the T# names (BASE_LEVEL to LAST_LEVEL: our own T# of a view of one level, as
    // the bloom writes and reads its chain, names that level), as the host texture has them: a T#
    // may name more (the title placed textures of other shapes at this memory), and a view past
    // the texture's mips reads past its memory (a page fault in a gap of the GPU's address space;
    // the "sole" analysis of 868f80d5, 2026-12-03).
    const UINT host_mips = std::max<UINT>(host->GetDesc().MipLevels, 1u);
    const UINT named_last = (words[3] >> 16) & 15;
    const UINT base = std::min<UINT>((words[3] >> 12) & 15, host_mips - 1);
    const UINT last = std::min<UINT>(std::max<UINT>(named_last, base), host_mips - 1);
    const UINT view_mips = last - base + 1;
    if (named_last >= host_mips) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 24) {
        logf("gpu: a T# of levels to %u over a host texture of %u (%llux%u format %u, type %u, at 0x%llx): its view takes %u", named_last, host_mips - 1,
             static_cast<unsigned long long>(host->GetDesc().Width), host->GetDesc().Height, host->GetDesc().Format, words[3] >> 28,
             static_cast<unsigned long long>(address), view_mips);
      }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE slot{};
    const uint32_t index = allocate_view_slot(&slot);
    if (!index) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
    uint32_t image_flags = 0;
    if (!host_view_desc(b->device.Get(), host->GetDesc().Format, words, v, view_mips, image_flags, host)) {
      release_view_slot(index);  // a view the host takes none of: the slot is free again
      return;
    }
    v.Texture2D.MostDetailedMip = base;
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
    if (array2d && kind == 13) {  // a 2D array's T#: the slices it names
      layered_view(words, slices, view_mips, v, image_flags, base);
    } else if (array2d) {
      const UINT plane = v.Texture2D.PlaneSlice;
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      v.Texture2DArray = {base, view_mips, 0, 1, plane, 0.0f};
      image_flags |= shader::kImageArray;
    }
    if (three_d) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      v.Texture3D = {base, view_mips, 0.0f};
    } else if (cube && slices == 6) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      v.TextureCube = {base, view_mips, 0.0f};
    } else if (cube) {
      v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
      v.TextureCubeArray = {base, view_mips, 0, slices / 6, 0.0f};
      image_flags |= shader::kImageArray;
    }
    const float clamp = tsharp_levels(words, host_mips).min_lod;  // the view's ResourceMinLODClamp (bind_texture_view)
    set_view_min_lod_clamp(v, clamp);
    b->device->CreateShaderResourceView(host, &v, slot);
    present::check_removed(b->device, "CreateShaderResourceView", [&] { return present::describe_srv(host, &v); });
    twin_srv(index, host, &v);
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
      a.Texture2DArray = {base, view_mips, 0, slices, 0, clamp};
      b->device->CreateShaderResourceView(host, &a, alt_slot);
      present::check_removed(b->device, "CreateShaderResourceView", [&] { return present::describe_srv(host, &a); });
      twin_srv(alt, host, &a);
      ib.alt = alt;
    }
    ib.flags = image_flags;
    // A texture shaders write: a writable view of the T#'s first level too (typed stores need a
    // format the device stores; sRGB views write through their UNORM twin).
    if (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
      DXGI_FORMAT f = v.Format;
      if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) f = DXGI_FORMAT_R8G8B8A8_UNORM;
      if (f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) f = DXGI_FORMAT_B8G8R8A8_UNORM;
      // R32_FLOAT as R32_UINT where the texture casts to it: D3D12 runs atomics on R32_UINT and
      // R32_SINT views only (the light list's pixel program 7fa880d52437ff03 takes the maximum
      // into its R32_FLOAT images, and hung the GPU in runs 57, 73 and 75). The console's atomics
      // ignore the view's format (ref larp-main emit/lower.rs binds R32_UINT), and loads and
      // stores of 32 bits move the same bits through either.
      if (f == DXGI_FORMAT_R32_FLOAT && host_texture_castable(host, DXGI_FORMAT_R32_UINT)) f = DXGI_FORMAT_R32_UINT;
      D3D12_FEATURE_DATA_FORMAT_SUPPORT support{f, {}, {}};
      D3D12_CPU_DESCRIPTOR_HANDLE uav_slot{};
      if (SUCCEEDED(b->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
          (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        if (const uint32_t uav = allocate_view_slot(&uav_slot)) {
          D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
          u.Format = f;
          u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
          u.Texture2D = {base, 0};
          if (three_d) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            u.Texture3D = {base, 0, UINT_MAX};  // every depth slice of the level
          } else if (cube) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            u.Texture2DArray = {base, 0, slices, 0};  // every face
          } else if (array2d && kind == 13) {
            const TSlices s = tsharp_slices(words, slices);
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            u.Texture2DArray = {base, s.first, s.count, 0};  // the slices it names, as the srv
          } else if (array2d) {
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            u.Texture2DArray = {base, 0, 1, 0};  // its first slice, as the srv
          }
          b->device->CreateUnorderedAccessView(host, nullptr, &u, uav_slot);
          present::check_removed(b->device, "CreateUnorderedAccessView", [&] { return present::describe_uav(host, nullptr, &u); });
          twin_uav(uav, host, &u);
          copy_back_uav_view(uav, host);  // a bind's UAV slots holding it write `host` (copy_back.h)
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
        (gd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D || gd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
         gd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
      host_texture(gpu, true);
    }
  }
  D3D12_RESOURCE_DESC target_desc{};
  if (ID3D12Resource* target = host_texture_at(address, &target_desc, &resource)) {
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
      add_texture(b, resource, view, address, words, target, all_planes);
      return;
    }
    const FormatSize a = format_size(td.Format), c = format_size(resource.Format);
    // Made castable to the formats of its texel size: viewed in the title's format directly (no
    // copy, which went stale when compute shaders wrote the texture: the lighting's R32_UINT
    // results, read as R9G9B9E5).
    if (td.Width == resource.Width && td.Height == resource.Height && td.SampleDesc.Count == 1 && a.bytes && a.bytes == c.bytes &&
        a.block == 1 && c.block == 1 && !(td.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && td.Dimension == resource.Dimension &&
        (td.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D || td.DepthOrArraySize == resource.DepthOrArraySize) &&
        host_texture_castable(target, host_format(resource.Format))) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
        logf("gpu: texture %ux%u, format %u, at 0x%s: the GPU's own (format %u), viewed in that format", width, height, resource.Format,
             hex(address).c_str(), td.Format);
      }
      add_texture(b, resource, view, address, words, target, all_planes);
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
      ledger_track(MemoryKind::TargetCopy, copy.Get(), 0, address, "a target seen as another format");
      D3D12_CPU_DESCRIPTOR_HANDLE slot{};
      const uint32_t index = allocate_view_slot(&slot);
      if (!index) return;
      D3D12_SHADER_RESOURCE_VIEW_DESC v = view;
      uint32_t image_flags = 0;
      if (!host_view_desc(b->device.Get(), resource.Format, words, v, 1, image_flags)) {
        release_view_slot(index);
        return;
      }
      b->device->CreateShaderResourceView(copy.Get(), &v, slot);
      present::check_removed(b->device, "CreateShaderResourceView", [&] { return present::describe_srv(copy.Get(), &v); });
      twin_srv(index, copy.Get(), &v);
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
          // And what the castable view above was refused for: the T#'s depth and levels, the host
          // texture at its address (host_texture_at: the latest made there, maybe another than this
          // one), whether it casts to the T#'s format, and the T#'s words.
          std::string at_host = "none";
          if (target_desc.Width) {
            ID3D12Resource* t = host_texture_at(address, nullptr);
            const D3D12_RESOURCE_DESC hd = t ? t->GetDesc() : D3D12_RESOURCE_DESC{};
            at_host = std::to_string(hd.Width) + "x" + std::to_string(hd.Height) + "x" + std::to_string(hd.DepthOrArraySize) + " format " +
                      std::to_string(hd.Format) + " dimension " + std::to_string(hd.Dimension) + " levels " + std::to_string(hd.MipLevels) +
                      ", casts to " + std::to_string(host_format(resource.Format)) + ": " +
                      (t && host_texture_castable(t, host_format(resource.Format)) ? "yes" : "no");
          }
          logf("gpu: a texture from title memory over GPU texture #%04llx: %ux%u format %u (T# type %u) at 0x%llx, inside %llux%u x%u format %u "
               "flags 0x%x at +0x%llx; host texture there: %s; the T#'s depth %u, levels %u, dimension %u; the host texture at its address: %s; "
               "words %08x %08x %08x %08x %08x %08x %08x %08x",
               static_cast<unsigned long long>((reinterpret_cast<uint64_t>(gpu) >> 4) & 0xFFFF), width, height, format, words[3] >> 28,
               static_cast<unsigned long long>(address), static_cast<unsigned long long>(gd.Width), gd.Height, gd.DepthOrArraySize, gd.Format,
               gd.Flags, static_cast<unsigned long long>(address - base), host_texture(gpu, false) ? "yes" : "no", resource.DepthOrArraySize,
               resource.MipLevels, resource.Dimension, at_host.c_str(), words[0], words[1], words[2], words[3], words[4], words[5], words[6],
               words[7]);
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
  // Memory the title holds none of (no page mapped for the GPU, nothing committed): no copy. On
  // the console such a T# reads memory that is not there; ours reads the null view. Not made,
  // as a texture the limit refuses: a shader that uses it asks again, and once the title maps
  // memory there it is made from it. Run 208: 12,207 copies (1.2 GiB) of memory the title held
  // nothing of, T#s at 0x0-0x2000000 among them, thousands inside one another.
  if (!title_holds_any(address, layout.size)) {
    ++b->nothing_held;
    b->nothing_held_bytes += layout.size;
    return;
  }
  // Another T# of a copy there: a view of it (no video memory, so before the limit's check).
  if (share_copy(b, resource, view, address, words, layout)) return;
  // The textures' limit (texture_room), before every texture: one that does not fit is not made
  // now (a shader that uses it asks again), and the oldest textures go to make room (their memory
  // is freed once the GPU is past them; what is already on its way out counts). Checked only every
  // 32 textures and once a second, bursts at the world's start went 1 GiB over the budget within a
  // frame, and the device was lost there in every run that went over it. `used`: the card's usage
  // less the pool's free tiles, which a texture takes first.
  bool urgent = false;
  {
    const TextureRoom room = texture_room();
    const uint64_t used = room.used - std::min(room.used, pool_free_bytes());
    const uint64_t budget = room.limit;
    const bool over_budget = budget && used + layout.size > budget;
    // What its copy takes: from its first held level on with levels on demand (what is made
    // below), not the whole texture.
    const uint64_t need = over_budget ? copy_bytes(b, resource, address, layout, mips, words) : layout.size;
    if (over_budget && used + need > budget) {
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
      const uint64_t over = used + need - budget;
      // One that cannot fit even with every idle texture dropped drops none (run 35: for a 16.0
      // GiB texture in a budget of 15.1 GiB, 19,099 of 20,679 textures were dropped, 10,500 of them
      // asked for again within 8 s and made again, and it was not made all the same).
      const uint64_t idle = droppable_bytes(b);
      const bool cannot_fit = leaving + idle < over;
      const size_t drop = !cannot_fit && leaving < over ? drop_least_used(b, over - leaving) : 0;
      // One the budget dropped within kProtectMs and a shader asks for again is in use (read
      // through the table every frame, so its last_use looked old): made now anyway, from the
      // textures' urgent room (up to the card's room: the frame's look gives it back), and kept (protect_until). Refused, the probe programs read zeros
      // for good and their data-driven loops ran for seconds: the device timed out or page
      // faulted (runs 1202-1624 to 2109; with drops off, run 2038, 868f80d5 took 0.26 s a call
      // instead of 4.4-5 s).
      const auto dropped = b->dropped_at.find(address);
      const bool in_use = dropped != b->dropped_at.end() && GetTickCount64() - dropped->second < kProtectMs;
      if (in_use) {
        urgent = true;
        const uint64_t n = ++b->remade_over_budget;
        if (n <= 4 || n % 500 == 0) {
          logf("bindings: video memory %s of %s: a %s texture dropped lately and asked for again is made anyway (%llu so far)",
               format_bytes(used).c_str(), format_bytes(budget).c_str(), format_bytes(need).c_str(),
               static_cast<unsigned long long>(n));
        }
      } else {
        const uint64_t n = ++b->budget_refusals;
        if (cannot_fit) {
          static std::atomic<int> told{0};
          if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
            logf("bindings: video memory %s of %s: a %s texture cannot fit (%s idle, %s on its way out): not made, none dropped; "
                 "%llux%u x%u, %u mips, format %u, type %u, mode %u, at 0x%llx; T# %08x %08x %08x %08x %08x %08x %08x %08x",
                 format_bytes(used).c_str(), format_bytes(budget).c_str(), format_bytes(need).c_str(),
                 format_bytes(idle).c_str(), format_bytes(leaving).c_str(), static_cast<unsigned long long>(width), height,
                 resource.DepthOrArraySize, mips, static_cast<uint32_t>(resource.Format), words[3] >> 28, layout.swizzle_mode,
                 static_cast<unsigned long long>(address), words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
          }
          return;
        }
        if (n <= 8 || n % 1000 == 0) {
          logf("bindings: video memory %s of %s: a %s texture not made now (%llu so far), %zu least recently used dropped, %s on its way out",
               format_bytes(used).c_str(), format_bytes(budget).c_str(), format_bytes(need).c_str(),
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
  // Made with the bindings' lock let go (`held`): D3D12's calls for a texture (a reserved texture,
  // its tiles, its view) and the levels' memory queries took about a millisecond each, and the
  // title's threads making views waited for the lock meanwhile; the loading screen's frames went
  // from 33 ms to 300-800 ms while the world's textures were made behind it (run 53).
  const uint64_t next = b->next_texture_after(address);  // levels on demand: where the next texture starts
  const uint64_t generation = b->generation;
  const ComPtr<ID3D12Device> device = b->device;
  // Numbered before the lock is let go: a release of this memory while the texture is made comes
  // after it, and drops it (drop_released).
  const uint64_t named_event = g_texture_events.fetch_add(1, std::memory_order_relaxed) + 1;
  if (held) held->unlock();
  MadeTexture m = make_title_texture(device.Get(), resource, view, address, words, layout, next, urgent);
  if (held) held->lock();
  if (!m.resource) return;
  // A forget meanwhile (a reattach: another device), or the same T# made by another thread
  // meanwhile (rare: a scan asks each T# once, and the title writes a view's T# only once
  // bind_texture_view has returned): not kept. Its slot was given to nothing.
  if (b->generation != generation || !b->usable || b->images.find(words)) {
    release_unused_view_slot(m.view);
    return;
  }
  Texture t;
  t.address = address;
  t.size = layout.size;
  t.layout = layout;
  t.desc = resource;
  t.resource = std::move(m.resource);
  t.first_level = m.first_level;
  t.host_bytes = m.host_bytes;
  t.heaps = std::move(m.heaps);
  t.full_bytes = m.full_bytes;
  t.view_desc = m.view_desc;
  std::copy(words, words + 8, t.words);
  shader::ImageBinding ib;
  std::copy(words, words + 8, ib.words);
  ib.srv = ib.alt = m.view;
  ib.flags = m.image_flags;
  b->images.push_back(ib);
  t.view = m.view;
  t.last_use = b->frames;
  t.named_event = named_event;
  b->note_made(address);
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
  // (census) Another copy of a texture already made at its address: another T# of it (a view of
  // other levels, the title's streamed textures; or of another format of the same texel size) made
  // its own. How many, their video memory: the first 8, then every 1,000th.
  for (auto [it, end] = b->by_address.equal_range(address); it != end; ++it) {
    const Texture& o = b->textures[it->second];
    const FormatSize a = format_size(o.desc.Format), c = format_size(resource.Format);
    if (!o.resource || o.desc.Width != resource.Width || o.desc.Height != resource.Height || o.desc.DepthOrArraySize != resource.DepthOrArraySize ||
        o.desc.MipLevels != resource.MipLevels || o.desc.Dimension != resource.Dimension || a.bytes != c.bytes || a.block != c.block) {
      continue;
    }
    static std::atomic<uint64_t> copies{0}, bytes{0};
    const uint64_t n = copies.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t all = bytes.fetch_add(t.host_bytes, std::memory_order_relaxed) + t.host_bytes;
    if (n <= 8 || n % 1000 == 0) {
      const TSharpLevels mine = tsharp_levels(words, mips), its = tsharp_levels(o.words, std::max<uint32_t>(o.desc.MipLevels, 1));
      logf("bindings: a second copy of a texture made at its address (%llu so far, %s): %ux%u format %u (the other %u) at 0x%llx, levels %u-%u "
           "(the other's T#: %u-%u), %s",
           static_cast<unsigned long long>(n), format_bytes(all).c_str(), width, height, static_cast<uint32_t>(resource.Format),
           static_cast<uint32_t>(o.desc.Format), static_cast<unsigned long long>(address), mine.base, mine.base + mine.count - 1, its.base,
           its.base + its.count - 1, format_bytes(t.host_bytes).c_str());
    }
    break;
  }
  b->push_texture(std::move(t));
  b->table_dirty = true;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 200) {
    logf("gpu: texture %ux%u, %u mips, format %u, mode %u, at 0x%s: view %u", width, height, mips, format, layout.swizzle_mode,
         hex(address).c_str(), m.view);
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
  if (!host_view_desc(b->device.Get(), dd.Format, ib.words, v, 1, image_flags)) {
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
  present::check_removed(b->device, "CreateShaderResourceView", [&] { return present::describe_srv(depth, &v); });
  twin_srv(index, depth, &v);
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

bool Bindings::add_from_descriptor(const uint32_t words[8], std::unique_lock<std::mutex>* held) {
  if (images.find(words)) return true;
  static std::atomic<bool> depth_told{false};
  if (!depth_told.load(std::memory_order_relaxed)) {
    // A T# into a depth texture's planes (the title writes or reads them through descriptors
    // it builds itself): said once per T#, with what it describes; the first 64 (then not
    // looked for).
    const uint64_t at = (uint64_t{words[0]} | (uint64_t{words[1] & 0xFF} << 32)) << 8;
    uint64_t base = 0;
    if (const void* depth = host_depth_covering(at, &base)) {
      static std::mutex seen_lock;
      static std::set<std::array<uint32_t, 8>> seen;
      std::array<uint32_t, 8> key{};
      std::copy(words, words + 8, key.begin());
      std::lock_guard g(seen_lock);
      if (seen.size() >= 64) depth_told.store(true, std::memory_order_relaxed);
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
  add_texture(this, desc, view, address, words, nullptr, layout, held);
  // Its own T# (with the lock let go meanwhile, other threads add and drop images: their count says nothing).
  const bool made = images.find(words) != nullptr;
  static std::atomic<int> told{0};
  if (made && told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("gpu: texture from the title's own descriptor: %llux%u, %u mips, format %u, mode %u, at 0x%s",
         static_cast<unsigned long long>(desc.Width), desc.Height, desc.MipLevels, desc.Format, layout.swizzle_mode,
         hex(address).c_str());
  }
  return made;
}

}  // namespace binding

using namespace binding;

namespace {

// (census) The title's texture views with a component mapping of their own: each kind (mapping,
// format, dimension) said once, with the count of such views so far.
void note_title_mapping(const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint32_t format) {
  const uint32_t mapping = view.Shader4ComponentMapping;
  if (!(mapping & D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES) || mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) return;
  static std::atomic<uint64_t> views{0};
  const uint64_t n = views.fetch_add(1, std::memory_order_relaxed) + 1;
  static std::mutex lock;
  static std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
  std::lock_guard g(lock);
  if (seen.size() >= 64 || !seen.insert({mapping, format, static_cast<uint32_t>(view.ViewDimension)}).second) return;
  static constexpr char kFrom[] = "RGBA01??";
  logf("d3d12x: a texture view with the mapping %c%c%c%c (0x%x), format %u, dimension %u (%llu such views so far)", kFrom[mapping & 7],
       kFrom[(mapping >> 3) & 7], kFrom[(mapping >> 6) & 7], kFrom[(mapping >> 9) & 7], mapping, format, view.ViewDimension,
       static_cast<unsigned long long>(n));
}

// (census) The title's views of textures in its memory that name fewer levels than the chain or
// clamp their reads: the first 24, then every 20,000th, with the count of each kind so far.
void note_title_levels(uint32_t width, uint32_t height, uint32_t mips, uint32_t format, uint64_t address, uint32_t base, uint32_t last,
                       float clamp) {
  static std::atomic<uint64_t> views{0}, later{0}, fewer{0}, clamped{0};
  const uint64_t n = views.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool is_later = base > 0, is_fewer = last + 1 < mips, is_clamped = clamp > 0.0f;
  if (!is_later && !is_fewer && !is_clamped) return;
  const uint64_t a = later.fetch_add(is_later, std::memory_order_relaxed) + is_later;
  const uint64_t f = fewer.fetch_add(is_fewer, std::memory_order_relaxed) + is_fewer;
  const uint64_t c = clamped.fetch_add(is_clamped, std::memory_order_relaxed) + is_clamped;
  static std::atomic<uint64_t> told{0};
  const uint64_t k = told.fetch_add(1, std::memory_order_relaxed);
  if (k >= 24 && k % 20000) return;
  logf("d3d12x: a view of levels %u-%u of %u, clamped to %.2f: %ux%u format %u at 0x%llx (title texture views so far %llu: from a later level %llu, "
       "fewer levels %llu, clamped %llu)",
       base, last, mips, clamp, width, height, format, static_cast<unsigned long long>(address), static_cast<unsigned long long>(n),
       static_cast<unsigned long long>(a), static_cast<unsigned long long>(f), static_cast<unsigned long long>(c));
}

}  // namespace

void bind_texture_view(const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint64_t address,
                       uint32_t words[8], ID3D12Resource* host) {
  std::memset(words, 0, 32);
  const uint32_t format = view.Format ? view.Format : resource.Format;
  const uint32_t mips = std::max<uint32_t>(resource.MipLevels, 1);
  const uint32_t width = static_cast<uint32_t>(resource.Width), height = resource.Height;
  TextureLayout layout;
  if (!texture_layout(resource, layout)) return;
  // The T#: address >> 8, format, size, channel selects (the view's mapping), the
  // whole mip chain, the swizzle mode, the view's type as the console's: a cube view 11, a 3D
  // texture 10, a 2D array view 13 (its slices in dword 4, tsharp_slices), else 2D (9). Lifted
  // programs declare each kind's own resource (lift.cpp: dim 2 Texture3D, dim 3 TextureCube, dim 5
  // Texture2DArray), and each gets a view of its kind (add_texture); a 2D view read as a cube or 3D
  // texture is undefined (on the development PC's AMD GPU it read faces past the end of a one-face
  // texture: a page fault at the world's start). Until 2026-12-09 array views were written as 2D
  // and cubes and 3D textures in title memory were not made: shaders read zeros from them, and
  // every scan asked for them again (run 49: 852k slots of such T#s).
  const bool cube_view = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
  const bool volume = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D || resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const bool array_view = !cube_view && !volume && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  const uint32_t type = cube_view ? 11u : volume ? 10u : array_view ? 13u : 9u;
  words[0] = static_cast<uint32_t>(address >> 8);
  words[1] = static_cast<uint32_t>(address >> 40) & 0xFF;
  words[1] |= (view_format_code(format) & 0x1FF) << 20;
  words[1] |= ((width - 1) & 3) << 30;
  words[2] = ((width - 1) >> 2) & 0x3FFF;
  words[2] |= ((height - 1) & 0xFFFF) << 14;
  words[2] |= 1u << 31;  // resource level
  // The channel selects: the view's component mapping (the GDK's D3D12_SHADER_COMPONENT_MAPPING,
  // which the console writes into the T#), in the console format's channels (B8G8R8A8's are Z Y X
  // W); host_view_desc turns them back into the mapping of the view it makes. Until 2026-12-10
  // every view's mapping was dropped (XYZW, or ZYXW for B8G8R8A8).
  const uint32_t sel = tsharp_selects(format, view.Shader4ComponentMapping);
  note_title_mapping(view, format);
  // The levels the view names and the clamp of its reads, as the console's T# has them:
  // MostDetailedMip and MipLevels as BASE_LEVEL and LAST_LEVEL, ResourceMinLODClamp as MIN_LOD
  // (dword 1, bits 8-19, unsigned 4.8); MAX_MIP the texture's whole chain. Every texture kind's
  // SRV starts with its first mip and count. A view of one level of a texture the GPU writes (the
  // bloom's chain: a UAV of each level, then an SRV of it) is a T# of its own, so views of its
  // own (add_texture). A streamed texture in title memory holds only its smaller levels (the
  // larger levels' memory is the next texture's: 16 KiB apart in run 1746's frame 2459), and the
  // title's view names those. Until 2026-12-14 its T# named the whole chain and the host view
  // read the larger levels from the next textures' bytes: coloured blocks and stripes on faces
  // and arms (picture-audit.md section 20).
  uint32_t base = 0, last = mips - 1;
  const bool levelled = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY ||
                        view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
                        view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D || view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                        view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
  float clamp = 0.0f;
  if (levelled) {
    base = std::min<uint32_t>(view.Texture2D.MostDetailedMip, std::min<uint32_t>(mips - 1, 15));
    const uint32_t count = view.Texture2D.MipLevels;  // 0 or UINT(-1): the rest
    last = std::min<uint32_t>(count == 0 || count == UINT_MAX ? mips - 1 : base + count - 1, std::min<uint32_t>(mips - 1, 15));
    clamp = view_min_lod_clamp(view);
    if (!(clamp > 0.0f)) clamp = 0.0f;  // (and NaN)
    words[1] |= (static_cast<uint32_t>(std::min(clamp, 15.99609375f) * 256.0f) & 0xFFF) << 8;
  }
  if (!host) note_title_levels(width, height, mips, format, address, base, last, clamp);
  words[3] = sel | (base << 12) | ((last & 15) << 16) | ((layout.swizzle_mode & 31) << 20) | (type << 28);
  words[5] = ((mips - 1) & 15) << 4;
  const uint32_t slices = std::max<uint32_t>(resource.DepthOrArraySize, 1);
  if (type == 10) words[4] = (slices - 1) & 0x1FFF;  // a 3D texture's depth
  if (type == 11 || type == 13) {
    // The slices the view names: its last (DEPTH) and first (BASE_ARRAY), as the console's T#.
    uint32_t first = 0, count = 6;
    if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
      first = view.TextureCubeArray.First2DArrayFace;
      count = view.TextureCubeArray.NumCubes * 6;
    } else if (type == 13) {
      first = view.Texture2DArray.FirstArraySlice;
      count = view.Texture2DArray.ArraySize;
    }
    first = std::min(first, slices - 1);
    count = std::max(1u, std::min(count, slices - first));
    words[4] = ((first + count - 1) & 0xFFFF) | ((first & 0x1FFF) << 16);
  }
  // Bound: 2D views of a texture of one slice; the 3D textures, cubes and 2D arrays the GPU
  // writes (their host textures are of their own kind: views of that kind, add_texture); and
  // from title memory, 3D textures (layout.cpp: thick in SW_4KB_S), cubes and 2D arrays (each
  // slice's mip chain after the last; uploads go by subresource).
  const D3D12_RESOURCE_DESC hd = host ? host->GetDesc() : D3D12_RESOURCE_DESC{};
  const bool plain = type == 9 && resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && resource.DepthOrArraySize == 1;
  const bool host_3d = host && type == 10 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const bool host_cube = host && type == 11 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && hd.DepthOrArraySize >= 6 &&
                         hd.DepthOrArraySize % 6 == 0;
  const bool host_array = host && type == 13 && hd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  const bool title_3d = !host && type == 10 && resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const bool title_layered = !host && (type == 11 || type == 13) && resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                             resource.SampleDesc.Count <= 1 && (type == 13 || (slices >= 6 && slices % 6 == 0));
  if (!plain && !host_3d && !host_cube && !host_array && !title_3d && !title_layered) return;

  std::unique_lock g(bindings().lock);
  Bindings* b = ready();
  if (!b) return;
  add_texture(b, resource, view, address, words, host, layout, &g);
}

bool bindings_words_name_no_texture(const uint32_t words[8]) {
  if (((words[1] >> 20) & 0x1FF) >= 256) return false;  // one of our own T#s (bind_texture_view's)
  D3D12_RESOURCE_DESC desc{};
  uint64_t address = 0;
  return !texture_from_descriptor(words, desc, address);
}

bool bindings_image_views(const uint32_t words[8], uint32_t views[3], uint32_t* flags) {
  views[0] = views[1] = views[2] = 0;
  std::unique_lock g(bindings().lock);
  Bindings* b = ready();
  if (!b) return false;
  for (int pass = 0; pass < 2; ++pass) {
    if (const shader::ImageBinding* i = b->images.find(words)) {
      views[0] = i->srv;
      views[1] = i->alt;
      views[2] = (i->flags & shader::kImageHasUav) ? i->uav : 0;
      if (flags) *flags = i->flags;
      return true;
    }
    if (pass == 0 && !b->add_from_descriptor(words, &g)) return false;
  }
  return false;
}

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

std::string bindings_view_story(uint32_t view) {
  if (!view) return "no view";
  Bindings& b = bindings();
  // Asked under the native lock: the bindings' lock is tried, not waited for (whoever holds it may
  // wait for the native lock).
  std::unique_lock g(b.lock, std::defer_lock);
  for (int k = 0; k < 50 && !g.try_lock(); ++k) Sleep(1);
  if (!g.owns_lock()) return "view " + std::to_string(view) + " (the bindings busy)";
  // d3dcommon.h's WKPDID_D3DDebugObjectNameW (where SetName keeps the name).
  static constexpr GUID kName = {0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};
  const auto name_of = [](ID3D12Resource* r) -> std::string {
    if (!r) return "none";
    wchar_t w[160] = {};
    UINT size = sizeof w - sizeof w[0];
    std::string out = "#" + hex((reinterpret_cast<uint64_t>(r) >> 4) & 0xFFFF);
    if (SUCCEEDED(r->GetPrivateData(kName, &size, w))) out += " \"" + narrow(w) + "\"";
    return out;
  };
  std::string out = "view " + std::to_string(view);
  for (const auto& c : b.target_copies) {
    if (c.view == view) return out + ": a copy of render target " + name_of(c.target.Get()) + ", copied after each pass that draws into it";
  }
  if (const Texture* t = b.texture_of_view(view)) {
    const auto hv = b.host_views.find(view);
    const bool gpu_own = hv != b.host_views.end() && hv->second == t->resource.Get();
    char line[320];
    std::snprintf(line, sizeof line, ": %llux%u x%u format %u at 0x%llx, host %s, %s; levels from %u; last used %llu frames ago; %s%s",
                  static_cast<unsigned long long>(t->desc.Width), t->desc.Height, t->desc.DepthOrArraySize, t->desc.Format,
                  static_cast<unsigned long long>(t->address), name_of(t->resource.Get()).c_str(),
                  gpu_own ? "the GPU's own" : "made from title memory", t->first_level,
                  static_cast<unsigned long long>(b.frames - std::min(b.frames, t->last_use)), t->uploaded ? "uploaded" : "never uploaded",
                  t->dirty ? ", changed since" : "");
    return out + line;
  }
  if (const auto hv = b.host_views.find(view); hv != b.host_views.end()) return out + ": the GPU's own " + name_of(hv->second);
  return out + ": no texture of ours names it";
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

}  // namespace am::rt::d3d12x

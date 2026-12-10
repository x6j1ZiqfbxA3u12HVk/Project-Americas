// The command lists' copies (CopyBufferRegion, CopyTextureRegion, CopyResource and the
// console's CopyTextureRegionX / CopyResourceX), done in title memory when the list is
// submitted, in list order: on the console a copy writes the destination's memory, which the
// title's later work and our texture uploads read. A texture's elements lie by its mode's swizzle
// pattern (texture_element_offset, swizzle.h), as the console's copies place them and our uploads
// read them; linear textures and modes without a pattern keep rows (mip-tail subresources at their
// slot in the tail block), so a region copy between those is a copy of rows. Copies from memory the GPU writes (render targets, storage textures)
// cannot be done here and are skipped, counted and logged. Copies between memory the GPU sees
// (buffers, CopyMemoryToMemoryX, FillMemoryWith32BitValueX) run on the host GPU instead, in the
// list's order as on the console (list.cpp); those left here are the others.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <vector>

#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/swizzle.h"
#include "runtime/log.h"

namespace am::rt::d3d12x {
namespace {

std::atomic<uint64_t> g_copies_done{0}, g_copies_skipped{0};

bool guarded_move(void* to, const void* from, size_t size) {
  __try {
    std::memmove(to, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// A copy as the GPU makes it: title memory as the GPU sees it, through its own page mappings
// (queue slot 31: where the game maps streamed pages into its tiled heaps the CPU's view of the
// address shows other pages, or none). Without such mappings the addresses themselves.
uint64_t g_last_failed_to = 0, g_last_failed_from = 0;
bool read_bytes(uint64_t from, uint8_t* to, uint64_t size) {
  for (uint64_t at = 0; at < size;) {
    uint64_t run = 0;
    const void* source = gpu_bytes_at(from + at, &run);
    const uint64_t n = std::min(size - at, std::max<uint64_t>(run, 1));
    if (!source || !guarded_move(to + at, source, static_cast<size_t>(n))) {
      g_last_failed_from = from + at;
      g_last_failed_to = 0;
      return false;
    }
    at += n;
  }
  return true;
}

bool write_bytes(uint64_t to, const uint8_t* from, uint64_t size) {
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  if (!gpu_write_ranges(to, size, ranges)) {
    g_last_failed_to = to;
    g_last_failed_from = 0;
    return false;
  }
  uint64_t done = 0;
  for (const auto& [first, end] : ranges) {
    if (done + (end - first) > size || !guarded_move(reinterpret_cast<void*>(first), from + done, static_cast<size_t>(end - first))) {
      g_last_failed_to = first;
      g_last_failed_from = 0;
      return false;
    }
    done += end - first;
  }
  return done == size;
}

bool move_bytes(uint64_t to, uint64_t from, uint64_t size) {
  if (!size) return true;
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  return read_bytes(from, bytes.data(), size) && write_bytes(to, bytes.data(), size);
}

void skipped(const char* why, const char* kind = nullptr) {
  ++g_copies_skipped;
  note_skip(kind ? kind : why);
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
    if (g_last_failed_from || g_last_failed_to) {
      logf("gpu: a copy not done: %s (%s 0x%llx)", why, g_last_failed_from ? "reading" : "writing",
           static_cast<unsigned long long>(g_last_failed_from ? g_last_failed_from : g_last_failed_to));
    } else {
      logf("gpu: a copy not done: %s", why);
    }
  }
  g_last_failed_from = g_last_failed_to = 0;
}

// One side of a region copy: where element (x, y) of depth slice z is.
struct Surface {
  uint64_t base = 0;            // the subresource's (or footprint's) first byte
  uint64_t row_pitch = 0;       // bytes
  uint64_t slice_pitch = 0;     // bytes
  uint32_t width = 0, rows = 0, depth = 1;  // in elements
  uint64_t notify_bytes = 0;    // what a write to it changes, from base
  uint32_t element_bytes = 0;   // a texture subresource's own (planes differ: depth, stencil)
  uint32_t plane = 0;
  // A texture subresource whose elements lie by a swizzle pattern: its texture's layout (the
  // caller's, alive while the surface is used), the subresource and the texture's start.
  const TextureLayout* tiled = nullptr;
  uint32_t subresource = 0;
  uint64_t texture = 0;
  uint64_t at(uint32_t x, uint32_t y, uint32_t z, uint32_t bytes) const {
    if (tiled) return texture + texture_element_offset(*tiled, subresource, x, y, z);
    return base + z * slice_pitch + y * row_pitch + uint64_t{x} * bytes;
  }
};

// A texture subresource of `resource`.
bool texture_surface(const void* resource, uint32_t subresource, Surface& s, TextureLayout& l) {
  D3D12_RESOURCE_DESC d{};
  uint64_t address = 0;
  if (!resource_memory(resource, &d, &address) || !texture_layout(d, l) || subresource >= l.subresources.size()) return false;
  const SubresourceLayout& sub = l.subresources[subresource];
  s.width = sub.width_elements;
  s.rows = sub.rows;
  s.depth = sub.depth;
  s.plane = sub.plane;
  s.element_bytes = sub.element_bytes ? sub.element_bytes : l.element_bytes;
  const uint32_t block_width = sub.block_width ? sub.block_width : l.block_width, block_bytes = sub.block_bytes ? sub.block_bytes : l.block_bytes;
  if (sub.in_tail) {
    // Rows of the tail block, from (tail_x, tail_y).
    s.row_pitch = uint64_t{block_width} * s.element_bytes;
    s.slice_pitch = block_bytes;
    s.base = address + sub.offset + (uint64_t{sub.tail_y} * block_width + sub.tail_x) * s.element_bytes;
    s.notify_bytes = block_bytes;
  } else {
    s.row_pitch = sub.row_pitch;
    s.slice_pitch = uint64_t{sub.row_pitch} * sub.padded_rows;
    s.base = address + sub.offset;
    s.notify_bytes = s.slice_pitch * sub.depth;
  }
  if (subresource_tiled(l, subresource)) {
    s.tiled = &l;
    s.subresource = subresource;
    s.texture = address;
    s.base = address + sub.offset;
    s.notify_bytes = sub.in_tail ? block_bytes : sub.size;
  }
  return true;
}

// A placed footprint in a buffer, in elements of `element_bytes` covering `texels` texels.
bool footprint_surface(const D3D12_TEXTURE_COPY_LOCATION& loc, uint32_t element_bytes, uint32_t texels, Surface& s) {
  D3D12_RESOURCE_DESC d{};
  uint64_t address = 0;
  if (!resource_memory(loc.pResource, &d, &address)) return false;
  const D3D12_SUBRESOURCE_FOOTPRINT& f = loc.PlacedFootprint.Footprint;
  s.base = address + loc.PlacedFootprint.Offset;
  s.row_pitch = f.RowPitch;
  s.width = (f.Width + texels - 1) / texels;
  s.rows = (f.Height + texels - 1) / texels;
  s.depth = std::max<uint32_t>(f.Depth, 1);
  s.slice_pitch = uint64_t{f.RowPitch} * s.rows;
  s.notify_bytes = s.slice_pitch * s.depth;
  (void)element_bytes;
  return true;
}

// A texel copy into a swizzled texture subresource: the program places each element by the
// pattern (TexelCopy::pattern). False for thick layouts (3D blocks), which the program does not place.
bool aim_at_pattern(const TextureLayout& l, const Surface& s, uint32_t dx, uint32_t dy, uint32_t dz, TexelCopy& t) {
  if (l.thick) return false;
  const SubresourceLayout& sub = l.subresources[s.subresource];
  const uint32_t eb = s.element_bytes;
  const uint32_t index = swizzle_pattern_index(l.swizzle_mode, static_cast<uint32_t>(std::countr_zero(eb)));
  if (index == UINT32_MAX) return false;
  const uint32_t layer = l.layers > 1 ? (s.subresource / l.mips) % l.layers : 0;
  t.pattern = index + 1;
  t.to = s.base + uint64_t{dz} * sub.row_pitch * sub.padded_rows;  // a thin 3D texture's slice
  t.pitch = sub.in_tail ? (sub.block_width ? sub.block_width : l.block_width) : sub.row_pitch / eb;
  t.corner_x = dx + (sub.in_tail ? sub.tail_x : 0);
  t.corner_y = dy + (sub.in_tail ? sub.tail_y : 0);
  t.pattern_z = layer + dz;
  t.row_pitch = t.slice_pitch = 0;
  return true;
}

bool gpu_written(uint64_t address) {
  D3D12_RESOURCE_DESC d{};
  return host_texture_at(address, &d) != nullptr;
}

void copy_buffer_region(const Command& c) {
  D3D12_RESOURCE_DESC dd{}, sd{};
  uint64_t da = 0, sa = 0;
  if (!resource_memory(reinterpret_cast<const void*>(c.a[0]), &dd, &da) || !resource_memory(reinterpret_cast<const void*>(c.a[2]), &sd, &sa)) {
    return skipped("CopyBufferRegion of an object that is not a resource of ours");
  }
  if (!c.a[4]) return;
  if (!move_bytes(da + c.a[1], sa + c.a[3], c.a[4])) return skipped("CopyBufferRegion outside readable memory");
  notify_title_write(da + c.a[1], c.a[4]);
  ++g_copies_done;
}

void copy_resource(const Command& c) {
  const auto* dst = reinterpret_cast<const void*>(c.a[0]);
  const auto* src = reinterpret_cast<const void*>(c.a[1]);
  D3D12_RESOURCE_DESC dd{}, sd{};
  uint64_t da = 0, sa = 0;
  if (!resource_memory(dst, &dd, &da) || !resource_memory(src, &sd, &sa)) return skipped("CopyResource of an object that is not a resource of ours");
  uint64_t bytes = 0;
  if (dd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    bytes = std::min<uint64_t>(dd.Width, sd.Width);
  } else {
    TextureLayout ld, ls;
    if (!texture_layout(dd, ld) || !texture_layout(sd, ls)) return skipped("CopyResource of textures we cannot lay out");
    if (ld.size != ls.size || ld.element_bytes != ls.element_bytes) return skipped("CopyResource between different layouts");
    bytes = ld.size;
  }
  if (gpu_written(sa)) return skipped("CopyResource from memory the GPU writes");
  if (!move_bytes(da, sa, bytes)) return skipped("CopyResource outside readable memory");
  notify_title_write(da, bytes);
  ++g_copies_done;
}

void copy_texture_region(const Command& c, const Recording& r) {
  // The kept data: the destination location, the source location, then the box when given.
  constexpr size_t kLoc = sizeof(D3D12_TEXTURE_COPY_LOCATION);
  if (c.data_size < 2 * kLoc || c.data_at + c.data_size > r.data.size()) return skipped("CopyTextureRegion without its locations");
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  std::memcpy(&dst, r.data.data() + c.data_at, kLoc);
  std::memcpy(&src, r.data.data() + c.data_at + kLoc, kLoc);
  D3D12_BOX box{};
  const bool has_box = c.a[5] != 0 && c.data_size >= 2 * kLoc + sizeof box;
  if (has_box) std::memcpy(&box, r.data.data() + c.data_at + 2 * kLoc, sizeof box);
  // Element size from whichever side is a texture.
  TextureLayout ld, ls;
  Surface sd, ss;
  const bool dst_texture = dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  const bool src_texture = src.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  if (dst_texture && !texture_surface(dst.pResource, dst.SubresourceIndex, sd, ld)) return skipped("CopyTextureRegion to a texture we cannot lay out");
  if (src_texture && !texture_surface(src.pResource, src.SubresourceIndex, ss, ls)) return skipped("CopyTextureRegion from a texture we cannot lay out");
  if (!dst_texture && !src_texture) return skipped("CopyTextureRegion between two footprints");
  const TextureLayout& l = dst_texture ? ld : ls;
  const uint32_t eb = dst_texture ? sd.element_bytes : ss.element_bytes, et = std::max<uint32_t>(l.element_texels, 1);
  if (dst_texture && src_texture && ss.element_bytes != sd.element_bytes) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
      D3D12_RESOURCE_DESC a{}, b{};
      resource_memory(src.pResource, &a, nullptr);
      resource_memory(dst.pResource, &b, nullptr);
      logf("d3d12x: a CopyTextureRegion between element sizes: %llux%u format %u subresource %u (%u bytes) to %llux%u format %u subresource %u (%u bytes)",
           static_cast<unsigned long long>(a.Width), a.Height, a.Format, src.SubresourceIndex, ss.element_bytes,
           static_cast<unsigned long long>(b.Width), b.Height, b.Format, dst.SubresourceIndex, sd.element_bytes);
    }
    return skipped("CopyTextureRegion between element sizes");
  }
  if (!dst_texture && !footprint_surface(dst, eb, et, sd)) return skipped("CopyTextureRegion to a footprint of no resource");
  if (!src_texture && !footprint_surface(src, eb, et, ss)) return skipped("CopyTextureRegion from a footprint of no resource");
  // The source region and the destination's corner, in elements.
  uint32_t x0 = 0, y0 = 0, z0 = 0, w = ss.width, h = ss.rows, d = ss.depth;
  if (has_box) {
    x0 = box.left / et;
    y0 = box.top / et;
    z0 = box.front;
    w = (box.right - box.left + et - 1) / et;
    h = (box.bottom - box.top + et - 1) / et;
    d = std::max<uint32_t>(box.back - box.front, 1);
  }
  const uint32_t dx = static_cast<uint32_t>(c.a[1]) / et, dy = static_cast<uint32_t>(c.a[2]) / et, dz = static_cast<uint32_t>(c.a[3]);
  w = std::min({w, ss.width > x0 ? ss.width - x0 : 0u, sd.width > dx ? sd.width - dx : 0u});
  h = std::min({h, ss.rows > y0 ? ss.rows - y0 : 0u, sd.rows > dy ? sd.rows - dy : 0u});
  d = std::min({d, ss.depth > z0 ? ss.depth - z0 : 0u, sd.depth > dz ? sd.depth - dz : 0u});
  if (!w || !h || !d) return;
  if (src_texture && gpu_written(ss.base)) {
    // What it is (to see which the title needs on the host): the source, and the destination,
    // a texture the GPU writes too, another texture, or a buffer footprint.
    D3D12_RESOURCE_DESC sdesc{}, ddesc{};
    resource_memory(src.pResource, &sdesc, nullptr);
    const bool dst_desc = dst_texture && resource_memory(dst.pResource, &ddesc, nullptr);
    char what[256];
    std::snprintf(what, sizeof what,
                  "CopyTextureRegion from memory the GPU writes (%llux%u format %u subresource %u, %ux%u at %u,%u, to %s %llux%u format %u)",
                  static_cast<unsigned long long>(sdesc.Width), sdesc.Height, sdesc.Format, src.SubresourceIndex, w * et, h * et, x0 * et,
                  y0 * et, !dst_texture ? "a footprint" : gpu_written(sd.base) ? "a texture the GPU writes" : "a texture",
                  static_cast<unsigned long long>(dst_desc ? ddesc.Width : 0), dst_desc ? ddesc.Height : 0, dst_desc ? ddesc.Format : 0);
    return skipped(what, !dst_texture ? "copy: texture the GPU writes to a footprint, on the CPU"
                                      : "copy: texture the GPU writes to a texture, on the CPU");
  }
  // A row at a time: read whole from rows, element by element from a swizzled side; written
  // the same way.
  std::vector<uint8_t> row(uint64_t{w} * eb);
  for (uint32_t z = 0; z < d; ++z) {
    for (uint32_t y = 0; y < h; ++y) {
      bool ok = true;
      if (!ss.tiled) {
        ok = read_bytes(ss.at(x0, y0 + y, z0 + z, eb), row.data(), row.size());
      } else {
        for (uint32_t x = 0; ok && x < w; ++x) ok = read_bytes(ss.at(x0 + x, y0 + y, z0 + z, eb), row.data() + uint64_t{x} * eb, eb);
      }
      if (ok && !sd.tiled) {
        ok = write_bytes(sd.at(dx, dy + y, dz + z, eb), row.data(), row.size());
      } else {
        for (uint32_t x = 0; ok && x < w; ++x) ok = write_bytes(sd.at(dx + x, dy + y, dz + z, eb), row.data() + uint64_t{x} * eb, eb);
      }
      if (!ok) return skipped("CopyTextureRegion outside readable memory");
    }
  }
  notify_title_write(sd.base, sd.notify_bytes);
  ++g_copies_done;
}

// CopyMemoryToMemoryX(destination, source, size, flags) and FillMemoryWith32BitValueX
// (destination, size, value, flags): GPU addresses are title memory's.
void copy_memory(const Command& c) {
  if (!c.a[2]) return;
  if (!move_bytes(c.a[0], c.a[1], c.a[2])) return skipped("CopyMemoryToMemoryX outside readable memory");
  notify_title_write(c.a[0], c.a[2]);
  ++g_copies_done;
}

void fill_memory(const Command& c) {
  const uint64_t to = c.a[0], size = c.a[1] & ~uint64_t{3};
  const uint32_t value = static_cast<uint32_t>(c.a[2]);
  if (!size) return;
  bool ok = true;
  __try {
    for (uint64_t at = 0; at < size; at += 4) *reinterpret_cast<volatile uint32_t*>(to + at) = value;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    ok = false;
  }
  if (!ok) return skipped("FillMemoryWith32BitValueX outside writable memory");
  notify_title_write(to, size);
  ++g_copies_done;
}

}  // namespace

bool plan_texel_copy(const Command& c, const Recording& r, TexelCopy& out) {
  constexpr size_t kLoc = sizeof(D3D12_TEXTURE_COPY_LOCATION);
  if (c.op != kCopyTextureRegion || c.data_size < 2 * kLoc || c.data_at + c.data_size > r.data.size()) return false;
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  std::memcpy(&dst, r.data.data() + c.data_at, kLoc);
  std::memcpy(&src, r.data.data() + c.data_at + kLoc, kLoc);
  if (src.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) return false;
  D3D12_RESOURCE_DESC sdesc{};
  uint64_t saddress = 0;
  if (!resource_memory(src.pResource, &sdesc, &saddress) || sdesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !gpu_written(saddress)) return false;
  // Past here a copy the GPU should do: why it cannot is logged (the first few).
  const auto no = [](const char* why) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a copy from a texture the GPU writes not planned: %s", why);
    return false;
  };
  ID3D12Resource* host = host_texture(src.pResource, false);
  if (!host) return no("no host texture");
  TextureLayout ls, ld;
  Surface ss, sd;
  if (!texture_surface(src.pResource, src.SubresourceIndex, ss, ls)) return no("its source cannot be laid out");
  const bool dst_texture = dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  if (dst_texture) {
    if (!texture_surface(dst.pResource, dst.SubresourceIndex, sd, ld)) return no("its destination cannot be laid out");
    if (sd.element_bytes != ss.element_bytes) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
        D3D12_RESOURCE_DESC a{}, b{};
        resource_memory(src.pResource, &a, nullptr);
        resource_memory(dst.pResource, &b, nullptr);
        logf("gpu: a texel copy between element sizes: %llux%u format %u (%u bytes, %u texels a side) to %llux%u format %u (%u bytes, %u)",
             static_cast<unsigned long long>(a.Width), a.Height, a.Format, ss.element_bytes, ls.element_texels,
             static_cast<unsigned long long>(b.Width), b.Height, b.Format, sd.element_bytes, ld.element_texels);
      }
      return no("elements of different sizes");
    }
    D3D12_RESOURCE_DESC ddesc{};
    uint64_t daddress = 0;
    if (!resource_memory(dst.pResource, &ddesc, &daddress) || gpu_written(daddress)) return no("into a texture the GPU writes");
  } else {
    ld = ls;
    if (!footprint_surface(dst, ss.element_bytes, std::max<uint32_t>(ls.element_texels, 1), sd)) return no("a footprint of no resource");
  }
  // Each side counts in its own texels: the source's box in the source's, the destination's
  // corner in the destination's (a block-compressed one's are 4 a side to an element).
  const uint32_t st = std::max<uint32_t>(ls.element_texels, 1), dt = std::max<uint32_t>(ld.element_texels, 1);
  uint32_t x0 = 0, y0 = 0, w = ss.width, h = ss.rows;
  const bool has_box = c.a[5] != 0 && c.data_size >= 2 * kLoc + sizeof(D3D12_BOX);
  if (has_box) {
    D3D12_BOX box{};
    std::memcpy(&box, r.data.data() + c.data_at + 2 * kLoc, sizeof box);
    if (box.back - box.front > 1) return no("a box of several slices");
    x0 = box.left / st;
    y0 = box.top / st;
    w = (box.right - box.left + st - 1) / st;
    h = (box.bottom - box.top + st - 1) / st;
  }
  const uint32_t dx = static_cast<uint32_t>(c.a[1]) / dt, dy = static_cast<uint32_t>(c.a[2]) / dt, dz = static_cast<uint32_t>(c.a[3]);
  w = std::min({w, ss.width > x0 ? ss.width - x0 : 0u, sd.width > dx ? sd.width - dx : 0u});
  h = std::min({h, ss.rows > y0 ? ss.rows - y0 : 0u, sd.rows > dy ? sd.rows - dy : 0u});
  if (!w || !h || dz >= sd.depth) return no("an empty region");
  const uint32_t mips = std::max<uint32_t>(ls.mips, 1), layers = std::max<uint32_t>(ls.layers, 1);
  out.source = host;
  out.mip = src.SubresourceIndex % mips;
  out.slice = (src.SubresourceIndex / mips) % layers;
  out.plane = ss.plane;
  out.x = x0, out.y = y0, out.width = w, out.rows = h, out.depth = 1;
  out.element_bytes = ss.element_bytes;
  out.to = sd.at(dx, dy, dz, ss.element_bytes);
  out.row_pitch = sd.row_pitch;
  out.slice_pitch = sd.slice_pitch;
  out.notify_at = sd.base;
  out.notify_bytes = sd.notify_bytes;
  if (sd.tiled && !aim_at_pattern(*sd.tiled, sd, dx, dy, dz, out)) return no("into a texture in 3D blocks");
  return true;
}

// CopyTextureRegion between two textures the GPU writes: host texture to host texture, each
// side's subresource (a depth texture's plane included). The main depth buffer's depth plane is
// copied into an R32 texture the lighting reads this way; such copies had been left undone.
bool plan_host_region_copy(const Command& c, const Recording& r, HostRegionCopy& out) {
  constexpr size_t kLoc = sizeof(D3D12_TEXTURE_COPY_LOCATION);
  if (c.op != kCopyTextureRegion || c.data_size < 2 * kLoc || c.data_at + c.data_size > r.data.size()) return false;
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  std::memcpy(&dst, r.data.data() + c.data_at, kLoc);
  std::memcpy(&src, r.data.data() + c.data_at + kLoc, kLoc);
  if (src.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || dst.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) return false;
  D3D12_RESOURCE_DESC sdesc{}, ddesc{};
  uint64_t sa = 0, da = 0;
  if (!resource_memory(src.pResource, &sdesc, &sa) || !resource_memory(dst.pResource, &ddesc, &da) || !gpu_written(sa) || !gpu_written(da)) {
    return false;
  }
  const auto no = [&](const char* why) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 12) {
      logf("gpu: a copy between textures the GPU writes not done: %s (%llux%u format %u subresource %u to %llux%u format %u subresource %u)", why,
           static_cast<unsigned long long>(sdesc.Width), sdesc.Height, sdesc.Format, src.SubresourceIndex,
           static_cast<unsigned long long>(ddesc.Width), ddesc.Height, ddesc.Format, dst.SubresourceIndex);
    }
    return false;
  };
  out.source = host_texture(src.pResource, false);
  out.dest = host_texture(dst.pResource, false);
  if (!out.source || !out.dest) return no("no host texture");
  TextureLayout ls, ld;
  Surface ss, sd;
  if (!texture_surface(src.pResource, src.SubresourceIndex, ss, ls) || !texture_surface(dst.pResource, dst.SubresourceIndex, sd, ld)) {
    return no("a side we cannot lay out");
  }
  if (ss.element_bytes != sd.element_bytes || ls.element_texels != ld.element_texels) return no("elements of different sizes");
  out.source_sub = src.SubresourceIndex;
  out.dest_sub = dst.SubresourceIndex;
  out.x = static_cast<uint32_t>(c.a[1]), out.y = static_cast<uint32_t>(c.a[2]), out.z = static_cast<uint32_t>(c.a[3]);
  out.has_box = c.a[5] != 0 && c.data_size >= 2 * kLoc + sizeof(D3D12_BOX);
  if (out.has_box) std::memcpy(&out.box, r.data.data() + c.data_at + 2 * kLoc, sizeof out.box);
  out.element_bytes = ss.element_bytes;
  return true;
}

// CopyResource from a 2D texture the GPU writes, as the GPU does it: into a texture the GPU
// writes too, host texture to host texture (`*host_dst`); else each subresource as a texel copy
// into the destination's memory (`out`). They had been skipped: the destination kept old bytes.
bool plan_resource_copy(const Command& c, std::vector<TexelCopy>& out, ID3D12Resource** host_src, ID3D12Resource** host_dst) {
  if (c.op != kCopyResource) return false;
  const auto* dst = reinterpret_cast<const void*>(c.a[0]);
  const auto* src = reinterpret_cast<const void*>(c.a[1]);
  D3D12_RESOURCE_DESC dd{}, sd{};
  uint64_t da = 0, sa = 0;
  if (!resource_memory(dst, &dd, &da) || !resource_memory(src, &sd, &sa)) return false;
  if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !gpu_written(sa)) return false;
  const auto no = [](const char* why) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 8) logf("gpu: a CopyResource from a texture the GPU writes not planned: %s", why);
    return false;
  };
  *host_src = host_texture(src, false);
  if (!*host_src) return no("no host texture");
  *host_dst = nullptr;
  if (gpu_written(da)) {
    *host_dst = host_texture(dst, false);
    return *host_dst ? true : no("its destination has no host texture");
  }
  TextureLayout ls, ld;
  if (!texture_layout(sd, ls) || !texture_layout(dd, ld)) return no("textures we cannot lay out");
  if (ls.element_bytes != ld.element_bytes || ls.subresources.size() != ld.subresources.size()) return no("different layouts");
  const uint32_t mips = std::max<uint32_t>(ls.mips, 1), layers = std::max<uint32_t>(ls.layers, 1);
  for (uint32_t k = 0; k < ls.subresources.size(); ++k) {
    Surface ss, ds;
    TextureLayout a, b;
    if (!texture_surface(src, k, ss, a) || !texture_surface(dst, k, ds, b)) return no("a subresource we cannot lay out");
    TexelCopy t;
    t.source = *host_src;
    t.mip = k % mips;
    t.slice = (k / mips) % layers;
    t.plane = ss.plane;
    t.width = std::min(ss.width, ds.width);
    t.rows = std::min(ss.rows, ds.rows);
    t.depth = 1;
    t.element_bytes = ss.element_bytes;
    t.to = ds.base;
    t.row_pitch = ds.row_pitch;
    t.slice_pitch = ds.slice_pitch;
    t.notify_at = ds.base;
    t.notify_bytes = ds.notify_bytes;
    if (ds.tiled && !aim_at_pattern(*ds.tiled, ds, 0, 0, 0, t)) return no("into a texture in 3D blocks");
    out.push_back(t);
  }
  return !out.empty();
}

void run_copies(const Recording& r, size_t from, size_t to) {
  for (size_t i = from; i < std::min(to, r.commands.size()); ++i) {
    const Command& c = r.commands[i];
    if (c.on_gpu) continue;  // recorded into the host list, run there in order
    switch (c.op) {
      case kCopyMemoryToMemory: copy_memory(c); break;
      case kFillMemory32: fill_memory(c); break;
      case kCopyBufferRegion: copy_buffer_region(c); break;
      case kCopyResource: copy_resource(c); break;
      case kCopyTextureRegion: copy_texture_region(c, r); break;
      default: break;
    }
  }
}

uint64_t copies_done() { return g_copies_done.load(); }
uint64_t copies_skipped() { return g_copies_skipped.load(); }

}  // namespace am::rt::d3d12x

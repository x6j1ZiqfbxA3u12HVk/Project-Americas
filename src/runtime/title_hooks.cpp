#include "runtime/title_hooks.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "runtime/bench.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/copy_back.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/hle/audio.h"
#include "runtime/log.h"

namespace am::rt {
namespace {

// A detour's room in a page of ours: the relay (jmp [rip] and the hook's address, 14 bytes), the
// displaced instructions (at most 19), the jump back (14 bytes).
constexpr size_t kJump = 14, kMostDisplaced = 19, kSlot = 64;
constexpr size_t kPageBytes = 0x10000;  // what alloc_near hands out at once (the allocation granularity)
// How far a page of an earlier detour may lie from a function to serve it too: a rel32 reaches
// 2 GiB; the rest is for what the displaced instructions address elsewhere in the image.
constexpr uint64_t kReuseReach = 0x60000000;

struct Page {
  uint8_t* base;
  size_t used;
};
std::mutex g_pages_lock;
std::vector<Page> g_pages;

void put_far_jump(uint8_t* at, uint64_t to) {
  const uint8_t jump[6] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0], the address after it
  std::memcpy(at, jump, sizeof jump);
  std::memcpy(at + sizeof jump, &to, 8);
}

uint64_t distance(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

// The pager's window globals (offsets in the image), as xmem_pager_writeback_ranges_if_unaliased_q
// (+0x50f75c0) reads A and B; larp-game hooks.rs `StreamedChunks` names the size between them.
constexpr uint32_t kWindowA = 0x9e1dac0, kWindowSize = 0x9e1dac8, kWindowB = 0x9e1dad0;
const volatile uint64_t* g_windows = nullptr;  // A, size, B

using Release = uint64_t (*)(uint64_t address, uint64_t size, uint64_t is_physical);
using ReleaseMap = uint64_t (*)(uint64_t manager, const uint8_t* map);
using Unlock = uint64_t (*)(const uint8_t* lock);
using Planes = uint64_t (*)(const uint8_t* player);
Release g_release = nullptr;
ReleaseMap g_release_map = nullptr;
Unlock g_unlock = nullptr;
Planes g_planes = nullptr;
// tex_cpu_address_of_q(memory, resource): the address the title's CPU reads a texture's memory at
// (the resource's GPU address, from the pager's window B moved into window A). Every CPU view of a
// texture's memory comes from it: the resource's CPU reads are copied back (d3d12x copy_back.h).
using CpuAddressOf = uint64_t (*)(uint64_t memory, uint64_t resource);
CpuAddressOf g_cpu_address_of = nullptr;
uint64_t cpu_address_taken(uint64_t memory, uint64_t resource) {
  if (resource) d3d12x::copy_back_cpu_reads(reinterpret_cast<const void*>(resource));
  return g_cpu_address_of(memory, resource);
}
// aud_spatial_init_q(this, device, headphones, device_changed, config): 1 in the low byte when the
// title's output is set up; and the title's force-stereo flag beside it.
using SpatialInit = uint32_t (*)(void* self, void* device, uint32_t headphones, uint32_t device_changed, const void* config);
SpatialInit g_spatial_init = nullptr;
constexpr uint32_t kForceStereo = 0x9aea534;
const volatile uint8_t* g_force_stereo = nullptr;

// descriptor_table_fill (graphics, and dispatches on a graphics context) and
// cctx_descriptor_table_fill_impl (async compute), `fn(block, layout, table)`: three runs (SRV, UAV,
// CBV; their counts at layout +0xb, +0xd, +0xf; entries from +0x18). Entry `word`: binding
// `word & 0x7FF`, table slot `(word >> 16) & 0x3FF`; the record is a pointer in the binding's object
// (SRVs and UAVs at +0x18, CBVs at +0x38), the objects in arrays before the block (the fills'
// offsets below); an empty binding's is the image's null record (SRV and UAV: one of five by the
// word, bit 15 set: the fifth, else bits 12-13; CBV: one). After the title's fill the arrays hold
// the objects it read (it rebuilds a dirty one first and stores it there).
using TableFill = void (*)(const uint8_t* block, const uint8_t* layout, uint64_t table);
TableFill g_fills[2] = {};
constexpr int32_t kFillArrays[2][3] = {{-0x12740, -0xedc0, -0xd240}, {-0x122c0, -0xe940, -0xcdc0}};
constexpr uint32_t kNullRecords[3] = {0x75e7540, 0x75e7570, 0x75e7598};
const uint8_t* g_image = nullptr;
std::atomic<int> g_fills_hooked{0};

template <int K>
void table_filled(const uint8_t* block, const uint8_t* layout, uint64_t table) {
  g_fills[K](block, layout, table);
  thread_local d3d12x::FillEntry entries[3 * 255];
  const uint8_t runs[3] = {layout[0xB], layout[0xD], layout[0xF]};
  size_t count = 0;
  for (uint8_t run = 0; run < 3; ++run) {
    for (uint32_t k = 0; k < runs[run]; ++k, ++count) {
      uint32_t word = 0;
      std::memcpy(&word, layout + 0x18 + 4 * count, 4);
      const uint32_t binding = word & 0x7FF;
      uint64_t object = 0, record = 0;
      std::memcpy(&object, block + kFillArrays[K][run] + 8 * int64_t{binding}, 8);
      uint8_t image = 0;
      if (object) {
        std::memcpy(&record, reinterpret_cast<const uint8_t*>(object) + (run == 2 ? 0x38 : 0x18), 8);
      } else {
        const uint32_t which = run == 2 ? 0 : (word & 0x8000) ? 4 : (word >> 12) & 3;
        std::memcpy(&record, g_image + kNullRecords[run] + 8 * which, 8);
        image = 1;
      }
      entries[count] = {record, static_cast<uint16_t>((word >> 16) & 0x3FF), run, image};
    }
  }
  d3d12x::native_table_filled(table, entries, count);
}

// xmem_stream_free_single_chunk_q(address, size, is_physical): one chunk's range goes back to the
// pager (free for the next hand-out at once). A physical chunk's bytes were what the GPU read.
uint64_t chunk_released(uint64_t address, uint64_t size, uint64_t is_physical) {
  if (is_physical & 0xFF) d3d12x::bindings_title_memory_released(title_gpu_address(address), size);
  return g_release(address, size, is_physical);
}

// xmem_resource_map_release_q(manager, map): a resource's chunks go back, the last first. The map:
// byte +0 the virtual chunks' count, +1 the physical ones', u16 +2 a page count (not 0: the map
// goes back whole, through neither the chunk release nor the slab), chunks of 24 bytes {source,
// destination, size} from +16, the physical ones after the virtual ones. Physical chunks under
// 0x801 bytes go to the title's slab, not through the chunk release; read before the release
// frees the map.
uint64_t map_released(uint64_t manager, const uint8_t* map) {
  if (map) {
    uint16_t pages = 0;
    std::memcpy(&pages, map + 2, 2);
    const uint32_t virtuals = map[0], physicals = map[1];
    for (uint32_t k = virtuals; k < virtuals + physicals; ++k) {
      uint64_t destination = 0, size = 0;
      std::memcpy(&destination, map + 16 + 24 * k + 8, 8);
      std::memcpy(&size, map + 16 + 24 * k + 16, 8);
      if (destination && (pages || size < 0x801)) d3d12x::bindings_title_memory_released(title_gpu_address(destination), size);
    }
  }
  return g_release_map(manager, map);
}

thread_local bool t_in_unlock = false;
thread_local TitleUnlock t_unlock;

// tex_unlock(lock): the lock (rage_tex_lock) has the pointer at +0, the size (u32) at +0x18 and the
// mode at +0x3c; the function calls the resource's Unmap when +0x10 names one, and nothing else.
uint64_t unlocking(const uint8_t* lock) {
  const bool was_in = t_in_unlock;
  const TitleUnlock was = t_unlock;
  if (lock) {
    uint32_t size = 0;
    std::memcpy(&t_unlock.pointer, lock, 8);
    std::memcpy(&size, lock + 0x18, 4);
    t_unlock.size = size;
    t_unlock.mode = lock[0x3C];
    t_in_unlock = true;
  }
  const uint64_t r = g_unlock(lock);
  t_unlock = was;
  t_in_unlock = was_in;
  return r;
}

// tex_bink_writeback_frame_planes(player), after the decode: the player's byte +0x198 is 0 when it
// has plane textures of its own, its state byte +0x1c4 is 9 while it plays (the only state that
// decodes), +0x6c the set just decoded; the sets' planes from +0x70, 80 bytes a set (three), 16 a
// plane (five): the plane's pointer (window A) at +0, present when its dword at +8 is not 0.
uint32_t spatial_init(void* self, void* device, uint32_t headphones, uint32_t device_changed, const void* config) {
  const uint32_t r = g_spatial_init(self, device, headphones, device_changed, config);
  // (The flags are bytes: the title tests r8b and r9b.)
  hle::audio_output_set_up((r & 0xFF) != 0, device, headphones & 0xFF, device_changed & 0xFF, g_force_stereo ? *g_force_stereo : 0);
  return r;
}

uint64_t planes_written(const uint8_t* player) {
  const uint64_t r = g_planes(player);
  if (!player || player[0x198] != 0 || player[0x1C4] != 9) return r;
  int32_t set = 0;
  std::memcpy(&set, player + 0x6C, 4);
  if (set < 0 || set >= 3) return r;
  for (uint32_t p = 0; p < 5; ++p) {
    const uint8_t* plane = player + 0x70 + 80 * static_cast<uint32_t>(set) + 16 * p;
    uint64_t pointer = 0;
    uint32_t present = 0;
    std::memcpy(&pointer, plane, 8);
    std::memcpy(&present, plane + 8, 4);
    if (pointer && present) d3d12x::notify_texture_rewritten(title_gpu_address(pointer));
  }
  return r;
}

}  // namespace

uint8_t* alloc_near(uint64_t lowest, uint64_t highest, size_t bytes) {
  using Alloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
  static const auto alloc2 = reinterpret_cast<Alloc2>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
  if (!alloc2) return nullptr;
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  const uint64_t granularity = si.dwAllocationGranularity;
  constexpr uint64_t kReach = 0x7F000000;  // under 2 GiB, less room for the stubs themselves
  const uint64_t minimum = reinterpret_cast<uint64_t>(si.lpMinimumApplicationAddress);
  const uint64_t maximum = reinterpret_cast<uint64_t>(si.lpMaximumApplicationAddress);
  uint64_t low = highest > kReach ? highest - kReach : 0;
  low = std::max(low, minimum);
  low = (low + granularity - 1) / granularity * granularity;
  uint64_t high = std::min(lowest + kReach, maximum);
  high = high / granularity * granularity - 1;
  if (high <= low) return nullptr;
  MEM_ADDRESS_REQUIREMENTS req{};
  req.LowestStartingAddress = reinterpret_cast<PVOID>(low);
  req.HighestEndingAddress = reinterpret_cast<PVOID>(high);
  MEM_EXTENDED_PARAMETER p{};
  p.Type = MemExtendedParameterAddressRequirements;
  p.Pointer = &req;
  return static_cast<uint8_t*>(alloc2(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &p, 1));
}

bool detour(uint8_t* base, size_t size, const TitleFunction& f, const void* hook, void** original) {
  const size_t n = f.entry.size();
  if (n < 5 || n > kMostDisplaced || std::any_of(f.rip_relative.begin(), f.rip_relative.end(), [n](uint8_t at) { return at + 4u > n; })) {
    logf("title hooks: %s: its entry is not a detour's (%zu bytes)", f.name, n);
    return false;
  }
  if (size < f.rva + n || std::memcmp(base + f.rva, f.entry.data(), n) != 0) {
    logf("title hooks: %s is not where build 1.0.2.1 has it (+0x%x): not hooked", f.name, f.rva);
    return false;
  }
  uint8_t* const target = base + f.rva;
  const uint64_t at = reinterpret_cast<uint64_t>(target);
  std::lock_guard g(g_pages_lock);
  Page* page = nullptr;
  for (Page& p : g_pages) {
    if (p.used + kSlot <= kPageBytes && distance(reinterpret_cast<uint64_t>(p.base), at) <= kReuseReach) page = &p;
  }
  if (!page) {
    uint8_t* made = alloc_near(at, at + n, kPageBytes);
    if (!made) {
      logf("title hooks: %s: no free page near +0x%x: not hooked", f.name, f.rva);
      return false;
    }
    g_pages.push_back({made, 0});
    page = &g_pages.back();
  }
  uint8_t* const relay = page->base + page->used;
  uint8_t* const copy = relay + kJump;
  uint8_t code[kSlot];
  std::memset(code, 0xCC, sizeof code);
  put_far_jump(code, reinterpret_cast<uint64_t>(hook));
  std::memcpy(code + kJump, f.entry.data(), n);
  for (const uint8_t field : f.rip_relative) {
    // The operand is where it was; the instruction moved.
    int32_t old = 0;
    std::memcpy(&old, f.entry.data() + field, 4);
    const int64_t aimed = static_cast<int64_t>(at + field + 4) + old;
    const int64_t moved = aimed - static_cast<int64_t>(reinterpret_cast<uint64_t>(copy) + field + 4);
    if (moved < INT32_MIN || moved > INT32_MAX) {
      logf("title hooks: %s: an operand out of the relay's reach: not hooked", f.name);
      return false;
    }
    const int32_t v = static_cast<int32_t>(moved);
    std::memcpy(code + kJump + field, &v, 4);
  }
  put_far_jump(code + kJump + n, at + n);
  const int64_t rel = reinterpret_cast<int64_t>(relay) - static_cast<int64_t>(at + 5);
  if (rel < INT32_MIN || rel > INT32_MAX) {
    logf("title hooks: %s: the relay is out of a jump's reach: not hooked", f.name);
    return false;
  }
  DWORD old = 0;
  // (Executable while written: a detour placed later may share the page with one the title runs.)
  if (!VirtualProtect(page->base, kPageBytes, PAGE_EXECUTE_READWRITE, &old)) return false;
  std::memcpy(relay, code, sizeof code);
  VirtualProtect(page->base, kPageBytes, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), relay, sizeof code);
  page->used += kSlot;
  *original = copy;
  // jmp relay, int3 over the rest of the displaced bytes (nothing branches into them).
  uint8_t jump[kMostDisplaced];
  std::memset(jump, 0xCC, sizeof jump);
  jump[0] = 0xE9;
  const int32_t rel32 = static_cast<int32_t>(rel);
  std::memcpy(jump + 1, &rel32, 4);
  if (!VirtualProtect(target, n, PAGE_EXECUTE_READWRITE, &old)) return false;
  std::memcpy(target, jump, n);
  VirtualProtect(target, n, old, &old);
  FlushInstructionCache(GetCurrentProcess(), target, n);
  return true;
}

void install_title_hooks(uint8_t* base, size_t size) {
  if (size < kWindowB + 8) return;  // not this title (the test fixture is small)
  // The entries, from our disassembly of 1.0.2.1:
  static constexpr uint8_t kReleaseEntry[] = {0x48, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00};  // sub rsp, 98h
  static constexpr uint8_t kReleaseMapEntry[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53};  // push r15, r14, rsi, rdi, rbx
  static constexpr uint8_t kUnlockEntry[] = {0x49, 0x89, 0xC8, 0x48, 0x8B, 0x49, 0x10};  // mov r8, rcx; mov rcx, [rcx+10h]
  static constexpr uint8_t kPlanesEntry[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20};  // push rsi, rdi, rbx; sub rsp, 20h
  static constexpr uint8_t kSpatialEntry[] = {0x55, 0x41, 0x57, 0x41, 0x56};  // push rbp, r15, r14
  static constexpr uint8_t kFillEntry[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55};  // push r15, r14, r13 (both fills)
  static constexpr uint8_t kCpuAddressEntry[] = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x37, 0x00, 0x00, 0x00};  // sub rsp, 28h; call rel32
  static constexpr uint8_t kCpuAddressCall[] = {5};  // the call's displacement, moved with it
  g_image = base;
  g_windows = reinterpret_cast<const volatile uint64_t*>(base + kWindowA);
  g_force_stereo = base + kForceStereo;
  static_assert(kWindowSize == kWindowA + 8 && kWindowB == kWindowA + 16, "the three globals in a row");
  const struct {
    TitleFunction f;
    const void* hook;
    void** original;
    const char* without;
  } hooks[] = {
      {{"xmem_stream_free_single_chunk_q", 0x4f8eb60, kReleaseEntry}, reinterpret_cast<const void*>(&chunk_released),
       reinterpret_cast<void**>(&g_release), "texture copies over released chunks are not dropped at the release"},
      {{"xmem_resource_map_release_q", 0x4f8ea40, kReleaseMapEntry}, reinterpret_cast<const void*>(&map_released),
       reinterpret_cast<void**>(&g_release_map), "texture copies over a map's small chunks are not dropped at the release"},
      {{"tex_unlock", 0x4e8abe0, kUnlockEntry}, reinterpret_cast<const void*>(&unlocking), reinterpret_cast<void**>(&g_unlock),
       "an Unmap takes the whole resource as written"},
      {{"tex_bink_writeback_frame_planes", 0x532f140, kPlanesEntry}, reinterpret_cast<const void*>(&planes_written),
       reinterpret_cast<void**>(&g_planes), "video frames are not uploaded"},
      {{"aud_spatial_init_q", 0x1e7f580, kSpatialEntry}, reinterpret_cast<const void*>(&spatial_init),
       reinterpret_cast<void**>(&g_spatial_init), "the title's output setup is not logged"},
      {{"descriptor_table_fill", 0x4d9efd0, kFillEntry}, reinterpret_cast<const void*>(&table_filled<0>),
       reinterpret_cast<void**>(&g_fills[0]), "graphics tables' slots are made by the maker from the stores' marks"},
      {{"cctx_descriptor_table_fill_impl", 0x4eec8e0, kFillEntry}, reinterpret_cast<const void*>(&table_filled<1>),
       reinterpret_cast<void**>(&g_fills[1]), "async compute tables' slots are made by the maker from the stores' marks"},
      {{"tex_cpu_address_of_q", 0x4fd2940, kCpuAddressEntry, kCpuAddressCall}, reinterpret_cast<const void*>(&cpu_address_taken),
       reinterpret_cast<void**>(&g_cpu_address_of), "GPU-written textures the CPU reads are not copied back to title memory"},
  };
  for (const auto& h : hooks) {
    if (detour(base, size, h.f, h.hook, h.original)) {
      if (h.original == reinterpret_cast<void**>(&g_fills[0]) || h.original == reinterpret_cast<void**>(&g_fills[1])) g_fills_hooked.fetch_add(1);
      logf("title hooks: %s at +0x%x", h.f.name, h.f.rva);
    } else {
      logf("title hooks: %s not hooked: %s", h.f.name, h.without);
    }
  }
  bench::install(base, size);  // AMERICAS_BENCH: the camera flight (bench.h)
}

uint64_t title_gpu_address(uint64_t cpu) {
  const volatile uint64_t* w = g_windows;
  if (!w) return cpu;
  const uint64_t a = w[0], n = w[1], b = w[2];
  if (!a || !n || !b || cpu < a || cpu - a >= n) return cpu;
  static std::atomic<bool> told{false};
  if (!told.exchange(true, std::memory_order_relaxed)) {
    logf("title hooks: the pager's windows: A 0x%llx, B 0x%llx, 0x%llx bytes each", static_cast<unsigned long long>(a),
         static_cast<unsigned long long>(b), static_cast<unsigned long long>(n));
  }
  return cpu - a + b;
}

const TitleUnlock* title_unlock_now() { return t_in_unlock ? &t_unlock : nullptr; }

bool title_table_fills_hooked() { return g_fills_hooked.load() == 2; }

}  // namespace am::rt

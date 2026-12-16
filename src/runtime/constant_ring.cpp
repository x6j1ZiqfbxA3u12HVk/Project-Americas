#include "runtime/constant_ring.h"

#include <atomic>

#include <windows.h>

#include <cstring>

#include "runtime/log.h"

namespace am::rt {
namespace {

// The ring's two allocators (build 1.0.2.1): every allocation out of the ring is a call or a jump
// to one of them (the patched entries' old places +0x4d9f3e0 and +0x4e32420 included; the
// executable scanned for every call and jump, 2026-12-16).
constexpr uint32_t kGraphicsAlloc = 0x4d9f400, kComputeAlloc = 0x4e32440;
constexpr uint32_t kAlign = 256;

// Each allocator's first 16 bytes: `jmp +0Bh` to the next 16 (where it adds its context's offset
// and goes on), then 11 bytes of int3 padding.
constexpr uint8_t kThunk[16] = {0xE9, 0x0B, 0, 0, 0, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
// What they become: the asked alignment (r8d) raised to kAlign, then on into the same next 16.
constexpr uint8_t kRaised[16] = {0x41, 0x81, 0xF8, 0x00, 0x01, 0, 0,  // cmp r8d, 100h
                                 0x73, 0x06,                          // jae (over the mov)
                                 0x41, 0xB8, 0x00, 0x01, 0, 0,        // mov r8d, 100h
                                 0x90};                               // nop (falls into the next 16)
static_assert(kAlign == 0x100);

bool wanted() {
  char text[8] = {};
  return !GetEnvironmentVariableA("AMERICAS_TITLE_CBV_ALIGN", text, sizeof text) || text[0] != '0';
}

// The ring's base address: the global its allocator aligns from (build 1.0.2.1: +0x75df1b8, read
// by the bump allocator at +0x4d9d9a7), set once the title has made the ring.
// Its setup (+0x247ac20: base, page count, page size) also keeps the pages' count at +0x10, their
// size at +0x14 and the ring's bytes (their product) at +0x18 from the base's global.
std::atomic<const uint64_t*> g_ring_base{nullptr};
constexpr uint32_t kRingBase = 0x75df1b8, kRingSize = 0x18;

}  // namespace

bool raise_ring_alignment(uint8_t* const* allocs, size_t count) {
  for (size_t k = 0; k < count; ++k) {
    if (std::memcmp(allocs[k], kThunk, sizeof kThunk) != 0) return false;
  }
  for (size_t k = 0; k < count; ++k) {
    DWORD old = 0;
    if (!VirtualProtect(allocs[k], sizeof kRaised, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(allocs[k], kRaised, sizeof kRaised);
    VirtualProtect(allocs[k], sizeof kRaised, old, &old);
    FlushInstructionCache(GetCurrentProcess(), allocs[k], sizeof kRaised);
  }
  return true;
}

uint64_t title_constant_ring_base() {
  const uint64_t* at = g_ring_base.load(std::memory_order_acquire);
  return at ? *reinterpret_cast<const volatile uint64_t*>(at) : 0;
}

uint64_t title_constant_ring_size() {
  const uint64_t* at = g_ring_base.load(std::memory_order_acquire);
  return at ? *reinterpret_cast<const volatile uint64_t*>(at + kRingSize / 8) : 0;
}

void install_constant_alignment(uint8_t* base, size_t size) {
  if (size < kRingBase + 8) return;  // not this title (the test fixture is small)
  g_ring_base.store(reinterpret_cast<const uint64_t*>(base + kRingBase), std::memory_order_release);
  if (!wanted()) return;
  uint8_t* const allocs[2] = {base + kGraphicsAlloc, base + kComputeAlloc};
  if (!raise_ring_alignment(allocs, 2)) {
    logf("constant ring: its allocators are not where build 1.0.2.1 has them; constant buffers stay on 16 bytes");
    return;
  }
  logf("constant ring: the title's constant buffers on %u bytes (AMERICAS_TITLE_CBV_ALIGN=0: its own 16)", kAlign);
}

}  // namespace am::rt

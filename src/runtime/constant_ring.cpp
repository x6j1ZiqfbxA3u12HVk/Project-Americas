#include "runtime/constant_ring.h"

#include <windows.h>

#include <cstring>

#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"

namespace am::rt {
namespace {

constexpr uint32_t kGraphicsEntry = 0x4d9f3e0, kComputeEntry = 0x4e32420;  // build 1.0.2.1
constexpr uint32_t kAlign = 256;

// An entry's bytes, its two calls' displacements left out (each entry calls its own alloc):
// push rsi ; sub rsp, 20h ; call alloc ; mov rcx, rax ; mov rsi, rax ; call count ; mov rax, rsi ;
// add rsp, 20h ; pop rsi ; ret.
constexpr uint8_t kEntry[30] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8, 0, 0, 0, 0, 0x48, 0x89, 0xC1, 0x48, 0x89,
                                0xC6, 0xE8, 0, 0, 0, 0, 0x48, 0x89, 0xF0, 0x48, 0x83, 0xC4, 0x20, 0x5E, 0xC3};
constexpr size_t kAllocCall = 5, kCountCall = 16;  // the calls' opcodes in it

bool entry_matches(const uint8_t* at) {
  for (size_t k = 0; k < sizeof kEntry; ++k) {
    const bool displacement = (k > kAllocCall && k <= kAllocCall + 4) || (k > kCountCall && k <= kCountCall + 4);
    if (!displacement && at[k] != kEntry[k]) return false;
  }
  return true;
}

uint64_t call_target(const uint8_t* entry, size_t call) {
  int32_t rel = 0;
  std::memcpy(&rel, entry + call + 1, 4);
  return reinterpret_cast<uint64_t>(entry + call + 5 + rel);
}

// Our copy of an entry: the asked alignment (r8d) raised to kAlign, then the entry's own work with
// its two calls made absolute. The stack is as the entry has it (reached by a jump, not a call).
constexpr size_t kStubBytes = 64;
void write_stub(uint8_t* out, const uint8_t* entry) {
  const uint64_t alloc = call_target(entry, kAllocCall), count = call_target(entry, kCountCall);
  uint8_t code[] = {
      0x41, 0x81, 0xF8, 0, 0, 0, 0,        // cmp r8d, kAlign
      0x73, 0x06,                          // jae (over the mov)
      0x41, 0xB8, 0, 0, 0, 0,              // mov r8d, kAlign
      0x56,                                // push rsi
      0x48, 0x83, 0xEC, 0x20,              // sub rsp, 20h
      0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,  // mov rax, alloc
      0xFF, 0xD0,                          // call rax
      0x48, 0x89, 0xC1,                    // mov rcx, rax
      0x48, 0x89, 0xC6,                    // mov rsi, rax
      0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,  // mov rax, count
      0xFF, 0xD0,                          // call rax
      0x48, 0x89, 0xF0,                    // mov rax, rsi
      0x48, 0x83, 0xC4, 0x20,              // add rsp, 20h
      0x5E,                                // pop rsi
      0xC3};                               // ret
  static_assert(sizeof code <= kStubBytes);
  std::memcpy(code + 3, &kAlign, 4);
  std::memcpy(code + 11, &kAlign, 4);
  std::memcpy(code + 22, &alloc, 8);
  std::memcpy(code + 40, &count, 8);
  std::memcpy(out, code, sizeof code);
}

bool wanted() {
  char text[8] = {};
  if (GetEnvironmentVariableA("AMERICAS_TITLE_CBV_ALIGN", text, sizeof text)) return text[0] != '0';
  return d3d12x::lifted_mode();
}

}  // namespace

bool raise_ring_alignment(uint8_t* const* entries, size_t count) {
  for (size_t k = 0; k < count; ++k) {
    if (!entry_matches(entries[k])) return false;
  }
  auto* stubs = static_cast<uint8_t*>(VirtualAlloc(nullptr, count * kStubBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!stubs) return false;
  for (size_t k = 0; k < count; ++k) write_stub(stubs + k * kStubBytes, entries[k]);  // before any entry changes
  DWORD old = 0;
  VirtualProtect(stubs, count * kStubBytes, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), stubs, count * kStubBytes);
  for (size_t k = 0; k < count; ++k) {
    uint8_t* at = entries[k];
    uint8_t jump[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};  // mov rax, stub ; jmp rax (rax is free at a call's entry)
    const uint64_t target = reinterpret_cast<uint64_t>(stubs + k * kStubBytes);
    std::memcpy(jump + 2, &target, 8);
    if (!VirtualProtect(at, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, jump, sizeof jump);
    VirtualProtect(at, sizeof jump, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof jump);
  }
  return true;
}

void install_constant_alignment(uint8_t* base, size_t size) {
  if (size < kComputeEntry + sizeof kEntry) return;  // not this title (the test fixture is small)
  if (!wanted()) return;
  uint8_t* const entries[2] = {base + kGraphicsEntry, base + kComputeEntry};
  if (!raise_ring_alignment(entries, 2)) {
    logf("constant ring: its allocation entries are not where build 1.0.2.1 has them; constant buffers stay on 16 bytes");
    return;
  }
  logf("constant ring: the title's constant buffers on %u bytes (AMERICAS_TITLE_CBV_ALIGN=0: its own 16)", kAlign);
}

}  // namespace am::rt

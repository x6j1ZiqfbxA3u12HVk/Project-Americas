#include "runtime/descriptor_marks.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"

namespace am::rt {
namespace {

constexpr uint32_t kSlotBytes = 32, kChunkSlots = 128;  // a chunk: 4 KiB of descriptors

// The marked heap: what the stubs read (their rip-relative operands), in the data page of each
// block of stubs. `bytes` 0: none (the stubs mark nothing).
struct StubData {
  uint64_t lo, bytes;
  uint8_t* slots;
  uint8_t* chunks;
};

// The marked heap as our own code reads it (published whole; never freed).
struct Marked {
  uint64_t lo = 0, bytes = 0;
  uint32_t count = 0;
  uint8_t* slots = nullptr;   // a byte a slot (rounded up to whole chunks)
  uint8_t* chunks = nullptr;  // a byte a chunk (rounded up to 8)
};

std::mutex g_lock;  // patches and the heap's registration
std::vector<StubData*> g_blocks;
std::atomic<const Marked*> g_marked{nullptr};
bool g_partial = false;            // some of the title's writers could not be patched: no heap is marked
const uint8_t* g_image = nullptr;  // the title's image, to name the writers found
size_t g_image_size = 0;

// The writers descriptor_writers_trap finds: each faulting instruction counted, in a fixed table (the
// fault handler must not allocate).
struct WriterCount {
  uint64_t rip, count;
};
SRWLOCK g_writers_lock = SRWLOCK_INIT;
WriterCount g_writers[64];    // every first write to a trapped page (marked or not)
WriterCount g_unmarked[64];   // of them, writes to slots the check then found written without a mark
uint64_t g_writers_more = 0;  // writes of instructions past the table's
// The faults since the last check, (instruction, address), for descriptor_writers_trap to name the
// writers of the slots found without a mark.
struct Fault {
  uint64_t rip, address;
};
constexpr size_t kFaults = 8192;
Fault g_faults[kFaults];
size_t g_fault_count = 0;  // (under g_writers_lock; past kFaults: the rest not kept)

void count_writer(WriterCount* table, uint64_t rip) {
  for (size_t k = 0; k < 64; ++k) {
    if (table[k].rip == rip || !table[k].rip) {
      table[k].rip = rip;
      ++table[k].count;
      return;
    }
  }
  ++g_writers_more;
}

LONG CALLBACK on_heap_write(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* e = info->ExceptionRecord;
  if (e->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->NumberParameters < 2 || e->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
  const Marked* m = g_marked.load(std::memory_order_acquire);
  const uint64_t at = e->ExceptionInformation[1];
  if (!m || !m->bytes || at - m->lo >= m->bytes) return EXCEPTION_CONTINUE_SEARCH;
  void* const page = reinterpret_cast<void*>(at & ~uint64_t{4095});
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(page, &mbi, sizeof mbi)) return EXCEPTION_CONTINUE_SEARCH;
  if (mbi.Protect == PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;  // another thread's write let it go: tried again
  if (mbi.Protect != PAGE_READONLY) return EXCEPTION_CONTINUE_SEARCH;
  DWORD old = 0;
  if (!VirtualProtect(page, 4096, PAGE_READWRITE, &old)) return EXCEPTION_CONTINUE_SEARCH;
  const uint64_t rip = info->ContextRecord->Rip;
  AcquireSRWLockExclusive(&g_writers_lock);
  count_writer(g_writers, rip);
  if (g_fault_count < kFaults) g_faults[g_fault_count++] = {rip, at};
  ReleaseSRWLockExclusive(&g_writers_lock);
  return EXCEPTION_CONTINUE_EXECUTION;
}

bool writers_wanted() {
  static const bool on = [] {
    char text[8] = {};
    return GetEnvironmentVariableA("AMERICAS_DESCRIPTOR_WRITERS", text, sizeof text) && text[0] == '1';
  }();
  return on;
}

// The six stores of build 1.0.2.1: each window from the `and` to the end of the store (image
// offsets), and where the store starts in it.
struct Site {
  uint32_t window;
  uint8_t length, store;
  uint8_t bytes[18];
};
constexpr Site kSites[6] = {
    // graphics (+0x4d9efd0), loop 1: and ecx, 7FE0h ; vmovups ymm0, [rax] ; vmovups [rcx+rsi], ymm0
    {0x4d9f04f, 15, 10, {0x81, 0xE1, 0xE0, 0x7F, 0x00, 0x00, 0xC5, 0xFC, 0x10, 0x00, 0xC5, 0xFC, 0x11, 0x04, 0x31}},
    // loop 2: the same
    {0x4d9f10d, 15, 10, {0x81, 0xE1, 0xE0, 0x7F, 0x00, 0x00, 0xC5, 0xFC, 0x10, 0x00, 0xC5, 0xFC, 0x11, 0x04, 0x31}},
    // loop 3: and r9d, 7FE0h ; vmovups ymm0, [r10] ; vmovups [r9+rsi], ymm0
    {0x4d9f19c, 18, 12, {0x41, 0x81, 0xE1, 0xE0, 0x7F, 0x00, 0x00, 0xC4, 0xC1, 0x7C, 0x10, 0x02, 0xC4, 0xC1, 0x7C, 0x11, 0x04, 0x31}},
    // compute (+0x4eec8e0), loop 1: and r9d, 7FE0h ; vmovups ymm0, [rax] ; vmovups [r9+r8], ymm0
    {0x4eec95d, 17, 11, {0x41, 0x81, 0xE1, 0xE0, 0x7F, 0x00, 0x00, 0xC5, 0xFC, 0x10, 0x00, 0xC4, 0x81, 0x7C, 0x11, 0x04, 0x01}},
    // loop 2: and edi, 7FE0h ; vmovups ymm0, [rsi] ; vmovups [rdi+r8], ymm0
    {0x4eeca08, 16, 10, {0x81, 0xE7, 0xE0, 0x7F, 0x00, 0x00, 0xC5, 0xFC, 0x10, 0x06, 0xC4, 0xA1, 0x7C, 0x11, 0x04, 0x07}},
    // loop 3: and r10d, 7FE0h ; vmovups ymm0, [rax] ; vmovups [r10+r8], ymm0
    {0x4eeca82, 17, 11, {0x41, 0x81, 0xE2, 0xE0, 0x7F, 0x00, 0x00, 0xC5, 0xFC, 0x10, 0x00, 0xC4, 0x81, 0x7C, 0x11, 0x04, 0x02}},
};

// The frame allocator's copy of a whole 128-byte table (build 1.0.2.1, image offsets): +0x4d9f200's
// four stores `vmovups [rbx+60h..rbx], ymm3..ymm0`, then `mov rcx, r15 ; mov rdx, rsi ; mov r8, rbx
// ; xor r9d, r9d`; the last two stores (+10, 9 bytes) are replaced, not the `mov rcx, r15` after
// them (+19), where the memcpy path for other sizes jumps back (+0x4d9f38b). Tables of other sizes
// it copies with the title's memcpy (+0x5f40560: the import thunk `jmp [VCRUNTIME140!memcpy]`),
// which descriptor_marks_import covers with its 19,525 other callers.
constexpr uint32_t kCopy128 = 0x4d9f25f, kCopy128Tail = 10;
constexpr uint8_t kCopy128Bytes[31] = {0xC5, 0xFC, 0x11, 0x5B, 0x60, 0xC5, 0xFC, 0x11, 0x53, 0x40, 0xC5, 0xFC, 0x11, 0x4B, 0x20, 0xC5,
                                       0xFC, 0x11, 0x03, 0x4C, 0x89, 0xF9, 0x48, 0x89, 0xF2, 0x49, 0x89, 0xD8, 0x45, 0x31, 0xC9};
constexpr uint8_t kTailStores[9] = {0xC5, 0xFC, 0x11, 0x4B, 0x20, 0xC5, 0xFC, 0x11, 0x03};  // vmovups [rbx+20h], ymm1 ; vmovups [rbx], ymm0

// A store `vmovups [base + index], ymm0` (VEX, no displacement, scale 1): its length and registers
// (0-15); false for any other instruction.
bool decode_store(const uint8_t* at, uint32_t* length, uint32_t* base, uint32_t* index) {
  uint32_t x = 0, b = 0, op = 0;
  if (at[0] == 0xC5) {  // two-byte VEX: R in bit 7 (inverted), no X or B
    if ((at[1] & 0x80) == 0 || (at[1] & 0x7F) != 0x7C) return false;  // ymm0, L=1, no vvvv, no prefix
    op = 2;
    *length = 5;
  } else if (at[0] == 0xC4) {  // three-byte VEX: R X B (inverted), map 1
    if ((at[1] & 0x80) == 0 || (at[1] & 0x1F) != 1 || at[2] != 0x7C) return false;
    x = (at[1] & 0x40) ? 0 : 1;
    b = (at[1] & 0x20) ? 0 : 1;
    op = 3;
    *length = 6;
  } else {
    return false;
  }
  const uint8_t modrm = at[op + 1], sib = at[op + 2];
  if (at[op] != 0x11 || modrm != 0x04 || (sib >> 6) != 0 || (sib & 7) == 5) return false;  // [base + index]
  *base = (sib & 7) | (b << 3);
  *index = ((sib >> 3) & 7) | (x << 3);
  return *index != 4;  // (no index)
}

// Memory for the stubs within a rel32 of every store.
uint8_t* alloc_near(uint64_t lowest_store, uint64_t highest_store, size_t bytes) {
  using Alloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
  static const auto alloc2 = reinterpret_cast<Alloc2>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
  if (!alloc2) return nullptr;
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  const uint64_t granularity = si.dwAllocationGranularity;
  constexpr uint64_t kReach = 0x7F000000;  // under 2 GiB, less room for the stubs themselves
  const uint64_t minimum = reinterpret_cast<uint64_t>(si.lpMinimumApplicationAddress);
  const uint64_t maximum = reinterpret_cast<uint64_t>(si.lpMaximumApplicationAddress);
  uint64_t low = highest_store > kReach ? highest_store - kReach : 0;
  low = std::max(low, minimum);
  low = (low + granularity - 1) / granularity * granularity;
  uint64_t high = std::min(lowest_store + kReach, maximum);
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

struct Emit {
  uint8_t* p;
  void bytes(std::initializer_list<uint8_t> list) {
    for (uint8_t v : list) *p++ = v;
  }
  // A rel32 to `target` as an instruction's last field.
  void rel32(const void* target) {
    const int64_t d = reinterpret_cast<int64_t>(target) - reinterpret_cast<int64_t>(p + 4);
    const int32_t v = static_cast<int32_t>(d);
    std::memcpy(p, &v, 4);
    p += 4;
  }
};

constexpr size_t kStubBytes = 128;

// The stub for the store at `store`: the store itself, then the slot's and chunk's marks when the
// address is in the marked heap, then back after the store. rax, rdx and the flags are kept on the
// stack.
size_t write_stub(uint8_t* stub, const uint8_t* store, uint32_t length, uint32_t base, uint32_t index, const StubData* data) {
  Emit e{stub};
  std::memcpy(e.p, store, length);
  e.p += length;
  e.bytes({0x9C, 0x50, 0x52});  // pushfq ; push rax ; push rdx
  e.bytes({static_cast<uint8_t>(0x48 | (index >= 8 ? 2 : 0) | (base >= 8 ? 1 : 0)), 0x8D, 0x04,
           static_cast<uint8_t>(((index & 7) << 3) | (base & 7))});  // lea rax, [base + index]
  e.bytes({0x48, 0x8B, 0x15});  // mov rdx, [lo]
  e.rel32(&data->lo);
  e.bytes({0x48, 0x29, 0xD0});  // sub rax, rdx
  e.bytes({0x48, 0x3B, 0x05});  // cmp rax, [bytes]
  e.rel32(&data->bytes);
  e.bytes({0x73, 0x1E});              // jae (to the pops)
  e.bytes({0x48, 0xC1, 0xE8, 0x05});  // shr rax, 5 (the slot)
  e.bytes({0x48, 0x8B, 0x15});        // mov rdx, [slots]
  e.rel32(&data->slots);
  e.bytes({0xC6, 0x04, 0x02, 0x01});  // mov byte [rdx + rax], 1
  e.bytes({0x48, 0xC1, 0xE8, 0x07});  // shr rax, 7 (the chunk)
  e.bytes({0x48, 0x8B, 0x15});        // mov rdx, [chunks]
  e.rel32(&data->chunks);
  e.bytes({0xC6, 0x04, 0x02, 0x01});  // mov byte [rdx + rax], 1
  e.bytes({0x5A, 0x58, 0x9D});        // pop rdx ; pop rax ; popfq
  e.bytes({0xE9});                    // jmp back
  e.rel32(store + length);
  return static_cast<size_t>(e.p - stub);
}

// The stub for a window of stores at `at` (`length` bytes, copied as they are: no rip-relative
// operand in them): the stores, then the slots of [reg, reg + bytes) that lie in the marked heap and
// their chunks marked (`bytes` 2-128; cut at the heap's end), then back after the window. rax, rcx,
// rdx and the flags are kept on the stack.
constexpr size_t kRangeStubBytes = 256;  // the stub's room (its window and 117 bytes)

size_t write_range_stub(uint8_t* stub, const uint8_t* at, uint32_t length, uint32_t reg, uint32_t bytes, const StubData* data) {
  Emit e{stub};
  std::memcpy(e.p, at, length);
  e.p += length;
  e.bytes({0x9C, 0x50, 0x52, 0x51});  // pushfq ; push rax ; push rdx ; push rcx
  e.bytes({static_cast<uint8_t>(0x48 | (reg >= 8 ? 4 : 0)), 0x89, static_cast<uint8_t>(0xC0 | ((reg & 7) << 3))});  // mov rax, reg
  e.bytes({0x48, 0x2B, 0x05});  // sub rax, [lo]
  e.rel32(&data->lo);
  e.bytes({0x48, 0x3B, 0x05});  // cmp rax, [bytes]
  e.rel32(&data->bytes);
  e.bytes({0x73, 0x00});  // jae out (below or past the heap; none marked)
  uint8_t* const out = e.p;
  e.bytes({0x48, 0x8D, 0x50, static_cast<uint8_t>(bytes - 1)});  // lea rdx, [rax + bytes - 1]
  e.bytes({0x48, 0x3B, 0x15});        // cmp rdx, [bytes]
  e.rel32(&data->bytes);
  e.bytes({0x72, 0x00});  // jb inside
  uint8_t* const inside = e.p;
  e.bytes({0x48, 0x8B, 0x15});  // mov rdx, [bytes] ; dec rdx (the heap's last byte)
  e.rel32(&data->bytes);
  e.bytes({0x48, 0xFF, 0xCA});
  inside[-1] = static_cast<uint8_t>(e.p - inside);
  e.bytes({0x48, 0xC1, 0xE8, 0x05});  // shr rax, 5 (the first slot)
  e.bytes({0x48, 0xC1, 0xEA, 0x05});  // shr rdx, 5 (the last)
  e.bytes({0x48, 0x89, 0xC1});        // mov rcx, rax ; shr rcx, 7 ; add rcx, [chunks] ; mov byte [rcx], 1
  e.bytes({0x48, 0xC1, 0xE9, 0x07});
  e.bytes({0x48, 0x03, 0x0D});
  e.rel32(&data->chunks);
  e.bytes({0xC6, 0x01, 0x01});
  e.bytes({0x48, 0x89, 0xD1});  // mov rcx, rdx ; the last slot's chunk the same way
  e.bytes({0x48, 0xC1, 0xE9, 0x07});
  e.bytes({0x48, 0x03, 0x0D});
  e.rel32(&data->chunks);
  e.bytes({0xC6, 0x01, 0x01});
  e.bytes({0x48, 0x8B, 0x0D});  // mov rcx, [slots]
  e.rel32(&data->slots);
  uint8_t* const loop = e.p;
  e.bytes({0xC6, 0x04, 0x01, 0x01});  // mov byte [rcx + rax], 1
  e.bytes({0x48, 0xFF, 0xC0});        // inc rax
  e.bytes({0x48, 0x39, 0xD0});        // cmp rax, rdx
  e.bytes({0x76, static_cast<uint8_t>(loop - (e.p + 2))});  // jbe loop
  out[-1] = static_cast<uint8_t>(e.p - out);
  e.bytes({0x59, 0x5A, 0x58, 0x9D});  // pop rcx ; pop rdx ; pop rax ; popfq
  e.bytes({0xE9});                    // jmp back
  e.rel32(at + length);
  return static_cast<size_t>(e.p - stub);
}

// The runtime's memcpy, memmove and memset as the title's imports were bound (the host's), and ours.
std::atomic<void*> g_runtime[3] = {};

void* runtime_copy(void* to, const void* from, size_t bytes) {
  using Copy = void* (*)(void*, const void*, size_t);
  void* const r = reinterpret_cast<Copy>(g_runtime[0].load(std::memory_order_relaxed))(to, from, bytes);
  descriptors_written(reinterpret_cast<uint64_t>(to), bytes);
  return r;
}

void* runtime_move(void* to, const void* from, size_t bytes) {
  using Copy = void* (*)(void*, const void*, size_t);
  void* const r = reinterpret_cast<Copy>(g_runtime[1].load(std::memory_order_relaxed))(to, from, bytes);
  descriptors_written(reinterpret_cast<uint64_t>(to), bytes);
  return r;
}

void* runtime_fill(void* to, int value, size_t bytes) {
  using Fill = void* (*)(void*, int, size_t);
  void* const r = reinterpret_cast<Fill>(g_runtime[2].load(std::memory_order_relaxed))(to, value, bytes);
  descriptors_written(reinterpret_cast<uint64_t>(to), bytes);
  return r;
}

bool wanted() {
  char text[8] = {};
  if (GetEnvironmentVariableA("AMERICAS_DESCRIPTOR_MARKS", text, sizeof text)) return text[0] != '0';
  return d3d12x::lifted_mode();
}

}  // namespace

bool patch_descriptor_stores(uint8_t* const* stores, size_t count) {
  if (!count || count * kStubBytes > 4096) return false;
  std::vector<uint32_t> length(count), base(count), index(count);
  uint64_t lowest = UINT64_MAX, highest = 0;
  for (size_t k = 0; k < count; ++k) {
    if (!decode_store(stores[k], &length[k], &base[k], &index[k])) return false;
    lowest = std::min(lowest, reinterpret_cast<uint64_t>(stores[k]));
    highest = std::max(highest, reinterpret_cast<uint64_t>(stores[k]) + length[k]);
  }
  std::lock_guard g(g_lock);
  uint8_t* block = alloc_near(lowest, highest, 8192);  // the stubs, then their data
  if (!block) return false;
  auto* data = reinterpret_cast<StubData*>(block + 4096);
  if (const Marked* m = g_marked.load(std::memory_order_acquire)) *data = {m->lo, m->bytes, m->slots, m->chunks};
  for (size_t k = 0; k < count; ++k) {
    if (write_stub(block + k * kStubBytes, stores[k], length[k], base[k], index[k], data) > kStubBytes) return false;
  }
  DWORD old = 0;
  VirtualProtect(block, 4096, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), block, 4096);
  for (size_t k = 0; k < count; ++k) {
    uint8_t* at = stores[k];
    uint8_t jump[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};  // jmp stub, then nops to the store's end (never run)
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<int64_t>(block + k * kStubBytes) - reinterpret_cast<int64_t>(at + 5));
    std::memcpy(jump + 1, &rel, 4);
    if (!VirtualProtect(at, length[k], PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, jump, length[k]);
    VirtualProtect(at, length[k], old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, length[k]);
  }
  g_blocks.push_back(data);
  return true;
}

bool patch_descriptor_copies(uint8_t* copy128) {
  if (!copy128 || std::memcmp(copy128, kTailStores, sizeof kTailStores) != 0) return false;
  const uint64_t at = reinterpret_cast<uint64_t>(copy128);
  std::lock_guard g(g_lock);
  uint8_t* block = alloc_near(at, at + sizeof kTailStores, 8192);  // the stub, then its data
  if (!block) return false;
  auto* data = reinterpret_cast<StubData*>(block + 4096);
  if (const Marked* m = g_marked.load(std::memory_order_acquire)) *data = {m->lo, m->bytes, m->slots, m->chunks};
  if (write_range_stub(block, copy128, sizeof kTailStores, 3, 128, data) > kRangeStubBytes) return false;  // [rbx, rbx + 128)
  DWORD old = 0;
  VirtualProtect(block, 4096, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), block, 4096);
  uint8_t jump[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};  // jmp stub, then nops to the stores' end (never run)
  const int32_t to_stub = static_cast<int32_t>(reinterpret_cast<int64_t>(block) - reinterpret_cast<int64_t>(copy128 + 5));
  std::memcpy(jump + 1, &to_stub, 4);
  if (!VirtualProtect(copy128, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) return false;
  std::memcpy(copy128, jump, sizeof jump);
  VirtualProtect(copy128, sizeof jump, old, &old);
  FlushInstructionCache(GetCurrentProcess(), copy128, sizeof jump);
  g_blocks.push_back(data);
  return true;
}

void install_descriptor_marks(uint8_t* base, size_t size) {
  if (size < kSites[5].window + kSites[5].length) return;  // not this title (the test fixture is small)
  g_image = base;
  g_image_size = size;
  if (!wanted()) return;
  uint8_t* stores[6] = {};
  for (size_t k = 0; k < 6; ++k) {
    const Site& s = kSites[k];
    if (std::memcmp(base + s.window, s.bytes, s.length) != 0) {
      logf("descriptor marks: the table fillers' store at +0x%x is not what build 1.0.2.1 has there; the heap is compared at each submission",
           s.window + s.store);
      return;
    }
    stores[k] = base + s.window + s.store;
  }
  // Every writer checked before any is changed: the marks are of use only when none is missed.
  if (std::memcmp(base + kCopy128, kCopy128Bytes, sizeof kCopy128Bytes) != 0) {
    logf("descriptor marks: the frame allocator's 128-byte table copy is not what build 1.0.2.1 has; the heap is compared at each submission");
    return;
  }
  if (!patch_descriptor_stores(stores, 6)) {
    logf("descriptor marks: the table fillers' stores could not be patched; the heap is compared at each submission");
    return;
  }
  if (!patch_descriptor_copies(base + kCopy128 + kCopy128Tail)) {
    std::lock_guard g(g_lock);
    g_partial = true;
    logf("descriptor marks: the frame allocator's 128-byte table copy could not be patched; the heap is compared at each submission");
    return;
  }
  logf("descriptor marks: the title's six table-filling stores, the frame allocator's 128-byte table copy, the runtime's memcpy, memmove and "
       "memset, and the device's view and copy calls (the title's inlined ones among them) mark the slots they write "
       "(AMERICAS_DESCRIPTOR_MARKS=0: compared instead)");
}

void* descriptor_marks_import(std::string_view dll, std::string_view name, void* address) {
  constexpr std::string_view kRuntime = "vcruntime140.dll";
  if (!address || dll.size() != kRuntime.size()) return address;
  for (size_t k = 0; k < dll.size(); ++k) {
    const char c = dll[k] >= 'A' && dll[k] <= 'Z' ? static_cast<char>(dll[k] - 'A' + 'a') : dll[k];
    if (c != kRuntime[k]) return address;
  }
  const int which = name == "memcpy" ? 0 : name == "memmove" ? 1 : name == "memset" ? 2 : -1;
  if (which < 0 || !wanted()) return address;
  void* const ours[3] = {reinterpret_cast<void*>(&runtime_copy), reinterpret_cast<void*>(&runtime_move), reinterpret_cast<void*>(&runtime_fill)};
  if (address == ours[which]) return address;
  void* expected = nullptr;
  if (!g_runtime[which].compare_exchange_strong(expected, address) && expected != address) return address;  // bound to another already
  return ours[which];
}

bool descriptor_marks_on() {
  std::lock_guard g(g_lock);
  return !g_blocks.empty() && !g_partial;
}

bool descriptor_marks_heap(uint64_t address, uint32_t count) {
  std::lock_guard g(g_lock);
  if (g_blocks.empty() || g_partial || !count) return false;
  if (const Marked* m = g_marked.load(std::memory_order_acquire); m && m->bytes) return false;  // one heap at a time
  const uint32_t chunks = (count + kChunkSlots - 1) / kChunkSlots;
  auto* m = new Marked;  // never freed: our writers may hold it
  m->lo = address;
  m->count = count;
  m->bytes = uint64_t{count} * kSlotBytes;
  m->slots = static_cast<uint8_t*>(VirtualAlloc(nullptr, size_t{chunks} * kChunkSlots, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  m->chunks = static_cast<uint8_t*>(VirtualAlloc(nullptr, (size_t{chunks} + 7) & ~size_t{7}, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!m->slots || !m->chunks) {
    delete m;
    return false;
  }
  for (StubData* d : g_blocks) {
    d->slots = m->slots;
    d->chunks = m->chunks;
    d->lo = m->lo;
    std::atomic_ref<uint64_t>(d->bytes).store(m->bytes, std::memory_order_release);  // last: the stubs mark from here
  }
  g_marked.store(m, std::memory_order_release);
  logf("descriptor marks: the heap of %u descriptors at 0x%llx marked as written", count, static_cast<unsigned long long>(address));
  return true;
}

void descriptor_marks_heap_gone(uint64_t address) {
  std::lock_guard g(g_lock);
  const Marked* m = g_marked.load(std::memory_order_acquire);
  if (!m || m->lo != address) return;
  for (StubData* d : g_blocks) std::atomic_ref<uint64_t>(d->bytes).store(0, std::memory_order_release);
  auto* none = new Marked;  // (the maps stay: a store may be marking them now)
  g_marked.store(none, std::memory_order_release);
}

void descriptors_written(uint64_t address, uint64_t bytes) {
  const Marked* m = g_marked.load(std::memory_order_acquire);
  if (!m || !m->bytes || !bytes) return;
  const uint64_t from = address - m->lo;  // wraps below the heap
  if (from >= m->bytes) return;
  const uint64_t to = std::min(m->bytes, from + bytes);
  for (uint64_t at = from / kSlotBytes; at * kSlotBytes < to; ++at) {
    std::atomic_ref<uint8_t>(m->slots[at]).store(1, std::memory_order_release);
    std::atomic_ref<uint8_t>(m->chunks[at / kChunkSlots]).store(1, std::memory_order_release);
  }
}

void descriptor_writers_found(const uint64_t* addresses, size_t count, uint32_t size) {
  if (!writers_wanted() || !count) return;
  AcquireSRWLockExclusive(&g_writers_lock);
  // The faults (sorted by address) against the slots found: a fault in a slot found names its writer.
  std::sort(g_faults, g_faults + g_fault_count, [](const Fault& a, const Fault& b) { return a.address < b.address; });
  for (size_t k = 0; k < count; ++k) {
    const Fault* f = std::lower_bound(g_faults, g_faults + g_fault_count, addresses[k], [](const Fault& a, uint64_t v) { return a.address < v; });
    if (f != g_faults + g_fault_count && f->address < addresses[k] + size) count_writer(g_unmarked, f->rip);
  }
  g_fault_count = 0;
  ReleaseSRWLockExclusive(&g_writers_lock);
}

void descriptor_writers_trap(uint64_t address) {
  if (!writers_wanted()) return;
  static std::once_flag once;
  std::call_once(once, [] { AddVectoredExceptionHandler(1, &on_heap_write); });
  const Marked* m = g_marked.load(std::memory_order_acquire);
  if (!m || !m->bytes || address - m->lo >= m->bytes) return;
  DWORD old = 0;
  VirtualProtect(reinterpret_cast<void*>(address & ~uint64_t{4095}), 4096, PAGE_READONLY, &old);
}

void descriptor_writers_report() {
  if (!writers_wanted()) return;
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(10)) return;
  last = now;
  WriterCount all[64], unmarked[64];
  uint64_t more = 0;
  AcquireSRWLockShared(&g_writers_lock);
  std::memcpy(all, g_writers, sizeof all);
  std::memcpy(unmarked, g_unmarked, sizeof unmarked);
  more = g_writers_more;
  ReleaseSRWLockShared(&g_writers_lock);
  std::vector<std::pair<uint64_t, uint64_t>> stubs;  // our blocks of stubs: [code, data)
  {
    std::lock_guard g(g_lock);
    for (const StubData* d : g_blocks) stubs.emplace_back(reinterpret_cast<uint64_t>(d) - 4096, reinterpret_cast<uint64_t>(d));
  }
  const auto name_all = [&](WriterCount* seen) {
  std::sort(seen, seen + 64, [](const WriterCount& a, const WriterCount& b) { return a.count > b.count; });
  std::string line;
  for (size_t n = 0; n < 64; ++n) {
    const WriterCount& w = seen[n];
    if (!w.count) break;
    char text[96];
    const uint64_t image = reinterpret_cast<uint64_t>(g_image);
    bool stub = false;
    for (const auto& [from, to] : stubs) stub = stub || (w.rip >= from && w.rip < to);
    if (g_image && w.rip - image < g_image_size) {
      std::snprintf(text, sizeof text, "game+0x%llx %llu; ", static_cast<unsigned long long>(w.rip - image), static_cast<unsigned long long>(w.count));
    } else if (stub) {
      std::snprintf(text, sizeof text, "a marking stub %llu; ", static_cast<unsigned long long>(w.count));
    } else {
      HMODULE module = nullptr;
      char name[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(w.rip), &module)) {
        GetModuleFileNameA(module, name, sizeof name);
      }
      const char* base = std::strrchr(name, '\\');
      if (module && name[0] == '?') {  // an image of the title's (mapped by us: no file name)
        std::snprintf(text, sizeof text, "the image at 0x%llx +0x%llx %llu; ", static_cast<unsigned long long>(reinterpret_cast<uint64_t>(module)),
                      static_cast<unsigned long long>(w.rip - reinterpret_cast<uint64_t>(module)), static_cast<unsigned long long>(w.count));
      } else {
        std::snprintf(text, sizeof text, "%s+0x%llx %llu; ", base ? base + 1 : name,
                      static_cast<unsigned long long>(w.rip - reinterpret_cast<uint64_t>(module)), static_cast<unsigned long long>(w.count));
      }
    }
    line += text;
  }
  return line;
  };
  const std::string found = name_all(unmarked), first = name_all(all);
  if (!found.empty()) logf("descriptor writers of slots found without a mark: %s", found.c_str());
  if (!first.empty()) logf("descriptor writers (first writes to the pages of those slots, marked or not): %s%s", first.c_str(),
                           more ? (" others " + std::to_string(more)).c_str() : "");
}

bool take_marked_slots(uint64_t address, std::vector<uint32_t>& out) {
  const Marked* m = g_marked.load(std::memory_order_acquire);
  if (!m || !m->bytes || m->lo != address) return false;
  const uint32_t chunks = (m->count + kChunkSlots - 1) / kChunkSlots;
  for (uint32_t w = 0; w < chunks; w += 8) {
    uint64_t word = 0;
    std::memcpy(&word, m->chunks + w, 8);  // a look; each chunk taken below
    if (!word) continue;
    for (uint32_t c = w; c < w + 8 && c < chunks; ++c) {
      if (!std::atomic_ref<uint8_t>(m->chunks[c]).exchange(0, std::memory_order_acq_rel)) continue;
      // The chunk's mark taken first: a slot marked after this look marks its chunk again.
      const uint32_t first = c * kChunkSlots, end = std::min(m->count, first + kChunkSlots);
      for (uint32_t i = first; i < end; i += 8) {
        uint64_t slots = 0;
        std::memcpy(&slots, m->slots + i, 8);
        if (!slots) continue;
        for (uint32_t j = i; j < i + 8 && j < end; ++j) {
          if (std::atomic_ref<uint8_t>(m->slots[j]).exchange(0, std::memory_order_acq_rel)) out.push_back(j);
        }
      }
    }
  }
  return true;
}

}  // namespace am::rt

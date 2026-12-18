// Title memory: the console's allocation flags, physical pages mapped at several addresses, and
// the default XMemAlloc allocator. The request shapes are the game's own (docs/PLAN.md, M2.1).

#include <windows.h>

#include <atomic>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "runtime/console.h"
#include "runtime/memory/console_flags.h"
#include "runtime/memory/default_alloc.h"
#include "runtime/memory/title_memory.h"
#include "runtime/memory/write_watch.h"
#include "test.h"

namespace {

using namespace am::rt;
using namespace am::rt::mem;

constexpr uint64_t kKiB = 1024, kMiB = 1024 * kKiB, kGiB = 1024 * kMiB;

ConsoleRequest request(uint64_t address, uint64_t size, uint32_t type, uint64_t flags, uint32_t protect) {
  ConsoleRequest r;
  r.address = address;
  r.size = size;
  r.type = type;
  r.xmem_flags = flags;
  r.protect = protect;
  return r;
}

uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
uint8_t* at(void* p, uint64_t offset) { return static_cast<uint8_t*>(p) + offset; }

DWORD state(const void* p) {
  MEMORY_BASIC_INFORMATION mbi{};
  VirtualQuery(p, &mbi, sizeof mbi);
  return mbi.State;
}

}  // namespace

TEST_CASE(memory_translate_physical_reservation) {
  // The game's CPU and GPU ranges: 64 KiB pages, reserved, physical pages mapped later.
  const HostRequest cpu = translate(request(0, 24 * kGiB, 0x20402000, 0x21, PAGE_READWRITE));
  CHECK(cpu.action == Action::Host);
  CHECK(cpu.physical_reservation);
  CHECK(cpu.page_size == kPage64K);
  CHECK(cpu.type == (MEM_RESERVE | MEM_RESERVE_PLACEHOLDER));
  CHECK(cpu.protect == PAGE_NOACCESS);
  CHECK(cpu.cpu_protect == PAGE_READWRITE);
  CHECK(cpu.lowest == kTitleLowest && cpu.highest == kTitleHighest);
  const HostRequest gpu = translate(request(0, 24 * kGiB, 0x20402000, 3, 0x801));
  CHECK(gpu.cpu_protect == PAGE_NOACCESS);
  CHECK(gpu.gpu_access == 0x800);
}

TEST_CASE(memory_translate_large_pages_and_gpu_bits) {
  const HostRequest h = translate(request(0, 3 * kMiB, 0x20003000, 0x283, 0x22004));
  CHECK(h.action == Action::Host && !h.physical_reservation);
  CHECK(h.page_size == kPage2M && h.size == 4 * kMiB && h.alignment == kPage2M);
  CHECK(h.type == (MEM_RESERVE | MEM_COMMIT));
  CHECK(h.protect == PAGE_READWRITE);
  CHECK(h.gpu_access == 0x22000);
  // Write-combined and uncached CPU access is dropped: our layer reads that memory on the CPU.
  const HostRequest wc = translate(request(0, 64 * kKiB, 0x20401000, 0x283, 0x42404));
  CHECK(wc.type == (MEM_RESERVE | MEM_COMMIT) && wc.page_size == kPage64K);
  CHECK(wc.protect == PAGE_READWRITE && wc.dropped_protect == PAGE_WRITECOMBINE && wc.gpu_access == 0x42000);
  CHECK(host_protection(0x2000) == PAGE_NOACCESS);
  CHECK(host_protection(PAGE_READONLY | 0x1000) == PAGE_READONLY);
}

TEST_CASE(memory_translate_title_placeholders) {
  // The game's own placeholder, below 4 GiB, and a piece of it turned into a physical-page
  // reservation.
  const HostRequest p = translate(request(0, 8 * kMiB, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 7, PAGE_NOACCESS));
  CHECK(p.action == Action::Host && !p.physical_reservation);
  CHECK(p.type == (MEM_RESERVE | MEM_RESERVE_PLACEHOLDER));
  CHECK(p.lowest == kLow32Lowest && p.highest == kLow32Highest);
  const HostRequest piece = translate(request(0x10000000, kMiB, 0x20406000, 0x27, 0x8404));
  CHECK(piece.action == Action::KeepPlaceholder && piece.physical_reservation);
  CHECK(piece.cpu_protect == PAGE_READWRITE && piece.gpu_access == 0x8000);
  CHECK(translate(request(0, kMiB, 0x20406000, 0x27, 0x8404)).action == Action::Refuse);
  CHECK(translate(request(0, 0, MEM_RESERVE, 0, PAGE_READWRITE)).action == Action::Refuse);
  CHECK(translate(request(0, kMiB, MEM_RESERVE, 0x1021, PAGE_READWRITE)).unknown_flags == 0x1000);
}

TEST_CASE(memory_physical_pages_alias_and_unmap) {
  TitleMemory memory({16 * kPage64K, 0});
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  void* b = memory.allocate(request(0, kMiB, 0x20402000, 0x23, 0x2004));
  CHECK(a && b && addr(a) >= kTitleLowest && addr(b) <= kTitleHighest);
  CHECK(state(a) == MEM_RESERVE);
  CHECK(memory.xmem_flags(a) == 0x21);

  uint64_t pages[4] = {};
  CHECK(memory.allocate_pages(0x380, 4, pages));
  for (uint64_t p : pages) CHECK(p && p % 16 == 0 && (p >> 4) < (uint64_t{1} << 21));
  CHECK(pages[0] != pages[1] && pages[1] != pages[2] && pages[2] != pages[3]);

  CHECK(memory.map_pages(a, 4, pages) == a);
  CHECK(state(a) == MEM_RESERVE);  // mapped, committed on first touch
  *at(a, 0) = 1;
  std::memset(at(a, 2 * kPage64K), 0x5A, kPage64K);
  CHECK(state(a) == MEM_COMMIT && state(at(a, 2 * kPage64K)) == MEM_COMMIT && state(at(a, kPage64K)) == MEM_RESERVE);
  // The same physical page at a second address shows the same bytes.
  CHECK(memory.map_pages(b, 1, pages + 2) == b);
  CHECK(*at(b, 0) == 0x5A && *at(b, kPage64K - 1) == 0x5A);
  *at(b, 100) = 0x11;
  CHECK(*at(a, 2 * kPage64K + 100) == 0x11);

  // Unmapping the second page leaves the first and third mapped.
  CHECK(memory.map_pages(at(a, kPage64K), 1, nullptr) == at(a, kPage64K));
  CHECK(state(at(a, kPage64K)) == MEM_RESERVE);
  CHECK(state(a) == MEM_COMMIT && *at(a, 2 * kPage64K + 100) == 0x11);
  // Scatter mapping puts the fourth page there; page 0 unmaps.
  void* where[2] = {at(a, kPage64K), at(a, 3 * kPage64K)};
  const uint64_t scatter[2] = {pages[3], 0};
  CHECK(memory.map_pages_scatter(where, 2, scatter));
  CHECK(*at(a, kPage64K) == 0);  // a page never touched reads as zero
  CHECK(state(at(a, kPage64K)) == MEM_COMMIT && state(at(a, 3 * kPage64K)) == MEM_RESERVE);

  uint64_t too_many[16] = {};
  CHECK(!memory.allocate_pages(0x380, 13, too_many));
  const uint64_t unknown = 0x7770;
  CHECK(memory.map_pages(b, 1, &unknown) == nullptr);
  CHECK(memory.stats().physical_allocated == 4 * kPage64K && memory.stats().views >= 3);

  // Releasing a reservation takes its views with it, whatever pieces the placeholder became.
  CHECK(memory.free(a, 0, MEM_RELEASE));
  CHECK(state(a) == MEM_FREE && state(at(a, kMiB - kPage64K)) == MEM_FREE);
  CHECK(memory.free(b, kMiB, MEM_RELEASE));  // the console accepts the reservation's size
  CHECK(state(b) == MEM_FREE);
  CHECK(memory.free_pages(4, pages));
  CHECK(memory.stats().physical_allocated == 0 && memory.stats().views == 0);
}

TEST_CASE(memory_title_placeholder_pieces) {
  TitleMemory memory({16 * kPage64K, 0});
  void* p = memory.allocate(request(0, kMiB, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 7, PAGE_NOACCESS));
  CHECK(p && addr(p) < (uint64_t{1} << 32));
  // The title splits a piece off and makes it a physical-page reservation for GPU code.
  CHECK(memory.free(p, 256 * kKiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
  CHECK(memory.allocate(request(addr(p), 256 * kKiB, 0x20406000, 0x27, 0x8404)) == p);
  CHECK(memory.xmem_flags(p) == 0x27 && memory.xmem_flags(at(p, 256 * kKiB)) == 7);
  uint64_t pages[2] = {};
  CHECK(memory.allocate_pages(0x280, 2, pages));
  CHECK(memory.map_pages(p, 2, pages) == p);
  *at(p, kPage64K + 1) = 0x42;
  CHECK(*at(p, kPage64K + 1) == 0x42);
  CHECK(memory.free(p, 0, MEM_RELEASE));
  CHECK(state(p) == MEM_FREE && state(at(p, 256 * kKiB)) == MEM_RESERVE);
  CHECK(memory.free(at(p, 256 * kKiB), 0, MEM_RELEASE));
  CHECK(state(at(p, 256 * kKiB)) == MEM_FREE);
}

TEST_CASE(memory_large_pages_low_memory_and_release_size) {
  TitleMemory memory({0, 0});
  void* big = memory.allocate(request(0, 100 * kKiB, 0x20003000, 0x283, 0x2004));
  CHECK(big && addr(big) % kPage2M == 0 && addr(big) >= kTitleLowest && addr(big) < kTitleHighest);
  std::memset(big, 1, 2 * kMiB);  // whole 2 MiB pages
  CHECK(memory.free(big, 2 * kMiB, MEM_RELEASE));
  CHECK(state(big) == MEM_FREE);
  void* low = memory.allocate(request(0, 64 * kKiB, MEM_RESERVE | MEM_COMMIT, 7, PAGE_READWRITE));
  CHECK(low && addr(low) < (uint64_t{1} << 32));
  CHECK(memory.free(low, 0, MEM_RELEASE));
  // No pool configured: no physical pages.
  uint64_t page = 0;
  CHECK(!memory.allocate_pages(0, 1, &page));
}

// A touch the fault handler declines stays a fault.
bool touch_faults(volatile uint8_t* p) {
  __try {
    *p = 1;
    return false;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    return true;
  }
}

TEST_CASE(memory_commit_cap_refuses_cleanly) {
  TitleMemory memory({4 * kPage64K, 1});  // a cap no commit fits under
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t page = 0;
  CHECK(a && memory.allocate_pages(0, 1, &page));
  CHECK(memory.map_pages(a, 1, &page) == a);  // mapping costs nothing
  CHECK(!memory.commit_range(a, 16));
  CHECK(GetLastError() == ERROR_COMMITMENT_LIMIT);
  CHECK(touch_faults(at(a, 8)));
  CHECK(state(a) == MEM_RESERVE);
  CHECK(memory.free(a, 0, MEM_RELEASE));
}

TEST_CASE(memory_physical_pages_commit_on_first_touch) {
  TitleMemory memory({8 * kPage64K, 0});
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  void* b = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t pages[3] = {};
  CHECK(a && b && memory.allocate_pages(0x380, 3, pages));  // flag 0x100: the pool committed on touch
  CHECK(memory.map_pages(a, 3, pages) == a);
  CHECK(memory.in_physical_view(at(a, 2 * kPage64K + 5)) && !memory.in_physical_view(at(a, 3 * kPage64K)));
  const uint64_t base_commit = memory.stats().physical_committed;  // the GPU pool's, committed up front

  // A write commits its page only.
  *at(a, kPage64K + 7) = 0x33;
  CHECK(memory.stats().physical_committed == base_commit + kPage64K);
  // A page touched through one view is committed in every view of it, at once.
  CHECK(memory.map_pages(b, 1, pages + 1) == b);
  CHECK(state(b) == MEM_COMMIT && *at(b, 7) == 0x33);

  // What the kernel will touch is committed up front: here pages 0 and 2, not 1 again.
  CHECK(memory.commit_range(at(a, kPage64K - 1), kPage64K + 2));
  CHECK(state(a) == MEM_COMMIT && state(at(a, 2 * kPage64K)) == MEM_COMMIT);
  CHECK(memory.stats().physical_committed == base_commit + 3 * kPage64K);
  CHECK(memory.commit_range(at(a, 5 * kPage64K), 100));  // outside every view: nothing to do

  CHECK(memory.free(a, 0, MEM_RELEASE) && memory.free(b, 0, MEM_RELEASE));
  CHECK(memory.free_pages(3, pages));
}

TEST_CASE(memory_default_allocator) {
  TitleMemory memory({0, 0});
  DefaultAllocator allocator(memory);
  // Alignment field (bits 24-28): 0 and 4 give 16 bytes, 12 gives 4 KiB, 16 gives 64 KiB.
  const uint64_t fields[] = {0, 4, 12, 16};
  const uint64_t alignments[] = {16, 16, 4096, 65536};
  for (int i = 0; i < 4; ++i) {
    const uint64_t attributes = fields[i] << 24 | uint64_t{1} << 29;
    void* p = allocator.allocate(100, attributes);
    CHECK(p && addr(p) % alignments[i] == 0 && addr(p) < kTitleHighest);
    std::memset(p, 0xAB, 100);
    allocator.free(p, attributes);
  }
  void* first = allocator.allocate(40, 0);
  allocator.free(first, 0);
  CHECK(allocator.allocate(40, 0) == first);  // the block is reused
  void* large = allocator.allocate(300 * kKiB, 0);
  CHECK(large && memory.is_allocation(large));
  std::memset(large, 1, 300 * kKiB);
  allocator.free(large, 0);
  CHECK(state(large) == MEM_FREE);
  CHECK(xalloc_alignment(0x1Full << 24) == (uint64_t{1} << 31));
}

TEST_CASE(console_profile_choice) {
  Console c = Console::SeriesX;
  CHECK(choose_console("auto", 16 * kGiB, &c) && c == Console::SeriesS);
  CHECK(choose_console("auto", 24 * kGiB - 300 * kMiB, &c) && c == Console::SeriesX);
  CHECK(choose_console("series_s", 64 * kGiB, &c) && c == Console::SeriesS);
  CHECK(choose_console("series_x", 8 * kGiB, &c) && c == Console::SeriesX);
  CHECK(!choose_console("series_z", 8 * kGiB, &c));
  CHECK(profile_of(Console::SeriesX).title_memory == 13 * kGiB + 512 * kMiB);
}

// Pages without flag 0x100 come from the pool committed up front, which the GPU opens in place:
// mapped, they are there at once, and the listener hears where each view's pages sit.
namespace {
uint64_t g_heard_address = 0, g_heard_pages = 0;
int64_t g_heard_pool_page = -2;
bool g_heard_gpu_view = false;
void hear(uint64_t address, uint64_t pages, int64_t pool_page, bool gpu_view) {
  g_heard_address = address;
  g_heard_pages = pages;
  g_heard_pool_page = pool_page;
  g_heard_gpu_view = gpu_view;
}
}  // namespace

TEST_CASE(memory_gpu_pool_pages_are_committed_and_reported) {
  TitleMemory memory({16 * kPage64K, 0});
  memory.set_view_listener(&hear);
  void* a = memory.allocate(request(0, 2 * kPage64K, 0x20402000, 0x21, PAGE_READWRITE));  // its own size
  uint64_t pages[2] = {};
  CHECK(a && memory.allocate_pages(0x280, 2, pages));
  CHECK(memory.gpu_pool_section() != nullptr && memory.gpu_pool_pages() == 8);
  CHECK(memory.map_pages(a, 2, pages) == a);
  CHECK(state(a) == MEM_COMMIT);  // no fault needed
  CHECK(g_heard_address == addr(a) && g_heard_pages == 2 && g_heard_pool_page >= 0);
  *at(a, kPage64K + 3) = 0x77;
  CHECK(*at(a, kPage64K + 3) == 0x77);
  CHECK(memory.map_pages(a, 2, nullptr) == a);
  CHECK(g_heard_pool_page == -1);  // unmapped
  // The streaming kind (0x100) still commits on touch.
  uint64_t lazy = 0;
  CHECK(memory.allocate_pages(0x380, 1, &lazy) && memory.map_pages(a, 1, &lazy) == a);
  // Reported as a lazy pool page (-2 - its index): the GPU side opens a window over its chunk.
  CHECK(state(a) == MEM_RESERVE && g_heard_pool_page <= -2);
  memory.set_view_listener(nullptr);
  CHECK(memory.free(a, 0, MEM_RELEASE));
}

// An allocation of the committed pool first mapped into a reservation larger than itself (the
// game's 297 MiB GPU page heap in 1.8 GiB, mapped a page a call anywhere) is shown to the GPU
// through the mirror: lazy-pool codes with GPU entries wherever it is mapped, committed on touch,
// the same bytes at every address that maps a page.
TEST_CASE(memory_gpu_pool_pages_in_a_larger_reservation_are_mirrored) {
  TitleMemory memory({16 * kPage64K, 0});
  memory.set_view_listener(&hear);
  void* a = memory.allocate(request(0, 8 * kPage64K, 0x20402000, 0x23, PAGE_READWRITE));
  uint64_t pages[2] = {};
  CHECK(a && memory.allocate_pages(0x280, 2, pages));
  CHECK(memory.map_pages(at(a, 5 * kPage64K), 1, pages + 1) == at(a, 5 * kPage64K));
  CHECK(g_heard_pool_page <= -2 && g_heard_gpu_view && g_heard_pages == 1);
  CHECK(state(at(a, 5 * kPage64K)) == MEM_RESERVE);  // committed on touch, as the lazy pool's
  *at(a, 5 * kPage64K + 9) = 0x3c;
  CHECK(memory.map_pages(a, 1, pages) == a);
  CHECK(g_heard_pool_page <= -2 && g_heard_gpu_view);
  int64_t codes[6] = {};
  memory.gpu_pages_at(addr(a), 6, codes);
  CHECK(codes[0] <= -2 && codes[5] <= -2 && codes[0] != codes[5] && codes[1] == -1);
  // The same page mapped again elsewhere shows the same bytes and the same code.
  void* b = memory.allocate(request(0, kPage64K, 0x20402000, 0x21, PAGE_READWRITE));
  CHECK(b && memory.map_pages(b, 1, pages + 1) == b && *at(b, 9) == 0x3c && g_heard_pool_page == codes[5]);
  memory.set_view_listener(nullptr);
  CHECK(memory.free(b, 0, MEM_RELEASE));
  CHECK(memory.free(a, 0, MEM_RELEASE));
}

// An allocation mapped in parts and out of its order (the game's 185 MiB of a descriptor heap and
// an indirect buffer) still lies in one run of the committed pool, in the order of the title's
// addresses (the GPU reaches it through the pool window only so), and each page keeps its bytes.
TEST_CASE(memory_gpu_pool_pages_follow_the_title_order) {
  TitleMemory memory({16 * kPage64K, 0});
  void* a = memory.allocate(request(0, 4 * kPage64K, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t pages[4] = {};
  CHECK(a && memory.allocate_pages(0x280, 4, pages));
  CHECK(memory.map_pages(at(a, kPage64K), 3, pages) == at(a, kPage64K));
  CHECK(memory.map_pages(a, 1, pages + 3) == a);
  int64_t codes[4] = {};
  memory.gpu_pages_at(addr(a), 4, codes);
  CHECK(codes[0] >= 0 && codes[1] == codes[0] + 1 && codes[2] == codes[0] + 2 && codes[3] == codes[0] + 3);
  *at(a, 2 * kPage64K + 5) = 0x5a;  // pages[1]
  void* b = memory.allocate(request(0, kPage64K, 0x20402000, 0x21, PAGE_READWRITE));
  CHECK(b && memory.map_pages(b, 1, pages + 1) == b && *at(b, 5) == 0x5a);
  CHECK(memory.free(b, 0, MEM_RELEASE));
  CHECK(memory.free(a, 0, MEM_RELEASE));
}

// The game's own shape (run 22): its 185 MiB reservation is a placeholder it splits into pieces,
// each made a physical-page reservation of its own, and the allocation's pages go in rotated
// (the first ones after the descriptor heap's piece, the last ones into it).
TEST_CASE(memory_gpu_pool_pages_follow_the_title_order_across_pieces) {
  TitleMemory memory({16 * kPage64K, 0});
  void* p = memory.allocate(request(0, 4 * kPage64K, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 7, PAGE_NOACCESS));
  CHECK(p != nullptr);
  if (!p) return;
  CHECK(memory.free(p, kPage64K, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
  CHECK(memory.allocate(request(addr(p), kPage64K, 0x20406000, 0x27, 0x8404)) == p);
  CHECK(memory.allocate(request(addr(at(p, kPage64K)), 3 * kPage64K, 0x20406000, 0x27, 0x8404)) == at(p, kPage64K));
  uint64_t pages[4] = {};
  CHECK(memory.allocate_pages(0x280, 4, pages));
  CHECK(memory.map_pages(at(p, kPage64K), 3, pages) == at(p, kPage64K));
  CHECK(memory.map_pages(p, 1, pages + 3) == p);
  int64_t codes[4] = {};
  memory.gpu_pages_at(addr(p), 4, codes);
  CHECK(codes[0] >= 0 && codes[1] == codes[0] + 1 && codes[2] == codes[0] + 2 && codes[3] == codes[0] + 3);
  CHECK(memory.free(p, 0, MEM_RELEASE));
  CHECK(memory.free(at(p, kPage64K), 0, MEM_RELEASE));
}

// Many threads writing a watched page at the same moment: each faults, the first fault's handler
// lets the watch go, and the others must have their writes tried again, not reach the crash
// filter (run 1203-0815: the title's "access violation writing" at a committed read-write page).
TEST_CASE(write_watch_lets_simultaneous_writers_through) {
  void* page = VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  CHECK(page != nullptr);
  if (!page) return;
  auto* words = static_cast<volatile uint32_t*>(page);
  constexpr int kThreads = 8, kRounds = 200;
  std::vector<std::pair<uint64_t, uint64_t>> written;
  int rounds_reported = 0;
  for (int round = 0; round < kRounds; ++round) {
    CHECK(watch_view_writes(reinterpret_cast<uint64_t>(page), 4096));
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t] {
        ++ready;
        while (ready.load() < kThreads) {
        }
        words[t * 16] = static_cast<uint32_t>(round + 1);
      });
    }
    for (auto& th : threads) th.join();
    for (int t = 0; t < kThreads; ++t) CHECK(words[t * 16] == static_cast<uint32_t>(round + 1));
    written.clear();
    take_written(written);
    rounds_reported += written.empty() ? 0 : 1;
  }
  CHECK(rounds_reported == kRounds);
  VirtualFree(page, 0, MEM_RELEASE);
}

namespace {

// A card in RAM for the card pages' calls (TitleMemory::CardHomes): pages by code.
struct FakeCard {
  std::map<int64_t, std::vector<uint8_t>> pages;
  int homed = 0, unhomed = 0, moves = 0, given_back = 0;
};
FakeCard g_card;

bool fake_card_write(int64_t code, uint64_t offset, const uint8_t* data, uint64_t size) {
  std::vector<uint8_t>& p = g_card.pages[code];
  if (p.empty()) p.assign(kPage64K, 0);
  std::memcpy(p.data() + offset, data, size);
  return true;
}
void fake_card_read(int64_t code, uint8_t* to) {
  const auto it = g_card.pages.find(code);
  if (it == g_card.pages.end()) std::memset(to, 0, kPage64K);
  else std::memcpy(to, it->second.data(), kPage64K);
}
void fake_card_moved(int64_t, bool homed, const std::vector<std::pair<uint64_t, uint64_t>>&) { ++(homed ? g_card.homed : g_card.unhomed); }
int fake_card_move(int64_t, int64_t to, const uint8_t* bytes, bool) {
  g_card.pages[to].assign(bytes, bytes + kPage64K);
  ++g_card.moves;
  return 1;
}
void fake_card_wait() {}
int fake_card_give_back(int64_t from, int64_t, uint8_t* to_bytes, const std::vector<std::pair<uint64_t, uint64_t>>&) {
  if (to_bytes) fake_card_read(from, to_bytes);
  g_card.pages.erase(from);
  ++g_card.given_back;
  return 1;
}
const TitleMemory::CardHomes kFakeCard{&fake_card_write, &fake_card_read, &fake_card_moved, &fake_card_move, &fake_card_wait,
                                       &fake_card_give_back};

}  // namespace

// One home (memory-plan.md 11, the move): a storage write by page number over a lazy page in RAM
// takes the page to the card. Its RAM is given back, its views fault and come back from the card
// with the right bytes, and the commit does not grow until the CPU brings the page back.
TEST_CASE(memory_storage_writes_move_pages_in_ram_to_the_card) {
  g_card = FakeCard{};
  TitleMemory memory({16 * kPage64K, 0});
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t pages[4] = {};
  CHECK(a && memory.allocate_pages(0x380, 4, pages));  // the lazy pool's
  CHECK(memory.map_pages(a, 4, pages) == a);
  // Pages 1 and 2 in RAM (the CPU wrote them), page 3 never touched.
  std::memset(at(a, kPage64K), 0x11, kPage64K);
  *at(a, kPage64K + 40000) = 0x22;
  std::memset(at(a, 2 * kPage64K), 0x44, kPage64K);
  memory.set_card_homes(&kFakeCard);
  const uint64_t committed = memory.stats().physical_committed;
  const uint64_t views = memory.stats().views;

  // A write of part of page 1: moved, the rest of the page kept.
  std::vector<uint8_t> part(16 * kKiB, 0x33);
  CHECK(memory.write_pages(pages + 1, 1, 100, part.data(), part.size()));
  CHECK(g_card.moves == 1 && memory.card_homed(addr(at(a, kPage64K))));
  CHECK(memory.no_ram_page(addr(at(a, kPage64K))));
  CHECK(state(at(a, kPage64K)) == MEM_RESERVE);  // its view now shows a slot never committed
  CHECK(memory.stats().physical_committed == committed);
  {  // the view cut around it: its rest mapped again in blocks aligned to their size in pages
    const uint64_t p0 = addr(a) / kPage64K;
    const auto blocks = [](uint64_t page, uint64_t end) {
      uint64_t n = 0;
      for (; page < end; ++n) {
        uint64_t b = page ? (page & (~page + 1)) : (uint64_t{1} << 62);
        while (b > end - page) b >>= 1;
        page += b;
      }
      return n;
    };
    CHECK(memory.stats().views == views - 1 + blocks(p0, p0 + 1) + blocks(p0 + 2, p0 + 4) + 1);
  }
  // A write of all of page 2: moved without reading RAM.
  std::vector<uint8_t> whole(kPage64K);
  for (uint64_t k = 0; k < whole.size(); ++k) whole[k] = static_cast<uint8_t>(k * 7);
  CHECK(memory.write_pages(pages + 2, 1, 0, whole.data(), whole.size()));
  CHECK(g_card.moves == 2 && memory.card_homed(addr(at(a, 2 * kPage64K))));
  // A page never touched goes to the card as before (no move).
  CHECK(memory.write_pages(pages + 3, 1, 0, whole.data(), 64));
  CHECK(g_card.moves == 2 && memory.card_homed(addr(at(a, 3 * kPage64K))));
  CHECK(memory.stats().physical_committed == committed);
  CHECK(memory.card_homes_line().find("moved from RAM to the card by storage writes over them (memory-plan 11) 2") != std::string::npos);

  // The CPU reads page 1: it comes back from the card, the write over the old bytes, in the
  // committed slot a move left (fill_into_idle_slot): the commit does not grow.
  CHECK(*at(a, kPage64K) == 0x11 && *at(a, kPage64K + 99) == 0x11 && *at(a, kPage64K + 100) == 0x33);
  CHECK(*at(a, kPage64K + 100 + 16 * kKiB - 1) == 0x33 && *at(a, kPage64K + 100 + 16 * kKiB) == 0x11);
  CHECK(*at(a, kPage64K + 40000) == 0x22);
  CHECK(!memory.card_homed(addr(at(a, kPage64K))) && g_card.given_back == 1 && g_card.unhomed == 0);
  CHECK(memory.stats().physical_committed == committed);
  CHECK(memory.card_homes_line().find("fills into a committed slot a move left 1 (read before the lock 1;") != std::string::npos);
  bool same = true;
  for (uint64_t k = 0; k < kPage64K; ++k) same = same && *at(a, 2 * kPage64K + k) == whole[k];
  CHECK(same);
  // Another view of page 2 shows the same bytes.
  void* b = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  CHECK(b && memory.map_pages(b, 1, pages + 2) == b);
  CHECK(*at(b, 1) == whole[1] && *at(b, kPage64K - 1) == whole[kPage64K - 1]);
  CHECK(g_card.given_back == 2 && memory.stats().physical_committed == committed);
  // The fills gave the moves their fresh slots back: page 1, in RAM again, moves again.
  CHECK(memory.write_pages(pages + 1, 1, 0, whole.data(), 64));
  CHECK(g_card.moves == 3 && memory.card_homed(addr(at(a, kPage64K))));
  CHECK(*at(a, kPage64K + 63) == whole[63] && *at(a, kPage64K + 64) == 0x11);
  CHECK(memory.stats().physical_committed == committed);

  // The free pages that took the old slots work as any page: mapped, written, read.
  uint64_t more[12] = {};
  CHECK(memory.allocate_pages(0x380, 12, more));
  CHECK(memory.map_pages(at(b, kPage64K), 12, more) == at(b, kPage64K));
  for (int k = 0; k < 12; ++k) *at(b, (k + 1) * kPage64K + 5) = static_cast<uint8_t>(k + 1);
  for (int k = 0; k < 12; ++k) CHECK(*at(b, (k + 1) * kPage64K + 5) == static_cast<uint8_t>(k + 1));
  CHECK(*at(a, kPage64K + 40000) == 0x22 && *at(a, 2 * kPage64K + 3) == whole[3]);

  memory.set_card_homes(nullptr);
  CHECK(memory.free(a, 0, MEM_RELEASE) && memory.free(b, 0, MEM_RELEASE));
  CHECK(memory.free_pages(4, pages) && memory.free_pages(12, more));
}

// A page storage wrote to the card while never touched, mapped at two addresses: a read through
// one brings it back (committed through the faulting view with no access, the other view's taken
// away, the bytes put in through our own view, then both opened: fill_from_card), and both views
// show its bytes and take writes.
TEST_CASE(memory_card_page_fill_through_one_of_two_views) {
  g_card = FakeCard{};
  TitleMemory memory({16 * kPage64K, 0});
  memory.set_card_homes(&kFakeCard);
  std::vector<uint8_t> bytes(kPage64K);
  for (uint64_t k = 0; k < bytes.size(); ++k) bytes[k] = static_cast<uint8_t>(0xA5 ^ (k * 13));
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  void* b = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t page = 0;
  CHECK(a && b && memory.allocate_pages(0x380, 1, &page));
  CHECK(memory.map_pages(a, 1, &page) == a && memory.map_pages(b, 1, &page) == b);
  CHECK(memory.write_pages(&page, 1, 0, bytes.data(), bytes.size()));
  CHECK(memory.card_homed(addr(a)) && memory.card_homed(addr(b)));
  CHECK(*at(a, 7) == bytes[7] && *at(b, kPage64K - 1) == bytes[kPage64K - 1]);
  CHECK(!memory.card_homed(addr(a)) && !memory.card_homed(addr(b)));
  *at(b, 3) = 0x5A;
  CHECK(*at(a, 3) == 0x5A);
  *at(a, 4) = 0x6B;
  CHECK(*at(b, 4) == 0x6B);
  CHECK(memory.card_homes_line().find("of pages at more than one address 1") != std::string::npos);
  memory.set_card_homes(nullptr);
  CHECK(memory.free(a, 0, MEM_RELEASE) && memory.free(b, 0, MEM_RELEASE) && memory.free_pages(1, &page));
}

// Crash reports: an address's reservation, view and page state, and its page's mapping changes,
// including a release of a physical-page reservation with pages still mapped in it.
TEST_CASE(memory_explain_tells_mapping_history) {
  TitleMemory memory({16 * kPage64K, 0});
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  uint64_t pages[2] = {};
  CHECK(a && memory.allocate_pages(0x380, 2, pages));
  CHECK(memory.map_pages(at(a, kPage64K), 2, pages) == at(a, kPage64K));
  const auto none = [](uint64_t) { return std::string("code"); };
  std::string text = memory.explain(addr(at(a, kPage64K + 8)), none);
  CHECK(text.find("in our view") != std::string::npos && text.find("the title mapped pages at") != std::string::npos);
  CHECK(memory.map_pages(at(a, kPage64K), 1, nullptr) == at(a, kPage64K));
  text = memory.explain(addr(at(a, kPage64K)), none);
  CHECK(text.find("the title unmapped") != std::string::npos && text.find("no physical page mapped there") != std::string::npos);
  CHECK(text.find("the title unmapped") < text.find("the title mapped pages at"));  // newest first
  CHECK(memory.free(a, 0, MEM_RELEASE));  // the second page still mapped
  text = memory.explain(addr(at(a, 2 * kPage64K)), none);
  CHECK(text.find("pages still mapped in it, 0x") != std::string::npos && text.find("(1 pages)") != std::string::npos);
  CHECK(memory.explain(addr(at(a, 8 * kPage64K)), none).find("the title released") != std::string::npos);
  int local = 0;
  CHECK(memory.explain(reinterpret_cast<uint64_t>(&local), none).empty());  // none of the title's
  CHECK(memory.free_pages(2, pages));
}

// Physical-page reservations are known without the lock (the GPU side's failed lookups ask), and
// only they: plain allocations, freed reservations and the memory past them are not.
TEST_CASE(memory_physical_reservations_known_without_the_lock) {
  TitleMemory memory({16 * kPage64K, 0});
  void* a = memory.allocate(request(0, kMiB, 0x20402000, 0x21, PAGE_READWRITE));
  void* p = memory.allocate(request(0, kMiB, MEM_RESERVE | MEM_COMMIT, 0x21, PAGE_READWRITE));
  CHECK(a && p);
  CHECK(memory.in_physical_reservation(addr(a)) && memory.in_physical_reservation(addr(at(a, kMiB - 1))));
  CHECK(!memory.in_physical_reservation(addr(at(a, kMiB))));
  CHECK(!memory.in_physical_reservation(addr(p)));
  CHECK(memory.free(a, 0, MEM_RELEASE));
  CHECK(!memory.in_physical_reservation(addr(a)) && !memory.in_physical_reservation(addr(at(a, kMiB - 1))));
  CHECK(memory.free(p, 0, MEM_RELEASE));
}

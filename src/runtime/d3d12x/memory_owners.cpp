// Who holds the process's memory: one walk of the address space, split by owner.
//
// What the walk finds (measured on this PC's AMD driver with a probe outside the game,
// 2026-12-09): every D3D12 heap or committed resource, in video memory or in RAM, is a private
// write-combined region of its own size, and it is charged to the process's commit: a byte of
// video memory costs a byte of commit like a byte of RAM. Windows over title memory
// (OpenExistingHeapFromAddress / FromFileMapping) add none. A readback heap is plain private
// memory.
//
// So the process's commit splits into:
// * write-combined regions: D3D12's allocations. DXGI's local usage is the part in video
//   memory; the rest is GPU memory in RAM: ours by the ledger (uploads, ...), the driver's
//   (command memory and the like);
// * the game's allocations (title memory's own list: XMemVirtualAlloc and VirtualAlloc) and its
//   images (the loader's list), private memory both;
// * thread stacks: allocations with a guard page;
// * heaps and the rest: our C++ heap and the game's malloc by their counts (heap_counts.h), our
//   readback heaps by the ledger, and what is left: the driver's and Windows' heaps and
//   allocations and every heap's free space, the largest allocations named.
// Beside the commit: the game's physical pages (a page-file section, committed as touched).
#include <windows.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/memory_ledger.h"
#include "runtime/hle/audio.h"
#include "runtime/log.h"
#include "runtime/memory/heap_counts.h"
#include "runtime/memory/region_sites.h"
#include "runtime/memory/title_memory.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"

namespace am::rt::d3d12x {
namespace {

using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;  // sorted [base, end)

bool inside(const Ranges& ranges, uint64_t address) {
  auto it = std::upper_bound(ranges.begin(), ranges.end(), address, [](uint64_t a, const auto& r) { return a < r.first; });
  return it != ranges.begin() && address < std::prev(it)->second;
}

struct Allocation {
  uint64_t base = 0, committed = 0, combined = 0;
  uint32_t type = 0, protect = 0;
  bool guard = false;
};

struct Walk {
  Ranges title_ranges, image_ranges;
  uint64_t combined = 0, title = 0, images = 0, stacks = 0, rest = 0, mapped = 0;
  uint64_t stack_count = 0, regions = 0;
  std::vector<std::pair<uint64_t, uint64_t>> rests;     // (bytes, base) of the rest's allocations
  std::unordered_map<uint64_t, uint64_t> private_of;     // every private allocation's commit (growth)
  std::unordered_map<uint64_t, uint32_t> protect_of;     // the rest's first committed protection
};

void add(Walk& w, const Allocation& a) {
  if (!a.committed) return;
  if (a.type == MEM_MAPPED) {
    if (!inside(w.title_ranges, a.base)) w.mapped += a.committed;  // the title's views: its pages, counted apart
    return;
  }
  if (a.type != MEM_PRIVATE) return;  // images: their written pages only, small
  w.private_of[a.base] = a.committed;
  w.combined += a.combined;
  const uint64_t plain = a.committed - a.combined;
  if (!plain) return;
  if (a.guard) {
    w.stacks += plain;
    ++w.stack_count;
  } else if (inside(w.title_ranges, a.base)) {
    w.title += plain;
  } else if (inside(w.image_ranges, a.base)) {
    w.images += plain;
  } else {
    w.rest += plain;
    w.rests.emplace_back(plain, a.base);
    w.protect_of[a.base] = a.protect;
  }
}

Walk walk() {
  Walk w;
  mem::title_memory().allocation_ranges(w.title_ranges);
  if (TitleProcess* p = process()) p->image_ranges(w.image_ranges);
  std::sort(w.image_ranges.begin(), w.image_ranges.end());
  Allocation a;
  MEMORY_BASIC_INFORMATION m;
  for (uint64_t at = 0x10000; VirtualQuery(reinterpret_cast<void*>(at), &m, sizeof m) == sizeof m;) {
    ++w.regions;
    if (m.State != MEM_FREE) {
      const uint64_t base = reinterpret_cast<uint64_t>(m.AllocationBase);
      if (base != a.base) {
        add(w, a);
        a = Allocation{};
        a.base = base;
        a.type = m.Type;
      }
      if (m.State == MEM_COMMIT) {
        a.committed += m.RegionSize;
        a.guard = a.guard || (m.Protect & PAGE_GUARD);
        if (m.Type == MEM_PRIVATE && (m.Protect & PAGE_WRITECOMBINE)) a.combined += m.RegionSize;
        if (!a.protect) a.protect = m.Protect;
      }
    }
    const uint64_t next = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize;
    if (next <= at) break;
    at = next;
  }
  add(w, a);
  return w;
}

std::string bytes(uint64_t n) { return format_bytes(n); }
uint64_t minus(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

}  // namespace

void log_memory_owners(const char* why) {
  mem::region_sites_hook();  // modules loaded since (AMERICAS_REGION_SITES)
  const auto start = std::chrono::steady_clock::now();
  Walk w = walk();
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

  PROCESS_MEMORY_COUNTERS_EX pm{};
  pm.cb = sizeof pm;
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
  const uint64_t commit = pm.PrivateUsage;

  uint64_t local = 0;
  if (present::HostGpu* gpu = present::host_gpu()) {
    Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(gpu->adapter.As(&a3)) && SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
      local = info.CurrentUsage;
    }
  }
  const uint64_t video = std::min(local, w.combined);
  const uint64_t ledger_video = ledger_video_bytes();
  uint64_t ours_ram = 0;
  const std::string ours_ram_text = ledger_ram_text(&ours_ram);
  const uint64_t readback = ledger_alive_bytes(MemoryKind::Readback);
  const uint64_t ours_combined = minus(ours_ram, readback);
  const uint64_t gpu_ram = minus(w.combined, video);
  const uint64_t windows = ledger_alive_bytes(MemoryKind::Window);

  const bool ours_counted = mem::heap_counted(mem::HeapUser::Runtime);
  const uint64_t ours_heap = mem::heap_bytes(mem::HeapUser::Runtime);
  const uint64_t game_malloc = mem::heap_bytes(mem::HeapUser::Title);
  const uint64_t audio = hle::apu_heap_bytes();  // the game's APU heap, in our process's heap
  const uint64_t counted = ours_heap + game_malloc + audio + readback;
  const uint64_t left = minus(w.rest, counted);

  const uint64_t seen = w.combined + w.title + w.images + w.stacks + w.rest;
  const int64_t unseen = static_cast<int64_t>(commit) - static_cast<int64_t>(seen);

  const mem::MemoryStats ts = mem::title_memory().stats();

  // The rest's largest allocations; a heap's first segment is named (its handle is its base).
  DWORD heap_count = 0;
  std::unordered_set<uint64_t> heaps;
  // Windows' own counts of every heap: committed, and in blocks (allocated); committed less
  // allocated is free space a heap holds. Splits "the driver's, Windows' and free heap space",
  // which grew 0.5 -> 2.6 GiB in run play-one-home with no name.
  uint64_t heap_committed = 0, heap_allocated = 0, main_committed = 0, main_allocated = 0;
  const uint64_t process_heap = reinterpret_cast<uint64_t>(GetProcessHeap());
  {
    std::vector<HANDLE> h(256);
    DWORD n = GetProcessHeaps(static_cast<DWORD>(h.size()), h.data());
    if (n > h.size()) {
      h.resize(n + 16);
      n = GetProcessHeaps(static_cast<DWORD>(h.size()), h.data());
    }
    for (DWORD k = 0; k < n && k < h.size(); ++k) {
      heaps.insert(reinterpret_cast<uint64_t>(h[k]));
      HEAP_SUMMARY sum{};
      sum.cb = sizeof sum;
      if (!HeapSummary(h[k], 0, &sum)) continue;
      heap_committed += sum.cbCommitted;
      heap_allocated += sum.cbAllocated;
      if (reinterpret_cast<uint64_t>(h[k]) == process_heap) main_committed = sum.cbCommitted, main_allocated = sum.cbAllocated;
    }
    heap_count = n;
  }
  const size_t shown = std::min<size_t>(w.rests.size(), 6);
  std::partial_sort(w.rests.begin(), w.rests.begin() + shown, w.rests.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string largest;
  for (size_t k = 0; k < shown; ++k) {
    const auto [size, base] = w.rests[k];
    char line[160];
    const uint32_t protect = w.protect_of[base];
    std::snprintf(line, sizeof line, "%s0x%llx %s%s%s", k ? ", " : "", static_cast<unsigned long long>(base), bytes(size).c_str(),
                  base == process_heap ? " (the process heap)" : heaps.count(base) ? " (a heap)" : "",
                  protect != PAGE_READWRITE ? (" (protect 0x" + [&] {
                    char p[16];
                    std::snprintf(p, sizeof p, "%x", protect);
                    return std::string(p);
                  }() + ")").c_str()
                                            : "");
    largest += line;
  }

  const uint64_t outside = minus(commit, video) + ts.physical_committed;
  const uint64_t game = ts.physical_committed + w.title + w.images + game_malloc + audio;
  const uint64_t ours = ours_heap + ours_ram;
  std::string text;
  auto add_text = [&text](const char* format, auto... args) {
    char part[1024];
    std::snprintf(part, sizeof part, format, args...);
    text += part;
  };
  add_text("memory owners (%s; %llu regions walked in %.0f ms): process commit %s = ", why ? why : "every 60 s",
           static_cast<unsigned long long>(w.regions), ms, bytes(commit).c_str());
  add_text("video memory %s (ours in the ledger %s, the rest %s: pipelines, descriptor heaps, the driver's)", bytes(video).c_str(),
           bytes(std::min(ledger_video, video)).c_str(), bytes(minus(video, ledger_video)).c_str());
  add_text(" + GPU memory in RAM %s (ours %s%s%s; the driver's %s: command memory and the like; %s)", bytes(gpu_ram).c_str(),
           bytes(ours_combined).c_str(), ours_ram_text.empty() ? "" : ": ", ours_ram_text.c_str(), bytes(minus(gpu_ram, ours_combined)).c_str(),
           host_command_counts().c_str());
  add_text(" + the game's allocations %s (counted at its calls %s) + its images %s", bytes(w.title).c_str(),
           bytes(mem::title_memory().committed_bytes()).c_str(), bytes(w.images).c_str());
  add_text(" + heaps and the rest %s (our C++ heap %s, the game's malloc %s, the game's APU heap %s, our readback heaps %s; the driver's, "
           "Windows' and free heap space %s%s; largest: %s)",
           bytes(w.rest).c_str(), ours_counted ? bytes(ours_heap).c_str() : "not counted", bytes(game_malloc).c_str(), bytes(audio).c_str(),
           bytes(readback).c_str(),
           bytes(left).c_str(), counted > w.rest ? " (the counts pass the rest: one drifted)" : "", largest.empty() ? "none" : largest.c_str());
  add_text(" (Windows' %lu heaps: committed %s, in blocks %s, free in them %s; the process heap, ours and the C runtime's: committed %s, "
           "in blocks %s)",
           static_cast<unsigned long>(heap_count), bytes(heap_committed).c_str(), bytes(heap_allocated).c_str(),
           bytes(minus(heap_committed, heap_allocated)).c_str(), bytes(main_committed).c_str(), bytes(main_allocated).c_str());
  add_text(" + thread stacks %s (%llu) + not seen %s%s.", bytes(w.stacks).c_str(), static_cast<unsigned long long>(w.stack_count),
           unseen < 0 ? "-" : "", bytes(static_cast<uint64_t>(unseen < 0 ? -unseen : unseen)).c_str());
  add_text(" Beside it: the game's physical pages %s touched (%s in use), windows over the game's memory %s (no memory of their own), "
           "other mapped views %s.",
           bytes(ts.physical_committed).c_str(), bytes(ts.physical_allocated).c_str(), bytes(windows).c_str(), bytes(w.mapped).c_str());
  add_text(" Outside video memory %s: the game %s, ours %s, the driver, Windows and stacks %s (the console gives a Series S game %s, "
           "a Series X game %s, for CPU and GPU together)",
           bytes(outside).c_str(), bytes(game).c_str(), bytes(ours).c_str(), bytes(minus(outside, game + ours)).c_str(),
           bytes(uint64_t{7998} << 20).c_str(), bytes(uint64_t{13312} << 20).c_str());
  logf("%s", text.c_str());
  if (mem::heap_sites_on()) logf("memory owners: %s", mem::heap_sites_line(20).c_str());
  if (mem::region_sites_on()) logf("memory owners: %s", mem::region_sites_line(w.rests, 16).c_str());

  // What grew since the last walk (256 MiB or more): the allocations that grew most and how many
  // are new; their size and protection tell a driver's from ours.
  static std::unordered_map<uint64_t, uint64_t> last;
  static uint64_t last_total = 0;
  uint64_t total = 0;
  for (const auto& [base, size] : w.private_of) total += size;
  if (!last.empty() && total >= last_total + (uint64_t{256} << 20)) {
    std::vector<std::pair<uint64_t, uint64_t>> grew;
    uint64_t fresh = 0, fresh_bytes = 0;
    for (const auto& [base, size] : w.private_of) {
      const auto it = last.find(base);
      const uint64_t before = it == last.end() ? 0 : it->second;
      if (it == last.end()) ++fresh, fresh_bytes += size;
      if (size > before) grew.emplace_back(size - before, base);
    }
    const size_t n = std::min<size_t>(grew.size(), 8);
    std::partial_sort(grew.begin(), grew.begin() + n, grew.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string most;
    for (size_t k = 0; k < n; ++k) {
      char line[96];
      std::snprintf(line, sizeof line, "%s0x%llx +%s", k ? ", " : "", static_cast<unsigned long long>(grew[k].second),
                    bytes(grew[k].first).c_str());
      most += line;
    }
    logf("memory owners: private memory grew %s since the last look, most in %s; %llu allocations new (%s)",
         bytes(total - last_total).c_str(), most.c_str(), static_cast<unsigned long long>(fresh), bytes(fresh_bytes).c_str());
  }
  last = std::move(w.private_of);
  last_total = total;
}

}  // namespace am::rt::d3d12x

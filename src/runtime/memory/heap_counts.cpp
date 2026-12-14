#include "runtime/memory/heap_counts.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <unordered_map>
#include <vector>

#include "core/text.h"

namespace am::rt::mem {

alignas(64) HeapStripe g_heap_stripes[static_cast<int>(HeapUser::Count)][kHeapStripes];
std::atomic<bool> g_heap_counted[static_cast<int>(HeapUser::Count)];

uint64_t heap_bytes(HeapUser who) {
  int64_t sum = 0;
  for (const HeapStripe& s : g_heap_stripes[static_cast<int>(who)]) sum += s.bytes.load(std::memory_order_relaxed);
  return static_cast<uint64_t>(std::max<int64_t>(sum, 0));
}

namespace {

constexpr int kSiteFrames = 4;  // the caller of operator new and three above it

struct Sample {
  void* frames[kSiteFrames] = {};
  uint64_t weight = 0;  // the bytes it stands for
};

// The samples, in shards by block address. Their own nodes come from the heap too: the thread
// inside the census (t_inside) neither samples nor looks up its own blocks. Made at the first
// sample (inside it), so that no static constructor's order matters: other modules' constructors
// allocate before this file's would run.
constexpr int kShardBits = 6, kShards = 1 << kShardBits;
struct Shard {
  SRWLOCK lock = SRWLOCK_INIT;
  std::unordered_map<void*, Sample> samples;
};
Shard* shards() {
  static Shard* const s = new Shard[kShards];
  return s;
}

// How many samples lie at each hash of a block's address: a free looks a block up only where one
// may be (every free passes here while the census is on).
constexpr int kMarkBits = 20;
std::atomic<uint16_t> g_marks[size_t{1} << kMarkBits];

thread_local bool t_inside = false;
thread_local int64_t t_countdown = static_cast<int64_t>(kHeapSitePeriod);

uint64_t mix(const void* block) { return (reinterpret_cast<uintptr_t>(block) >> 4) * 0x9E3779B97F4A7C15ull; }
Shard& shard_of(const void* block) { return shards()[mix(block) >> (64 - kShardBits)]; }
std::atomic<uint16_t>& mark_of(const void* block) { return g_marks[mix(block) >> (64 - kMarkBits)]; }

// This module's base, for americas_rt.dll+0x... (the census runs only in the DLL).
uintptr_t own_base() {
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&own_base), &self);
  return reinterpret_cast<uintptr_t>(self);
}

}  // namespace

bool heap_sites_on() {
  static const bool on = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("AMERICAS_HEAP_SITES", v, sizeof v) && v[0] == '1';
  }();
  return on;
}

void heap_site_allocated(void* block, size_t bytes, void* caller) {
  if (t_inside || !block) return;
  t_countdown -= static_cast<int64_t>(bytes);
  if (t_countdown > 0) return;
  t_countdown = static_cast<int64_t>(kHeapSitePeriod);
  t_inside = true;
  Sample s;
  s.weight = std::max<uint64_t>(bytes, kHeapSitePeriod);
  // The stack from here; the sample's frames begin at operator new's caller.
  void* stack[16] = {};
  const USHORT n = RtlCaptureStackBackTrace(1, 16, stack, nullptr);
  USHORT from = 0;
  while (from < n && stack[from] != caller) ++from;
  s.frames[0] = caller;
  for (int k = 1; k < kSiteFrames && from + k < n; ++k) s.frames[k] = stack[from + k];
  Shard& sh = shard_of(block);
  AcquireSRWLockExclusive(&sh.lock);
  sh.samples[block] = s;
  ReleaseSRWLockExclusive(&sh.lock);
  mark_of(block).fetch_add(1, std::memory_order_relaxed);
  t_inside = false;
}

void heap_site_freed(void* block) {
  if (t_inside || !block) return;
  std::atomic<uint16_t>& mark = mark_of(block);
  if (!mark.load(std::memory_order_relaxed)) return;
  t_inside = true;
  Shard& sh = shard_of(block);
  AcquireSRWLockExclusive(&sh.lock);
  const bool had = sh.samples.erase(block) != 0;
  ReleaseSRWLockExclusive(&sh.lock);
  if (had) mark.fetch_sub(1, std::memory_order_relaxed);
  t_inside = false;
}

std::string heap_sites_line(size_t top) {
  const bool was = t_inside;
  t_inside = true;
  using Key = std::vector<void*>;
  std::map<Key, std::pair<uint64_t, uint64_t>> sites;  // frames -> bytes, samples
  uint64_t total = 0;
  for (int k = 0; k < kShards; ++k) {
    Shard& sh = shards()[k];
    std::vector<Sample> taken;
    AcquireSRWLockShared(&sh.lock);
    taken.reserve(sh.samples.size());
    for (const auto& [block, s] : sh.samples) taken.push_back(s);
    ReleaseSRWLockShared(&sh.lock);
    for (const Sample& s : taken) {
      auto& site = sites[Key(s.frames, s.frames + kSiteFrames)];
      site.first += s.weight;
      ++site.second;
      total += s.weight;
    }
  }
  std::vector<std::pair<uint64_t, const std::pair<const Key, std::pair<uint64_t, uint64_t>>*>> order;
  order.reserve(sites.size());
  for (const auto& entry : sites) order.emplace_back(entry.second.first, &entry);
  const size_t n = std::min(top, order.size());
  std::partial_sort(order.begin(), order.begin() + n, order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  const uintptr_t base = own_base();
  std::string out = "our C++ heap by site (sampled every " + format_bytes(kHeapSitePeriod) + " allocated): " + format_bytes(total) + " in " +
                    std::to_string(sites.size()) + " sites";
  for (size_t k = 0; k < n; ++k) {
    const auto& [key, counts] = *order[k].second;
    out += k ? "; " : ": ";
    out += format_bytes(counts.first) + " (" + std::to_string(counts.second) + ")";
    for (size_t f = 0; f < key.size() && key[f]; ++f) {
      const uintptr_t at = reinterpret_cast<uintptr_t>(key[f]);
      char frame[48];
      if (base && at > base && at - base < (uintptr_t{1} << 31)) {
        std::snprintf(frame, sizeof frame, "%samericas_rt.dll+0x%llx", f ? " < " : " ", static_cast<unsigned long long>(at - base));
      } else {
        std::snprintf(frame, sizeof frame, "%s0x%llx", f ? " < " : " ", static_cast<unsigned long long>(at));
      }
      out += frame;
    }
  }
  t_inside = was;
  return out;
}

}  // namespace am::rt::mem

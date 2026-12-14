#include "runtime/memory/region_sites.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "core/text.h"

namespace am::rt::mem {
namespace {

constexpr int kFrames = 4;           // the call's return address and three above it
constexpr SIZE_T kBigBlock = 1 << 20;  // heap blocks this large get an allocation of their own

struct Site {
  void* frames[kFrames] = {};
};

// Allocation bases (VirtualAlloc) and heap blocks (HeapAlloc) by their maker. Their own nodes come
// from the heap: a thread inside (t_inside) records nothing.
SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, Site>* g_sites = nullptr;  // made at the first hook, never freed
thread_local bool t_inside = false;

// How many recorded blocks lie at each hash of an address: a free looks one up only where one may
// be (every heap free of every hooked module passes here).
constexpr int kMarkBits = 16;
std::atomic<uint16_t> g_marks[size_t{1} << kMarkBits];
std::atomic<uint16_t>& mark_of(uint64_t at) { return g_marks[((at >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - kMarkBits)]; }

// Every module's heap blocks, sampled: one block each time about kSamplePeriod bytes have been
// allocated on its thread, weighed as that many bytes, kept until freed. A sampled weight per
// maker estimates its live heap bytes whatever its block sizes (heap_counts.h does so for our own
// C++ heap at 64 KiB, which cost run 254 most of its frame rate; a MiB is 16 times fewer captures).
constexpr uint64_t kSamplePeriod = uint64_t{1} << 20;
constexpr int kSampleFrames = 8;  // the CRT's and Windows' own frames are skipped when named
struct Sample {
  void* frames[kSampleFrames] = {};
  uint64_t weight = 0;
};
constexpr int kShardBits = 6, kShards = 1 << kShardBits;
struct Shard {
  SRWLOCK lock = SRWLOCK_INIT;
  std::unordered_map<uint64_t, Sample> samples;
};
Shard* g_shards = nullptr;  // made at the first hook, never freed
constexpr int kSampleMarkBits = 20;
std::atomic<uint16_t> g_sample_marks[size_t{1} << kSampleMarkBits];
uint64_t mix(uint64_t at) { return (at >> 4) * 0x9E3779B97F4A7C15ull; }
std::atomic<uint16_t>& sample_mark(uint64_t at) { return g_sample_marks[mix(at) >> (64 - kSampleMarkBits)]; }
Shard& shard_of(uint64_t at) { return g_shards[mix(at) >> (64 - kShardBits)]; }
thread_local int64_t t_countdown = static_cast<int64_t>(kSamplePeriod);

__declspec(noinline) void sample(uint64_t block, SIZE_T bytes) {
  t_countdown -= static_cast<int64_t>(bytes);
  if (t_countdown > 0) return;
  t_countdown = static_cast<int64_t>(kSamplePeriod);
  t_inside = true;
  Sample s;
  s.weight = std::max<uint64_t>(bytes, kSamplePeriod);
  RtlCaptureStackBackTrace(2, kSampleFrames, s.frames, nullptr);  // from the hook's caller
  Shard& sh = shard_of(block);
  AcquireSRWLockExclusive(&sh.lock);
  const bool fresh = sh.samples.insert_or_assign(block, s).second;
  ReleaseSRWLockExclusive(&sh.lock);
  if (fresh) sample_mark(block).fetch_add(1, std::memory_order_relaxed);
  t_inside = false;
}

void unsample(uint64_t block) {
  std::atomic<uint16_t>& mark = sample_mark(block);
  if (!mark.load(std::memory_order_relaxed)) return;
  t_inside = true;
  Shard& sh = shard_of(block);
  AcquireSRWLockExclusive(&sh.lock);
  const bool had = sh.samples.erase(block) != 0;
  ReleaseSRWLockExclusive(&sh.lock);
  if (had) mark.fetch_sub(1, std::memory_order_relaxed);
  t_inside = false;
}

using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using VirtualAllocExFn = LPVOID(WINAPI*)(HANDLE, LPVOID, SIZE_T, DWORD, DWORD);
using VirtualFreeFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
using HeapAllocFn = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
using HeapReAllocFn = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
using HeapFreeFn = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
VirtualAllocFn g_virtual_alloc = nullptr;
VirtualAllocExFn g_virtual_alloc_ex = nullptr;
VirtualFreeFn g_virtual_free = nullptr;
HeapAllocFn g_heap_alloc = nullptr;
HeapReAllocFn g_heap_realloc = nullptr;
HeapFreeFn g_heap_free = nullptr;

void record(uint64_t key, void* const* frames) {
  if (t_inside) return;
  t_inside = true;
  Site s;
  std::copy(frames, frames + kFrames, s.frames);
  AcquireSRWLockExclusive(&g_lock);
  const bool fresh = g_sites->try_emplace(key, s).second;  // a commit into a reservation keeps the reserver
  ReleaseSRWLockExclusive(&g_lock);
  if (fresh) mark_of(key).fetch_add(1, std::memory_order_relaxed);
  t_inside = false;
}

void forget(uint64_t key) {
  if (t_inside) return;
  std::atomic<uint16_t>& mark = mark_of(key);
  if (!mark.load(std::memory_order_relaxed)) return;
  t_inside = true;
  AcquireSRWLockExclusive(&g_lock);
  const bool had = g_sites->erase(key) != 0;
  ReleaseSRWLockExclusive(&g_lock);
  if (had) mark.fetch_sub(1, std::memory_order_relaxed);
  t_inside = false;
}

// The allocation `at` lies in (a commit names a reservation by any address inside it).
uint64_t allocation_base(const void* at) {
  MEMORY_BASIC_INFORMATION m{};
  return VirtualQuery(at, &m, sizeof m) ? reinterpret_cast<uint64_t>(m.AllocationBase) : reinterpret_cast<uint64_t>(at);
}

// Each hook takes its frames itself: frame 1 is its caller, in the module whose import it is.
LPVOID WINAPI hook_virtual_alloc(LPVOID at, SIZE_T bytes, DWORD type, DWORD protect) {
  LPVOID r = g_virtual_alloc(at, bytes, type, protect);
  if (r && !t_inside) {
    void* frames[kFrames] = {};
    RtlCaptureStackBackTrace(1, kFrames, frames, nullptr);
    record((type & MEM_RESERVE) ? reinterpret_cast<uint64_t>(r) : allocation_base(r), frames);
  }
  return r;
}

LPVOID WINAPI hook_virtual_alloc_ex(HANDLE process, LPVOID at, SIZE_T bytes, DWORD type, DWORD protect) {
  LPVOID r = g_virtual_alloc_ex(process, at, bytes, type, protect);
  if (r && !t_inside && GetProcessId(process) == GetCurrentProcessId()) {
    void* frames[kFrames] = {};
    RtlCaptureStackBackTrace(1, kFrames, frames, nullptr);
    record((type & MEM_RESERVE) ? reinterpret_cast<uint64_t>(r) : allocation_base(r), frames);
  }
  return r;
}

BOOL WINAPI hook_virtual_free(LPVOID at, SIZE_T bytes, DWORD type) {
  if (type & MEM_RELEASE) forget(reinterpret_cast<uint64_t>(at));
  return g_virtual_free(at, bytes, type);
}

LPVOID WINAPI hook_heap_alloc(HANDLE heap, DWORD flags, SIZE_T bytes) {
  LPVOID r = g_heap_alloc(heap, flags, bytes);
  if (r && !t_inside) {
    if (bytes >= kBigBlock) {
      void* frames[kFrames] = {};
      RtlCaptureStackBackTrace(1, kFrames, frames, nullptr);
      record(reinterpret_cast<uint64_t>(r), frames);
    }
    sample(reinterpret_cast<uint64_t>(r), bytes);
  }
  return r;
}

LPVOID WINAPI hook_heap_realloc(HANDLE heap, DWORD flags, LPVOID block, SIZE_T bytes) {
  LPVOID r = g_heap_realloc(heap, flags, block, bytes);
  if (r && !t_inside) {
    if (r != block) {
      forget(reinterpret_cast<uint64_t>(block));
      unsample(reinterpret_cast<uint64_t>(block));
    }
    if (bytes >= kBigBlock) {
      void* frames[kFrames] = {};
      RtlCaptureStackBackTrace(1, kFrames, frames, nullptr);
      record(reinterpret_cast<uint64_t>(r), frames);
    } else {
      forget(reinterpret_cast<uint64_t>(r));
    }
    if (r != block) sample(reinterpret_cast<uint64_t>(r), bytes);
  }
  return r;
}

BOOL WINAPI hook_heap_free(HANDLE heap, DWORD flags, LPVOID block) {
  if (!t_inside) {
    forget(reinterpret_cast<uint64_t>(block));
    unsample(reinterpret_cast<uint64_t>(block));
  }
  return g_heap_free(heap, flags, block);
}

// The functions as a module's import table holds them: kernel32's stubs and kernelbase's (or
// ntdll's, for the heap's) own; the calls go to the latter.
struct Target {
  uintptr_t from[2];
  void* hook;
};
std::vector<Target> g_targets;
std::unordered_set<HMODULE>* g_hooked = nullptr;
std::mutex g_hook_lock;

void* proc(const wchar_t* module, const char* name) {
  HMODULE m = GetModuleHandleW(module);
  return m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
}

bool start() {
  g_virtual_alloc = reinterpret_cast<VirtualAllocFn>(proc(L"kernelbase.dll", "VirtualAlloc"));
  g_virtual_alloc_ex = reinterpret_cast<VirtualAllocExFn>(proc(L"kernelbase.dll", "VirtualAllocEx"));
  g_virtual_free = reinterpret_cast<VirtualFreeFn>(proc(L"kernelbase.dll", "VirtualFree"));
  g_heap_alloc = reinterpret_cast<HeapAllocFn>(proc(L"ntdll.dll", "RtlAllocateHeap"));
  g_heap_realloc = reinterpret_cast<HeapReAllocFn>(proc(L"ntdll.dll", "RtlReAllocateHeap"));
  g_heap_free = reinterpret_cast<HeapFreeFn>(proc(L"ntdll.dll", "RtlFreeHeap"));
  if (!g_virtual_alloc || !g_virtual_alloc_ex || !g_virtual_free || !g_heap_alloc || !g_heap_realloc || !g_heap_free) return false;
  const auto add = [](void* own, const char* k32_name, void* hook) {
    g_targets.push_back({{reinterpret_cast<uintptr_t>(own), reinterpret_cast<uintptr_t>(proc(L"kernel32.dll", k32_name))}, hook});
  };
  add(reinterpret_cast<void*>(g_virtual_alloc), "VirtualAlloc", reinterpret_cast<void*>(&hook_virtual_alloc));
  add(reinterpret_cast<void*>(g_virtual_alloc_ex), "VirtualAllocEx", reinterpret_cast<void*>(&hook_virtual_alloc_ex));
  add(reinterpret_cast<void*>(g_virtual_free), "VirtualFree", reinterpret_cast<void*>(&hook_virtual_free));
  add(reinterpret_cast<void*>(g_heap_alloc), "HeapAlloc", reinterpret_cast<void*>(&hook_heap_alloc));
  add(reinterpret_cast<void*>(g_heap_realloc), "HeapReAlloc", reinterpret_cast<void*>(&hook_heap_realloc));
  add(reinterpret_cast<void*>(g_heap_free), "HeapFree", reinterpret_cast<void*>(&hook_heap_free));
  g_sites = new std::unordered_map<uint64_t, Site>;
  g_shards = new Shard[kShards];
  g_hooked = new std::unordered_set<HMODULE>;
  return true;
}

// The module's import address table entries that hold one of the targets now point at its hook.
void hook_module(HMODULE m) {
  auto* base = reinterpret_cast<uint8_t*>(m);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return;
  for (const auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
    for (auto* slot = reinterpret_cast<uintptr_t*>(base + d->FirstThunk); *slot; ++slot) {
      for (const Target& t : g_targets) {
        if (*slot != t.from[0] && (!t.from[1] || *slot != t.from[1])) continue;
        DWORD old = 0;
        if (VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) {
          *slot = reinterpret_cast<uintptr_t>(t.hook);
          VirtualProtect(slot, sizeof *slot, old, &old);
        }
        break;
      }
    }
  }
}

std::string frame_name(void* at) {
  HMODULE m = nullptr;
  if (!at || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(at), &m)) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at)));
    return text;
  }
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(m, path, MAX_PATH);
  const wchar_t* name = wcsrchr(path, L'\\');
  name = name ? name + 1 : path;
  char text[MAX_PATH + 24];
  std::snprintf(text, sizeof text, "%ls+0x%llx", name,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at) - reinterpret_cast<uintptr_t>(m)));
  return text;
}

// The heap samples by who allocated them: each sample's first frame outside the C runtime and
// Windows' own modules names its module and site (malloc's and operator new's callers, not them).
std::string heap_samples_text(size_t top) {
  const HMODULE system[] = {GetModuleHandleW(L"ucrtbase.dll"), GetModuleHandleW(L"msvcp140.dll"), GetModuleHandleW(L"vcruntime140.dll"),
                            GetModuleHandleW(L"vcruntime140_1.dll"), GetModuleHandleW(L"kernelbase.dll"), GetModuleHandleW(L"kernel32.dll"),
                            GetModuleHandleW(L"ntdll.dll")};
  std::unordered_map<void*, HMODULE> module_of;
  const auto module_at = [&](void* at) {
    const auto [it, fresh] = module_of.try_emplace(at, nullptr);
    if (fresh) {
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(at),
                         &it->second);
    }
    return it->second;
  };
  using Key = std::vector<void*>;
  std::map<HMODULE, std::pair<uint64_t, uint64_t>> modules;  // module -> bytes, samples
  std::map<Key, uint64_t> sites;
  uint64_t total = 0, samples = 0;
  for (int k = 0; k < kShards; ++k) {
    std::vector<Sample> taken;
    AcquireSRWLockShared(&g_shards[k].lock);
    taken.reserve(g_shards[k].samples.size());
    for (const auto& [block, s] : g_shards[k].samples) taken.push_back(s);
    ReleaseSRWLockShared(&g_shards[k].lock);
    for (const Sample& s : taken) {
      int first = 0;
      while (first < kSampleFrames && s.frames[first] &&
             std::find(std::begin(system), std::end(system), module_at(s.frames[first])) != std::end(system)) {
        ++first;
      }
      if (first == kSampleFrames || !s.frames[first]) first = 0;
      auto& m = modules[module_at(s.frames[first])];
      m.first += s.weight;
      ++m.second;
      sites[Key(s.frames + first, s.frames + std::min(first + 4, kSampleFrames))] += s.weight;
      total += s.weight;
      ++samples;
    }
  }
  std::vector<std::pair<uint64_t, HMODULE>> by_module;
  for (const auto& [m, counts] : modules) by_module.emplace_back(counts.first, m);
  std::sort(by_module.begin(), by_module.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string out = "; heap blocks by who allocated them (sampled every " + format_bytes(kSamplePeriod) + " allocated): " + format_bytes(total) +
                    " in " + std::to_string(samples) + " samples, by module:";
  for (size_t k = 0; k < by_module.size() && k < top; ++k) {
    std::string name = "no module (the game's code)";
    if (by_module[k].second) {
      wchar_t path[MAX_PATH] = {};
      GetModuleFileNameW(by_module[k].second, path, MAX_PATH);
      const wchar_t* base = wcsrchr(path, L'\\');
      char text[MAX_PATH];
      std::snprintf(text, sizeof text, "%ls", base ? base + 1 : path);
      name = text;
    }
    out += (k ? ", " : " ") + name + " " + format_bytes(by_module[k].first);
  }
  std::vector<std::pair<uint64_t, const Key*>> by_site;
  for (const auto& [key, bytes] : sites) by_site.emplace_back(bytes, &key);
  const size_t n = std::min(top, by_site.size());
  std::partial_sort(by_site.begin(), by_site.begin() + n, by_site.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  out += "; by site:";
  for (size_t k = 0; k < n; ++k) {
    out += (k ? "; " : " ") + format_bytes(by_site[k].first);
    for (size_t f = 0; f < by_site[k].second->size() && (*by_site[k].second)[f]; ++f) {
      out += (f ? " < " : " ") + frame_name((*by_site[k].second)[f]);
    }
  }
  return out;
}

}  // namespace

bool region_sites_on() {
  static const bool on = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("AMERICAS_REGION_SITES", v, sizeof v) && v[0] == '1';
  }();
  return on;
}

void region_sites_hook() {
  if (!region_sites_on()) return;
  std::lock_guard g(g_hook_lock);
  static const bool started = start();
  if (!started) return;
  std::vector<HMODULE> modules(1024);
  DWORD need = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &need)) return;
  modules.resize(std::min<size_t>(modules.size(), need / sizeof(HMODULE)));
  const HMODULE skip[] = {GetModuleHandleW(L"ntdll.dll"), GetModuleHandleW(L"kernelbase.dll")};
  for (HMODULE m : modules) {
    if (std::find(std::begin(skip), std::end(skip), m) != std::end(skip) || !g_hooked->insert(m).second) continue;
    hook_module(m);
  }
}

std::string region_sites_line(const std::vector<std::pair<uint64_t, uint64_t>>& rests, size_t top) {
  if (!region_sites_on() || !g_sites) return {};
  const bool was = t_inside;
  t_inside = true;
  // Every recorded key by the allocation it lies in: a big heap block's allocation begins a little
  // before the block.
  std::unordered_map<uint64_t, Site> by_base;
  AcquireSRWLockShared(&g_lock);
  std::vector<std::pair<uint64_t, Site>> all(g_sites->begin(), g_sites->end());
  ReleaseSRWLockShared(&g_lock);
  for (const auto& [key, site] : all) by_base.try_emplace(allocation_base(reinterpret_cast<const void*>(key)), site);
  using Key = std::vector<void*>;
  std::map<Key, std::pair<uint64_t, uint64_t>> makers;  // frames -> bytes, allocations
  uint64_t seen = 0, unseen = 0, unseen_n = 0;
  for (const auto& [bytes, base] : rests) {
    const auto it = by_base.find(base);
    if (it == by_base.end()) {
      unseen += bytes, ++unseen_n;
      continue;
    }
    auto& m = makers[Key(it->second.frames, it->second.frames + kFrames)];
    m.first += bytes;
    ++m.second;
    seen += bytes;
  }
  std::vector<std::pair<uint64_t, const std::pair<const Key, std::pair<uint64_t, uint64_t>>*>> order;
  for (const auto& e : makers) order.emplace_back(e.second.first, &e);
  const size_t n = std::min(top, order.size());
  std::partial_sort(order.begin(), order.begin() + n, order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string out = "the rest by who made it (AMERICAS_REGION_SITES): " + format_bytes(seen) + " in " + std::to_string(makers.size()) +
                    " makers, not seen " + format_bytes(unseen) + " (" + std::to_string(unseen_n) +
                    " allocations: heap segments, or made before their module was hooked)";
  for (size_t k = 0; k < n; ++k) {
    const auto& [key, counts] = *order[k].second;
    out += k ? "; " : ": ";
    out += format_bytes(counts.first) + " (" + std::to_string(counts.second) + ")";
    for (size_t f = 0; f < key.size() && key[f]; ++f) out += (f ? " < " : " ") + frame_name(key[f]);
  }
  out += heap_samples_text(top);
  t_inside = was;
  return out;
}

}  // namespace am::rt::mem

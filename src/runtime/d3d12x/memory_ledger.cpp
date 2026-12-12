#include "runtime/d3d12x/memory_ledger.h"

#include <wrl/client.h>

#include <algorithm>
#include <fstream>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <vector>

#include "core/text.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"

namespace am::rt::d3d12x {
namespace {

constexpr int kKinds = static_cast<int>(MemoryKind::Count);
constexpr const char* kNames[kKinds] = {"textures", "targets",     "target copies", "buffers", "uploads",
                                        "readback", "lazy tiles",  "card pages",    "windows",       "scratch", "ray-tracing structures",
                                        "diagnostic"};

// Per kind and per memory (0 video memory, 1 the PC's RAM).
struct Totals {
  std::atomic<int64_t> alive_bytes[2]{};
  std::atomic<int64_t> alive_count{0};
  std::atomic<int64_t> peak_bytes{0};
  std::atomic<uint64_t> made_bytes{0};
  std::atomic<uint64_t> made_count{0};
};
Totals g_totals[kKinds];

// Alive by reason (the `why` literal, by its address) and kind: which buffers make up a kind.
struct Reason {
  int64_t count = 0, bytes = 0;
};
std::mutex g_reasons_lock;
std::map<std::pair<int, const char*>, Reason>& reasons() {
  static auto* const r = new std::map<std::pair<int, const char*>, Reason>;
  return *r;
}
void count_reason(int kind, const char* why, int64_t count, int64_t bytes) {
  std::lock_guard g(g_reasons_lock);
  Reason& r = reasons()[{kind, why}];
  r.count += count;
  r.bytes += bytes;
}

// AMERICAS_MEMORY_TRACE: unset or 0 off; 1 every object; N > 1 objects of at least N MiB.
uint64_t trace_from() {
  static const uint64_t from = [] {
    char v[16] = {};
    if (!GetEnvironmentVariableA("AMERICAS_MEMORY_TRACE", v, sizeof v)) return UINT64_MAX;
    const uint64_t n = std::strtoull(v, nullptr, 10);
    if (n == 0) return UINT64_MAX;
    logf("memory ledger: tracing makes and releases%s (AMERICAS_MEMORY_TRACE=%s)", n > 1 ? " of large objects" : "", v);
    return n == 1 ? 0 : n << 20;
  }();
  return from;
}

void add_peak(Totals& t) {
  const int64_t now = t.alive_bytes[0].load(std::memory_order_relaxed) + t.alive_bytes[1].load(std::memory_order_relaxed);
  int64_t peak = t.peak_bytes.load(std::memory_order_relaxed);
  while (now > peak && !t.peak_bytes.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
  }
}

class Entry;
// The buffers alive by their host GPU address (Entry::va_), for the map written at a device loss:
// a fault's address (AMD's crash dump, RGD) found among them, or between them (run 188:
// 0xbae0000000, an address no log named).
std::mutex g_live_lock;
std::map<uint64_t, const Entry*> g_live;
void write_address_map();

// Held by the object as private data: D3D12 releases it when the object is destroyed, and the
// entry then leaves the ledger.
class Entry final : public IUnknown {
 public:
  // `counted` false: only its addresses are kept (its memory is counted where its heap is made).
  Entry(int kind, int pool, int64_t bytes, uint64_t address, const char* why, uint64_t va, uint64_t va_bytes, bool counted = true)
      : kind_(kind), pool_(pool), bytes_(counted ? bytes : 0), address_(address), why_(why), counted_(counted), va_(va), va_bytes_(va_bytes) {
    if (va_) {
      std::lock_guard g(g_live_lock);
      g_live[va_] = this;
    }
    if (!counted_) return;
    Totals& t = g_totals[kind_];
    t.alive_bytes[pool_] += bytes_;
    ++t.alive_count;
    t.made_bytes += static_cast<uint64_t>(bytes_);
    ++t.made_count;
    add_peak(t);
    count_reason(kind_, why_, 1, bytes_);
    trace('+');
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id == __uuidof(IUnknown)) {
      *out = static_cast<IUnknown*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --refs_;
    if (n == 0) {
      if (va_) {
        std::lock_guard g(g_live_lock);
        if (const auto it = g_live.find(va_); it != g_live.end() && it->second == this) g_live.erase(it);
      }
      if (counted_) {
        Totals& t = g_totals[kind_];
        t.alive_bytes[pool_] -= bytes_;
        --t.alive_count;
        count_reason(kind_, why_, -1, -bytes_);
        trace('-');
      }
      delete this;
    }
    return n;
  }

 private:
  void trace(char sign) const {
    if (static_cast<uint64_t>(bytes_) < trace_from()) return;
    const Totals& t = g_totals[kind_];
    logf("memory ledger: %c %s %s in %s%s%s%s%s (alive: %lld, %s)", sign, kNames[kind_], format_bytes(static_cast<uint64_t>(bytes_)).c_str(),
         pool_ ? "RAM" : "video memory", address_ ? " for title 0x" : "", address_ ? hex(address_).c_str() : "", why_ ? ": " : "",
         why_ ? why_ : "", static_cast<long long>(t.alive_count.load()),
         format_bytes(static_cast<uint64_t>(std::max<int64_t>(t.alive_bytes[0].load() + t.alive_bytes[1].load(), 0))).c_str());
  }
  static std::string hex(uint64_t v) {
    char s[24];
    std::snprintf(s, sizeof s, "%llx", static_cast<unsigned long long>(v));
    return s;
  }

  std::atomic<ULONG> refs_{1};
  int kind_, pool_;
  int64_t bytes_;
  uint64_t address_;
  const char* why_;
  const bool counted_;

 public:
  const uint64_t va_, va_bytes_;  // a buffer's host GPU addresses [va_, va_ + va_bytes_); 0 for others
  // One line of the address map.
  std::string line() const {
    char t[256];
    std::snprintf(t, sizeof t, "%016llx %016llx %10s %s%s%s%s", static_cast<unsigned long long>(va_),
                  static_cast<unsigned long long>(va_ + va_bytes_), format_bytes(va_bytes_).c_str(), kNames[kind_],
                  why_ ? ": " : "", why_ ? why_ : "", address_ ? (" (title 0x" + hex(address_) + ")").c_str() : "");
    return t;
  }
};

// At a device loss: logs\address-map.txt, the buffers alive by host GPU address.
void write_address_map() {
  std::vector<std::string> lines;
  {
    std::lock_guard g(g_live_lock);
    lines.reserve(g_live.size());
    for (const auto& [va, e] : g_live) lines.push_back(e->line());
  }
  const TitleProcess* p = process();
  if (!p || p->logs_dir().empty()) return;
  const std::filesystem::path file = p->logs_dir() / "address-map.txt";
  std::ofstream out(file, std::ios::trunc);
  out << "host GPU addresses of the buffers alive at the loss: from, to, size, kind: why (title address)\n";
  for (const std::string& l : lines) out << l << "\n";
  logf("gpu: at the loss: %zu buffers' host GPU addresses in %s", lines.size(), file.string().c_str());
}
// {6f3b9a52-0c41-4d7e-9a1d-3e5f0b7c2a91}
constexpr GUID kEntryGuid = {0x6f3b9a52, 0x0c41, 0x4d7e, {0x9a, 0x1d, 0x3e, 0x5f, 0x0b, 0x7c, 0x2a, 0x91}};
// d3dcommon.h's WKPDID_D3DDebugObjectNameW (where SetName keeps the name), kept here so this file
// needs no initguid.h.
constexpr GUID kDebugObjectName = {0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};

// 1 when the heap's memory is the PC's RAM (upload, readback, custom in pool L0), else 0.
int pool_of(const D3D12_HEAP_PROPERTIES& p) {
  switch (p.Type) {
    case D3D12_HEAP_TYPE_UPLOAD:
    case D3D12_HEAP_TYPE_READBACK: return 1;
    case D3D12_HEAP_TYPE_CUSTOM: return p.MemoryPoolPreference == D3D12_MEMORY_POOL_L1 ? 0 : 1;
    default: return 0;
  }
}

}  // namespace

const char* memory_kind_name(MemoryKind kind) {
  const int k = static_cast<int>(kind);
  return k >= 0 && k < kKinds ? kNames[k] : "?";
}

void ledger_track(MemoryKind kind, ID3D12Object* object, uint64_t bytes, uint64_t title_address, const char* why) {
  if (!object) return;
  // Named for what it is for, unless its maker named it: a memory trace (Radeon Memory Visualizer,
  // run-game.ps1 -MemoryTrace) shows the driver's allocations by these names.
  if (why) {
    UINT named = 0;
    if (FAILED(object->GetPrivateData(kDebugObjectName, &named, nullptr)) || !named) object->SetName(widen(why).c_str());
  }
  int pool = 0;
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  Microsoft::WRL::ComPtr<ID3D12Heap> heap;
  if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource)))) {
    D3D12_HEAP_PROPERTIES p{};
    D3D12_HEAP_FLAGS flags{};
    const bool backed = SUCCEEDED(resource->GetHeapProperties(&p, &flags));  // fails for a reserved resource
    if (backed) pool = pool_of(p);
    if (!bytes && backed) {
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      if (SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(&device)))) {
        const D3D12_RESOURCE_DESC d = resource->GetDesc();
        bytes = device->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
      }
    }
  } else if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&heap)))) {
    const D3D12_HEAP_DESC d = heap->GetDesc();
    pool = pool_of(d.Properties);
    if (!bytes) bytes = d.SizeInBytes;
  }
  uint64_t va = 0, va_bytes = 0;
  if (resource && resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    va = resource->GetGPUVirtualAddress();
    va_bytes = resource->GetDesc().Width;
    static std::once_flag once;
    std::call_once(once, [] { present::set_loss_reporter(&write_address_map); });
  }
  auto* e = new Entry(static_cast<int>(kind), pool, static_cast<int64_t>(bytes), title_address, why, va, va_bytes);
  object->SetPrivateDataInterface(kEntryGuid, e);  // holds its own reference
  e->Release();
}

void ledger_name_addresses(MemoryKind kind, ID3D12Resource* buffer, uint64_t title_address, const char* why) {
  if (!buffer || buffer->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
  static std::once_flag once;
  std::call_once(once, [] { present::set_loss_reporter(&write_address_map); });
  auto* e = new Entry(static_cast<int>(kind), 0, 0, title_address, why, buffer->GetGPUVirtualAddress(), buffer->GetDesc().Width, false);
  buffer->SetPrivateDataInterface(kEntryGuid, e);
  e->Release();
}

uint64_t ledger_alive_bytes(MemoryKind kind) {
  const Totals& t = g_totals[static_cast<int>(kind)];
  return static_cast<uint64_t>(std::max<int64_t>(t.alive_bytes[0].load() + t.alive_bytes[1].load(), 0));
}

uint64_t ledger_video_bytes() {
  int64_t video = 0;
  for (int k = 0; k < kKinds; ++k) video += std::max<int64_t>(g_totals[k].alive_bytes[0].load(), 0);
  return static_cast<uint64_t>(video);
}

std::string ledger_ram_text(uint64_t* total) {
  std::string text;
  int64_t sum = 0;
  for (int k = 0; k < kKinds; ++k) {
    if (k == static_cast<int>(MemoryKind::Window)) continue;
    const int64_t r = std::max<int64_t>(g_totals[k].alive_bytes[1].load(), 0);
    if (!r) continue;
    sum += r;
    text += (text.empty() ? "" : ", ") + std::string(kNames[k]) + " " + format_bytes(static_cast<uint64_t>(r));
  }
  if (total) *total = static_cast<uint64_t>(sum);
  return text;
}

std::string ledger_line() {
  std::string alive, made;
  int64_t video = 0, ram = 0;
  for (int k = 0; k < kKinds; ++k) {
    const Totals& t = g_totals[k];
    const int64_t v = std::max<int64_t>(t.alive_bytes[0].load(), 0), r = std::max<int64_t>(t.alive_bytes[1].load(), 0);
    video += v;
    ram += r;
    if (t.made_count.load()) {
      alive += (alive.empty() ? "" : ", ") + std::string(kNames[k]) + " " + std::to_string(t.alive_count.load()) + " (" +
               format_bytes(static_cast<uint64_t>(v + r)) + (r && v ? ", " + format_bytes(static_cast<uint64_t>(r)) + " in RAM" : r ? " in RAM" : "") +
               ", peak " + format_bytes(static_cast<uint64_t>(t.peak_bytes.load())) + ")";
      made += (made.empty() ? "" : ", ") + std::string(kNames[k]) + " " + std::to_string(t.made_count.load()) + " (" +
              format_bytes(t.made_bytes.load()) + ")";
    }
  }
  // The largest reasons alive.
  std::vector<std::pair<int64_t, std::string>> top;
  {
    std::lock_guard g(g_reasons_lock);
    for (const auto& [key, r] : reasons()) {
      if (r.bytes > 0) {
        top.emplace_back(r.bytes, std::string(kNames[key.first]) + " for " + (key.second ? key.second : "?") + " " + std::to_string(r.count) +
                                      " (" + format_bytes(static_cast<uint64_t>(r.bytes)) + ")");
      }
    }
  }
  std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string largest;
  for (size_t k = 0; k < top.size() && k < 8; ++k) largest += (k ? ", " : "") + top[k].second;
  return "ledger: video memory " + format_bytes(static_cast<uint64_t>(video)) + ", RAM " + format_bytes(static_cast<uint64_t>(ram)) +
         "; alive: " + alive + "; largest by reason: " + largest + "; made in all: " + made;
}

}  // namespace am::rt::d3d12x

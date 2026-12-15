// am-probe --discard-home: can a page of the title's memory pool give its RAM back while its bytes
// live on the card, and come back when the CPU touches it? (docs/notes/memory-plan.md section 11,
// "One home for streamed data".) The pool is a page-file-backed SEC_RESERVE section, whose pages
// cannot be decommitted one by one (the 2026-12-12 probe: error 87). This measures the way left:
// the page's bytes copied into a GPU upload heap (CPU-visible video memory, the card page that is
// their home), its RAM given back with DiscardVirtualMemory (the commit stays), every view the
// title would have of it made PAGE_NOACCESS, and a touch faulting it back: the handler reads the
// card page into the page and gives the views their access again. Measured: the bytes after the
// round trip (through both views), the RAM given back (the views' resident pages, the system's
// available memory), and what each step costs a page.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/text.h"

namespace am::probe {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kPage = 64 * 1024;
constexpr uint64_t kPages = 2048;  // 128 MiB: well above the system's noise in available memory
constexpr uint64_t kBytes = kPages * kPage;

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

uint32_t pattern(uint64_t page, uint64_t at) { return static_cast<uint32_t>(page * 0x9E3779B1u ^ (at / 4) * 2654435761u ^ 0x5bd1e995u); }

// Resident 4 KiB pages of [at, at + bytes) in this process's working set.
uint64_t resident(const uint8_t* at, uint64_t bytes) {
  constexpr uint64_t kSmall = 4096;
  std::vector<PSAPI_WORKING_SET_EX_INFORMATION> info(bytes / kSmall);
  for (uint64_t k = 0; k < info.size(); ++k) info[k].VirtualAddress = const_cast<uint8_t*>(at) + k * kSmall;
  if (!QueryWorkingSetEx(GetCurrentProcess(), info.data(), static_cast<DWORD>(info.size() * sizeof info[0]))) return UINT64_MAX;
  uint64_t n = 0;
  for (const auto& i : info) n += i.VirtualAttributes.Valid;
  return n * kSmall;
}

uint64_t available_ram() {
  MEMORYSTATUSEX s{};
  s.dwLength = sizeof s;
  return GlobalMemoryStatusEx(&s) ? s.ullAvailPhys : 0;
}

uint64_t available_commit() {
  MEMORYSTATUSEX s{};
  s.dwLength = sizeof s;
  return GlobalMemoryStatusEx(&s) ? s.ullAvailPageFile : 0;
}

// The fault handler's state: the title's two views, our own (writable, never protected), the home.
struct Homes {
  uint8_t* views[2] = {};
  uint8_t* own = nullptr;
  const uint8_t* home = nullptr;
  std::atomic<uint64_t> faults{0}, ticks{0};
  std::atomic<bool> failed{false};
};
Homes g_homes;

LONG CALLBACK fault_back(EXCEPTION_POINTERS* e) {
  if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->ExceptionRecord->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const auto at = reinterpret_cast<uint8_t*>(e->ExceptionRecord->ExceptionInformation[1]);
  int which = -1;
  for (int v = 0; v < 2; ++v) {
    if (at >= g_homes.views[v] && at < g_homes.views[v] + kBytes) which = v;
  }
  if (which < 0) return EXCEPTION_CONTINUE_SEARCH;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  const uint64_t page = static_cast<uint64_t>(at - g_homes.views[which]) / kPage;
  // The card page read into the page (through our own view: its RAM comes back as it is written),
  // then the views' access back.
  std::memcpy(g_homes.own + page * kPage, g_homes.home + page * kPage, kPage);
  DWORD old = 0;
  for (uint8_t* v : g_homes.views) {
    if (!VirtualProtect(v + page * kPage, kPage, PAGE_READWRITE, &old)) g_homes.failed = true;
  }
  QueryPerformanceCounter(&t1);
  g_homes.faults.fetch_add(1);
  g_homes.ticks.fetch_add(static_cast<uint64_t>(t1.QuadPart - t0.QuadPart));
  return EXCEPTION_CONTINUE_EXECUTION;
}

}  // namespace

int probe_discard_home() {
  std::printf("A pool page's RAM given back while its bytes live on the card (DiscardVirtualMemory, NOACCESS views, faults back)\n\n");
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  const auto us = [&freq](double ticks) { return ticks * 1e6 / static_cast<double>(freq.QuadPart); };

  // The card: a GPU upload heap with a placed buffer over it, mapped for the CPU.
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D12Device> device;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
      FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))) ||
      FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
    std::printf("  no Direct3D 12 device\n");
    return 1;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
  if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16)) || !o16.GPUUploadHeapSupported) {
    std::printf("  no GPU upload heaps\n");
    return 1;
  }
  D3D12_HEAP_DESC hd{};
  hd.SizeInBytes = kBytes;
  hd.Properties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
  hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
  ComPtr<ID3D12Heap> heap;
  ComPtr<ID3D12Resource> placed;
  uint8_t* home = nullptr;
  const D3D12_RESOURCE_DESC whole{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                  D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
  if (FAILED(device->CreateHeap(&hd, IID_PPV_ARGS(&heap))) ||
      FAILED(device->CreatePlacedResource(heap.Get(), 0, &whole, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&placed))) ||
      FAILED(placed->Map(0, nullptr, reinterpret_cast<void**>(&home)))) {
    std::printf("  no GPU upload heap of %s\n", format_bytes(kBytes).c_str());
    return 1;
  }

  // The pool: a page-file-backed SEC_RESERVE section, our own view of it and the title's two.
  HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(kBytes >> 32),
                                      static_cast<DWORD>(kBytes), nullptr);
  auto* own = section ? static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kBytes)) : nullptr;
  auto* v0 = section ? static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kBytes)) : nullptr;
  auto* v1 = section ? static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kBytes)) : nullptr;
  if (!own || !v0 || !v1 || !VirtualAlloc(own, kBytes, MEM_COMMIT, PAGE_READWRITE)) {
    std::printf("  no section of %s (error %lu)\n", format_bytes(kBytes).c_str(), GetLastError());
    return 1;
  }
  const uint64_t ram0 = available_ram(), commit0 = available_commit();
  for (uint64_t p = 0; p < kPages; ++p) {
    auto* w = reinterpret_cast<uint32_t*>(own + p * kPage);
    for (uint64_t at = 0; at < kPage; at += 4) w[at / 4] = pattern(p, at);
  }
  // The title's views touch every page too (resident in each view's working set, as the title's
  // pages are).
  uint64_t sum = 0;
  for (uint64_t p = 0; p < kPages; ++p) sum += v0[p * kPage] + v1[p * kPage + 4096];
  const uint64_t ram1 = available_ram(), commit1 = available_commit();
  std::printf("  %s committed and written: available RAM %s less, commit %s less; resident: our view %s, the title's %s and %s\n",
              format_bytes(kBytes).c_str(), format_bytes(ram0 > ram1 ? ram0 - ram1 : 0).c_str(),
              format_bytes(commit0 > commit1 ? commit0 - commit1 : 0).c_str(), format_bytes(resident(own, kBytes)).c_str(),
              format_bytes(resident(v0, kBytes)).c_str(), format_bytes(resident(v1, kBytes)).c_str());

  // Home on the card: each page's bytes written into its card page (as storage would write them).
  auto t0 = std::chrono::steady_clock::now();
  std::memcpy(home, own, kBytes);
  std::printf("  copied to the card: %.1f us a page\n", seconds_since(t0) * 1e6 / kPages);

  // Given back: DiscardVirtualMemory through our view, then every view of the title NOACCESS.
  t0 = std::chrono::steady_clock::now();
  DWORD discard_error = 0;
  for (uint64_t p = 0; p < kPages; ++p) {
    if (const DWORD e = DiscardVirtualMemory(own + p * kPage, kPage); e && !discard_error) discard_error = e;
  }
  const double discard_s = seconds_since(t0);
  t0 = std::chrono::steady_clock::now();
  DWORD protect_error = 0;
  for (uint64_t p = 0; p < kPages; ++p) {
    DWORD old = 0;
    for (uint8_t* v : {v0, v1}) {
      if (!VirtualProtect(v + p * kPage, kPage, PAGE_NOACCESS, &old) && !protect_error) protect_error = GetLastError();
    }
  }
  const double protect_s = seconds_since(t0);
  Sleep(500);  // the system's lists settle
  const uint64_t ram2 = available_ram(), commit2 = available_commit();
  std::printf("  DiscardVirtualMemory: %.1f us a page (error %lu); NOACCESS on 2 views: %.1f us a page (error %lu)\n", discard_s * 1e6 / kPages,
              discard_error, protect_s * 1e6 / kPages, protect_error);
  std::printf("  given back: available RAM %s more, commit %s more; resident: our view %s, the title's %s and %s\n",
              format_bytes(ram2 > ram1 ? ram2 - ram1 : 0).c_str(), format_bytes(commit2 > commit1 ? commit2 - commit1 : 0).c_str(),
              format_bytes(resident(own, kBytes)).c_str(), format_bytes(resident(v0, kBytes)).c_str(), format_bytes(resident(v1, kBytes)).c_str());

  // Touched: every page faults back once (a read through the title's first view), then every byte
  // is checked through both views.
  g_homes.views[0] = v0;
  g_homes.views[1] = v1;
  g_homes.own = own;
  g_homes.home = home;
  PVOID handler = AddVectoredExceptionHandler(1, fault_back);
  t0 = std::chrono::steady_clock::now();
  for (uint64_t p = 0; p < kPages; ++p) sum += *reinterpret_cast<volatile uint8_t*>(v0 + p * kPage + 64);
  const double touch_s = seconds_since(t0);
  uint64_t wrong = 0;
  for (uint64_t p = 0; p < kPages; ++p) {
    const auto* a = reinterpret_cast<const uint32_t*>(v0 + p * kPage);
    const auto* b = reinterpret_cast<const uint32_t*>(v1 + p * kPage);
    for (uint64_t at = 0; at < kPage; at += 4) wrong += (a[at / 4] != pattern(p, at)) + (b[at / 4] != pattern(p, at));
  }
  RemoveVectoredExceptionHandler(handler);
  const uint64_t ram3 = available_ram();
  std::printf("  faulted back: %llu faults, %.1f us a page in the handler (%.1f us a page in all); words wrong %llu%s\n",
              static_cast<unsigned long long>(g_homes.faults.load()), us(static_cast<double>(g_homes.ticks.load())) / kPages,
              touch_s * 1e6 / kPages, static_cast<unsigned long long>(wrong), g_homes.failed ? " (a protection change failed)" : "");
  std::printf("  after: available RAM %s less than given back; resident: our view %s, the title's %s and %s\n",
              format_bytes(ram2 > ram3 ? ram2 - ram3 : 0).c_str(), format_bytes(resident(own, kBytes)).c_str(),
              format_bytes(resident(v0, kBytes)).c_str(), format_bytes(resident(v1, kBytes)).c_str());
  // Given back in batches, with every view resident (the title's views of a page it touched are):
  // a view's resident page stays in RAM whatever another view does, so each way first takes the
  // range out of the title's views' working sets (VirtualUnlock on memory not locked), then gives it
  // back through our view: DiscardVirtualMemory or MEM_RESET, over runs of 1, 16 and all pages.
  const auto refill = [&] {
    for (uint64_t p = 0; p < kPages; ++p) {
      for (uint64_t at = 0; at < kPage; at += 4096) {
        own[p * kPage + at] = static_cast<uint8_t>(at);
        sum += *reinterpret_cast<volatile uint8_t*>(v0 + p * kPage + at) + *reinterpret_cast<volatile uint8_t*>(v1 + p * kPage + at);
      }
    }
  };
  for (const bool reset : {false, true}) {
    for (const uint64_t run : {uint64_t{1}, uint64_t{16}, kPages}) {
      refill();
      Sleep(300);
      const uint64_t before = available_ram();
      const uint64_t r0 = resident(own, kBytes) + resident(v0, kBytes) + resident(v1, kBytes);
      t0 = std::chrono::steady_clock::now();
      for (uint64_t p = 0; p < kPages; p += run) {
        VirtualUnlock(v0 + p * kPage, run * kPage);
        VirtualUnlock(v1 + p * kPage, run * kPage);
        if (reset) {
          VirtualAlloc(own + p * kPage, run * kPage, MEM_RESET, PAGE_READWRITE);
          VirtualUnlock(own + p * kPage, run * kPage);
        } else {
          DiscardVirtualMemory(own + p * kPage, run * kPage);
        }
      }
      const double s = seconds_since(t0);
      Sleep(500);
      const uint64_t after = available_ram();
      std::printf("  %s over %llu pages a call: %.1f us a page; resident in the 3 views %s -> %s; available RAM %s more\n",
                  reset ? "VirtualUnlock + MEM_RESET" : "VirtualUnlock + DiscardVirtualMemory", static_cast<unsigned long long>(run), s * 1e6 / kPages,
                  format_bytes(r0).c_str(), format_bytes(resident(own, kBytes) + resident(v0, kBytes) + resident(v1, kBytes)).c_str(),
                  format_bytes(after > before ? after - before : 0).c_str());
    }
  }
  (void)sum;
  UnmapViewOfFile(v1);
  UnmapViewOfFile(v0);
  UnmapViewOfFile(own);
  CloseHandle(section);
  return wrong || discard_error || protect_error || g_homes.failed ? 1 : 0;
}

}  // namespace am::probe

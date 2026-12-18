// am-bcpack: the BCPack decoder's bench. Decodes the streams a run recorded (AMERICAS_BCPACK_DUMP,
// dstorage.cpp) with ours, times it, and, given the GDK's BCPack.dll, decodes them with its
// BCPackDecompress too: its time, and every stream compared byte for byte with ours.
//
//   am-bcpack <dump file> [tables.bin] [BCPack.dll]
//
// AM_BCPACK_PROFILE=1: our decoding thread sampled every ~0.5 ms; the samples by function (from
// the exe's PDB), then the hottest instruction addresses (offsets in the exe), for dumpbin /disasm.
//
// tables.bin defaults to C:\Project Americas\tools\bcpack\tables.bin; without a DLL only ours runs.

#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "formats/bcpack.h"

namespace {

struct Stream {
  int bc = 0;
  std::vector<uint8_t> packed;
  size_t size = 0;
};

std::vector<uint8_t> read_file(const char* path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: am-bcpack <dump file> [tables.bin] [BCPack.dll]\n");
    return 2;
  }
  const std::vector<uint8_t> dump = read_file(argv[1]);
  std::vector<Stream> streams;
  for (size_t at = 0; at + 12 <= dump.size();) {
    uint32_t head[3];
    std::memcpy(head, dump.data() + at, sizeof head);
    at += sizeof head;
    if (at + head[1] > dump.size()) break;
    streams.push_back({static_cast<int>(head[0]), std::vector<uint8_t>(dump.begin() + static_cast<std::ptrdiff_t>(at),
                                                                         dump.begin() + static_cast<std::ptrdiff_t>(at + head[1])),
                       head[2]});
    at += head[1];
  }
  const std::vector<uint8_t> table_bytes = read_file(argc > 2 ? argv[2] : "C:\\Project Americas\\tools\\bcpack\\tables.bin");
  std::string error;
  const auto tables = am::formats::bcpack::Tables::load(table_bytes, error);
  if (!tables) {
    std::fprintf(stderr, "tables: %s\n", error.c_str());
    return 1;
  }
  uint64_t packed = 0, blocks = 0;
  size_t by_bc[8] = {};
  for (const Stream& s : streams) {
    packed += s.packed.size();
    blocks += s.size;
    if (s.bc > 0 && s.bc < 8) ++by_bc[s.bc];
  }
  std::printf("%zu streams, %.1f MiB packed, %.1f MiB of blocks (BC1 %zu, BC3 %zu, BC4 %zu, BC5 %zu, BC6H %zu, BC7 %zu)\n", streams.size(),
              packed / 1048576.0, blocks / 1048576.0, by_bc[1], by_bc[3], by_bc[4], by_bc[5], by_bc[6], by_bc[7]);
  // The profile (AM_BCPACK_PROFILE): instruction pointers of this thread, sampled.
  std::atomic<bool> profiling{GetEnvironmentVariableA("AM_BCPACK_PROFILE", nullptr, 0) != 0};
  // Preallocated: the sampler must not allocate while the sampled thread may hold the heap's lock.
  std::vector<uint64_t> samples(1 << 22);
  std::atomic<size_t> taken{0};
  std::thread sampler;
  if (profiling) {
    HANDLE self = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, THREAD_ALL_ACCESS, FALSE, 0);
    sampler = std::thread([&, self] {
      const uint64_t base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
      while (profiling) {
        Sleep(1);
        if (SuspendThread(self) == static_cast<DWORD>(-1)) break;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL;
        const bool got = GetThreadContext(self, &c) != 0;
        ResumeThread(self);
        if (got && taken < samples.size()) samples[taken++] = c.Rip - base;
      }
    });
  }
  std::vector<std::vector<uint8_t>> ours(streams.size());
  size_t failed = 0;
  double best = 1e30;
  uint64_t best_cycles = UINT64_MAX;  // the thread's own (QueryThreadCycleTime): not its time descheduled
  for (int rep = 0; rep < 3; ++rep) {
    const double t0 = now_s();
    ULONG64 c0 = 0, c1 = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c0);
    for (size_t k = 0; k < streams.size(); ++k) {
      ours[k].assign(streams[k].size, 0);
      if (am::formats::bcpack::decode(streams[k].bc, streams[k].packed, ours[k], *tables) != am::formats::bcpack::Status::Ok) {
        if (rep == 0) ++failed;
        ours[k].clear();
      }
    }
    best = std::min(best, now_s() - t0);
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    best_cycles = std::min<uint64_t>(best_cycles, c1 - c0);
  }
  std::printf("ours: %.3f s (%.1f MiB/s of blocks), %.2f cycles a block byte, %zu failed\n", best, blocks / 1048576.0 / best,
              static_cast<double>(best_cycles) / blocks, failed);
  if (sampler.joinable()) {
    profiling = false;
    sampler.join();
    std::map<uint64_t, uint64_t> hits;
    for (size_t k = 0; k < taken; ++k) ++hits[samples[k]];
    std::vector<std::pair<uint64_t, uint64_t>> top(hits.begin(), hits.end());
    std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    uint64_t all = 0;
    for (const auto& [at, n] : top) all += n;
    // By function: inlined code counts as the function it was inlined into.
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    if (SymInitialize(GetCurrentProcess(), nullptr, TRUE)) {
      const uint64_t image = reinterpret_cast<uint64_t>(GetModuleHandleA(nullptr));
      std::map<std::string, uint64_t> by_function;
      alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];
      for (const auto& [at, n] : top) {
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 displacement = 0;
        by_function[SymFromAddr(GetCurrentProcess(), image + at, &displacement, symbol) ? std::string(symbol->Name) : "?"] += n;
      }
      std::vector<std::pair<std::string, uint64_t>> functions(by_function.begin(), by_function.end());
      std::sort(functions.begin(), functions.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
      for (size_t k = 0; k < functions.size() && k < 20; ++k) {
        std::printf("  %5.1f%%  %s\n", 100.0 * functions[k].second / all, functions[k].first.c_str());
      }
      // By source line (inlined code: its own line).
      SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
      std::map<std::string, uint64_t> by_line;
      for (const auto& [at, n] : top) {
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof line;
        DWORD displacement = 0;
        std::string key = "?";
        if (SymGetLineFromAddr64(GetCurrentProcess(), image + at, &displacement, &line)) {
          const char* file = std::strrchr(line.FileName, '\\');
          key = std::string(file ? file + 1 : line.FileName) + ":" + std::to_string(line.LineNumber);
        }
        by_line[key] += n;
      }
      std::vector<std::pair<std::string, uint64_t>> lines(by_line.begin(), by_line.end());
      std::sort(lines.begin(), lines.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
      for (size_t k = 0; k < lines.size() && k < 40; ++k) std::printf("  %5.1f%%  %s\n", 100.0 * lines[k].second / all, lines[k].first.c_str());
      SymCleanup(GetCurrentProcess());
    }
    for (size_t k = 0; k < top.size() && k < 30; ++k) std::printf("  +0x%llx %llu (%.1f%%)\n", static_cast<unsigned long long>(top[k].first),
                                                                    static_cast<unsigned long long>(top[k].second), 100.0 * top[k].second / all);
  }
  if (argc <= 3) return 0;
  HMODULE m = LoadLibraryA(argv[3]);
  using Decompress = HRESULT(__cdecl*)(size_t, void*, size_t, const void*, size_t);
  const auto gdk = m ? reinterpret_cast<Decompress>(GetProcAddress(m, "BCPackDecompress")) : nullptr;
  if (!gdk) {
    std::fprintf(stderr, "no BCPackDecompress in %s\n", argv[3]);
    return 1;
  }
  std::vector<uint8_t> theirs;
  size_t differ = 0, gdk_failed = 0;
  double gdk_s = 0;
  for (size_t k = 0; k < streams.size(); ++k) {
    const Stream& s = streams[k];
    theirs.assign(s.size, 0);
    const double t0 = now_s();
    const HRESULT hr = gdk(static_cast<size_t>(s.bc), theirs.data(), s.size, s.packed.data(), s.packed.size());
    gdk_s += now_s() - t0;
    if (FAILED(hr)) {
      ++gdk_failed;
      continue;
    }
    if (ours[k] != theirs) {
      if (differ++ < 8) std::printf("stream %zu (BC%d, %zu -> %zu bytes) differs\n", k, s.bc, s.packed.size(), s.size);
    }
  }
  std::printf("the GDK's: %.3f s (%.1f MiB/s of blocks), %zu failed; streams that differ from ours: %zu\n", gdk_s, blocks / 1048576.0 / gdk_s,
              gdk_failed, differ);
  return differ ? 1 : 0;
}

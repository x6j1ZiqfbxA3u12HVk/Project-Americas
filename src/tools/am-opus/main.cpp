// am-opus: the Opus decoder's bench. Decodes the streams a run recorded (AMERICAS_OPUS_DUMP,
// audio_streams.cpp) as the console's decoder (xapu) is asked them: each stream's decoder made at
// its activation, reset and fed its packets in order. Prints the time a packet (CPU cycles of this
// thread), what the packets are (mode, bandwidth, length, channels), how many decode to silence,
// how many repeat a stream's start already decoded (from an activation or reset, the same packets),
// and a hash of every decoded sample: two builds of the decoder give the same hash only when their
// output is the same. Then the same through the decode cache (audio::OpusDecodeCache): its time,
// what it served, and its hash, which must be the plain decoding's.
//
//   am-opus <dump>

#include <windows.h>

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "audio/opus_cache.h"

namespace {

constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3, kReset = 5;
constexpr int kMaxFrames = 5760;

struct Record {
  uint32_t kind, stream, value;
  const uint8_t* bytes;
};

// A stream's start, for the statistics: the hash of its packets since activation or reset, and
// whether it is still on a start some stream had before.
struct Stream {
  int channels = 0;
  uint64_t prefix = 0;
  bool fresh = true;
};

uint64_t fnv(uint64_t h, const void* data, size_t n) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

uint64_t cycles() {
  ULONG64 c = 0;
  QueryThreadCycleTime(GetCurrentThread(), &c);
  return c;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: am-opus <dump>\n");
    return 2;
  }
  FILE* f = nullptr;
  if (fopen_s(&f, argv[1], "rb") != 0 || !f) {
    std::fprintf(stderr, "am-opus: %s not opened\n", argv[1]);
    return 1;
  }
  std::vector<uint8_t> data;
  for (uint8_t buf[1 << 16];;) {
    const size_t n = std::fread(buf, 1, sizeof buf, f);
    if (!n) break;
    data.insert(data.end(), buf, buf + n);
  }
  std::fclose(f);
  std::vector<Record> records;
  for (size_t at = 0; at + 12 <= data.size();) {
    Record r{};
    std::memcpy(&r.kind, &data[at], 12);
    at += 12;
    if (r.kind == kProcess) {
      if (at + r.value > data.size()) break;
      r.bytes = &data[at];
      at += r.value;
    }
    records.push_back(r);
  }
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  // Plain decoding (with its statistics), then through the decode cache (audio::OpusStream, as the
  // runtime decodes): the two hashes match when the cache gives the decoder's output.
  struct Pass {
    uint64_t total = 0, packets = 0, hash = 0xcbf29ce484222325ull, served = 0, caught_up = 0;
    size_t cache_bytes = 0, cache_entries = 0;
  };
  std::vector<float> pcm(size_t{kMaxFrames} * 2);
  uint64_t frames = 0, refused = 0, silent = 0, repeated = 0, bytes = 0, activations = 0, resets = 0;
  uint64_t by_mode[3] = {}, by_mode_cycles[3] = {}, by_channels[3] = {}, by_band[5] = {};
  std::map<int, uint64_t> by_size;
  std::vector<uint64_t> each;
  each.reserve(records.size());
  const auto run = [&](bool cached) {
    Pass pass;
    am::audio::OpusDecodeCache cache;
    std::unordered_map<uint32_t, am::audio::OpusStream> streams;
    std::unordered_map<uint32_t, Stream> starts_of;
    std::unordered_set<uint64_t> starts;  // the prefix hash of every stream start seen
    for (const Record& r : records) {
      if (r.kind == kActivate) {
        streams[r.stream].open(static_cast<int>(r.value));
        starts_of[r.stream] = Stream{static_cast<int>(r.value), 0xcbf29ce484222325ull, true};
        activations += !cached;
      } else if (r.kind == kDeactivate) {
        streams.erase(r.stream);
      } else if (r.kind == kReset) {
        if (const auto it = streams.find(r.stream); it != streams.end() && it->second.is_open()) {
          it->second.reset();
          starts_of[r.stream].prefix = 0xcbf29ce484222325ull;
          starts_of[r.stream].fresh = true;
          resets += !cached;
        }
      } else if (r.kind == kProcess) {
        const auto it = streams.find(r.stream);
        if (it == streams.end() || !it->second.is_open()) continue;
        am::audio::OpusStream& s = it->second;
        const uint64_t t0 = cycles();
        const uint64_t served = s.served(), caught_up = s.caught_up();
        const int n = s.decode(r.bytes, r.value, pcm.data(), cached ? &cache : nullptr);
        pass.served += s.served() - served;
        pass.caught_up += s.caught_up() - caught_up;
        const uint64_t t = cycles() - t0;
        pass.total += t;
        ++pass.packets;
        if (n > 0) pass.hash = fnv(pass.hash, pcm.data(), size_t(n) * s.channels() * 4);
        if (cached) continue;
        each.push_back(t);
        bytes += r.value;
        if (n < 0) {
          ++refused;
          continue;
        }
        frames += static_cast<uint64_t>(n);
        float peak = 0;
        for (int i = 0; i < n * s.channels(); ++i) peak = std::max(peak, std::fabs(pcm[i]));
        if (peak < 1.0f / 32768) ++silent;
        const int config = r.value ? r.bytes[0] >> 3 : 0;
        const int mode = config < 12 ? 0 : config < 16 ? 1 : 2;  // SILK, hybrid, CELT
        ++by_mode[mode];
        by_mode_cycles[mode] += t;
        ++by_channels[s.channels()];
        const int band = opus_packet_get_bandwidth(r.bytes) - OPUS_BANDWIDTH_NARROWBAND;
        if (band >= 0 && band < 5) ++by_band[band];
        ++by_size[std::min(400, int(r.value) / 20 * 20)];
        Stream& st = starts_of[r.stream];
        st.prefix = fnv(st.prefix, r.bytes, r.value);
        if (st.fresh && !starts.insert(st.prefix).second) ++repeated;
        else st.fresh = false;
      }
    }
    pass.cache_bytes = cache.bytes();
    pass.cache_entries = cache.entries();
    return pass;
  };
  const Pass plain = run(false);
  const Pass cached = run(true);
  const uint64_t packets = plain.packets, total = plain.total;
  std::sort(each.begin(), each.end());
  auto pct = [&](double q) { return each.empty() ? 0.0 : double(each[size_t(q * (each.size() - 1))]); };
  std::printf("%zu records, %llu activations, %llu resets, %llu packets (%llu refused), %.1f s of audio, %.1f bytes a packet\n",
              records.size(), activations, resets, packets, refused, frames / 48000.0, packets ? double(bytes) / packets : 0.0);
  std::printf("decode: %.0f cycles a packet (median %.0f, 90%% %.0f, 99%% %.0f), %.3f Gcycles in all\n",
              packets ? double(total) / packets : 0.0, pct(0.5), pct(0.9), pct(0.99), total / 1e9);
  const char* modes[] = {"SILK", "hybrid", "CELT"};
  for (int m = 0; m < 3; ++m) {
    if (by_mode[m]) std::printf("  %-6s %8llu packets, %.0f cycles each\n", modes[m], by_mode[m], double(by_mode_cycles[m]) / by_mode[m]);
  }
  std::printf("  mono %llu, stereo %llu; bandwidth NB %llu MB %llu WB %llu SWB %llu FB %llu\n", by_channels[1], by_channels[2],
              by_band[0], by_band[1], by_band[2], by_band[3], by_band[4]);
  std::printf("  sizes:");
  for (const auto& [size, count] : by_size) std::printf(" %d-%d:%llu", size, size + 19, count);
  std::printf("\nsilent packets (peak under 1/32768): %llu (%.1f%%); packets on a start decoded before: %llu (%.1f%%)\n", silent,
              packets ? 100.0 * silent / packets : 0.0, repeated, packets ? 100.0 * repeated / packets : 0.0);
  std::printf("output hash %016llx\n", plain.hash);
  std::printf("cached: %.3f Gcycles (%.1f%% of plain), %.1f%% of the packets from the cache, %.1f%% "
              "decoded again, cache %.1f MiB in %zu entries; output hash %016llx (%s)\n",
              cached.total / 1e9, total ? 100.0 * cached.total / total : 0.0, packets ? 100.0 * cached.served / packets : 0.0,
              packets ? 100.0 * cached.caught_up / packets : 0.0, cached.cache_bytes / 1048576.0, cached.cache_entries, cached.hash,
              cached.hash == plain.hash ? "the same" : "DIFFERENT");
  return 0;
}

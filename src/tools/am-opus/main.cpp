// am-opus: the Opus decoder's bench. Decodes the streams a run recorded (AMERICAS_OPUS_DUMP,
// audio_streams.cpp) as the console's decoder (xapu) is asked them: each stream's decoder made at
// its activation, reset and fed its packets in order. Prints the time a packet (CPU cycles of this
// thread), what the packets are (mode, bandwidth, length, channels), how many decode to silence,
// how many repeat a stream's start already decoded (from an activation or reset, the same packets),
// and a hash of every decoded sample: two builds of the decoder give the same hash only when their
// output is the same.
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

namespace {

constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3, kReset = 5;
constexpr int kMaxFrames = 5760;

struct Record {
  uint32_t kind, stream, value;
  const uint8_t* bytes;
};

struct Free {
  void operator()(OpusDecoder* d) const { opus_decoder_destroy(d); }
};
struct Stream {
  int channels = 0;
  std::unique_ptr<OpusDecoder, Free> decoder;
  uint64_t prefix = 0;  // hash of the packets since activation or reset
  bool fresh = true;    // still on a start some stream had before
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
  std::unordered_map<uint32_t, Stream> streams;
  std::unordered_set<uint64_t> starts;  // (packet count, prefix hash) of every stream start seen
  std::vector<float> pcm(size_t{kMaxFrames} * 2);
  uint64_t packets = 0, frames = 0, refused = 0, silent = 0, repeated = 0, bytes = 0, total = 0, hash = 0xcbf29ce484222325ull;
  uint64_t by_mode[3] = {}, by_mode_cycles[3] = {}, by_channels[3] = {}, by_band[5] = {}, activations = 0, resets = 0;
  std::map<int, uint64_t> by_size;
  std::vector<uint64_t> each;
  each.reserve(records.size());
  for (const Record& r : records) {
    Stream& s = streams[r.stream];
    if (r.kind == kActivate) {
      int err = 0;
      s.channels = static_cast<int>(r.value);
      s.decoder.reset(opus_decoder_create(48000, s.channels, &err));
      s.prefix = 0xcbf29ce484222325ull;
      s.fresh = true;
      ++activations;
    } else if (r.kind == kDeactivate) {
      s = Stream{};
    } else if (r.kind == kReset && s.decoder) {
      opus_decoder_ctl(s.decoder.get(), OPUS_RESET_STATE);
      s.prefix = 0xcbf29ce484222325ull;
      s.fresh = true;
      ++resets;
    } else if (r.kind == kProcess && s.decoder) {
      const uint64_t t0 = cycles();
      const int n = opus_decode_float(s.decoder.get(), r.bytes, static_cast<opus_int32>(r.value), pcm.data(), kMaxFrames, 0);
      const uint64_t t = cycles() - t0;
      total += t;
      each.push_back(t);
      ++packets;
      bytes += r.value;
      if (n < 0) {
        ++refused;
        continue;
      }
      frames += static_cast<uint64_t>(n);
      hash = fnv(hash, pcm.data(), size_t(n) * s.channels * 4);
      float peak = 0;
      for (int i = 0; i < n * s.channels; ++i) peak = std::max(peak, std::fabs(pcm[i]));
      if (peak < 1.0f / 32768) ++silent;
      const int config = r.value ? r.bytes[0] >> 3 : 0;
      const int mode = config < 12 ? 0 : config < 16 ? 1 : 2;  // SILK, hybrid, CELT
      ++by_mode[mode];
      by_mode_cycles[mode] += t;
      ++by_channels[s.channels];
      const int band = opus_packet_get_bandwidth(r.bytes) - OPUS_BANDWIDTH_NARROWBAND;
      if (band >= 0 && band < 5) ++by_band[band];
      ++by_size[std::min(400, int(r.value) / 20 * 20)];
      s.prefix = fnv(s.prefix, r.bytes, r.value);
      const uint64_t key = s.prefix * 31 + 1;
      if (s.fresh && !starts.insert(key).second) ++repeated;
      else s.fresh = false;
    }
  }
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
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
  std::printf("output hash %016llx\n", hash);
  return 0;
}

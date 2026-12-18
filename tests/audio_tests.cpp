// The console's audio units in software: the XAPU's rate converter, Opus through xapu.dll's entry
// points as the title drives them (connect, activate, process, dequeue), XMA2's packets and
// frames, and the XDSP's convolution.

#include <windows.h>

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <vector>

#include "audio/opus_cache.h"
#include "audio/convolution.h"
#include "audio/rate_converter.h"
#include "audio/xma.h"
#include "runtime/hle/registry.h"
#include "test.h"

namespace {

using am::audio::RateConverter;

std::vector<float> sine(double hz, size_t frames, uint32_t channels, double rate = 48000, float level = 0.5f) {
  std::vector<float> s(frames * channels);
  for (size_t i = 0; i < frames; ++i)
    for (uint32_t c = 0; c < channels; ++c) s[i * channels + c] = level * float(std::sin(2 * std::numbers::pi * hz * double(i) / rate));
  return s;
}

// The level of `hz` in a mono signal (Goertzel), as a sine's amplitude.
double level_at(const std::vector<float>& x, size_t from, size_t to, double hz, double rate = 48000) {
  const double w = 2 * std::numbers::pi * hz / rate, k = 2 * std::cos(w);
  double s1 = 0, s2 = 0;
  for (size_t i = from; i < to; ++i) {
    const double s0 = x[i] + k * s1 - s2;
    s2 = s1;
    s1 = s0;
  }
  const double power = s1 * s1 + s2 * s2 - k * s1 * s2;
  return 2 * std::sqrt(std::max(0.0, power)) / double(to - from);
}

double rms(const std::vector<float>& x, size_t from, size_t to) {
  double sum = 0;
  for (size_t i = from; i < to; ++i) sum += double(x[i]) * x[i];
  return std::sqrt(sum / double(to - from));
}

std::vector<float> convert_all(RateConverter& rc, const std::vector<float>& in, float pitch, float ramp = 0) {
  rc.push(in.data(), in.size() / rc.channels());
  rc.run(pitch, ramp);
  std::vector<float> out(rc.pending_output() * rc.channels());
  rc.take(out.data(), nullptr, rc.pending_output());
  return out;
}

}  // namespace

TEST_CASE(rate_converter_passes_its_input_through_at_pitch_one) {
  RateConverter rc(2, 1.0f);
  const std::vector<float> in = sine(997, 4000, 2);
  const std::vector<float> out = convert_all(rc, in, 1.0f);
  // All but the last 8 frames, which wait for the input that follows them.
  CHECK(out.size() == (4000 - 8) * 2);
  bool same = true;
  for (size_t i = 0; i < out.size(); ++i) same = same && out[i] == in[i];
  CHECK(same);
  CHECK(rc.pending_input() == 8);
}

TEST_CASE(rate_converter_moves_a_tone_by_its_pitch) {
  for (const float pitch : {0.5f, 2.0f, 1.5f}) {
    RateConverter rc(1, pitch);
    const std::vector<float> out = convert_all(rc, sine(1000, 48000, 1), pitch);
    const size_t n = out.size();
    CHECK(n > 1000);
    // The tone moved to 1000 * pitch Hz at its level, and nothing is left at 1 kHz.
    const double moved = level_at(out, 200, n - 200, 1000.0 * pitch);
    CHECK(std::fabs(moved - 0.5) < 0.01);
    CHECK(level_at(out, 200, n - 200, 1000.0) < 0.005);
  }
}

TEST_CASE(rate_converter_does_not_alias_above_the_output_nyquist) {
  // 18 kHz at a pitch of 2 would land at 36 kHz, past 24 kHz: it must be filtered out, not folded
  // to 12 kHz.
  RateConverter rc(1, 2.0f);
  const std::vector<float> out = convert_all(rc, sine(18000, 48000, 1), 2.0f);
  CHECK(rms(out, 200, out.size() - 200) < 0.005);
  // 8 kHz at a pitch of 2 (16 kHz) passes.
  RateConverter pass(1, 2.0f);
  const std::vector<float> kept = convert_all(pass, sine(8000, 48000, 1), 2.0f);
  CHECK(std::fabs(level_at(kept, 200, kept.size() - 200, 16000) - 0.5) < 0.02);
}

TEST_CASE(rate_converter_ramps_its_pitch_per_output_frame) {
  RateConverter rc(1, 1.0f);
  std::vector<float> in(4000, 0.0f);
  rc.push(in.data(), in.size());
  rc.run(2.0f, 0.001f);
  CHECK(rc.pitch() == 2.0f);  // 1000 output frames reach it
  RateConverter slow(1, 1.0f);
  slow.push(in.data(), 100);
  slow.run(2.0f, 0.001f);
  CHECK(slow.pitch() > 1.05f && slow.pitch() < 1.1f);  // 92 output frames: 1.092
  // Below the smallest ramp the pitch stays where it is (XApuDecodeConvertCommand).
  RateConverter held(1, 1.0f);
  held.push(in.data(), in.size());
  held.run(2.0f, 1e-7f);
  CHECK(held.pitch() == 1.0f);
}

namespace {

#pragma pack(push, 1)
struct ConnectInput {
  uint32_t process, streams, commands_per_stream, memory, frames_per_output, options;
};
struct ConnectOutput {
  void* memory;
  HANDLE result_event;
};
struct CommandId {
  uint32_t kind, stream, sequence, options;
  uint64_t context;
};
struct Activate {
  CommandId id;
  uint32_t channels, init_length;
  const void* init;
  float start_pitch;
  uint32_t processing_length;
  void* processing;
};
struct Process {
  CommandId id;
  float pitch_ramp, target_pitch;
  uint32_t first_frame, frame_count, input_length;
  const uint8_t* input;
  uint32_t output_length;
  uint8_t* output;
};
struct ApuResult {
  CommandId id;
  uint32_t state;
  uint64_t state_data, usec;
  HRESULT error;
  uint32_t frames, output_length;
  uint8_t* output;
  float pitch;
  uint32_t input_length;
  const uint8_t* input;
};
#pragma pack(pop)

struct Xapu {
  HRESULT(WINAPI* connect)(const ConnectInput*, ConnectOutput*, void**);
  HRESULT(WINAPI* disconnect)(void*);
  HRESULT(WINAPI* enqueue)(void*, const CommandId*, UINT32*);
  HRESULT(WINAPI* dequeue)(void*, ApuResult*);
};

Xapu xapu() {
  const am::rt::hle::Registry registry;
  Xapu x{};
  x.connect = reinterpret_cast<decltype(x.connect)>(registry.find("xapu.dll", "XApuConnect")->address);
  x.disconnect = reinterpret_cast<decltype(x.disconnect)>(registry.find("xapu.dll", "XApuDisconnect")->address);
  x.enqueue = reinterpret_cast<decltype(x.enqueue)>(registry.find("xapu.dll", "XApuEnqueueCommand")->address);
  x.dequeue = reinterpret_cast<decltype(x.dequeue)>(registry.find("xapu.dll", "XApuDequeueResult")->address);
  return x;
}

// 20 ms Opus packets of a 440 Hz stereo tone.
std::vector<std::vector<uint8_t>> opus_packets(size_t count) {
  int err = 0;
  OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
  const std::vector<float> pcm = sine(440, 960 * count, 2);
  std::vector<std::vector<uint8_t>> packets;
  for (size_t i = 0; i < count; ++i) {
    std::vector<uint8_t> p(1500);
    const int n = opus_encode_float(enc, pcm.data() + i * 960 * 2, 960, p.data(), int(p.size()));
    p.resize(size_t(std::max(n, 0)));
    packets.push_back(p);
  }
  opus_encoder_destroy(enc);
  return packets;
}

}  // namespace

// The decode cache gives each packet the output plain decoding gives: a sound played three times
// (the third from the cache), a fourth play that leaves the cached path part way (its decoder
// decodes what it skipped), and a reset.
TEST_CASE(opus_decode_cache_output_is_the_decoders) {
  const std::vector<std::vector<uint8_t>> sound = opus_packets(12);
  std::vector<std::vector<uint8_t>> other(sound.size());  // the same packets in another order
  for (size_t i = 0; i < sound.size(); ++i) other[i] = sound[(i + 3) % sound.size()];
  am::audio::OpusDecodeCache cache;
  am::audio::OpusStream cached, plain;
  CHECK(cached.open(2) && plain.open(2));
  std::vector<float> a(size_t{am::audio::OpusStream::kMaxFrames} * 2), b(a.size());
  bool same = true;
  const auto play = [&](const std::vector<std::vector<uint8_t>>& packets, size_t from_other) {
    cached.reset();
    plain.reset();
    for (size_t i = 0; i < packets.size(); ++i) {
      const std::vector<uint8_t>& p = i >= from_other ? other[i] : packets[i];
      const int n = cached.decode(p.data(), p.size(), a.data(), &cache), m = plain.decode(p.data(), p.size(), b.data(), nullptr);
      same = same && n == m && n == 960 && std::memcmp(a.data(), b.data(), size_t(n) * 2 * sizeof(float)) == 0;
    }
  };
  play(sound, SIZE_MAX);
  play(sound, SIZE_MAX);
  CHECK(cached.served() == 0);
  play(sound, SIZE_MAX);
  CHECK(cached.served() == sound.size());
  play(sound, 7);  // the first 7 from the cache, then off it
  CHECK(same);
  CHECK(cached.served() == sound.size() + 7 && cached.caught_up() == 7);
  CHECK(cache.entries() == sound.size() && cache.bytes() > sound.size() * 960 * 2 * sizeof(float));
}

TEST_CASE(xapu_decodes_opus_as_the_title_drives_it) {
  const Xapu x = xapu();
  const ConnectInput in{1, 4, 2, 4 * 2 * (1536 + 960 * 2 * 4), 0, 0};
  ConnectOutput out{};
  void* c = nullptr;
  CHECK(x.connect(&in, &out, &c) == S_OK && c && out.memory);
  uint8_t* mem = static_cast<uint8_t*>(out.memory);
  Activate a{};
  a.id = {1, 0, 0, 0, 0};
  a.channels = 2;
  CHECK(x.enqueue(c, &a.id, nullptr) == S_OK);
  ApuResult r{};
  CHECK(x.dequeue(c, &r) == S_OK && r.error == S_OK);
  CHECK(x.dequeue(c, &r) == static_cast<HRESULT>(0x8AC81001));  // nothing pending
  std::vector<float> left;
  for (const auto& packet : opus_packets(25)) {
    std::memcpy(mem, packet.data(), packet.size());
    Process p{};
    p.id = {3, 0, 1, 0, 0};
    p.frame_count = 0xFFFFFFFF;
    p.input = mem;
    p.input_length = uint32_t(packet.size());
    p.output = mem + 1536;
    p.output_length = 960 * 2 * 4;
    CHECK(x.enqueue(c, &p.id, nullptr) == S_OK);
    CHECK(x.dequeue(c, &r) == S_OK && r.error == S_OK && r.frames == 960 && r.output == p.output);
    for (uint32_t i = 0; i < r.frames; ++i) {
      float v;
      std::memcpy(&v, p.output + i * 8, 4);
      left.push_back(v);
    }
  }
  // The tone, at its level, past Opus's start-up.
  CHECK(std::fabs(level_at(left, 4800, left.size(), 440) - 0.5) < 0.05);
  // A packet libopus refuses comes back as a bad packet, not silence.
  Process bad{};
  bad.id = {3, 0, 2, 0, 0};
  bad.frame_count = 0xFFFFFFFF;
  std::memset(mem, 0xFF, 8);
  bad.input = mem;
  bad.input_length = 8;
  bad.output = mem + 1536;
  bad.output_length = 960 * 2 * 4;
  CHECK(x.enqueue(c, &bad.id, nullptr) == S_OK);
  CHECK(x.dequeue(c, &r) == S_OK && r.error == static_cast<HRESULT>(0x8AC81008));
  CHECK(x.disconnect(c) == S_OK);
}

TEST_CASE(xapu_converts_decoded_opus_in_whole_outputs) {
  const Xapu x = xapu();
  const ConnectInput in{2, 1, 1, 64 * 1024, 480, 4};  // DecodeConvertOpus, deinterleaved output
  ConnectOutput out{};
  void* c = nullptr;
  CHECK(x.connect(&in, &out, &c) == S_OK);
  uint8_t* mem = static_cast<uint8_t*>(out.memory);
  Activate a{};
  a.id = {1, 0, 0, 0, 0};
  a.channels = 2;
  a.start_pitch = 1.0f;
  ApuResult r{};
  CHECK(x.enqueue(c, &a.id, nullptr) == S_OK && x.dequeue(c, &r) == S_OK && r.error == S_OK);
  size_t frames = 0;
  std::vector<float> right;
  for (const auto& packet : opus_packets(10)) {
    std::memcpy(mem, packet.data(), packet.size());
    Process p{};
    p.id = {3, 0, 1, 0, 0};
    p.target_pitch = 2.0f;
    p.pitch_ramp = 8.0f;  // at once
    p.frame_count = 0xFFFFFFFF;
    p.input = mem;
    p.input_length = uint32_t(packet.size());
    p.output = mem + 4096;
    p.output_length = 480 * 2 * 4;
    CHECK(x.enqueue(c, &p.id, nullptr) == S_OK && x.dequeue(c, &r) == S_OK && r.error == S_OK);
    // Whole outputs only: 960 frames in at a pitch of 2 make 480 out.
    CHECK(r.frames == 0 || r.frames == 480);
    CHECK(r.frames == 0 || r.output_length == (480 + 480) * 4);
    for (uint32_t i = 0; i < r.frames; ++i) {
      float v;
      std::memcpy(&v, p.output + (480 + i) * 4, 4);
      right.push_back(v);
    }
    frames += r.frames;
  }
  CHECK(frames >= 480 * 8);
  CHECK(std::fabs(level_at(right, 960, right.size(), 880) - 0.5) < 0.06);  // 440 Hz at a pitch of 2
  CHECK(x.disconnect(c) == S_OK);
}

namespace {

using am::audio::XmaDecoder;
using am::audio::XmaFind;
using am::audio::XmaInput;
using am::audio::XmaPlace;
using am::audio::XmaRead;

// Bits, MSB first.
struct Bits {
  std::vector<bool> b;
  void put(uint32_t v, uint32_t n) {
    for (uint32_t i = n; i-- > 0;) b.push_back((v >> i) & 1);
  }
};

// A frame of `bits` bits: its length field, then a pattern of its own.
Bits test_frame(uint32_t bits, uint32_t seed) {
  Bits f;
  f.put(bits, 15);
  for (uint32_t i = 15; i < bits; ++i) f.b.push_back(((i * 2654435761u + seed) >> 13) & 1);
  return f;
}

// The stream's packets: the frames' bits one after another, each packet's header counting the
// frames that begin in it and where the first does; padding (ones) after the last.
std::vector<uint8_t> packets_of(const std::vector<Bits>& frames) {
  constexpr uint32_t payload = am::audio::kXmaPacketBits - 32;
  std::vector<bool> stream;
  std::vector<size_t> starts;
  for (const Bits& f : frames) {
    starts.push_back(stream.size());
    stream.insert(stream.end(), f.b.begin(), f.b.end());
  }
  const size_t count = (stream.size() + payload - 1) / payload;
  std::vector<uint8_t> out(count * am::audio::kXmaPacketBytes, 0);
  for (size_t p = 0; p < count; ++p) {
    const size_t from = p * payload, to = from + payload;
    uint32_t n = 0, first = 0;
    for (size_t s : starts) {
      if (s >= from && s < to) {
        if (!n) first = static_cast<uint32_t>(s - from);
        ++n;
      }
    }
    if (!n) first = payload;  // the whole packet goes on a frame from before
    const uint32_t h = n << 26 | first << 11;
    uint8_t* pk = out.data() + p * am::audio::kXmaPacketBytes;
    pk[0] = uint8_t(h >> 24), pk[1] = uint8_t(h >> 16), pk[2] = uint8_t(h >> 8), pk[3] = uint8_t(h);
    for (uint32_t i = 0; i < payload; ++i) {
      const bool bit = from + i < stream.size() ? stream[from + i] : true;
      if (bit) pk[4 + i / 8] |= uint8_t(0x80 >> (i % 8));
    }
  }
  return out;
}

bool same_bits(const std::vector<uint8_t>& gathered, const Bits& f) {
  for (size_t i = 0; i < f.b.size(); ++i) {
    if (((gathered[i / 8] >> (7 - i % 8)) & 1) != f.b[i]) return false;
  }
  return true;
}

// Every frame from the first, as the decoder unit walks them: what was read, in order.
std::vector<uint32_t> walk(const XmaInput& in, XmaPlace at, std::vector<std::vector<uint8_t>>* gathered = nullptr) {
  std::vector<uint32_t> lengths;
  XmaPlace frame;
  if (am::audio::xma_first_frame(in, at, &frame) != XmaFind::found) return lengths;
  for (;;) {
    std::vector<uint8_t> bytes;
    uint32_t bits = 0;
    XmaPlace end;
    if (am::audio::xma_read_frame(in, frame, bytes, &bits, &end) != XmaRead::ok) break;
    lengths.push_back(bits);
    if (gathered) gathered->push_back(bytes);
    XmaPlace next;
    if (am::audio::xma_next_frame(in, frame, end, &next) != XmaFind::found) break;
    frame = next;
  }
  return lengths;
}

// A frame of silence: the tile header (one block of 512), no stereo post-processing, the gain,
// no trims; the block: no fill bits, the reserved bit, for stereo no channel transform ("10"),
// no coefficients. The length counts two bits after that: one unused, then "no frame follows".
Bits silent_frame(uint32_t channels) {
  Bits f;
  const uint32_t length = channels == 2 ? 36 : 31;
  f.put(length, 15);
  f.put(1, 1);  // all channels split alike
  f.put(0, 1);  // a block of 512
  if (channels == 2) f.put(0, 1);
  f.put(0, 8);
  f.put(0, 1);
  f.put(0, 1);  // fill bits
  f.put(0, 1);  // reserved
  if (channels == 2) {
    f.put(0, 1);  // no multichannel transform
    f.put(2, 2);  // the pair untransformed
  }
  f.put(0, channels);  // no coefficients
  f.put(0, 2);
  return f;
}

}  // namespace

TEST_CASE(xma_walks_frames_across_packets) {
  // Short and long frames, so some begin in a packet and end in a later one, and one spans a
  // whole packet in which no frame begins.
  std::vector<Bits> frames;
  const uint32_t lengths[] = {31, 5000, 12000, 700, 20000, 31, 31, 9000, 4000};
  for (uint32_t i = 0; i < std::size(lengths); ++i) frames.push_back(test_frame(lengths[i], i));
  const std::vector<uint8_t> data = packets_of(frames);
  XmaInput in;
  in.data[0] = data.data();
  in.packets[0] = static_cast<uint32_t>(data.size() / am::audio::kXmaPacketBytes);
  in.valid[0] = true;
  std::vector<std::vector<uint8_t>> gathered;
  const std::vector<uint32_t> got = walk(in, {0, 0}, &gathered);
  CHECK(got.size() == std::size(lengths));
  bool same = got.size() == std::size(lengths);
  for (size_t i = 0; same && i < got.size(); ++i) same = got[i] == lengths[i] && same_bits(gathered[i], frames[i]);
  CHECK(same);
  // A place inside a packet's header is that packet's first frame.
  CHECK(walk(in, {0, 3}).size() == std::size(lengths));
}

TEST_CASE(xma_runs_a_frame_on_into_the_other_buffer) {
  std::vector<Bits> frames;
  for (uint32_t i = 0; i < 6; ++i) frames.push_back(test_frame(7000, i));
  const std::vector<uint8_t> data = packets_of(frames);  // 42000 bits: 3 packets
  CHECK(data.size() == 3 * am::audio::kXmaPacketBytes);
  // Packet 0 in buffer 0, packets 1 and 2 in buffer 1: the third frame runs from one to the other.
  XmaInput in;
  in.data[0] = data.data();
  in.packets[0] = 1;
  in.valid[0] = true;
  in.data[1] = data.data() + am::audio::kXmaPacketBytes;
  in.packets[1] = 2;
  in.valid[1] = false;
  // Without the other buffer the frame waits for it.
  XmaPlace frame;
  CHECK(am::audio::xma_first_frame(in, {0, 0}, &frame) == XmaFind::found);
  std::vector<uint8_t> bytes;
  uint32_t bits = 0;
  XmaPlace end, next;
  for (int i = 0; i < 2; ++i) {
    CHECK(am::audio::xma_read_frame(in, frame, bytes, &bits, &end) == XmaRead::ok);
    CHECK(am::audio::xma_next_frame(in, frame, end, &next) == XmaFind::found);
    frame = next;
  }
  CHECK(am::audio::xma_read_frame(in, frame, bytes, &bits, &end) == XmaRead::wait);
  in.valid[1] = true;
  std::vector<std::vector<uint8_t>> gathered;
  const std::vector<uint32_t> got = walk(in, {0, 0}, &gathered);
  CHECK(got.size() == 6);
  CHECK(got.size() == 6 && same_bits(gathered[2], frames[2]) && same_bits(gathered[5], frames[5]));
}

TEST_CASE(xma_decodes_silent_frames_and_carries_across_decoders) {
  for (uint32_t channels : {1u, 2u}) {
    std::vector<Bits> frames(40, silent_frame(channels));
    const std::vector<uint8_t> data = packets_of(frames);
    XmaInput in;
    in.data[0] = data.data();
    in.packets[0] = static_cast<uint32_t>(data.size() / am::audio::kXmaPacketBytes);
    in.valid[0] = true;
    std::vector<std::vector<uint8_t>> gathered;
    CHECK(walk(in, {0, 32}, &gathered).size() == 40);
    XmaDecoder d(channels, 48000);
    std::vector<int16_t> out(512 * channels, 1);
    bool silent = true, decoded = true;
    for (const auto& f : gathered) {
      decoded &= d.decode(f.data(), channels == 2 ? 36 : 31, out.data());
      for (int16_t v : out) silent &= v == 0;
    }
    CHECK(decoded);
    CHECK(silent);
    XmaDecoder next(channels, 48000);
    CHECK(next.resume(d.carry()));
    XmaDecoder other(3 - channels, 48000);
    CHECK(!other.resume(d.carry()));
  }
  // Bits that are not a frame decode to silence, and the decoder says so.
  XmaDecoder d(1, 48000);
  const uint8_t junk[16] = {0x00, 0x40, 0xFF, 0xFF, 0xFF, 0xFF};
  std::vector<int16_t> out(512, 1);
  CHECK(!d.decode(junk, 64, out.data()));
  bool silent = true;
  for (int16_t v : out) silent &= v == 0;
  CHECK(silent);
}

// ---- the XDSP's convolution ----

namespace {

uint32_t next_random(uint32_t& state) {
  state = state * 1664525u + 1013904223u;
  return state >> 8;
}

// A response h in the title's layout (the GDK's transform tool's, measured): block p holds bins 0
// to B - 1 of the 2B-point transform of h[(p - 1)B, (p + 1)B), by a plain DFT.
std::vector<float> response_of(const std::vector<double>& h, uint32_t b) {
  const uint32_t blocks = static_cast<uint32_t>((h.size() + b - 1) / b) + 1, n = 2 * b;
  std::vector<double> c(n), s(n);
  for (uint32_t i = 0; i < n; ++i) {
    c[i] = std::cos(2 * std::numbers::pi * i / n);
    s[i] = -std::sin(2 * std::numbers::pi * i / n);
  }
  std::vector<float> out(size_t{blocks} * n);
  for (uint32_t p = 0; p < blocks; ++p) {
    for (uint32_t k = 0; k < b; ++k) {
      double re = 0, im = 0;
      for (uint32_t i = 0; i < n; ++i) {
        const int64_t at = int64_t{p} * b - b + i;
        if (at < 0 || at >= static_cast<int64_t>(h.size())) continue;
        re += h[at] * c[(uint64_t{k} * i) % n];
        im += h[at] * s[(uint64_t{k} * i) % n];
      }
      out[(size_t{p} * b + k) * 2] = static_cast<float>(re);
      out[(size_t{p} * b + k) * 2 + 1] = static_cast<float>(im);
    }
  }
  return out;
}

// A decaying noise response, and input blocks with no Nyquist content (each block's alternating
// sum zero), so the bin the hardware's blocks drop changes nothing and x * h is exact.
std::vector<double> noise_response(size_t length, uint32_t seed) {
  std::vector<double> h(length);
  for (size_t i = 0; i < length; ++i) h[i] = (double(next_random(seed) % 2001) / 1000.0 - 1.0) * std::exp(-3.0 * double(i) / double(length));
  return h;
}

std::vector<float> input_blocks(uint32_t b, uint32_t blocks, uint32_t seed) {
  std::vector<float> x(size_t{b} * blocks);
  for (uint32_t t = 0; t < blocks; ++t) {
    double alternating = 0;
    for (uint32_t i = 0; i < b; ++i) {
      x[size_t{t} * b + i] = float(next_random(seed) % 2001) / 1000.0f - 1.0f;
      alternating += (i & 1 ? -1.0 : 1.0) * x[size_t{t} * b + i];
    }
    for (uint32_t i = 0; i < b; ++i) x[size_t{t} * b + i] -= float((i & 1 ? -1.0 : 1.0) * alternating / b);
  }
  return x;
}

std::vector<float> convolve_blocks(am::audio::Convolver& c, const std::vector<float>& x, uint32_t b, float begin = 1, float end = 1) {
  std::vector<float> y(x.size());
  for (size_t t = 0; t < x.size() / b; ++t) c.process(x.data() + t * b, y.data() + t * b, begin, end);
  return y;
}

}  // namespace

TEST_CASE(convolution_gives_the_response_convolved_with_the_input) {
  for (uint32_t b : {512u, 1024u}) {
    const std::vector<double> h = noise_response(b * 3 + b / 3, 7 + b);
    const std::vector<float> ir = response_of(h, b);
    auto c = am::audio::Convolver::make(b, ir.data(), static_cast<uint32_t>(ir.size()));
    CHECK(c && c->blocks() == 5);
    const std::vector<float> x = input_blocks(b, 7, 3);
    const std::vector<float> y = convolve_blocks(*c, x, b);
    double worst = 0, peak = 0;
    for (size_t n = 0; n < y.size(); ++n) {
      double expected = 0;
      for (size_t k = 0; k < h.size() && k <= n; ++k) expected += h[k] * x[n - k];
      worst = std::max(worst, std::fabs(expected - y[n]));
      peak = std::max(peak, std::fabs(expected));
    }
    CHECK(peak > 1.0);
    CHECK(worst < 1e-5 * peak);
  }
}

TEST_CASE(convolution_reduction_table_keeps_the_first_bins_from_its_blocks_on) {
  const uint32_t b = 512;
  const std::vector<float> ir = response_of(noise_response(b * 11, 11), b);  // 12 blocks
  // The table: from block 8 the first 64 bins, from block 10 the first 16; the rest repeats the
  // last entry, so it does not count (the GDK's IR reduction page).
  std::vector<float> reduced = ir;
  reduced.resize(ir.size() + 2 * b, 0.0f);
  uint32_t mark = 0xFFFFACE1u;
  uint16_t entries[15][2] = {{64, 8}, {16, 10}};
  for (int e = 2; e < 15; ++e) entries[e][0] = 16, entries[e][1] = 10;
  unsigned char* table = reinterpret_cast<unsigned char*>(reduced.data() + ir.size());
  std::memcpy(table, &mark, 4);
  std::memcpy(table + 4, entries, sizeof entries);
  // The same cut by zeroing those bins in the response itself.
  std::vector<float> cut = ir;
  for (uint32_t p = 8; p < 12; ++p)
    for (uint32_t k = p < 10 ? 64 : 16; k < b; ++k) cut[(size_t{p} * b + k) * 2] = cut[(size_t{p} * b + k) * 2 + 1] = 0;
  auto with_table = am::audio::Convolver::make(b, reduced.data(), static_cast<uint32_t>(reduced.size()));
  auto zeroed = am::audio::Convolver::make(b, cut.data(), static_cast<uint32_t>(cut.size()));
  auto whole = am::audio::Convolver::make(b, ir.data(), static_cast<uint32_t>(ir.size()));
  CHECK(with_table && zeroed && whole && with_table->blocks() == 12);
  const std::vector<float> x = input_blocks(b, 16, 5);
  const std::vector<float> a = convolve_blocks(*with_table, x, b), z = convolve_blocks(*zeroed, x, b), w = convolve_blocks(*whole, x, b);
  double same = 0, differs = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    same = std::max(same, double(std::fabs(a[i] - z[i])));
    differs = std::max(differs, double(std::fabs(a[i] - w[i])));
  }
  CHECK(same < 1e-4);
  CHECK(differs > 1e-2);
}

TEST_CASE(convolution_ramps_its_output_from_begin_to_end) {
  const uint32_t b = 1024;
  const std::vector<float> ir = response_of(noise_response(b + 100, 13), b);
  auto plain = am::audio::Convolver::make(b, ir.data(), static_cast<uint32_t>(ir.size()));
  auto ramped = am::audio::Convolver::make(b, ir.data(), static_cast<uint32_t>(ir.size()));
  const std::vector<float> x = input_blocks(b, 3, 17);
  const std::vector<float> y = convolve_blocks(*plain, x, b), r = convolve_blocks(*ramped, x, b, 0.25f, 0.75f);
  double worst = 0;
  for (size_t n = 0; n < y.size(); ++n) {
    const double gain = 0.25 + 0.5 * double(n % b) / b;  // the XDspCommand page's formula
    worst = std::max(worst, std::fabs(y[n] * gain - r[n]));
  }
  CHECK(worst < 1e-5);
}

// The title may free the response once the stream is activated (GDK, XDspActivate's remarks): what
// lands in that memory later changes nothing.
TEST_CASE(convolution_keeps_the_response_it_was_activated_with) {
  const uint32_t b = 512;
  const std::vector<float> ir = response_of(noise_response(b * 4, 19), b);
  std::vector<float> reused = ir;
  auto kept = am::audio::Convolver::make(b, reused.data(), static_cast<uint32_t>(reused.size()));
  auto reference = am::audio::Convolver::make(b, ir.data(), static_cast<uint32_t>(ir.size()));
  CHECK(kept && reference);
  std::fill(reused.begin(), reused.end(), std::numeric_limits<float>::quiet_NaN());
  const std::vector<float> x = input_blocks(b, 6, 23);
  const std::vector<float> a = convolve_blocks(*kept, x, b), r = convolve_blocks(*reference, x, b);
  bool same = true;
  for (size_t i = 0; i < a.size(); ++i) same = same && a[i] == r[i];
  CHECK(same);
}

TEST_CASE(convolution_takes_the_hardwares_block_sizes_only) {
  std::vector<float> ir(4 * 1024, 0.0f);
  CHECK(!am::audio::Convolver::make(256, ir.data(), 2 * 256));
  CHECK(!am::audio::Convolver::make(512, nullptr, 2 * 512));
  CHECK(!am::audio::Convolver::make(1024, ir.data(), 1024));  // less than a block
  uint32_t mark = 0xFFFFACE1u;
  std::memcpy(ir.data(), &mark, 4);
  CHECK(!am::audio::Convolver::make(1024, ir.data(), 2 * 1024));  // a reduction table alone
  CHECK(am::audio::Convolver::make(512, ir.data() + 2048, 2 * 512));
}

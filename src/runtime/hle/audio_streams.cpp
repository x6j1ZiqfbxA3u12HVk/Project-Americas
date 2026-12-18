// The console's audio stream processors:
//
// * xapu.dll, the audio decoder: a title connects once for one kind of processing (Opus decoding,
//   Opus decoding then rate conversion, or rate conversion of float PCM), gets a block of memory
//   for its packets and output, queues per-stream commands (activate, process, reset, deactivate,
//   notify) and dequeues one result per command, in command order. Each command is done when it
//   is queued: Opus through libopus (each sound decoded once: audio::OpusDecodeCache), rate
//   conversion through audio::RateConverter.
// * chad.dll, the audio DSP: block transforms (convolution reverb and others) on streams of
//   float blocks. Activation hands back a status block the title polls (submitted, completed,
//   result); a command completes when it is submitted. Mono convolution, all the title asks for
//   (it connects for one channel), runs through audio::Convolver; other streams give silence.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "audio/convolution.h"
#include "audio/opus_cache.h"
#include "audio/rate_converter.h"
#include "runtime/hle/audio.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057);
constexpr HRESULT kOutOfMemory = static_cast<HRESULT>(0x8007000E);
constexpr HRESULT kPointer = static_cast<HRESULT>(0x80004003);
constexpr HRESULT kQueueFull = static_cast<HRESULT>(0x8AC81000);
constexpr HRESULT kPendingResults = static_cast<HRESULT>(0x8AC81001);
constexpr HRESULT kInvalidCommand = static_cast<HRESULT>(0x8AC81002);
constexpr HRESULT kInvalidStream = static_cast<HRESULT>(0x8AC81003);
constexpr HRESULT kAlreadyActive = static_cast<HRESULT>(0x8AC81005);
constexpr HRESULT kBadOpusPacket = static_cast<HRESULT>(0x8AC81008);

// ---- the decoder (xapu) ----

constexpr uint32_t kDecodeOpus = 1, kDecodeConvertOpus = 2, kConvertPcm = 3;  // XApuProcessType
constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3, kNotify = 4, kReset = 5;
constexpr uint32_t kSignalOption = 1, kFlushOption = 2, kDecoderOption = 4;  // XApuCommandOptions
constexpr uint32_t kDeinterleavedInput = 2, kDeinterleavedOutput = 4, kResultEventOption = 8;  // XApuConnectOptions
constexpr uint32_t kOutputReady = 1, kNeedMoreInput = 2, kMoreOutputAvailable = 4;  // XApuStateOptions
constexpr int kMaxOpusFrames = 5760;  // 120 ms at 48 kHz: Opus's longest packet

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
static_assert(sizeof(ApuResult) == 0x50);
static_assert(sizeof(Process) == 64);

// An active stream: its Opus decoder (decoding kinds) and its converter (converting kinds).
struct Stream {
  uint32_t channels = 0;  // 0: not active
  audio::OpusStream opus;
  std::unique_ptr<audio::RateConverter> converter;
};

struct Connection {
  uint32_t number = 0;  // in connect order, from 0 (opus_dump)
  std::vector<uint8_t> memory;
  HANDLE event = nullptr;
  uint32_t process = 0, chunk = 0, options = 0, per_stream = 0;
  std::mutex lock;
  std::vector<Stream> streams;
  std::vector<uint32_t> queued;  // results not dequeued yet, per stream
  std::deque<ApuResult> results;
  uint32_t commands = 0, dequeued = 0;
  std::vector<float> pcm, staging;  // a decoded packet; a converted output before it is copied out
  audio::OpusDecodeCache cache;     // its streams' output by sound (under `lock`)
};

HRESULT WINAPI my_XApuConnect(const ConnectInput* in, ConnectOutput* out, Connection** handle) {
  if (!in || !out || !handle) return kInvalidArg;
  if (in->streams < 1 || in->streams > 500 || in->commands_per_stream < 1 || in->commands_per_stream > 16 || !in->memory) {
    return kInvalidArg;
  }
  logf("audio: decoder connect (process %u, %u streams, %u commands each, %u KiB, %u frames per output, options 0x%x)",
       in->process, in->streams, in->commands_per_stream, in->memory >> 10, in->frames_per_output, in->options);
  // Converted outputs come in one of these sizes; decoding alone has none.
  const uint32_t f = in->frames_per_output;
  const bool sized = f == 256 || f == 480 || f == 512 || f == 960 || f == 1024;
  if (in->process == kDecodeOpus ? f != 0 : (in->process != kDecodeConvertOpus && in->process != kConvertPcm) || !sized) {
    return kInvalidArg;
  }
  Connection* c = new (std::nothrow) Connection;
  if (!c) return kOutOfMemory;
  static std::atomic<uint32_t> connections{0};
  c->number = connections.fetch_add(1, std::memory_order_relaxed);
  c->memory.assign(size_t{in->memory} + 16, 0);
  c->process = in->process;
  c->chunk = f;
  c->options = in->options;
  c->per_stream = in->commands_per_stream;
  c->streams.resize(in->streams);
  c->queued.assign(in->streams, 0);
  c->pcm.resize(size_t{kMaxOpusFrames} * 2);
  if (in->options & kResultEventOption) c->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  out->memory = reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(c->memory.data()) + 15) & ~uintptr_t{15});
  out->result_event = c->event;
  *handle = c;
  return S_OK;
}

HRESULT WINAPI my_XApuDisconnect(Connection* c) {
  if (!c) return kInvalidArg;
  if (c->event) CloseHandle(c->event);
  delete c;
  return S_OK;
}

// The loudest finite one of `n` samples, scaled to 16 bits; those that are not finite are added
// to `nonfinite`. Of one block in 32 on each thread (0 for the rest): a level meter for the audio
// line, and a stream gone to NaN stays so. At every block it was 0.9% of the CPU's running samples
// in the stress flight (run 1218-0518), 0.75% on the samples' bits without a branch (run 1218-0552).
uint32_t peak_of(const float* s, size_t n, std::atomic<uint64_t>& nonfinite) {
  thread_local uint32_t blocks = 0;
  if (++blocks % 32) return 0;
  uint32_t peak = 0, bad = 0;
  for (size_t i = 0; i < n; ++i) {
    uint32_t bits;
    std::memcpy(&bits, s + i, 4);
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t finite = magnitude < 0x7F800000u;
    bad += finite ^ 1u;
    peak = std::max(peak, magnitude * finite);
  }
  if (bad) nonfinite.fetch_add(bad, std::memory_order_relaxed);
  float m;
  std::memcpy(&m, &peak, 4);
  return static_cast<uint32_t>(std::min(m, 4.0f) * 32767.0f);
}

// The first process commands of each kind, logged with what they asked for (pitch, ramp, frames):
// what the title does, beside the GDK's pages.
void note_first(uint32_t process, const Process& p) {
  static std::atomic<uint32_t> logged[4] = {};
  if (process > 3 || logged[process].fetch_add(1, std::memory_order_relaxed) >= 4) return;
  logf("audio: decoder process %u, stream %u: input %u bytes, frames %u from %u, output %u bytes, pitch %g ramp %g, options 0x%x",
       process, p.id.stream, p.input_length, p.frame_count, p.first_frame, p.output_length, double(p.target_pitch),
       double(p.pitch_ramp), p.id.options);
}

// AMERICAS_OPUS_DUMP=<file> (measurement): what the decoders are asked, appended to <file> as
// records (u32 kind: 1 activate, 2 deactivate, 3 packet, 5 reset; u32 stream: connection << 16 |
// stream; u32 channels for an activation, else the packet's bytes; the packet's bytes), the first
// 400000 of the run: real streams for the decoder's bench (am-opus).
void opus_dump(uint32_t kind, const Connection& c, uint32_t stream, uint32_t value, const uint8_t* bytes) {
  static const std::wstring path = [] {
    wchar_t text[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"AMERICAS_OPUS_DUMP", text, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(text, n) : std::wstring();
  }();
  if (path.empty() || c.process == kConvertPcm) return;
  constexpr uint32_t kRecords = 400000;
  static std::mutex lock;
  static FILE* f = nullptr;
  static uint32_t records = 0;
  std::lock_guard g(lock);
  if (records >= kRecords) return;
  if (!f && (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)) {
    records = kRecords;
    logf("audio: AMERICAS_OPUS_DUMP: the file was not opened");
    return;
  }
  const uint32_t head[3] = {kind, c.number << 16 | stream, value};
  std::fwrite(head, sizeof head, 1, f);
  if (kind == kProcess) std::fwrite(bytes, 1, value, f);
  if (++records == kRecords) {
    std::fclose(f);
    logf("audio: AMERICAS_OPUS_DUMP: %u records written", kRecords);
  }
}

// One Opus packet decoded into c.pcm: the frames kept (from `first_frame`, at most `frame_count`)
// start at *kept. Returns the count, or -1 for a packet libopus refuses.
int decode_packet(Connection& c, Stream& s, const Process& p, const float** kept) {
  opus_dump(kProcess, c, p.id.stream, p.input_length, p.input);
  const uint64_t served = s.opus.served(), caught_up = s.opus.caught_up();
  const int n = s.opus.decode(p.input, p.input_length, c.pcm.data(), &c.cache);
  if (const uint64_t k = s.opus.served() - served) audio_counters().opus_cached.fetch_add(k, std::memory_order_relaxed);
  if (const uint64_t k = s.opus.caught_up() - caught_up) audio_counters().opus_redecoded.fetch_add(k, std::memory_order_relaxed);
  if (n < 0) return -1;
  const uint32_t first = std::min<uint32_t>(p.first_frame, static_cast<uint32_t>(n));
  const uint32_t count = std::min<uint32_t>(p.frame_count, static_cast<uint32_t>(n) - first);
  *kept = c.pcm.data() + size_t{first} * s.channels;
  return static_cast<int>(count);
}

// DecodeOpus: the packet's frames to the command's output.
void decode(Connection& c, Stream& s, const Process& p, ApuResult& r) {
  AudioCounters& counters = audio_counters();
  const float* kept = nullptr;
  const int count = decode_packet(c, s, p, &kept);
  if (count < 0) {
    r.error = kBadOpusPacket;
    counters.opus_refused.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const uint32_t ch = s.channels;
  const uint32_t frames = std::min<uint32_t>(static_cast<uint32_t>(count), p.output_length / (4 * ch));
  if (frames < static_cast<uint32_t>(count)) counters.opus_cut.fetch_add(1, std::memory_order_relaxed);
  if ((c.options & kDeinterleavedOutput) && ch == 2) {
    // Left at 0, right at outputFrameCount (XApuDecodeConvertCommand::outputData).
    for (uint32_t i = 0; i < frames; ++i) {
      std::memcpy(p.output + size_t{i} * 4, kept + 2 * i, 4);
      std::memcpy(p.output + (size_t{frames} + i) * 4, kept + 2 * i + 1, 4);
    }
  } else {
    std::memcpy(p.output, kept, size_t{frames} * ch * 4);
  }
  r.frames = frames;
  r.output_length = frames * ch * 4;
  counters.opus_packets.fetch_add(1, std::memory_order_relaxed);
  counters.opus_frames.fetch_add(frames, std::memory_order_relaxed);
  note_peak(counters.opus_peak, peak_of(kept, size_t{frames} * ch, counters.opus_nonfinite));
}

// DecodeConvertOpus and ConvertPCM: the command's frames into the converter, and a whole output of
// converted frames out once there is one (what there is, with Flush).
void convert(Connection& c, Stream& s, const Process& p, ApuResult& r) {
  AudioCounters& counters = audio_counters();
  audio::RateConverter& conv = *s.converter;
  const uint32_t ch = s.channels;
  if (p.input_length) {
    if (s.opus.is_open()) {
      const float* kept = nullptr;
      const int count = decode_packet(c, s, p, &kept);
      if (count < 0) {
        r.error = kBadOpusPacket;
        counters.opus_refused.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      conv.push(kept, static_cast<size_t>(count));
      counters.opus_packets.fetch_add(1, std::memory_order_relaxed);
      counters.opus_frames.fetch_add(static_cast<uint32_t>(count), std::memory_order_relaxed);
    } else {
      const size_t frames = p.input_length / (4 * ch);
      c.staging.resize(frames * ch);
      if ((c.options & kDeinterleavedInput) && ch == 2) {
        // The second channel starts half way through the input.
        const uint8_t* right = p.input + p.input_length / 2;
        for (size_t i = 0; i < frames; ++i) {
          std::memcpy(&c.staging[2 * i], p.input + i * 4, 4);
          std::memcpy(&c.staging[2 * i + 1], right + i * 4, 4);
        }
      } else {
        std::memcpy(c.staging.data(), p.input, frames * ch * 4);
      }
      conv.push(c.staging.data(), frames);
    }
  }
  const size_t used = conv.run(p.target_pitch, p.pitch_ramp);
  const bool deinterleaved = (c.options & kDeinterleavedOutput) && ch == 2;
  const size_t chunk = c.chunk;
  const size_t ready = conv.pending_output();
  size_t give = ready >= chunk ? chunk : (p.id.options & kFlushOption) ? ready : 0;
  // Room in the output: a deinterleaved one has its second channel at `chunk`.
  const size_t room = p.output_length / 4;
  give = std::min(give, deinterleaved ? (room > chunk ? std::min(chunk, room - chunk) : 0) : room / ch);
  if (give) {
    c.staging.resize(deinterleaved ? chunk + give : give * ch);
    conv.take(c.staging.data(), deinterleaved ? c.staging.data() + chunk : nullptr, give);
    if (deinterleaved) {
      std::memcpy(p.output, c.staging.data(), give * 4);
      std::memcpy(p.output + chunk * 4, c.staging.data() + chunk, give * 4);
      note_peak(counters.opus_peak, std::max(peak_of(c.staging.data(), give, counters.opus_nonfinite),
                                             peak_of(c.staging.data() + chunk, give, counters.opus_nonfinite)));
    } else {
      std::memcpy(p.output, c.staging.data(), give * ch * 4);
      note_peak(counters.opus_peak, peak_of(c.staging.data(), give * ch, counters.opus_nonfinite));
    }
  }
  const size_t left = conv.pending_output();
  r.frames = static_cast<uint32_t>(give);
  r.output_length = give == 0 ? 0 : static_cast<uint32_t>(deinterleaved ? (chunk + give) * 4 : give * ch * 4);
  r.pitch = conv.pitch();
  r.state = (give ? kOutputReady : 0) | (left >= chunk ? kMoreOutputAvailable : kNeedMoreInput);
  // As four u16s: converted frames kept, input frames converted by this command, an internal
  // value, input frames kept unconverted (XApuResult::stateData).
  r.state_data = std::min<uint64_t>(left, 0xffff) | std::min<uint64_t>(used, 0xffff) << 16 |
                 std::min<uint64_t>(conv.pending_input(), 0xffff) << 48;
  counters.converted_frames.fetch_add(give, std::memory_order_relaxed);
}

HRESULT WINAPI my_XApuEnqueueCommand(Connection* c, const CommandId* command, UINT32* total) {
  if (!c || !command) return kInvalidArg;
  CommandId id;
  std::memcpy(&id, command, sizeof id);
  std::unique_lock g(c->lock);
  if (id.stream >= c->streams.size()) return kInvalidStream;
  if (c->queued[id.stream] >= c->per_stream) return kQueueFull;
  ApuResult r{};
  r.id = id;
  r.pitch = 1.0f;
  Stream& s = c->streams[id.stream];
  switch (id.kind) {
    case kActivate: {
      Activate a;
      std::memcpy(&a, command, sizeof a);
      if (s.channels) {
        r.error = kAlreadyActive;
      } else if (a.channels < 1 || a.channels > 2) {
        r.error = kInvalidArg;
      } else {
        if (c->process != kConvertPcm && !s.opus.open(static_cast<int>(a.channels))) {
          r.error = kOutOfMemory;
        } else {
          if (c->process != kDecodeOpus) s.converter = std::make_unique<audio::RateConverter>(a.channels, a.start_pitch);
          s.channels = a.channels;
          opus_dump(kActivate, *c, id.stream, a.channels, nullptr);
        }
      }
      break;
    }
    case kDeactivate:
      if (s.channels) opus_dump(kDeactivate, *c, id.stream, 0, nullptr);
      s = Stream{};
      break;
    case kReset:
      // The decoder and the converter back to as activated; with Decoder, the decoder only.
      if (s.opus.is_open()) {
        s.opus.reset();
        opus_dump(kReset, *c, id.stream, 0, nullptr);
      }
      if (s.converter && !(id.options & kDecoderOption)) s.converter->reset();
      break;
    case kNotify:
      break;
    case kProcess: {
      Process p;
      std::memcpy(&p, command, sizeof p);
      r.input = p.input;
      r.input_length = p.input_length;
      r.output = p.output;
      note_first(c->process, p);
      if (!s.channels) {
        r.error = kInvalidStream;
      } else if (!p.output || (p.input_length && !p.input) || (c->process == kDecodeOpus && !p.input_length)) {
        r.error = kInvalidArg;
      } else {
        const uint64_t start = audio_usec_now();
        if (c->process == kDecodeOpus) decode(*c, s, p, r);
        else convert(*c, s, p, r);
        r.usec = audio_usec_now() - start;
        audio_counters().opus_usec.fetch_add(r.usec, std::memory_order_relaxed);
      }
      break;
    }
    default:
      return kInvalidCommand;
  }
  ++c->queued[id.stream];
  ++c->commands;
  c->results.push_back(r);
  if (total) *total = c->commands;
  if ((id.options & kSignalOption) && c->event) SetEvent(c->event);
  g.unlock();
  audio_report();
  return S_OK;
}

HRESULT WINAPI my_XApuDequeueResult(Connection* c, ApuResult* out) {
  if (!c || !out) return kInvalidArg;
  std::lock_guard g(c->lock);
  if (c->results.empty()) return kPendingResults;
  const ApuResult r = c->results.front();
  c->results.pop_front();
  --c->queued[r.id.stream];
  ++c->dequeued;
  std::memcpy(out, &r, sizeof r);
  return S_OK;
}

UINT32 WINAPI my_XApuGetResultCount(Connection* c, UINT32* total) {
  if (!c) return 0;
  std::lock_guard g(c->lock);
  if (total) *total = c->dequeued;
  return static_cast<UINT32>(c->results.size());
}

// ---- the DSP (chad) ----

#pragma pack(push, 1)
struct StreamDesc {
  uint32_t kind, options, frames, channels, ir_floats;
  const float* ir;
};
#pragma pack(pop)
struct DspStatus {
  volatile uint32_t submitted, completed, reserved;
  volatile HRESULT result;
};
struct DspCommand {
  float gains[2];
  const float* input;
  float* output;
  uint64_t reserved;
};
struct Dsp {
  uint32_t max_streams = 0;
  std::mutex lock;
  uint32_t active = 0;
};
struct DspStream {
  Dsp* dsp = nullptr;
  uint32_t frames = 0, channels = 0;
  DspStatus status{};
  std::unique_ptr<audio::Convolver> convolver;  // a mono convolution stream's
};

constexpr uint32_t kConvolution = 1;

HRESULT WINAPI my_XDspConnectWithMaximumStreamLimit(void* base, UINT32 base_length, UINT32 ir_seconds, UINT32 max_streams,
                                                    UINT32 max_channels, Dsp** out) {
  if (!base || base_length < 0x10000 || base_length > 0x1F400000 || ir_seconds > 0x80 || max_streams > 0x100 || max_channels > 2) {
    return kInvalidArg;
  }
  if (!out) return kPointer;
  logf("audio: DSP connect (%u KiB, %u s of impulse response, %u streams, %u channels)", base_length >> 10, ir_seconds,
       max_streams, max_channels);
  Dsp* d = new Dsp;
  d->max_streams = max_streams;
  *out = d;
  return S_OK;
}

HRESULT WINAPI my_XDspDisconnect(Dsp* d) {
  if (!d) return kInvalidArg;
  delete d;
  return S_OK;
}

bool valid_stream(const StreamDesc& s) {
  bool shape = s.kind == kConvolution ? (s.channels >= 1 && s.channels <= 2 && (s.frames == 0x200 || s.frames == 0x400) && !(s.options & 4))
                                      : (s.channels == 1 && (s.frames == 0x200 || s.frames == 0x400 || s.frames == 0x800));
  return shape && (!(s.options & (2 | 8)) || s.channels == 2);  // those options need a stereo stream
}

// What the title activates: each stream shape once in the log, and with AMERICAS_DSP_DUMP=<dir>
// each impulse response once (by address and length), its parameters then its floats, to measure
// the response's layout and level (docs/notes/audio.md, part 3).
class DspNotes {
 public:
  void activated(const StreamDesc& s) {
    std::lock_guard g(lock_);
    if (!read_) {
      read_ = true;
      char dir[MAX_PATH];
      const DWORD n = GetEnvironmentVariableA("AMERICAS_DSP_DUMP", dir, sizeof dir);
      if (n && n < sizeof dir) dump_dir_ = dir;
    }
    const uint32_t blocks = s.frames ? s.ir_floats / 2 / s.frames : 0;
    const bool reduced = s.ir && blocks && reduction_at(s, blocks - 1);
    if (shapes_.insert({s.kind, s.options, s.frames, s.channels, s.ir_floats}).second) {
      logf("audio: DSP stream: type %u, options 0x%x, %u frames, %u channel(s), impulse response %u floats (%u blocks%s)",
           s.kind, s.options, s.frames, s.channels, s.ir_floats, blocks, reduced ? ", the last a reduction table" : "");
    }
    if (dump_dir_.empty() || !s.ir || !s.ir_floats) return;
    if (!dumped_.insert({reinterpret_cast<uintptr_t>(s.ir), s.ir_floats}).second) return;
    const size_t floats = size_t{s.ir_floats} * ((s.options & 8) && s.channels == 2 ? 2 : 1);
    char name[MAX_PATH];
    std::snprintf(name, sizeof name, "%s\\dsp-%05zu.bin", dump_dir_.c_str(), dumped_.size());
    FILE* f = nullptr;
    if (fopen_s(&f, name, "wb") || !f) return;
    std::fwrite(&s, sizeof s, 1, f);
    std::fwrite(s.ir, sizeof(float), floats, f);
    std::fclose(f);
  }

 private:
  static bool reduction_at(const StreamDesc& s, uint32_t block) {
    uint32_t first;
    std::memcpy(&first, s.ir + size_t{block} * s.frames * 2, sizeof first);
    return first == 0xFFFFACE1u;
  }

  std::mutex lock_;
  bool read_ = false;
  std::string dump_dir_;
  std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>> shapes_;
  std::set<std::pair<uintptr_t, uint32_t>> dumped_;
};

DspNotes& dsp_notes() {
  static DspNotes n;
  return n;
}

HRESULT WINAPI my_XDspActivate(Dsp* d, const StreamDesc* desc, const DspStatus** status, DspStream** stream) {
  if (!status || !stream) return kPointer;
  if (!d || !desc) return kInvalidArg;
  StreamDesc s;
  std::memcpy(&s, desc, sizeof s);
  if (!valid_stream(s)) return kInvalidArg;
  dsp_notes().activated(s);
  {
    std::lock_guard g(d->lock);
    if (d->active >= d->max_streams) return kOutOfMemory;
    ++d->active;
  }
  DspStream* n = new DspStream;
  n->dsp = d;
  n->frames = s.frames;
  n->channels = s.channels;
  if (s.kind == kConvolution && s.channels == 1) n->convolver = audio::Convolver::make(s.frames, s.ir, s.ir_floats);
  *status = &n->status;
  *stream = n;
  return S_OK;
}

HRESULT WINAPI my_XDspDeactivate(DspStream* s) {
  if (!s) return kInvalidArg;
  {
    std::lock_guard g(s->dsp->lock);
    --s->dsp->active;
  }
  delete s;
  return S_OK;
}

// Completes at once: the output is written before the status says so.
HRESULT WINAPI my_XDspSubmitCommand(DspStream* s, const DspCommand* command, UINT32* ticket) {
  if (!s || !command) return kInvalidArg;
  const size_t samples = size_t{s->frames} * s->channels;
  if (command->output) {
    AudioCounters& counters = audio_counters();
    if (s->convolver && command->input) {
      const uint64_t start = audio_usec_now();
      s->convolver->process(command->input, command->output, command->gains[0], command->gains[1]);
      counters.dsp_usec.fetch_add(audio_usec_now() - start, std::memory_order_relaxed);
      counters.dsp_blocks.fetch_add(1, std::memory_order_relaxed);
      note_peak(counters.dsp_peak, peak_of(command->output, samples, counters.dsp_nonfinite));
    } else {
      std::memset(command->output, 0, samples * sizeof(float));
    }
  }
  const uint32_t next = s->status.submitted + 1;
  s->status.submitted = next;
  s->status.result = S_OK;
  s->status.completed = next;
  if (ticket) *ticket = next;
  return S_OK;
}

#define AM_XAPU(name) Function{"xapu.dll", #name, reinterpret_cast<void*>(&my_##name)}
#define AM_CHAD(name) Function{"chad.dll", #name, reinterpret_cast<void*>(&my_##name)}

}  // namespace

void add_audio_streams(std::vector<Function>& out) {
  out.insert(out.end(), {
                            AM_XAPU(XApuConnect),
                            AM_XAPU(XApuDisconnect),
                            AM_XAPU(XApuEnqueueCommand),
                            AM_XAPU(XApuDequeueResult),
                            AM_XAPU(XApuGetResultCount),
                            AM_CHAD(XDspConnectWithMaximumStreamLimit),
                            AM_CHAD(XDspDisconnect),
                            AM_CHAD(XDspActivate),
                            AM_CHAD(XDspDeactivate),
                            AM_CHAD(XDspSubmitCommand),
                        });
}

}  // namespace am::rt::hle

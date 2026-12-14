// XMA2 packets and the WMA Pro frame decoder (xma.h).
//
// The frame layout is WMA Pro's with XMA2's fixed settings: 512 samples per frame, blocks of
// 512, 256 or 128 samples (up to four per channel and frame), a 15-bit length before each frame,
// 8 bits of dynamic range gain, 16-bit sample scaling. A frame: its tile header (how each
// channel's 512 samples split into blocks), then each block in time order: the channels it has,
// their stereo transform (mid/side per band), quantisation step, scale factors and coefficients;
// the coefficients are scaled per band, turned back into samples by an inverse MDCT and overlapped
// with the block before through a sine window.

#include "audio/xma.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <iterator>

#include "audio/xma_tables.h"

namespace am::audio {
namespace {

namespace t = xma_tables;

constexpr uint32_t kLengthBits = 15;
constexpr int kFrame = static_cast<int>(kXmaFrameSamples);
constexpr int kBlockSizes = 3;  // 512, 256 and 128 samples
constexpr int kMinBlock = kFrame >> (kBlockSizes - 1);
constexpr int kMaxBands = 29;
constexpr int kMaxSubframes = kFrame / kMinBlock;
constexpr int kOutSamples = kFrame + kFrame / 2;  // a frame, then the half frame it leaves
constexpr int kLookAheadBytes = 8;
constexpr double kPi = 3.14159265358979323846;

// ---- packets ----

uint32_t be32(const uint8_t* p) {
  return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
}

const uint8_t* packet_at(const XmaInput& in, uint32_t buffer, uint32_t packet) {
  return in.data[buffer] + size_t{packet} * kXmaPacketBytes;
}

XmaPacket header(const XmaInput& in, uint32_t buffer, uint32_t packet) { return xma_packet(packet_at(in, buffer, packet)); }

bool has_packet(const XmaInput& in, uint32_t buffer, uint32_t packet) {
  return buffer < 2 && in.data[buffer] && packet < in.packets[buffer];
}

// `n` (at most 32) bits at bit `bit` of a packet, which they do not run past.
uint32_t packet_bits(const uint8_t* packet, uint32_t bit, uint32_t n) {
  const uint32_t first = bit >> 3, last = (bit + n - 1) >> 3;
  uint64_t v = 0;
  for (uint32_t i = first; i <= last; ++i) v = v << 8 | packet[i];
  const uint32_t shift = (last - first + 1) * 8 - (bit & 7) - n;
  return static_cast<uint32_t>((v >> shift) & ((uint64_t{1} << n) - 1));
}

// The first frame to begin in `packet` of `buffer` or in a later packet of the stream there.
XmaFind first_from_packet(const XmaInput& in, uint32_t buffer, uint32_t packet, XmaPlace* frame) {
  while (has_packet(in, buffer, packet)) {
    const XmaPacket h = header(in, buffer, packet);
    const uint32_t start = kXmaHeaderBits + h.first_frame_bit;
    if (h.frames && start < kXmaPacketBits) {
      *frame = {buffer, packet * kXmaPacketBits + start};
      return XmaFind::found;
    }
    packet += 1 + h.skip;
  }
  return XmaFind::buffer_end;
}

XmaFind after_packet(const XmaInput& in, uint32_t buffer, uint32_t packet, XmaPlace* frame) {
  return first_from_packet(in, buffer, packet + 1 + header(in, buffer, packet).skip, frame);
}

// Reads a stream's bits in order across packets (their headers and other streams' packets left
// out) and from the end of one input buffer into the start of the other.
struct Cursor {
  const XmaInput& in;
  uint32_t buffer, packet, offset;  // offset: bit in the packet

  Cursor(const XmaInput& input, XmaPlace at)
      : in(input), buffer(at.buffer), packet(at.bit / kXmaPacketBits), offset(at.bit % kXmaPacketBits) {}

  XmaPlace place() const { return {buffer, packet * kXmaPacketBits + offset}; }

  // Into the stream's next packet: false when it is in the other buffer and that is not valid.
  bool leave_packet() {
    uint32_t next = packet + 1 + header(in, buffer, packet).skip;
    if (next >= in.packets[buffer]) {
      const uint32_t other = buffer ^ 1;
      next -= in.packets[buffer];
      if (!in.valid[other] || !has_packet(in, other, next)) return false;
      buffer = other;
    }
    packet = next;
    offset = kXmaHeaderBits;
    return true;
  }

  // Passes `n` bits to `take(value, count)` in pieces of at most 32; false as leave_packet.
  template <typename Take>
  bool read(uint32_t n, Take&& take) {
    while (n) {
      if (offset == kXmaPacketBits && !leave_packet()) return false;
      const uint32_t piece = std::min({n, kXmaPacketBits - offset, 32u});
      take(packet_bits(packet_at(in, buffer, packet), offset, piece), piece);
      offset += piece;
      n -= piece;
    }
    return true;
  }
};

// ---- bits of a gathered frame ----

class BitReader {
 public:
  BitReader(const uint8_t* data, uint32_t bits) : data_(data), bits_(bits), bytes_((bits + 7) / 8 + kLookAheadBytes) {}

  uint32_t peek32() const {
    const uint32_t at = pos_ >> 3;
    if (at + 8 > bytes_) return 0;
    uint64_t v;
    std::memcpy(&v, data_ + at, 8);
    v = _byteswap_uint64(v);
    return static_cast<uint32_t>((v << (pos_ & 7)) >> 32);
  }
  uint32_t read(uint32_t n) {
    if (!n) return 0;
    const uint32_t v = n == 32 ? peek32() : peek32() >> (32 - n);
    pos_ += n;
    return v;
  }
  int read_signed(uint32_t n) {
    const uint32_t v = read(n);
    return static_cast<int>(v << (32 - n)) >> (32 - n);
  }
  bool bit() { return read(1) != 0; }
  void skip(uint32_t n) { pos_ += n; }
  uint32_t pos() const { return pos_; }
  uint32_t bits() const { return bits_; }

 private:
  const uint8_t* data_;
  uint32_t bits_, bytes_, pos_ = 0;
};

// A prefix code. The codes are assigned in table order, each the one before plus one at its own
// length; a two-level lookup on the next bits finds them.
class Vlc {
 public:
  static constexpr int kInvalid = INT_MIN;

  template <typename Sym>
  Vlc(const uint8_t* lens, size_t len_stride, const Sym* syms, size_t sym_stride, size_t count, int offset) {
    struct Code {
      uint32_t bits;
      int len, sym;
    };
    std::vector<Code> codes;
    uint32_t code = 0;
    int max_len = 0;
    for (size_t i = 0; i < count; ++i) {
      const int len = lens[i * len_stride];
      codes.push_back({code, len, static_cast<int>(syms[i * sym_stride]) + offset});
      code += 1u << (32 - len);
      max_len = std::max(max_len, len);
    }
    top_bits_ = std::min(kTopBits, max_len);
    top_.assign(size_t{1} << top_bits_, Entry{});
    std::vector<int> longest(top_.size(), 0);
    for (const Code& c : codes) {
      const uint32_t prefix = c.bits >> (32 - top_bits_);
      if (c.len <= top_bits_) {
        for (uint32_t i = 0; i < (1u << (top_bits_ - c.len)); ++i) top_[prefix + i] = {c.sym, static_cast<uint8_t>(c.len), 0, 0};
      } else {
        longest[prefix] = std::max(longest[prefix], c.len);
      }
    }
    for (size_t p = 0; p < top_.size(); ++p) {
      if (!longest[p]) continue;
      top_[p].sub_bits = static_cast<uint8_t>(longest[p] - top_bits_);
      top_[p].sub = static_cast<uint32_t>(sub_.size());
      sub_.resize(sub_.size() + (size_t{1} << top_[p].sub_bits));
    }
    for (const Code& c : codes) {
      if (c.len <= top_bits_) continue;
      const Entry& t = top_[c.bits >> (32 - top_bits_)];
      const uint32_t index = (c.bits << top_bits_) >> (32 - t.sub_bits);
      for (uint32_t i = 0; i < (1u << (t.sub_bits - (c.len - top_bits_))); ++i) sub_[t.sub + index + i] = {c.sym, static_cast<uint8_t>(c.len), 0, 0};
    }
  }

  int read(BitReader& br) const {
    const uint32_t peek = br.peek32();
    const Entry& e = top_[peek >> (32 - top_bits_)];
    if (e.len) {
      br.skip(e.len);
      return e.sym;
    }
    if (!e.sub_bits) return kInvalid;
    const Entry& s = sub_[e.sub + ((peek << top_bits_) >> (32 - e.sub_bits))];
    if (!s.len) return kInvalid;
    br.skip(s.len);
    return s.sym;
  }

 private:
  static constexpr int kTopBits = 9;
  struct Entry {
    int sym = kInvalid;
    uint8_t len = 0, sub_bits = 0;
    uint32_t sub = 0;
  };
  int top_bits_ = 0;
  std::vector<Entry> top_, sub_;
};

struct Complex {
  float re, im;
};

// The inverse MDCT of n coefficients, giving the middle half of its 2n outputs (the rest follows
// from them by symmetry, which the windowed overlap uses): out[i] = -scale * sum over k of
// in[k] * cos(pi / n * (i + n / 2 + 1 / 2 + n / 2) * (k + 1 / 2)), the textbook transform's
// negative, as FFmpeg's WMA Pro decoder computes it (the title's streams decode to within one step
// of FFmpeg's, docs/notes/audio.md). Through a complex FFT of n / 2 points between a rotation
// before and after.
class Imdct {
 public:
  Imdct(int n, double scale) : n_(n) {
    const int half = n / 2;
    const double root = std::sqrt(std::fabs(scale));
    rotate_.resize(half);
    for (int i = 0; i < half; ++i) {
      const double a = kPi / 2 * (i + 1.0 / 8.0) / half;
      rotate_[i] = {static_cast<float>(std::cos(a) * root), static_cast<float>(std::sin(a) * root)};
    }
    twiddle_.resize(half / 2);
    for (int i = 0; i < half / 2; ++i) {
      const double a = 2.0 * kPi * i / half;
      twiddle_[i] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
    }
    reverse_.resize(half);
    int bits = 0;
    while ((1 << bits) < half) ++bits;
    for (int i = 0; i < half; ++i) {
      int r = 0;
      for (int b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
      reverse_[i] = static_cast<uint16_t>(r);
    }
  }

  // `z`: n / 2 entries of scratch; `out` (n samples) may not be `in`.
  void run(const float* in, float* out, Complex* z) const {
    const int half = n_ / 2, quarter = n_ / 4;
    for (int j = 0; j < half; ++j) {
      const float re = in[n_ - 1 - 2 * j], im = in[2 * j];
      const Complex& w = rotate_[j];
      z[reverse_[j]] = {re * w.re - im * w.im, re * w.im + im * w.re};
    }
    for (int len = 2; len <= half; len <<= 1) {
      const int step = half / len;
      for (int i = 0; i < half; i += len) {
        for (int k = 0; k < len / 2; ++k) {
          const Complex w = twiddle_[k * step];
          Complex& a = z[i + k];
          Complex& b = z[i + k + len / 2];
          const Complex bw = {b.re * w.re - b.im * w.im, b.re * w.im + b.im * w.re};
          b = {a.re - bw.re, a.im - bw.im};
          a = {a.re + bw.re, a.im + bw.im};
        }
      }
    }
    for (int i = 0; i < quarter; ++i) {
      const int i0 = quarter + i, i1 = quarter - i - 1;
      const Complex s1 = {z[i1].im, z[i1].re}, s0 = {z[i0].im, z[i0].re};
      const Complex w1 = rotate_[i1], w0 = rotate_[i0];
      z[i1].re = s1.re * w1.im - s1.im * w1.re;
      z[i0].im = s1.re * w1.re + s1.im * w1.im;
      z[i0].re = s0.re * w0.im - s0.im * w0.re;
      z[i1].im = s0.re * w0.re + s0.im * w0.im;
    }
    for (int k = 0; k < half; ++k) {
      out[2 * k] = z[k].re;
      out[2 * k + 1] = z[k].im;
    }
  }

 private:
  int n_;
  std::vector<Complex> rotate_, twiddle_;
  std::vector<uint16_t> reverse_;
};

struct Tables {
  Vlc sf{&t::kScale[0][1], 2, &t::kScale[0][0], 2, std::size(t::kScale), -60};
  Vlc sf_rl{&t::kScaleRl[0][1], 2, &t::kScaleRl[0][0], 2, std::size(t::kScaleRl), 0};
  Vlc coef[2] = {Vlc{t::kCoef0Lens, 1, t::kCoef0Syms, 1, std::size(t::kCoef0Lens), 0},
                 Vlc{&t::kCoef1[0][1], 2, &t::kCoef1[0][0], 2, std::size(t::kCoef1), 0}};
  Vlc vec4{t::kVec4Lens, 1, t::kVec4Syms, 1, std::size(t::kVec4Lens), -1};
  Vlc vec2{&t::kVec2[0][1], 2, &t::kVec2[0][0], 2, std::size(t::kVec2), -1};
  Vlc vec1{&t::kVec1[0][1], 2, &t::kVec1[0][0], 2, std::size(t::kVec1), 0};
  // By block size: 512, 256, 128 samples. The scale takes the coefficients to 16-bit full scale.
  Imdct imdct[kBlockSizes] = {Imdct{512, 1.0 / 256 / 32768}, Imdct{256, 1.0 / 128 / 32768}, Imdct{128, 1.0 / 64 / 32768}};
  // Sine windows of 512, 256 and 128 samples.
  std::vector<float> window[kBlockSizes];

  Tables() {
    for (int i = 0; i < kBlockSizes; ++i) {
      const int n = kFrame >> i;
      window[i].resize(n);
      for (int k = 0; k < n; ++k) window[i][k] = sinf(static_cast<float>((k + 0.5) * (kPi / (2.0 * n))));
    }
  }
};

const Tables& tables() {
  static const Tables* const t = new Tables;
  return *t;
}

int log2_floor(uint32_t v) {
  int r = 0;
  while (v >>= 1) ++r;
  return r;
}

int16_t to_i16(float x) {
  const float v = x * 32768.0f;
  if (v >= 32767.0f) return 32767;
  if (v <= -32768.0f) return -32768;
  return static_cast<int16_t>(lrintf(v));
}

uint32_t large_value(BitReader& br) {
  uint32_t n = 8;
  if (br.bit()) {
    n += 8;
    if (br.bit()) {
      n += 8;
      if (br.bit()) n += 7;
    }
  }
  return br.read(n);
}

}  // namespace

XmaPacket xma_packet(const uint8_t* packet) {
  const uint32_t h = be32(packet);
  return {h >> 26, (h >> 11) & 0x7FFF, h & 0xFF};
}

XmaFind xma_first_frame(const XmaInput& in, XmaPlace at, XmaPlace* frame) {
  const uint32_t packet = at.bit / kXmaPacketBits;
  if (!has_packet(in, at.buffer, packet)) return XmaFind::buffer_end;
  if (at.bit % kXmaPacketBits >= kXmaHeaderBits) {
    *frame = at;
    return XmaFind::found;
  }
  return first_from_packet(in, at.buffer, packet, frame);
}

XmaRead xma_read_frame(const XmaInput& in, XmaPlace at, std::vector<uint8_t>& bytes, uint32_t* bits, XmaPlace* end) {
  bytes.clear();
  if (!has_packet(in, at.buffer, at.bit / kXmaPacketBits) || at.bit % kXmaPacketBits < kXmaHeaderBits) return XmaRead::padding;
  uint32_t length = 0;
  {
    Cursor c(in, at);
    if (!c.read(kLengthBits, [&](uint32_t v, uint32_t n) { length = length << n | v; })) return XmaRead::wait;
  }
  if (length == kXmaMaxFrameBits) return XmaRead::padding;
  if (length <= kLengthBits) return XmaRead::bad_length;
  bytes.reserve((length + 7) / 8 + kLookAheadBytes);
  uint64_t acc = 0;
  uint32_t held = 0;
  Cursor c(in, at);
  const bool whole = c.read(length, [&](uint32_t v, uint32_t n) {
    acc = acc << n | v;
    held += n;
    while (held >= 8) {
      held -= 8;
      bytes.push_back(static_cast<uint8_t>(acc >> held));
    }
  });
  if (!whole) {
    bytes.clear();
    return XmaRead::wait;
  }
  if (held) bytes.push_back(static_cast<uint8_t>(acc << (8 - held)));
  bytes.insert(bytes.end(), kLookAheadBytes, 0);
  *bits = length;
  *end = c.place();
  return XmaRead::ok;
}

XmaFind xma_next_frame(const XmaInput& in, XmaPlace start, XmaPlace end, XmaPlace* next) {
  const uint32_t packet = start.bit / kXmaPacketBits;
  if (!has_packet(in, start.buffer, packet)) return XmaFind::buffer_end;
  // Which of the frames that begin in its packet this one is.
  const XmaPacket h = header(in, start.buffer, packet);
  const uint8_t* data = packet_at(in, start.buffer, packet);
  uint32_t at = kXmaHeaderBits + h.first_frame_bit, number = 0;
  const uint32_t in_packet = start.bit % kXmaPacketBits;
  while (at < in_packet && at + kLengthBits <= kXmaPacketBits) {
    const uint32_t length = packet_bits(data, at, kLengthBits);
    if (length <= kLengthBits || length == kXmaMaxFrameBits) break;
    at += length;
    ++number;
  }
  const bool last = number + 1 >= h.frames;
  if (end.bit % kXmaPacketBits == 0) {
    // It ended with its packet (end points at the next one's header).
    if (!has_packet(in, end.buffer, end.bit / kXmaPacketBits - 1)) return XmaFind::buffer_end;
    return after_packet(in, end.buffer, end.bit / kXmaPacketBits - 1, next);
  }
  const uint32_t end_packet = end.bit / kXmaPacketBits;
  if (end.buffer == start.buffer && end_packet == packet) {
    if (!last) {
      *next = end;
      return XmaFind::found;
    }
    return after_packet(in, start.buffer, packet, next);
  }
  // It ran on into a later packet: frames begin there after its last bits, or none do.
  if (!has_packet(in, end.buffer, end_packet)) return XmaFind::buffer_end;
  const XmaPacket e = header(in, end.buffer, end_packet);
  if (e.frames && kXmaHeaderBits + e.first_frame_bit < kXmaPacketBits) {
    *next = {end.buffer, end_packet * kXmaPacketBits + kXmaHeaderBits + e.first_frame_bit};
    return XmaFind::found;
  }
  return after_packet(in, end.buffer, end_packet, next);
}

// ---- the decoder ----

struct XmaDecoder::State {
  struct Channel {
    int prev_block_len = kFrame;
    int num_subframes = 0;
    int subframe_len[kMaxSubframes] = {};
    int cur_subframe = 0;
    int decoded_samples = 0;
    bool grouped = false;
    bool transmit_coefs = false;
    int quant_step = 0;
    int num_vec_coeffs = 0;
    bool reuse_sf = false;
    int scale_factor_step = 1;
    int max_scale_factor = 0;
    int saved_scale_factors[2][kMaxBands] = {};
    int scale_factor_idx = 0;
    int* scale_factors = saved_scale_factors[0];
    int table_idx = 0;
    float out[kOutSamples] = {};
    float* coeffs = out;
  };
  struct Group {
    int num_channels = 0;
    bool transform = false;
    bool transform_band[kMaxBands] = {};
    float* data[2] = {};
  };

  uint32_t channels, rate;
  int sfb_offsets[kBlockSizes][kMaxBands + 1] = {};
  int num_sfb[kBlockSizes] = {};
  int sf_offsets[kBlockSizes][kBlockSizes][kMaxBands] = {};
  Channel ch[2];
  Group group[2];
  int num_groups = 0;
  // The block being decoded.
  int subframe_len = 0, table_idx = 0, num_bands = 0, esc_len = 0;
  int channels_for_cur = 0, channel_index[2] = {};
  const int* cur_sfb = nullptr;
  bool parsed_all = false, transmit_num_vec_coeffs = false;
  float tmp[kFrame] = {};
  Complex fft[kFrame / 2] = {};

  State(uint32_t c, uint32_t r) : channels(c), rate(r) {
    // The bands at each block size: edges at the critical frequencies, rounded to 4 bins.
    for (int i = 0; i < kBlockSizes; ++i) {
      const int len = kFrame >> i;
      int band = 1;
      for (int x = 0; x < kMaxBands - 1 && sfb_offsets[i][band - 1] < len; ++x) {
        int offset = static_cast<int>((int64_t{len} * 2 * t::kCriticalFreq[x]) / rate + 2);
        offset &= ~3;
        if (offset > sfb_offsets[i][band - 1]) sfb_offsets[i][band++] = offset;
        if (offset >= len) break;
      }
      sfb_offsets[i][band - 1] = len;
      num_sfb[i] = band - 1;
    }
    // Each band's counterpart at the other block sizes, for scale factors kept across them.
    for (int i = 0; i < kBlockSizes; ++i) {
      for (int b = 0; b < num_sfb[i]; ++b) {
        const int offset = ((sfb_offsets[i][b] + sfb_offsets[i][b + 1] - 1) << i) >> 1;
        for (int x = 0; x < kBlockSizes; ++x) {
          int v = 0;
          while (v + 1 < kMaxBands && (sfb_offsets[x][v + 1] << x) < offset) ++v;
          sf_offsets[i][x][b] = v;
        }
      }
    }
  }

  void reset() {
    for (Channel& c : ch) c = Channel{};
  }

  int subframe_length(BitReader& br, int offset) {
    if (offset == kFrame - kMinBlock) return kMinBlock;
    if (br.pos() >= br.bits()) return -1;
    int shift = 0;
    if (br.bit()) shift = 1 + static_cast<int>(br.read(1));
    return kFrame >> shift;
  }

  // How each channel's samples split into blocks.
  bool tile_header(BitReader& br) {
    int num_samples[2] = {};
    bool contains[2] = {};
    int for_cur = static_cast<int>(channels), min_len = 0;
    for (uint32_t c = 0; c < channels; ++c) ch[c].num_subframes = 0;
    const bool fixed = br.bit();
    do {
      for (uint32_t c = 0; c < channels; ++c) {
        if (num_samples[c] == min_len) {
          contains[c] = (fixed || for_cur == 1 || min_len == kFrame - kMinBlock) ? true : br.bit();
        } else {
          contains[c] = false;
        }
      }
      const int len = subframe_length(br, min_len);
      if (len <= 0) return false;
      min_len += len;
      for (uint32_t c = 0; c < channels; ++c) {
        Channel& k = ch[c];
        if (contains[c]) {
          if (k.num_subframes >= kMaxSubframes) return false;
          k.subframe_len[k.num_subframes++] = len;
          num_samples[c] += len;
          if (num_samples[c] > kFrame) return false;
        } else if (num_samples[c] <= min_len) {
          if (num_samples[c] < min_len) {
            for_cur = 0;
            min_len = num_samples[c];
          }
          ++for_cur;
        }
      }
    } while (min_len < kFrame);
    return true;
  }

  bool channel_transform(BitReader& br) {
    num_groups = 0;
    if (channels < 2) return true;
    if (br.bit()) return false;
    int remaining = channels_for_cur;
    for (; remaining && num_groups < channels_for_cur; ++num_groups) {
      Group& g = group[num_groups];
      g.num_channels = remaining;
      g.transform = false;
      float** data = g.data;
      for (int i = 0; i < channels_for_cur; ++i) {
        Channel& k = ch[channel_index[i]];
        if (!k.grouped) *data++ = k.coeffs;
        k.grouped = true;
      }
      if (g.num_channels == 2) {
        if (br.bit()) {
          if (br.bit()) return false;
        } else {
          g.transform = true;  // mid/side
        }
      }
      if (g.transform) {
        if (!br.bit()) {
          for (int b = 0; b < num_bands; ++b) g.transform_band[b] = br.bit();
        } else {
          std::fill(g.transform_band, g.transform_band + num_bands, true);
        }
      }
      remaining -= g.num_channels;
    }
    return true;
  }

  bool scale_factors(BitReader& br) {
    const Tables& tb = tables();
    for (int i = 0; i < channels_for_cur; ++i) {
      Channel& k = ch[channel_index[i]];
      k.scale_factors = k.saved_scale_factors[!k.scale_factor_idx];
      if (k.reuse_sf) {
        const int* offsets = sf_offsets[table_idx][k.table_idx];
        for (int b = 0; b < num_bands; ++b) k.scale_factors[b] = k.saved_scale_factors[k.scale_factor_idx][offsets[b]];
      }
      if (!k.cur_subframe || br.bit()) {
        if (!k.reuse_sf) {
          k.scale_factor_step = static_cast<int>(br.read(2)) + 1;
          int val = 45 / k.scale_factor_step;
          for (int b = 0; b < num_bands; ++b) {
            const int d = tb.sf.read(br);
            if (d == Vlc::kInvalid) return false;
            val += d;
            k.scale_factors[b] = val;
          }
        } else {
          for (int b = 0; b < num_bands; ++b) {
            const int idx = tb.sf_rl.read(br);
            if (idx == Vlc::kInvalid) return false;
            int val, sign, skip;
            if (!idx) {
              const uint32_t code = br.read(14);
              val = static_cast<int>(code >> 6);
              sign = static_cast<int>(code & 1) - 1;
              skip = static_cast<int>((code & 0x3F) >> 1);
            } else if (idx == 1) {
              break;
            } else {
              skip = t::kScaleRlRun[idx];
              val = t::kScaleRlLevel[idx];
              sign = static_cast<int>(br.bit()) - 1;
            }
            b += skip;
            if (b >= num_bands) return false;
            k.scale_factors[b] += (val ^ sign) - sign;
          }
        }
        k.scale_factor_idx = !k.scale_factor_idx;
        k.table_idx = table_idx;
        k.reuse_sf = true;
      }
      k.max_scale_factor = k.scale_factors[0];
      for (int b = 1; b < num_bands; ++b) k.max_scale_factor = std::max(k.max_scale_factor, k.scale_factors[b]);
    }
    return true;
  }

  // The coefficients past the vector-coded ones: runs of zeros and levels, ending early or not.
  void run_level(BitReader& br, const Vlc& vlc, const float* level, const uint16_t* run, float* coeffs, int offset) {
    const int mask = subframe_len - 1;
    for (; offset < subframe_len; ++offset) {
      const int code = vlc.read(br);
      if (code == Vlc::kInvalid) return;
      if (code > 1) {
        offset += run[code];
        coeffs[offset & mask] = br.bit() ? level[code] : -level[code];
      } else if (code == 1) {
        return;  // the rest are zero
      } else {
        const int64_t value = large_value(br);
        if (br.bit()) {
          if (br.bit()) {
            if (br.bit()) return;
            offset += static_cast<int>(br.read(static_cast<uint32_t>(esc_len))) + 4;
          } else {
            offset += static_cast<int>(br.read(2)) + 1;
          }
        }
        coeffs[offset & mask] = static_cast<float>(br.bit() ? value : -value);
      }
    }
  }

  void coefficients(BitReader& br, Channel& k) {
    static constexpr float kValue[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const Tables& tb = tables();
    const int table = br.bit();
    const float* level = table ? t::kCoef1Level : t::kCoef0Level;
    const uint16_t* run = table ? t::kCoef1Run : t::kCoef0Run;
    bool rl_mode = false;
    int cur = 0, zeros = 0;
    while ((transmit_num_vec_coeffs || !rl_mode) && cur + 3 < k.num_vec_coeffs) {
      float vals[4];
      int idx = tb.vec4.read(br);
      if (idx == Vlc::kInvalid) break;
      if (idx < 0) {
        for (int i = 0; i < 4; i += 2) {
          idx = tb.vec2.read(br);
          if (idx == Vlc::kInvalid) return;
          if (idx < 0) {
            uint32_t v0 = static_cast<uint32_t>(tb.vec1.read(br));
            if (v0 == std::size(t::kVec1) - 1) v0 += large_value(br);
            uint32_t v1 = static_cast<uint32_t>(tb.vec1.read(br));
            if (v1 == std::size(t::kVec1) - 1) v1 += large_value(br);
            vals[i] = static_cast<float>(v0);
            vals[i + 1] = static_cast<float>(v1);
          } else {
            vals[i] = kValue[idx >> 4];
            vals[i + 1] = kValue[idx & 0xF];
          }
        }
      } else {
        vals[0] = kValue[idx >> 12];
        vals[1] = kValue[(idx >> 8) & 0xF];
        vals[2] = kValue[(idx >> 4) & 0xF];
        vals[3] = kValue[idx & 0xF];
      }
      for (float v : vals) {
        if (v != 0.0f) {
          k.coeffs[cur] = br.bit() ? v : -v;
          zeros = 0;
        } else {
          k.coeffs[cur] = 0.0f;
          rl_mode |= ++zeros > (subframe_len >> 8);
        }
        ++cur;
      }
    }
    if (cur < subframe_len) {
      std::fill(k.coeffs + cur, k.coeffs + subframe_len, 0.0f);
      run_level(br, tb.coef[table], level, run, k.coeffs, cur);
    }
  }

  void inverse_channel_transform() {
    for (int i = 0; i < num_groups; ++i) {
      const Group& g = group[i];
      if (!g.transform) continue;
      for (int b = 0; b < num_bands; ++b) {
        const int start = cur_sfb[b], end = std::min(cur_sfb[b + 1], subframe_len);
        if (g.transform_band[b]) {
          for (int y = start; y < end; ++y) {
            const float m = g.data[0][y], s = g.data[1][y];
            g.data[0][y] = m - s;
            g.data[1][y] = m + s;
          }
        } else if (channels == 2) {
          for (int y = start; y < end; ++y) {
            g.data[0][y] *= 181.0f / 128;
            g.data[1][y] *= 181.0f / 128;
          }
        }
      }
    }
  }

  // Overlaps each channel's block with the one before through a sine window.
  void window() {
    const Tables& tb = tables();
    for (int i = 0; i < channels_for_cur; ++i) {
      Channel& k = ch[channel_index[i]];
      int len = k.prev_block_len;
      float* start = k.coeffs - len / 2;
      if (subframe_len < len) {
        start += (len - subframe_len) / 2;
        len = subframe_len;
      }
      const float* w = tb.window[log2_floor(kFrame / len)].data();
      const int half = len / 2;
      float* a = start;
      float* b = start + half;
      for (int m = 0, n = half - 1; m < half; ++m, --n) {
        const float s0 = a[m], s1 = b[n], wm = w[m], wn = w[half + n];
        a[m] = s0 * wn - s1 * wm;
        b[n] = s0 * wm + s1 * wn;
      }
      k.prev_block_len = subframe_len;
    }
  }

  bool subframe(BitReader& br) {
    int offset = kFrame, len = kFrame;
    int total = kFrame * static_cast<int>(channels);
    bool transmit = false;
    for (uint32_t c = 0; c < channels; ++c) {
      ch[c].grouped = false;
      if (offset > ch[c].decoded_samples && ch[c].cur_subframe < ch[c].num_subframes) {
        offset = ch[c].decoded_samples;
        len = ch[c].subframe_len[ch[c].cur_subframe];
      }
    }
    channels_for_cur = 0;
    for (uint32_t c = 0; c < channels; ++c) {
      Channel& k = ch[c];
      total -= k.decoded_samples;
      if (offset == k.decoded_samples && k.cur_subframe < k.num_subframes && len == k.subframe_len[k.cur_subframe]) {
        total -= len;
        k.decoded_samples += len;
        channel_index[channels_for_cur++] = static_cast<int>(c);
      }
    }
    if (!channels_for_cur) return false;
    if (!total) parsed_all = true;
    table_idx = log2_floor(static_cast<uint32_t>(kFrame / len));
    num_bands = num_sfb[table_idx];
    cur_sfb = sfb_offsets[table_idx];
    for (int i = 0; i < channels_for_cur; ++i) ch[channel_index[i]].coeffs = &ch[channel_index[i]].out[offset + kFrame / 2];
    subframe_len = len;
    esc_len = log2_floor(static_cast<uint32_t>(len - 1)) + 1;

    if (br.bit()) {  // fill bits
      uint32_t fill = br.read(2);
      if (!fill) {
        const uint32_t n = br.read(4);
        fill = br.read(n) + 1;
      }
      if (br.pos() + fill > br.bits()) return false;
      br.skip(fill);
    }
    if (br.bit()) return false;  // reserved
    if (!channel_transform(br)) return false;
    for (int i = 0; i < channels_for_cur; ++i) {
      Channel& k = ch[channel_index[i]];
      k.transmit_coefs = br.bit();
      transmit |= k.transmit_coefs;
    }
    if (transmit) {
      int quant_step = 90;  // 90 * 16 bits >> 4
      if ((transmit_num_vec_coeffs = br.bit())) {
        const uint32_t bits = static_cast<uint32_t>(log2_floor(static_cast<uint32_t>((len + 3) / 4)) + 1);
        for (int i = 0; i < channels_for_cur; ++i) {
          const int n = static_cast<int>(br.read(bits)) << 2;
          if (n > len) return false;
          ch[channel_index[i]].num_vec_coeffs = n;
        }
      } else {
        for (int i = 0; i < channels_for_cur; ++i) ch[channel_index[i]].num_vec_coeffs = len;
      }
      int step = br.read_signed(6);
      quant_step += step;
      if (step == -32 || step == 31) {
        const int sign = (step == 31) - 1;
        int quant = 0;
        while (br.pos() + 5 < br.bits() && (step = static_cast<int>(br.read(5))) == 31) quant += 31;
        quant_step += ((quant + step) ^ sign) - sign;
      }
      if (channels_for_cur == 1) {
        ch[channel_index[0]].quant_step = quant_step;
      } else {
        const uint32_t modifier_len = br.read(3);
        for (int i = 0; i < channels_for_cur; ++i) {
          Channel& k = ch[channel_index[i]];
          k.quant_step = quant_step;
          if (br.bit()) k.quant_step += modifier_len ? static_cast<int>(br.read(modifier_len)) + 1 : 1;
        }
      }
      if (!scale_factors(br)) return false;
    }
    for (int i = 0; i < channels_for_cur; ++i) {
      Channel& k = ch[channel_index[i]];
      if (k.transmit_coefs && br.pos() < br.bits()) {
        coefficients(br, k);
      } else {
        std::fill(k.coeffs, k.coeffs + len, 0.0f);
      }
    }
    if (transmit) {
      inverse_channel_transform();
      const Imdct& imdct = tables().imdct[table_idx];
      for (int i = 0; i < channels_for_cur; ++i) {
        Channel& k = ch[channel_index[i]];
        for (int b = 0; b < num_bands; ++b) {
          const int start = cur_sfb[b], end = std::min(cur_sfb[b + 1], len);
          const int exp = k.quant_step - (k.max_scale_factor - k.scale_factors[b]) * k.scale_factor_step;
          const float quant = static_cast<float>(std::pow(10.0, exp / 20.0));
          for (int y = start; y < end; ++y) tmp[y] = k.coeffs[y] * quant;
        }
        imdct.run(tmp, k.coeffs, fft);
      }
    }
    window();
    for (int i = 0; i < channels_for_cur; ++i) {
      Channel& k = ch[channel_index[i]];
      if (k.cur_subframe >= k.num_subframes) return false;
      ++k.cur_subframe;
    }
    return true;
  }

  bool frame(BitReader& br) {
    const uint32_t length = br.read(kLengthBits);
    if (!tile_header(br)) return false;
    if (channels > 1 && br.bit()) {
      if (br.bit()) br.skip(4 * channels * channels);  // post-processing transform, unused
    }
    br.skip(8);  // dynamic range gain, unused
    if (br.bit()) {
      // Trims at the start and end, which only WMA Pro files apply.
      if (br.bit()) br.skip(10);
      if (br.bit()) br.skip(10);
    }
    parsed_all = false;
    for (uint32_t c = 0; c < channels; ++c) {
      ch[c].decoded_samples = 0;
      ch[c].cur_subframe = 0;
      ch[c].reuse_sf = false;
    }
    while (!parsed_all) {
      if (!subframe(br)) return false;
    }
    // The length covers what was read, a bit, then the bit saying whether a frame follows.
    return br.pos() <= br.bits() && length == br.pos() + 2;
  }
};

XmaDecoder::XmaDecoder(uint32_t channels, uint32_t sample_rate)
    : s_(std::make_unique<State>(std::clamp<uint32_t>(channels, 1, 2), sample_rate)) {}
XmaDecoder::~XmaDecoder() = default;

uint32_t XmaDecoder::channels() const { return s_->channels; }
uint32_t XmaDecoder::sample_rate() const { return s_->rate; }

void XmaDecoder::reset() { s_->reset(); }

bool XmaDecoder::decode(const uint8_t* frame, uint32_t bits, int16_t* out) {
  BitReader br(frame, bits);
  const uint32_t channels = s_->channels;
  if (!s_->frame(br)) {
    std::fill(out, out + kFrame * channels, int16_t{0});
    s_->reset();
    return false;
  }
  for (uint32_t c = 0; c < channels; ++c) {
    float* o = s_->ch[c].out;
    for (int i = 0; i < kFrame; ++i) out[i * channels + c] = to_i16(o[i]);
    std::memmove(o, o + kFrame, sizeof(float) * kFrame / 2);
  }
  return true;
}

void XmaDecoder::flush(int16_t* out) {
  const uint32_t channels = s_->channels;
  for (uint32_t c = 0; c < channels; ++c) {
    for (int i = 0; i < kFrame / 2; ++i) out[i * channels + c] = to_i16(s_->ch[c].out[i]);
  }
  s_->reset();
}

XmaDecoder::Carry XmaDecoder::carry() const {
  Carry carry;
  carry.channels = s_->channels;
  carry.samples.resize(size_t{kFrame / 2} * s_->channels);
  for (uint32_t c = 0; c < s_->channels; ++c) {
    carry.block_len[c] = static_cast<uint16_t>(s_->ch[c].prev_block_len);
    for (int i = 0; i < kFrame / 2; ++i) carry.samples[i * s_->channels + c] = s_->ch[c].out[i];
  }
  return carry;
}

bool XmaDecoder::resume(const Carry& carry) {
  if (carry.channels != s_->channels || carry.samples.size() != size_t{kFrame / 2} * s_->channels) return false;
  for (uint32_t c = 0; c < s_->channels; ++c) {
    const int len = carry.block_len[c];
    if (len < kMinBlock || len > kFrame || (len & (len - 1))) return false;
  }
  for (float v : carry.samples) {
    if (!std::isfinite(v)) return false;
  }
  s_->reset();
  for (uint32_t c = 0; c < s_->channels; ++c) {
    s_->ch[c].prev_block_len = carry.block_len[c];
    for (int i = 0; i < kFrame / 2; ++i) s_->ch[c].out[i] = carry.samples[i * s_->channels + c];
  }
  return true;
}

}  // namespace am::audio

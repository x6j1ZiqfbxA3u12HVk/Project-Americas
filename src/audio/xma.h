#pragma once
// XMA2, the console's compressed audio, as its hardware decoder reads it (docs/notes/audio.md,
// part 2).
//
// A stream is 2 KiB packets. Each packet starts with a 32-bit big-endian header: the number of
// frames that begin in it (6 bits), the bit where the first of them begins, counted after the
// header (15 bits; the bits before it end the frame that began in an earlier packet), 3 bits of
// metadata and how many packets of other streams follow it before this stream's next packet
// (8 bits). A frame is a WMA Pro frame of 512 samples per channel: a 15-bit length (in bits,
// the length field included), the frame, then a bit saying whether another frame follows. Frames
// run on across packets; padding after a packet's last frame is all ones.
//
// The hardware takes a stream from two input buffers of whole packets (a context's "left" and
// "right" buffers), so a frame can run on from the end of one into the start of the other.
// XmaInput is that pair; XmaPlace a bit in one of them.
//
// XmaDecoder decodes one stream's frames in order. Its output trails its input by half a frame:
// each frame gives 512 samples, the first 256 finishing the frame before. What a frame leaves for
// the next (the half frame and the last block's length) is its carry, which the console keeps in
// the context's overlap buffer so the next context of a voice goes on from it.

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace am::audio {

inline constexpr uint32_t kXmaPacketBytes = 2048;
inline constexpr uint32_t kXmaPacketBits = kXmaPacketBytes * 8;
inline constexpr uint32_t kXmaHeaderBits = 32;
inline constexpr uint32_t kXmaFrameSamples = 512;     // per channel
inline constexpr uint32_t kXmaSubframeSamples = 128;  // the hardware's unit of output
inline constexpr uint32_t kXmaMaxFrameBits = 0x7FFF;  // the length field's largest; all ones is padding

struct XmaPacket {
  uint32_t frames = 0;           // frames that begin in this packet
  uint32_t first_frame_bit = 0;  // where the first begins, after the header
  uint32_t skip = 0;             // other streams' packets after this one
};
XmaPacket xma_packet(const uint8_t* packet);

struct XmaInput {
  const uint8_t* data[2] = {};
  uint32_t packets[2] = {};
  bool valid[2] = {};
};

struct XmaPlace {
  uint32_t buffer = 0;
  uint32_t bit = 0;  // from the start of the buffer
  bool operator==(const XmaPlace&) const = default;
};

enum class XmaFind {
  found,
  buffer_end,  // no frame begins after this in the buffer
};

// The first frame at or after `at`: `at` itself when it is past the header of its packet,
// otherwise the first frame that begins in that packet or a later one of the stream.
XmaFind xma_first_frame(const XmaInput& in, XmaPlace at, XmaPlace* frame);

enum class XmaRead {
  ok,
  padding,     // the bits at the place are padding (or too few to be a frame): no frame there
  bad_length,  // a length shorter than its own field
  wait,        // the frame runs on into the other buffer, which is not valid yet
};

// The frame that begins at `at`, gathered into `bytes` (its bits from the length field on, MSB
// first, packet headers and other streams' packets left out, then zero bytes so a reader can
// look ahead); `bits` its length, `end` the place after its last bit.
XmaRead xma_read_frame(const XmaInput& in, XmaPlace at, std::vector<uint8_t>& bytes, uint32_t* bits, XmaPlace* end);

// Where the frame after the one at `start`, which ended at `end`, begins: right after it, unless
// it was the last to begin in its packet and the rest of the packet is padding.
XmaFind xma_next_frame(const XmaInput& in, XmaPlace start, XmaPlace end, XmaPlace* next);

class XmaDecoder {
 public:
  // `sample_rate`: 24000, 32000, 44100 or 48000 (the context's rate), which sets the bands.
  XmaDecoder(uint32_t channels, uint32_t sample_rate);
  ~XmaDecoder();
  XmaDecoder(const XmaDecoder&) = delete;
  XmaDecoder& operator=(const XmaDecoder&) = delete;

  uint32_t channels() const;
  uint32_t sample_rate() const;

  // Forgets earlier frames: the next frame starts from silence.
  void reset();

  // Decodes the frame in `frame` (`bits` bits, as xma_read_frame gives it) into 512 samples per
  // channel, interleaved, at `out`. False for a frame that does not decode: its samples are then
  // silence and the decoder starts over.
  bool decode(const uint8_t* frame, uint32_t bits, int16_t* out);

  // What the next frame would add to: half a frame per channel, interleaved, then the decoder
  // starts over (the end of a stream).
  void flush(int16_t* out);

  struct Carry {
    uint32_t channels = 0;
    std::array<uint16_t, 2> block_len{};  // each channel's last block
    std::vector<float> samples;           // kXmaFrameSamples / 2 per channel, interleaved
  };
  Carry carry() const;
  // Goes on from what a decoder of the same channels carried; false (and nothing changed) for a
  // carry of other channels or one that cannot be.
  bool resume(const Carry& carry);

 private:
  struct State;
  std::unique_ptr<State> s_;
};

}  // namespace am::audio

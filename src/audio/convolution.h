// The XDSP's convolution (chad.dll): blocks of B input frames convolved with an impulse response
// the title hands over in the frequency domain, uniformly partitioned (docs/notes/audio.md,
// part 3).
//
// The response is blocks of B complex values: block p holds bins 0 to B - 1 (no Nyquist bin) of
// the 2B-point transform of h[(p - 1)B, (p + 1)B), blocks overlapping by B with B zeros before
// the first (measured on the title's responses). A last block that starts with 0xFFFFACE1 is the
// reduction table: from each entry's block on, only that many bins of a block count.
//
// Each command transforms its block with B zeros after it, multiplies the spectra of the last
// blocks with the response's blocks, and gives the inverse transform's second half: x * h exactly,
// but for the dropped Nyquist bin, as the hardware's blocks leave it.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace am::audio {

class Convolver {
 public:
  // `response`: `floats` floats as the title activates the stream with. Its blocks are copied: the
  // title may free the response once XDspActivate returns (GDK, XDspActivate's remarks). Null for
  // a block size the hardware does not take (512 or 1024) or a response without a block.
  static std::unique_ptr<Convolver> make(uint32_t frames, const float* response, uint32_t floats);

  // One command: `frames` samples in, `frames` out, the output scaled from `begin` at its first
  // frame by (end - begin) / frames a frame. Uses AVX2 and FMA.
  void process(const float* in, float* out, float begin, float end);

  uint32_t blocks() const { return blocks_; }  // response blocks, the reduction table not counted

 private:
  struct Fft;
  Convolver(const Fft& fft, const float* response, uint32_t blocks, std::vector<uint32_t> bins);

  const Fft& fft_;
  std::vector<float> response_;  // the response's blocks, the reduction table not among them
  uint32_t blocks_;
  std::vector<uint32_t> bins_;  // per response block, the bins it uses
  std::vector<float> spectra_;  // the last `blocks_` input blocks' spectra, a ring
  uint32_t head_ = 0;
  std::vector<float> sum_;  // the spectra's sum, then the inverse transform's 2B samples
};

}  // namespace am::audio

#pragma once
// The XAPU's sample-rate converter ("HSRC", GDK: XAPU overview): float frames in, float frames out
// at `pitch` input frames per output frame (1/8 to 8). The pitch moves toward each call's target
// by its ramp rate per output frame.
//
// Band-limited interpolation: every output frame is the input weighted by a Kaiser-windowed sinc
// centred on its position, eight zero crossings each side. Above a pitch of 1 the sinc widens by
// the pitch, so its cutoff follows the output's Nyquist frequency and nothing aliases. The
// weights of each output frame are normalised to sum to 1 (no ripple at DC). At a pitch of 1 on a
// whole input frame the weights are exactly 1 and 0s: the input comes out unchanged.
//
// An output frame needs the input up to eight zero crossings past it, so input is held until
// that much follows it (the converter's latency: 8 frames at pitches up to 1).

#include <cstddef>
#include <cstdint>
#include <vector>

namespace am::audio {

class RateConverter {
 public:
  static constexpr float kMinPitch = 0.125f;
  static constexpr float kMaxPitch = 8.0f;
  // The GDK's smallest ramp rate: below it the pitch stays where it is.
  static constexpr float kMinRamp = 1.0f / 262144.0f;

  RateConverter(uint32_t channels, float start_pitch);

  // Back to as made: no input, no output, the start pitch.
  void reset();

  // Appends `frames` interleaved input frames.
  void push(const float* samples, size_t frames);

  // Converts as far as the input reaches. Returns the input frames this used up.
  size_t run(float target_pitch, float ramp);

  // Takes up to `frames` converted frames, interleaved, or deinterleaved (`right` != nullptr:
  // channel 0 to `out`, channel 1 to `right`). Returns the frames taken.
  size_t take(float* out, float* right, size_t frames);

  size_t pending_input() const;   // input frames not converted past yet
  size_t pending_output() const;  // converted frames not taken yet
  float pitch() const { return pitch_; }
  uint32_t channels() const { return channels_; }

 private:
  void compact();

  uint32_t channels_;
  float start_pitch_;
  float pitch_;
  std::vector<float> in_;   // interleaved; frame 0 is the oldest kept
  double pos_ = 0;          // the next output frame's position, in frames of in_
  std::vector<float> out_;  // interleaved converted frames; out_head_ is the next to take
  size_t out_head_ = 0;
  std::vector<float> weights_;
};

}  // namespace am::audio

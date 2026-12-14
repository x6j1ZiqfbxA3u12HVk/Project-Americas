#include "audio/rate_converter.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace am::audio {
namespace {

constexpr int kZeroCrossings = 8;  // the sinc's reach each side, in zero crossings
constexpr int kTableSteps = 512;   // table entries per zero crossing (linear between them)
constexpr double kBeta = 8.0;      // the Kaiser window's shape: about 80 dB of stopband
// The farthest a tap reaches back, in input frames (the widest sinc, at the largest pitch), plus
// one: the input kept behind the next output frame.
constexpr size_t kReach = size_t(kZeroCrossings * RateConverter::kMaxPitch) + 1;

double bessel_i0(double x) {
  double sum = 1, term = 1;
  for (int k = 1; k < 64; ++k) {
    const double h = x / (2.0 * k);
    term *= h * h;
    sum += term;
    if (term < sum * 1e-17) break;
  }
  return sum;
}

// The windowed sinc from 0 to kZeroCrossings zero crossings, kTableSteps entries per crossing,
// and a 0 past the end.
const std::vector<float>& kernel() {
  static const std::vector<float> table = [] {
    const int n = kZeroCrossings * kTableSteps;
    std::vector<float> t(size_t(n) + 2, 0.0f);
    const double i0_beta = bessel_i0(kBeta);
    for (int i = 0; i <= n; ++i) {
      const double u = double(i) / kTableSteps;
      const double r = u / kZeroCrossings;
      const double window = bessel_i0(kBeta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0_beta;
      const double sinc = i == 0 ? 1.0 : std::sin(std::numbers::pi * u) / (std::numbers::pi * u);
      t[size_t(i)] = float(sinc * window);
    }
    return t;
  }();
  return table;
}

// The kernel `u` zero crossings from its centre (u >= 0).
float kernel_at(const std::vector<float>& t, double u) {
  const double x = u * kTableSteps;
  const size_t i = size_t(x);
  if (i + 1 >= t.size()) return 0.0f;
  const float f = float(x - double(i));
  return t[i] + (t[i + 1] - t[i]) * f;
}

float clamp_pitch(float p, float fallback) {
  return std::isfinite(p) ? std::clamp(p, RateConverter::kMinPitch, RateConverter::kMaxPitch) : fallback;
}

}  // namespace

RateConverter::RateConverter(uint32_t channels, float start_pitch)
    : channels_(channels), start_pitch_(clamp_pitch(start_pitch, 1.0f)), pitch_(start_pitch_) {
  reset();
}

void RateConverter::reset() {
  pitch_ = start_pitch_;
  // Silence behind the first input frame, so the first output frame has its history.
  in_.assign(kReach * channels_, 0.0f);
  pos_ = double(kReach);
  out_.clear();
  out_head_ = 0;
}

void RateConverter::push(const float* samples, size_t frames) {
  in_.insert(in_.end(), samples, samples + frames * channels_);
}

size_t RateConverter::run(float target_pitch, float ramp) {
  const float target = clamp_pitch(target_pitch, pitch_);
  ramp = std::isfinite(ramp) ? std::fabs(ramp) : 0.0f;
  const std::vector<float>& table = kernel();
  const size_t ch = channels_;
  const size_t frames = in_.size() / ch;
  const size_t start = size_t(pos_);
  for (;;) {
    const double scale = pitch_ > 1.0f ? 1.0 / pitch_ : 1.0;
    const double half = kZeroCrossings / scale;
    const size_t last = size_t(std::floor(pos_ + half));
    if (last >= frames) break;  // the input this frame needs has not come yet
    const size_t centre = size_t(pos_);
    if (pitch_ == 1.0f && pos_ == double(centre)) {
      // On an input frame at the input's own rate: that frame, unchanged.
      out_.insert(out_.end(), in_.begin() + ptrdiff_t(centre * ch), in_.begin() + ptrdiff_t((centre + 1) * ch));
    } else {
      const size_t first = size_t(std::ceil(pos_ - half));
      weights_.clear();
      double sum = 0;
      for (size_t i = first; i <= last; ++i) {
        const float w = kernel_at(table, std::fabs(pos_ - double(i)) * scale);
        weights_.push_back(w);
        sum += w;
      }
      const float norm = sum != 0 ? float(1.0 / sum) : 0.0f;
      for (size_t c = 0; c < ch; ++c) {
        float acc = 0;
        const float* x = in_.data() + first * ch + c;
        for (size_t k = 0; k < weights_.size(); ++k) acc += weights_[k] * x[k * ch];
        out_.push_back(acc * norm);
      }
    }
    pos_ += pitch_;
    if (ramp >= kMinRamp) pitch_ = pitch_ < target ? std::min(pitch_ + ramp, target) : std::max(pitch_ - ramp, target);
  }
  const size_t used = std::min(size_t(pos_), frames) - std::min(start, frames);
  compact();
  return used;
}

void RateConverter::compact() {
  const size_t frames = in_.size() / channels_;
  const size_t at = std::min(size_t(pos_), frames);
  if (at <= kReach) return;
  const size_t drop = at - kReach;
  in_.erase(in_.begin(), in_.begin() + ptrdiff_t(drop * channels_));
  pos_ -= double(drop);
}

size_t RateConverter::take(float* out, float* right, size_t frames) {
  const size_t ch = channels_;
  const size_t n = std::min(frames, pending_output());
  const float* src = out_.data() + out_head_;
  if (right && ch == 2) {
    for (size_t i = 0; i < n; ++i) {
      out[i] = src[2 * i];
      right[i] = src[2 * i + 1];
    }
  } else {
    std::copy(src, src + n * ch, out);
  }
  out_head_ += n * ch;
  if (out_head_ == out_.size()) {
    out_.clear();
    out_head_ = 0;
  } else if (out_head_ * 2 >= out_.size()) {
    out_.erase(out_.begin(), out_.begin() + ptrdiff_t(out_head_));
    out_head_ = 0;
  }
  return n;
}

size_t RateConverter::pending_input() const {
  const size_t frames = in_.size() / channels_;
  const size_t at = size_t(pos_);
  return frames > at ? frames - at : 0;
}

size_t RateConverter::pending_output() const { return (out_.size() - out_head_) / channels_; }

}  // namespace am::audio

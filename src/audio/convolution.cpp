// The XDSP's convolution: see convolution.h. Our own code; the response's layout and the
// reduction table are measured on the title's responses and the GDK's pages (docs/notes/audio.md,
// part 3).

#include "audio/convolution.h"

#include <immintrin.h>

#include <cmath>
#include <cstring>
#include <utility>

namespace am::audio {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kReductionMark = 0xFFFFACE1u;
constexpr uint32_t kReductionEntries = 15;
constexpr uint32_t kFirstReducible = 8;  // the first block an entry may cut
constexpr uint32_t kBinStep = 16;        // cut-offs are multiples of this

// acc[k] += x[k] * h[k] over n complex values (interleaved re, im; n a multiple of 4).
void multiply_add(float* acc, const float* x, const float* h, uint32_t n) {
  for (uint32_t i = 0; i < 2 * n; i += 8) {
    const __m256 a = _mm256_loadu_ps(x + i);
    const __m256 b = _mm256_loadu_ps(h + i);
    const __m256 cross = _mm256_mul_ps(_mm256_permute_ps(a, 0xB1), _mm256_movehdup_ps(b));  // (ai bi, ar bi)
    const __m256 product = _mm256_fmaddsub_ps(a, _mm256_moveldup_ps(b), cross);            // (ar br - ai bi, ai br + ar bi)
    _mm256_storeu_ps(acc + i, _mm256_add_ps(_mm256_loadu_ps(acc + i), product));
  }
}

}  // namespace

// An m-point complex transform (radix 2, interleaved re, im) and the 2m-point real transform
// built on it: the reals read as m complex values, then split into the transforms of the even
// and odd samples.
struct Convolver::Fft {
  explicit Fft(uint32_t points) : m(points) {
    uint32_t bits = 0;
    while ((1u << bits) < m) ++bits;
    for (uint32_t i = 0; i < m; ++i) {
      uint32_t r = 0;
      for (uint32_t b = 0; b < bits; ++b) r |= ((i >> b) & 1u) << (bits - 1 - b);
      if (i < r) swaps.emplace_back(i, r);
    }
    twiddle.resize(m);
    for (uint32_t k = 0; k < m / 2; ++k) {
      const double a = -2.0 * kPi * k / m;
      twiddle[2 * k] = static_cast<float>(std::cos(a));
      twiddle[2 * k + 1] = static_cast<float>(std::sin(a));
    }
    split.resize(2 * size_t{m});
    for (uint32_t k = 0; k < m; ++k) {
      const double a = -kPi * k / m;  // W = e^(-2 pi i k / 2m)
      split[2 * k] = static_cast<float>(std::cos(a));
      split[2 * k + 1] = static_cast<float>(std::sin(a));
    }
  }

  // In place; the inverse unscaled.
  void complex(float* z, bool inverse) const {
    for (const auto& [i, j] : swaps) {
      std::swap(z[2 * i], z[2 * j]);
      std::swap(z[2 * i + 1], z[2 * j + 1]);
    }
    for (uint32_t len = 2; len <= m; len <<= 1) {
      const uint32_t half = len / 2, step = m / len;
      for (uint32_t i = 0; i < m; i += len) {
        for (uint32_t k = 0; k < half; ++k) {
          const float wr = twiddle[2 * k * step];
          const float wi = inverse ? -twiddle[2 * k * step + 1] : twiddle[2 * k * step + 1];
          float* a = z + 2 * (i + k);
          float* b = a + 2 * half;
          const float br = b[0] * wr - b[1] * wi, bi = b[0] * wi + b[1] * wr;
          b[0] = a[0] - br;
          b[1] = a[1] - bi;
          a[0] += br;
          a[1] += bi;
        }
      }
    }
  }

  // 2m reals in `io` -> bins 0 to m - 1 of their transform (m complex values; the Nyquist bin
  // dropped). X[k] = E[k] + W^k O[k], E and O the even and odd samples' transforms.
  void forward(float* io) const {
    complex(io, false);
    const float r0 = io[0], i0 = io[1];
    io[0] = r0 + i0;
    io[1] = 0.0f;
    for (uint32_t k = 1; k <= m / 2; ++k) {
      const uint32_t c = m - k;
      const float zr = io[2 * k], zi = io[2 * k + 1], cr = io[2 * c], ci = io[2 * c + 1];
      const float er = 0.5f * (zr + cr), ei = 0.5f * (zi - ci);   // (Z[k] + conj Z[c]) / 2
      const float orr = 0.5f * (zi + ci), oi = -0.5f * (zr - cr);  // (Z[k] - conj Z[c]) / 2i
      const float wr = split[2 * k], wi = split[2 * k + 1];
      const float tr = wr * orr - wi * oi, ti = wr * oi + wi * orr;
      io[2 * k] = er + tr;  // X[k] = E + T; X[c] = conj(E - T)
      io[2 * k + 1] = ei + ti;
      io[2 * c] = er - tr;
      io[2 * c + 1] = ti - ei;
    }
  }

  // Bins 0 to m - 1 in `io` (the Nyquist bin zero) -> the 2m reals they transform from.
  void inverse(float* io) const {
    {
      const float r = 0.5f * io[0], i = 0.5f * io[1];  // E = O = X[0] / 2
      io[0] = r - i;
      io[1] = i + r;
    }
    for (uint32_t k = 1; k <= m / 2; ++k) {
      const uint32_t c = m - k;
      const float ar = io[2 * k], ai = io[2 * k + 1], br = io[2 * c], bi = io[2 * c + 1];
      const float er = 0.5f * (ar + br), ei = 0.5f * (ai - bi);  // (X[k] + conj X[c]) / 2
      const float dr = 0.5f * (ar - br), di = 0.5f * (ai + bi);  // (X[k] - conj X[c]) / 2
      const float wr = split[2 * k], wi = -split[2 * k + 1];     // W^-k
      const float orr = dr * wr - di * wi, oi = dr * wi + di * wr;
      io[2 * k] = er - oi;  // Z[k] = E + i O; Z[c] = conj E + i conj O
      io[2 * k + 1] = ei + orr;
      io[2 * c] = er + oi;
      io[2 * c + 1] = orr - ei;
    }
    complex(io, true);
    const float scale = 1.0f / static_cast<float>(m);
    for (uint32_t i = 0; i < 2 * m; ++i) io[i] *= scale;
  }

  uint32_t m;
  std::vector<std::pair<uint32_t, uint32_t>> swaps;
  std::vector<float> twiddle, split;
};

std::unique_ptr<Convolver> Convolver::make(uint32_t frames, const float* response, uint32_t floats) {
  static const Fft fft512(512), fft1024(1024);
  if ((frames != 512 && frames != 1024) || !response) return nullptr;
  const size_t per_block = 2 * size_t{frames};
  uint32_t blocks = static_cast<uint32_t>(floats / per_block);
  if (!blocks) return nullptr;
  std::vector<uint32_t> bins;
  const unsigned char* last = reinterpret_cast<const unsigned char*>(response + (blocks - 1) * per_block);
  uint32_t mark;
  std::memcpy(&mark, last, sizeof mark);
  if (mark == kReductionMark) {
    --blocks;
    bins.assign(blocks, frames);
    // Entries (cut-off, first block), each counted while its block is above the one before.
    int64_t previous = -1;
    for (uint32_t e = 0; e < kReductionEntries; ++e) {
      uint16_t entry[2];
      std::memcpy(entry, last + 4 + 4 * e, sizeof entry);
      const uint32_t cut = entry[0], first = entry[1];
      if (int64_t{first} <= previous || first < kFirstReducible || !cut || cut % kBinStep || cut > frames) break;
      for (uint32_t p = first; p < blocks; ++p) bins[p] = cut;
      previous = first;
    }
  } else {
    bins.assign(blocks, frames);
  }
  if (!blocks) return nullptr;
  return std::unique_ptr<Convolver>(new Convolver(frames == 512 ? fft512 : fft1024, response, blocks, std::move(bins)));
}

Convolver::Convolver(const Fft& fft, const float* response, uint32_t blocks, std::vector<uint32_t> bins)
    : fft_(fft), response_(response, response + size_t{blocks} * 2 * fft.m), blocks_(blocks), bins_(std::move(bins)),
      spectra_(size_t{blocks} * 2 * fft.m, 0.0f), sum_(2 * size_t{fft.m}, 0.0f) {}

void Convolver::process(const float* in, float* out, float begin, float end) {
  const uint32_t b = fft_.m;
  const size_t per_block = 2 * size_t{b};
  float* x = spectra_.data() + head_ * per_block;
  std::memcpy(x, in, b * sizeof(float));
  std::memset(x + b, 0, b * sizeof(float));
  fft_.forward(x);
  std::memset(sum_.data(), 0, per_block * sizeof(float));
  for (uint32_t p = 0; p < blocks_; ++p) {
    const uint32_t slot = (head_ + blocks_ - p) % blocks_;
    multiply_add(sum_.data(), spectra_.data() + slot * per_block, response_.data() + p * per_block, bins_[p]);
  }
  head_ = (head_ + 1) % blocks_;
  fft_.inverse(sum_.data());
  const float step = (end - begin) / static_cast<float>(b);
  for (uint32_t i = 0; i < b; ++i) out[i] = sum_[b + i] * (begin + step * static_cast<float>(i));
}

}  // namespace am::audio

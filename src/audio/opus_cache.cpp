#include "audio/opus_cache.h"

#include <opus.h>

#include <intrin.h>

#include <cstring>
#include <utility>

namespace am::audio {
namespace {

uint64_t mix(uint64_t a, uint64_t b) {
  uint64_t hi = 0;
  const uint64_t lo = _umul128(a, b, &hi);
  return lo ^ hi;
}

// The start after `key` and `packet`: two 64-bit lanes, each a multiply-fold over the packet's
// 8-byte words with its own constants, seeded by the previous key and the length.
OpusDecodeCache::Key chain(const OpusDecodeCache::Key& key, const uint8_t* p, size_t n) {
  constexpr uint64_t k0 = 0xa0761d6478bd642full, k1 = 0xe7037ed1a0b428dbull, k2 = 0x8ebc6af09c88c6e3ull, k3 = 0x589965cc75374cc3ull;
  uint64_t a = key.a ^ k0 ^ n, b = key.b ^ k2 ^ (n << 32);
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w = 0;
    std::memcpy(&w, p + i, 8);
    a = mix(a ^ w, k1);
    b = mix(b ^ w, k3) + (a >> 29);
  }
  uint64_t w = 0;
  if (i < n) std::memcpy(&w, p + i, n - i);
  a = mix(a ^ w ^ k2, k1 ^ (n - i));
  b = mix(b ^ w ^ k0, k3 ^ a);
  return {mix(a, k3 ^ b), b ^ (a >> 31) ^ 1};
}

OpusDecodeCache::Key seed(int channels) { return {0x9e3779b97f4a7c15ull * static_cast<uint64_t>(channels), 0x632be59bd9b4e019ull}; }

constexpr size_t kSeenBits = 18;  // 262,144 tags (2 MiB): the starts of about ten minutes of play

}  // namespace

OpusDecodeCache::OpusDecodeCache(size_t budget_bytes) : budget_(budget_bytes), seen_(size_t{1} << kSeenBits, 0) {}

const std::vector<float>* OpusDecodeCache::find(const Key& key, const uint8_t* packet, size_t size, int* frames) {
  const auto it = map_.find(key);
  if (it == map_.end()) return nullptr;
  Entry& e = it->second;
  if (e.packet.size() != size || std::memcmp(e.packet.data(), packet, size) != 0) return nullptr;
  uses_.splice(uses_.begin(), uses_, e.use);
  *frames = e.frames;
  return &e.pcm;
}

void OpusDecodeCache::decoded(const Key& key, const uint8_t* packet, size_t size, const float* pcm, int frames, int channels) {
  uint64_t& tag = seen_[key.a & ((size_t{1} << kSeenBits) - 1)];
  if (tag != key.b) {  // its first play: remembered only
    tag = key.b;
    return;
  }
  if (map_.count(key)) return;  // (a packet that differs at the same start: kept as it was)
  Entry e;
  e.packet.assign(packet, packet + size);
  e.pcm.assign(pcm, pcm + size_t(frames) * channels);
  e.frames = frames;
  const size_t cost = e.pcm.size() * sizeof(float) + size + sizeof(Entry) + 64;
  uses_.push_front(key);
  e.use = uses_.begin();
  map_.emplace(key, std::move(e));
  bytes_ += cost;
  while (bytes_ > budget_ && !uses_.empty()) {
    const auto old = map_.find(uses_.back());
    bytes_ -= old->second.pcm.size() * sizeof(float) + old->second.packet.size() + sizeof(Entry) + 64;
    map_.erase(old);
    uses_.pop_back();
  }
}

OpusStream::OpusStream(OpusStream&& other) noexcept { *this = std::move(other); }

OpusStream& OpusStream::operator=(OpusStream&& other) noexcept {
  if (this != &other) {
    if (decoder_) opus_decoder_destroy(decoder_);
    decoder_ = std::exchange(other.decoder_, nullptr);
    channels_ = std::exchange(other.channels_, 0);
    start_ = other.start_;
    skipped_ = std::move(other.skipped_);
    served_ = other.served_;
    caught_up_ = other.caught_up_;
  }
  return *this;
}

OpusStream::~OpusStream() {
  if (decoder_) opus_decoder_destroy(decoder_);
}

bool OpusStream::open(int channels) {
  if (decoder_) opus_decoder_destroy(decoder_);
  int err = OPUS_OK;
  decoder_ = opus_decoder_create(48000, channels, &err);
  if (err != OPUS_OK || !decoder_) {
    if (decoder_) opus_decoder_destroy(decoder_);
    decoder_ = nullptr;
    channels_ = 0;
    return false;
  }
  channels_ = channels;
  restart();
  return true;
}

void OpusStream::reset() {
  if (!decoder_) return;
  opus_decoder_ctl(decoder_, OPUS_RESET_STATE);
  restart();
}

void OpusStream::restart() {
  start_ = seed(channels_);
  skipped_.clear();
}

int OpusStream::decode(const uint8_t* packet, size_t size, float* out, OpusDecodeCache* cache) {
  if (!decoder_) return -1;
  if (!cache) return opus_decode_float(decoder_, packet, static_cast<opus_int32>(size), out, kMaxFrames, 0);
  const OpusDecodeCache::Key key = chain(start_, packet, size);
  start_ = key;
  int frames = 0;
  if (const std::vector<float>* pcm = cache->find(key, packet, size, &frames)) {
    std::memcpy(out, pcm->data(), pcm->size() * sizeof(float));
    skipped_.emplace_back(packet, packet + size);
    ++served_;
    return frames;
  }
  if (!skipped_.empty()) {
    // Off the cached path: the decoder (where it stopped, before the first of them) decodes the
    // packets it skipped.
    for (const auto& p : skipped_) opus_decode_float(decoder_, p.data(), static_cast<opus_int32>(p.size()), out, kMaxFrames, 0);
    caught_up_ += skipped_.size();
    skipped_.clear();
  }
  const int n = opus_decode_float(decoder_, packet, static_cast<opus_int32>(size), out, kMaxFrames, 0);
  if (n > 0) cache->decoded(key, packet, size, out, n, channels_);
  return n;
}

}  // namespace am::audio

#pragma once
// Opus streams decoded once per sound (the console's XAPU decoder in software: libopus). A stream's
// output depends only on its channel count and the packets since its decoder was made or reset, so
// a stream that plays a start some stream played before (the same sound again: a footstep, a door,
// an engine loop) gets the output decoded then, sample for sample, without decoding it.
//
// The game's streams (run 1218-1621, 371,322 packets of a stress flight, am-opus): with the most
// recently used 32 MiB of output kept from a start's second play on, 58.6% of the packets come from
// the cache and 5.5% are decoded again (below): the decoding takes 45-57% of the CPU it took. All
// such output kept would have grown to 88 MiB in those five minutes for 2 points more (a script's
// simulation): 32 MiB is the measured knee. Starts played once (a speech line, music) are
// remembered by a 64-bit tag only, so they take no output memory.
//
// A stream following cached output does not decode. When it leaves the cached path (a packet no
// stream had after that start), its decoder, where it stopped, decodes the packets it skipped
// before the new one, so its state is the same as if it had decoded them all.
//
// A start is named by a 128-bit hash chained over its packets; an entry also holds its packet's
// bytes and is used only if they match. Not thread safe: the caller's lock guards a cache and its
// streams.

#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <vector>

struct OpusDecoder;

namespace am::audio {

class OpusDecodeCache {
 public:
  struct Key {
    uint64_t a = 0, b = 0;
    bool operator==(const Key&) const = default;
  };
  explicit OpusDecodeCache(size_t budget_bytes = size_t{32} << 20);

  // The output of the packet after start `key` (`frames` x channels floats), if cached.
  const std::vector<float>* find(const Key& key, const uint8_t* packet, size_t size, int* frames);
  // A packet's output decoded: kept if its start was seen before (from its second play on).
  void decoded(const Key& key, const uint8_t* packet, size_t size, const float* pcm, int frames, int channels);

  size_t bytes() const { return bytes_; }
  size_t entries() const { return map_.size(); }

 private:
  struct KeyHash {
    size_t operator()(const Key& k) const { return static_cast<size_t>(k.a); }
  };
  struct Entry {
    std::vector<uint8_t> packet;
    std::vector<float> pcm;
    int frames = 0;
    std::list<Key>::iterator use;
  };
  size_t budget_ = 0, bytes_ = 0;
  std::unordered_map<Key, Entry, KeyHash> map_;
  std::list<Key> uses_;          // most recently used first
  std::vector<uint64_t> seen_;   // tags of starts seen, direct-mapped by key
};

class OpusStream {
 public:
  static constexpr int kMaxFrames = 5760;  // 120 ms at 48 kHz: Opus's longest packet

  OpusStream() = default;
  OpusStream(const OpusStream&) = delete;
  OpusStream& operator=(const OpusStream&) = delete;
  OpusStream(OpusStream&& other) noexcept;
  OpusStream& operator=(OpusStream&& other) noexcept;
  ~OpusStream();

  // A decoder for `channels` (1 or 2) at 48 kHz. False when libopus cannot make one.
  bool open(int channels);
  bool is_open() const { return decoder_ != nullptr; }
  int channels() const { return channels_; }
  // Back to as opened (OPUS_RESET_STATE).
  void reset();
  // One packet into `out` (room for kMaxFrames x channels floats): the frames, or -1 for a packet
  // libopus refuses. `cache` may be null (always decoded).
  int decode(const uint8_t* packet, size_t size, float* out, OpusDecodeCache* cache);

  uint64_t served() const { return served_; }       // packets given from the cache
  uint64_t caught_up() const { return caught_up_; }  // skipped packets decoded again on leaving it

 private:
  void restart();
  OpusDecoder* decoder_ = nullptr;
  int channels_ = 0;
  OpusDecodeCache::Key start_{};
  std::vector<std::vector<uint8_t>> skipped_;  // packets served since the decoder last decoded
  uint64_t served_ = 0, caught_up_ = 0;
};

}  // namespace am::audio

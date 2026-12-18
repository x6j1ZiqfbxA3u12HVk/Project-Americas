// The console's audio hardware library, AcpHal.dll:
//
// * the APU heap: memory the CPU and the audio hardware share, each block with a 32-bit device
//   address (the hardware's view) beside its CPU address;
// * the SHAPE context arrays, allocated from that heap: six arrays (rate conversion,
//   EQ/compression, filter/volume, DMA, XMA, PCM), one context per voice;
// * the XMA decoder: the contexts the title enables are decoded on a thread of their own into
//   their output rings, as the hardware does (docs/notes/audio.md, part 2);
// * the audio coprocessor object: a command queue and a message queue. Commands complete at
//   once and are acknowledged as the hardware would (a "command completed" message, the
//   notification word set).
//
// The title mixes the XMA output itself (it has no rate conversion, filter or DMA contexts), so
// the other SHAPE units have nothing to do.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/xma.h"
#include "runtime/hle/audio.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::hle {
namespace {

constexpr HRESULT kInvalidArg = static_cast<HRESULT>(0x80070057);
constexpr HRESULT kOutOfMemory = static_cast<HRESULT>(0x8007000E);
constexpr HRESULT kFail = static_cast<HRESULT>(0x80004005);
constexpr HRESULT kHeapAlreadyCreated = static_cast<HRESULT>(0x8ACA0001);

// ---- the APU heap ----

class ApuHeap {
 public:
  bool create() {
    std::lock_guard g(lock_);
    if (created_) return false;
    start();
    return true;
  }

  // Zeroed memory and its device address; nullptr when there is no room.
  void* allocate(uint32_t size, uint32_t align, uint32_t* device) {
    std::lock_guard g(lock_);
    if (!created_) start();
    align = std::max<uint32_t>(align, 16);
    const uint32_t padded = (std::max<uint32_t>(size, 1) + 15) & ~15u;
    uint32_t at = 0;
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      const uint64_t aligned = (uint64_t{it->first} + align - 1) / align * align;
      if (aligned + padded > it->second) continue;
      at = static_cast<uint32_t>(aligned);
      const uint32_t begin = it->first, end = it->second;
      free_.erase(it);
      if (begin < at) free_[begin] = at;
      if (at + padded < end) free_[at + padded] = end;
      break;
    }
    if (!at) return nullptr;
    void* p = _aligned_malloc(padded, align);
    if (!p) {
      give_back(at, at + padded);
      return nullptr;
    }
    std::memset(p, 0, padded);
    const uintptr_t host = reinterpret_cast<uintptr_t>(p);
    blocks_[host] = {size, padded, at};
    bytes_.fetch_add(padded, std::memory_order_relaxed);
    by_device_[at] = host;
    if (device) *device = at;
    return p;
  }

  void release(void* p) {
    std::lock_guard g(lock_);
    auto it = blocks_.find(reinterpret_cast<uintptr_t>(p));
    if (it == blocks_.end()) return;
    const Block b = it->second;
    blocks_.erase(it);
    by_device_.erase(b.device);
    give_back(b.device, b.device + b.padded);
    bytes_.fetch_sub(b.padded, std::memory_order_relaxed);
    _aligned_free(p);
  }

  uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

  // The device address of any byte of a block; 0 elsewhere.
  uint32_t device_of(const void* p) {
    std::lock_guard g(lock_);
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    auto it = blocks_.upper_bound(a);
    if (it == blocks_.begin()) return 0;
    --it;
    if (a >= it->first + std::max<uint32_t>(it->second.size, 1)) return 0;
    return it->second.device + static_cast<uint32_t>(a - it->first);
  }

  // The CPU address of a device address inside a block; nullptr elsewhere.
  void* host_of(uint32_t device) {
    std::lock_guard g(lock_);
    auto it = by_device_.upper_bound(device);
    if (it == by_device_.begin()) return nullptr;
    --it;
    const Block& b = blocks_[it->second];
    if (device >= it->first + std::max<uint32_t>(b.size, 1)) return nullptr;
    return reinterpret_cast<void*>(it->second + (device - it->first));
  }

 private:
  struct Block {
    uint32_t size = 0, padded = 0, device = 0;
  };

  // Device addresses start above 0, which means "none" to titles.
  void start() {
    created_ = true;
    free_[0x10000] = 0xFFFFFFF0u;
  }

  void give_back(uint32_t begin, uint32_t end) {
    auto after = free_.find(end);
    if (after != free_.end()) {
      end = after->second;
      free_.erase(after);
    }
    auto before = free_.lower_bound(begin);
    if (before != free_.begin()) {
      --before;
      if (before->second == begin) {
        begin = before->first;
        free_.erase(before);
      }
    }
    free_[begin] = end;
  }

  std::mutex lock_;
  bool created_ = false;
  std::atomic<uint64_t> bytes_{0};  // the blocks' bytes (apu_heap_bytes)
  std::map<uintptr_t, Block> blocks_;     // by CPU address
  std::map<uint32_t, uintptr_t> by_device_;
  std::map<uint32_t, uint32_t> free_;     // free device ranges, begin -> end
};

ApuHeap& heap() {
  static ApuHeap* const h = new ApuHeap;
  return *h;
}

// ApuCreateHeap(cached bytes, non-cached bytes): sizes the heap once, before anything is
// allocated. We allocate per block, so the sizes only decide whether the call is valid.
HRESULT WINAPI my_ApuCreateHeap(UINT32 cached, UINT32 non_cached) {
  logf("audio: ApuCreateHeap(%u KiB cached, %u KiB non-cached)", cached >> 10, non_cached >> 10);
  if (!cached) return kInvalidArg;
  return heap().create() ? S_OK : kHeapAlreadyCreated;
}

// ApuAlloc(&cpu address, &device address, size, alignment, flags).
HRESULT WINAPI my_ApuAlloc(void** out, UINT32* device, UINT32 size, UINT32 align, UINT32 /*flags*/) {
  if (!out || !size || align < 4 || (align & (align - 1))) return kInvalidArg;
  uint32_t d = 0;
  void* p = heap().allocate(size, align, &d);
  if (!p) return kOutOfMemory;
  *out = p;
  if (device) *device = d;
  return S_OK;
}

void WINAPI my_ApuFree(void* p) { heap().release(p); }
void* WINAPI my_ApuMapApuAddress(UINT32 device) { return heap().host_of(device); }
UINT32 WINAPI my_ApuMapVirtualAddress(const void* p) { return heap().device_of(p); }
BOOLEAN WINAPI my_ApuIsVirtualAddressValid(const void* p, UINT32 align) {
  const uint32_t d = heap().device_of(p);
  return d != 0 && (align == 0 || d % align == 0);
}

// ---- the XMA decoder ----
//
// SHAPE_XMA_CONTEXT, 16 words in the title's memory. The fields we use:
//   0: input 0 size in packets (0-11), loop count (12-19, 255 for ever), input valid bits (20-21),
//      output ring size in 256-byte blocks (22-26), the block the hardware writes next (27-31);
//   1: input 1 size (0-11), the loop's last subframe (12-13), subframes to skip at the loop start
//      (17-19), subframes to skip at the start (24-26), sample rate (27-28: 24, 32, 44.1, 48 kHz),
//      stereo (29), output writable (31);
//   2: read position in bits (0-25), error status (26-30), error set (31);
//   3: loop start in bits (0-25); 4: loop end in bits (0-25), current input (31);
//   5, 6: the inputs' device addresses; 7: the output ring's; 8: the overlap buffer's;
//   9: the block the title reads next (0-4).
// The title reads what lies between its read block and the write block, then moves its read block
// on with ACP command 18; when the write block reaches the read block the ring is full and
// "writable" goes to 0. Output is 16-bit samples, stereo interleaved (SHAPE overview, SRC).
//
// The overlap buffer is where the hardware keeps what a frame leaves for the next; a voice's
// contexts pass it on, so the next context goes on from the last. Our decoder's carry is larger
// than the buffer the title sizes for the hardware, so it is kept here, by the buffer's address:
// saved when a context's input runs out, taken by the next context enabled with that buffer.

constexpr uint32_t kEnableXma = 5, kEnableXmas = 6, kDisableXma = 7, kDisableXmas = 8, kAdvanceXmaRead = 18;
constexpr uint32_t kXmaBitfieldWords = 16;  // SHAPE_NUM_XMA_CONTEXT_BITFIELDS: 512 contexts
constexpr uint32_t kBlockBytes = 256;
constexpr uint32_t kBlockSamples = kBlockBytes / 2;
constexpr uint32_t kErrorReadBufferInvalid = 4, kErrorFrameCrossesIntoInvalid = 8;
constexpr uint32_t kRates[4] = {24000, 32000, 44100, 48000};
// The hardware's audio frame: 128 samples at 48 kHz.
constexpr auto kAudioFrame = std::chrono::microseconds(2667);

class XmaUnit {
 public:
  void attach(void* array, uint32_t count) {
    std::unique_lock g(unit_);
    array_ = static_cast<uint32_t*>(array);
    count_ = count;
    voices_ = std::make_unique<Voice[]>(count);
    if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
    char dir[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("AMERICAS_XMA_DUMP", dir, sizeof dir);
    if (n && n < sizeof dir) dump_dir_ = dir;
  }

  void detach() {
    std::unique_lock g(unit_);
    array_ = nullptr;
    count_ = 0;
    voices_.reset();
  }

  void enable(uint32_t index) {
    std::shared_lock g(unit_);
    if (index >= count_) return;
    Voice& v = voices_[index];
    std::lock_guard vg(v.lock);
    Words w = words(index);
    uint32_t channels, rate, skip, overlap;
    {
      std::lock_guard wg(words_);
      w.set(2, w.get(2) & 0x03FFFFFFu);  // no error
      channels = 1 + w.field(1, 29, 1);
      rate = kRates[w.field(1, 27, 2)];
      skip = w.field(1, 24, 3);
      overlap = w.get(8);
    }
    if (!v.decoder || v.decoder->channels() != channels || v.decoder->sample_rate() != rate) {
      v.decoder = std::make_unique<audio::XmaDecoder>(channels, rate);
    } else {
      v.decoder->reset();
    }
    v.channels = channels;
    v.pcm.clear();
    v.pcm_at = 0;
    v.skip = skip * audio::kXmaSubframeSamples;
    v.ended = false;
    if (overlap) {
      std::lock_guard cg(carries_lock_);
      auto it = carries_.find(overlap);
      if (it != carries_.end()) {
        if (v.decoder->resume(it->second)) audio_counters().xma_resumed.fetch_add(1, std::memory_order_relaxed);
        carries_.erase(it);
      }
    }
    if (!dump_dir_.empty()) dump(index, w);
    v.active.store(true, std::memory_order_release);
    wake();
  }

  // Returns once the decoder is not working on the context (the title may then change it).
  void disable(uint32_t index) {
    std::shared_lock g(unit_);
    if (index >= count_) return;
    Voice& v = voices_[index];
    std::lock_guard vg(v.lock);
    v.active.store(false, std::memory_order_release);
  }

  void advance_read(uint32_t index, uint32_t blocks) {
    std::shared_lock g(unit_);
    if (index >= count_) return;
    Words w = words(index);
    {
      std::lock_guard wg(words_);
      const uint32_t size = w.field(0, 22, 5);
      if (!size) return;
      w.set_field(9, 0, 5, (w.field(9, 0, 5) + blocks % size) % size);
      if (blocks) w.set_field(1, 31, 1, 1);
    }
    wake();
  }

 private:
  // A context's words in the title's memory, which the title and we both use.
  struct Words {
    uint32_t* p;
    uint32_t get(int i) const { return std::atomic_ref<uint32_t>(p[i]).load(std::memory_order_acquire); }
    void set(int i, uint32_t v) { std::atomic_ref<uint32_t>(p[i]).store(v, std::memory_order_release); }
    uint32_t field(int i, int shift, int bits) const { return (get(i) >> shift) & ((1u << bits) - 1); }
    void set_field(int i, int shift, int bits, uint32_t v) {
      const uint32_t mask = ((1u << bits) - 1) << shift;
      set(i, (get(i) & ~mask) | ((v << shift) & mask));
    }
  };

  struct Voice {
    std::mutex lock;  // held over a decoding step, so disabling waits for it
    std::atomic<bool> active{false};
    std::unique_ptr<audio::XmaDecoder> decoder;
    uint32_t channels = 1;
    std::vector<int16_t> pcm;  // decoded, not yet in the ring, from pcm_at
    size_t pcm_at = 0;
    std::vector<uint8_t> frame;
    std::vector<int16_t> decoded;
    uint32_t skip = 0;  // samples per channel still to drop
    bool ended = false;  // its input ran out
  };

  Words words(uint32_t index) const { return {array_ + size_t{index} * 16}; }

  void wake() {
    {
      std::lock_guard g(wake_lock_);
      dirty_ = true;
    }
    wake_cv_.notify_one();
  }

  void run() {
    SetThreadDescription(GetCurrentThread(), L"americas XMA decoder");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
      {
        std::unique_lock g(wake_lock_);
        wake_cv_.wait_for(g, kAudioFrame, [this] { return dirty_; });
        dirty_ = false;
      }
      pump();
      audio_report();
    }
  }

  // Fills the enabled contexts' rings a block each in turn until none can take more.
  void pump() {
    std::shared_lock g(unit_);
    const uint64_t start = audio_usec_now();
    bool any = false;
    for (bool progress = true; progress;) {
      progress = false;
      for (uint32_t i = 0; i < count_; ++i) {
        Voice& v = voices_[i];
        if (!v.active.load(std::memory_order_acquire)) continue;
        std::lock_guard vg(v.lock);
        if (!v.active.load(std::memory_order_relaxed)) continue;
        any = true;
        progress |= fill_block(i, v);
      }
    }
    if (any) audio_counters().xma_usec.fetch_add(audio_usec_now() - start, std::memory_order_relaxed);
  }

  bool fill_block(uint32_t index, Voice& v) {
    Words w = words(index);
    uint32_t size, write, ring;
    {
      std::lock_guard wg(words_);
      size = w.field(0, 22, 5);
      write = w.field(0, 27, 5);
      ring = w.get(7);
      if (!size || !w.field(1, 31, 1)) return false;
    }
    while (v.pcm.size() - v.pcm_at < kBlockSamples && decode_frame(index, v)) {
    }
    const size_t ready = v.pcm.size() - v.pcm_at;
    if (!ready || (ready < kBlockSamples && !v.ended)) return false;
    write %= size;
    auto* out = static_cast<uint8_t*>(heap().host_of(ring + write * kBlockBytes));
    if (!out || heap().host_of(ring + write * kBlockBytes + kBlockBytes - 1) != out + kBlockBytes - 1) return false;
    const size_t n = std::min<size_t>(ready, kBlockSamples);
    int16_t block[kBlockSamples] = {};
    std::memcpy(block, v.pcm.data() + v.pcm_at, n * sizeof(int16_t));
    std::memcpy(out, block, kBlockBytes);
    v.pcm_at += n;
    if (v.pcm_at == v.pcm.size()) {
      v.pcm.clear();
      v.pcm_at = 0;
    }
    uint32_t peak = 0;
    for (size_t i = 0; i < n; ++i) peak = std::max<uint32_t>(peak, static_cast<uint32_t>(std::abs(int{block[i]})));
    AudioCounters& c = audio_counters();
    note_peak(c.xma_peak, peak);
    c.xma_blocks.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard wg(words_);
    const uint32_t next = (write + 1) % size;
    w.set_field(0, 27, 5, next);
    if (next == w.field(9, 0, 5) % size) w.set_field(1, 31, 1, 0);
    return true;
  }

  // An input buffer as the context gives it; none when it is not one block of the heap.
  static bool input(uint32_t address, uint32_t packets, const uint8_t** data) {
    address &= ~(audio::kXmaPacketBytes - 1);
    if (!address || !packets) return false;
    const auto* first = static_cast<const uint8_t*>(heap().host_of(address));
    const uint64_t last = uint64_t{address} + uint64_t{packets} * audio::kXmaPacketBytes - 1;
    if (!first || last > 0xFFFFFFFFu || heap().host_of(static_cast<uint32_t>(last)) != first + (last - address)) return false;
    *data = first;
    return true;
  }

  // A copy of a context's words to decode from without holding the lock; the fields it changes
  // go back into the live words afterwards, the other fields left as they are by then (the title
  // moves its read block on meanwhile).
  class Edit {
   public:
    explicit Edit(const Words& w) {
      for (int i = 0; i < 16; ++i) words_[i] = w.get(i);
    }
    uint32_t get(int i) const { return words_[i]; }
    uint32_t field(int i, int shift, int bits) const { return (words_[i] >> shift) & ((1u << bits) - 1); }
    void set_field(int i, int shift, int bits, uint32_t v) {
      const uint32_t mask = ((1u << bits) - 1) << shift;
      words_[i] = (words_[i] & ~mask) | ((v << shift) & mask);
      changed_[i] |= mask;
    }
    void commit(Words& w) const {
      for (int i = 0; i < 16; ++i) {
        if (changed_[i]) w.set(i, (w.get(i) & ~changed_[i]) | (words_[i] & changed_[i]));
      }
    }

   private:
    uint32_t words_[16];
    uint32_t changed_[16] = {};
  };

  // Decodes the next frame into the voice's samples; false when there is nothing to decode now.
  bool decode_frame(uint32_t index, Voice& v) {
    Words w = words(index);
    std::unique_lock wg(words_);
    Edit e(w);
    wg.unlock();
    const bool more = decode_frame(e, v);
    wg.lock();
    e.commit(w);
    return more;
  }

  bool decode_frame(Edit& e, Voice& v) {
    const uint32_t valid = e.field(0, 20, 2);
    if (v.ended) {
      // The title can give the context new input while it stays enabled.
      if (!valid) return false;
      v.ended = false;
      e.set_field(2, 26, 6, 0);
    }
    uint32_t current = e.field(4, 31, 1);
    if (!(valid & (1u << current))) {
      if (!(valid & (2u >> current))) return input_ended(e, v);
      current ^= 1;
      e.set_field(4, 31, 1, current);
      e.set_field(2, 0, 26, 0);
    }
    audio::XmaInput in;
    for (uint32_t b = 0; b < 2; ++b) {
      in.packets[b] = e.field(b, 0, 12);
      in.valid[b] = (valid >> b & 1) && input(e.get(5 + b), in.packets[b], &in.data[b]);
    }
    if (!in.valid[current]) {
      e.set_field(0, 20 + current, 1, 0);  // not memory of the heap: nothing to read there
      return true;
    }
    audio::XmaPlace frame;
    if (audio::xma_first_frame(in, {current, e.field(2, 0, 26)}, &frame) == audio::XmaFind::buffer_end) {
      e.set_field(0, 20 + current, 1, 0);
      return true;
    }
    uint32_t bits = 0;
    audio::XmaPlace end;
    const audio::XmaRead read = audio::xma_read_frame(in, frame, v.frame, &bits, &end);
    AudioCounters& c = audio_counters();
    if (read == audio::XmaRead::wait) {
      e.set_field(2, 26, 6, kErrorFrameCrossesIntoInvalid | 0x20);
      return false;
    }
    if (read != audio::XmaRead::ok) {
      if (read == audio::XmaRead::bad_length) c.xma_bad_frames.fetch_add(1, std::memory_order_relaxed);
      audio::XmaPlace next;
      move_on(e, current, audio::xma_next_frame(in, frame, frame, &next), next);
      return true;
    }
    v.decoded.resize(size_t{audio::kXmaFrameSamples} * v.channels);
    if (!v.decoder->decode(v.frame.data(), bits, v.decoded.data())) c.xma_bad_frames.fetch_add(1, std::memory_order_relaxed);
    c.xma_frames.fetch_add(1, std::memory_order_relaxed);
    audio::XmaPlace next;
    audio::XmaFind found = audio::xma_next_frame(in, frame, end, &next);
    // The loop: its last frame gives its samples up to the loop's last subframe, then decoding
    // goes on at the loop start, skipping that frame's first subframes.
    size_t keep = audio::kXmaFrameSamples;
    bool looped = false;
    const uint32_t loops = e.field(0, 12, 8), loop_end = e.field(4, 0, 26);
    if (loops && loop_end && frame.bit <= loop_end &&
        (frame.bit == loop_end || found != audio::XmaFind::found || next.buffer != frame.buffer || loop_end < next.bit)) {
      keep = (e.field(1, 12, 2) + 1) * audio::kXmaSubframeSamples;
      next = {current, e.field(3, 0, 26)};
      found = audio::XmaFind::found;
      if (loops != 255) e.set_field(0, 12, 8, loops - 1);
      looped = true;
    }
    const size_t drop = std::min<size_t>(v.skip, keep);
    v.skip -= static_cast<uint32_t>(drop);
    v.pcm.insert(v.pcm.end(), v.decoded.begin() + drop * v.channels, v.decoded.begin() + keep * v.channels);
    if (looped) v.skip = e.field(1, 17, 3) * audio::kXmaSubframeSamples;
    move_on(e, current, found, next);
    return true;
  }

  // The read position after a frame: in this input, in the other (this one used up), or at the
  // start of the other.
  static void move_on(Edit& e, uint32_t current, audio::XmaFind found, audio::XmaPlace next) {
    if (found == audio::XmaFind::found && next.buffer == current) {
      e.set_field(2, 0, 26, next.bit);
      return;
    }
    e.set_field(0, 20 + current, 1, 0);
    e.set_field(4, 31, 1, current ^ 1);
    e.set_field(2, 0, 26, found == audio::XmaFind::found ? next.bit : 0);
  }

  // No input left: what the decoder carries goes to the overlap buffer for the context after
  // this one or, without one, out as the stream's last samples.
  bool input_ended(Edit& e, Voice& v) {
    v.ended = true;
    const uint32_t overlap = e.get(8);
    if (overlap) {
      std::lock_guard cg(carries_lock_);
      carries_[overlap] = v.decoder->carry();
      audio_counters().xma_saved.fetch_add(1, std::memory_order_relaxed);
    } else {
      std::vector<int16_t> tail(size_t{audio::kXmaFrameSamples / 2} * v.channels);
      v.decoder->flush(tail.data());
      const size_t drop = std::min<size_t>(v.skip, audio::kXmaFrameSamples / 2);
      v.skip -= static_cast<uint32_t>(drop);
      v.pcm.insert(v.pcm.end(), tail.begin() + drop * v.channels, tail.end());
    }
    e.set_field(2, 26, 6, kErrorReadBufferInvalid | 0x20);
    return false;
  }

  // AMERICAS_XMA_DUMP=<dir>: each input buffer 0 enabled (once per address and size), with the
  // context's words, to test the decoder on the title's streams outside the title.
  void dump(uint32_t index, Words w) {
    uint32_t words[16];
    for (int i = 0; i < 16; ++i) words[i] = w.get(i);
    const uint32_t packets = words[0] & 0xFFF;
    const uint8_t* data = nullptr;
    if (!input(words[5], packets, &data)) return;
    std::lock_guard g(dump_lock_);
    if (!dumped_.insert(uint64_t{words[5]} << 32 | packets).second) return;
    char name[MAX_PATH];
    std::snprintf(name, sizeof name, "%s\\%05zu-%u", dump_dir_.c_str(), dumped_.size(), index);
    const auto write = [](const std::string& path, const void* bytes, size_t size) {
      FILE* f = nullptr;
      if (!fopen_s(&f, path.c_str(), "wb") && f) {
        std::fwrite(bytes, 1, size, f);
        std::fclose(f);
      }
    };
    write(std::string(name) + ".ctx", words, sizeof words);
    write(std::string(name) + ".xma", data, size_t{packets} * audio::kXmaPacketBytes);
  }

  std::shared_mutex unit_;  // the context array; exclusive to attach or detach it
  uint32_t* array_ = nullptr;
  uint32_t count_ = 0;
  std::unique_ptr<Voice[]> voices_;
  std::mutex words_;  // our changes to the context words
  std::mutex carries_lock_;
  std::map<uint32_t, audio::XmaDecoder::Carry> carries_;  // by overlap buffer address
  std::mutex wake_lock_;
  std::condition_variable wake_cv_;
  bool dirty_ = false;
  std::thread thread_;
  std::string dump_dir_;
  std::mutex dump_lock_;
  std::set<uint64_t> dumped_;
};

XmaUnit& xma_unit() {
  static XmaUnit* const u = new XmaUnit;
  return *u;
}

// Runs an XMA command; false for one that is not.
bool xma_command(uint32_t command, const uint32_t* word) {
  XmaUnit& x = xma_unit();
  switch (command) {
    case kEnableXma: x.enable(word[0]); return true;
    case kDisableXma: x.disable(word[0]); return true;
    case kEnableXmas:
    case kDisableXmas:
      for (uint32_t i = 0; i < kXmaBitfieldWords * 32; ++i) {
        if (!(word[i / 32] >> (i % 32) & 1)) continue;
        if (command == kEnableXmas) x.enable(i);
        else x.disable(i);
      }
      return true;
    case kAdvanceXmaRead: x.advance_read(word[0], word[1]); return true;
    default: return false;
  }
}

// ---- SHAPE contexts ----

#pragma pack(push, 1)
struct ShapeContexts {
  uint32_t counts[6];  // rate conversion, EQ/compression, filter/volume, DMA, XMA, PCM
  void* arrays[6];
  uint32_t device[6];
};
#pragma pack(pop)
static_assert(sizeof(ShapeContexts) == 0x60);

// Bytes per context: an XMA context is 16 words; rate conversion and DMA contexts as titles clear
// them; the others a generous bound.
constexpr uint32_t kContextBytes[6] = {32, 256, 256, 16, 64, 256};

std::mutex g_contexts_lock;
bool g_contexts = false;
void* g_context_arrays[6] = {};

HRESULT WINAPI my_AcpHalAllocateShapeContexts(ShapeContexts* request) {
  if (!request) return kInvalidArg;
  std::lock_guard g(g_contexts_lock);
  if (g_contexts) return kFail;
  ShapeContexts r;
  std::memcpy(&r, request, sizeof r);
  void* arrays[6] = {};
  uint32_t device[6] = {};
  for (int i = 0; i < 6; ++i) {
    if (!r.counts[i]) continue;
    arrays[i] = heap().allocate(r.counts[i] * kContextBytes[i], 256, &device[i]);
    if (!arrays[i]) {
      for (void* p : arrays) heap().release(p);
      return kOutOfMemory;
    }
  }
  std::memcpy(request->arrays, arrays, sizeof arrays);
  std::memcpy(request->device, device, sizeof device);
  std::memcpy(g_context_arrays, arrays, sizeof arrays);
  g_contexts = true;
  if (arrays[4]) xma_unit().attach(arrays[4], r.counts[4]);
  logf("audio: SHAPE contexts: %u rate, %u EQ, %u filter, %u DMA, %u XMA, %u PCM", r.counts[0], r.counts[1], r.counts[2],
       r.counts[3], r.counts[4], r.counts[5]);
  return S_OK;
}

HRESULT WINAPI my_AcpHalReleaseShapeContexts() {
  std::lock_guard g(g_contexts_lock);
  if (!g_contexts) return kFail;
  xma_unit().detach();
  for (void*& p : g_context_arrays) {
    heap().release(p);
    p = nullptr;
  }
  g_contexts = false;
  return S_OK;
}

// ---- the audio coprocessor ----

constexpr uint32_t kLoadFlowgraph = 1, kRegisterMessages = 2, kUnregisterMessages = 3;
constexpr uint32_t kFlowgraphCompleted = 0x02, kCommandCompleted = 0x10, kDisconnected = 0x80;
constexpr uint64_t kAudioFramesPerSecond = 375;  // 128 samples at 48 kHz

#pragma pack(push, 1)
struct Message {
  uint32_t kind;
  uint32_t dropped;  // messages lost to a full queue before this one
  uint32_t usec;
  uint8_t data[16];
};
#pragma pack(pop)

struct Coprocessor;
struct CoprocessorMethods {
  HRESULT(WINAPI* connect)(Coprocessor*, UINT32 commands, UINT32 messages);
  HRESULT(WINAPI* disconnect)(Coprocessor*);
  HRESULT(WINAPI* submit)(Coprocessor*, UINT32 command, UINT64 id, UINT32 frame, const void* data, UINT32 notification);
  bool(WINAPI* pop_message)(Coprocessor*, Message*);
  UINT32(WINAPI* message_count)(Coprocessor*);
  void(WINAPI* release)(Coprocessor*);
};

struct Coprocessor {
  const CoprocessorMethods* methods;
  std::mutex lock;
  bool connected = false;
  uint32_t mask = 0;  // the message kinds the title registered for
  size_t capacity = 0;
  uint32_t dropped = 0;
  std::deque<Message> messages;
  LARGE_INTEGER since{}, frequency{};

  uint64_t usec() const {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>((now.QuadPart - since.QuadPart) * 1000000 / frequency.QuadPart);
  }
  void post(uint32_t kind, const void* data, size_t size) {
    if (!(mask & kind)) return;
    if (messages.size() >= capacity) {
      ++dropped;
      return;
    }
    Message m{};
    m.kind = kind;
    m.dropped = dropped;
    dropped = 0;
    m.usec = static_cast<uint32_t>(usec());
    std::memcpy(m.data, data, std::min(size, sizeof m.data));
    messages.push_back(m);
  }
};

// The command's first words (enough for every command we run); zeros when the title's pointer
// is bad.
void read_words(const void* data, uint32_t (&word)[kXmaBitfieldWords]) {
  __try {
    std::memcpy(word, data, sizeof word);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(word, 0, sizeof word);
  }
}

HRESULT WINAPI acp_connect(Coprocessor* self, UINT32 commands, UINT32 messages) {
  if (!commands) return kInvalidArg;
  std::lock_guard g(self->lock);
  self->connected = true;
  self->capacity = messages;
  logf("audio: coprocessor connected (%u commands, %u messages)", commands, messages);
  return S_OK;
}

HRESULT WINAPI acp_disconnect(Coprocessor* self) {
  std::lock_guard g(self->lock);
  if (!self->connected) return kFail;
  self->post(kDisconnected, nullptr, 0);
  self->connected = false;
  return S_OK;
}

// Done at once: registrations take effect, a flowgraph completes, a command with an id is
// acknowledged, and its notification word (a device address) is set.
HRESULT WINAPI acp_submit(Coprocessor* self, UINT32 command, UINT64 id, UINT32 /*frame*/, const void* data, UINT32 notification) {
  static std::atomic<uint64_t> seen{0};
  if (command < 64 && !(seen.fetch_or(uint64_t{1} << command) & (uint64_t{1} << command))) {
    logf("audio: first coprocessor command %u", command);
  }
  uint32_t word[kXmaBitfieldWords] = {};
  if (data) read_words(data, word);
  // Before the acknowledgement: a disabled context is one the decoder no longer works on.
  xma_command(command, word);
  std::lock_guard g(self->lock);
  if (command == kRegisterMessages) self->mask |= word[0];
  else if (command == kUnregisterMessages) self->mask &= ~word[0];
  else if (command == kLoadFlowgraph) self->post(kFlowgraphCompleted, &word[1], 4);
  if (id) {
    uint8_t done[16];
    const uint32_t frame = static_cast<uint32_t>(self->usec() * kAudioFramesPerSecond / 1000000);
    std::memcpy(done, &command, 4);
    std::memcpy(done + 4, &id, 8);
    std::memcpy(done + 12, &frame, 4);
    self->post(kCommandCompleted, done, sizeof done);
  }
  if (notification) {
    if (void* w = heap().host_of(notification)) *static_cast<volatile uint32_t*>(w) = 1;
  }
  return S_OK;
}

bool WINAPI acp_pop_message(Coprocessor* self, Message* out) {
  std::lock_guard g(self->lock);
  if (self->messages.empty()) return false;
  if (out) std::memcpy(out, &self->messages.front(), sizeof(Message));
  self->messages.pop_front();
  return true;
}

UINT32 WINAPI acp_message_count(Coprocessor* self) {
  std::lock_guard g(self->lock);
  return static_cast<UINT32>(self->messages.size());
}

void WINAPI acp_release(Coprocessor* self) { delete self; }

const CoprocessorMethods kCoprocessorMethods = {acp_connect, acp_disconnect, acp_submit, acp_pop_message, acp_message_count,
                                                acp_release};

HRESULT WINAPI my_AcpHalCreate(Coprocessor** out) {
  if (!out) return kInvalidArg;
  Coprocessor* c = new Coprocessor;
  c->methods = &kCoprocessorMethods;
  QueryPerformanceFrequency(&c->frequency);
  QueryPerformanceCounter(&c->since);
  *out = c;
  return S_OK;
}

#define AM_ACPHAL(name) Function{"acphal.dll", #name, reinterpret_cast<void*>(&my_##name)}

}  // namespace

uint64_t apu_heap_bytes() { return heap().bytes(); }

AudioCounters& audio_counters() {
  static AudioCounters* const c = new AudioCounters;
  return *c;
}

void note_peak(std::atomic<uint32_t>& peak, uint32_t value) {
  uint32_t seen = peak.load(std::memory_order_relaxed);
  while (value > seen && !peak.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
  }
}

uint64_t audio_usec_now() {
  static const int64_t frequency = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
  }();
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return static_cast<uint64_t>(now.QuadPart / frequency * 1000000 + now.QuadPart % frequency * 1000000 / frequency);
}

void audio_report() {
  static std::atomic<uint64_t> last{0};
  const uint64_t now = audio_usec_now();
  uint64_t was = last.load(std::memory_order_relaxed);
  if (was == 0) {
    last.compare_exchange_strong(was, now);
    return;
  }
  if (now - was < 5000000 || !last.compare_exchange_strong(was, now)) return;
  AudioCounters& c = audio_counters();
  const uint64_t packets = c.opus_packets.exchange(0), refused = c.opus_refused.exchange(0), frames = c.opus_frames.exchange(0);
  const uint64_t cut = c.opus_cut.exchange(0), opus_usec = c.opus_usec.exchange(0), converted = c.converted_frames.exchange(0);
  const uint32_t opus_peak = c.opus_peak.exchange(0);
  const uint64_t opus_cached = c.opus_cached.exchange(0), opus_redecoded = c.opus_redecoded.exchange(0);
  const uint64_t opus_nonfinite = c.opus_nonfinite.exchange(0), dsp_nonfinite = c.dsp_nonfinite.exchange(0);
  const uint64_t xma_frames = c.xma_frames.exchange(0), xma_bad = c.xma_bad_frames.exchange(0), xma_blocks = c.xma_blocks.exchange(0);
  const uint64_t xma_usec = c.xma_usec.exchange(0), xma_saved = c.xma_saved.exchange(0), xma_resumed = c.xma_resumed.exchange(0);
  const uint32_t xma_peak = c.xma_peak.exchange(0);
  const uint64_t dsp_blocks = c.dsp_blocks.exchange(0), dsp_usec = c.dsp_usec.exchange(0);
  const uint32_t dsp_peak = c.dsp_peak.exchange(0);
  if (!packets && !refused && !xma_frames && !xma_bad && !dsp_blocks) return;
  const double seconds = double(now - was) / 1e6;
  // The wall clock, to line the report up with a capture of the device's output.
  SYSTEMTIME t;
  GetLocalTime(&t);
  logf("audio: %02u:%02u:%02u, %.1f s: Opus %llu packets (%llu refused, %llu cut short, %llu from the decode cache, %llu "
       "decoded again on leaving it), %llu frames, %llu converted, peak %u, "
       "%llu samples not finite (peaks and those of one block in 32), %.1f ms; "
       "XMA %llu frames (%llu bad), %llu blocks, peak %u, %.1f ms, carries %llu kept, %llu gone on from; "
       "DSP %llu blocks, peak %u, %llu samples not finite, %.1f ms",
       t.wHour, t.wMinute, t.wSecond, seconds, static_cast<unsigned long long>(packets), static_cast<unsigned long long>(refused),
       static_cast<unsigned long long>(cut), static_cast<unsigned long long>(opus_cached), static_cast<unsigned long long>(opus_redecoded),
       static_cast<unsigned long long>(frames),
       static_cast<unsigned long long>(converted), opus_peak, static_cast<unsigned long long>(opus_nonfinite), double(opus_usec) / 1000.0,
       static_cast<unsigned long long>(xma_frames), static_cast<unsigned long long>(xma_bad),
       static_cast<unsigned long long>(xma_blocks), xma_peak, double(xma_usec) / 1000.0,
       static_cast<unsigned long long>(xma_saved), static_cast<unsigned long long>(xma_resumed),
       static_cast<unsigned long long>(dsp_blocks), dsp_peak, static_cast<unsigned long long>(dsp_nonfinite), double(dsp_usec) / 1000.0);
}

void add_audio(std::vector<Function>& out) {
  out.insert(out.end(), {
                            AM_ACPHAL(ApuCreateHeap),
                            AM_ACPHAL(ApuAlloc),
                            AM_ACPHAL(ApuFree),
                            AM_ACPHAL(ApuMapApuAddress),
                            AM_ACPHAL(ApuMapVirtualAddress),
                            AM_ACPHAL(ApuIsVirtualAddressValid),
                            AM_ACPHAL(AcpHalAllocateShapeContexts),
                            AM_ACPHAL(AcpHalReleaseShapeContexts),
                            AM_ACPHAL(AcpHalCreate),
                        });
}

}  // namespace am::rt::hle

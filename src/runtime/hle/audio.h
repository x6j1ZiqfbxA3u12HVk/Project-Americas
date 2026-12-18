#pragma once
// The console's audio hardware library (audio.cpp) and what the audio units did (the "audio:"
// report line).

#include <atomic>
#include <cstdint>

namespace am::rt::hle {

// The bytes of the title's APU heap blocks alive (ApuAlloc): its audio memory, which the console
// takes from the title's memory (ApuCreateHeap), here from our process's heap (the memory owners
// count it as the game's).
uint64_t apu_heap_bytes();

// What the audio units did since the last report. Peaks are the loudest finite sample, scaled to
// 16 bits; samples that are NaN or infinite are counted apart (the title's mix carries them on).
struct AudioCounters {
  std::atomic<uint64_t> opus_packets{0}, opus_refused{0}, opus_frames{0}, opus_cut{0}, opus_usec{0};
  std::atomic<uint64_t> opus_cached{0}, opus_redecoded{0};  // packets the decode cache gave; skipped ones decoded on leaving it
  std::atomic<uint64_t> converted_frames{0}, opus_nonfinite{0};
  std::atomic<uint32_t> opus_peak{0};
  std::atomic<uint64_t> xma_frames{0}, xma_bad_frames{0}, xma_blocks{0}, xma_usec{0};
  std::atomic<uint64_t> xma_saved{0}, xma_resumed{0};  // carries kept in overlap buffers, gone on from
  std::atomic<uint32_t> xma_peak{0};
  std::atomic<uint64_t> dsp_blocks{0}, dsp_usec{0}, dsp_nonfinite{0};
  std::atomic<uint32_t> dsp_peak{0};
};
AudioCounters& audio_counters();

// Raises `peak` to `value` if that is louder.
void note_peak(std::atomic<uint32_t>& peak, uint32_t value);

// One "audio:" line when 5 s have passed since the last and a unit did something; cheap otherwise.
void audio_report();

// Microseconds on the performance counter (for the units' time).
uint64_t audio_usec_now();

// The title set up its output device (aud_spatial_init_q, title_hooks.cpp): logged with the
// device, and for a failed setup the COM step that fails on it (audio_output.cpp).
void audio_output_set_up(bool succeeded, void* device, uint32_t headphones, uint32_t device_changed, uint32_t force_stereo);

// F10 (input/game_input.cpp): the title's sound muted if it plays, else played again (the process's
// audio session on the title's output device, as AMERICAS_MUTE sets it at each setup).
void audio_toggle_mute();

}  // namespace am::rt::hle

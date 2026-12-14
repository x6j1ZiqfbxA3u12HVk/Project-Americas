#pragma once
// The console's audio hardware library (audio.cpp).

#include <cstdint>

namespace am::rt::hle {

// The bytes of the title's APU heap blocks alive (ApuAlloc): its audio memory, which the console
// takes from the title's memory (ApuCreateHeap), here from our process's heap (the memory owners
// count it as the game's).
uint64_t apu_heap_bytes();

}  // namespace am::rt::hle

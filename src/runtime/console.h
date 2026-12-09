#pragma once

// Which console the title believes it runs on. The title sizes its memory and its render targets by
// it (the device type it reads, hle\system.cpp; what XSystem and XMem report). Series S unless
// americas.ini or --console says otherwise (the user, 2026-12-08: Series S; the plan's section 10,
// decision 2, chose from the host's memory, and a 24 GB PC ran as a Series X with 11.4 GiB of the
// game's own memory and 4K targets, run 60).

#include <cstdint>
#include <string_view>

namespace am::rt {

enum class Console : uint8_t { SeriesS, SeriesX };

struct ConsoleProfile {
  Console console = Console::SeriesS;
  const char* name = "";       // "series_s"
  uint64_t title_memory = 0;   // bytes the title may use, physical pages included
  uint64_t gpu_optimal = 0;    // of that, the faster GPU-optimal memory (Series X only)
};

const ConsoleProfile& profile_of(Console console);

// `setting` is auto, series_s or series_x. Auto picks Series X when the host has the memory to
// back its larger title memory. False for an unknown setting.
bool choose_console(std::string_view setting, uint64_t host_physical_bytes, Console* out);

// The process's choice, made before the title starts.
void set_console(Console console);
const ConsoleProfile& current_console();

}  // namespace am::rt

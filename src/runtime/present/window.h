#pragma once

// The game's window: made on first use, on a thread of its own that runs its messages, so the
// title's threads never have to. Closing it ends the run (the report is written first).

#include <windows.h>

#include <cstdint>
#include <string>

namespace am::rt::present {

// The window, made the first time it is asked for; nullptr if it could not be made.
HWND game_window();
// Replaces the text after the window's name in its title bar.
void set_window_status(const std::wstring& status);
// The mouse look has the cursor (input/game_input.cpp): hidden over the client area while true.
void set_cursor_hidden(bool hidden);
// The keys held now, by virtual key (256 bits; Shift, Ctrl and Alt as their left and right keys
// only), from the window's keyboard messages: none while it does not have the focus.
void keys_held(uint64_t out[4]);
inline bool key_held(const uint64_t keys[4], unsigned vk) { return vk < 256 && (keys[vk >> 6] >> (vk & 63) & 1); }

}  // namespace am::rt::present

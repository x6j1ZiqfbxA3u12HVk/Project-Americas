#pragma once

// The title's graphics settings as the user chose them for the PC (2026-12-09): a Series S with
// ray tracing off, every other setting (render size, upscaler, ...) the title's own. The title
// keeps its settings in a block of 0x6F8 bytes that `frame_settings_mgr_apply(manager, block,
// flag)` (+0x1d70c40 in build 1.0.2.1) copies over the current one and applies: the boot preset,
// the pending and the restart-pending blocks all pass through it (ref\larp-main,
// crates\larp-game\src\hooks.rs `SettingsManager`, settings.rs for the fields). At its entry our
// values go into the block. The title's own temporal upscaler on the Series S as well (the user,
// 2026-12-09), not AMD's FidelityFX (title_settings.cpp kPickRva).
//
// AMERICAS_TITLE_SETTINGS: `title` keeps the title's own values and upscaler; `upscaler=fidelityfx`
// the title's upscaler pick (FidelityFX on a Series S, on AMD's PC build when that is there);
// `name=value,...` sets those
// fields over ours (names below, title_settings.cpp `kFields`).

#include <cstddef>
#include <cstdint>

namespace am::rt {

// Hooks the settings apply of `base` (the mapped executable, not yet run) when this build's
// bytes are there; logs and leaves the title as it is otherwise.
void install_title_settings(uint8_t* base, size_t size);

}  // namespace am::rt

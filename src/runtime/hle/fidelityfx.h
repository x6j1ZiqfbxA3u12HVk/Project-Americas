#pragma once

// AMD FidelityFX for the title on AMD's PC build (fidelityfx.cpp).

#include <vector>

#include "runtime/hle/registry.h"

namespace am::rt::hle {

// Whether the PC build of FidelityFX is there and loaded (then it serves the title's imports of
// amd_fidelityfx_loader_xbox.dll; else the title's console build does).
bool fidelityfx_on_pc();
void add_fidelityfx(std::vector<Function>& out);

}  // namespace am::rt::hle

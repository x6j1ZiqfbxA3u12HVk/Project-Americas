#pragma once

// The title's XboxBvhBuilder.dll, served by the host's DXR (bvh_builder.cpp, d3d12x/ray_tracing.cpp).

#include <vector>

#include "runtime/hle/registry.h"

namespace am::rt::hle {

void add_bvh_builder(std::vector<Function>& out);

}  // namespace am::rt::hle

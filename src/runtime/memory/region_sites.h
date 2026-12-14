#pragma once
// Who made the process's private allocations that no count of ours names: the memory owners'
// "the driver's, Windows' and free heap space" (1.8 GiB at run 256's end, every block of it
// outside our C++ heap's and the game's counts). With AMERICAS_REGION_SITES=1 (measuring only, off
// by default) every loaded module's imported VirtualAlloc, VirtualAllocEx and VirtualFree, and
// its HeapAlloc, HeapReAlloc and HeapFree for blocks of 1 MiB or more (the heap gives each such
// block an allocation of its own), go through ours. They keep each allocation's maker, the call's
// return address and three frames above it, until it is released. Heap segments the heaps grow by
// themselves, and allocations made before a module was hooked, stay "not seen": what the heaps hold
// is told apart by sampling every module's heap blocks (one each time about a MiB is allocated on a
// thread), named by their first frame outside the C runtime and Windows' modules.

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace am::rt::mem {

bool region_sites_on();
// Hooks the modules loaded since the last call (each module once).
void region_sites_hook();
// The rest's allocations (committed bytes, allocation base) summed by maker: the `top` makers
// holding the most, as module+0x... frames.
std::string region_sites_line(const std::vector<std::pair<uint64_t, uint64_t>>& rests, size_t top);

}  // namespace am::rt::mem

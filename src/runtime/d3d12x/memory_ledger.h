#pragma once
// The memory ledger: every piece of host GPU memory we make, by what it is for.
//
// The console has one memory for CPU and GPU; we hold the title's memory in RAM and make host
// copies in video memory (docs/notes/memory-plan.md). The ledger is where those copies are
// counted, so the plan's steps can be measured and a memory problem traced to who made what:
//
// * ledger_track() registers an object when it is made: its kind, its size, the memory it lives
//   in (video memory or the PC's RAM), the title address it stands for and why it exists. The
//   entry leaves the ledger when the object is destroyed (a private-data object D3D12 releases
//   with it), so nothing has to remember to unregister.
// * ledger_line() is the frame summary's view: what is alive per kind, the peak, and what was
//   made in all.
// * AMERICAS_MEMORY_TRACE=1 logs each make and each release (kind, size, address, reason), for
//   tracing a leak, churn, or what was alive at a loss. AMERICAS_MEMORY_TRACE=<MiB> logs only
//   objects of at least that size.
// * At a device loss, logs\address-map.txt: every buffer alive by its host GPU addresses, to find
//   what a fault's address (AMD's crash dump, RGD) was in or next to.

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>

namespace am::rt::d3d12x {

enum class MemoryKind {
  Texture,     // a host copy of a title texture (bindings)
  Target,      // a host render target or depth target (host_resources)
  TargetCopy,  // a target seen as another format (bindings)
  Buffer,      // a GPU buffer of the bindings (tables, misses)
  Upload,      // an upload buffer: bytes on their way from title memory to video memory
  Readback,    // a readback buffer: GPU results the CPU reads
  LazyTiles,   // a heap of tiles under the lazy pool's reserved buffers (gpu_memory)
  CardPages,   // a heap of card pages: title pages storage wrote, homed on the card alone (gpu_memory)
  Window,      // title memory opened as a GPU heap: no new memory, but its pages are locked in RAM
  Scratch,     // the lists' own GPU buffers (scratch, arguments, page table)
  Structure,   // the title's ray-tracing structures, built by the host (ray_tracing.cpp)
  Diagnostic,  // queries, traces and dumps (only with diagnostic switches)
  Count
};

const char* memory_kind_name(MemoryKind kind);

// Registers `object` (a resource or a heap). `bytes` 0: its size as the device reports it (a
// reserved resource counts 0: its tiles are counted where their heap is made). `title_address`:
// the title memory it stands for, 0 for none. `why`: a string literal (kept, not copied).
void ledger_track(MemoryKind kind, ID3D12Object* object, uint64_t bytes = 0, uint64_t title_address = 0,
                  const char* why = nullptr);

// Keeps only a buffer's host GPU addresses (for the address map written at a device loss,
// logs\address-map.txt): a reserved buffer, or one placed in a heap the ledger counts already.
void ledger_name_addresses(MemoryKind kind, ID3D12Resource* buffer, uint64_t title_address = 0, const char* why = nullptr);

// Alive per kind (count and bytes, video memory and RAM apart), the peak, and made in all.
std::string ledger_line();
// Bytes alive now of one kind.
uint64_t ledger_alive_bytes(MemoryKind kind);
// Bytes alive now in video memory, all kinds.
uint64_t ledger_video_bytes();
// Bytes alive now in the PC's RAM per kind, windows apart (title memory opened as a heap: no
// memory of its own), as text ("uploads 512.0 MiB, readback 4.0 MiB"); `total` gets their sum.
std::string ledger_ram_text(uint64_t* total);

// Who holds the process's memory (memory_owners.cpp): the process's commit split into video
// memory, GPU memory in RAM, the game's allocations, heaps (ours, the game's malloc, the rest),
// thread stacks and the rest, with the game's physical pages beside it. Walks the address space
// (tens of milliseconds): for the memory thread, never a frame's. `why` heads the line.
void log_memory_owners(const char* why);

// The host command lists and allocators the title's lists have made so far (list.cpp), as text:
// the driver's command memory (in RAM and on the card) follows them, and an allocator is kept
// with its list for the list's life.
std::string host_command_counts();

}  // namespace am::rt::d3d12x

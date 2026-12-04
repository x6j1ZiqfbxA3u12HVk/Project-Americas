#pragma once

// What translated programs tell the runtime (the feedback buffer), and what the runtime tells
// them without a recompile. Part of the translated programs' interface with the runtime: the
// layout below is fixed once programs are compiled against it (TranslateInput::feedback_plain
// is the form without it).
//
// Memory: the programs reach console memory through the page table (heap slot 0), which maps each
// 64 KiB console page to a window: title memory in RAM, a copy in video memory, or the null view
// (shader::kUnmappedEntry). Where a page lives is the runtime's choice and costs a program
// nothing, as a native game's buffers are where the driver puts them; so nothing in a program
// follows the pages it touches. (Measured, RGA gfx1200, 2026-12-04, on four hot compute programs:
// a lowest and highest faulted and written page per lane cost 5-9% more code and a register tier
// (168 to 192 VGPRs); a fault flag per lane, or a store per store into a written-pages table, each
// cost the same tier.) They report:
// * texture lookups: each lookup stores the frame at its view slot (the marks): what video memory
//   must keep, and what can go;
// * loop guards reached (a runaway loop ended): the frame at the program's slot.
// And the runtime tells them: the frame number (never 0, so 0 is "never") and the loop guard's
// limit.
//
// The buffer, a raw UAV at shader heap slot kFeedbackView (zeroed when made), in bytes:
//   0   frame: the runtime's frame count plus one, written before each frame's work
//   4   loop limit: passes of a loop before its guard ends the program (0: kDefaultLoopLimit)
//   8   the title's shader-visible view heap (slot form): its start (an address below 4 GiB)
//   12  and its count of slots (0: no slot map; every slot then reads the null entry)
//   16  the title's shader-visible sampler heap: its start;  20  its count of slots
//   24..kFeedbackHeaderBytes: zero, kept for later
//   kFeedbackMarks:    65536 dwords, by shader heap slot: the frame its texture was last looked up
//   kFeedbackGuarded:  65536 dwords, by program slot (feedback_program_slot of its marker): the
//                      frame a loop guard last ended one of its waves
// The runtime reads the marks and the guards back about once a second.

#include <cstdint>
#include <string_view>

namespace am::shader {

constexpr uint32_t kFeedbackView = 65534;  // below the null view (kNullMemoryView)
constexpr uint32_t kDefaultLoopLimit = 4194304;

constexpr uint32_t kFeedbackFrame = 0, kFeedbackLoopLimit = 4;
constexpr uint32_t kFeedbackHeaderBytes = 4096;
constexpr uint32_t kFeedbackSlots = 65536;
constexpr uint32_t kFeedbackProgramSlots = 65536;
constexpr uint32_t kFeedbackMarks = kFeedbackHeaderBytes;
constexpr uint32_t kFeedbackGuarded = kFeedbackMarks + kFeedbackSlots * 4;
constexpr uint32_t kFeedbackBytes = kFeedbackGuarded + kFeedbackProgramSlots * 4;

// The slot form (TranslateInput::slot_map; docs/notes/slot-map.md): the runtime's maps of the
// title's shader-visible heaps, at shader heap slots below the feedback view (texture views are
// handed out below kFirstReservedView), and the heaps in the header above.
// * kSlotMapView: raw SRV, 16 bytes a view slot (srv, alt, uav, flags: a binding table entry; 0
//   until the runtime makes it), one entry more than the heap's slots: the last stays 0, and a
//   place outside the heap reads it;
// * kSlotMarksView: raw UAV, a dword a view slot (and the one past): the frame a program last
//   looked it up. A mark on a slot whose entry is 0 is a miss: the runtime makes it;
// * kSamplerMapView: raw SRV, 8 bytes a sampler slot (index, flags), one more past them.
constexpr uint32_t kSlotMapView = 65533, kSlotMarksView = 65532, kSamplerMapView = 65531;
constexpr uint32_t kFirstReservedView = kSamplerMapView;
constexpr uint32_t kFeedbackViewHeap = 8, kFeedbackViewSlots = 12, kFeedbackSamplerHeap = 16, kFeedbackSamplerSlots = 20;

// A program's slot in kFeedbackGuarded, from its marker (48 hex digits; a linked pixel program's
// is its own, the part before '~'): FNV-1a, folded (many markers share their first word).
constexpr uint32_t feedback_program_slot(std::string_view marker) {
  uint32_t h = 2166136261u;
  for (const char ch : marker) {
    if (ch == '~') break;
    h = (h ^ static_cast<uint8_t>(ch)) * 16777619u;
  }
  return (h ^ (h >> 16)) % kFeedbackProgramSlots;
}

}  // namespace am::shader

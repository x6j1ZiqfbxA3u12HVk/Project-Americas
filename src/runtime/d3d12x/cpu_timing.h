#pragma once

// AMERICAS_CPU_TIMING=1 (list.cpp): the runtime's CPU time by part, logged with the frame summary
// beside the commands' own. The parts of the upkeep ahead of each submission and of a bind.

#include <cstddef>
#include <cstdint>

namespace am::rt::d3d12x {

enum CpuPart : size_t {
  kCpuPageTable,   // the upkeep: the page table's changes
  kCpuEndUpkeep,   // the upkeep: end_upkeep, whose phases follow in order
  kCpuReclaim,
  kCpuTitleWrites,
  kCpuCpuWrites,
  kCpuUploads,
  kCpuScans,       // the descriptor scans before a submission
  kCpuShadows,     // the upkeep: the buffer views' aligned copies
  kCpuUploadChoose,  // the uploads' phases
  kCpuUploadReads,
  kCpuUploadCommands,
  kCpuLevelsGrown,
  kCpuLazyCopies,
  kCpuLookups,     // a dispatch's pipeline lookup
  kCpuTables,      // a bind: the native tables
  kCpuLockWait,    // the native tables' lock
  kCpuBindRest,    // a bind: heaps and roots
  kCpuIndirectSetup,
  kCpuIndirectCopy,
  kCpuTableLock,     // the page table's flush: waiting for the GPU memory's lock, then its phases
  kCpuTableTiles,
  kCpuTableTakeLazy,
  kCpuTableUpload,
  kCpuTableRebuilt,
  kCpuTableLazyCopies,
  kCpuLazyBuffer,    // the lazy-pool copies' phases: the upload buffer made, the views watched,
  kCpuLazyWatch,     // the pages' bytes copied (on the upload workers), the GPU's copies recorded
  kCpuLazyBytes,
  kCpuLazyRecord,
  kCpuTablesLook,     // a bind's native tables: the look at its slots (tables_made), then the
  kCpuTablesShadows,  // shadows' copies in the list (refresh_shadows)
  kCpuAloneScan,      // the native lock held alone (asked until let go), by who: the scans and the
  kCpuAloneShadows,   // maker, the shadows given back, heap lookups outside the places, samplers
  kCpuAloneHeaps,     // noted, a bind's tables
  kCpuAloneSamplers,
  kCpuAloneBind,
  kCpuTableFills,     // the title's table fills: their slots copied or made (native_table_filled)
  kCpuFillUsers,      // of them: one slot's sources and users noted (copy_slot, under the cache lock)
  kCpuIndirectPages,  // an indirect call's argument copy: its pages wanted (want_helper_pages, the GPU memory's lock)
  kCpuIndirectNames,  // an indirect call's names for DRED (its text, the dispatch names' lock)
  kCpuFillLockWait,   // a table fill's wait for the native lock
  kCpuDirtyWalk,      // the upkeep: the walk over every texture for the dirty ones (inside levels grown)
  kCpuLevelsHeld,     // the upkeep: the dirty textures' held levels found (inside levels grown)
  kCpuShadowCopies,   // a bind's shadows refreshed: the copies (the cache lock, then the list's copies and barriers)
  kCpuLazyViewsFound, // of the views watched: the pages' views found (TitleMemory::views_of_pages, a walk of every view)
  kCpuTableTileCalls, // the page table's flush: its tile mappings made on the queue, after the GPU memory's lock
  kCpuStructureLockWait, // a ray-tracing structure's view: the wait for the ray-tracing state's lock (rt_structure_view)
  kCpuStructurePlanHeld, // a structures' build call: the ray-tracing state's lock held while planning (record, before recording)
  kCpuStructureQueues,   // the ray-tracing state's lock held for the GPU's finished builds and unmapped places (take_queues)
  kCpuCardRead,          // a card page read back for the fault handler's fill (card_home_read: the GPU's copy, or the CPU's read)
  kCpuReclaimRetired,    // reclaim: buffers the GPU is done with (recycled or let go) and their view slots given back
  kCpuReclaimEvicted,    // reclaim: dropped textures' views made null in the native heaps, and those past their fence let go
  kCpuReclaimLetGo,      // reclaim: objects their owners let go, freed past their fence (their destructors run here)
  kCpuReclaimTrim,       // reclaim: the pools trimmed under memory pressure
  kCpuParts
};

// 0 when the timing is off; else the tick to pass to cpu_timing_stop.
uint64_t cpu_timing_start();
void cpu_timing_stop(CpuPart part, uint64_t started);
void cpu_timing_span(CpuPart part, uint64_t ticks);

}  // namespace am::rt::d3d12x

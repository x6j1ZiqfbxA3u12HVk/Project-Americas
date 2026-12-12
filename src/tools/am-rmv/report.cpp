// am-rmv's reader: where a process's video memory is, read from a Radeon Memory Visualizer trace.
//
// The trace is loaded with RMV's own backend (the same code the RMV window uses), a snapshot is
// built at its end (the moment of the dump, taken while the game runs), and that moment is broken
// down: per heap, by who owns the memory (the application's D3D12 calls, PAL, the D3D12 driver, the
// kernel driver), by usage, and the largest allocations and resources.
// The trace file is only read: the snapshot is built from a point of our own, never added to it.

#include "am_rmv.h"

#include <rmt_data_set.h>
#include <rmt_data_snapshot.h>
#include <rmt_data_timeline.h>
#include <rmt_print.h>
#include <rmt_resource_list.h>
#include <rmt_virtual_allocation_list.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr double kMiB = 1024.0 * 1024.0;

double mib(uint64_t bytes) { return static_cast<double>(bytes) / kMiB; }

// The heaps a physical byte can be in, as RMV names them, plus what has no physical page.
constexpr int kStorage = kRmtResourceBackingStorageCount;  // local, invisible, system, none, unmapped, unknown

const char* heap_name(RmtHeapType heap) {
  return heap == kRmtHeapTypeUnknown ? "unknown" : RmtGetHeapTypeNameFromHeapType(heap);
}

const char* owner_name(RmtOwnerType owner) {
  return owner < kRmtOwnerTypeCount ? RmtGetOwnerTypeNameFromOwnerType(owner) : "unknown";
}

const char* name_or_dash(const char* name) { return name && name[0] ? name : "-"; }

// A row of sums: a count, virtual bytes, and physical bytes by where they are.
struct Sums {
  uint64_t count = 0;
  uint64_t virtual_bytes = 0;
  uint64_t unbound_bytes = 0;
  uint64_t storage[kStorage] = {};

  uint64_t video() const { return storage[kRmtHeapTypeLocal] + storage[kRmtHeapTypeInvisible]; }
};

void print_storage_header(std::FILE* out, const char* first) {
  std::fprintf(out, "  %-34s %8s %10s %10s %10s %10s %10s\n", first, "count", "virtual", "local", "invisible", "system",
              "unmapped");
}

void print_storage_row(std::FILE* out, const std::string& label, const Sums& s) {
  std::fprintf(out, "  %-34s %8llu %10.1f %10.1f %10.1f %10.1f %10.1f\n", label.c_str(),
              static_cast<unsigned long long>(s.count), mib(s.virtual_bytes), mib(s.storage[kRmtHeapTypeLocal]),
              mib(s.storage[kRmtHeapTypeInvisible]), mib(s.storage[kRmtHeapTypeSystem]),
              mib(s.storage[kRmtResourceBackingStorageUnmapped]));
}

// The trace's shape over time, from RMV's "committed" timeline (bytes mapped per heap): sixteen
// spans, each with its highest local + invisible and the system memory at that moment, and the
// highest of all. Returns false when RMV cannot build the timeline.
bool print_shape(RmtDataSet* data_set, std::FILE* out) {
  RmtDataTimeline timeline{};
  if (RmtDataSetGenerateTimeline(data_set, kRmtDataTimelineTypeCommitted, &timeline) != kRmtOk) {
    std::fprintf(out == stdout ? stderr : out, "am-rmv: the committed timeline could not be built\n");
    return false;
  }
  const RmtDataTimelineSeriesLevel& local = timeline.series[kRmtHeapTypeLocal].levels[0];
  const RmtDataTimelineSeriesLevel& invisible = timeline.series[kRmtHeapTypeInvisible].levels[0];
  const RmtDataTimelineSeriesLevel& system = timeline.series[kRmtHeapTypeSystem].levels[0];
  const int32_t n = local.value_count;

  std::fprintf(out, "mapped over the trace (MiB; each span's highest video, and system at that moment):\n ");
  constexpr int32_t kSpans = 16;
  uint64_t highest = 0;
  int32_t highest_at = 0;
  for (int32_t span = 0; span < kSpans && n > 0; ++span) {
    const int32_t begin = static_cast<int32_t>(static_cast<int64_t>(n) * span / kSpans);
    const int32_t end = std::max(begin + 1, static_cast<int32_t>(static_cast<int64_t>(n) * (span + 1) / kSpans));
    uint64_t best = 0, best_system = 0;
    for (int32_t i = begin; i < end && i < n; ++i) {
      const uint64_t video = local.values[i] + invisible.values[i];
      if (video >= best) best = video, best_system = system.values[i];
      if (video > highest) highest = video, highest_at = i;
    }
    std::fprintf(out, " %.0f/%.0f", mib(best), mib(best_system));
  }
  std::fprintf(out, "\n  highest video %.1f MiB, %.0f%% into the trace\n", mib(highest),
               n ? 100.0 * highest_at / n : 0.0);
  RmtDataTimelineDestroy(&timeline);
  return true;
}

// What an allocation holds, as a name to group by: its own name, else its largest resource's, else
// its largest resource's usage; runs of digits (sizes, addresses, indices) folded to '#'.
std::string what_it_holds(const RmtVirtualAllocation& a) {
  const RmtResource* biggest = nullptr;
  const RmtResource* heap = nullptr;
  for (int32_t k = 0; k < a.resource_count; ++k) {
    const RmtResource* r = a.resources[k];
    if (r->resource_type == kRmtResourceTypeHeap) {
      if (!heap || (r->name && r->name[0])) heap = r;
    } else if (!biggest || r->size_in_bytes > biggest->size_in_bytes) {
      biggest = r;
    }
  }
  std::string name;
  if (a.name && a.name[0]) name = a.name;
  else if (biggest && biggest->name && biggest->name[0]) name = biggest->name;
  else if (biggest) name = std::string("(unnamed ") + RmtGetResourceUsageTypeNameFromResourceUsageType(RmtResourceGetUsageType(biggest)) + ")";
  else if (heap && heap->name && heap->name[0]) name = std::string(heap->name) + " (a heap only)";
  else name = heap ? "(an unnamed heap only)" : "(no resources)";
  std::string folded;
  for (size_t i = 0; i < name.size(); ++i) {
    const bool hex = name[i] == '0' && i + 1 < name.size() && name[i + 1] == 'x';
    if (hex || (name[i] >= '0' && name[i] <= '9')) {
      size_t j = hex ? i + 2 : i;
      while (j < name.size() && std::isxdigit(static_cast<unsigned char>(name[j]))) ++j;
      folded += '#';
      i = j - 1;
    } else {
      folded += name[i];
    }
  }
  return folded;
}

}  // namespace

int report(const char* path, size_t top, double made_within, std::FILE* out) {
  // RmtDataSet is a few megabytes (fixed tables of streams and snapshot points): never on the stack.
  auto data_set = std::make_unique<RmtDataSet>();
  std::memset(data_set.get(), 0, sizeof(RmtDataSet));
  if (const RmtErrorCode error = RmtDataSetInitialize(path, data_set.get()); error != kRmtOk) {
    std::fprintf(out == stdout ? stderr : out, "am-rmv: %s could not be loaded (RMV error 0x%x)\n", path,
                 static_cast<unsigned>(error));
    return 1;
  }

  std::fprintf(out, "trace %s: process %llu; segments local %.0f MiB, invisible %.0f MiB, system %.0f MiB; %s\n", path,
              static_cast<unsigned long long>(data_set->target_process_id),
              mib(data_set->segment_info[kRmtHeapTypeLocal].size),
              mib(data_set->segment_info[kRmtHeapTypeInvisible].size),
              mib(data_set->segment_info[kRmtHeapTypeSystem].size),
              data_set->flags.sam_enabled                 ? "the whole card is CPU-visible (SAM)"
              : data_set->flags.cpu_host_aperture_enabled ? "CPU host aperture"
                                                          : "a 256 MiB CPU-visible window");

  if (!print_shape(data_set.get(), out)) {
    RmtDataSetDestroy(data_set.get());
    return 1;
  }

  // The snapshot at the end of the trace: the moment of the dump, which am-rmv --record asks for
  // while the game still runs (before scripts\stop-run-when.ps1 ends it).
  RmtSnapshotPoint point{};
  std::snprintf(point.name, sizeof(point.name), "am-rmv end");
  point.timestamp = data_set->maximum_timestamp;
  auto snapshot = std::make_unique<RmtDataSnapshot>();
  std::memset(snapshot.get(), 0, sizeof(RmtDataSnapshot));
  if (const RmtErrorCode error = RmtDataSetGenerateSnapshot(data_set.get(), &point, snapshot.get()); error != kRmtOk) {
    std::fprintf(out == stdout ? stderr : out, "am-rmv: the snapshot could not be built (RMV error 0x%x)\n",
                 static_cast<unsigned>(error));
    RmtDataSetDestroy(data_set.get());
    return 1;
  }
  std::fprintf(out, "snapshot at the end of the trace\n\n");

  // Per heap: what the process has mapped, and how much of it backs resources (RMV's own sums).
  std::fprintf(out, "heaps (MiB):\n  %-10s %10s %12s %12s %12s\n", "heap", "mapped", "allocations", "in resources",
              "not in any");
  for (RmtHeapType heap : {kRmtHeapTypeLocal, kRmtHeapTypeInvisible, kRmtHeapTypeSystem}) {
    RmtSegmentStatus status{};
    RmtDataSnapshotGetSegmentStatus(snapshot.get(), heap, &status);
    uint64_t in_resources = 0;
    for (uint64_t bytes : status.physical_bytes_per_resource_usage) in_resources += bytes;
    std::fprintf(out, "  %-10s %10.1f %12.1f %12.1f %12.1f\n", heap_name(heap), mib(status.total_physical_mapped_by_process),
                mib(status.total_virtual_memory_requested), mib(in_resources),
                mib(status.total_physical_mapped_by_process > in_resources
                        ? status.total_physical_mapped_by_process - in_resources
                        : 0));
  }

  // Allocations by owner and preferred heap: virtual size, how much of it no resource uses.
  const RmtVirtualAllocationList& allocations = snapshot->virtual_allocation_list;
  Sums by_allocation_owner[kRmtOwnerTypeCount + 1][kRmtHeapTypeCount + 1] = {};
  for (int32_t i = 0; i < allocations.allocation_count; ++i) {
    const RmtVirtualAllocation& a = allocations.allocation_details[i];
    const int owner = a.owner < kRmtOwnerTypeCount ? a.owner : kRmtOwnerTypeCount;
    const int heap = a.heap_preferences[0] >= 0 && a.heap_preferences[0] < kRmtHeapTypeCount ? a.heap_preferences[0]
                                                                                              : kRmtHeapTypeCount;
    Sums& s = by_allocation_owner[owner][heap];
    s.count++;
    s.virtual_bytes += RmtVirtualAllocationGetSizeInBytes(&a);
    s.unbound_bytes += RmtVirtualAllocationGetTotalUnboundSpaceInAllocation(snapshot.get(), &a);
  }
  std::fprintf(out, "\nallocations by owner and preferred heap (MiB):\n  %-34s %8s %10s %10s\n", "owner / heap", "count",
              "virtual", "unbound");
  for (int owner = 0; owner <= kRmtOwnerTypeCount; ++owner) {
    for (int heap = 0; heap <= kRmtHeapTypeCount; ++heap) {
      const Sums& s = by_allocation_owner[owner][heap];
      if (!s.count) continue;
      const std::string label = std::string(owner_name(static_cast<RmtOwnerType>(owner))) + " / " +
                                (heap < kRmtHeapTypeCount ? heap_name(static_cast<RmtHeapType>(heap)) : "unknown");
      std::fprintf(out, "  %-34s %8llu %10.1f %10.1f\n", label.c_str(), static_cast<unsigned long long>(s.count),
                  mib(s.virtual_bytes), mib(s.unbound_bytes));
    }
  }

  // Resources by owner and usage, with where their pages are. Heaps are left out, as RMV does:
  // the resources placed in them are counted instead.
  const RmtResourceList& resources = snapshot->resource_list;
  Sums by_resource_owner[kRmtOwnerTypeCount + 1][kRmtResourceUsageTypeCount] = {};
  struct Ranked {
    const RmtResource* resource;
    uint64_t storage[kStorage];
  };
  std::vector<Ranked> ranked;
  ranked.reserve(static_cast<size_t>(resources.resource_count));
  for (int32_t i = 0; i < resources.resource_count; ++i) {
    const RmtResource& r = resources.resources[i];
    if (r.resource_type == kRmtResourceTypeHeap) continue;
    Ranked entry{&r, {}};
    RmtResourceGetBackingStorageHistogram(snapshot.get(), &r, entry.storage);
    const int owner = r.owner_type < kRmtOwnerTypeCount ? r.owner_type : kRmtOwnerTypeCount;
    Sums& s = by_resource_owner[owner][RmtResourceGetUsageType(&r)];
    s.count++;
    s.virtual_bytes += r.size_in_bytes;
    for (int k = 0; k < kStorage; ++k) s.storage[k] += entry.storage[k];
    ranked.push_back(entry);
  }
  std::fprintf(out, "\nresources by owner and usage (MiB; heaps left out, their placed resources counted):\n");
  print_storage_header(out, "owner / usage");
  for (int owner = 0; owner <= kRmtOwnerTypeCount; ++owner) {
    Sums total;
    for (int usage = 0; usage < kRmtResourceUsageTypeCount; ++usage) {
      const Sums& s = by_resource_owner[owner][usage];
      if (!s.count) continue;
      print_storage_row(out, std::string(owner_name(static_cast<RmtOwnerType>(owner))) + " / " +
                            RmtGetResourceUsageTypeNameFromResourceUsageType(static_cast<RmtResourceUsageType>(usage)),
                        s);
      total.count += s.count;
      total.virtual_bytes += s.virtual_bytes;
      for (int k = 0; k < kStorage; ++k) total.storage[k] += s.storage[k];
    }
    if (total.count) print_storage_row(out, std::string(owner_name(static_cast<RmtOwnerType>(owner))) + " total", total);
  }

  // The allocations by what they hold, per heap: the physical memory (an allocation is committed
  // whole; the page table's "mapped" counts a page once per GPU address that maps it, and our
  // windows map the same pages many times). Allocations with no heap are address space only.
  {
    struct Group {
      uint64_t count = 0, bytes = 0, unbound = 0;
    };
    std::map<std::string, Group> groups[kRmtHeapTypeCount + 1];
    for (int32_t i = 0; i < allocations.allocation_count; ++i) {
      const RmtVirtualAllocation& a = allocations.allocation_details[i];
      const int heap = a.heap_preferences[0] >= 0 && a.heap_preferences[0] < kRmtHeapTypeCount ? a.heap_preferences[0]
                                                                                                : kRmtHeapTypeCount;
      Group& g = groups[heap][std::string(owner_name(a.owner)) + ": " + what_it_holds(a)];
      g.count++;
      g.bytes += RmtVirtualAllocationGetSizeInBytes(&a);
      g.unbound += RmtVirtualAllocationGetTotalUnboundSpaceInAllocation(snapshot.get(), &a);
    }
    for (int heap = 0; heap <= kRmtHeapTypeCount; ++heap) {
      if (groups[heap].empty()) continue;
      std::vector<std::pair<std::string, Group>> rows(groups[heap].begin(), groups[heap].end());
      std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
      uint64_t total = 0;
      for (const auto& row : rows) total += row.second.bytes;
      std::fprintf(out, "\nallocations in %s by what they hold (MiB; %.1f in all%s):\n  %10s %8s %10s  %s\n",
                   heap < kRmtHeapTypeCount ? heap_name(static_cast<RmtHeapType>(heap)) : "no heap", mib(total),
                   heap == kRmtHeapTypeNone || heap == kRmtHeapTypeCount ? ", address space only" : "", "size",
                   "count", "unbound", "owner: what");
      for (size_t i = 0; i < rows.size() && i < top; ++i) {
        std::fprintf(out, "  %10.1f %8llu %10.1f  %s\n", mib(rows[i].second.bytes),
                     static_cast<unsigned long long>(rows[i].second.count), mib(rows[i].second.unbound),
                     rows[i].first.c_str());
      }
    }
  }

  // The largest allocations.
  std::vector<const RmtVirtualAllocation*> largest;
  largest.reserve(static_cast<size_t>(allocations.allocation_count));
  for (int32_t i = 0; i < allocations.allocation_count; ++i) largest.push_back(&allocations.allocation_details[i]);
  std::sort(largest.begin(), largest.end(), [](const RmtVirtualAllocation* a, const RmtVirtualAllocation* b) {
    return a->size_in_4kb_page > b->size_in_4kb_page;
  });
  // When each was made, in seconds before the end of the trace (the dump): a burst shows as
  // allocations made moments before it.
  auto seconds_before_end = [&](uint64_t timestamp) {
    double ns = 0;
    if (RmtDataSetGetCpuClockTimestamp(data_set.get(), data_set->maximum_timestamp - timestamp, &ns) != kRmtOk) return -1.0;
    return ns / 1e9;
  };
  std::fprintf(out, "\nlargest %zu allocations (MiB; made: seconds before the end of the trace):\n  %-18s %10s %10s %8s %-10s %-14s %9s  %s\n",
              std::min(top, largest.size()), "base", "size", "unbound", "made", "heap", "owner", "resources",
              "name / largest resource");
  for (size_t i = 0; i < largest.size() && i < top; ++i) {
    const RmtVirtualAllocation& a = *largest[i];
    const RmtResource* biggest = nullptr;
    for (int32_t k = 0; k < a.resource_count; ++k) {
      const RmtResource* r = a.resources[k];
      if (r->resource_type != kRmtResourceTypeHeap && (!biggest || r->size_in_bytes > biggest->size_in_bytes))
        biggest = r;
    }
    std::fprintf(out, "  0x%016llx %10.1f %10.1f %8.1f %-10s %-14s %9d  %s / %s\n", static_cast<unsigned long long>(a.base_address),
                mib(RmtVirtualAllocationGetSizeInBytes(&a)),
                mib(RmtVirtualAllocationGetTotalUnboundSpaceInAllocation(snapshot.get(), &a)), seconds_before_end(a.timestamp),
                heap_name(a.heap_preferences[0]), owner_name(a.owner), a.resource_count, name_or_dash(a.name),
                biggest ? name_or_dash(biggest->name) : "-");
  }

  // With --made-within S: every allocation made in the trace's last S seconds that is still there
  // at its end (a burst), grouped by what it holds, then the largest of them with their exact sizes.
  if (made_within > 0) {
    std::vector<const RmtVirtualAllocation*> recent;
    for (const RmtVirtualAllocation* a : largest) {
      const double made = seconds_before_end(a->timestamp);
      if (made >= 0 && made <= made_within) recent.push_back(a);
    }
    struct Group {
      uint64_t count = 0, bytes = 0;
    };
    std::map<std::string, Group> groups;
    uint64_t total = 0;
    for (const RmtVirtualAllocation* a : recent) {
      const std::string heap = a->heap_preferences[0] >= 0 && a->heap_preferences[0] < kRmtHeapTypeCount
                                   ? heap_name(a->heap_preferences[0])
                                   : "no heap";
      Group& g = groups[heap + " " + owner_name(a->owner) + ": " + what_it_holds(*a)];
      g.count++;
      g.bytes += RmtVirtualAllocationGetSizeInBytes(a);
      total += RmtVirtualAllocationGetSizeInBytes(a);
    }
    std::vector<std::pair<std::string, Group>> rows(groups.begin(), groups.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
    std::fprintf(out, "\nallocations made in the last %.1f s and still there at the end (%zu, %.1f MiB), by heap, owner and what they hold:\n",
                 made_within, recent.size(), mib(total));
    for (const auto& row : rows) {
      std::fprintf(out, "  %10.1f %8llu  %s\n", mib(row.second.bytes), static_cast<unsigned long long>(row.second.count),
                   row.first.c_str());
    }
    std::fprintf(out, "the largest of them (bytes; CPU maps, residency requests added/removed):\n");
    for (size_t i = 0; i < recent.size() && i < top; ++i) {
      const RmtVirtualAllocation& a = *recent[i];
      std::fprintf(out, "  0x%016llx %14llu %8.2f s %-11s %-13s maps %d, residency +%d/-%d, flags 0x%x  %s\n",
                   static_cast<unsigned long long>(a.base_address),
                   static_cast<unsigned long long>(RmtVirtualAllocationGetSizeInBytes(&a)), seconds_before_end(a.timestamp),
                   heap_name(a.heap_preferences[0]), owner_name(a.owner), a.map_count, a.add_count, a.remove_count, a.flags,
                   what_it_holds(a).c_str());
    }
  }

  // The largest resources in video memory. (RMV names every resource's owner the kernel driver's,
  // the title's textures included: owners do not tell ours from the driver's; names do.)
  std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
    const uint64_t va = a.storage[kRmtHeapTypeLocal] + a.storage[kRmtHeapTypeInvisible];
    const uint64_t vb = b.storage[kRmtHeapTypeLocal] + b.storage[kRmtHeapTypeInvisible];
    return va > vb;
  });
  std::fprintf(out, "\nlargest resources in video memory (MiB):\n  %10s %-16s %-10s %-9s  %s\n", "video", "usage", "commit",
               "type", "name");
  for (size_t i = 0; i < ranked.size() && i < top; ++i) {
    const RmtResource& r = *ranked[i].resource;
    std::fprintf(out, "  %10.1f %-16s %-10s %-9s  %s\n",
                 mib(ranked[i].storage[kRmtHeapTypeLocal] + ranked[i].storage[kRmtHeapTypeInvisible]),
                 RmtGetResourceUsageTypeNameFromResourceUsageType(RmtResourceGetUsageType(&r)),
                 RmtGetCommitTypeNameFromCommitType(r.commit_type), RmtGetResourceTypeNameFromResourceType(r.resource_type),
                 name_or_dash(r.name));
  }

  RmtDataSnapshotDestroy(snapshot.get());
  RmtDataSetDestroy(data_set.get());
  return 0;
}

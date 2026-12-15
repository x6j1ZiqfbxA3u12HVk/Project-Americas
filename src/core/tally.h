#pragma once

// A statistic many threads add to, in a cell per logical processor (each its own cache line),
// summed when read. A std::atomic counter is one cache line every adding thread takes in turn: the
// title's recording threads add to the descriptor counts at every bind, fill and slot, and each add
// of a line another core holds waits for it to come over. An add here lands on the cell of the
// processor the thread runs on, which no other thread is adding to at that moment.
//
// The cells: as many as the logical processors Windows reports. Reads are relaxed sums: a count
// read while threads add is some value it held or passes through, as with one atomic.

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace am {

class Tally {
 public:
  Tally() : cells_(new Cell[cells()]) {}
  Tally(const Tally&) = delete;
  Tally& operator=(const Tally&) = delete;

  void add(uint64_t v) { cells_[cell()].v.fetch_add(v, std::memory_order_relaxed); }
  // std::atomic's forms, for the counters this replaces (the old value is not returned).
  void fetch_add(uint64_t v, std::memory_order = std::memory_order_relaxed) { add(v); }
  Tally& operator++() {
    add(1);
    return *this;
  }
  Tally& operator+=(uint64_t v) {
    add(v);
    return *this;
  }
  uint64_t load(std::memory_order = std::memory_order_relaxed) const {
    uint64_t sum = 0;
    for (uint32_t k = 0, n = cells(); k < n; ++k) sum += cells_[k].v.load(std::memory_order_relaxed);
    return sum;
  }
  operator uint64_t() const { return load(); }
  // The sum, each cell set to 0 (a report's window).
  uint64_t take() {
    uint64_t sum = 0;
    for (uint32_t k = 0, n = cells(); k < n; ++k) sum += cells_[k].v.exchange(0, std::memory_order_relaxed);
    return sum;
  }

  static uint32_t cells() {
    static const uint32_t n = [] {
      const DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
      return count ? static_cast<uint32_t>(count) : 1u;
    }();
    return n;
  }

 private:
#pragma warning(push)
#pragma warning(disable : 4324)  // padded to its cache line: the point
  struct alignas(64) Cell {
    std::atomic<uint64_t> v{0};
  };
#pragma warning(pop)
  static uint32_t cell() {
    PROCESSOR_NUMBER p;
    GetCurrentProcessorNumberEx(&p);
    return (uint32_t{p.Group} * 64u + p.Number) % cells();
  }
  std::unique_ptr<Cell[]> cells_;
};

}  // namespace am

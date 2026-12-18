#pragma once

// A statistic many threads add to, in a cell per logical processor (each its own cache line),
// summed when read. A std::atomic counter is one cache line every adding thread takes in turn: the
// title's recording threads add to the descriptor counts at every bind, fill and slot, and each add
// of a line another core holds waits for it to come over. An add here lands on the cell of the
// processor the thread runs on, which no other thread is adding to at that moment.
//
// The cells: four for each logical processor Windows reports (a power of two). A thread takes one
// of them at its first add and owns it alone, so its add is a plain load and store of its own cache
// line (no locked instruction: run 1218-0633, Tally::add's locked add was 1.6% of the CPU's running
// samples, the title's recording threads adding at every slot they make). Threads past the owned
// cells share the last, and add to it with a locked add. Reads are relaxed sums: a count read while
// threads add is some value it held or passes through.

#include <windows.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>

namespace am {

class Tally {
 public:
  Tally() : cells_(new Cell[cells()]) {}
  Tally(const Tally&) = delete;
  Tally& operator=(const Tally&) = delete;

  void add(uint64_t v) {
    const int32_t c = cell();
    if (c > 0) {
      std::atomic<uint64_t>& at = cells_[c - 1].v;
      at.store(at.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
    } else {
      cells_[-c - 1].v.fetch_add(v, std::memory_order_relaxed);
    }
  }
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
  static uint32_t cells() {
    static const uint32_t n = [] {
      const DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
      return std::bit_ceil(4u * (count ? static_cast<uint32_t>(count) : 1u));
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
  // The thread's cell, kept in a zero-initialised thread_local (no initialisation guard at each
  // add): its own cell k as k + 1, given in turn at its first add; once those are taken, the shared
  // last cell s as -(s + 1).
  static int32_t cell() {
    thread_local int32_t mine = 0;
    if (mine) [[likely]] return mine;
    static std::atomic<uint32_t> next{0};
    const uint32_t shared = cells() - 1, k = next.fetch_add(1, std::memory_order_relaxed);
    mine = k < shared ? static_cast<int32_t>(k) + 1 : -static_cast<int32_t>(shared) - 1;
    return mine;
  }
  std::unique_ptr<Cell[]> cells_;
};

}  // namespace am

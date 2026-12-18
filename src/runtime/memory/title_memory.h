#pragma once

// The title's memory: its allocations with their console attributes, and the console's physical
// pages (docs/PLAN.md, section 5.2).
//
// Physical pages are 64 KiB slices of one page-file-backed section the size of the console's
// title memory. The section is reserved, not committed: a page costs commit only once it is
// first touched. A mapped page that was never touched faults once; the fault handler commits it
// and the access runs again (the game maps 6 GiB of pages at start-up and fills them over time).
// Host calls that touch title memory in the kernel, where nothing faults, commit first
// (commit_range). The title maps pages into its own reservations, at several addresses
// if it likes, as on the console: each run of consecutive pages becomes one view of the section,
// placed over a placeholder (VirtualAlloc2 + MapViewOfFile3).
//
// Page numbers are opaque to the title. Ours count 4 KiB frames, so a 64 KiB page's number is a
// multiple of 16, and stay below 2^25: the game keeps them shifted right by 4 in 21 bits.

#include <windows.h>

#include <cstdint>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <memory>
#include <shared_mutex>
#include <vector>

#include "runtime/memory/console_flags.h"

namespace am::rt::mem {

struct MemoryOptions {
  uint64_t physical_bytes = 0;  // size of the physical page pool
  uint64_t commit_cap = 0;      // --memory-limit (0: none, Windows' own commit left decides); else the
                                // pool's commit plus the process's private commit stays below it (a
                                // job's limit counts only the latter)
  // Of it, the part committed up front, which the GPU can open in place (a section committed on
  // touch cannot be): pages allocated without flag 0x100 come from it while it has room.
  uint64_t gpu_pool_bytes = 1ull << 30;
};

struct MemoryStats {
  uint64_t physical_capacity = 0;   // bytes
  uint64_t physical_allocated = 0;  // bytes, now
  uint64_t physical_peak = 0;       // bytes, most at once
  uint64_t physical_committed = 0;  // bytes of the pool ever touched (commit stays with the section)
  uint64_t views = 0;               // mapped views now
  uint64_t map_calls = 0;           // XMemMapPhysicalPages(Scatter) calls
  uint64_t reservations = 0;        // physical-page reservations now
  uint64_t regions = 0;             // allocations with console attributes now
  uint64_t refused = 0;             // requests refused (also counted: host failures)
};

class TitleMemory {
 public:
  explicit TitleMemory(MemoryOptions options);
  ~TitleMemory();  // unmaps and releases everything it made (tests)
  TitleMemory(const TitleMemory&) = delete;
  TitleMemory& operator=(const TitleMemory&) = delete;

  // XMemVirtualAlloc and the console's VirtualAlloc. nullptr with the last error set on failure.
  void* allocate(const ConsoleRequest& request);
  // VirtualFree. MEM_RELEASE of a physical-page reservation releases all of it, views included;
  // MEM_RELEASE with the allocation's own size (the console allows it) releases it.
  bool free(void* address, uint64_t size, uint32_t type);
  // VirtualProtect with console bits.
  bool protect(void* address, uint64_t size, uint32_t new_protect, uint32_t* old_protect);
  // XMemVirtualQuery's flags for an address: an allocation's own, CPU memory for other committed
  // memory, 0 for free or reserved memory we do not know.
  uint64_t xmem_flags(const void* address) const;
  // Whether `address` is the start of an allocation made here (XMemFreeDefault asks).
  bool is_allocation(const void* address) const;

  // XMemAllocatePhysicalPages: all `count` pages or none.
  bool allocate_pages(uint64_t flags, uint64_t count, uint64_t* pages);
  bool free_pages(uint64_t count, const uint64_t* pages);
  // XMemMapPhysicalPages: maps `count` pages at `address` in place of what is mapped there;
  // `pages` null unmaps. Returns `address`, or nullptr when a page is unknown or the host fails.
  void* map_pages(void* address, uint64_t count, const uint64_t* pages);
  // For the GPU's page mappings (queue slot 31): the GPU pool page behind each of the `count`
  // 64 KiB pages from `address` (-1: none, or a page of the pool committed on touch).
  void gpu_pages_at(uint64_t address, uint64_t count, int64_t* out) const;
  // XMemMapPhysicalPagesScatter: one page per address; `pages` null or a page 0 unmaps.
  bool map_pages_scatter(void* const* addresses, uint64_t count, const uint64_t* pages);
  // Writes bytes [offset, offset + size) of the pages listed (64 KiB each, in order), mapped
  // anywhere or not (DirectStorage destinations). False if a page is unknown.
  bool write_pages(const uint64_t* pages, uint64_t page_count, uint64_t offset, const uint8_t* data, uint64_t size);
  // Storage writes to an address (DirectStorage destinations in the title's views of physical
  // pages): the bytes of pages that live on the card go to their card pages (CardHomes); the rest
  // is left for the caller to copy through the title's views, whose pages commit on touch (the
  // game's code reads most of them: run 215). `left`: those ranges, as [offset, end) into `data`
  // (all of it when no page lives on the card or a page of the range is in no view).
  void write_to_card(uint64_t address, const uint8_t* data, uint64_t size, std::vector<std::pair<uint64_t, uint64_t>>& left);
  // The page census (census_line) of a storage write to an address, after its copy.
  void census_written(uint64_t address, uint64_t size);
  // Whether `number` names an allocated physical page (diagnosis).
  bool is_allocated_page(uint64_t number) const;

  // The fault handler's part: commits the never-touched physical page under `address` for an
  // access of `kind` (0 read, 1 write, 8 execute). True when the access can run again.
  // `context`: the faulting thread's, for the census of who touches pages first (card_homes_line).
  bool commit_on_fault(uint64_t address, uint64_t kind, uint64_t rip = 0, const CONTEXT* context = nullptr);
  // AMERICAS_PAGE_CENSUS=1 (diagnosis; memory-plan.md, "One copy per byte", step 2): of the pages
  // storage writes, one in 16 has the title's CPU views made inaccessible after the write; the
  // first access after it is counted (by the game's code or ours, read or write) and the views are
  // given back their protection. Says whether the pages the GPU reads could live on the card alone.
  std::string census_line() const;
  // The one-copy census (memory-plan.md, 9: the PC's way, a texture's bytes in RAM only as its
  // staging). Of the lazy pool's pages in RAM (committed, not on the card), those in `pages` (lazy
  // pool indices: the pages wholly under textures whose copy is whole and current), counted alone
  // and in aligned chunks of 16 and 32 pages where every page is one of them or has no RAM page.
  // Says how much commit the PC's way gives back, and at which section size. Without the lock.
  // `any`: the pages under any texture's copied levels; `all`: under any texture's whole range.
  std::string staging_census(const std::vector<uint64_t>& pages, const std::vector<uint64_t>& any, const std::vector<uint64_t>& all) const;
  // Commits the physical pages under [address, address + size) now. False (last error
  // ERROR_COMMITMENT_LIMIT) when that would pass the memory limit.
  bool commit_range(const void* address, uint64_t size);
  // Whether `address` is in a view of physical pages, and the protection its pages get.
  bool in_physical_view(const void* address, uint32_t* protection = nullptr) const;
  // Whether `address` lies in a physical-page reservation (mapped or not), without the lock: such
  // memory is never private (allocate refuses commits there), so the GPU side's failed lookups
  // know it holds nothing to open without asking Windows (VirtualQuery).
  bool in_physical_reservation(uint64_t address) const;
  // Counts the title's commits of private memory (allocate with MEM_COMMIT): what the GPU side
  // remembers as not committed private (its failed lookups) holds only while this is unchanged.
  uint64_t private_commits() const { return private_commits_.load(std::memory_order_acquire); }
  // Every address at which the title sees the pool pages `indices` (sorted, unique), as
  // [first, end) ranges, consecutive pages merged: all the views of each page (the title may
  // write a page through any of them).
  void views_of_pages(const std::vector<uint64_t>& indices, std::vector<std::pair<uint64_t, uint64_t>>& out) const;

  // For crash reports: what `address` is to us (its reservation, view, pool slot and that page's
  // state) and the last changes of the mappings over its page (the title's and ours, newest first,
  // with how long before now, which thread and, for the title's, its code described by
  // `describe`). Empty when the address is in none of them. Does not wait for the lock.
  std::string explain(uint64_t address, const std::function<std::string(uint64_t)>& describe) const;

  MemoryStats stats() const;
  // The commit left for our own memory once every physical page the game holds is touched (pages
  // commit on touch; on the console all are backed): the least of the memory limit's and what
  // Windows has left to commit now; negative past it. Without the lock: the textures' budget asks under the bindings'.
  // (Pages allocated or committed, whichever is more: the committed pool counts whole from the
  // start, so the GPU pool's pages the game has not taken may be missed while it holds others.)
  int64_t commit_room() const;
  // Every allocation made here, physical-page reservations included, as sorted [base, end)
  // ranges: whose memory an address is (the memory line's owners).
  void allocation_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) const;
  // The commit of the title's own allocations, physical-page reservations apart (their pages are
  // stats()' physical_allocated): with those pages, what the console charges the title. Counted
  // at the title's commits and frees (allocate, free), so asking costs nothing: run 257's textures
  // asked it at each texture made (texture_room), and walking every allocation under the lock each
  // time held the game to under a frame a second.
  uint64_t committed_bytes() const;
  // stats()' physical_allocated without its lock and walk.
  uint64_t physical_allocated() const;

  // The GPU's view of physical pages: the committed pool's section (null until pages exist),
  // its size in pages, and every mapping change of views: `pool_page` is the first page's index
  // in the committed pool, or -1 when the pages are unmapped or in the lazy pool. `gpu_view`: lazy
  // pages the GPU sees at this address too (an allocation shown through the mirror: mirrored_).
  // The listener runs under the title memory's lock and must not call back into it.
  using ViewListener = void (*)(uint64_t address, uint64_t pages, int64_t pool_page, bool gpu_view);
  HANDLE gpu_pool_section() const;
  // The lazy pool's section and its pages. Pool pages are reported to the GPU side (the view
  // listener, gpu_pages_at) as codes: N >= 0 the committed pool's page N, -1 none, and -2 - N
  // the lazy pool's page N (the GPU side opens windows over the lazy pool where pages there are
  // mapped for it: the game streams its meshes and textures into its 6.1 GiB allocation, which
  // lies in the lazy pool). The lazy section is the whole pool long: its pages [lazy_pages_,
  // capacity_) back the committed pool's pages of the same number when they are mirrored.
  HANDLE lazy_pool_section(uint64_t* pages) const;
  int64_t pool_page_code(uint64_t index) const;  // under the lock
  uint64_t gpu_pool_pages() const;
  void set_view_listener(ViewListener listener);  // also called now for the views there are
  // Pool pages written by write_pages (their codes, as pool_page_code gives them).
  using PagesWritten = void (*)(const int64_t* codes, uint64_t count);
  void set_pages_written(PagesWritten listener) { pages_written_ = listener; }

  // Card homes (docs/notes/memory-plan.md, "The three steps", 2a). A lazy-pool page that storage
  // writes before anything committed its RAM page lives on the card alone, in CPU-writable video
  // memory: its RAM page stays uncommitted. The GPU side's calls, by pool page code (-2 - N: the
  // lazy section's page N):
  struct CardHomes {
    // Bytes [offset, offset + size) of the page into its card page, which is made if the page has
    // none (the rest of it zeros). False when it has no card page for it (no GPU upload heaps, no
    // room, no device): the page is written to RAM.
    bool (*write)(int64_t code, uint64_t offset, const uint8_t* data, uint64_t size);
    // The card page's 64 KiB into `to` (zeros when it has none).
    void (*read)(int64_t code, uint8_t* to);
    // The page now lives on the card (`homed`) or no longer does (a fault filled its RAM page, or
    // the title freed it). `views`: the title's CPU-only views of it, as [first, end) ranges (one
    // page each): their page-table entries follow. Under the title memory's lock.
    void (*moved)(int64_t code, bool homed, const std::vector<std::pair<uint64_t, uint64_t>>& views);
    // One home (memory-plan.md 11, the move): a page in RAM (`from`) goes to the card as `to`, a slot
    // never committed. `to`'s card page gets `bytes` (the whole page), every page-table entry naming
    // `from` names `to`, and `from`'s marks end. False, nothing changed, when it cannot: no card page
    // for it, copies being recorded read `from`, or `from`'s copy holds GPU writes RAM has not and
    // the storage write leaves part of the page (`whole` false). Under the title memory's lock (alone).
    // 1 moved, 0 refused, -1 the GPU side's lock was held (it is not waited for under the title
    // memory's lock: the upkeep holds it for milliseconds, and the move held everything with it,
    // 2 ms a move in run index-lock-8workers); `wait` then waits for it with no lock held.
    int (*move)(int64_t from, int64_t to, const uint8_t* bytes, bool whole);
    void (*wait)();
    // The move's reverse (a fault on a card page): the card page `from` leaves the card and the page
    // lives in RAM as `to`, a free page's slot whose RAM page is committed: its bytes go to
    // `to_bytes` (that RAM page; null: title memory wrote them there itself, read before), every page-table entry naming `from` names `to`, and `to`'s copy is uploaded from
    // RAM at the next flush. 1 done, 0 refused (copies being recorded or planned read `to`, no chunk
    // for it), -1 the GPU side's lock was held; nothing changed unless 1. Under the title memory's
    // lock (alone).
    int (*give_back)(int64_t from, int64_t to, uint8_t* to_bytes, const std::vector<std::pair<uint64_t, uint64_t>>& views);
  };
  void set_card_homes(const CardHomes* homes) { homes_.store(homes, std::memory_order_release); }
  // Whether the page a title view shows at `address` lives on the card. Without the lock.
  bool card_homed(uint64_t address) const;
  // Whether its RAM page holds nothing: it lives on the card, or it was never touched (zeros, no
  // commit). Reading it on the CPU would fault it into RAM. Without the lock.
  bool no_ram_page(uint64_t address) const;
  // Whether any page under [address, address + size) does.
  bool card_homed_any(uint64_t address, uint64_t size) const;
  // The memory line's part: pages on the card and the faults that brought pages back (empty
  // when there are none).
  std::string card_homes_line() const;

 private:
  struct Region {
    uint64_t size = 0;
    uint64_t page_size = 0;
    uint64_t xmem_flags = 0;
    uint32_t cpu_protect = 0;  // what mapped physical pages get
    uint32_t gpu_access = 0;
    uint32_t caching = 0;      // the console's PAGE_NOCACHE / PAGE_WRITECOMBINE (none: CPU cached)
    bool physical = false;     // a console physical-page reservation, kept as host placeholders
    // The reservation it was cut from (the title splits its placeholders into pieces).
    uint64_t origin = 0, origin_size = 0;
  };
  struct View {
    uint64_t size = 0;
    uint64_t first = 0;  // pool slot of its first page (slot(index))
  };
  // One allocation's consecutive run of the committed pool, and the title address its first
  // page's slot answers to (set at its first mapping).
  struct Group {
    uint64_t count = 0;
    uint64_t anchor = UINT64_MAX;
  };

  // ---- under mutex_ ----
  const Region* region_at(uint64_t address, uint64_t* base) const;
  void add_region(uint64_t base, const Region& region);  // replaces what overlaps it
  void cut_regions(uint64_t base, uint64_t size);
  bool ensure_pool();
  bool page_index(uint64_t number, uint64_t* index) const;
  // `same`: the part of a view cut around a page, mapped again over the slots it showed: only the
  // view itself (Windows' and views_), not the slots' views, the views' table or the listener.
  bool map_view(uint64_t at, uint64_t pages, uint64_t first, bool same = false);
  // Under the lock: [from, to) of a cut view (at `view_at`, its first slot `view_first`) mapped again
  // in blocks aligned to their size (unmap).
  void map_aligned_blocks(uint64_t from, uint64_t to, uint64_t view_at, uint64_t view_first);
  const View* view_at(uint64_t address, uint64_t* at) const;
  // `gate`: committed through this view with no access, its protection left to the caller (the
  // page's bytes are written through our own view first: fill_from_card). False also when it is
  // committed already: no gate made.
  bool commit_page(uint64_t at, const View& view, uint64_t page, bool gate = false);
  uint32_t view_protection(uint64_t at) const;
  void unmap(uint64_t base, uint64_t size);
  bool release_physical(uint64_t base, uint64_t size);
  bool commit_room_for(uint64_t fresh);  // `fresh` more pages fit what Windows has left to commit (and a --memory-limit)
  // Our own view of the section a slot lies in, at the slot's page (write_pages writes there).
  uint8_t* host_view_of(uint64_t slot) const;
  // A page's slot in its section: the lazy pool's are their own until a move gives a page another
  // (lazy_slot_: a page moved to the card swaps with a free page); the committed
  // pool's are permuted, so that an allocation the title maps out of its order (its 185 MiB
  // descriptor heap and indirect buffer) still lies in one run of the pool, where the GPU
  // reaches it through the pool window. Only pages never mapped or written move.
  // Slots [capacity_, slot_end()): mirrored committed-pool pages, on the lazy section.
  uint64_t slot(uint64_t index) const;
  uint64_t slot_end() const { return 2 * capacity_ - lazy_pages_; }
  // The section a slot lies in and where: 0 the lazy pool's pages, 1 the committed pool's, 2
  // mirrored pages (the lazy section's, after its own). Runs of slots are mapped in one view only
  // within one kind.
  int slot_kind(uint64_t slot) const { return slot < lazy_pages_ ? 0 : slot < capacity_ ? 1 : 2; }
  void swap_slots(uint64_t i, uint64_t j);  // two committed-pool pages' slots
  void normalize_group(uint64_t start, uint64_t count);
  void place_fresh(uint64_t address, const std::vector<uint64_t>& index);

  MemoryOptions options_;
  // Taken alone to change the maps (allocations, views, pages given out, slots); shared to ask
  // them and to commit pages (committed_ and fresh_ change by atomic bit operations then).
  mutable std::shared_mutex mutex_;
  std::map<uint64_t, Region> regions_;  // by base; never overlapping
  std::map<uint64_t, View> views_;      // by address; never overlapping

  HANDLE section_ = nullptr;      // the lazy pool: pages [0, lazy_pages_)
  HANDLE gpu_section_ = nullptr;  // the committed pool: pages [lazy_pages_, capacity_)
  // One view of each section of our own, mapped with the pool: write_pages copies through them
  // (a view a write took the process's address-space lock twice, beside the title's mappings).
  uint8_t* lazy_view_ = nullptr;
  uint8_t* gpu_view_ = nullptr;
  // Page commits under way (claimed in committed_, not yet committed): while none are, a page
  // whose bit is set is committed.
  std::atomic<uint64_t> commits_in_flight_{0};
  uint64_t lazy_pages_ = 0;
  uint64_t hint_gpu_ = 0;
  ViewListener listener_ = nullptr;
  PagesWritten pages_written_ = nullptr;
  // The section holding pool page `index`, and its offset there.
  HANDLE section_of(uint64_t index, uint64_t* offset) const;
  uint64_t capacity_ = 0;  // pages
  // Bitmaps over the pool (committed_ by slot: slot_end()), read and changed by atomic bit
  // operations (std::atomic_ref): committed_ and fresh_ change under the shared lock too.
  std::vector<uint64_t> allocated_, committed_;
  std::vector<uint64_t> fresh_;                  // allocated, never mapped or written
  // Committed-pool pages shown to the GPU through the mirror (picture-audit.md 2, the rule): an
  // allocation first mapped into a reservation larger than itself, where the title places
  // resources by mapping its pages anywhere (its 297 MiB GPU page heap in 1.8 GiB), so no slot
  // order follows it. Such a page lives on the lazy section's page of its own number (slot
  // capacity_ + its committed index) and the GPU sees it wherever the title maps it. Its
  // committed-section page stays untouched (commit charge, no RAM). Other lazy pages reach the
  // GPU only where the title maps them for it (map_gpu_pages).
  std::vector<uint64_t> mirrored_;
  std::vector<uint32_t> slot_of_, owner_of_;     // the committed pool's page <-> slot, from lazy_pages_
  std::map<uint64_t, Group> groups_;             // by first page
  uint64_t moved_ = 0;                           // pages given another slot
  uint64_t mirrored_count_ = 0;                  // pages mirrored (mirrored_), in all
  // Pages allocated and committed: atomic, commit_room reads them without the lock.
  std::atomic<uint64_t> allocated_count_{0}, committed_count_{0};
  std::atomic<uint64_t> private_commits_{0};  // private_commits()
  std::atomic<int64_t> virtual_committed_{0};  // committed_bytes(), kept by allocate and free
  uint64_t peak_ = 0, hint_ = 0;
  uint64_t map_calls_ = 0, refused_ = 0;
  // Every address a view ever covered lies in [views_low_, views_high_): a cheap test first.
  std::atomic<uint64_t> views_low_{UINT64_MAX}, views_high_{0};
  // The views as a flat table over the title's 40-bit address range, a 64 KiB page an entry: the
  // slot + 1 under it (0: no view). Changed with views_ (under the lock alone), read without the
  // lock (view_slot_at: in_physical_view, gpu_pages_at), so the title's mappings, which hold the
  // lock through their system calls, no longer stall the threads that only ask (run 164: the
  // uploads' write watches and the storage's notifications waited for them). Reserved whole,
  // committed a host page at a time as views reach it; a bit per host page says it is.
  static constexpr uint64_t kTableEntries = uint64_t{1} << 24;
  static constexpr uint64_t kTablePageEntries = 4096 / sizeof(uint64_t);
  std::atomic<uint64_t>* view_slots_ = nullptr;
  std::unique_ptr<std::atomic<uint64_t>[]> view_slots_made_;  // kTableEntries / kTablePageEntries bits
  uint64_t view_slot_at(uint64_t address) const;
  void note_view_slots(uint64_t at, uint64_t pages, uint64_t first, bool mapped);
  // The physical-page reservations as a bit per 64 KiB page of the title's 40-bit address range
  // (in_physical_reservation), changed with regions_ (under the lock alone), read without it.
  std::unique_ptr<std::atomic<uint64_t>[]> physical_bits_;
  void note_physical(uint64_t base, uint64_t size, bool on);
  // The page census (census_line): slots guarded (a bit each), and the counts.
  // Card homes: the GPU side's calls, the pages living on the card (a bit by slot, atomic bit
  // operations; set and cleared under the lock, shared or alone), and the faults that brought
  // pages back to RAM, by whose code, ours by code address.
  std::atomic<const CardHomes*> homes_{nullptr};
  std::vector<uint64_t> homed_;
  std::atomic<uint64_t> homed_count_{0}, homed_written_{0}, homed_bytes_written_{0};
  std::atomic<uint64_t> fills_[2] = {};  // [the game's code]
  // Fills of a page the title maps at more than one address: its other views see it from the commit
  // until their protection is taken away, before its bytes are there (fill_from_card).
  std::atomic<uint64_t> fills_aliased_{0};
  // Releases of a physical-page reservation with pages still mapped in it (free: unmapped first).
  std::atomic<uint64_t> releases_shown_{0};
  // A lazy page's way between RAM and the card is decided under its home lock (one of these, by
  // slot), taken under the lock (shared): a storage write's test (homed, or never committed) with
  // its card write and claim, and a fault's or kernel call's test (homed) with its fill or first
  // commit. So a page is never committed in RAM while a write homes it on the card (the title's
  // later CPU write would land in RAM, the GPU reading the card), and a fill never reads a card
  // page half written.
  static constexpr uint64_t kHomeLocks = 256;
  std::mutex home_locks_[kHomeLocks];
  std::mutex& home_lock(uint64_t slot) { return home_locks_[(slot * 0x9E3779B97F4A7C15ull) >> 56]; }
  // Under the lock (shared): bytes [within, within + n) of the page at `slot` to its card page,
  // if it lives on the card or, never committed and `may_home`, can; false leaves them to RAM.
  bool write_card_page(const CardHomes* homes, uint64_t slot, uint64_t within, const uint8_t* data, uint64_t n, bool may_home);
  // One home (memory-plan.md 11, the move). A lazy page's slot (slot(): lazy_slot_).
  std::vector<uint32_t> lazy_slot_;
  // Each slot's views: the address of the slot's page in each (map_view and unmap keep them), so a
  // page's views are found without walking every view. Written under mutex_ (exclusive) and
  // slot_views_lock_; views_of_pages reads it under slot_views_lock_ alone, so it does not wait for
  // the moves, which hold mutex_ over their unmaps and maps.
  std::vector<std::vector<uint64_t>> slot_views_;
  mutable std::mutex slot_views_lock_;
  // Each lazy slot's page (lazy_slot_ the other way), kept with it.
  std::vector<uint32_t> lazy_page_of_;
  uint64_t spare_hint_ = 0;
  bool spare_none_ = false;  // the last search found no free page with a fresh slot (free_pages clears it)
  // Under the lock alone: a free lazy page whose slot was never committed, is not on the card and is
  // in no view (UINT64_MAX: none).
  uint64_t free_page_with_fresh_slot();
  // Under the lock alone: a free lazy page whose slot is committed (a move left its RAM page there),
  // is not on the card and is in no view (UINT64_MAX: none). Searched from where the last stopped;
  // none found is remembered until a page is freed or a move leaves a committed slot.
  uint64_t free_page_with_idle_slot();
  // Under the lock: every view of `slot` shows that page alone (a move cut them so), so mapping them
  // from another slot changes nothing else.
  bool single_page_views(uint64_t slot) const;
  uint64_t idle_hint_ = 0;
  bool idle_none_ = false;
  // A fault on a card page, with no lock held: the page comes back to RAM in a free page's committed
  // slot (free_page_with_idle_slot), which gets its never-committed one, so the commit a move left
  // behind is used again and the fresh slots the moves need stay (run 1216-1509-play-2: each fill
  // committed its fresh slot, 68,000 fills took them all, and from frame 11,000 on 861,225 moves
  // found none: storage writes stayed in RAM and the lazy pool uploaded 255 GiB). 1 filled, 0 the
  // address is no view's, -1 not done (the lock not had soon: the thread may hold it shared; no idle
  // slot; the GPU side busy or refusing): the caller fills the page's own slot as before.
  int fill_into_idle_slot(uint64_t address, uint64_t rip, const CONTEXT* context);
  std::atomic<uint64_t> refills_{0}, refills_busy_{0}, refills_no_slot_{0}, refills_refused_{0}, refills_held_us_{0};
  std::atomic<uint64_t> refills_read_before_{0}, refills_in_large_views_{0};
  // Where the remaps' time goes, in microseconds (the memory line; map_view and unmap, every caller):
  // Windows' unmaps and maps, the view listener, the protection put back on committed pages; and
  // the cuts of a larger view (its parts outside the range mapped again). The fills' own parts: the
  // idle slot's search, the bytes and the GPU side, the views mapped again.
  enum : int { kRemapUnmap, kRemapMap, kRemapListener, kRemapProtect, kRemapSplit, kRemapParts };
  std::atomic<uint64_t> remap_us_[kRemapParts] = {}, remap_cuts_{0}, remap_blocks_{0}, refill_us_[3] = {};
  std::atomic<uint64_t> title_maps_us_{0}, title_unmaps_us_{0}, title_map_pages_{0}, title_unmap_pages_{0};
  std::atomic<uint64_t> title_map_calls_{0}, title_unmap_calls_{0};  // map_pages: the title's calls
  // Card pages' writes by lazy slot (write_card_page, the moves), so bytes read before the lock is
  // had alone are known to be the page's still (fill_into_idle_slot: a CPU read of the card is about
  // 2 ms, which with the lock alone held stopped every thread's memory calls).
  std::vector<uint32_t> home_gen_;
  void home_written(uint64_t slot) {
    if (slot < home_gen_.size()) std::atomic_ref<uint32_t>(home_gen_[slot]).fetch_add(1, std::memory_order_relaxed);
  }
  uint32_t home_gen(uint64_t slot) const {
    return slot < home_gen_.size() ? std::atomic_ref<const uint32_t>(home_gen_[slot]).load(std::memory_order_relaxed) : 0;
  }
  // commit_on_fault's work under the lock (shared): 1 the access may run again, 0 a real fault, 2
  // (with `reuse`) a card page left for fill_into_idle_slot.
  int fault_in(uint64_t address, uint64_t kind, uint64_t rip, const CONTEXT* context, bool reuse);
  // Under the lock alone: a storage write by page number into lazy page `index`, committed in RAM:
  // the page swaps slots with a free page whose slot was never committed, its bytes (the RAM page's,
  // the write's over them) go to that slot's card page, its views are mapped from the new slot, and
  // the old slot's RAM is given back. False when the page stays in RAM. `*slot`: the page's slot.
  // 1 on the card, 0 in RAM, -1 the GPU side busy (nothing changed: try again once it is free).
  int move_to_card(const CardHomes* homes, uint64_t index, uint64_t within, const uint8_t* data, uint64_t n, uint64_t* slot_now);
  // Under the lock (shared): a storage write's RAM page committed through our view if it is not.
  bool commit_slot(uint64_t slot);
  std::atomic<uint64_t> moves_{0}, moves_no_slot_{0}, moves_refused_{0};
  std::atomic<uint64_t> moves_held_us_{0}, move_batches_{0};  // the moves' time under mutex_ (exclusive)
  std::atomic<uint64_t> moves_busy_{0}, moves_busy_gave_up_{0};  // the GPU side busy: tried again, left in RAM
  // A move's parts under mutex_, in microseconds: the partner's search, the GPU side, the views
  // mapped again, the old page's RAM given back (atomic: the memory line reads them without it).
  std::atomic<uint64_t> move_part_us_[4] = {};
  // Code addresses (ours: the first frame outside the C runtime and ntdll, whose memcpy the access
  // is usually in, and the frame that called it) and how often each was seen.
  struct Sites {
    static constexpr int kSites = 32;
    struct Site {
      std::atomic<uint64_t> rip{0}, parent{0}, count{0};
    } site[kSites];
    void add(uint64_t rip, uint64_t parent = 0);
    void add(const CONTEXT* context);
    std::string line() const;
  };
  Sites fill_sites_;
  // Under the lock (shared) and the page's home lock.
  bool fill_from_card(uint64_t at, const View& view, uint64_t page, uint64_t rip, const CONTEXT* context = nullptr);
  // Who committed each slot first (by slot): 0 nobody yet, 1 the game's code (a fault), 2 ours (a
  // fault), 3 a storage write to RAM, 4 a kernel call (commit_range), 5 a fill from the card. Storage
  // writes that find a lazy-section page in RAM are counted by it: whose touch kept the page off
  // the card.
  enum : uint8_t { kByNobody, kByGame, kByUs, kByStorage, kByKernel, kByFill, kByKinds };
  std::vector<uint8_t> first_commit_;
  std::atomic<uint64_t> first_commits_[kByKinds] = {};
  std::atomic<uint64_t> ram_writes_by_[kByKinds] = {};
  Sites first_commit_sites_;  // ours
  void note_first_commit(uint64_t slot, uint8_t by) {
    if (slot < first_commit_.size()) std::atomic_ref<uint8_t>(first_commit_[slot]).store(by, std::memory_order_relaxed);
    ++first_commits_[by];
  }
  // The title's CPU-only views (not the mirror's) of `slot`, as one-page ranges. Under the lock.
  void cpu_views_of_slot(uint64_t slot, std::vector<std::pair<uint64_t, uint64_t>>& out) const;
  std::vector<uint64_t> census_guard_;
  std::vector<uint64_t> census_by_address_;  // guarded after a write to an address (a bit by slot)
  mutable std::mutex census_lock_;  // a guard taken off: its views given back their protection first
  // [written to an address] (else to pages by number)
  std::atomic<uint64_t> census_written_[2] = {}, census_no_view_[2] = {}, census_views_{0};
  std::atomic<uint64_t> census_touched_[2][2][2] = {};  // [to an address][the game's code][write]
  Sites census_game_sites_;  // the game's first accesses, by code address
  // Writes to addresses by the reservation they land in (its origin): pages guarded, and first
  // touched by the game's code and by ours. Under census_lock_.
  struct CensusRegion {
    uint64_t size = 0, xmem_flags = 0;
    uint32_t gpu_access = 0, caching = 0;
    uint64_t written = 0, game = 0, ours = 0;
  };
  std::map<uint64_t, CensusRegion> census_regions_;
  CensusRegion* census_region_of_slot(uint64_t slot);
  std::atomic<uint64_t> census_protected_{0};  // guards taken off for the title's protect()
  void census_guard(const std::vector<uint64_t>& slots, bool by_address);
  bool census_fault(uint64_t slot, uint64_t kind, uint64_t rip);
  void census_protect(uint64_t slot, bool guard, uint64_t* views);
};

// The census's test for the game's code (process.cpp sets it: an address in one of its images).
void set_title_code_test(bool (*test)(uint64_t address));
// True while title memory maps a page's views from another slot on this thread (a page moved to the
// card or back from it): the caller tells the GPU side the views' entries itself (CardHomes::moved,
// give_back), so the view listener has nothing to do (it would take the GPU side's locks under the
// title memory's lock held alone: run 1216-1743 held it 74 s of 480 in those remaps).
bool remapping_same_bytes();

// VirtualAlloc2, MapViewOfFile3 and UnmapViewOfFile2: Windows 10 1803 and later.
bool host_supports_placeholders();

// A plain host allocation in the title's address range ([4 GiB, 2^40)), outside the bookkeeping
// above: for title images the loader has to move.
void* allocate_title_range(uint64_t size, uint32_t type, uint32_t protect);

// Set when a commit is refused for the memory limit: the memory thread then logs who holds the
// process's memory (the refusing thread holds the title memory's lock and cannot).
HANDLE memory_limit_event();

// The process's title memory, made on first use with the options given here before.
void configure_title_memory(const MemoryOptions& options);
TitleMemory& title_memory();

}  // namespace am::rt::mem

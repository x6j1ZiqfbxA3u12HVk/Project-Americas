#include "runtime/d3d12x/host_allocators.h"

#include <algorithm>
#include <atomic>
#include <cstdio>

#include "runtime/d3d12x/commands.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"

namespace am::rt::d3d12x {

// One thread's allocators that are reset and free; the last given back is taken first.
struct AllocatorHome {
  std::mutex lock;
  std::vector<std::shared_ptr<HostAllocator>> free;
};

namespace {

// A free allocator taken by no recording for this long is let go, as the bindings' pools
// (kPoolIdleMs) and ray tracing's call buffers do. A thread's allocators take its lists for a
// frame, or for as long while no frame is presented (loading): their memory grows with every list
// recorded from them until they are reset.
constexpr uint64_t kIdleMs = 1000;

struct Pool {
  std::atomic<int64_t> alive{0}, taken{0}, waiting{0}, free{0};
  std::atomic<uint64_t> made{0}, resets{0}, idle_let_go{0}, recordings{0}, lists_let_go{0};
  // Given back by their threads and leases: reset once the GPU is past their lists.
  std::mutex retired_lock;
  std::vector<std::shared_ptr<HostAllocator>> retired;
  // Every thread's free ones, for letting the idle ones go.
  std::mutex homes_lock;
  std::vector<std::weak_ptr<AllocatorHome>> homes;
  // Free host lists, the last given back at the back; one free for kIdleMs is let go, as the
  // allocators are: each holds about a MiB of the driver's (run 258: 324 made, 232 of them free at
  // the end, 330 MiB; run 256 with this rule: 133 MiB, and the same frame rate).
  struct FreeList {
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    uint32_t generation = 0;
    uint64_t since = 0;  // given back at (GetTickCount64)
  };
  std::mutex lists_lock;
  std::vector<FreeList> lists;
};

// Never destroyed: threads give allocators back as they end, process exit included.
Pool& pool() {
  static Pool* const p = new Pool;
  return *p;
}

// Under a.lock: nothing holds `a` any more (no lease, no recording, no thread's frame). True once:
// the caller retires it.
bool idle_now(HostAllocator& a) {
  if (a.retired || a.leases || a.recording || a.taken) return false;
  a.retired = true;
  return true;
}

void retire(std::shared_ptr<HostAllocator> a) {
  Pool& p = pool();
  std::lock_guard g(p.retired_lock);
  p.retired.push_back(std::move(a));
  p.waiting.fetch_add(1, std::memory_order_relaxed);
}

// A thread's allocators for the frame, and its free ones.
struct Taken {
  uint64_t frame = UINT64_MAX;
  uint64_t since = 0;  // when it took them (GetTickCount64)
  std::vector<std::shared_ptr<HostAllocator>> allocators;
  std::shared_ptr<AllocatorHome> home;

  // The frame moved on (or the thread ends): no more lists record from them; those nothing holds
  // are retired, the others when their last lease is given back.
  void let_go() {
    for (std::shared_ptr<HostAllocator>& a : allocators) {
      bool idle;
      {
        std::lock_guard g(a->lock);
        a->taken = false;
        idle = idle_now(*a);
      }
      pool().taken.fetch_sub(1, std::memory_order_relaxed);
      if (idle) retire(std::move(a));
    }
    allocators.clear();
  }

  ~Taken() {
    let_go();
    if (home) {
      std::lock_guard g(home->lock);
      pool().free.fetch_sub(static_cast<int64_t>(home->free.size()), std::memory_order_relaxed);
      home->free.clear();
    }
  }
};

thread_local Taken t_taken;

// The retired allocators the GPU is past: reset and back to their threads' free ones, or let go
// (their thread has ended, or they were made on a device since lost).
void sweep(present::HostGpu* gpu) {
  Pool& p = pool();
  std::vector<std::shared_ptr<HostAllocator>> done;
  {
    std::lock_guard g(p.retired_lock);
    if (p.retired.empty()) return;
    const uint64_t completed = gpu->fence->GetCompletedValue();
    for (size_t i = 0; i < p.retired.size();) {
      HostAllocator& a = *p.retired[i];
      if (a.generation == gpu->generation && a.fence > completed) {
        ++i;
        continue;
      }
      done.push_back(std::move(p.retired[i]));
      p.retired[i] = std::move(p.retired.back());
      p.retired.pop_back();
    }
    p.waiting.fetch_sub(static_cast<int64_t>(done.size()), std::memory_order_relaxed);
  }
  // Outside the lock: the shadows kept may take other locks as they go.
  const uint64_t now = GetTickCount64();
  for (std::shared_ptr<HostAllocator>& a : done) {
    a->keep.clear();
    a->indirect_retired.clear();
    a->indirect_used = 0;
    std::shared_ptr<AllocatorHome> home = a->home.lock();
    if (a->generation != gpu->generation || !home) continue;  // let go here
    // No recording holds it and the GPU runs none of its lists (D3D12's rule for Reset).
    const HRESULT hr = a->allocator->Reset();
    if (FAILED(hr)) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
        logf("gpu: a host command allocator refused its reset (0x%08lx): let go", static_cast<unsigned long>(hr));
      }
      continue;
    }
    p.resets.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard g(a->lock);
      a->retired = false;
      a->fence = 0;
      a->idle_since = now;
    }
    std::lock_guard g(home->lock);
    home->free.push_back(std::move(a));
    p.free.fetch_add(1, std::memory_order_relaxed);
  }
}

// Every thread's free allocators idle for kIdleMs are let go (as a thread takes its allocators
// for a frame: a thread that records no more leaves its free ones to the others' looks).
void let_go_idle(uint64_t now) {
  Pool& p = pool();
  std::vector<std::shared_ptr<AllocatorHome>> homes;
  {
    std::lock_guard g(p.homes_lock);
    std::erase_if(p.homes, [](const std::weak_ptr<AllocatorHome>& h) { return h.expired(); });
    for (const std::weak_ptr<AllocatorHome>& h : p.homes) {
      if (auto home = h.lock()) homes.push_back(std::move(home));
    }
  }
  for (const std::shared_ptr<AllocatorHome>& home : homes) {
    std::vector<std::shared_ptr<HostAllocator>> gone;
    {
      std::lock_guard g(home->lock);
      // The oldest first: idle_since grows toward the back.
      size_t n = 0;
      while (n < home->free.size() && now - home->free[n]->idle_since >= kIdleMs) ++n;
      if (!n) continue;
      gone.assign(std::make_move_iterator(home->free.begin()), std::make_move_iterator(home->free.begin() + static_cast<ptrdiff_t>(n)));
      home->free.erase(home->free.begin(), home->free.begin() + static_cast<ptrdiff_t>(n));
    }
    p.free.fetch_sub(static_cast<int64_t>(gone.size()), std::memory_order_relaxed);
    p.idle_let_go.fetch_add(gone.size(), std::memory_order_relaxed);
  }
}

}  // namespace

HostAllocator::HostAllocator() { pool().alive.fetch_add(1, std::memory_order_relaxed); }
HostAllocator::~HostAllocator() { pool().alive.fetch_sub(1, std::memory_order_relaxed); }

AllocatorLease::AllocatorLease(AllocatorLease&& other) noexcept : a_(std::move(other.a_)), recording_(other.recording_) {
  other.recording_ = false;
}

AllocatorLease& AllocatorLease::operator=(AllocatorLease&& other) noexcept {
  if (this != &other) {
    drop();
    a_ = std::move(other.a_);
    recording_ = other.recording_;
    other.recording_ = false;
  }
  return *this;
}

void AllocatorLease::closed() {
  if (!a_ || !recording_) return;
  recording_ = false;
  std::lock_guard g(a_->lock);
  a_->recording = false;  // the lease itself still holds it: never idle here
}

void AllocatorLease::submitted(uint64_t fence) {
  if (!a_) return;
  bool idle;
  {
    std::lock_guard g(a_->lock);
    if (recording_) a_->recording = false;
    a_->fence = std::max(a_->fence, fence);
    --a_->leases;
    idle = idle_now(*a_);
  }
  recording_ = false;
  std::shared_ptr<HostAllocator> a = std::move(a_);
  if (idle) retire(std::move(a));
}

void AllocatorLease::drop() {
  if (!a_) return;
  bool idle;
  {
    std::lock_guard g(a_->lock);
    if (recording_) a_->recording = false;
    --a_->leases;
    idle = idle_now(*a_);
  }
  recording_ = false;
  std::shared_ptr<HostAllocator> a = std::move(a_);
  if (idle) retire(std::move(a));
}

AllocatorLease take_host_allocator(present::HostGpu* gpu) {
  AllocatorLease lease;
  if (!gpu) return lease;
  Pool& p = pool();
  Taken& t = t_taken;
  const uint64_t frame = frames_presented();
  const uint64_t now = GetTickCount64();
  if (t.frame != frame || now - t.since >= kIdleMs) {
    t.let_go();
    t.frame = frame;
    t.since = now;
    let_go_idle(now);
  }
  // One of this thread's for the frame that no list records from now: lists recorded one after
  // another share its memory.
  for (const std::shared_ptr<HostAllocator>& a : t.allocators) {
    std::lock_guard g(a->lock);
    if (a->recording || a->generation != gpu->generation) continue;
    a->recording = true;
    ++a->leases;
    lease.a_ = a;
    lease.recording_ = true;
    p.recordings.fetch_add(1, std::memory_order_relaxed);
    return lease;
  }
  sweep(gpu);
  if (!t.home) {
    t.home = std::make_shared<AllocatorHome>();
    std::lock_guard g(p.homes_lock);
    p.homes.push_back(t.home);
  }
  std::shared_ptr<HostAllocator> a;
  {
    std::lock_guard g(t.home->lock);
    while (!a && !t.home->free.empty()) {
      a = std::move(t.home->free.back());
      t.home->free.pop_back();
      p.free.fetch_sub(1, std::memory_order_relaxed);
      if (a->generation != gpu->generation) a.reset();  // made on a device since lost
    }
  }
  if (!a) {
    a = std::make_shared<HostAllocator>();
    if (FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a->allocator)))) return lease;
    a->generation = gpu->generation;
    a->home = t.home;
    p.made.fetch_add(1, std::memory_order_relaxed);
  }
  {
    std::lock_guard g(a->lock);
    a->taken = true;
    a->recording = true;
    a->leases = 1;
  }
  p.taken.fetch_add(1, std::memory_order_relaxed);
  p.recordings.fetch_add(1, std::memory_order_relaxed);
  t.allocators.push_back(a);
  lease.a_ = std::move(a);
  lease.recording_ = true;
  return lease;
}

void give_host_list(Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>&& list, uint32_t generation) {
  if (!list) return;
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> held = std::move(list);
  if (generation != present::gpu_generation()) return;  // made on a device since lost: let go
  Pool& p = pool();
  const uint64_t now = GetTickCount64();
  std::vector<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>> gone;  // released outside the lock
  std::lock_guard g(p.lists_lock);
  p.lists.push_back({std::move(held), generation, now});
  // The oldest given back are at the front.
  size_t n = 0;
  while (n < p.lists.size() && now - p.lists[n].since >= kIdleMs) ++n;
  if (n) {
    for (size_t k = 0; k < n; ++k) gone.push_back(std::move(p.lists[k].list));
    p.lists.erase(p.lists.begin(), p.lists.begin() + static_cast<ptrdiff_t>(n));
    p.lists_let_go.fetch_add(n, std::memory_order_relaxed);
  }
}

Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> take_host_list(uint32_t generation) {
  Pool& p = pool();
  std::lock_guard g(p.lists_lock);
  while (!p.lists.empty()) {
    Pool::FreeList f = std::move(p.lists.back());
    p.lists.pop_back();
    if (f.generation == generation) return std::move(f.list);
  }
  return nullptr;
}

std::string host_allocator_counts() {
  Pool& p = pool();
  size_t lists_free = 0;
  {
    std::lock_guard g(p.lists_lock);
    lists_free = p.lists.size();
  }
  char text[400];
  std::snprintf(text, sizeof text,
                "host lists free %zu (let go idle %llu); host allocators alive %lld (taken for the frame %lld, waiting for the GPU %lld, "
                "free %lld; made %llu, reset %llu, let go idle %llu; %llu recordings on them)",
                lists_free, static_cast<unsigned long long>(p.lists_let_go.load(std::memory_order_relaxed)),
                static_cast<long long>(p.alive.load(std::memory_order_relaxed)), static_cast<long long>(p.taken.load(std::memory_order_relaxed)),
                static_cast<long long>(p.waiting.load(std::memory_order_relaxed)), static_cast<long long>(p.free.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(p.made.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(p.resets.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(p.idle_let_go.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(p.recordings.load(std::memory_order_relaxed)));
  return text;
}

}  // namespace am::rt::d3d12x

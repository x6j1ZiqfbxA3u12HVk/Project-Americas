#pragma once
// The host's command allocators, shared by the lists a thread records one after another in a frame
// (docs/notes/memory-plan.md section 7).
//
// D3D12's rules (GDK: ID3D12CommandAllocator::Reset): an allocator backs any number of lists, one
// recording at a time; it is reset only once the GPU runs no list recorded from it; a closed list
// may be reset onto any allocator, its last submission still running or not. An allocator's memory
// grows with what is recorded from it and is kept, not given back, at its reset; AMD's driver keeps
// at least a 1 MiB chunk in RAM for each. One allocator per console list (1,179 of them in run 254,
// 1.2 GiB) is therefore replaced by one per recording thread and frame:
//
// * take_host_allocator: a lease on the first of this thread's allocators for the present frame
//   that no list is recording from, else on one of this thread's free ones, else on a new one.
// * The lease is held by the recording from host_begin until its work is submitted (the
//   submission's fence) or dropped (a reset, a lost device, a refused Close, its part or list gone).
// * Once the frame has moved on, an allocator no lease and no recording holds waits for the GPU to
//   pass its lists, is reset, and goes back to the free ones of the thread that made it (a busy
//   thread's high-water mark does not spread to the others), or is let go if that thread has ended.
//   A free one idle for a second is let go.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace am::rt::present {
struct HostGpu;
}

namespace am::rt::d3d12x {

struct AllocatorHome;

struct HostAllocator {
  HostAllocator();
  ~HostAllocator();
  HostAllocator(const HostAllocator&) = delete;
  HostAllocator& operator=(const HostAllocator&) = delete;

  Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
  uint32_t generation = 0;  // the device it was made on (present::gpu_generation)
  // ExecuteIndirect's arguments, copied from title memory on the GPU (list.cpp, indirect_arguments),
  // one after another for every list recorded from it; from the start again at its reset.
  Microsoft::WRL::ComPtr<ID3D12Resource> indirect;
  uint64_t indirect_used = 0;
  std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> indirect_retired;  // outgrown, kept until the reset
  // The shadows its lists used (native_make_tables) and their host queries: their places are not
  // given to another shadow, nor their buffers let go, until the GPU is past those lists (the reset).
  std::vector<std::shared_ptr<void>> keep;

  // The pool's (host_allocators.cpp), under `lock`.
  std::mutex lock;
  uint32_t leases = 0;     // recordings from it since its reset, not yet submitted or dropped
  bool recording = false;  // one of them is recording now
  bool taken = false;      // among a thread's allocators for the frame: lists may still record from it
  bool retired = false;    // given back: waiting for the GPU, then reset
  uint64_t fence = 0;      // the latest submission of a list recorded from it
  uint64_t idle_since = 0;  // when it went back to its thread's free ones (GetTickCount64)
  std::weak_ptr<AllocatorHome> home;  // the free ones of the thread that made it
};

// What a host recording holds of the allocator it records from (see above). Moved with the
// recording's host list (a part cut at a wait, a held queue's work); given back by `submitted`,
// `drop`, or its destruction.
class AllocatorLease {
 public:
  AllocatorLease() = default;
  AllocatorLease(AllocatorLease&& other) noexcept;
  AllocatorLease& operator=(AllocatorLease&& other) noexcept;
  AllocatorLease(const AllocatorLease&) = delete;
  AllocatorLease& operator=(const AllocatorLease&) = delete;
  ~AllocatorLease() { drop(); }

  explicit operator bool() const { return a_ != nullptr; }
  HostAllocator* get() const { return a_.get(); }
  HostAllocator* operator->() const { return a_.get(); }

  // The recording was closed: another list may record from the allocator.
  void closed();
  // Its work was submitted, the GPU past it at `fence`: given back.
  void submitted(uint64_t fence);
  // Never to run (reset, refused, or made on a device since lost): given back.
  void drop();

 private:
  friend AllocatorLease take_host_allocator(present::HostGpu* gpu);
  std::shared_ptr<HostAllocator> a_;
  bool recording_ = false;
};

// A lease for a recording that begins now on this thread (empty if no allocator could be made).
AllocatorLease take_host_allocator(present::HostGpu* gpu);

// The host's command lists, shared the same way: a D3D12 list may be reset onto any allocator once
// it has been executed (or will never be), so one is held only from its recording to its
// submission. AMD's driver keeps half a MiB to a MiB of RAM for each list (run 255: 1,158 lists,
// one or more for each console list, 658 MiB). One free for a second is let go, as the allocators
// are: run 256 made 4,128 lists so and held 133 MiB; run 258 kept every free one, made 324 and held
// 330 MiB at the same point, at the same frame rate (run 256's late slowdown was its scene: runs 255
// and 258 show it too).
// A closed list, executed or never to be, made on the device of `generation`.
void give_host_list(Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>&& list, uint32_t generation);
// A free list of the device of `generation` to reset and record into, or null (make one).
Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> take_host_list(uint32_t generation);

// For the memory owners line: the allocators alive and where they are, and the free lists.
std::string host_allocator_counts();

}  // namespace am::rt::d3d12x

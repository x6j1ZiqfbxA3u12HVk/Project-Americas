#pragma once

#include <string>

// The host's D3D12 device (a new one replaces it after a loss: reattach, below): the graphics
// back end records into it and the presenter shows through it. Made on first use on the
// high-performance adapter; nullptr when the PC has no D3D12 GPU (frames are then counted but
// not drawn).
//
// Console commands go to it as they are made (each console call becomes the host call that does
// the same), and shaders arrive compiled ahead of time: there is no translation while the game
// runs.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace am::rt::present {

struct HostGpu {
  Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;  // direct: the console's queues all submit here
  Microsoft::WRL::ComPtr<ID3D12Fence> fence;

  // Signals the fence after the work submitted so far; returns the value.
  uint64_t signal();
  // Submits `lists` and signals after them, in one step; returns the value.
  uint64_t submit(UINT count, ID3D12CommandList* const* lists);
  // The same, with `after` given the queue right after the lists, before any other submission (its
  // queue calls, such as tile mappings, run behind these lists and ahead of anything later).
  uint64_t submit_then(UINT count, ID3D12CommandList* const* lists, const std::function<void(ID3D12CommandQueue*)>& after);
  bool done(uint64_t value) const { return fence->GetCompletedValue() >= value; }
  void wait(uint64_t value);
  void wait_idle() { wait(signal()); }
  // At most `ms`: false when the GPU has not reached `value` by then (diagnostics that run on the
  // present thread must not stall the run: what the GPU waits for may come from that thread).
  bool wait_for(uint64_t value, unsigned ms);

  std::mutex submit_lock;  // queue submissions and their fence values stay in order
  uint32_t generation = 0;  // which device this is: 0 the first, +1 at each reattach

  // AMERICAS_GPU_BUSY=1 (diagnosis): each submission between two timestamps, the GPU's busy time
  // (the submissions' spans less the gaps between them, the queue running one after another)
  // logged every 5 s, without timing each call (AMERICAS_GPU_TIMING, which keeps calls from
  // overlapping). Under submit_lock.
  struct Busy;
  Busy* busy = nullptr;
  void execute(UINT count, ID3D12CommandList* const* lists);  // ExecuteCommandLists, stamped when on
  void busy_signalled(uint64_t value);                        // the submission's fence value
  void busy_read(Busy* b);                                    // the finished submissions' spans added
  // AMERICAS_GPU_BUSY: the GPU's busy time (ms) in the submissions it finished since the last take
  // (the lab: a replayed frame's GPU time, the gaps between its submissions left out); -1 when off.
  double take_busy_ms();

  uint64_t next_ = 1;  // the next fence value (a reattached device's fence continues from here)
};

// The current device: after a lost device it is replaced by a new one (reattach), so callers
// fetch it again rather than keep it.
HostGpu* host_gpu();

// Reattach: after a lost device (a GPU timeout or page fault), a new device is made on the same
// adapter (ID3D12DeviceFactory, not the process's device singleton, which would hand back the
// lost one while anything still references it) and the back end's host objects are made again
// as they are needed: the title's GPU memory is host memory (windows over it), so only caches
// are lost (textures, targets, pipelines, lists), and render targets are drawn again each frame.
// AMERICAS_REATTACH=1: on (off by default while it is being completed: frames are then counted
// but not shown after a loss, as before).
//
// Host work (recording into host lists, submitting, presenting, making host objects) runs in a
// GpuUse scope. A reattach stops new host work (ok() false: skip it), waits for the scopes that
// began before the loss to end, has each part of the back end forget its host objects
// (on_gpu_reattach, lower order first), then makes the new device. Scopes nest.
class GpuUse {
 public:
  GpuUse();
  ~GpuUse();
  GpuUse(const GpuUse&) = delete;
  GpuUse& operator=(const GpuUse&) = delete;
  bool ok() const { return ok_; }

 private:
  bool ok_ = false;
  bool counted_ = false;  // in its thread's count (reattach on)
};
// The device's generation (HostGpu::generation of the current one): objects made for an older
// one are not used.
uint32_t gpu_generation();
// A loss is known and the new device not made yet: host work is skipped.
bool gpu_lost();
// Whether a lost device is replaced (AMERICAS_REATTACH, above): else a loss is for good.
bool gpu_reattach_on();
void set_gpu_reattach(bool on);  // tests: on or off whatever AMERICAS_REATTACH says
// Where a loss is seen (a submission, a present): the report, then a reattach (once per device).
void note_gpu_lost(ID3D12Device* device);
// What a part of the back end forgets at a reattach: its host objects (released or abandoned),
// to be made again on the new device as they are needed. Called with no GpuUse scope open.
void on_gpu_reattach(int order, void (*forget)());

// A host object made once per device (a fixed pipeline, a root signature): made on first use and
// again on first use after a reattach. The one made for an older device is abandoned, not
// released (lists recorded with it may still be referenced while the reattach completes).
template <class T>
class OncePerDevice {
 public:
  template <class Make>
  T get(Make&& make) {
    const uint32_t now = gpu_generation() + 1;
    if (made_.load(std::memory_order_acquire) == now) return value_;
    std::lock_guard<std::mutex> guard(lock_);
    if (made_.load(std::memory_order_relaxed) != now) {
      value_ = make();
      made_.store(now, std::memory_order_release);
    }
    return value_;
  }

 private:
  std::mutex lock_;
  std::atomic<uint32_t> made_{0};
  T value_{};
};

// The card's own memory as the system counts it (D3DKMTQueryStatistics: the figures Task Manager
// shows): the size of its local segments and what every process holds resident in them. DXGI's
// budget is not that room: it does not subtract what other processes hold (2026-12-09, idle
// desktop: segment 15.87 GiB, 1.20 GiB resident for others, a new process's budget 15.09 GiB).
// False when there is no device or the system does not say.
bool card_memory(uint64_t& size, uint64_t& resident);

// AMERICAS_D3D12_DRED: D3D12's device-removed data (breadcrumbs, page faults) is kept, and
// written to the log when the device is lost.
bool dred_enabled();
// AMERICAS_D3D12_GBV: D3D12's GPU-based validation (with the debug layer), "all" or a comma list
// of program marker prefixes whose lists are validated (gbv_program_wanted, gbv_validate_list):
// each descriptor access of theirs is checked and a bad one skipped and reported in the log.
const std::string& gbv_programs();
bool gbv_program_wanted(const std::string& marker);
void gbv_validate_list(ID3D12GraphicsCommandList* list);
void report_device_removed(ID3D12Device* device);
// Names the `nth` dispatch recorded in a host command list (set by the D3D12.X layer), for the
// device-lost report, found by the list's debug name (DRED reports a reset list's address as 0).
using DispatchNamer = std::string (*)(const std::string& list_name, uint32_t nth);
void set_dispatch_namer(DispatchNamer namer);
// The same for a list's ExecuteIndirect operations (the nth of the list's), and its DispatchMesh.
void set_indirect_namer(DispatchNamer namer);
void set_mesh_namer(DispatchNamer namer);
// And its DrawInstanced and DrawIndexedInstanced operations (DRED keeps no marker text here).
void set_draw_namers(DispatchNamer draws, DispatchNamer indexed_draws);
// What the host shows of the memory a root view at title address `title` reads (the operation
// DRED stopped at names its root views "title 0x..."): set by the D3D12.X layer.
using ReachNamer = std::string (*)(uint64_t title);
void set_reach_namer(ReachNamer namer);
// What a page fault's GPU address lies in or next to among the host's own objects (heaps of
// descriptors, windows, the mirror): set by the D3D12.X layer, asked once at a loss.
using FaultNamer = std::string (*)(uint64_t gpu_address);
void set_fault_namer(FaultNamer namer);
// The programs of the submissions the GPU had not finished, host fence values (completed, last]:
// for the device-lost report (set by the D3D12.X layer).
using UnfinishedNamer = std::string (*)(uint64_t completed, uint64_t last);
void set_unfinished_namer(UnfinishedNamer namer);
// The time of day as hh:mm:ss.mmm (log lines that must line up with Windows' own records).
std::string wall_clock();
// More for the device-lost report, after DRED's (the D3D12.X layer's diagnosis traces): each
// reporter set is called, in the order set (up to 8).
using LossReporter = void (*)();
void set_loss_reporter(LossReporter reporter);
// The indirect trace's calls DRED's markers named near where the GPU stopped ("trace N").
std::vector<uint64_t> dred_named_traces();

}  // namespace am::rt::present

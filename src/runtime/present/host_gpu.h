#pragma once

#include <string>

// The host's D3D12 device, one per process: the graphics back end records into it and the
// presenter shows through it. Made on first use on the high-performance adapter; nullptr when
// the PC has no D3D12 GPU (frames are then counted but not drawn).
//
// Console commands go to it as they are made (each console call becomes the host call that does
// the same), and shaders arrive compiled ahead of time: there is no translation while the game
// runs.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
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
  bool done(uint64_t value) const { return fence->GetCompletedValue() >= value; }
  void wait(uint64_t value);
  void wait_idle() { wait(signal()); }
  // At most `ms`: false when the GPU has not reached `value` by then (diagnostics that run on the
  // present thread must not stall the run: what the GPU waits for may come from that thread).
  bool wait_for(uint64_t value, unsigned ms);

  std::mutex submit_lock;  // queue submissions and their fence values stay in order

 private:
  uint64_t next_ = 1;
};

HostGpu* host_gpu();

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
// device-lost report.
using DispatchNamer = std::string (*)(const void* list, uint32_t nth);
void set_dispatch_namer(DispatchNamer namer);
// The same for a list's ExecuteIndirect operations (the nth of the list's).
void set_indirect_namer(DispatchNamer namer);
// The same for a list's DispatchMesh operations, found by the list's debug name (DRED reports a
// reset list's address as 0).
using NameNamer = std::string (*)(const std::string& list_name, uint32_t nth);
void set_mesh_namer(NameNamer namer);
// More for the device-lost report, after DRED's (the D3D12.X layer's diagnosis traces).
using LossReporter = void (*)();
void set_loss_reporter(LossReporter reporter);
// The indirect trace's calls DRED's markers named near where the GPU stopped ("trace N").
std::vector<uint64_t> dred_named_traces();

}  // namespace am::rt::present

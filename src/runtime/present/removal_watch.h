#pragma once

// AMERICAS_FIND_REMOVAL (diagnosis): which host call removed the device.
//
// D3D12 calls that return nothing (views, samplers, descriptor copies, tile mappings) report bad
// arguments only by removing the device: the removed reason DXGI_ERROR_INVALID_CALL is the
// driver refusing a call's arguments (D3D12Core's text for it: "Removing device due to
// driver-reported app error"). Recording calls report theirs at the list's Close instead. With the
// switch on, the removed reason is read after each such call and around each submission, and the
// first call that finds the device gone is logged with its arguments, and the last call that
// found it whole. Off by default: each read is a kernel call (0.74 us on this PC, 2026-12-09).

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <string>

namespace am::rt::present {

bool find_removal_on();
// Logs once per device: `call` found the device removed; `args` are its arguments.
void note_removed_by(ID3D12Device* device, const char* call, const std::string& args);
void note_whole(const char* call);

inline ID3D12Device* raw_device(ID3D12Device* d) { return d; }
template <class T>
inline ID3D12Device* raw_device(const Microsoft::WRL::ComPtr<T>& d) {
  return d.Get();
}

// After a call that returns nothing: `args()` (text) is evaluated only when the device is gone.
template <class Device, class Args>
inline void check_removed(const Device& device, const char* call, Args&& args) {
  if (!find_removal_on()) return;
  ID3D12Device* d = raw_device(device);
  if (!d) return;
  if (FAILED(d->GetDeviceRemovedReason())) {
    note_removed_by(d, call, args());
  } else {
    note_whole(call);
  }
}
// The same after a queue's call (UpdateTileMappings).
template <class Args>
inline void check_queue_removed(ID3D12CommandQueue* queue, const char* call, Args&& args) {
  if (!find_removal_on() || !queue) return;
  Microsoft::WRL::ComPtr<ID3D12Device> d;
  if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d)))) check_removed(d, call, args);
}

// Arguments as text, for check_removed.
std::string describe_resource(ID3D12Resource* r);
std::string describe_srv(ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v);
std::string describe_uav(ID3D12Resource* r, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v);
std::string describe_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC* v);
std::string describe_sampler(const D3D12_SAMPLER_DESC& s);
std::string describe_rtv(ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* v);
std::string describe_dsv(ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* v);
std::string describe_copy(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from, D3D12_DESCRIPTOR_HEAP_TYPE type);
std::string describe_tiles(ID3D12Resource* r, UINT regions, const D3D12_TILED_RESOURCE_COORDINATE* coords,
                           const D3D12_TILE_REGION_SIZE* sizes, ID3D12Heap* heap, UINT ranges, const D3D12_TILE_RANGE_FLAGS* flags,
                           const UINT* starts, const UINT* counts);
std::string describe_lists(UINT count, ID3D12CommandList* const* lists);

}  // namespace am::rt::present

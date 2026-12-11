// am-shaders pso <compute dxil>: a lab measure of what this PC's D3D12 driver makes of one compute
// program (the lifted 24ea80d5, which AMD's compiler crashed on in the prebuild). Its bindings,
// read with dxcompiler's reflection, become a root signature of one descriptor table each (the
// heaps directly indexed, as the lifted programs index them); then CreateComputePipelineState on
// the default adapter, timed. The driver's own shader cache answers a program it compiled before:
// a second measure of the same bytes is not a compile.
// dxcapi.h needs the COM base types, which WIN32_LEAN_AND_MEAN leaves out of windows.h.
#undef WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "host/dxc.h"

namespace am::tools {

using Microsoft::WRL::ComPtr;

int pso(const std::wstring& path) {
  std::ifstream f(path, std::ios::binary);
  const std::vector<char> code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (code.empty()) {
    std::fprintf(stderr, "cannot read the program\n");
    return 1;
  }
  const host::DxcInfo dxc = host::probe_dxc();
  if (!dxc.found) {
    std::fprintf(stderr, "%s\n", dxc.error.c_str());
    return 1;
  }
  HMODULE module = LoadLibraryExW((dxc.dir / L"dxcompiler.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  auto create = module ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance")) : nullptr;
  ComPtr<IDxcUtils> utils;
  ComPtr<IDxcContainerReflection> container;
  if (!create || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) || FAILED(create(CLSID_DxcContainerReflection, IID_PPV_ARGS(&container)))) {
    std::fprintf(stderr, "no dxcompiler reflection\n");
    return 1;
  }
  ComPtr<IDxcBlobEncoding> blob;
  utils->CreateBlob(code.data(), static_cast<UINT32>(code.size()), DXC_CP_ACP, &blob);
  UINT32 part = 0;
  ComPtr<ID3D12ShaderReflection> reflection;
  if (FAILED(container->Load(blob.Get())) || FAILED(container->FindFirstPartKind(DXC_PART_DXIL, &part)) ||
      FAILED(container->GetPartReflection(part, IID_PPV_ARGS(&reflection)))) {
    std::fprintf(stderr, "no reflection of the program\n");
    return 1;
  }
  D3D12_SHADER_DESC sd{};
  reflection->GetDesc(&sd);
  std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
  for (UINT k = 0; k < sd.BoundResources; ++k) {
    D3D12_SHADER_INPUT_BIND_DESC b{};
    reflection->GetResourceBindingDesc(k, &b);
    D3D12_DESCRIPTOR_RANGE1 r{};
    switch (b.Type) {
      case D3D_SIT_CBUFFER: r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV; break;
      case D3D_SIT_SAMPLER: r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; break;
      case D3D_SIT_UAV_RWTYPED:
      case D3D_SIT_UAV_RWSTRUCTURED:
      case D3D_SIT_UAV_RWBYTEADDRESS:
      case D3D_SIT_UAV_APPEND_STRUCTURED:
      case D3D_SIT_UAV_CONSUME_STRUCTURED:
      case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
      case D3D_SIT_UAV_FEEDBACKTEXTURE: r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; break;
      default: r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; break;
    }
    r.NumDescriptors = b.BindCount ? b.BindCount : UINT_MAX;
    r.BaseShaderRegister = b.BindPoint;
    r.RegisterSpace = b.Space;
    r.Flags = r.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? D3D12_DESCRIPTOR_RANGE_FLAG_NONE : D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    ranges.push_back(r);
  }
  std::vector<D3D12_ROOT_PARAMETER1> params(ranges.size());
  for (size_t k = 0; k < ranges.size(); ++k) {
    params[k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[k].DescriptorTable = {1, &ranges[k]};
    params[k].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
  rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  // One root constant the program never reads, in a space of this moment: the driver's cache of
  // compiled pipelines cannot answer for it, so each call measures a compile.
  D3D12_ROOT_PARAMETER1 fresh{};
  fresh.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  fresh.Constants = {0, static_cast<UINT>(GetTickCount64() % 0x7FFFFFFFull), 1};
  fresh.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  params.push_back(fresh);
  rd.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                 D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
  ComPtr<ID3DBlob> serialized, errors;
  if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &serialized, &errors))) {
    std::fprintf(stderr, "root signature: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
    std::fprintf(stderr, "no D3D12 device\n");
    return 1;
  }
  ComPtr<ID3D12RootSignature> root;
  HRESULT hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root));
  if (FAILED(hr)) {
    std::fprintf(stderr, "CreateRootSignature 0x%08lx\n", static_cast<unsigned long>(hr));
    return 1;
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root.Get();
  d.CS = {code.data(), code.size()};
  ComPtr<ID3D12PipelineState> state;
  std::printf("%zu bytes, %u bindings: compiling\n", code.size(), sd.BoundResources);
  std::fflush(stdout);
  const auto t0 = std::chrono::steady_clock::now();
  hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&state));
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  // The driver compiles in this process: its peak is the compile's memory (and the little before it).
  PROCESS_MEMORY_COUNTERS pmc{};
  pmc.cb = sizeof pmc;
  GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
  std::printf("CreateComputePipelineState 0x%08lx in %.1f s, peak memory %.0f MiB\n", static_cast<unsigned long>(hr), s,
              static_cast<double>(pmc.PeakWorkingSetSize) / 1048576.0);
  return FAILED(hr) ? 1 : 0;
}

}  // namespace am::tools

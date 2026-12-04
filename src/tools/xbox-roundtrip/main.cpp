// xbox-roundtrip: our DXIL through the console's own shader compiler, for the decompile's proof
// (docs/notes/decompile.md). A lab tool only (user, 2026-12-04): it drives the GDK's PC-side
// Direct3D 12.x device (d3d12_xs.dll -> xgs12_pc_xs.dll -> xbsc_xs.dll -> newbe_xs.dll), the
// documented way to precompile pipelines offline (GDKX pages "SerializeComputePipelineStateX",
// "Graphics PSO overview"); the game build never uses it.
//
//   xbox-roundtrip compute <dxil container> <out.bin> [<root signature blob>]
//
// Creates the compute pipeline from the container (its root signature: the container's own RTS0
// part, or the blob given), serializes it, and writes the shader's GPU instructions
// (D3D12XBOX_SERIALIZE_SHADER::pGpuInstructions) to <out.bin>; the metadata goes to
// <out.bin>.meta. The console program's first 24 bytes hold the DXIL's hash, so a comparison with
// the game's program starts after them.

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "d3d12_xs.h"

namespace {

std::vector<char> read_file(const wchar_t* path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool write_blob(const std::wstring& path, ID3DBlob* blob) {
  std::ofstream f(path, std::ios::binary);
  if (!f) return false;
  if (blob) f.write(static_cast<const char*>(blob->GetBufferPointer()), static_cast<std::streamsize>(blob->GetBufferSize()));
  return static_cast<bool>(f);
}

int fail(const char* what, HRESULT hr) {
  std::fprintf(stderr, "xbox-roundtrip: %s failed (0x%08lx)\n", what, static_cast<unsigned long>(hr));
  return 1;
}

int compute(const wchar_t* dxil_path, const wchar_t* out_path, const wchar_t* rs_path) {
  const std::vector<char> dxil = read_file(dxil_path);
  if (dxil.empty()) {
    std::fprintf(stderr, "xbox-roundtrip: cannot read %ls\n", dxil_path);
    return 1;
  }
  const std::vector<char> rs = rs_path ? read_file(rs_path) : dxil;
  ID3D12Device* device = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_GRAPHICS_PPV_ARGS(&device));
  if (FAILED(hr)) return fail("D3D12CreateDevice", hr);
  ID3D12RootSignature* root = nullptr;
  hr = device->CreateRootSignature(0, rs.data(), rs.size(), IID_GRAPHICS_PPV_ARGS(&root));
  if (FAILED(hr)) return fail("CreateRootSignature", hr);
  D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root;
  desc.CS = {dxil.data(), dxil.size()};
  ID3D12PipelineState* pso = nullptr;
  hr = device->CreateComputePipelineState(&desc, IID_GRAPHICS_PPV_ARGS(&pso));
  if (FAILED(hr)) return fail("CreateComputePipelineState", hr);
  D3D12XBOX_SERIALIZE_COMPUTE_PIPELINE_STATE out{};
  hr = device->SerializeComputePipelineStateX(pso, D3D12XBOX_SERIALIZE_FLAGS_NONE, &out);
  if (FAILED(hr)) return fail("SerializeComputePipelineStateX", hr);
  if (!out.CS.pGpuInstructions) {
    std::fprintf(stderr, "xbox-roundtrip: no GPU instructions for CS\n");
    return 1;
  }
  if (!write_blob(out_path, out.CS.pGpuInstructions) || !write_blob(std::wstring(out_path) + L".meta", out.CS.pMetaData)) {
    std::fprintf(stderr, "xbox-roundtrip: cannot write %ls\n", out_path);
    return 1;
  }
  std::printf("CS: %zu bytes of GPU instructions, %zu of metadata\n", out.CS.pGpuInstructions->GetBufferSize(),
              out.CS.pMetaData ? out.CS.pMetaData->GetBufferSize() : size_t{0});
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  // The PC-side device and the compiler it loads live in the GDK's devpctools folder (delay
  // loaded: found there, not next to this program).
  SetDllDirectoryW(AM_GDKX_DEVPC_BIN);
  if (argc >= 4 && std::wstring(argv[1]) == L"compute") return compute(argv[2], argv[3], argc >= 5 ? argv[4] : nullptr);
  std::fprintf(stderr, "usage: xbox-roundtrip compute <dxil container> <out.bin> [<root signature blob>]\n");
  return 2;
}

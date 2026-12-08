// xbox-roundtrip: our DXIL through the console's own shader compiler, for the decompile's proof
// (docs/notes/decompile.md). A lab tool only (user, 2026-12-04): it drives the GDK's PC-side
// Direct3D 12.x device (d3d12_xs.dll -> xgs12_pc_xs.dll -> xbsc_xs.dll -> newbe_xs.dll), the
// documented way to precompile pipelines offline (GDKX pages "SerializeComputePipelineStateX",
// "SerializeGraphicsPipelineStateX", "Graphics PSO overview"); the game build never uses it.
//
//   xbox-roundtrip compute <dxil container> <out.bin> [<root signature blob>]
//
// Creates the compute pipeline from the container (its root signature: the container's own RTS0
// part, or the blob given), serializes it, and writes the shader's GPU instructions
// (D3D12XBOX_SERIALIZE_SHADER::pGpuInstructions) to <out.bin>; the metadata goes to
// <out.bin>.meta. The console program's first 24 bytes hold the DXIL's hash, so a comparison with
// the game's program starts after them.
//
//   xbox-roundtrip graphics <vs container | -> <ps container | -> <out prefix> [<root signature blob | ->]
//                  [--input auto | none | <element>;...] [--rtv <format>,...] [--dsv <format>]
//                  [--topology point | line | triangle | patch] [--ngg] [--blend] [--so <entry>;...]
//
// Creates a graphics pipeline (VS and PS; '-' leaves a stage out), serializes it
// (SerializeGraphicsPipelineStateX) and writes each hardware stage's GPU instructions the
// compiler made to <out prefix>.<stage>.bin (vs, ps, fs: the fetch shader the input layout makes,
// gs, es, hs, ls) with its metadata beside it (.meta). The root signature: the blob given, else
// the VS container's RTS0 part, else the PS's. The pipeline settings that can change the code
// (docs/notes/decompile-vs.md says which do):
//   --input    the input layout. auto (default): one element per input of the VS's signature
//              (ISG1) that is not a system value, in slot 0, appended, as 32-bit components of
//              the signature's type and width. none: no input layout. Else elements
//              `SEMANTIC:index:format[:slot[:offset[:instance step]]]` separated by ';' (offset
//              'a' or absent: appended; an instance step makes the slot per instance).
//   --rtv      render target formats (DXGI names without DXGI_FORMAT_, or numbers). Default: one
//              per SV_Target the PS writes, R16G16B16A16_FLOAT (integer targets too: the packed
//              f16 export dxc's own precompile makes for every target); none without a PS.
//   --dsv      the depth format (default: D32_FLOAT where the PS writes SV_Depth, else none);
//              depth testing is on when one is set.
//   --topology the primitive topology type (default triangle).
//   --ngg      D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG (the VS as a primitive shader).
//   --blend    blending (src alpha, inv src alpha) on every render target.
//   --so       stream output entries `stream:SEMANTIC:index:start:count:slot` separated by ';'
//              (strides: each slot's components times 4; rasterized stream 0).
//
//   xbox-roundtrip mesh <ms container> <ps container | -> <out prefix> [<root signature blob | ->] [--rtv <format>,...]
//
// A mesh pipeline (GDKX "Mesh Shader pipeline" pages, features\graphics\newfeatures\ms; made as
// D3D12 makes one: a pipeline state stream with MS and PS, ID3D12Device2::CreatePipelineState),
// serialized the same way. The console runs a mesh program as a primitive shader (the GDK's dump:
// hw stage PRS, pipeline NGG); the serialized state has no MS member, so every stage it made is
// written as for graphics, and the stage that holds the mesh program (the first of GS, VS, ES
// present) also as <out prefix>.ms.bin. Render targets as for graphics (from the PS).

#include <windows.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "d3d12_xs.h"

namespace {

// The PC-side device aborts (exit code 3, no message) on a pipeline it finds invalid, e.g. a PS
// input signature that does not match the VS's outputs, or stream output without the root
// signature's ALLOW_STREAM_OUTPUT: say which call it was.
const char* g_step = "start";
extern "C" void on_abort(int) {
  std::fprintf(stderr, "xbox-roundtrip: the device aborted in %s (an invalid pipeline or root signature?)\n", g_step);
  std::fflush(stderr);
  std::_Exit(3);
}

// The device's messages go to OutputDebugString, which raises DBG_PRINTEXCEPTION_C where no
// debugger is attached: shown on stderr, so a refusal says why.
LONG CALLBACK on_debug_string(EXCEPTION_POINTERS* e) {
  const EXCEPTION_RECORD* r = e->ExceptionRecord;
  if (r->ExceptionCode == DBG_PRINTEXCEPTION_C && r->NumberParameters >= 2) {
    // Only errors and warnings (not the driver's banner).
    const std::string text(reinterpret_cast<const char*>(r->ExceptionInformation[1]), static_cast<size_t>(r->ExceptionInformation[0]));
    if ((text.find("ERROR") != std::string::npos || text.find("WARNING") != std::string::npos) &&
        text.find("can be filtered") == std::string::npos) {
      std::fprintf(stderr, "%s", text.c_str());
      std::fflush(stderr);
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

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

// --- graphics ---------------------------------------------------------------------------------

uint32_t u32(const std::vector<char>& d, size_t at) {
  uint32_t v = 0;
  if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4);
  return v;
}

// A DXBC container's part by its four-character code (empty: none).
std::vector<char> find_part(const std::vector<char>& c, const char* fourcc) {
  if (c.size() < 32 || std::memcmp(c.data(), "DXBC", 4) != 0) return {};
  const uint32_t count = u32(c, 28);
  for (uint32_t k = 0; k < count; ++k) {
    const size_t at = u32(c, 32 + size_t{k} * 4);
    if (at + 8 > c.size()) return {};
    const uint32_t size = u32(c, at + 4);
    if (std::memcmp(c.data() + at, fourcc, 4) == 0 && at + 8 + size <= c.size()) {
      return {c.begin() + static_cast<ptrdiff_t>(at + 8), c.begin() + static_cast<ptrdiff_t>(at + 8 + size)};
    }
  }
  return {};
}

// ISG1 / OSG1 (as stage_io.cpp reads them): count, 8, then 32-byte elements: stream, name offset,
// semantic index, system value, component type (1 uint, 2 sint, 3 float), register, mask,
// precision.
struct SigElement {
  std::string semantic;
  uint32_t index = 0, system_value = 0, type = 0, reg = 0, mask = 0;
};
std::vector<SigElement> signature(const std::vector<char>& container, const char* fourcc) {
  std::vector<SigElement> out;
  const std::vector<char> d = find_part(container, fourcc);
  const uint32_t count = u32(d, 0);
  for (uint32_t k = 0; k < count && k < 128; ++k) {
    const size_t at = 8 + size_t{k} * 32;
    if (at + 32 > d.size()) break;
    SigElement e;
    for (size_t i = u32(d, at + 4); i < d.size() && d[i]; ++i) e.semantic += d[i];
    e.index = u32(d, at + 8);
    e.system_value = u32(d, at + 12);
    e.type = u32(d, at + 16);
    e.reg = u32(d, at + 20);
    e.mask = u32(d, at + 24) & 0xF;
    out.push_back(e);
  }
  return out;
}

struct FormatName {
  const char* name;
  DXGI_FORMAT format;
};
const FormatName kFormats[] = {
    {"R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT}, {"R32G32B32A32_UINT", DXGI_FORMAT_R32G32B32A32_UINT},
    {"R32G32B32A32_SINT", DXGI_FORMAT_R32G32B32A32_SINT},   {"R32G32B32_FLOAT", DXGI_FORMAT_R32G32B32_FLOAT},
    {"R32G32B32_UINT", DXGI_FORMAT_R32G32B32_UINT},         {"R32G32B32_SINT", DXGI_FORMAT_R32G32B32_SINT},
    {"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT}, {"R16G16B16A16_UNORM", DXGI_FORMAT_R16G16B16A16_UNORM},
    {"R16G16B16A16_UINT", DXGI_FORMAT_R16G16B16A16_UINT},   {"R16G16B16A16_SNORM", DXGI_FORMAT_R16G16B16A16_SNORM},
    {"R16G16B16A16_SINT", DXGI_FORMAT_R16G16B16A16_SINT},   {"R32G32_FLOAT", DXGI_FORMAT_R32G32_FLOAT},
    {"R32G32_UINT", DXGI_FORMAT_R32G32_UINT},               {"R32G32_SINT", DXGI_FORMAT_R32G32_SINT},
    {"R10G10B10A2_UNORM", DXGI_FORMAT_R10G10B10A2_UNORM},   {"R10G10B10A2_UINT", DXGI_FORMAT_R10G10B10A2_UINT},
    {"R11G11B10_FLOAT", DXGI_FORMAT_R11G11B10_FLOAT},       {"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM},
    {"R8G8B8A8_UNORM_SRGB", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}, {"R8G8B8A8_UINT", DXGI_FORMAT_R8G8B8A8_UINT},
    {"R8G8B8A8_SNORM", DXGI_FORMAT_R8G8B8A8_SNORM},         {"R8G8B8A8_SINT", DXGI_FORMAT_R8G8B8A8_SINT},
    {"R16G16_FLOAT", DXGI_FORMAT_R16G16_FLOAT},             {"R16G16_UNORM", DXGI_FORMAT_R16G16_UNORM},
    {"R16G16_UINT", DXGI_FORMAT_R16G16_UINT},               {"R16G16_SNORM", DXGI_FORMAT_R16G16_SNORM},
    {"R16G16_SINT", DXGI_FORMAT_R16G16_SINT},               {"D32_FLOAT", DXGI_FORMAT_D32_FLOAT},
    {"R32_FLOAT", DXGI_FORMAT_R32_FLOAT},                   {"R32_UINT", DXGI_FORMAT_R32_UINT},
    {"R32_SINT", DXGI_FORMAT_R32_SINT},                     {"D24_UNORM_S8_UINT", DXGI_FORMAT_D24_UNORM_S8_UINT},
    {"R8G8_UNORM", DXGI_FORMAT_R8G8_UNORM},                 {"R8G8_UINT", DXGI_FORMAT_R8G8_UINT},
    {"R8G8_SNORM", DXGI_FORMAT_R8G8_SNORM},                 {"R8G8_SINT", DXGI_FORMAT_R8G8_SINT},
    {"R16_FLOAT", DXGI_FORMAT_R16_FLOAT},                   {"D16_UNORM", DXGI_FORMAT_D16_UNORM},
    {"R16_UNORM", DXGI_FORMAT_R16_UNORM},                   {"R16_UINT", DXGI_FORMAT_R16_UINT},
    {"R16_SNORM", DXGI_FORMAT_R16_SNORM},                   {"R16_SINT", DXGI_FORMAT_R16_SINT},
    {"R8_UNORM", DXGI_FORMAT_R8_UNORM},                     {"R8_UINT", DXGI_FORMAT_R8_UINT},
    {"R8_SNORM", DXGI_FORMAT_R8_SNORM},                     {"R8_SINT", DXGI_FORMAT_R8_SINT},
    {"A8_UNORM", DXGI_FORMAT_A8_UNORM},                     {"B5G6R5_UNORM", DXGI_FORMAT_B5G6R5_UNORM},
    {"B8G8R8A8_UNORM", DXGI_FORMAT_B8G8R8A8_UNORM},         {"B8G8R8A8_UNORM_SRGB", DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
    {"D32_FLOAT_S8X24_UINT", DXGI_FORMAT_D32_FLOAT_S8X24_UINT}, {"R9G9B9E5_SHAREDEXP", DXGI_FORMAT_R9G9B9E5_SHAREDEXP},
};

bool parse_format(const std::string& s, DXGI_FORMAT& out) {
  if (!s.empty() && s[0] >= '0' && s[0] <= '9') {
    out = static_cast<DXGI_FORMAT>(std::strtoul(s.c_str(), nullptr, 0));
    return true;
  }
  for (const FormatName& f : kFormats) {
    if (s == f.name) {
      out = f.format;
      return true;
    }
  }
  std::fprintf(stderr, "xbox-roundtrip: unknown format %s\n", s.c_str());
  return false;
}

// 32-bit components of a signature type (1 uint, 2 sint, else float), `n` of them.
DXGI_FORMAT format_32(uint32_t type, uint32_t n) {
  static const DXGI_FORMAT f[3][4] = {
      {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT},
      {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT},
      {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT}};
  const uint32_t t = type == 1 ? 1 : type == 2 ? 2 : 0;
  return f[t][(n < 1 ? 1 : n > 4 ? 4 : n) - 1];
}

uint32_t width(uint32_t mask) { return (mask & 8) ? 4 : (mask & 4) ? 3 : (mask & 2) ? 2 : 1; }

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at <= s.size()) {
    const size_t next = s.find(sep, at);
    const std::string part = s.substr(at, next == std::string::npos ? std::string::npos : next - at);
    if (!part.empty()) out.push_back(part);
    if (next == std::string::npos) break;
    at = next + 1;
  }
  return out;
}

std::string narrow(const wchar_t* w) {
  std::string s;
  for (; *w; ++w) s += static_cast<char>(*w);
  return s;
}

int graphics(int argc, wchar_t** argv) {
  // argv: graphics <vs> <ps> <prefix> [<rs>] [options]
  const std::wstring vs_path = argv[2], ps_path = argv[3], prefix = argv[4];
  int at = 5;
  std::wstring rs_path;
  if (at < argc && std::wstring(argv[at]).rfind(L"--", 0) != 0) rs_path = argv[at++];
  std::string input = "auto", rtv, dsv, topology = "triangle", so;
  bool ngg = false, blend = false;
  for (; at < argc; ++at) {
    const std::wstring a = argv[at];
    const bool more = at + 1 < argc;
    if (a == L"--ngg") ngg = true;
    else if (a == L"--blend") blend = true;
    else if (a == L"--input" && more) input = narrow(argv[++at]);
    else if (a == L"--rtv" && more) rtv = narrow(argv[++at]);
    else if (a == L"--dsv" && more) dsv = narrow(argv[++at]);
    else if (a == L"--topology" && more) topology = narrow(argv[++at]);
    else if (a == L"--so" && more) so = narrow(argv[++at]);
    else {
      std::fprintf(stderr, "xbox-roundtrip: unknown option %ls\n", a.c_str());
      return 2;
    }
  }
  const std::vector<char> vs = vs_path == L"-" ? std::vector<char>{} : read_file(vs_path.c_str());
  const std::vector<char> ps = ps_path == L"-" ? std::vector<char>{} : read_file(ps_path.c_str());
  if ((vs_path != L"-" && vs.empty()) || (ps_path != L"-" && ps.empty())) {
    std::fprintf(stderr, "xbox-roundtrip: cannot read a stage's container\n");
    return 1;
  }
  if (vs.empty()) {
    std::fprintf(stderr, "xbox-roundtrip: a graphics pipeline needs a VS\n");
    return 2;
  }
  const std::vector<char> rs = !rs_path.empty() && rs_path != L"-" ? read_file(rs_path.c_str())
                               : !find_part(vs, "RTS0").empty()      ? vs
                                                                      : ps;
  ID3D12Device* device = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_GRAPHICS_PPV_ARGS(&device));
  if (FAILED(hr)) return fail("D3D12CreateDevice", hr);
  // An input element whose format's type differs from the signature's (a min16float input has
  // type "unknown" there): "not an error, since behavior is well defined", says the message, but
  // the device stops on it.
  device->SetDebugErrorFilterX(0x73EC9EAF, D3D12XBOX_DEBUG_FILTER_FLAG_DISABLE_BREAKS | D3D12XBOX_DEBUG_FILTER_FLAG_DISABLE_OUTPUT |
                                               D3D12XBOX_DEBUG_FILTER_FLAG_DISABLE_FAILURE);
  ID3D12RootSignature* root = nullptr;
  hr = device->CreateRootSignature(0, rs.data(), rs.size(), IID_GRAPHICS_PPV_ARGS(&root));
  if (FAILED(hr)) return fail("CreateRootSignature", hr);

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = root;
  desc.VS = {vs.data(), vs.size()};
  if (!ps.empty()) desc.PS = {ps.data(), ps.size()};

  // The input layout.
  std::vector<std::string> names;  // kept alive for the element descriptions
  std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
  if (input == "auto") {
    const std::vector<SigElement> isg = signature(vs, "ISG1");
    names.reserve(isg.size());
    for (const SigElement& e : isg) {
      if (e.system_value) continue;
      names.push_back(e.semantic);
      elements.push_back({nullptr, e.index, format_32(e.type, width(e.mask)), 0, D3D12_APPEND_ALIGNED_ELEMENT,
                          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
    }
  } else if (input != "none") {
    const std::vector<std::string> list = split(input, ';');
    names.reserve(list.size());
    for (const std::string& item : list) {
      const std::vector<std::string> f = split(item, ':');
      if (f.size() < 3) {
        std::fprintf(stderr, "xbox-roundtrip: input element %s: SEMANTIC:index:format[:slot[:offset[:step]]]\n", item.c_str());
        return 2;
      }
      D3D12_INPUT_ELEMENT_DESC e{nullptr, static_cast<UINT>(std::strtoul(f[1].c_str(), nullptr, 0)), DXGI_FORMAT_UNKNOWN, 0,
                                 D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
      if (!parse_format(f[2], e.Format)) return 2;
      if (f.size() > 3) e.InputSlot = static_cast<UINT>(std::strtoul(f[3].c_str(), nullptr, 0));
      if (f.size() > 4 && f[4] != "a") e.AlignedByteOffset = static_cast<UINT>(std::strtoul(f[4].c_str(), nullptr, 0));
      if (f.size() > 5) {
        e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
        e.InstanceDataStepRate = static_cast<UINT>(std::strtoul(f[5].c_str(), nullptr, 0));
      }
      names.push_back(f[0]);
      elements.push_back(e);
    }
  }
  for (size_t k = 0; k < elements.size(); ++k) elements[k].SemanticName = names[k].c_str();
  desc.InputLayout = {elements.empty() ? nullptr : elements.data(), static_cast<UINT>(elements.size())};

  // Render targets and depth.
  const std::vector<SigElement> osg = ps.empty() ? std::vector<SigElement>{} : signature(ps, "OSG1");
  bool writes_depth = false;
  if (!rtv.empty()) {
    for (const std::string& f : split(rtv, ',')) {
      if (desc.NumRenderTargets >= 8) break;
      if (!parse_format(f, desc.RTVFormats[desc.NumRenderTargets])) return 2;
      ++desc.NumRenderTargets;
    }
  }
  for (const SigElement& e : osg) {
    if (e.semantic == "SV_Target" && rtv.empty() && e.index < 8) {
      // 16-bit floats for every target, integer ones too: dxc's own precompile exports each
      // target as packed f16 (`v_cvt_pkrtz_f16_f32`, `exp mrtN ... compr`) into s_nop room the
      // pipeline's formats patch (lab: a 32-bit format makes four 32-bit values).
      desc.RTVFormats[e.index] = DXGI_FORMAT_R16G16B16A16_FLOAT;
      if (desc.NumRenderTargets < e.index + 1) desc.NumRenderTargets = e.index + 1;
    }
    if (e.semantic.rfind("SV_Depth", 0) == 0) writes_depth = true;
  }
  for (UINT k = 0; k < desc.NumRenderTargets; ++k) {
    if (desc.RTVFormats[k] == DXGI_FORMAT_UNKNOWN) desc.RTVFormats[k] = DXGI_FORMAT_R16G16B16A16_FLOAT;
  }
  if (!dsv.empty() && dsv != "none") {
    if (!parse_format(dsv, desc.DSVFormat)) return 2;
  } else if (dsv.empty() && writes_depth) {
    desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  }

  // Fixed function state: D3D12's defaults (CD3DX12_*_DESC(D3D12_DEFAULT)).
  desc.SampleMask = UINT_MAX;
  desc.SampleDesc = {1, 0};
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
                          D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  for (D3D12_RENDER_TARGET_BLEND_DESC& b : desc.BlendState.RenderTarget) {
    b = {blend ? TRUE : FALSE, FALSE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO,
         D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    if (!blend) b.SrcBlend = D3D12_BLEND_ONE, b.DestBlend = D3D12_BLEND_ZERO;
  }
  const BOOL depth = desc.DSVFormat != DXGI_FORMAT_UNKNOWN;
  desc.DepthStencilState.DepthEnable = depth;
  desc.DepthStencilState.DepthWriteMask = depth ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
  desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
  desc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
  desc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
  desc.DepthStencilState.FrontFace = keep;
  desc.DepthStencilState.BackFace = keep;
  if (topology == "point") desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  else if (topology == "line") desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  else if (topology == "patch") desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  else desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  if (ngg) desc.Flags = static_cast<D3D12_PIPELINE_STATE_FLAGS>(desc.Flags | D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG);

  // Stream output.
  std::vector<std::string> so_names;
  std::vector<D3D12_SO_DECLARATION_ENTRY> so_entries;
  UINT strides[D3D12_SO_BUFFER_SLOT_COUNT] = {};
  if (!so.empty()) {
    const std::vector<std::string> list = split(so, ';');
    so_names.reserve(list.size());
    for (const std::string& item : list) {
      const std::vector<std::string> f = split(item, ':');
      if (f.size() != 6) {
        std::fprintf(stderr, "xbox-roundtrip: stream output entry %s: stream:SEMANTIC:index:start:count:slot\n", item.c_str());
        return 2;
      }
      const auto n = [&](size_t k) { return static_cast<UINT>(std::strtoul(f[k].c_str(), nullptr, 0)); };
      so_names.push_back(f[1]);
      so_entries.push_back({n(0), nullptr, n(2), static_cast<BYTE>(n(3)), static_cast<BYTE>(n(4)), static_cast<BYTE>(n(5))});
      if (n(5) < D3D12_SO_BUFFER_SLOT_COUNT) strides[n(5)] += 4 * n(4);
    }
    for (size_t k = 0; k < so_entries.size(); ++k) so_entries[k].SemanticName = so_names[k].c_str();
    UINT slots = 0;
    for (UINT k = 0; k < D3D12_SO_BUFFER_SLOT_COUNT; ++k) {
      if (strides[k]) slots = k + 1;
    }
    desc.StreamOutput = {so_entries.data(), static_cast<UINT>(so_entries.size()), strides, slots, 0};
  }

  ID3D12PipelineState* pso = nullptr;
  g_step = "CreateGraphicsPipelineState";
  hr = device->CreateGraphicsPipelineState(&desc, IID_GRAPHICS_PPV_ARGS(&pso));
  if (FAILED(hr)) return fail("CreateGraphicsPipelineState", hr);
  D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE out{};
  g_step = "SerializeGraphicsPipelineStateX";
  hr = device->SerializeGraphicsPipelineStateX(pso, D3D12XBOX_SERIALIZE_FLAGS_NONE, &out);
  if (FAILED(hr)) return fail("SerializeGraphicsPipelineStateX", hr);
  struct Stage {
    const wchar_t* name;
    const D3D12XBOX_SERIALIZE_SHADER* shader;
  };
  const Stage stages[] = {{L"vs", &out.VS}, {L"ps", &out.PS}, {L"fs", &out.FS}, {L"gs", &out.GS},
                          {L"es", &out.ES}, {L"hs", &out.HS}, {L"ls", &out.LS}};
  for (const Stage& s : stages) {
    // Files of a stage this pipeline did not make are removed (a run with other settings may have
    // left them).
    const std::wstring path = prefix + L"." + s.name + L".bin";
    if (!s.shader->pGpuInstructions) {
      DeleteFileW(path.c_str());
      DeleteFileW((path + L".meta").c_str());
      continue;
    }
    if (!write_blob(path, s.shader->pGpuInstructions) || !write_blob(path + L".meta", s.shader->pMetaData)) {
      std::fprintf(stderr, "xbox-roundtrip: cannot write %ls\n", path.c_str());
      return 1;
    }
    std::printf("%ls: %zu bytes of GPU instructions, %zu of metadata\n", s.name, s.shader->pGpuInstructions->GetBufferSize(),
                s.shader->pMetaData ? s.shader->pMetaData->GetBufferSize() : size_t{0});
  }
  if (!write_blob(prefix + L".packet", out.pPacket) || !write_blob(prefix + L".psometa", out.pMetaData)) {
    std::fprintf(stderr, "xbox-roundtrip: cannot write %ls.packet\n", prefix.c_str());
    return 1;
  }
  return 0;
}

// One subobject of a pipeline state stream: its type, then its description, aligned to a
// pointer (as d3dx12.h's CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT lays them out).
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
struct alignas(void*) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T value{};
};

int mesh(int argc, wchar_t** argv) {
  // argv: mesh <ms> <ps> <prefix> [<rs>] [--rtv formats]
  const std::wstring ms_path = argv[2], ps_path = argv[3], prefix = argv[4];
  int at = 5;
  std::wstring rs_path;
  if (at < argc && std::wstring(argv[at]).rfind(L"--", 0) != 0) rs_path = argv[at++];
  std::string rtv;
  for (; at < argc; ++at) {
    const std::wstring a = argv[at];
    if (a == L"--rtv" && at + 1 < argc) rtv = narrow(argv[++at]);
    else {
      std::fprintf(stderr, "xbox-roundtrip: unknown option %ls\n", a.c_str());
      return 2;
    }
  }
  const std::vector<char> ms = read_file(ms_path.c_str());
  const std::vector<char> ps = ps_path == L"-" ? std::vector<char>{} : read_file(ps_path.c_str());
  if (ms.empty() || (ps_path != L"-" && ps.empty())) {
    std::fprintf(stderr, "xbox-roundtrip: cannot read a stage's container\n");
    return 1;
  }
  const std::vector<char> rs = !rs_path.empty() && rs_path != L"-" ? read_file(rs_path.c_str())
                               : !find_part(ms, "RTS0").empty()      ? ms
                                                                      : ps;
  ID3D12Device2* device = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_GRAPHICS_PPV_ARGS(&device));
  if (FAILED(hr)) return fail("D3D12CreateDevice", hr);
  ID3D12RootSignature* root = nullptr;
  hr = device->CreateRootSignature(0, rs.data(), rs.size(), IID_GRAPHICS_PPV_ARGS(&root));
  if (FAILED(hr)) return fail("CreateRootSignature", hr);

  struct Stream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sample_mask;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtv;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsv;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample;
  } stream;
  stream.root.value = root;
  stream.ms.value = {ms.data(), ms.size()};
  if (!ps.empty()) stream.ps.value = {ps.data(), ps.size()};

  // Render targets and depth, as graphics() makes them from the PS.
  bool writes_depth = false;
  D3D12_RT_FORMAT_ARRAY& rt = stream.rtv.value;
  if (!rtv.empty()) {
    for (const std::string& f : split(rtv, ',')) {
      if (rt.NumRenderTargets >= 8) break;
      if (!parse_format(f, rt.RTFormats[rt.NumRenderTargets])) return 2;
      ++rt.NumRenderTargets;
    }
  }
  for (const SigElement& e : ps.empty() ? std::vector<SigElement>{} : signature(ps, "OSG1")) {
    if (e.semantic == "SV_Target" && rtv.empty() && e.index < 8) {
      rt.RTFormats[e.index] = DXGI_FORMAT_R16G16B16A16_FLOAT;
      if (rt.NumRenderTargets < e.index + 1) rt.NumRenderTargets = e.index + 1;
    }
    if (e.semantic.rfind("SV_Depth", 0) == 0) writes_depth = true;
  }
  for (UINT k = 0; k < rt.NumRenderTargets; ++k) {
    if (rt.RTFormats[k] == DXGI_FORMAT_UNKNOWN) rt.RTFormats[k] = DXGI_FORMAT_R16G16B16A16_FLOAT;
  }
  stream.dsv.value = writes_depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;

  // Fixed function state: D3D12's defaults, as graphics().
  stream.sample_mask.value = UINT_MAX;
  stream.sample.value = {1, 0};
  stream.rasterizer.value = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
                             D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
  for (D3D12_RENDER_TARGET_BLEND_DESC& b : stream.blend.value.RenderTarget) {
    b = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO,
         D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  }
  D3D12_DEPTH_STENCIL_DESC& ds = stream.depth.value;
  ds.DepthEnable = writes_depth;
  ds.DepthWriteMask = writes_depth ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
  ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  const D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
  ds.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
  ds.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
  ds.FrontFace = keep;
  ds.BackFace = keep;

  const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
  ID3D12PipelineState* pso = nullptr;
  g_step = "CreatePipelineState (mesh)";
  hr = device->CreatePipelineState(&desc, IID_GRAPHICS_PPV_ARGS(&pso));
  if (FAILED(hr)) return fail("CreatePipelineState", hr);
  D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE out{};
  g_step = "SerializeGraphicsPipelineStateX";
  hr = device->SerializeGraphicsPipelineStateX(pso, D3D12XBOX_SERIALIZE_FLAGS_NONE, &out);
  if (FAILED(hr)) return fail("SerializeGraphicsPipelineStateX", hr);
  struct Stage {
    const wchar_t* name;
    const D3D12XBOX_SERIALIZE_SHADER* shader;
  };
  const Stage stages[] = {{L"vs", &out.VS}, {L"ps", &out.PS}, {L"fs", &out.FS}, {L"gs", &out.GS},
                          {L"es", &out.ES}, {L"hs", &out.HS}, {L"ls", &out.LS}};
  const D3D12XBOX_SERIALIZE_SHADER* mesh_stage = out.GS.pGpuInstructions   ? &out.GS
                                                 : out.VS.pGpuInstructions ? &out.VS
                                                 : out.ES.pGpuInstructions ? &out.ES
                                                                           : nullptr;
  for (const Stage& s : stages) {
    const std::wstring path = prefix + L"." + s.name + L".bin";
    if (!s.shader->pGpuInstructions) {
      DeleteFileW(path.c_str());
      DeleteFileW((path + L".meta").c_str());
      continue;
    }
    if (!write_blob(path, s.shader->pGpuInstructions) || !write_blob(path + L".meta", s.shader->pMetaData)) {
      std::fprintf(stderr, "xbox-roundtrip: cannot write %ls\n", path.c_str());
      return 1;
    }
    std::printf("%ls: %zu bytes of GPU instructions, %zu of metadata%s\n", s.name, s.shader->pGpuInstructions->GetBufferSize(),
                s.shader->pMetaData ? s.shader->pMetaData->GetBufferSize() : size_t{0}, s.shader == mesh_stage ? " (the mesh program)" : "");
  }
  if (!mesh_stage) {
    std::fprintf(stderr, "xbox-roundtrip: the mesh pipeline has no stage for the mesh program\n");
    return 1;
  }
  const std::wstring ms_out = prefix + L".ms.bin";
  if (!write_blob(ms_out, mesh_stage->pGpuInstructions) || !write_blob(ms_out + L".meta", mesh_stage->pMetaData) ||
      !write_blob(prefix + L".packet", out.pPacket) || !write_blob(prefix + L".psometa", out.pMetaData)) {
    std::fprintf(stderr, "xbox-roundtrip: cannot write %ls\n", ms_out.c_str());
    return 1;
  }
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  // The PC-side device and the compiler it loads live in the GDK's devpctools folder (delay
  // loaded: found there, not next to this program).
  SetDllDirectoryW(AM_GDKX_DEVPC_BIN);
  std::signal(SIGABRT, on_abort);
  AddVectoredExceptionHandler(1, on_debug_string);
  if (argc >= 4 && std::wstring(argv[1]) == L"compute") return compute(argv[2], argv[3], argc >= 5 ? argv[4] : nullptr);
  if (argc >= 5 && std::wstring(argv[1]) == L"graphics") return graphics(argc, argv);
  if (argc >= 5 && std::wstring(argv[1]) == L"mesh") return mesh(argc, argv);
  std::fprintf(stderr,
               "usage: xbox-roundtrip compute <dxil container> <out.bin> [<root signature blob>]\n"
               "       xbox-roundtrip graphics <vs container | -> <ps container | -> <out prefix> [<root signature | ->]\n"
               "              [--input auto|none|SEM:idx:fmt[:slot[:offset[:step]]];...] [--rtv fmt,...] [--dsv fmt]\n"
               "              [--topology point|line|triangle|patch] [--ngg] [--blend] [--so stream:SEM:idx:start:count:slot;...]\n"
               "       xbox-roundtrip mesh <ms container> <ps container | -> <out prefix> [<root signature | ->] [--rtv fmt,...]\n");
  return 2;
}

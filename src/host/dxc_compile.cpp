#include "host/dxc_compile.h"

#include <windows.h>
// dxcapi.h needs the COM base types, which WIN32_LEAN_AND_MEAN leaves out of windows.h.
#include <unknwn.h>
#include <oleauto.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "core/text.h"
#include "host/dxc.h"

using Microsoft::WRL::ComPtr;

namespace am::host {
namespace {

struct Loaded {
  DxcCreateInstanceProc create = nullptr;
  std::string why;
};

// The compiler stays loaded for the process's life.
const Loaded& loaded() {
  static const Loaded l = [] {
    Loaded x;
    const DxcInfo info = probe_dxc();
    if (!info.found) {
      x.why = info.error.empty() ? "no shader compiler" : info.error;
      return x;
    }
    // dxil.dll, the validator and signer, must load from the same folder.
    SetDllDirectoryW(info.dir.c_str());
    HMODULE m = LoadLibraryExW((info.dir / L"dxcompiler.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (info.separate_validator) LoadLibraryExW((info.dir / L"dxil.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    SetDllDirectoryW(nullptr);
    if (m) x.create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(m, "DxcCreateInstance"));
    if (!x.create) x.why = "cannot load dxcompiler.dll from " + narrow(info.dir.wstring());
    return x;
  }();
  return l;
}

}  // namespace

bool dxc_available(std::string* why) {
  const Loaded& l = loaded();
  if (why) *why = l.why;
  return l.create != nullptr;
}

namespace {

// MD5's compression of one 64-byte block (RFC 1321).
void md5_block(uint32_t state[4], const uint8_t* block) {
  static constexpr uint32_t k[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
      0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
      0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
      0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
      0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
      0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static constexpr uint32_t r[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                                     14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                     4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t m[16];
  std::memcpy(m, block, sizeof m);
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t f, g;
    if (i < 16) f = (b & c) | (~b & d), g = i;
    else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
    else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
    else f = c ^ (b | ~d), g = (7 * i) % 16;
    const uint32_t t = d;
    d = c;
    c = b;
    const uint32_t x = a + f + k[i] + m[g];
    b = b + ((x << r[i]) | (x >> (32 - r[i])));
    a = t;
  }
  state[0] += a, state[1] += b, state[2] += c, state[3] += d;
}

bool output_size_refusal(const std::string& messages) {
  return messages.find("output size is greater than") != std::string::npos;
}

}  // namespace

void sign_dxil_container(std::vector<uint8_t>& container) {
  if (container.size() < 20) return;
  const uint8_t* data = container.data() + 20;
  const size_t len = container.size() - 20, left = len % 64;
  uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  for (size_t at = 0; at + 64 <= len - left; at += 64) md5_block(state, data + at);
  const uint32_t bits = static_cast<uint32_t>(len) << 3, last = static_cast<uint32_t>(len) << 1 | 1;
  uint8_t tail[128] = {};
  size_t n = 0;
  if (left < 56) {
    std::memcpy(tail, &bits, 4);
    std::memcpy(tail + 4, data + len - left, left);
    tail[4 + left] = 0x80;
    n = 64;
  } else {
    std::memcpy(tail, data + len - left, left);
    tail[left] = 0x80;
    std::memcpy(tail + 64, &bits, 4);
    n = 128;
  }
  std::memcpy(tail + n - 4, &last, 4);
  for (size_t at = 0; at < n; at += 64) md5_block(state, tail + at);
  std::memcpy(container.data() + 4, state, 16);
}

CompileResult compile_hlsl(std::string_view source, std::string_view entry, std::string_view profile,
                           const std::vector<std::wstring>& extra_args) {
  CompileResult r;
  const Loaded& l = loaded();
  if (!l.create) {
    r.messages = l.why;
    return r;
  }
  ComPtr<IDxcCompiler3> compiler;
  ComPtr<IDxcUtils> utils;
  if (FAILED(l.create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) || FAILED(l.create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) {
    r.messages = "cannot create the compiler";
    return r;
  }
  const std::wstring wentry = widen(entry), wprofile = widen(profile);
  std::vector<LPCWSTR> args = {L"-E", wentry.c_str(), L"-T", wprofile.c_str(), L"-HV", L"2021"};
  // -O3 unless the caller names an optimization level of its own.
  bool level = false;
  for (const std::wstring& a : extra_args) {
    args.push_back(a.c_str());
    level = level || (a.size() == 3 && a[0] == L'-' && a[1] == L'O');
  }
  if (!level) args.push_back(L"-O3");
  DxcBuffer buffer{source.data(), source.size(), DXC_CP_UTF8};
  ComPtr<IDxcResult> result;
  if (const HRESULT hr = compiler->Compile(&buffer, args.data(), static_cast<UINT32>(args.size()), nullptr, IID_PPV_ARGS(&result));
      FAILED(hr)) {
    char text[64];
    std::snprintf(text, sizeof text, "the compiler failed (0x%08lX)", static_cast<unsigned long>(hr));
    r.messages = text;
    r.transient = true;
    return r;
  }
  ComPtr<IDxcBlobUtf8> errors;
  if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors && errors->GetStringLength()) {
    r.messages.assign(errors->GetStringPointer(), errors->GetStringLength());
  }
  HRESULT status = E_FAIL;
  result->GetStatus(&status);
  ComPtr<IDxcBlob> object;
  if (SUCCEEDED(status) && SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) && object) {
    const auto* p = static_cast<const uint8_t*>(object->GetBufferPointer());
    r.dxil.assign(p, p + object->GetBufferSize());
    r.ok = true;
  }
  // A mesh shader refused only for D3D12's 32 KiB cap on its outputs (the console's are larger;
  // drivers take them): compiled again without the validator and signed here.
  const bool unvalidated = std::find(extra_args.begin(), extra_args.end(), std::wstring(L"-Vd")) != extra_args.end();
  if (!r.ok && !unvalidated && output_size_refusal(r.messages) && profile.substr(0, 3) == "ms_") {
    std::vector<std::wstring> again = extra_args;
    again.push_back(L"-Vd");
    CompileResult u = compile_hlsl(source, entry, profile, again);
    if (u.ok) {
      sign_dxil_container(u.dxil);
      u.messages = "outputs over D3D12's 32 KiB: compiled without the validator, signed here\n" + u.messages;
      return u;
    }
  }
  return r;
}

// A DXIL module (LLVM 3.7 bitcode, as DXIL is) into a container, validated and signed:
// IDxcAssembler builds the container (the signature and PSV0 parts from the module's metadata),
// IDxcValidator checks it and signs it in place.
CompileResult assemble_dxil(const std::vector<uint8_t>& module, bool validate) {
  CompileResult r;
  const Loaded& l = loaded();
  if (!l.create) {
    r.messages = l.why;
    return r;
  }
  ComPtr<IDxcAssembler> assembler;
  ComPtr<IDxcUtils> utils;
  if (FAILED(l.create(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler))) || FAILED(l.create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) {
    r.messages = "cannot create the assembler";
    return r;
  }
  ComPtr<IDxcBlobEncoding> input;
  if (FAILED(utils->CreateBlob(module.data(), static_cast<UINT32>(module.size()), DXC_CP_ACP, &input))) {
    r.messages = "cannot make a blob";
    return r;
  }
  ComPtr<IDxcOperationResult> assembled;
  HRESULT status = E_FAIL;
  if (FAILED(assembler->AssembleToContainer(input.Get(), &assembled)) || !assembled || FAILED(assembled->GetStatus(&status))) {
    r.messages = "the assembler failed";
    r.transient = true;
    return r;
  }
  const auto messages_of = [](IDxcOperationResult* o) {
    std::string text;
    ComPtr<IDxcBlobEncoding> e;
    if (SUCCEEDED(o->GetErrorBuffer(&e)) && e && e->GetBufferSize()) text.assign(static_cast<const char*>(e->GetBufferPointer()), e->GetBufferSize());
    return text;
  };
  if (FAILED(status)) {
    r.messages = "assembling: " + messages_of(assembled.Get());
    return r;
  }
  ComPtr<IDxcBlob> container;
  if (FAILED(assembled->GetResult(&container)) || !container) {
    r.messages = "the assembler gave no container";
    return r;
  }
  if (!validate) {
    const auto* p = static_cast<const uint8_t*>(container->GetBufferPointer());
    r.dxil.assign(p, p + container->GetBufferSize());
    sign_dxil_container(r.dxil);
    r.ok = true;
    return r;
  }
  ComPtr<IDxcValidator> validator;
  if (FAILED(l.create(CLSID_DxcValidator, IID_PPV_ARGS(&validator)))) {
    r.messages = "cannot create the validator";
    return r;
  }
  ComPtr<IDxcOperationResult> validated;
  status = E_FAIL;
  if (FAILED(validator->Validate(container.Get(), DxcValidatorFlags_InPlaceEdit, &validated)) || !validated ||
      FAILED(validated->GetStatus(&status))) {
    r.messages = "the validator failed";
    r.transient = true;
    return r;
  }
  if (FAILED(status)) {
    r.messages = "validating: " + messages_of(validated.Get());
    return r;
  }
  const auto* p = static_cast<const uint8_t*>(container->GetBufferPointer());
  r.dxil.assign(p, p + container->GetBufferSize());
  r.ok = true;
  return r;
}

}  // namespace am::host

namespace am::host {

// DXC's LLVM optimizer (IDxcOptimizer) over a module's bitcode: `passes` are LLVM pass options
// ("-instcombine", "-gvn", ...). The optimized bitcode in `dxil`; then assemble_dxil.
CompileResult optimize_dxil(const std::vector<uint8_t>& module, const std::vector<std::wstring>& passes) {
  CompileResult r;
  const Loaded& l = loaded();
  if (!l.create) {
    r.messages = l.why;
    return r;
  }
  ComPtr<IDxcOptimizer> opt;
  ComPtr<IDxcUtils> utils;
  if (FAILED(l.create(CLSID_DxcOptimizer, IID_PPV_ARGS(&opt))) || FAILED(l.create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) {
    r.messages = "cannot create the optimizer";
    return r;
  }
  ComPtr<IDxcBlobEncoding> input;
  if (FAILED(utils->CreateBlob(module.data(), static_cast<UINT32>(module.size()), DXC_CP_ACP, &input))) {
    r.messages = "cannot make a blob";
    return r;
  }
  std::vector<LPCWSTR> args;
  for (const std::wstring& p : passes) args.push_back(p.c_str());
  ComPtr<IDxcBlob> out;
  ComPtr<IDxcBlobEncoding> text;
  const HRESULT hr = opt->RunOptimizer(input.Get(), args.data(), static_cast<UINT32>(args.size()), &out, &text);
  if (text && text->GetBufferSize()) r.messages.assign(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
  if (FAILED(hr) || !out) {
    r.messages = "optimizing failed (0x" + std::to_string(static_cast<unsigned long>(hr)) + "): " + r.messages;
    return r;
  }
  const auto* p = static_cast<const uint8_t*>(out->GetBufferPointer());
  r.dxil.assign(p, p + out->GetBufferSize());
  r.ok = true;
  return r;
}

}  // namespace am::host

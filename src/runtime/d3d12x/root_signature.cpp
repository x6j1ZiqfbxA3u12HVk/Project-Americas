#include "runtime/d3d12x/root_signature.h"

#include <fstream>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/object.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "shader/container.h"
#include "shader/lift.h"

static_assert(am::rt::d3d12x::kRawCbvSpace == am::shader::kLiftRawCbvSpace, "the lift's raw CBV space");

namespace am::rt::d3d12x {
namespace {

// ---- blobs (ID3DBlob: slot 3 GetBufferPointer, slot 4 GetBufferSize) ----

struct Blob : Object {
  std::vector<uint8_t> bytes;
};

void* WINAPI blob_pointer(Blob* self) { return self->bytes.data(); }
SIZE_T WINAPI blob_size(Blob* self) { return self->bytes.size(); }

const Kind& blob_kind() {
  static const Kind k("blob", 8,
                      {
                          {3, "GetBufferPointer", reinterpret_cast<void*>(&blob_pointer)},
                          {4, "GetBufferSize", reinterpret_cast<void*>(&blob_size)},
                      });
  return k;
}

// ---- reading D3D12's descriptions ----

template <class Range>
RootRange range_from(const Range& r) {
  RootRange out;
  out.type = r.RangeType;
  out.count = r.NumDescriptors;
  out.base_register = r.BaseShaderRegister;
  out.space = r.RegisterSpace;
  if constexpr (requires { r.Flags; }) out.flags = r.Flags;
  out.table_offset = r.OffsetInDescriptorsFromTableStart;
  return out;
}

template <class Param>
bool parameter_from(const Param& p, RootParameter& out, std::string& error) {
  out.type = p.ParameterType;
  out.visibility = p.ShaderVisibility;
  switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
      const auto& t = p.DescriptorTable;
      if (t.NumDescriptorRanges && !t.pDescriptorRanges) {
        error = "a descriptor table without ranges";
        return false;
      }
      for (UINT i = 0; i < t.NumDescriptorRanges; ++i) out.ranges.push_back(range_from(t.pDescriptorRanges[i]));
      return true;
    }
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
      out.shader_register = p.Constants.ShaderRegister;
      out.space = p.Constants.RegisterSpace;
      out.constants = p.Constants.Num32BitValues;
      return true;
    case D3D12_ROOT_PARAMETER_TYPE_CBV:
    case D3D12_ROOT_PARAMETER_TYPE_SRV:
    case D3D12_ROOT_PARAMETER_TYPE_UAV:
      out.shader_register = p.Descriptor.ShaderRegister;
      out.space = p.Descriptor.RegisterSpace;
      if constexpr (requires { p.Descriptor.Flags; }) out.flags = p.Descriptor.Flags;
      return true;
    default:
      error = "an unknown root parameter type " + std::to_string(p.ParameterType);
      return false;
  }
}

D3D12_STATIC_SAMPLER_DESC1 sampler_from(const D3D12_STATIC_SAMPLER_DESC& s) {
  D3D12_STATIC_SAMPLER_DESC1 out{};
  std::memcpy(&out, &s, sizeof s);  // the same fields, in the same order, before Flags
  return out;
}
D3D12_STATIC_SAMPLER_DESC1 sampler_from(const D3D12_STATIC_SAMPLER_DESC1& s) { return s; }

template <class Desc>
bool desc_from(const Desc& d, RootSignatureDesc& out, std::string& error) {
  out.flags = d.Flags;
  if ((d.NumParameters && !d.pParameters) || (d.NumStaticSamplers && !d.pStaticSamplers)) {
    error = "a null parameter or sampler array";
    return false;
  }
  for (UINT i = 0; i < d.NumParameters; ++i) {
    RootParameter p;
    if (!parameter_from(d.pParameters[i], p, error)) return false;
    out.parameters.push_back(std::move(p));
  }
  for (UINT i = 0; i < d.NumStaticSamplers; ++i) out.samplers.push_back(sampler_from(d.pStaticSamplers[i]));
  return true;
}

// ---- the serialized layout ----

class Writer {
 public:
  uint32_t size() const { return static_cast<uint32_t>(bytes_.size()); }
  void u32(uint32_t v) { bytes(&v, 4); }
  void bytes(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    bytes_.insert(bytes_.end(), b, b + n);
  }
  void patch(uint32_t at, uint32_t v) { std::memcpy(bytes_.data() + at, &v, 4); }
  std::vector<uint8_t> take() { return std::move(bytes_); }

 private:
  std::vector<uint8_t> bytes_;
};

class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  bool u32(uint64_t at, uint32_t& v) const {
    if (at + 4 > size_) return false;
    std::memcpy(&v, data_ + at, 4);
    return true;
  }
  bool bytes(uint64_t at, void* out, size_t n) const {
    if (at + n > size_) return false;
    std::memcpy(out, data_ + at, n);
    return true;
  }

 private:
  const uint8_t* data_;
  size_t size_;
};

constexpr size_t kSampler10 = sizeof(D3D12_STATIC_SAMPLER_DESC);  // 52
constexpr size_t kSampler12 = sizeof(D3D12_STATIC_SAMPLER_DESC1);  // 56
static_assert(kSampler10 == 52 && kSampler12 == 56);

bool parse_raw(const uint8_t* data, size_t size, RootSignatureDesc& out) {
  const Reader r(data, size);
  uint32_t count = 0, params_at = 0, samplers = 0, samplers_at = 0;
  if (!r.u32(0, out.version) || !r.u32(4, count) || !r.u32(8, params_at) || !r.u32(12, samplers) ||
      !r.u32(16, samplers_at) || !r.u32(20, out.flags)) {
    return false;
  }
  if (out.version < 1 || out.version > 3 || count > 4096 || samplers > 4096) return false;
  const bool v11 = out.version >= 2;
  for (uint32_t i = 0; i < count; ++i) {
    RootParameter p;
    uint32_t payload = 0;
    const uint64_t at = params_at + uint64_t{i} * 12;
    if (!r.u32(at, p.type) || !r.u32(at + 4, p.visibility) || !r.u32(at + 8, payload)) return false;
    switch (p.type) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        uint32_t ranges = 0, ranges_at = 0;
        if (!r.u32(payload, ranges) || !r.u32(payload + 4, ranges_at) || ranges > 65536) return false;
        const uint32_t stride = v11 ? 24 : 20;
        for (uint32_t k = 0; k < ranges; ++k) {
          const uint64_t q = ranges_at + uint64_t{k} * stride;
          RootRange g;
          if (!r.u32(q, g.type) || !r.u32(q + 4, g.count) || !r.u32(q + 8, g.base_register) || !r.u32(q + 12, g.space))
            return false;
          if (v11 ? !r.u32(q + 16, g.flags) || !r.u32(q + 20, g.table_offset) : !r.u32(q + 16, g.table_offset))
            return false;
          p.ranges.push_back(g);
        }
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        if (!r.u32(payload, p.shader_register) || !r.u32(payload + 4, p.space) || !r.u32(payload + 8, p.constants))
          return false;
        break;
      case D3D12_ROOT_PARAMETER_TYPE_CBV:
      case D3D12_ROOT_PARAMETER_TYPE_SRV:
      case D3D12_ROOT_PARAMETER_TYPE_UAV:
        if (!r.u32(payload, p.shader_register) || !r.u32(payload + 4, p.space)) return false;
        if (v11 && !r.u32(payload + 8, p.flags)) return false;
        break;
      default: return false;
    }
    out.parameters.push_back(std::move(p));
  }
  const size_t stride = out.version >= 3 ? kSampler12 : kSampler10;
  for (uint32_t i = 0; i < samplers; ++i) {
    D3D12_STATIC_SAMPLER_DESC1 s{};
    if (!r.bytes(samplers_at + uint64_t{i} * stride, &s, stride)) return false;
    out.samplers.push_back(s);
  }
  return true;
}

// ---- root signature objects ----

struct RootSignature : Object {
  RootSignatureDesc desc;
  std::vector<uint8_t> bytes;  // as created from
  // Made on the host for lifted programs (host_root_signature), on device `host_generation`.
  std::mutex host_lock;
  Microsoft::WRL::ComPtr<ID3D12RootSignature> host;
  std::vector<uint8_t> host_blob;  // as D3D12 serialized it (empty: refused)
  uint32_t host_generation = UINT32_MAX;
};

HRESULT WINAPI root_signature_set_name(Object*, const wchar_t*) { return S_OK; }

const Kind& root_signature_kind() {
  static const Kind k("root signature", 16, {{6, "SetName", reinterpret_cast<void*>(&root_signature_set_name)}});
  return k;
}

Object* make_blob(std::vector<uint8_t> bytes) {
  auto* b = make_object<Blob>(blob_kind());
  b->bytes = std::move(bytes);
  return b;
}

}  // namespace

bool read_root_signature_desc(const void* versioned, RootSignatureDesc& out, std::string& error) {
  if (!versioned) {
    error = "no description";
    return false;
  }
  const auto* v = static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*>(versioned);
  out = {};
  out.version = v->Version;
  switch (v->Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: return desc_from(v->Desc_1_0, out, error);
    case D3D_ROOT_SIGNATURE_VERSION_1_1: return desc_from(v->Desc_1_1, out, error);
    case D3D_ROOT_SIGNATURE_VERSION_1_2: return desc_from(v->Desc_1_2, out, error);
    default: error = "an unknown root signature version " + std::to_string(v->Version); return false;
  }
}

std::vector<uint8_t> serialize_root_signature(const RootSignatureDesc& d) {
  const bool v11 = d.version >= 2;
  Writer w;
  for (int i = 0; i < 6; ++i) w.u32(0);  // the header, filled in below
  const uint32_t params_at = w.size();
  for (size_t i = 0; i < d.parameters.size(); ++i) {
    w.u32(d.parameters[i].type);
    w.u32(d.parameters[i].visibility);
    w.u32(0);  // payload offset
  }
  for (size_t i = 0; i < d.parameters.size(); ++i) {
    const RootParameter& p = d.parameters[i];
    w.patch(params_at + static_cast<uint32_t>(i) * 12 + 8, w.size());
    switch (p.type) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
        w.u32(static_cast<uint32_t>(p.ranges.size()));
        w.u32(w.size() + 4);  // the ranges follow
        for (const RootRange& g : p.ranges) {
          w.u32(g.type);
          w.u32(g.count);
          w.u32(g.base_register);
          w.u32(g.space);
          if (v11) w.u32(g.flags);
          w.u32(g.table_offset);
        }
        break;
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        w.u32(p.shader_register);
        w.u32(p.space);
        w.u32(p.constants);
        break;
      default:
        w.u32(p.shader_register);
        w.u32(p.space);
        if (v11) w.u32(p.flags);
        break;
    }
  }
  const uint32_t samplers_at = w.size();
  for (const D3D12_STATIC_SAMPLER_DESC1& s : d.samplers) w.bytes(&s, d.version >= 3 ? kSampler12 : kSampler10);
  w.patch(0, d.version);
  w.patch(4, static_cast<uint32_t>(d.parameters.size()));
  w.patch(8, params_at);
  w.patch(12, static_cast<uint32_t>(d.samplers.size()));
  w.patch(16, samplers_at);
  w.patch(20, d.flags);
  return w.take();
}

bool parse_root_signature(const void* data, size_t size, RootSignatureDesc& out) {
  out = {};
  const auto* b = static_cast<const uint8_t*>(data);
  if (!b || size < 24) return false;
  // A shader container: find its RTS0 part.
  if (std::memcmp(b, "DXBC", 4) == 0) {
    const Reader r(b, size);
    uint32_t parts = 0;
    if (!r.u32(28, parts) || parts > 64) return false;
    for (uint32_t i = 0; i < parts; ++i) {
      uint32_t at = 0, fourcc = 0, part_size = 0;
      if (!r.u32(32 + uint64_t{i} * 4, at) || !r.u32(at, fourcc) || !r.u32(at + 4, part_size)) return false;
      if (std::memcmp(&fourcc, "RTS0", 4) == 0) {
        if (uint64_t{at} + 8 + part_size > size) return false;
        return parse_raw(b + at + 8, part_size, out);
      }
    }
    return false;
  }
  return parse_raw(b, size, out);
}

HRESULT WINAPI serialize_versioned_root_signature(const void* desc, void** blob, void** error_blob) {
  if (error_blob) *error_blob = nullptr;
  if (!blob) return E_POINTER;
  *blob = nullptr;
  RootSignatureDesc d;
  std::string error;
  if (!read_root_signature_desc(desc, d, error)) {
    logf("d3d12x: D3D12SerializeVersionedRootSignature: %s", error.c_str());
    if (error_blob) {
      std::vector<uint8_t> text(error.begin(), error.end());
      text.push_back(0);
      *error_blob = make_blob(std::move(text));
    }
    return E_INVALIDARG;
  }
  std::vector<uint8_t> bytes = serialize_root_signature(d);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("d3d12x: D3D12SerializeVersionedRootSignature(version %u, %zu parameters, %zu samplers, flags 0x%x) = %zu bytes",
         d.version, d.parameters.size(), d.samplers.size(), d.flags, bytes.size());
  }
  *blob = make_blob(std::move(bytes));
  return S_OK;
}

const RootSignatureDesc* root_signature_desc(const void* object) {
  Object* o = object_of_kind(object, root_signature_kind());
  return o ? &static_cast<RootSignature*>(o)->desc : nullptr;
}

void user_data_sgprs(const RootSignatureDesc& desc, uint32_t visibility, const uint64_t* args,
                     const std::vector<uint32_t>* constants, uint32_t* sgprs, uint32_t count, uint32_t first,
                     const uint64_t* heaps) {
  uint32_t at = first;
  for (size_t k = 0; k < desc.parameters.size() && at < count; ++k) {
    const RootParameter& p = desc.parameters[k];
    if (p.visibility != D3D12_SHADER_VISIBILITY_ALL && p.visibility != visibility) continue;
    switch (p.type) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
        sgprs[at++] = static_cast<uint32_t>(args[k]);
        break;
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        // Every value the title set, from the parameter's first SGPR on: the console writes
        // SetGraphicsRoot32BitConstants' values into consecutive user SGPRs, the declared count
        // or not (the world's mesh programs declare 2 constants, have 4 SGPRs for them in their
        // metadata, and read the third). The next parameter still starts after the declared ones.
        const size_t set = std::max<size_t>(p.constants, constants[k].size());
        for (size_t c = 0; c < set && at + c < count; ++c) sgprs[at + c] = c < constants[k].size() ? constants[k][c] : 0u;
        at += p.constants;
        break;
      }
      default:  // root CBV / SRV / UAV
        sgprs[at++] = static_cast<uint32_t>(args[k]);
        if (at < count) sgprs[at++] = static_cast<uint32_t>(args[k] >> 32);
        break;
    }
  }
  if (heaps) {
    if ((desc.flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) && at < count) sgprs[at++] = static_cast<uint32_t>(heaps[0]);
    if ((desc.flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) && at < count) sgprs[at++] = static_cast<uint32_t>(heaps[1]);
  }
}

namespace {

// A description as D3D12 1.0 takes it, serialized by D3D12 itself (the host's d3d12.dll): its
// blob, or its error text in `error`.
std::vector<uint8_t> host_serialize(const RootSignatureDesc& d, std::string& error) {
  std::vector<D3D12_ROOT_PARAMETER> params(d.parameters.size());
  std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges(d.parameters.size());
  for (size_t i = 0; i < d.parameters.size(); ++i) {
    const RootParameter& p = d.parameters[i];
    D3D12_ROOT_PARAMETER& q = params[i];
    q.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(p.type);
    q.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(p.visibility);
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      for (const RootRange& r : p.ranges) {
        ranges[i].push_back({static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(r.type), r.count, r.base_register, r.space, r.table_offset});
      }
      q.DescriptorTable = {static_cast<UINT>(ranges[i].size()), ranges[i].empty() ? nullptr : ranges[i].data()};
    } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      q.Constants = {p.shader_register, p.space, p.constants};
    } else {
      q.Descriptor = {p.shader_register, p.space};
    }
  }
  std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
  for (const D3D12_STATIC_SAMPLER_DESC1& x : d.samplers) {
    samplers.push_back({x.Filter, x.AddressU, x.AddressV, x.AddressW, x.MipLODBias, x.MaxAnisotropy, x.ComparisonFunc, x.BorderColor, x.MinLOD,
                        x.MaxLOD, x.ShaderRegister, x.RegisterSpace, x.ShaderVisibility});
  }
  const D3D12_ROOT_SIGNATURE_DESC rd{static_cast<UINT>(params.size()), params.empty() ? nullptr : params.data(),
                                     static_cast<UINT>(samplers.size()), samplers.empty() ? nullptr : samplers.data(),
                                     static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(d.flags)};
  Microsoft::WRL::ComPtr<ID3DBlob> blob, text;
  const HRESULT hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &text);
  if (FAILED(hr) || !blob) {
    error = text ? std::string(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize()) : "refused";
    char code[16];
    std::snprintf(code, sizeof code, " (0x%08lx)", static_cast<unsigned long>(hr));
    error += code;
    return {};
  }
  const auto* b = static_cast<const uint8_t*>(blob->GetBufferPointer());
  return std::vector<uint8_t>(b, b + blob->GetBufferSize());
}

// Its parameters, for the log: [type visibility register space count ranges(type count register space offset)].
std::string describe(const RootSignatureDesc& d) {
  std::string out;
  for (size_t i = 0; i < d.parameters.size(); ++i) {
    const RootParameter& p = d.parameters[i];
    out += " [" + std::to_string(i) + ": type " + std::to_string(p.type) + " vis " + std::to_string(p.visibility);
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      for (const RootRange& r : p.ranges) {
        out += " (" + std::to_string(r.type) + " n " + (r.count == UINT32_MAX ? std::string("all") : std::to_string(r.count)) + " r" +
               std::to_string(r.base_register) + " s" + std::to_string(r.space) + " at " +
               (r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? std::string("next") : std::to_string(r.table_offset)) + ")";
      }
    } else {
      out += " r" + std::to_string(p.shader_register) + " s" + std::to_string(p.space);
      if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) out += " n " + std::to_string(p.constants);
    }
    out += "]";
  }
  return out;
}

// A description as D3D12 1.1 takes it (descriptors volatile, their data volatile: 1.0's meaning,
// as the host heaps' slots are made again when the title's change), serialized by D3D12 itself.
std::vector<uint8_t> host_serialize_1_1(const RootSignatureDesc& d, std::string& error) {
  std::vector<D3D12_ROOT_PARAMETER1> params(d.parameters.size());
  std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges(d.parameters.size());
  for (size_t i = 0; i < d.parameters.size(); ++i) {
    const RootParameter& p = d.parameters[i];
    D3D12_ROOT_PARAMETER1& q = params[i];
    q.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(p.type);
    q.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(p.visibility);
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      for (const RootRange& r : p.ranges) {
        const bool sampler = r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        const auto flags = sampler ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                                   : D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
        ranges[i].push_back({static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(r.type), r.count, r.base_register, r.space, flags, r.table_offset});
      }
      q.DescriptorTable = {static_cast<UINT>(ranges[i].size()), ranges[i].empty() ? nullptr : ranges[i].data()};
    } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      q.Constants = {p.shader_register, p.space, p.constants};
    } else {
      q.Descriptor = {p.shader_register, p.space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    }
  }
  std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
  for (const D3D12_STATIC_SAMPLER_DESC1& x : d.samplers) {
    samplers.push_back({x.Filter, x.AddressU, x.AddressV, x.AddressW, x.MipLODBias, x.MaxAnisotropy, x.ComparisonFunc, x.BorderColor, x.MinLOD,
                        x.MaxLOD, x.ShaderRegister, x.RegisterSpace, x.ShaderVisibility});
  }
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC v{};
  v.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  v.Desc_1_1 = {static_cast<UINT>(params.size()), params.empty() ? nullptr : params.data(), static_cast<UINT>(samplers.size()),
                samplers.empty() ? nullptr : samplers.data(), static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(d.flags)};
  Microsoft::WRL::ComPtr<ID3DBlob> blob, text;
  const HRESULT hr = D3D12SerializeVersionedRootSignature(&v, &blob, &text);
  if (FAILED(hr) || !blob) {
    error = text ? std::string(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize()) : "refused";
    char code[16];
    std::snprintf(code, sizeof code, " (0x%08lx)", static_cast<unsigned long>(hr));
    error += code;
    return {};
  }
  const auto* b = static_cast<const uint8_t*>(blob->GetBufferPointer());
  return std::vector<uint8_t>(b, b + blob->GetBufferSize());
}

// The lift names registers it found no resource for in spaces from 1000 (lift_root_signature):
// slots and static samplers the program does not read.
constexpr uint32_t kUnusedSpace = 1000;
// Places of the title's own that no program reads keep their slot in spaces of their own.
constexpr uint32_t kTitleOnlySpace = 2000;

void say_once(const std::string& what) {
  static std::mutex lock;
  static std::set<std::string> told;
  std::lock_guard g(lock);
  if (told.size() < 64 && told.insert(what).second) logf("d3d12x: lifted root signature: %s", what.c_str());
}

// The programs' root signatures merged over the title's (lifted_root_signature).
bool merge_lifted(const RootSignatureDesc* title, const std::vector<RootSignatureDesc>& programs, RootSignatureDesc& out) {
  out = {};
  out.version = 2;
  out.flags = title ? (title->flags & 0xFFFu) : 0u;
  out.heap_uavs = false;
  size_t n = title ? title->parameters.size() : 0;
  for (const RootSignatureDesc& p : programs) {
    out.flags |= p.flags & 0xFFFu;
    out.heap_uavs = out.heap_uavs || p.heap_uavs;
    n = std::max(n, p.parameters.size());
  }
  out.parameters.resize(n);
  for (size_t k = 0; k < n; ++k) {
    RootParameter& q = out.parameters[k];
    const RootParameter* t = title && k < title->parameters.size() ? &title->parameters[k] : nullptr;
    // The type: the title's (its arguments are set by it), else the first program's.
    const RootParameter* first = nullptr;
    for (const RootSignatureDesc& p : programs) {
      if (k < p.parameters.size()) {
        first = &p.parameters[k];
        break;
      }
    }
    q.type = t ? t->type : first->type;
    q.visibility = D3D12_SHADER_VISIBILITY_ALL;
    bool real = false;  // a root view's or constants' register some program reads
    for (const RootSignatureDesc& p : programs) {
      if (k >= p.parameters.size()) continue;
      const RootParameter& a = p.parameters[k];
      if (a.type != q.type) {
        say_once("slot " + std::to_string(k) + ": a program's type " + std::to_string(a.type) + ", the title's " + std::to_string(q.type));
        return false;
      }
      if (q.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        for (const RootRange& r : a.ranges) {
          if (r.space >= kUnusedSpace) continue;
          bool have = false;
          for (RootRange& m : q.ranges) {
            if (m.type != r.type || m.base_register != r.base_register || m.space != r.space) continue;
            if (m.table_offset != r.table_offset || m.count != r.count) {
              say_once("slot " + std::to_string(k) + ": register " + std::to_string(r.base_register) + " space " + std::to_string(r.space) +
                       " at two places of its table");
              return false;
            }
            have = true;
            m.structure = m.structure || r.structure;
            // Typed where any program reads it typed (the other reads no typed view as raw: a
            // census in native_views.cpp counts the slots a typed range found otherwise).
            if (!r.typed.empty()) {
              std::vector<uint32_t> both;
              std::set_union(m.typed.begin(), m.typed.end(), r.typed.begin(), r.typed.end(), std::back_inserter(both));
              m.typed = std::move(both);
            }
          }
          if (!have) q.ranges.push_back(r);
        }
      } else {
        q.constants = std::max(q.constants, a.constants);
        if (a.space >= kUnusedSpace) continue;
        if (real && (q.shader_register != a.shader_register || q.space != a.space)) {
          say_once("slot " + std::to_string(k) + ": two programs read it as two registers");
          return false;
        }
        q.shader_register = a.shader_register;
        q.space = a.space;
        real = true;
      }
    }
    if (q.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      if (q.ranges.empty()) {
        // No program reads this table: one range of its own, so the slot stays (the title sets it).
        const bool samplers = t && !t->ranges.empty() && t->ranges[0].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        q.ranges.push_back({samplers ? 3u : 0u, 1, 0, kTitleOnlySpace + static_cast<uint32_t>(k), 0, 0});
      }
    } else if (!real) {
      // No program reads it: a register of its own, so the slot stays (the title sets it).
      q.shader_register = 0;
      q.space = kTitleOnlySpace + static_cast<uint32_t>(k);
    }
    if (q.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      q.constants = std::max(q.constants, t ? t->constants : 0u);
      if (!q.constants) q.constants = 1;
    }
  }
  // Hit-triangle positions' root SRVs, after every slot (the title's arguments never reach them).
  for (const RootSignatureDesc& p : programs) {
    for (const RootParameter& a : p.positions) {
      bool have = false;
      for (size_t k = n; k < out.parameters.size(); ++k) {
        const RootParameter& m = out.parameters[k];
        if (m.shader_register != a.shader_register) continue;
        if (m.positions != a.positions || m.structure_register != a.structure_register || m.structure_space != a.structure_space) {
          say_once("t" + std::to_string(a.shader_register) + " space " + std::to_string(kPositionsSpace) + ": two programs read two kinds of positions there");
          return false;
        }
        have = true;
      }
      if (!have) out.parameters.push_back(a);
    }
  }
  // Static samplers: those the programs read (their states from the code's S# words).
  for (const RootSignatureDesc& p : programs) {
    for (const D3D12_STATIC_SAMPLER_DESC1& s : p.samplers) {
      if (s.RegisterSpace >= kUnusedSpace) continue;
      bool have = false;
      for (const D3D12_STATIC_SAMPLER_DESC1& m : out.samplers) {
        if (m.ShaderRegister != s.ShaderRegister || m.RegisterSpace != s.RegisterSpace) continue;
        if (std::memcmp(&m, &s, sizeof s) != 0) say_once("static sampler s" + std::to_string(s.ShaderRegister) + ": two states (the first kept)");
        have = true;
      }
      if (!have) {
        D3D12_STATIC_SAMPLER_DESC1 c = s;
        c.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        c.Flags = D3D12_SAMPLER_FLAG_NONE;
        out.samplers.push_back(c);
      }
    }
  }
  return true;
}

}  // namespace

const LiftedRoot* lifted_root_signature(const void* title_object, const std::vector<RootSignatureDesc>& programs) {
  return lifted_root_signature_of(root_signature_desc(title_object), programs);
}

void load_lifted_writes(const std::filesystem::path& lifted_dir, const std::string& marker, RootSignatureDesc& desc) {
  std::ifstream in(lifted_dir / (marker + ".writes"));
  std::string word;
  int value = 1;
  desc.heap_uavs = !(in >> word >> value) || word != "heap-uav" || value != 0;
}

const LiftedRoot* lifted_root_signature_of(const RootSignatureDesc* title, const std::vector<RootSignatureDesc>& programs) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu || programs.empty()) return nullptr;
  RootSignatureDesc d;
  if (!merge_lifted(title, programs, d)) return nullptr;
  std::string error;
  std::vector<uint8_t> blob = host_serialize_1_1(d, error);
  if (blob.empty()) {
    say_once("D3D12's serializer refused one: " + error + ";" + describe(d));
    return nullptr;
  }
  static std::mutex lock;
  static std::map<std::vector<uint8_t>, std::unique_ptr<LiftedRoot>> made;  // never freed: pipelines keep pointers
  // Keyed by the blob and the structure and typed marks (which the blob does not hold): one host
  // root signature per blob would bind a structure's or a typed buffer's slots as another
  // program's buffers.
  std::vector<uint8_t> key = blob;
  key.push_back(d.heap_uavs ? 1 : 0);
  for (const RootParameter& p : d.parameters) {
    for (const RootRange& r : p.ranges) {
      key.push_back(r.structure ? 1 : 0);
      const uint32_t typed = static_cast<uint32_t>(r.typed.size());
      key.insert(key.end(), reinterpret_cast<const uint8_t*>(&typed), reinterpret_cast<const uint8_t*>(&typed) + 4);
      for (const uint32_t j : r.typed) key.insert(key.end(), reinterpret_cast<const uint8_t*>(&j), reinterpret_cast<const uint8_t*>(&j) + 4);
    }
    if (p.positions) {
      for (const uint32_t v : {p.positions, p.structure_register, p.structure_space}) key.insert(key.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
    }
  }
  std::lock_guard g(lock);
  std::unique_ptr<LiftedRoot>& e = made[key];
  const uint32_t generation = present::gpu_generation();
  if (e && e->generation == generation) return e->root ? e.get() : nullptr;
  if (!e) e = std::make_unique<LiftedRoot>();
  if (e->root) e->root->Release();
  e->root = nullptr;
  e->desc = std::move(d);
  e->blob = blob;
  e->generation = generation;
  const HRESULT hr = gpu->device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&e->root));
  if (FAILED(hr)) {
    e->root = nullptr;
    say_once("the host refused one (" + std::to_string(static_cast<long>(hr)) + "):" + describe(e->desc));
    return nullptr;
  }
  return e.get();
}

bool mark_ranges(RootSignatureDesc& desc, const std::vector<uint8_t>& dxil, const std::string& marker) {
  std::string error;
  const auto c = shader::parse_container(dxil, error);
  const shader::Part* psv0 = c ? c->find("PSV0") : nullptr;
  shader::LiftInfo info;
  if (!psv0 || !shader::read_psv0(psv0->data, info, error)) {
    say_once("program " + marker + ": its PSV0 could not be read (" + error + "): its structures, if any, are not marked");
    return false;
  }
  constexpr uint32_t kStructureKind = 16;  // dxil::ResourceKind RTAccelerationStructure
  for (const shader::LiftResource& res : info.resources) {
    if (res.kind != kStructureKind) continue;
    for (uint32_t reg = res.lo; reg <= res.hi && reg != UINT32_MAX; ++reg) {
      bool found = false;
      for (RootParameter& p : desc.parameters) {
        if (p.type == D3D12_ROOT_PARAMETER_TYPE_SRV && p.shader_register == reg && p.space == res.space) {
          say_once("program " + marker + ": structure t" + std::to_string(reg) + " space " + std::to_string(res.space) +
                   " is a root view: bound as the title's address, not a structure");
          found = true;
          continue;
        }
        if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        // Ranges with explicit offsets (an appended range's is where the one before it ended),
        // so a range can be split around the structure's register.
        uint32_t at = 0;
        for (RootRange& r : p.ranges) {
          if (r.table_offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) r.table_offset = at;
          at = r.count == UINT32_MAX ? at : r.table_offset + r.count;
        }
        for (size_t k = 0; k < p.ranges.size(); ++k) {
          RootRange r = p.ranges[k];
          if (r.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || r.space != res.space || reg < r.base_register ||
              (r.count != UINT32_MAX && reg - r.base_register >= r.count)) {
            continue;
          }
          found = true;
          if (r.structure) break;
          if (r.count == 1) {
            p.ranges[k].structure = true;
            break;
          }
          if (r.count == UINT32_MAX) {
            say_once("program " + marker + ": structure t" + std::to_string(reg) + " in an unbounded range: not marked");
            break;
          }
          const uint32_t j = reg - r.base_register;
          std::vector<RootRange> parts;
          if (j) parts.push_back({r.type, j, r.base_register, r.space, r.flags, r.table_offset});
          parts.push_back({r.type, 1, reg, r.space, r.flags, r.table_offset + j, true});
          if (j + 1 < r.count) parts.push_back({r.type, r.count - j - 1, reg + 1, r.space, r.flags, r.table_offset + j + 1});
          p.ranges.erase(p.ranges.begin() + static_cast<std::ptrdiff_t>(k));
          p.ranges.insert(p.ranges.begin() + static_cast<std::ptrdiff_t>(k), parts.begin(), parts.end());
          break;
        }
      }
      if (!found) say_once("program " + marker + ": structure t" + std::to_string(reg) + " space " + std::to_string(res.space) + " is in no range of its root signature");
    }
  }
  // Typed buffers (PSV0 SRVTyped 3 or UAVTyped 6 of kind TypedBuffer 10): marked in their table
  // range's `typed` (a root view cannot be typed in D3D12, and the lift binds none so).
  constexpr uint32_t kSrvTyped = 3, kUavTyped = 6, kTypedBuffer = 10;
  for (const shader::LiftResource& res : info.resources) {
    if (res.kind != kTypedBuffer || (res.type != kSrvTyped && res.type != kUavTyped)) continue;
    const uint32_t want = res.type == kSrvTyped ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    const char letter = res.type == kSrvTyped ? 't' : 'u';
    for (uint32_t reg = res.lo; reg <= res.hi && reg != UINT32_MAX; ++reg) {
      bool found = false;
      for (RootParameter& p : desc.parameters) {
        if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
        for (RootRange& r : p.ranges) {
          if (r.type != want || r.space != res.space || reg < r.base_register || (r.count != UINT32_MAX && reg - r.base_register >= r.count)) continue;
          found = true;
          const uint32_t j = reg - r.base_register;
          const auto at = std::lower_bound(r.typed.begin(), r.typed.end(), j);
          if (at == r.typed.end() || *at != j) r.typed.insert(at, j);
        }
      }
      if (!found) {
        say_once("program " + marker + ": typed buffer " + letter + std::to_string(reg) + " space " + std::to_string(res.space) +
                 " is in no table range (a root view or the heap): made as the title's descriptor says, not typed");
      }
    }
  }
  // Hit-triangle positions: raw SRVs in kPositionsSpace the title's slots do not hold. t0 the
  // arena; t(1 + n) the instance table of the program's n-th structure register, in (space,
  // register) order.
  std::vector<std::pair<uint32_t, uint32_t>> structures;  // (space, register)
  for (const shader::LiftResource& res : info.resources) {
    if (res.kind != kStructureKind) continue;
    for (uint32_t reg = res.lo; reg <= res.hi && reg != UINT32_MAX; ++reg) structures.emplace_back(res.space, reg);
  }
  std::sort(structures.begin(), structures.end());
  constexpr uint32_t kSrvRaw = 4, kRawBuffer = 11;  // PSV0's resource type and dxil::ResourceKind
  const auto held = [&](uint32_t reg) {
    for (const RootParameter& p : desc.parameters) {
      if (p.type == D3D12_ROOT_PARAMETER_TYPE_SRV && p.shader_register == reg && p.space == kPositionsSpace) return true;
      if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
      for (const RootRange& r : p.ranges) {
        if (r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && r.space == kPositionsSpace && reg >= r.base_register &&
            (r.count == UINT32_MAX || reg - r.base_register < r.count)) {
          return true;
        }
      }
    }
    return false;
  };
  desc.positions.clear();
  for (const shader::LiftResource& res : info.resources) {
    if (res.space != kPositionsSpace || res.type != kSrvRaw || res.kind != kRawBuffer) continue;
    for (uint32_t reg = res.lo; reg <= res.hi && reg != UINT32_MAX; ++reg) {
      if (held(reg)) continue;
      RootParameter q;
      q.type = D3D12_ROOT_PARAMETER_TYPE_SRV;
      q.visibility = D3D12_SHADER_VISIBILITY_ALL;
      q.shader_register = reg;
      q.space = kPositionsSpace;
      if (reg == 0) {
        q.positions = kPositionsArena;
      } else if (reg - 1 < structures.size()) {
        q.positions = kPositionsTable;
        q.structure_space = structures[reg - 1].first;
        q.structure_register = structures[reg - 1].second;
      } else {
        say_once("program " + marker + ": t" + std::to_string(reg) + " space " + std::to_string(kPositionsSpace) + " names no structure (" +
                 std::to_string(structures.size()) + " structures): not bound");
        continue;
      }
      desc.positions.push_back(q);
    }
  }
  return true;
}

ID3D12RootSignature* host_root_signature(const void* object, std::vector<uint8_t>* blob_out) {
  Object* o = object_of_kind(const_cast<void*>(object), root_signature_kind());
  present::HostGpu* gpu = present::host_gpu();
  if (!o || !gpu) return nullptr;
  auto* rs = static_cast<RootSignature*>(o);
  // As D3D12 1.0 describes it: every descriptor and its data volatile (the host heaps' slots are
  // made when draws are recorded, and made again when the title's slots change), and only
  // D3D12's own flags (the console's are above them).
  RootSignatureDesc d = rs->desc;
  d.version = 1;
  d.flags &= 0xFFFu;
  for (RootParameter& p : d.parameters) {
    p.flags = 0;
    for (RootRange& r : p.ranges) r.flags = 0;
  }
  for (D3D12_STATIC_SAMPLER_DESC1& s : d.samplers) s.Flags = D3D12_SAMPLER_FLAG_NONE;
  std::lock_guard g(rs->host_lock);
  const uint32_t generation = present::gpu_generation();
  if (rs->host_generation == generation) {
    if (blob_out) *blob_out = rs->host_blob;
    return rs->host.Get();
  }
  rs->host.Reset();
  rs->host_generation = generation;
  // Serialized by D3D12 itself, which says what it refuses.
  std::string error;
  rs->host_blob = host_serialize(d, error);
  if (blob_out) *blob_out = rs->host_blob;
  const HRESULT made = rs->host_blob.empty() ? E_INVALIDARG
                                             : gpu->device->CreateRootSignature(0, rs->host_blob.data(), rs->host_blob.size(), IID_PPV_ARGS(&rs->host));
  if (FAILED(made)) {
    static std::atomic<int> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 32) {
      logf("d3d12x: the host takes no root signature like the title's %p (flags 0x%x, %zu samplers; %s): 0x%08lx;%s", object, d.flags, d.samplers.size(),
           error.empty() ? "D3D12's serializer took it" : error.c_str(), static_cast<unsigned long>(made), describe(d).c_str());
    }
  }
  return rs->host.Get();
}

std::vector<uint8_t> title_root_bytes(const void* object) {
  Object* o = object_of_kind(const_cast<void*>(object), root_signature_kind());
  return o ? static_cast<RootSignature*>(o)->bytes : std::vector<uint8_t>{};
}

HRESULT create_root_signature(uint32_t node_mask, const void* data, size_t size, const GUID* /*riid*/, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  RootSignatureDesc d;
  if (!parse_root_signature(data, size, d)) {
    logf("d3d12x: CreateRootSignature(%zu bytes): not a root signature we can read", size);
    return E_INVALIDARG;
  }
  auto* rs = make_object<RootSignature>(root_signature_kind());
  rs->desc = std::move(d);
  rs->bytes.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
    logf("d3d12x: CreateRootSignature(node mask %u, %zu bytes: version %u, %zu parameters, %zu samplers, flags 0x%x) = %p",
         node_mask, size, rs->desc.version, rs->desc.parameters.size(), rs->desc.samplers.size(), rs->desc.flags,
         static_cast<void*>(rs));
  }
  *out = rs;
  return S_OK;
}

}  // namespace am::rt::d3d12x

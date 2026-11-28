#pragma once

// The tests' way through our own DXIL: HLSL (the translator's subset) compiled by
// shader/dxil/hlsl.h into a module, finished, written as bitcode and made a signed container by
// DXC's assembler and validator. When the validator computes other shader flags than ours, its
// are taken (and said: Module::finish should learn them).

#include <windows.h>

#include <cstdio>
#include <string>
#include <string_view>

#include "host/dxc_compile.h"
#include "shader/dxil/dxil.h"
#include "shader/dxil/hlsl.h"

namespace am::test {

inline host::CompileResult assemble_module(shader::dxil::Module& m) {
  host::CompileResult r;
  std::string error;
  if (!m.finish(error)) {
    r.messages = error;
    return r;
  }
  std::vector<uint8_t> bc = shader::dxil::write_bitcode(m);
  // AM_DXIL_LLVM_PASSES="-pass ...": DXC's LLVM passes run on it first (as am-shaders does).
  if (char text[1024] = {}; GetEnvironmentVariableA("AM_DXIL_LLVM_PASSES", text, sizeof text) && text[0]) {
    std::vector<std::wstring> passes;
    std::wstring w;
    for (const char* q = text;; ++q) {
      if (*q == ' ' || *q == 0) {
        if (!w.empty()) passes.push_back(w);
        w.clear();
        if (*q == 0) break;
      } else {
        w += static_cast<wchar_t>(*q);
      }
    }
    const host::CompileResult o = host::optimize_dxil(bc, passes);
    if (o.ok) bc = o.dxil;
  }
  // AM_DXIL_BC=<file>: the module's bitcode kept there (llvm-bcanalyzer -dump reads it).
  if (char path[512] = {}; GetEnvironmentVariableA("AM_DXIL_BC", path, sizeof path) && path[0]) {
    if (FILE* f = nullptr; fopen_s(&f, path, "wb") == 0 && f) {
      std::fwrite(bc.data(), 1, bc.size(), f);
      std::fclose(f);
    }
  }
  r = host::assemble_dxil(bc);
  uint64_t flags = 0;
  if (!r.ok && shader::dxil::validator_flags(r.messages, flags)) {
    std::printf("    the validator wants flags 0x%llx (ours 0x%llx)\n", static_cast<unsigned long long>(flags),
                static_cast<unsigned long long>(m.shader_flags()));
    m.set_flags(flags);
    r = host::assemble_dxil(shader::dxil::write_bitcode(m));
  }
  return r;
}

// AM_DXIL_DUMP=<folder>: a program our compiler or the validator refuses is written there
// (ours-<n>.hlsl), and the message names it.
inline void dump_refused(std::string_view hlsl, host::CompileResult& r) {
  char dir[512] = {};
  if (!GetEnvironmentVariableA("AM_DXIL_DUMP", dir, sizeof dir) || !dir[0]) return;
  static int n = 0;
  const std::string path = std::string(dir) + "\\ours-" + std::to_string(++n) + ".hlsl";
  FILE* f = nullptr;
  if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return;
  std::fwrite(hlsl.data(), 1, hlsl.size(), f);
  std::fclose(f);
  r.messages = "(" + path + ") " + r.messages;
}

inline host::CompileResult compile_ours(std::string_view hlsl, std::string_view entry, std::string_view profile = {}) {
  shader::dxil::Module m;
  host::CompileResult r;
  if (!shader::dxil::compile_hlsl(hlsl, entry, m, r.messages, profile)) {
    r.messages = "our compiler: " + r.messages;
    dump_refused(hlsl, r);
    return r;
  }
  r = assemble_module(m);
  if (!r.ok) dump_refused(hlsl, r);
  return r;
}

// AM_DXIL=1: the translator's tests take the goto form through our compiler instead of DXC.
inline bool use_ours() {
  char v[8] = {};
  return GetEnvironmentVariableA("AM_DXIL", v, sizeof v) && v[0] == '1';
}

}  // namespace am::test

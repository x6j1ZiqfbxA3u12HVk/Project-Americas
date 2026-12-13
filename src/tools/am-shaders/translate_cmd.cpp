// am-shaders translate / tsurvey: the shader translator on the corpus.

#include <windows.h>
#include <process.h>
#include <share.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <mutex>
#include <thread>
#include <vector>

#include "core/file_view.h"
#include "core/compile_state.h"
#include "core/progress.h"
#include "core/json.h"
#include "core/sha256.h"
#include "core/text.h"
#include "host/dxc_compile.h"
#include "shader/console_program.h"
#include "shader/container.h"
#include "shader/dxil/dxil.h"
#include "shader/dxil/hlsl.h"
#include "shader/rdna2.h"
#include "shader/stage_io.h"
#include "shader/translate.h"
#include "survey.h"

namespace fs = std::filesystem;

namespace am::tools {

std::string marker_of(std::span<const uint8_t> code);

namespace {

// The programs that take the slot form (TranslateInput::slot_map): slot-form.txt in the DXIL
// folder, read before the work starts (load_slot_form); --slots: every program (the lab).
std::set<std::string> g_slot_form;
bool g_slot_form_all = false;

void load_slot_form(const fs::path& dxil_dir) {
  g_slot_form.clear();
  std::ifstream in(dxil_dir / shader::kSlotFormFile);
  for (std::string m; std::getline(in, m);) {
    while (!m.empty() && (m.back() == '\r' || m.back() == ' ')) m.pop_back();
    if (m.size() == 48) g_slot_form.insert(m);
  }
}

// Worker threads with a 256 MiB stack reservation (address space; pages are committed as used):
// DXC recurses deeply on the largest programs (2 MB of HLSL). am-shaders.exe gives every thread
// that much (its /STACK); the game executable, which runs the same compiles with --compile, gives
// 16 MiB, so the compiles start their own threads.
class Workers {
 public:
  template <class F>
  Workers(unsigned count, F f) : body_(std::move(f)) {
    for (unsigned k = 0; k < count; ++k) {
      const uintptr_t h = _beginthreadex(nullptr, 256u << 20, &Workers::run, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
      if (h) threads_.push_back(reinterpret_cast<HANDLE>(h));
    }
    if (threads_.empty()) body_();  // no thread could start: the work on this one
  }
  ~Workers() {
    for (HANDLE h : threads_) {
      WaitForSingleObject(h, INFINITE);
      CloseHandle(h);
    }
  }

 private:
  static unsigned __stdcall run(void* self) {
    static_cast<Workers*>(self)->body_();
    return 0;
  }
  std::function<void()> body_;
  std::vector<HANDLE> threads_;
};

std::vector<fs::path> containers(const fs::path& dir) {
  std::vector<fs::path> files;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.path().extension() == L".dxbc") files.push_back(e.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

struct Loaded {
  std::vector<uint8_t> bytes;  // the container
  shader::ConsoleShader shader;
};

std::optional<Loaded> load(const fs::path& file, std::string& error) {
  auto view = FileView::open(file, error);
  if (!view) return std::nullopt;
  Loaded out;
  out.bytes.assign(view->bytes().begin(), view->bytes().end());
  const auto c = shader::parse_container(out.bytes, error);
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  if (!dxil) {
    if (error.empty()) error = "no DXIL part";
    return std::nullopt;
  }
  auto s = shader::read_console_shader(dxil->data, error);
  if (!s) return std::nullopt;
  out.shader = std::move(*s);
  return out;
}

// The translator's input for a program; vertex and pixel shaders also get their interface.
// A failure to read it leaves the interface empty, and `io_error` says why.
shader::TranslateInput input_of(const std::vector<uint8_t>& container, const shader::NativeBlob& b,
                                const shader::NativeProgram& p, std::string* io_error = nullptr) {
  shader::TranslateInput in;
  if (p.stage == shader::HwStage::Vs || p.stage == shader::HwStage::Ps || p.stage == shader::HwStage::Ms) {
    std::string why;
    if (!shader::read_stage_io(container, b, p, in, why) && io_error) *io_error = why;
  }
  in.ms_threads = p.ms_threads;
  in.ms_max_vertices = p.ms_max_vertices;
  in.ms_max_primitives = p.ms_max_primitives;
  in.ms_user_sgprs = p.ms_user_sgprs;
  const auto bytes = b.code(p);
  in.code = {reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4};
  in.stage = p.stage;
  in.wave32 = p.wave32;
  in.vgprs = p.vgprs;
  in.lds_bytes = p.lds_bytes;
  in.cs_rsrc2 = p.cs_rsrc2;
  in.ps_input_addr = p.ps_input_addr;
  for (int k = 0; k < 3; ++k) in.cs_threads[k] = p.cs_threads[k];
  in.root_layout = p.root_layout;
  in.slot_map = g_slot_form_all || (!g_slot_form.empty() && g_slot_form.count(marker_of(bytes)) != 0);
  // The ray-tracing structure builder's programs (root parameters in a spilled user-data table:
  // every one at user-data dword 16 or above) are dispatched by counts of threads.
  if (p.stage == shader::HwStage::Cs) {
    bool spilled = false, low = false;
    for (const shader::RootArrival& r : p.root_layout) {
      if (r.root == 4 || r.sgprs == 0) continue;
      (r.user >= 16 ? spilled : low) = true;
    }
    in.counted_in_threads = spilled && !low;
  }
  return in;
}

}  // namespace

void slot_form_for_all() { g_slot_form_all = true; }

int translate(const std::string& wanted, const fs::path& pack_dir, const fs::path& out_dir) {
  // A program's 48-digit marker: that program alone, as the shader service translates and
  // compiles it (runtime binding; -O0 over 1 MiB), with its form, size, nesting and compile time.
  // "<ps>~<ms>" (97 characters): the pixel program linked to that mesh program, its inputs laid
  // out as the mesh program writes its outputs (as the service makes it, and runs ask for it).
  const bool linked = wanted.size() == 97 && wanted[48] == '~';
  const std::string own = linked ? wanted.substr(0, 48) : wanted;
  if (own.size() == 48) {
    std::vector<fs::path> files = containers(pack_dir);
    std::error_code dir_ec;
    for (const auto& e : fs::directory_iterator(pack_dir.parent_path() / L"runtime", dir_ec)) {
      if (e.path().extension() == L".dxbc") files.push_back(e.path());
    }
    std::vector<shader::StageOutput> mesh_outputs;
    bool mesh_found = false;
    for (const fs::path& f : files) {
      if (!linked || mesh_found) break;
      std::string error;
      const auto shader = load(f, error);
      if (!shader) continue;
      for (const shader::NativeBlob& b : shader->shader.blobs) {
        for (const shader::NativeProgram& pr : b.programs) {
          if (mesh_found || marker_of(b.code(pr)) != wanted.substr(49)) continue;
          mesh_outputs = input_of(shader->bytes, b, pr).outputs;
          mesh_found = true;
        }
      }
    }
    if (linked && !mesh_found) {
      std::printf("%s: its mesh program is in no container\n", wanted.c_str());
      return 1;
    }
    for (const fs::path& f : files) {
      std::string error;
      const auto shader = load(f, error);
      if (!shader) continue;
      for (const shader::NativeBlob& b : shader->shader.blobs) {
        for (const shader::NativeProgram& pr : b.programs) {
          if (marker_of(b.code(pr)) != own) continue;
          // AM_SHADERS_OURS=1: the goto form through our own compiler (shader/dxil) instead of DXC.
          // AM_SHADERS_OURS=nested: the structured form at any depth through ours instead.
          char ours_form[16] = {};
          const bool ours = GetEnvironmentVariableA("AM_SHADERS_OURS", ours_form, sizeof ours_form) != 0;
          const bool nested = std::string(ours_form) == "nested";
          shader::TranslateInput tin = input_of(shader->bytes, b, pr);
          if (linked && !shader::link_to_mesh(tin, mesh_outputs)) {
            std::printf("%s: it reads attributes past its mesh program's outputs\n", wanted.c_str());
            return 1;
          }
          tin.goto_form = ours && !nested;
          tin.any_depth = nested;
          // AM_SHADERS_UNIFORM=1 (prototype, user 2026-12-02: lab only, no recompile): the wave's
          // scalars kept uniform (TranslateInput::uniform_scalars).
          tin.uniform_scalars = GetEnvironmentVariableA("AM_SHADERS_UNIFORM", nullptr, 0) != 0;
          // AM_SHADERS_SPLIT=<parts> (with AM_SHADERS_OURS=1): also the program in parts
          // (split mode), each written as <marker>.part<n>.hlsl / .dxil.
          char split_text[16] = {};
          if (GetEnvironmentVariableA("AM_SHADERS_SPLIT", split_text, sizeof split_text)) {
            tin.split_parts = static_cast<uint32_t>(std::strtoul(split_text, nullptr, 10));
          }
          const shader::Translation t = shader::translate(tin, shader::Binding::Runtime);
          if (!t.ok) {
            std::printf("%s: not translated: %s\n", wanted.c_str(), t.failure.c_str());
            return 1;
          }
          int depth = 0, deepest = 0;
          for (const char ch : t.hlsl) {
            if (ch == '{' || ch == '(') deepest = std::max(deepest, ++depth);
            else if (ch == '}' || ch == ')') --depth;
          }
          const bool chained = t.hlsl.find("uint am_go0 = 0u;") != std::string::npos;
          std::error_code ec;
          fs::create_directories(out_dir, ec);
          const fs::path hlsl = out_dir / widen(wanted + ".hlsl");
          std::ofstream(hlsl, std::ios::binary) << t.hlsl;
          std::printf("%s: %s, %s form, %s, %zu KiB of HLSL, nesting %d (nested form %d) (%s)\n", wanted.c_str(),
                      shader::hw_stage_name(pr.stage), !t.structured ? "dispatcher" : chained ? "chained structured" : "structured",
                      t.lanes ? "lanes as threads" : "the wave's masks", t.hlsl.size() >> 10, deepest, t.nested_depth,
                      narrow(hlsl.wstring()).c_str());
          if (!t.lanes && !shader::mask_conflict().empty()) std::printf("  masks because of %s\n", shader::mask_conflict().c_str());
          // Where its root parameters arrive (root type, user-data dword, root parameter, SGPRs):
          // dwords 16 and above are in the spilled table, at byte 4 * (dword - 16).
          if (!pr.root_layout.empty()) {
            std::printf("  root layout:");
            for (const shader::RootArrival& r : pr.root_layout) std::printf(" [root %u s%u param %u, %u]", r.root, r.user, r.slot, r.sgprs);
            std::printf("\n");
          }
          std::fflush(stdout);
          // AM_SHADERS_O0=1: unoptimized over 1 MiB, as the service once did (to compare what the driver does).
          const bool huge = t.hlsl.size() > (1u << 20) && GetEnvironmentVariableA("AM_SHADERS_O0", nullptr, 0);
          const auto c0 = std::chrono::steady_clock::now();
          host::CompileResult r;
          if (ours) {
            shader::dxil::Module m;
            // AM_SHADERS_REGS_IN_MEMORY=1: the register arrays in memory (giants).
            const bool regs = GetEnvironmentVariableA("AM_SHADERS_REGS_IN_MEMORY", nullptr, 0) != 0;
            // Driver measurements: AM_DXIL_NONCE=<text> renames the producer (a fresh build, not
            // the driver's cached one); AM_DXIL_SKIP_OPT=1 sets DXIL's skip-optimization flag
            // (bit 0, as DXC's -Od), which the validator does not check.
            char nonce[64] = {};
            if (GetEnvironmentVariableA("AM_DXIL_NONCE", nonce, sizeof nonce) && nonce[0]) {
              m.set_producer(std::string("Project Americas DXIL writer ") + nonce);
            }
            const bool skip_opt = GetEnvironmentVariableA("AM_DXIL_SKIP_OPT", nullptr, 0) != 0;
            if (!shader::dxil::compile_hlsl(t.hlsl, t.entry, m, r.messages, t.profile, regs) || !m.finish(r.messages)) {
              r.messages = "ours: " + r.messages;
            } else {
              if (skip_opt) m.set_flags(m.shader_flags() | 1u);
              // AM_DXIL_LLVM_PASSES="-instcombine -gvn ...": our module through DXC's LLVM
              // optimizer before assembling (an experiment: which of its passes the driver needs).
              char passes_text[1024] = {};
              std::vector<uint8_t> bitcode = shader::dxil::write_bitcode(m);
              if (GetEnvironmentVariableA("AM_DXIL_LLVM_PASSES", passes_text, sizeof passes_text) && passes_text[0]) {
                std::vector<std::wstring> passes;
                std::string p;
                for (const char* q = passes_text;; ++q) {
                  if (*q == ' ' || *q == 0) {
                    if (!p.empty()) passes.push_back(widen(p));
                    p.clear();
                    if (*q == 0) break;
                  } else {
                    p += *q;
                  }
                }
                const auto o0 = std::chrono::steady_clock::now();
                const host::CompileResult o = host::optimize_dxil(bitcode, passes);
                std::printf("%s: DXC's optimizer (%zu passes): %s in %.1f s, %zu -> %zu bytes %s\n", wanted.c_str(), passes.size(),
                            o.ok ? "ok" : "failed", std::chrono::duration<double>(std::chrono::steady_clock::now() - o0).count(), bitcode.size(),
                            o.dxil.size(), o.messages.substr(0, 300).c_str());
                if (o.ok) bitcode = o.dxil;
              }
              r = host::assemble_dxil(bitcode);
              uint64_t flags = 0;
              if (!r.ok && shader::dxil::validator_flags(r.messages, flags)) {
                std::printf("%s: the validator wants flags 0x%llx (ours 0x%llx)\n", wanted.c_str(), static_cast<unsigned long long>(flags),
                            static_cast<unsigned long long>(m.shader_flags()));
                m.set_flags(flags);
                r = host::assemble_dxil(shader::dxil::write_bitcode(m));
              }
            }
          } else {
            r = host::compile_hlsl(t.hlsl, t.entry, t.profile, huge ? std::vector<std::wstring>{L"-O0"} : std::vector<std::wstring>{});
          }
          if (r.ok) {
            std::ofstream(out_dir / widen(wanted + ".dxil"), std::ios::binary)
                .write(reinterpret_cast<const char*>(r.dxil.data()), static_cast<std::streamsize>(r.dxil.size()));
          }
          std::printf("%s: %s in %.1f s (%zu bytes of DXIL)\n", wanted.c_str(), r.ok ? "compiled" : "compile failed",
                      std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count(), r.dxil.size());
          if (!r.ok) std::printf("%s\n", r.messages.substr(0, 2000).c_str());
          // Split mode: each part through ours (and DXC's LLVM passes when AM_DXIL_LLVM_PASSES).
          if (!t.parts.empty()) {
            std::printf("%s: %zu parts, %u bytes of scratch a group (records of %u bytes)\n", wanted.c_str(), t.parts.size(),
                        t.split_group_bytes, t.split_record_bytes);
          }
          size_t parts_made = 0;
          for (size_t pi = 0; pi < t.parts.size(); ++pi) {
            const std::string name = wanted + ".part" + std::to_string(pi);
            std::ofstream(out_dir / widen(name + ".hlsl"), std::ios::binary) << t.parts[pi];
            const auto p0 = std::chrono::steady_clock::now();
            host::CompileResult part_result;
            shader::dxil::Module pm;
            if (!shader::dxil::compile_hlsl(t.parts[pi], "main", pm, part_result.messages, "cs_6_6") || !pm.finish(part_result.messages)) {
              std::printf("%s: ours refused: %s\n", name.c_str(), part_result.messages.substr(0, 400).c_str());
              continue;
            }
            std::vector<uint8_t> bc = shader::dxil::write_bitcode(pm);
            char passes_text[1024] = {};
            if (GetEnvironmentVariableA("AM_DXIL_LLVM_PASSES", passes_text, sizeof passes_text) && passes_text[0]) {
              std::vector<std::wstring> passes;
              std::string w;
              for (const char* q = passes_text;; ++q) {
                if (*q == ' ' || *q == 0) {
                  if (!w.empty()) passes.push_back(widen(w));
                  w.clear();
                  if (*q == 0) break;
                } else {
                  w += *q;
                }
              }
              const host::CompileResult o = host::optimize_dxil(bc, passes);
              if (o.ok) bc = o.dxil;
            }
            part_result = host::assemble_dxil(bc);
            uint64_t flags = 0;
            if (!part_result.ok && shader::dxil::validator_flags(part_result.messages, flags)) {
              pm.set_flags(flags);
              part_result = host::assemble_dxil(shader::dxil::write_bitcode(pm));
            }
            if (part_result.ok) {
              std::ofstream(out_dir / widen(name + ".dxil"), std::ios::binary)
                  .write(reinterpret_cast<const char*>(part_result.dxil.data()), static_cast<std::streamsize>(part_result.dxil.size()));
            }
            std::printf("%s: %zu KiB of HLSL, %s in %.1f s (%zu bytes of DXIL) %s\n", name.c_str(), t.parts[pi].size() >> 10,
                        part_result.ok ? "compiled" : "refused", std::chrono::duration<double>(std::chrono::steady_clock::now() - p0).count(),
                        part_result.dxil.size(), part_result.ok ? "" : part_result.messages.substr(0, 400).c_str());
            if (part_result.ok) ++parts_made;
          }
          // The parts' description (<marker>.split), without the
          // key: installing them in the cache adds the program's .src key.
          if (!t.parts.empty() && parts_made == t.parts.size()) {
            std::ofstream(out_dir / widen(wanted + ".split")) << "parts " << t.parts.size() << " group " << t.split_group_bytes << " record "
                                                              << t.split_record_bytes << "\n";
          }
          return r.ok ? 0 : 1;
        }
      }
    }
    std::fprintf(stderr, "%s: no program with that marker\n", wanted.c_str());
    return 1;
  }
  fs::path file;
  // A container file given by its path (one saved at run time, under cache/shaders/runtime), or
  // the pack's by hash prefix.
  if (std::error_code fe; wanted.find_first_of("\\/") != std::string::npos && fs::is_regular_file(widen(wanted), fe)) {
    file = widen(wanted);
  }
  for (const fs::path& f : file.empty() ? containers(pack_dir) : std::vector<fs::path>{}) {
    if (istarts_with_ascii(narrow(f.filename().wstring()), wanted)) {
      file = f;
      break;
    }
  }
  std::string error;
  const auto shader = file.empty() ? std::nullopt : load(file, error);
  if (!shader) {
    std::fprintf(stderr, "%s: %s\n", wanted.c_str(), file.empty() ? "no such container" : error.c_str());
    return 1;
  }
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  int index = 0, failed = 0;
  for (const shader::NativeBlob& b : shader->shader.blobs) {
    for (const shader::NativeProgram& p : b.programs) {
      std::string io_error;
      const shader::TranslateInput in = input_of(shader->bytes, b, p, &io_error);
      if (!io_error.empty()) std::printf("  interface: %s\n", io_error.c_str());
      const shader::Translation t = shader::translate(in, shader::Binding::Test);
      const std::string stem = narrow(file.stem().wstring()) + "_" + std::to_string(index++);
      if (!t.ok) {
        std::printf("%s: %s: not translated: %s\n", stem.c_str(), shader::hw_stage_name(p.stage), t.failure.c_str());
        for (const auto& [k, n] : t.unsupported) std::printf("    %4d  %s\n", n, k.c_str());
        ++failed;
        continue;
      }
      const fs::path hlsl = out_dir / widen(stem + ".hlsl");
      std::ofstream(hlsl, std::ios::binary) << t.hlsl;
      const host::CompileResult r = host::compile_hlsl(t.hlsl, t.entry, t.profile);
      std::printf("%s: %s wave%u, %zu bytes of HLSL -> %s (%s)\n", stem.c_str(), shader::hw_stage_name(p.stage), t.wave_size,
                  t.hlsl.size(), r.ok ? "DXIL" : "compile failed", narrow(hlsl.wstring()).c_str());
      if (!r.ok || !r.messages.empty()) std::printf("%s\n", r.messages.substr(0, 4000).c_str());
      failed += !r.ok;
    }
  }
  return failed ? 1 : 0;
}

int translation_survey(const fs::path& pack_dir, const fs::path& out_json, size_t compile_sample, const fs::path& hlsl_dir) {
  const auto files = containers(pack_dir);
  const auto start = std::chrono::steady_clock::now();
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  std::mutex lock;
  std::map<std::string, uint64_t> missing, stages_total, stages_ok, stages_structured, stages_lanes;  // missing: programs blocked by it
  std::map<std::string, uint64_t> mesh_shapes;  // mesh programs by their record's limits
  std::map<std::string, std::string> mesh_examples;  // a container of each
  std::map<std::string, uint64_t> first_missing;
  std::set<std::string> masks_pixel;  // pixel programs with the wave's masks (their markers)
  std::vector<std::pair<std::string, shader::Translation>> to_compile;
  std::atomic<size_t> next{0};
  std::vector<std::thread> workers;
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    workers.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < files.size();) {
        std::string error;
        const auto shader = load(files[i], error);
        if (!shader) continue;
        for (const shader::NativeBlob& b : shader->shader.blobs) {
          for (const shader::NativeProgram& p : b.programs) {
            shader::Translation t = shader::translate(input_of(shader->bytes, b, p), shader::Binding::Test);
            std::lock_guard<std::mutex> g(lock);
            ++stages_total[shader::hw_stage_name(p.stage)];
            if (p.stage == shader::HwStage::Ms) {
              char key[96];
              std::snprintf(key, sizeof key, "lanes %u, vertices %u, primitives %u, topology %u, user SGPRs %u", p.ms_threads,
                            p.ms_max_vertices, p.ms_max_primitives, p.ms_topology, p.ms_user_sgprs);
              if (!mesh_shapes.count(key)) mesh_examples[key] = narrow(files[i].stem().wstring());
              ++mesh_shapes[key];
            }
            if (t.ok) {
              ++stages_ok[shader::hw_stage_name(p.stage)];
              if (t.structured) ++stages_structured[shader::hw_stage_name(p.stage)];
              if (t.lanes) ++stages_lanes[shader::hw_stage_name(p.stage)];
              else if (p.stage == shader::HwStage::Ps) masks_pixel.insert(marker_of(b.code(p)));
              if (to_compile.size() < compile_sample) to_compile.emplace_back(narrow(files[i].stem().wstring()), std::move(t));
            } else {
              for (const auto& [k, n] : t.unsupported) ++missing[k];
              ++first_missing[t.failure];
            }
          }
        }
      }
    });
  }
  for (auto& w : workers) w.join();
  // With --raw, the sample's HLSL is written out (sorted by size) instead of compiled here.
  if (!hlsl_dir.empty()) {
    std::error_code ec;
    fs::create_directories(hlsl_dir, ec);
    std::map<std::string, int> seen;
    for (const auto& [name, t] : to_compile) {
      const std::string stem = name.substr(0, 16) + "_" + std::to_string(seen[name]++);
      // An unchanged file is left alone, so compiles of it (dxc_corpus.py) stay current.
      const fs::path file = hlsl_dir / widen(stem + ".hlsl");
      std::ifstream in(file, std::ios::binary);
      const std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      in.close();
      if (old != t.hlsl) std::ofstream(file, std::ios::binary) << t.hlsl;
    }
    std::printf("wrote %zu programs' HLSL to %s\n", to_compile.size(), narrow(hlsl_dir.wstring()).c_str());
    to_compile.clear();
  }
  // DXC on a sample of what translated, in parallel.
  std::atomic<size_t> ci{0};
  std::atomic<uint64_t> compiled{0};
  std::map<std::string, std::string> compile_errors;
  std::vector<std::pair<double, std::string>> slowest;
  size_t done_compiles = 0;
  workers.clear();
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    workers.emplace_back([&] {
      for (size_t i; (i = ci.fetch_add(1)) < to_compile.size();) {
        const auto& [name, t] = to_compile[i];
        const auto t0 = std::chrono::steady_clock::now();
        const host::CompileResult r = host::compile_hlsl(t.hlsl, t.entry, t.profile);
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        {
          std::lock_guard<std::mutex> g(lock);
          slowest.emplace_back(took, name + " (" + std::to_string(t.hlsl.size() / 1024) + " KiB of HLSL)");
          if (++done_compiles % 50 == 0) std::fprintf(stderr, "  compiled %zu of %zu\n", done_compiles, to_compile.size());
        }
        if (r.ok) ++compiled;
        else {
          std::lock_guard<std::mutex> g(lock);
          if (compile_errors.size() < 20) compile_errors[name] = r.messages.substr(0, 600);
        }
      }
    });
  }
  for (auto& w : workers) w.join();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  JsonWriter j;
  j.begin_object().field("translator_version", static_cast<uint64_t>(shader::kTranslatorVersion)).field("seconds", seconds);
  j.key("programs").begin_object();
  for (const auto& [k, n] : stages_total) {
    j.key(k).begin_object().field("total", n).field("translated", stages_ok[k]).field("structured", stages_structured[k]).field("lanes", stages_lanes[k]).end_object();
  }
  j.end_object();
  j.field("compile_sample", static_cast<uint64_t>(to_compile.size())).field("compiled", compiled.load());
  std::vector<std::pair<uint64_t, std::string>> m;
  for (const auto& [k, n] : missing) m.emplace_back(n, k);
  std::sort(m.rbegin(), m.rend());
  j.key("blocking").begin_object();
  for (const auto& [n, k] : m) j.field(k, n);
  j.end_object();
  j.key("compile_errors").begin_object();
  for (const auto& [k, v] : compile_errors) j.field(k, v);
  j.end_object();
  j.end_object();
  std::ofstream(out_json, std::ios::binary) << j.str() << '\n';

  // The pixel programs with the wave's masks, one marker a line, next to the summary: what a
  // change to that form makes different (to recompile just those).
  {
    std::ofstream list(fs::path(out_json).replace_filename(L"masks-pixel.txt"), std::ios::binary);
    for (const std::string& mk : masks_pixel) list << mk << '\n';
  }
  std::printf("translation survey (translator %u), %.1f s\n", shader::kTranslatorVersion, seconds);
  for (const auto& [k, n] : stages_total) {
    std::printf("  %-3s %6llu programs, %6llu translated (%.1f %%), %llu structured, %llu lanes as threads\n", k.c_str(),
                static_cast<unsigned long long>(n), static_cast<unsigned long long>(stages_ok[k]), 100.0 * stages_ok[k] / n,
                static_cast<unsigned long long>(stages_structured[k]), static_cast<unsigned long long>(stages_lanes[k]));
  }
  std::printf("DXC: %llu of %zu compiled\n", static_cast<unsigned long long>(compiled.load()), to_compile.size());
  if (!mesh_shapes.empty()) {
    std::vector<std::pair<uint64_t, std::string>> shapes;
    for (const auto& [k, n] : mesh_shapes) shapes.emplace_back(n, k);
    std::sort(shapes.rbegin(), shapes.rend());
    std::printf("mesh programs by their limits:\n");
    for (size_t k = 0; k < shapes.size() && k < 15; ++k) {
      std::printf("  %6llu  %s (e.g. %s)\n", static_cast<unsigned long long>(shapes[k].first), shapes[k].second.c_str(),
                  mesh_examples[shapes[k].second].c_str());
    }
  }
  std::sort(slowest.rbegin(), slowest.rend());
  for (size_t i = 0; i < slowest.size() && i < 8; ++i) std::printf("  %7.1f s  %s\n", slowest[i].first, slowest[i].second.c_str());
  std::printf("most blocking (programs held up by each):\n");
  for (size_t i = 0; i < m.size() && i < 25; ++i) std::printf("  %7llu  %s\n", static_cast<unsigned long long>(m[i].first), m[i].second.c_str());
  std::printf("wrote %s\n", narrow(out_json.wstring()).c_str());
  return 0;
}

// The corpus through our own compiler: every program translated in the goto form (the runtime's
// binding), compiled by shader/dxil, and checked and signed by DXC's validator. What passes, by
// stage; why the rest does not, grouped; time spent. `every`: one container in that many.
int ours_survey(const fs::path& pack_dir, const fs::path& out_json, size_t every) {
  const auto all = containers(pack_dir);
  std::vector<fs::path> files;
  for (size_t i = 0; i < all.size(); i += std::max<size_t>(every, 1)) files.push_back(all[i]);
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  const auto start = std::chrono::steady_clock::now();
  struct Counts {
    uint64_t total = 0, translated = 0, compiled = 0, valid = 0, flags_differ = 0;
  };
  std::mutex lock, large;  // large: one program over 2 MiB of HLSL at a time (memory)
  std::map<std::string, Counts> by_stage;
  std::map<std::string, uint64_t> reasons;
  std::map<std::string, std::string> examples, flag_examples;
  std::map<std::string, uint64_t> flag_reasons;
  std::vector<std::pair<double, std::string>> slowest;
  double ours_seconds = 0, validate_seconds = 0;
  std::atomic<size_t> next{0}, done{0};
  // A message without its numbers (line numbers, value ids), so like refusals group together.
  const auto reason_of = [](std::string m) {
    if (const size_t at = m.find("\n"); at != std::string::npos) m.resize(at);
    std::string out;
    bool digits = false;
    for (const char ch : m) {
      if (ch >= '0' && ch <= '9') {
        if (!digits) out += '#';
        digits = true;
      } else {
        out += ch;
        digits = false;
      }
    }
    return out.substr(0, 110);
  };
  std::vector<std::thread> workers;
  const unsigned jobs = std::max(1u, std::thread::hardware_concurrency() - 2);
  for (unsigned w = 0; w < jobs; ++w) {
    workers.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < files.size();) {
        std::string error;
        const auto shader = load(files[i], error);
        if (!shader) continue;
        for (const shader::NativeBlob& b : shader->shader.blobs) {
          for (const shader::NativeProgram& p : b.programs) {
            const std::string stage = shader::hw_stage_name(p.stage);
            shader::TranslateInput in = input_of(shader->bytes, b, p);
            in.goto_form = true;
            const shader::Translation t = shader::translate(in, shader::Binding::Runtime);
            std::string why;
            bool compiled = false, valid = false, flags_differ = false;
            std::string flag_note;
            double ours_s = 0, validate_s = 0;
            if (!t.ok) {
              why = "not translated: " + t.failure;
            } else {
              std::unique_lock<std::mutex> one(large, std::defer_lock);
              if (t.hlsl.size() > (2u << 20)) one.lock();
              const auto t0 = std::chrono::steady_clock::now();
              shader::dxil::Module m;
              std::string message;
              compiled = shader::dxil::compile_hlsl(t.hlsl, t.entry, m, message, t.profile) && m.finish(message);
              const auto t1 = std::chrono::steady_clock::now();
              ours_s = std::chrono::duration<double>(t1 - t0).count();
              if (!compiled) {
                why = "ours: " + message;
              } else {
                host::CompileResult r = host::assemble_dxil(shader::dxil::write_bitcode(m));
                uint64_t flags = 0;
                if (!r.ok && shader::dxil::validator_flags(r.messages, flags)) {
                  flags_differ = true;
                  char d[80];
                  std::snprintf(d, sizeof d, "flags: the validator adds 0x%llx, removes 0x%llx",
                                static_cast<unsigned long long>(flags & ~m.shader_flags()),
                                static_cast<unsigned long long>(m.shader_flags() & ~flags));
                  flag_note = d;
                  m.set_flags(flags);
                  r = host::assemble_dxil(shader::dxil::write_bitcode(m));
                }
                valid = r.ok;
                if (!valid) {
                  // The validator's first error line.
                  const size_t e = r.messages.find("error:");
                  why = "validator: " + (e == std::string::npos ? r.messages : r.messages.substr(e + 7));
                }
              }
              validate_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
            }
            std::lock_guard<std::mutex> g(lock);
            Counts& c = by_stage[stage];
            ++c.total;
            c.translated += t.ok;
            c.compiled += compiled;
            c.valid += valid;
            c.flags_differ += flags_differ;
            ours_seconds += ours_s;
            validate_seconds += validate_s;
            if (t.ok) slowest.emplace_back(ours_s, marker_of(b.code(p)) + " " + stage + " (" + std::to_string(t.hlsl.size() >> 10) + " KiB of HLSL)");
            if (!flag_note.empty() && !flag_reasons[flag_note]++) flag_examples[flag_note] = marker_of(b.code(p));
            if (!why.empty()) {
              const std::string k = reason_of(why);
              if (!reasons[k]++) examples[k] = marker_of(b.code(p));
            }
          }
        }
        if (const size_t d = ++done; d % 50 == 0 || d == files.size()) {
          // Progress: share done, programs through so far, time left at this pace.
          uint64_t total = 0, valid = 0;
          {
            std::lock_guard<std::mutex> g(lock);
            for (const auto& [k, c] : by_stage) {
              total += c.total;
              valid += c.valid;
            }
          }
          const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
          const double left = took / static_cast<double>(d) * static_cast<double>(files.size() - d);
          std::fprintf(stderr, "  %zu of %zu containers (%.1f %%): %llu of %llu programs through ours (%.1f %%); about %.0f min to go\n", d,
                       files.size(), 100.0 * static_cast<double>(d) / static_cast<double>(files.size()),
                       static_cast<unsigned long long>(valid), static_cast<unsigned long long>(total),
                       total ? 100.0 * static_cast<double>(valid) / static_cast<double>(total) : 0.0, left / 60.0);
        }
      }
    });
  }
  for (auto& w : workers) w.join();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  Counts sum;
  for (const auto& [k, c] : by_stage) {
    sum.total += c.total;
    sum.translated += c.translated;
    sum.compiled += c.compiled;
    sum.valid += c.valid;
    sum.flags_differ += c.flags_differ;
  }
  std::vector<std::pair<uint64_t, std::string>> rs;
  for (const auto& [k, n] : reasons) rs.emplace_back(n, k);
  std::sort(rs.rbegin(), rs.rend());
  JsonWriter j;
  j.begin_object().field("translator_version", static_cast<uint64_t>(shader::kTranslatorVersion)).field("seconds", seconds);
  j.field("containers", static_cast<uint64_t>(files.size())).field("of_containers", static_cast<uint64_t>(all.size()));
  j.key("programs").begin_object();
  for (const auto& [k, c] : by_stage) {
    j.key(k).begin_object().field("total", c.total).field("translated", c.translated).field("compiled_by_ours", c.compiled);
    j.field("validated", c.valid).field("flags_differ", c.flags_differ).end_object();
  }
  j.end_object();
  j.key("refused").begin_object();
  for (const auto& [n, k] : rs) j.field(k + " (e.g. " + examples[k] + ")", n);
  j.end_object();
  j.end_object();
  std::ofstream(out_json, std::ios::binary) << j.str() << '\n';

  const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
  std::printf("our compiler on %zu of %zu containers, %.0f s (ours %.0f s, validator %.0f s in all threads)\n", files.size(), all.size(),
              seconds, ours_seconds, validate_seconds);
  for (const auto& [k, c] : by_stage) {
    std::printf("  %-3s %6llu programs: translated %5.1f %%, compiled by ours %5.1f %%, validated %5.1f %% (flags differed: %llu)\n",
                k.c_str(), static_cast<unsigned long long>(c.total), pct(c.translated, c.total), pct(c.compiled, c.total),
                pct(c.valid, c.total), static_cast<unsigned long long>(c.flags_differ));
  }
  std::printf("  all %6llu programs: validated %.1f %% (%llu), of those translated %.1f %%\n", static_cast<unsigned long long>(sum.total),
              pct(sum.valid, sum.total), static_cast<unsigned long long>(sum.valid), pct(sum.valid, sum.translated));
  std::printf("refused, most common first:\n");
  for (size_t i = 0; i < rs.size() && i < 25; ++i) {
    std::printf("  %7llu  %s (e.g. %s)\n", static_cast<unsigned long long>(rs[i].first), rs[i].second.c_str(), examples[rs[i].second].c_str());
  }
  for (const auto& [k, n] : flag_reasons)
    std::printf("  %7llu  %s (e.g. %s)\n", static_cast<unsigned long long>(n), k.c_str(), flag_examples[k].c_str());
  std::sort(slowest.rbegin(), slowest.rend());
  std::printf("slowest in our compiler:\n");
  for (size_t i = 0; i < slowest.size() && i < 6; ++i) std::printf("  %7.2f s  %s\n", slowest[i].first, slowest[i].second.c_str());
  std::printf("wrote %s\n", narrow(out_json.wstring()).c_str());
  return 0;
}

// Every image instruction of the corpus by its form (dimension, channels, D16/A16, NSA,
// 128-bit T#, TFE/LWE) and stage: what the image translation has to cover.
int image_survey(const fs::path& pack_dir) {
  namespace rd = shader::rdna2;
  const auto files = containers(pack_dir);
  std::mutex lock;
  std::map<std::string, uint64_t> forms, names, cs_names;
  std::atomic<size_t> next{0};
  std::vector<std::thread> workers;
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    workers.emplace_back([&] {
      std::map<std::string, uint64_t> f, n, cn;
      for (size_t i; (i = next.fetch_add(1)) < files.size();) {
        std::string error;
        const auto shader = load(files[i], error);
        if (!shader) continue;
        for (const shader::NativeBlob& b : shader->shader.blobs) {
          for (const shader::NativeProgram& p : b.programs) {
            const shader::TranslateInput in = input_of(shader->bytes, b, p);
            const rd::ProgramScan scan = rd::scan_program(in.code);
            const bool cs = p.stage == shader::HwStage::Cs;
            for (const uint32_t at : scan.starts) {
              rd::Instruction insn;
              if (rd::decode(in.code, at, insn) != rd::DecodeStatus::Ok || insn.encoding != rd::Encoding::Mimg) continue;
              const std::string name = insn.info->name;
              char key[160];
              std::snprintf(key, sizeof key, "%-3s %-24s dim%u dmask%X%s%s%s%s%s%s%s", shader::hw_stage_name(p.stage), name.c_str(),
                            insn.field(rd::Field::DIM), insn.field(rd::Field::DMASK), insn.field(rd::Field::D16) ? " d16" : "",
                            insn.field(rd::Field::A16) ? " a16" : "", insn.field(rd::Field::NSA) ? " nsa" : "",
                            insn.field(rd::Field::R128) ? " r128" : "", insn.field(rd::Field::UNORM) ? " unorm" : "",
                            insn.field(rd::Field::TFE) ? " tfe" : "", insn.field(rd::Field::LWE) ? " lwe" : "");
              ++f[key];
              ++n[name];
              if (cs) ++cn[name];
            }
          }
        }
      }
      std::lock_guard<std::mutex> g(lock);
      for (const auto& [k, v] : f) forms[k] += v;
      for (const auto& [k, v] : n) names[k] += v;
      for (const auto& [k, v] : cn) cs_names[k] += v;
    });
  }
  for (auto& w : workers) w.join();
  const auto top = [](const std::map<std::string, uint64_t>& m, size_t count, const char* title) {
    std::vector<std::pair<uint64_t, std::string>> v;
    for (const auto& [k, n] : m) v.emplace_back(n, k);
    std::sort(v.rbegin(), v.rend());
    std::printf("%s (%zu kinds)\n", title, v.size());
    for (size_t i = 0; i < v.size() && i < count; ++i) std::printf("  %9llu  %s\n", static_cast<unsigned long long>(v[i].first), v[i].second.c_str());
  };
  top(names, 60, "image instructions, all stages");
  top(cs_names, 40, "image instructions, compute");
  top(forms, 1000, "forms");
  return 0;
}

// DXC's messages as a refusal's reason: its first error (the warnings before it say nothing of
// why), on one line, shortened.
std::string dxc_error(const std::string& messages) {
  size_t at = 0;
  for (size_t line = 0; line < messages.size();) {
    const size_t end = std::min(messages.find('\n', line), messages.size());
    const std::string_view l(messages.data() + line, end - line);
    if (l.find("error:") != std::string_view::npos && l.find("validation errors") == std::string_view::npos) {
      at = line;
      break;
    }
    line = end + 1;
  }
  std::string r = messages.substr(at, 200);
  for (char& ch : r) {
    if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
  }
  // Drop the file and line ("hlsl.hlsl:720: "): the program's marker says which.
  const size_t e = r.find("error:");
  return e == std::string::npos ? r : r.substr(e);
}

// The 24-byte marker a console program starts with, as hex: the runtime's key for it.
std::string marker_of(std::span<const uint8_t> code) {
  static const char* const kHex = "0123456789abcdef";
  std::string h;
  for (size_t i = 0; i < 24 && i < code.size(); ++i) {
    h += kHex[code[i] >> 4];
    h += kHex[code[i] & 15];
  }
  return h;
}

// A translation's content key: hex SHA-256 of profile, entry and source.
// Whether a stored key (a .src file) is this source's: the service adds "-o3" (large programs)
// or "-ours-o3" (our compiler) to the same key.
bool same_source(const std::string& stored, const std::string& key) {
  return stored == key || stored == key + "-o3" || stored == key + "-ours-o3";
}

std::string source_key(const shader::Translation& t) {
  const std::string text = t.profile + "\n" + t.entry + "\n" + t.hlsl;
  const auto h = sha256(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
  if (!h) return {};
  static const char* const kHex = "0123456789abcdef";
  std::string out;
  for (uint8_t v : *h) {
    out += kHex[v >> 4];
    out += kHex[v & 15];
  }
  return out;
}

// The programs that must take today's translation (current-form.txt in the DXIL folder: a
// pipeline using them crashed AMD's compiler), one a line.
// A line "<marker> all": every part of today's form, the speed forms too (typed_loads_generic);
// a bare marker keeps DXIL whose only difference is a speed form (kept_form). Marker -> all.
std::map<std::string, bool> current_form(const fs::path& out_dir) {
  std::map<std::string, bool> out;
  std::ifstream in(out_dir / shader::kCurrentFormFile);
  for (std::string m; std::getline(in, m);) {
    while (!m.empty() && (m.back() == '\r' || m.back() == ' ')) m.pop_back();
    const bool all = m.size() > 4 && m.compare(m.size() - 4, 4, " all") == 0;
    if (all) m.resize(m.size() - 4);
    if (!m.empty()) out[m] = out[m] || all;
  }
  return out;
}

// Whether DXIL made from `was` came from an older form of the program that computes the same
// (TranslateInput::entry_wqm_quad_reads): kept, so a change of form compiles nothing again
// (only the programs current-form.txt lists take today's form). `ours`: our own compiler's form.
// The older forms: a pixel program's quad-read entry masks (entry_wqm_quad_reads), the legacy
// multiply's plain zero test (legacy_mul_plain_zero, every stage), whole-wave sections step by
// step (whole_wave_plain, every stage), typed loads by the generic decoder only
// (typed_loads_generic, every stage), no feedback buffer (feedback_plain, every stage), and each
// combination of them. The generic typed loads come
// first: every program made before that form changed has them.
// `speed_only`: only the speed forms (today's form in every other way).
bool older_form_matches(shader::TranslateInput in, const std::string& was, bool ours, bool speed_only = false) {
  if (was.empty()) return false;
  in.goto_form = ours;
  in.any_depth = ours;
  // Every program compiled before 2026-12-04 lacks the feedback form: tried first.
  for (const bool plain : {true, false}) {
    for (const bool generic : {true, false}) {
      for (const bool wqm : {false, true}) {
        if (wqm && in.stage != shader::HwStage::Ps) continue;
        for (const bool legacy : {false, true}) {
          for (const bool wave : {false, true}) {
            if (!plain && !generic && !wqm && !legacy && !wave) continue;  // today's form: not an older one
            if (speed_only && (plain || !generic || wqm || legacy || wave)) continue;
            shader::TranslateInput older = in;
            older.feedback_plain = plain;
            older.entry_wqm_quad_reads = wqm;
            older.legacy_mul_plain_zero = legacy;
            older.whole_wave_plain = wave;
            older.typed_loads_generic = generic;
            const shader::Translation t = shader::translate(older, shader::Binding::Runtime);
            if (t.ok && same_source(was, source_key(t))) return true;
          }
        }
      }
    }
  }
  return false;
}

// Whether DXIL made from `was` stays for program `m`: from an older form of it; for a program
// current-form.txt lists, only from a speed form of today's (the list is for what the other forms
// compute), and for a line "<marker> all" never.
bool kept_form(const std::map<std::string, bool>& current, const std::string& m, const shader::TranslateInput& in, const std::string& was,
               bool ours) {
  // A program listed for the slot form takes it, today's form in full: no older form stands.
  if (in.slot_map) return false;
  const auto it = current.find(m);
  if (it == current.end()) return older_form_matches(in, was, ours);
  return !it->second && older_form_matches(in, was, ours, true);
}

// A line of the precompile through the progress view (stdout in am-shaders; above the dashboard
// in americas --compile).
void progress_line(const char* format, ...) {
  char text[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(text, sizeof text, format, args);
  va_end(args);
  core::Progress::get().line(text);
}

int precompile(const fs::path& pack_dir, const fs::path& runtime_dir, const fs::path& out_dir, bool all, const fs::path& hlsl_dir,
               bool refresh, const std::set<std::string>* only) {
  // However it ends, the pipeline steps running beside it stop waiting for programs.
  struct Finished {
    ~Finished() { core::programs_finished(); }
  } finished;
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  // Compiled DXIL by content key, shared by every translator version.
  const fs::path by_source = out_dir.parent_path() / L"by-source";
  fs::create_directories(by_source, ec);
  // The programs the game has used: the GPU programs of its console pipelines (slots 57 and 67,
  // saved as .cpipe bundles), by marker. Bundles read before are listed in cpipe-index.tsv (the
  // bundle's name, a tab, its markers), so a pass reads only the new ones.
  std::set<std::string> wanted, indexed;
  std::vector<fs::path> files;
  {
    std::ifstream in(out_dir / L"cpipe-index.tsv");
    for (std::string line; std::getline(in, line);) {
      const size_t tab = line.find('\t');
      if (tab == std::string::npos) continue;
      indexed.insert(line.substr(0, tab));
      for (size_t at = tab + 1; at < line.size();) {
        const size_t comma = std::min(line.find(',', at), line.size());
        if (comma > at) wanted.insert(line.substr(at, comma - at));
        at = comma + 1;
      }
    }
  }
  size_t new_bundles = 0;
  core::Progress::get().set_activity("reading the pipelines the game made (its saved bundles)");
  {
    std::ofstream index(out_dir / L"cpipe-index.tsv", std::ios::app);
    for (const auto& e : fs::directory_iterator(runtime_dir, ec)) {
      if (e.path().extension() == L".dxbc") files.push_back(e.path());
      if (e.path().extension() != L".cpipe") continue;
      const std::string name = narrow(e.path().filename().wstring());
      if (indexed.count(name)) continue;
      std::string error;
      auto view = FileView::open(e.path(), error);
      if (!view) continue;
      const auto b = view->bytes();
      std::string markers;
      for (size_t at = 0; at + 16 <= b.size();) {
        uint64_t address;
        uint32_t size, kind;
        std::memcpy(&address, b.data() + at, 8);
        std::memcpy(&size, b.data() + at + 8, 4);
        std::memcpy(&kind, b.data() + at + 12, 4);
        at += 16;
        if (kind == 1 && at + 24 <= b.size()) {
          const std::string m = marker_of(b.subspan(at, 24));
          wanted.insert(m);
          markers += (markers.empty() ? "" : ",") + m;
        }
        at += size;
      }
      index << name << '\t' << markers << '\n';
      ++new_bundles;
      if (new_bundles % 200 == 0) {
        core::Progress::get().set_activity("reading the pipelines the game made: " + std::to_string(new_bundles) + " new bundles read");
      }
    }
  }
  // The programs the game waited for (the runtime lists them in wanted-first.txt): compiled
  // before everything else.
  std::set<std::string> first;
  {
    std::ifstream in(out_dir / L"wanted-first.txt");
    for (std::string m; std::getline(in, m);) {
      if (!m.empty() && !fs::exists(out_dir / widen(m + ".dxil"), ec) && (!only || only->count(m))) first.insert(m);
    }
  }
  for (const fs::path& f : containers(pack_dir)) files.push_back(f);
  progress_line("precompile: %zu programs wanted from the game's pipelines (%zu new bundles read), %zu the game waited for "
              "first, %zu containers to look through%s",
              wanted.size(), new_bundles, first.size(), files.size(), all ? " (all of their programs)" : "");
  std::fflush(stdout);
  // How many there are, shown from the start (the exact count once every container is read).
  if (!all) core::Progress::get().set_total(core::Progress::kShaders, only ? only->size() : wanted.size());
  core::Progress::get().set_activity("looking through " + std::to_string(files.size()) + " shader containers for the " +
                                     std::to_string(wanted.size()) + " programs the game's pipelines use");
  // Pass 1, over the containers in parallel: what each wanted program needs. Programs already
  // compiled, or whose source was compiled before (by-source), are settled here; the rest become
  // jobs, one a distinct source (the markers sharing it get the same DXIL).
  struct Where {
    size_t file = 0, blob = 0, program = 0;
  };
  struct Job {
    size_t file = 0, blob = 0, program = 0;  // where the program is, to translate it again
    size_t hlsl_size = 0;
    bool first = false;
    std::string key;
    std::vector<std::pair<std::string, shader::HwStage>> markers;
    bool linked = false;  // a pixel program linked to a mesh program ("<ps>~<ms>"): where that is
    Where mesh;
  };
  // Linked pixel programs made before ("<ps>~<ms>.dxil", the runtime asks for them so): checked
  // against today's translation too, linked as the service links them. Where their programs are.
  std::vector<std::string> linked_names;
  std::set<std::string> linked_need;
  std::map<std::string, Where> linked_where;
  for (const auto& f : fs::directory_iterator(out_dir, ec)) {
    const std::string n = narrow(f.path().filename().wstring());
    const size_t tilde = n.find('~');
    if (tilde == std::string::npos || n.size() < 5 || n.compare(n.size() - 5, 5, ".dxil") != 0) continue;
    if (only && !only->count(n.substr(0, n.size() - 5))) continue;  // `only`: what a run used
    linked_names.push_back(n.substr(0, n.size() - 5));
    linked_need.insert(n.substr(0, tilde));
    linked_need.insert(n.substr(tilde + 1, n.size() - 5 - tilde - 1));
  }
  // Programs a crashed pipeline uses: today's form (the others keep an older equivalent one).
  const std::map<std::string, bool> must_be_current = current_form(out_dir);
  load_slot_form(out_dir);
  std::vector<Job> jobs;
  std::map<std::string, size_t> job_of_key;
  std::set<std::string> claimed;
  std::atomic<size_t> next{0}, done{0}, skipped{0}, failed{0}, reused{0};
  std::mutex lock;
  std::ofstream failures(out_dir / L"failures.tsv", std::ios::app);
  const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::mutex pass1_lock;
  std::vector<std::pair<std::string, std::string>> pass1_failures;
  std::atomic<bool> in_pass2{false};
  const auto fail = [&](const std::string& marker, shader::HwStage stage, std::string why) {
    for (char& ch : why) {
      if (ch == '\n' || ch == '\t') ch = ' ';
    }
    failures << marker << '\t' << shader::hw_stage_name(stage) << '\t' << why << '\n';
    ++failed;
    if (!in_pass2) {  // the first pass (translation): listed on the progress view once the total is known
      std::lock_guard g(pass1_lock);
      pass1_failures.emplace_back(std::string(shader::hw_stage_name(stage)) + " " + marker, why);
    }
  };
  {
    Workers pass1(threads, [&] {
        for (size_t i; (i = next.fetch_add(1)) < files.size();) {
          const bool runtime_file = files[i].parent_path() == runtime_dir;
          std::string error;
          const auto shader = load(files[i], error);
          if (!shader) continue;
          for (size_t bi = 0; bi < shader->shader.blobs.size(); ++bi) {
            const shader::NativeBlob& b = shader->shader.blobs[bi];
            for (size_t pi = 0; pi < b.programs.size(); ++pi) {
              const shader::NativeProgram& p = b.programs[pi];
              if (!linked_need.empty() && (p.stage == shader::HwStage::Ps || p.stage == shader::HwStage::Ms)) {
                const std::string m = marker_of(b.code(p));
                if (linked_need.count(m)) {
                  std::lock_guard<std::mutex> g(lock);
                  linked_where.emplace(m, Where{i, bi, pi});
                }
              }
              // Mesh programs too (until 2026-12-04 only the service made them, and a refresh
              // never looked at them: they kept the translation they were first made with).
              if (p.stage != shader::HwStage::Vs && p.stage != shader::HwStage::Ps && p.stage != shader::HwStage::Cs &&
                  p.stage != shader::HwStage::Ms) {
                continue;
              }
              const std::string marker = marker_of(b.code(p));
              // `only` (americas --compile used): just the programs a run used.
              if (only ? !only->count(marker) : (!all && !runtime_file && !wanted.count(marker))) continue;
              {
                std::lock_guard<std::mutex> g(lock);
                if (!claimed.insert(marker).second) continue;
              }
              const fs::path out = out_dir / widen(marker + ".dxil");
              const fs::path sidecar = out_dir / widen(marker + ".src");
              const bool have = fs::exists(out, ec);
              if (have && hlsl_dir.empty() && !refresh) {
                ++skipped;
                continue;
              }
              const shader::Translation t = shader::translate(input_of(shader->bytes, b, p), shader::Binding::Runtime);
              // With --raw, every wanted program's HLSL too (for reading it), compiled or not.
              if (!hlsl_dir.empty() && t.ok) {
                fs::create_directories(hlsl_dir, ec);
                std::ofstream(hlsl_dir / widen(marker + ".hlsl"), std::ios::binary) << t.hlsl;
              }
              // The translation's content key: its source, entry and profile. DXIL is kept under
              // it too (by-source), so a source compiled once is never compiled again, under any
              // marker or translator version.
              const std::string key = t.ok ? source_key(t) : std::string();
              const fs::path stored = by_source / widen(key + ".dxil");
              if (have) {
                std::string was;
                std::ifstream in(sidecar);
                std::getline(in, was);
                in.close();
                // Unchanged, or files from before content keys (adopted as they are on a
                // refresh), or a program that no longer translates: kept.
                if (!t.ok || same_source(was, key) || was.empty() ||
                    kept_form(must_be_current, marker, input_of(shader->bytes, b, p), was, false)) {
                  if (t.ok && was.empty()) {
                    std::ofstream(sidecar) << key;
                    if (!fs::exists(stored, ec)) fs::copy_file(out, stored, ec);
                  }
                  ++skipped;
                  continue;
                }
              }
              if (t.ok && fs::exists(stored, ec)) {  // the same source compiled before
                fs::copy_file(stored, out, fs::copy_options::overwrite_existing, ec);
                std::ofstream(sidecar) << key;
                ++reused;
                continue;
              }
              std::lock_guard<std::mutex> g(lock);
              if (!t.ok) {
                fail(marker, p.stage, t.failure);
                continue;
              }
              const auto [it, fresh] = job_of_key.emplace(key, jobs.size());
              if (fresh) jobs.push_back(Job{i, bi, pi, t.hlsl.size(), false, key, {}});
              Job& j = jobs[it->second];
              j.markers.emplace_back(marker, p.stage);
              j.first = j.first || first.count(marker);
            }
          }
        }
      });
  }
  // The linked pixel programs: today's translation (linked to its mesh program) against the key
  // their DXIL was made from; a changed one becomes a job of its own.
  size_t linked_stale = 0;
  {
    std::atomic<size_t> at{0};
    Workers linked(threads, [&] {
      for (size_t k; (k = at.fetch_add(1)) < linked_names.size();) {
        const std::string& name = linked_names[k];
        const size_t tilde = name.find('~');
        const auto own = linked_where.find(name.substr(0, tilde)), mesh = linked_where.find(name.substr(tilde + 1));
        if (own == linked_where.end() || mesh == linked_where.end()) continue;  // (programs the game no longer has)
        std::string error;
        const auto ps = load(files[own->second.file], error);
        const auto ms = load(files[mesh->second.file], error);
        if (!ps || !ms) continue;
        const shader::NativeBlob& b = ps->shader.blobs[own->second.blob];
        const shader::NativeBlob& mb = ms->shader.blobs[mesh->second.blob];
        shader::TranslateInput in = input_of(ps->bytes, b, b.programs[own->second.program]);
        if (!shader::link_to_mesh(in, input_of(ms->bytes, mb, mb.programs[mesh->second.program]).outputs)) continue;
        const shader::Translation t = shader::translate(in, shader::Binding::Runtime);
        if (!t.ok) continue;
        const std::string key = source_key(t);
        std::string was;
        std::ifstream(out_dir / widen(name + ".src")) >> was;
        if (same_source(was, key) || kept_form(must_be_current, name, in, was, false)) {
          ++skipped;
          continue;
        }
        const fs::path stored = by_source / widen(key + ".dxil");
        if (fs::exists(stored, ec)) {
          fs::copy_file(stored, out_dir / widen(name + ".dxil"), fs::copy_options::overwrite_existing, ec);
          std::ofstream(out_dir / widen(name + ".src")) << key;
          ++reused;
          continue;
        }
        std::lock_guard<std::mutex> g(lock);
        Job j{own->second.file, own->second.blob, own->second.program, t.hlsl.size(), true, key, {{name, shader::HwStage::Ps}}};
        j.linked = true;
        j.mesh = mesh->second;
        jobs.push_back(std::move(j));
        ++linked_stale;
      }
    });
  }
  if (!linked_names.empty()) {
    progress_line("precompile: %zu linked pixel programs looked at, %zu to compile again (made from an older translation)", linked_names.size(),
                  linked_stale);
  }
  // Pass 2: the compiles, on every core: what the game waited for first, then the largest
  // sources first, so no long compile is left running alone at the end.
  // What the game waited for first; then in the order the game asked for the pipelines that use
  // them (a compile sets it: "program <name>", the earliest request using it), so a pipeline's
  // programs come when it does; then the largest first, so no long compile is left alone at the end.
  const auto asked = [](const Job& j) {
    int64_t o = core::kUnrequested;
    for (const auto& [m, stage] : j.markers) o = std::min(o, core::request_order("program " + m));
    return o;
  };
  std::vector<int64_t> job_order;
  for (const Job& j : jobs) job_order.push_back(asked(j));
  std::vector<size_t> by(jobs.size());
  for (size_t k = 0; k < by.size(); ++k) by[k] = k;
  std::sort(by.begin(), by.end(), [&](size_t a, size_t b) {
    if (jobs[a].first != jobs[b].first) return jobs[a].first;
    if (job_order[a] != job_order[b]) return job_order[a] < job_order[b];
    return jobs[a].hlsl_size > jobs[b].hlsl_size;
  });
  {
    std::vector<Job> sorted;
    std::vector<int64_t> sorted_order;
    for (const size_t k : by) {
      sorted.push_back(std::move(jobs[k]));
      sorted_order.push_back(job_order[k]);
    }
    jobs = std::move(sorted);
    job_order = std::move(sorted_order);
  }
  size_t hlsl_total = 0;
  for (const Job& j : jobs) hlsl_total += j.hlsl_size;
  progress_line("precompile: %zu sources to compile (%zu MiB of HLSL), %zu there already, %zu reused, %zu failed to translate; "
              "%u at a time",
              jobs.size(), hlsl_total >> 20, skipped.load(), reused.load(), failed.load(), threads);
  std::fflush(stdout);
  core::Progress& progress = core::Progress::get();
  progress.set_activity("");
  // Built before: the DXIL there already, or reused from the same source compiled earlier.
  progress.set_total(core::Progress::kShaders, jobs.size() + skipped.load() + reused.load() + pass1_failures.size());
  progress.built_before(core::Progress::kShaders, skipped.load() + reused.load());
  for (const auto& [what, why] : pass1_failures) progress.failed_item(core::Progress::kShaders, what, why);
  in_pass2 = true;
  progress.update(true);
  // The pipeline steps of a compile run beside this one: they now know which programs are still
  // to come (a pipeline with one of them waits for it; the others are built at once).
  {
    std::vector<std::string> names;
    for (const Job& j : jobs) {
      for (const auto& [m, stage] : j.markers) names.push_back(m);
    }
    core::programs_pending(names);
    core::programs_known();
  }
  // DXC takes a slot of the pool it shares with the driver's compiles (a compile's other steps);
  // alone, every hardware thread.
  if (core::compile_slot_count() < static_cast<int>(threads) && !core::programs_pending_any()) core::set_compile_slot_count(threads);
  const auto start = std::chrono::steady_clock::now();
  std::atomic<size_t> hlsl_done{0};
  next = 0;
  {
    Workers pass2(threads, [&] {
        for (size_t i; (i = next.fetch_add(1)) < jobs.size();) {
          const Job& j = jobs[i];
          const uint64_t item =
              progress.begin(core::Progress::kShaders, std::string(shader::hw_stage_name(j.markers[0].second)) + " " + j.markers[0].first, j.hlsl_size);
          std::string error;
          const auto shader = load(files[j.file], error);
          // Each of the job's programs is done (for the pipelines waiting on it), however it ends.
          const auto settle = [&](bool ok, const std::string& why) {
            for (const auto& [m, stage] : j.markers) core::program_done(m, ok, why);
          };
          if (!shader) {
            progress.end(item, core::Progress::kFailed, "its container could not be read: " + error);
            settle(false, "its container could not be read");
            continue;
          }
          const shader::NativeBlob& b = shader->shader.blobs[j.blob];
          shader::TranslateInput in = input_of(shader->bytes, b, b.programs[j.program]);
          if (j.linked) {  // its inputs as its mesh program writes them
            const auto ms = load(files[j.mesh.file], error);
            if (!ms) {
              progress.end(item, core::Progress::kFailed, "its mesh program's container could not be read: " + error);
              settle(false, "its mesh program's container could not be read");
              continue;
            }
            const shader::NativeBlob& mb = ms->shader.blobs[j.mesh.blob];
            shader::link_to_mesh(in, input_of(ms->bytes, mb, mb.programs[j.mesh.program]).outputs);
          }
          const shader::Translation t = shader::translate(in, shader::Binding::Runtime);
          const auto t0 = std::chrono::steady_clock::now();
          core::set_current_order(job_order[i]);
          core::acquire_compile_slots();
          const host::CompileResult c = host::compile_hlsl(t.hlsl, t.entry, t.profile);
          core::release_compile_slots();
          const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
          std::lock_guard<std::mutex> g(lock);
          if (!c.ok) {
            for (const auto& [m, stage] : j.markers) fail(m, stage, "DXC: " + dxc_error(c.messages));
            progress.end(item, core::Progress::kFailed, "DXC: " + dxc_error(c.messages));
            settle(false, "DXC: " + dxc_error(c.messages));
            continue;
          }
          const auto write = [&](const fs::path& f) {
            std::ofstream(f, std::ios::binary).write(reinterpret_cast<const char*>(c.dxil.data()), static_cast<std::streamsize>(c.dxil.size()));
          };
          write(by_source / widen(j.key + ".dxil"));
          for (const auto& [m, stage] : j.markers) {
            write(out_dir / widen(m + ".dxil"));
            std::ofstream(out_dir / widen(m + ".src")) << j.key;
          }
          ++done;
          hlsl_done += j.hlsl_size;
          const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
          const double left = hlsl_done ? elapsed * static_cast<double>(hlsl_total - hlsl_done) / static_cast<double>(hlsl_done) : 0;
          (void)took;
          (void)left;
          progress.end(item, core::Progress::kCompiled);
          settle(true, std::string());
        }
      });
  }
  core::programs_finished();
  progress.update(true);
  progress_line("precompile: %zu compiled, %zu reused from earlier compiles of the same source, %zu there already, %zu failed (%s)",
              done.load(), reused.load(), skipped.load(), failed.load(), narrow((out_dir / L"failures.tsv").wstring()).c_str());
  return 0;
}

}  // namespace am::tools

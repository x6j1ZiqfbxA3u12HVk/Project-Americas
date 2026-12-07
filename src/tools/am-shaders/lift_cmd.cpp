// am-shaders lift: console programs back to DXIL (shader/lift.h), for the decompile's round trip
// through the console compiler (xbox-roundtrip, scripts\roundtrip.py; docs/notes/decompile.md).

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "core/file_view.h"
#include "core/text.h"
#include "host/dxc_compile.h"
#include "shader/console_program.h"
#include "shader/container.h"
#include "shader/lift.h"
#include "shader/lift_ps.h"
#include "survey.h"

namespace fs = std::filesystem;

namespace am::tools {
namespace {

struct Result {
  std::string name;  // <container>_<program>
  std::string stage, status, message;
};

void write_file(const fs::path& path, std::span<const uint8_t> bytes) {
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// One container's programs: lifted, assembled and validated; the DXIL, its root signature and
// the game's program written to `out_dir` as <name>.dxil, <name>.rs, <name>.game.bin (the
// last for refused programs too).
// `only`: lift only programs of that stage (cs, ps, vs), or all.
void lift_file(const fs::path& file, const fs::path& out_dir, std::optional<shader::HwStage> only, std::vector<Result>& results) {
  const std::string stem = narrow(file.stem().wstring());
  std::string error;
  auto view = FileView::open(file, error);
  const auto c = view ? shader::parse_container(view->bytes(), error) : std::nullopt;
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  const shader::Part* psv = c ? c->find("PSV0") : nullptr;
  const auto console = dxil ? shader::read_console_shader(dxil->data, error) : std::nullopt;
  if (!console) {
    results.push_back({stem, "", "unreadable", error});
    return;
  }
  shader::LiftInfo info;
  if (!psv || !shader::read_psv0(psv->data, info, error) || !shader::read_psv0_signatures(psv->data, info, error)) {
    results.push_back({stem, "", "unreadable", psv ? error : "no PSV0 part"});
    return;
  }
  int index = 0;
  for (const shader::NativeBlob& b : console->blobs) {
    for (const shader::NativeProgram& p : b.programs) {
      Result r{stem + "_" + std::to_string(index++), shader::hw_stage_name(p.stage)};
      if (only && p.stage != *only) continue;
      // A vertex program's interface: its signatures and the fetch shader's attribute map.
      if (p.stage == shader::HwStage::Vs && !shader::read_vs_io(view->bytes(), b.record(p), info.vs, error)) {
        results.push_back({r.name, r.stage, "unreadable", error});
        continue;
      }
      const auto bytes = b.code(p);
      const std::span<const uint32_t> code(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4);
      // The PC form, validated; then the console form (Xbox intrinsics, for the round trip) with
      // the shader flags the validator settled on.
      shader::dxil::Module pc, con;
      shader::LiftRootSignature rs;
      std::vector<shader::LiftSampler> samplers;
      if (!shader::lift(p, code, info, shader::LiftForm::Pc, pc, error, &samplers)) {
        r.status = "refused";
        r.message = error;
        // The game's program, to read the code around the stop (the lab).
        write_file(out_dir / widen(r.name + ".game.bin"), bytes);
      } else if (!pc.finish(error) || !shader::lift(p, code, info, shader::LiftForm::Console, con, error) || !con.finish(error)) {
        r.status = "unfinished";
        r.message = error;
      } else if (!shader::lift_root_signature(p, info, rs, error)) {
        r.status = "root signature";
        r.message = error;
      } else {
        // The static samplers' state, from the S# words the code holds.
        for (shader::LiftSampler& sm : rs.static_samplers) {
          for (const shader::LiftSampler& u : samplers) {
            if (u.reg == sm.reg) {
              sm.known = true;
              sm.cmp = u.cmp;
              std::copy(u.words, u.words + 4, sm.words);
            }
          }
        }
        host::CompileResult a = host::assemble_dxil(shader::dxil::write_bitcode(pc));
        uint64_t flags = 0;
        if (!a.ok && shader::dxil::validator_flags(a.messages, flags)) {
          pc.set_flags(flags);
          a = host::assemble_dxil(shader::dxil::write_bitcode(pc));
        }
        if (flags) con.set_flags(flags);
        host::CompileResult cf = host::assemble_dxil(shader::dxil::write_bitcode(con), false);
        // The front end's options the console compiler needs (its wave size; a vertex program's
        // signature packing).
        std::vector<shader::ConsoleOption> options;
        if (p.wave32) options.push_back({shader::kOptionWave32, "1"});
        if (p.stage == shader::HwStage::Vs && info.vs.packed()) options.push_back({shader::kOptionSignaturePacking, "1"});
        if (cf.ok && !options.empty()) {
          auto with = shader::with_console_options(cf.dxil, options, error);
          if (with) cf.dxil = std::move(*with);
          else cf = {false, {}, "console options: " + error};
        }
        if (!cf.ok) {
          r.status = "unassembled";
          r.message = cf.messages.substr(0, 600);
        } else {
          // The console form goes to the round trip even when the PC form is refused.
          r.status = a.ok ? "lifted" : "pc invalid";
          if (!a.ok) r.message = a.messages.substr(0, 600);
          write_file(out_dir / widen(r.name + ".dxil"), cf.dxil);
          if (a.ok) write_file(out_dir / widen(r.name + ".pc.dxil"), a.dxil);
          // The refused PC form's bitcode, to read why (llvm-dis).
          else write_file(out_dir / widen(r.name + ".pc.bad.bc"), shader::dxil::write_bitcode(pc));
          write_file(out_dir / widen(r.name + ".rs"), shader::serialize_root_signature(rs));
          write_file(out_dir / widen(r.name + ".game.bin"), bytes);
          // A pixel program's round trip (scripts/roundtrip.py --stage ps): its partner vertex
          // program and its render targets' formats.
          if (p.stage == shader::HwStage::Ps) {
            shader::dxil::Module vs;
            std::string why;
            if (shader::partner_vs(info, shader::LiftForm::Console, vs, why) && vs.finish(why)) {
              const host::CompileResult pv = host::assemble_dxil(shader::dxil::write_bitcode(vs), false);
              if (pv.ok) write_file(out_dir / widen(r.name + ".partner.dxil"), pv.dxil);
              else why = pv.messages.substr(0, 300);
            }
            if (!why.empty()) r.message = "partner: " + why;
            const std::string rtv = shader::rtv_formats(p, code, info);
            if (!rtv.empty()) write_file(out_dir / widen(r.name + ".rtv"), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rtv.data()), rtv.size()));
          }
        }
      }
      for (char& ch : r.message) {
        if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
      }
      results.push_back(std::move(r));
    }
  }
}

// A refusal's reason without where it was met ("dword 12: v_bfe_u32" -> "v_bfe_u32").
std::string reason(const std::string& message) {
  std::string s = message;
  if (s.starts_with("dword ")) {
    const size_t colon = s.find(": ");
    if (colon != std::string::npos) s = s.substr(colon + 2);
  }
  return s.substr(0, 90);
}

}  // namespace

int lift(const std::string& wanted, const fs::path& pack_dir, const fs::path& out_dir) {
  std::vector<fs::path> files;
  // `cs` / `ps` / `vs`: every program of that stage; else containers whose name starts with `wanted`.
  std::optional<shader::HwStage> only;
  if (wanted == "cs") only = shader::HwStage::Cs;
  if (wanted == "ps") only = shader::HwStage::Ps;
  if (wanted == "vs") only = shader::HwStage::Vs;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(pack_dir, ec)) {
    if (e.path().extension() != L".dxbc") continue;
    if (only || istarts_with_ascii(narrow(e.path().filename().wstring()), wanted)) files.push_back(e.path());
  }
  std::sort(files.begin(), files.end());
  if (files.empty()) {
    std::fprintf(stderr, "no container starts with %s\n", wanted.c_str());
    return 1;
  }
  fs::create_directories(out_dir, ec);
  std::vector<Result> results;
  std::mutex lock;
  std::atomic<size_t> next{0};
  std::vector<std::thread> workers;
  const unsigned n = std::max(1u, std::thread::hardware_concurrency());
  for (unsigned w = 0; w < n; ++w) {
    workers.emplace_back([&] {
      for (size_t i; (i = next++) < files.size();) {
        std::vector<Result> mine;
        lift_file(files[i], out_dir, only, mine);
        const std::lock_guard<std::mutex> g(lock);
        results.insert(results.end(), mine.begin(), mine.end());
      }
    });
  }
  for (std::thread& t : workers) t.join();
  std::sort(results.begin(), results.end(), [](const Result& a, const Result& b) { return a.name < b.name; });

  std::ofstream tsv(out_dir / L"lift.tsv", std::ios::binary);
  tsv << "program\tstage\tstatus\tmessage\n";
  std::map<std::string, size_t> by_status;
  std::map<std::string, std::pair<size_t, std::string>> reasons;  // reason -> count, example
  for (const Result& r : results) {
    tsv << r.name << '\t' << r.stage << '\t' << r.status << '\t' << r.message << '\n';
    ++by_status[r.status];
    if (r.status != "lifted") {
      auto& e = reasons[r.status + ": " + reason(r.message)];
      if (e.first++ == 0) e.second = r.name;
    }
  }
  std::printf("%zu programs:", results.size());
  for (const auto& [k, v] : by_status) std::printf(" %s %zu,", k.c_str(), v);
  std::printf("\nfirst things met that are not lifted yet:\n");
  std::vector<std::pair<size_t, std::string>> sorted;
  for (const auto& [k, v] : reasons) sorted.emplace_back(v.first, k);
  std::sort(sorted.rbegin(), sorted.rend());
  for (size_t i = 0; i < sorted.size() && i < 40; ++i) {
    std::printf("  %6zu  %s  (e.g. %s)\n", sorted[i].first, sorted[i].second.c_str(), reasons[sorted[i].second].second.c_str());
  }
  std::printf("wrote %s\n", narrow((out_dir / L"lift.tsv").wstring()).c_str());
  return 0;
}

}  // namespace am::tools

// am-shaders lift: console programs back to DXIL (shader/lift.h), for the decompile's round trip
// through the console compiler (xbox-roundtrip, scripts\roundtrip.py; docs/notes/decompile.md).

#include <windows.h>
// (after windows.h)
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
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

// Where the lift's time goes, summed over the threads (microseconds), for the summary.
enum Phase { kRead, kLiftPc, kFinishPc, kLiftConsole, kFinishConsole, kValidate, kAssemble, kPartner, kPhases };
const char* const kPhaseNames[kPhases] = {"read", "lift pc", "finish pc", "lift console", "finish console", "validate pc", "assemble console", "partner"};
// `--install`: each validated PC form also goes to <cache>\shaders\lifted\<marker>.dxil (the
// marker: the code's first 24 bytes in hex, as the runtime names programs), where the runtime
// loads lifted programs from (docs/notes/lifted-runtime.md).
fs::path install_dir;
// `@<list>` lines of 48 hex digits: programs by their marker (the runtime's name for a program, as
// its records give them: cache\shaders\lifted\compiled.tsv), lifted from any container.
std::unordered_set<std::string> wanted_markers;

// A program's marker: its code's first 24 bytes in hex.
template <class Bytes>
std::string marker_of(const Bytes& bytes) {
  static const char* const kHex = "0123456789abcdef";
  std::string marker;
  for (size_t k = 0; k < 24 && k < bytes.size(); ++k) {
    marker += kHex[static_cast<uint8_t>(bytes[k]) >> 4];
    marker += kHex[static_cast<uint8_t>(bytes[k]) & 15];
  }
  return marker;
}
std::atomic<uint64_t> phase_us[kPhases];
// AMERICAS_LIFT_SEPARATE=1: each form's lift learns on its own (the check of the carried hints).
const bool separate = [] {
  char buf[8] = {};
  return GetEnvironmentVariableA("AMERICAS_LIFT_SEPARATE", buf, sizeof buf) > 0 && buf[0] == '1';
}();
// Lab (scripts/orders.py): AM_MOVES_FILE=<file>, a move list a line (AM_MOVE's form): each
// program's console form is also written once per line, finished with those moves, as
// <name>__<line, ':' as '_', ';' as '+'>.dxil (one lift for every variant).
const std::vector<std::string> lab_moves = [] {
  std::vector<std::string> out;
  char path[1024] = {};
  const DWORD n = GetEnvironmentVariableA("AM_MOVES_FILE", path, sizeof path);
  if (!n || n >= sizeof path) return out;
  std::ifstream f(path);
  for (std::string line; std::getline(f, line);) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (!line.empty()) out.push_back(line);
  }
  return out;
}();
// The order of its DXIL instructions DXC wrote a program in, where no lifter rule finds it: the
// moves (AM_MOVE's form) the order search learned against the game's code (scripts/order-search.py,
// C:\Project Americas\cache\shaders\lift-moves.tsv, game data kept out of the repository: name,
// tab, moves). Applied to the console form only; the order does not change what the program
// computes. AMERICAS_LIFT_MOVES=0 lifts without them (the rules alone).
const std::map<std::string, std::string> learned_moves = [] {
  std::map<std::string, std::string> out;
  char buf[8] = {};
  if (GetEnvironmentVariableA("AMERICAS_LIFT_MOVES", buf, sizeof buf) > 0 && buf[0] == '0') return out;
  std::ifstream f(AM_LIFT_MOVES_FILE);
  for (std::string line; std::getline(f, line);) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    const size_t tab = line.find('	');
    if (line.empty() || line[0] == '#' || tab == std::string::npos) continue;
    out[line.substr(0, tab)] = line.substr(tab + 1);
  }
  return out;
}();
// A mesh program's output registers no pixel program it can pair with reads (scripts/ms-unread.py,
// C:\Project Americas\cache\shaders\lift-ms-unread.tsv: name, tab, registers by commas): the PC
// form leaves them out where its outputs pass D3D12's 32 KiB (lift.cpp). AMERICAS_LIFT_MS_UNREAD
// names another table: one pixel program's (scripts/ms-pair.py, a mesh program's pair lift).
const std::map<std::string, std::vector<uint32_t>> ms_unread = [] {
  std::map<std::string, std::vector<uint32_t>> out;
#pragma warning(suppress : 4996)
  const char* other = std::getenv("AMERICAS_LIFT_MS_UNREAD");
  std::ifstream f(other ? other : AM_LIFT_MS_UNREAD_FILE);
  for (std::string line; std::getline(f, line);) {
    const size_t tab = line.find('	');
    if (line.empty() || line[0] == '#' || tab == std::string::npos) continue;
    std::vector<uint32_t>& regs = out[line.substr(0, tab)];
    for (size_t q = tab + 1; q < line.size();) {
      size_t e = line.find(',', q);
      if (e == std::string::npos) e = line.size();
      if (e > q) regs.push_back(static_cast<uint32_t>(std::stoul(line.substr(q, e - q))));
      q = e + 1;
    }
  }
  return out;
}();
uint64_t since(std::chrono::steady_clock::time_point t0) {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
}
template <typename F>
auto timed(Phase ph, F&& f) {
  const auto t0 = std::chrono::steady_clock::now();
  auto r = f();
  phase_us[ph] += since(t0);
  return r;
}

void write_file(const fs::path& path, std::span<const uint8_t> bytes) {
  std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// One container's programs: lifted, assembled and validated; the DXIL, its root signature and
// the game's program written to `out_dir` as <name>.dxil, <name>.rs, <name>.game.bin (the
// last for refused programs too).
// `only`: lift only programs of that stage (cs, ps, vs), or all. `picked`: only these programs'
// indices (a name list's), or all when empty.
void lift_file(const fs::path& file, const fs::path& out_dir, std::optional<shader::HwStage> only, const std::vector<int>& picked,
               std::vector<Result>& results) {
  const std::string stem = narrow(file.stem().wstring());
  std::string error;
  const auto t0 = std::chrono::steady_clock::now();
  auto view = FileView::open(file, error);
  const auto c = view ? shader::parse_container(view->bytes(), error) : std::nullopt;
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  const shader::Part* psv = c ? c->find("PSV0") : nullptr;
  // (A title DLL's program, FidelityFX's: an ACCC part instead of DXIL; console_program.h.)
  const shader::Part* accc = c && !dxil ? c->find("ACCC") : nullptr;
  const shader::Part* rts0 = c ? c->find("RTS0") : nullptr;
  const auto console = dxil   ? shader::read_console_shader(dxil->data, error)
                       : accc ? (rts0 ? shader::read_fspx_shader(accc->data, rts0->data, error) : (error = "ACCC without RTS0", std::nullopt))
                              : std::nullopt;
  phase_us[kRead] += since(t0);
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
      const int at = index++;
      const auto p0 = std::chrono::steady_clock::now();
      Result r{stem + "_" + std::to_string(at), shader::hw_stage_name(p.stage)};
      if (only && p.stage != *only) continue;
      if (!picked.empty() && std::find(picked.begin(), picked.end(), at) == picked.end()) continue;
      if (!wanted_markers.empty()) {
        const auto head = b.code(p);
        if (head.size() < 24 || !wanted_markers.contains(marker_of(head))) continue;
      }
      // A vertex program's interface: its signatures and the fetch shader's attribute map.
      if ((p.stage == shader::HwStage::Vs || p.stage == shader::HwStage::Ms || p.stage == shader::HwStage::Es || p.stage == shader::HwStage::Gs) &&
          !shader::read_vs_io(view->bytes(), b.record(p), info.vs, error)) {
        results.push_back({r.name, r.stage, "unreadable", error});
        continue;
      }
      // (A mesh program fetches nothing; its record's output table is a vertex program's.)
      if (p.stage == shader::HwStage::Ms) {
        info.vs.attrs.clear();
        info.vs.inputs.clear();
        info.vs.unread.clear();
        if (const auto u = ms_unread.find(r.name); u != ms_unread.end()) info.vs.unread = u->second;
      }
      const auto bytes = b.code(p);
      const std::span<const uint32_t> code(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4);
      // The PC form, validated; then the console form (Xbox intrinsics, for the round trip) with
      // the shader flags the validator settled on.
      shader::dxil::Module pc, con;
      std::optional<shader::dxil::Module> unfinished;  // the console form before finish (lab_moves)
      shader::LiftRootSignature rs;
      std::vector<shader::LiftSampler> samplers;
      // The console form starts from what the PC form's lift learned (the same DXIL as learning it
      // again: checked on every program with AMERICAS_LIFT_SEPARATE=1, which lifts each form on
      // its own as before).
      shader::LiftLearned learned;
      shader::LiftLearned* const carry = separate ? nullptr : &learned;
      if (!timed(kLiftPc, [&] { return shader::lift(p, code, info, shader::LiftForm::Pc, pc, error, &samplers, carry); })) {
        r.status = "refused";
        r.message = error;
        // The game's program, to read the code around the stop (the lab).
        write_file(out_dir / widen(r.name + ".game.bin"), bytes);
      } else if (!timed(kFinishPc, [&] { return pc.finish(error); }) ||
                 !timed(kLiftConsole, [&] {
                   if (!shader::lift(p, code, info, shader::LiftForm::Console, con, error, nullptr, carry)) return false;
                   if (const auto lm = learned_moves.find(r.name); lm != learned_moves.end()) con.set_moves(lm->second);
                   if (!lab_moves.empty()) unfinished = con;
                   return true;
                 }) ||
                 !timed(kFinishConsole, [&] { return con.finish(error); })) {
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
        host::CompileResult a = timed(kValidate, [&] { return host::assemble_dxil(shader::dxil::write_bitcode(pc)); });
        uint64_t flags = 0;
        if (!a.ok && shader::dxil::validator_flags(a.messages, flags)) {
          pc.set_flags(flags);
          a = timed(kValidate, [&] { return host::assemble_dxil(shader::dxil::write_bitcode(pc)); });
        }
        if (flags) con.set_flags(flags);
        host::CompileResult cf = timed(kAssemble, [&] { return host::assemble_dxil(shader::dxil::write_bitcode(con), false); });
        // The front end's options the console compiler needs (its wave size; a vertex program's
        // signature packing).
        std::vector<shader::ConsoleOption> options;
        if (p.wave32) options.push_back({shader::kOptionWave32, "1"});
        if ((p.stage == shader::HwStage::Vs || p.stage == shader::HwStage::Ms) && info.vs.packed()) options.push_back({shader::kOptionSignaturePacking, "1"});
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
          // The PC form's root signature (table CBVs as raw SRVs: lift.h kLiftRawCbvSpace); `rs`
          // stays the console form's (the round trip's).
          shader::LiftRootSignature rs_pc;
          std::string rs_why;
          if (!shader::lift_root_signature(p, info, rs_pc, rs_why, shader::LiftForm::Pc)) rs_pc = rs;  // (built once already: not met)
          rs_pc.static_samplers = rs.static_samplers;
          if (a.ok) {
            write_file(out_dir / widen(r.name + ".pc.dxil"), a.dxil);
            write_file(out_dir / widen(r.name + ".pc.rs"), shader::serialize_root_signature(rs_pc));
            if (!install_dir.empty() && bytes.size() >= 24) {
              const std::string marker = marker_of(bytes);
              write_file(install_dir / widen(marker + ".dxil"), a.dxil);
              // Its root signature (the registers its code binds, at the title's slots), the PC
              // form's (table CBVs as raw SRVs: lift.h kLiftRawCbvSpace): the runtime builds each
              // lifted pipeline's host root signature from them.
              write_file(install_dir / widen(marker + ".rs"), shader::serialize_root_signature(rs_pc));
              // What it may write beyond its tables (the runtime's copy-back): "heap-uav 1" if it
              // takes an unordered access view from the resource heap.
              const std::string writes = std::string("heap-uav ") + (pc.heap_uavs() ? "1" : "0") + "\n";
              write_file(install_dir / widen(marker + ".writes"), std::vector<uint8_t>(writes.begin(), writes.end()));
            }
          }
          // The refused PC form's bitcode, to read why (llvm-dis).
          else write_file(out_dir / widen(r.name + ".pc.bad.bc"), shader::dxil::write_bitcode(pc));
          write_file(out_dir / widen(r.name + ".rs"), shader::serialize_root_signature(rs));
          write_file(out_dir / widen(r.name + ".game.bin"), bytes);
          for (size_t k = 0; unfinished && k < lab_moves.size(); ++k) {
            shader::dxil::Module v = *unfinished;
            v.set_moves(lab_moves[k]);
            std::string why;
            if (!v.finish(why)) continue;
            if (flags) v.set_flags(flags);
            host::CompileResult vf = host::assemble_dxil(shader::dxil::write_bitcode(v), false);
            if (vf.ok && !options.empty()) {
              auto with = shader::with_console_options(vf.dxil, options, why);
              if (!with) continue;
              vf.dxil = std::move(*with);
            }
            if (!vf.ok) continue;
            std::string tag = lab_moves[k];
            for (char& ch : tag) ch = ch == ':' ? '_' : ch == ';' ? '+' : ch;
            write_file(out_dir / widen(r.name + "__" + tag + ".dxil"), vf.dxil);
          }
          // A pixel program's round trip (scripts/roundtrip.py --stage ps): its partner vertex
          // program and its render targets' formats.
          if (p.stage == shader::HwStage::Ps) {
            shader::dxil::Module vs;
            std::string why;
            if (timed(kPartner, [&] { return shader::partner_vs(info, shader::LiftForm::Console, vs, why) && vs.finish(why); })) {
              const host::CompileResult pv = timed(kPartner, [&] { return host::assemble_dxil(shader::dxil::write_bitcode(vs), false); });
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
      // A line a program as it is done, on stderr (a progress console follows it; stdout keeps
      // the summary for scripts).
      std::fprintf(stderr, "lift %s  %s  %s  %.1f s%s%.100s\n", r.stage.c_str(), r.name.c_str(), r.status.c_str(),
                   static_cast<double>(since(p0)) / 1e6, r.message.empty() ? "" : "  ", r.message.c_str());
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

int install_root_signatures(const std::vector<fs::path>& raw_dirs, const fs::path& pack_dir) {
  const fs::path lifted = pack_dir.parent_path() / L"lifted";
  const auto read_all = [](const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  };
  static const char* const kHex = "0123456789abcdef";
  size_t written = 0, same = 0, other = 0, none = 0;
  for (const fs::path& dir : raw_dirs) {
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) {
      const std::wstring file = e.path().filename().wstring();
      if (!file.ends_with(L".pc.dxil")) continue;
      const fs::path base = dir / file.substr(0, file.size() - 8);
      std::vector<uint8_t> code(24);
      {
        std::ifstream in(fs::path(base.wstring() + L".game.bin"), std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(code.data()), 24)) continue;
      }
      std::string marker;
      for (const uint8_t b : code) {
        marker += kHex[b >> 4];
        marker += kHex[b & 15];
      }
      const fs::path installed = lifted / widen(marker + ".dxil");
      if (!fs::exists(installed, ec)) {
        ++none;
        continue;
      }
      // Only beside the very program installed (another lift's form may bind otherwise).
      if (read_all(installed) != read_all(e.path())) {
        ++other;
        continue;
      }
      // The PC form's root signature where the lift wrote one (.pc.rs), else its only one.
      std::vector<uint8_t> rs = read_all(fs::path(base.wstring() + L".pc.rs"));
      if (rs.empty()) rs = read_all(fs::path(base.wstring() + L".rs"));
      const fs::path to = lifted / widen(marker + ".rs");
      if (rs.empty()) continue;
      if (fs::exists(to, ec) && read_all(to) == rs) {
        ++same;
        continue;
      }
      write_file(to, rs);
      ++written;
    }
  }
  std::printf("root signatures installed: %zu written, %zu already there; %zu programs another lift installed, %zu not installed\n", written,
              same, other, none);
  return 0;
}

void lift_install(bool on, const fs::path& pack_dir) {
  install_dir = on ? pack_dir.parent_path() / L"lifted" : fs::path();
  std::error_code ec;
  if (on) fs::create_directories(install_dir, ec);
}

int lift(const std::string& wanted, const fs::path& pack_dir, const fs::path& out_dir) {
  std::vector<fs::path> files;
  // `cs` / `ps` / `vs`: every program of that stage; `@<file>`: the programs a name list gives
  // (`<container>_<n>` a line, or a container's hash prefix for all of its programs; a class's
  // list from scripts\classes.py, an identical set); else containers whose name starts with `wanted`.
  std::optional<shader::HwStage> only;
  if (wanted == "cs") only = shader::HwStage::Cs;
  if (wanted == "ps") only = shader::HwStage::Ps;
  if (wanted == "vs") only = shader::HwStage::Vs;
  if (wanted == "ms") only = shader::HwStage::Ms;
  if (wanted == "es") only = shader::HwStage::Es;
  if (wanted == "gs") only = shader::HwStage::Gs;
  std::map<std::string, std::vector<int>> listed;  // container (lower case) -> programs (empty: all)
  std::vector<std::string> prefixes;
  if (wanted.starts_with("@")) {
    std::ifstream in(fs::path(widen(wanted.substr(1))));
    if (!in) {
      std::fprintf(stderr, "cannot read the name list %s\n", wanted.substr(1).c_str());
      return 1;
    }
    for (std::string line; std::getline(in, line);) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
      line = line.substr(0, line.find('\t'));
      if (line.empty() || line.starts_with("#")) continue;
      for (char& ch : line) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (line.size() == 48 && line.find_first_not_of("0123456789abcdef") == std::string::npos) {
        wanted_markers.insert(line);
        continue;
      }
      const size_t us = line.rfind('_');
      if (us != std::string::npos && us + 1 < line.size() && line.find_first_not_of("0123456789", us + 1) == std::string::npos) {
        listed[line.substr(0, us)].push_back(std::stoi(line.substr(us + 1)));
      } else {
        prefixes.push_back(line);
      }
    }
  }
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(pack_dir, ec)) {
    if (e.path().extension() != L".dxbc") continue;
    std::string stem = narrow(e.path().stem().wstring());
    for (char& ch : stem) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (wanted.starts_with("@")) {
      const bool by_prefix = !wanted_markers.empty() ||
                             std::any_of(prefixes.begin(), prefixes.end(), [&](const std::string& pre) { return stem.starts_with(pre); });
      if (by_prefix) listed[stem].clear();
      if (by_prefix || listed.contains(stem)) files.push_back(e.path());
    } else if (only || istarts_with_ascii(narrow(e.path().filename().wstring()), wanted)) {
      files.push_back(e.path());
    }
  }
  // The largest containers first: the long lifts start at once and the last ones are short (no
  // worker left alone at the end). The results are sorted by name below, as before.
  std::vector<std::pair<uintmax_t, fs::path>> by_size;
  for (const fs::path& f : files) by_size.emplace_back(fs::file_size(f, ec), f);
  std::sort(by_size.begin(), by_size.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
  for (size_t i = 0; i < files.size(); ++i) files[i] = by_size[i].second;
  if (files.empty()) {
    std::fprintf(stderr, "no container starts with %s\n", wanted.c_str());
    return 1;
  }
  fs::create_directories(out_dir, ec);
  const auto started = std::chrono::steady_clock::now();
  std::vector<Result> results;
  std::mutex lock;
  std::atomic<size_t> next{0};
  std::vector<std::thread> workers;
  const unsigned n = std::max(1u, std::thread::hardware_concurrency());
  // Where a run starts in the log (scripts\shaders-dashboard.py counts the program lines after it).
  std::fprintf(stderr, "lift start %s: %zu containers on %u threads, into %s%s\n", wanted.c_str(), files.size(), n,
               narrow(out_dir.wstring()).c_str(), install_dir.empty() ? "" : ", installed");
  // A memory gate: a worker starts its next program only while the free physical memory the
  // system reports covers the largest footprint one lift has had so far (the process's private
  // bytes over the lifts running when measured), whatever else runs on the machine. One lift
  // always runs, so the job never stalls.
  std::atomic<unsigned> running{0};
  std::mutex gate;
  std::atomic<uint64_t> per_lift{0};
  const auto measure = [&] {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    const unsigned r = running.load();
    if (r == 0 || !K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) return;
    const uint64_t each = pmc.PrivateUsage / r;
    for (uint64_t was = per_lift.load(); each > was && !per_lift.compare_exchange_weak(was, each);) {
    }
  };
  const auto may_start = [&] {
    measure();
    if (running.load() == 0) return true;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    return !GlobalMemoryStatusEx(&ms) || ms.ullAvailPhys > per_lift.load();
  };
  for (unsigned w = 0; w < n; ++w) {
    workers.emplace_back([&] {
      for (size_t i; (i = next++) < files.size();) {
        for (;;) {
          const std::lock_guard<std::mutex> g(gate);
          if (may_start()) {
            ++running;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::vector<Result> mine;
        std::string stem = narrow(files[i].stem().wstring());
        for (char& ch : stem) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const auto it = listed.find(stem);
        lift_file(files[i], out_dir, only, it == listed.end() ? std::vector<int>{} : it->second, mine);
        measure();
        --running;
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
  std::printf("time: %.0f s on %u threads; thread seconds:", static_cast<double>(since(started)) / 1e6, n);
  for (int ph = 0; ph < kPhases; ++ph) std::printf(" %s %.0f,", kPhaseNames[ph], static_cast<double>(phase_us[ph].load()) / 1e6);
  std::printf(" %llu lift attempts", static_cast<unsigned long long>(shader::lift_attempts()));
  std::printf("\n");
  std::printf("wrote %s\n", narrow((out_dir / L"lift.tsv").wstring()).c_str());
  return 0;
}

}  // namespace am::tools

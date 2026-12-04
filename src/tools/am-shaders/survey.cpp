// am-shaders survey / disasm: the console programs of the corpus through the RDNA 2 decoder.

#include "survey.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

#include "core/file_view.h"
#include "core/json.h"
#include "core/text.h"
#include "shader/console_program.h"
#include "shader/container.h"
#include "shader/rdna2.h"

namespace fs = std::filesystem;
namespace rd = am::shader::rdna2;

namespace am::tools {
namespace {

constexpr uint32_t kCodeEnd = 0xBF9F0000;

struct Stats {
  uint64_t containers = 0, unreadable = 0, programs = 0, instructions = 0, dwords = 0, unreached_dwords = 0;
  uint64_t clean = 0;  // every instruction known, s_endpgm found, nothing but s_code_end after it
  std::map<std::string, uint64_t> by_name, by_encoding, by_stage, failures, unknown_opcodes, wave;
  std::map<std::string, std::string> failure_example;  // reason -> container
  void merge(const Stats& o) {
    containers += o.containers;
    unreadable += o.unreadable;
    programs += o.programs;
    instructions += o.instructions;
    dwords += o.dwords;
    unreached_dwords += o.unreached_dwords;
    clean += o.clean;
    for (const auto& [k, v] : o.by_name) by_name[k] += v;
    for (const auto& [k, v] : o.by_encoding) by_encoding[k] += v;
    for (const auto& [k, v] : o.by_stage) by_stage[k] += v;
    for (const auto& [k, v] : o.failures) failures[k] += v;
    for (const auto& [k, v] : o.unknown_opcodes) unknown_opcodes[k] += v;
    for (const auto& [k, v] : o.wave) wave[k] += v;
    for (const auto& [k, v] : o.failure_example) failure_example.emplace(k, v);
  }
  void fail(const std::string& reason, const std::string& where) {
    ++failures[reason];
    failure_example.emplace(reason, where);
  }
};

std::span<const uint32_t> as_dwords(std::span<const uint8_t> bytes) {
  return {reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / 4};
}

// One program, by control flow from its entry: what it reaches must decode; what it never
// reaches (data after s_endpgm, the s_code_end padding) is counted apart.
void survey_program(std::span<const uint32_t> code, Stats& s, const std::string& where) {
  const rd::ProgramScan scan = rd::scan_program(code);
  bool clean = scan.errors == 0;
  if (scan.errors) {
    s.fail(scan.first_error_reason, where);
    // An unknown opcode stops a path: name it for the histogram.
    rd::Instruction insn;
    if (scan.first_error < code.size() && rd::decode(code, scan.first_error, insn) == rd::DecodeStatus::UnknownOpcode) {
      ++s.unknown_opcodes[std::string(rd::encoding_name(insn.encoding)) + " " + std::to_string(insn.opcode)];
    }
  }
  if (!scan.ends && !scan.indirect) {
    s.fail("no reachable s_endpgm", where);
    clean = false;
  }
  if (scan.indirect) ++s.wave["indirect jumps"];
  size_t reached = 0;
  for (uint32_t at : scan.starts) {
    rd::Instruction insn;
    rd::decode(code, at, insn);
    reached += insn.dwords;
    ++s.instructions;
    ++s.by_name[insn.info->name];
    ++s.by_encoding[rd::encoding_name(insn.encoding) + std::string(insn.form == rd::Form::Sdwa ? " sdwa"
                                                                   : insn.form == rd::Form::Dpp16 ? " dpp"
                                                                   : insn.form == rd::Form::Dpp8 ? " dpp8" : "")];
  }
  s.unreached_dwords += code.size() - reached;
  s.clean += clean;
}

void survey_file(const fs::path& file, Stats& s) {
  ++s.containers;
  const std::string where = narrow(file.filename().wstring());
  std::string error;
  auto view = FileView::open(file, error);
  if (!view) {
    ++s.unreadable;
    s.fail("unreadable file", where);
    return;
  }
  const auto c = shader::parse_container(view->bytes(), error);
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  if (!dxil) {
    s.fail("no DXIL part", where);
    return;
  }
  const auto console = shader::read_console_shader(dxil->data, error);
  if (!console) {
    s.fail("console blob: " + error, where);
    return;
  }
  for (const shader::NativeBlob& b : console->blobs) {
    for (const shader::NativeProgram& p : b.programs) {
      ++s.programs;
      ++s.by_stage[shader::hw_stage_name(p.stage)];
      ++s.wave[p.wave32 ? "wave32" : "wave64"];
      const auto code = as_dwords(b.code(p));
      s.dwords += code.size();
      survey_program(code, s, where);
    }
  }
}

std::vector<fs::path> corpus(const fs::path& dir) {
  std::vector<fs::path> files;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.path().extension() == L".dxbc") files.push_back(e.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

void write_counts(JsonWriter& j, const char* key, const std::map<std::string, uint64_t>& m) {
  std::vector<std::pair<uint64_t, std::string>> v;
  for (const auto& [k, n] : m) v.emplace_back(n, k);
  std::sort(v.rbegin(), v.rend());
  j.key(key).begin_object();
  for (const auto& [n, k] : v) j.field(k, n);
  j.end_object();
}

}  // namespace

int survey(const fs::path& pack_dir, const fs::path& out_json) {
  const auto files = corpus(pack_dir);
  if (files.empty()) {
    std::fprintf(stderr, "no containers in %s: run am-shaders index first\n", narrow(pack_dir.wstring()).c_str());
    return 1;
  }
  const auto start = std::chrono::steady_clock::now();
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  std::atomic<size_t> next{0};
  std::mutex merge_lock;
  Stats total;
  const unsigned workers = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < workers; ++t) {
    threads.emplace_back([&] {
      Stats mine;
      for (size_t i; (i = next.fetch_add(1)) < files.size();) survey_file(files[i], mine);
      std::lock_guard<std::mutex> lock(merge_lock);
      total.merge(mine);
    });
  }
  for (auto& t : threads) t.join();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  JsonWriter j;
  j.begin_object();
  j.field("containers", total.containers).field("programs", total.programs).field("clean_programs", total.clean)
      .field("instructions", total.instructions).field("code_dwords", total.dwords)
      .field("unreached_dwords", total.unreached_dwords).field("seconds", seconds);
  write_counts(j, "failures", total.failures);
  j.key("failure_examples").begin_object();
  for (const auto& [k, v] : total.failure_example) j.field(k, v);
  j.end_object();
  write_counts(j, "unknown_opcodes", total.unknown_opcodes);
  write_counts(j, "stages", total.by_stage);
  write_counts(j, "waves", total.wave);
  write_counts(j, "encodings", total.by_encoding);
  write_counts(j, "instructions_by_name", total.by_name);
  j.end_object();
  std::error_code ec;
  fs::create_directories(out_json.parent_path(), ec);
  std::ofstream(out_json, std::ios::binary) << j.str() << '\n';

  std::printf("%llu containers, %llu programs, %llu instructions (%s of code) in %.1f s\n",
              static_cast<unsigned long long>(total.containers), static_cast<unsigned long long>(total.programs),
              static_cast<unsigned long long>(total.instructions), format_bytes(total.dwords * 4).c_str(), seconds);
  std::printf("clean programs: %llu of %llu (%.2f %%)\n", static_cast<unsigned long long>(total.clean),
              static_cast<unsigned long long>(total.programs), total.programs ? 100.0 * total.clean / total.programs : 0.0);
  std::printf("distinct instructions: %zu\n", total.by_name.size());
  for (const auto& [k, n] : total.failures) std::printf("  failure: %-28s %llu\n", k.c_str(), static_cast<unsigned long long>(n));
  std::printf("wrote %s\n", narrow(out_json.wstring()).c_str());
  return 0;
}

// The 24-byte marker a program's code starts with, as hex (what the runtime looks programs up by).
std::string code_marker(std::span<const uint8_t> code) {
  static const char* const kHex = "0123456789abcdef";
  std::string h;
  for (size_t k = 0; k < 24 && k < code.size(); ++k) {
    h += kHex[code[k] >> 4];
    h += kHex[code[k] & 15];
  }
  return h;
}

int uses(const std::string& prefix, const fs::path& pack_dir) {
  const auto files = corpus(pack_dir);
  std::atomic<size_t> next{0};
  std::mutex lock;
  std::set<std::string> found;
  std::vector<std::thread> threads;
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    threads.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < files.size();) {
        std::string e;
        auto v = FileView::open(files[i], e);
        const auto pc = v ? shader::parse_container(v->bytes(), e) : std::nullopt;
        const shader::Part* part = pc ? pc->find("DXIL") : nullptr;
        const auto cs = part ? shader::read_console_shader(part->data, e) : std::nullopt;
        for (size_t bi = 0; cs && bi < cs->blobs.size(); ++bi) {
          for (const shader::NativeProgram& p : cs->blobs[bi].programs) {
            const auto code = as_dwords(cs->blobs[bi].code(p));
            const rd::ProgramScan scan = rd::scan_program(code);
            for (uint32_t at : scan.starts) {
              rd::Instruction insn;
              if (rd::decode(code, at, insn) != rd::DecodeStatus::Ok || !std::string_view(insn.info->name).starts_with(prefix)) continue;
              std::lock_guard<std::mutex> g(lock);
              found.insert(code_marker(cs->blobs[bi].code(p)));
              break;
            }
          }
        }
      }
    });
  }
  for (auto& t : threads) t.join();
  for (const std::string& m : found) std::printf("%s\n", m.c_str());
  std::fprintf(stderr, "%zu programs use %s*\n", found.size(), prefix.c_str());
  return 0;
}

// ---- am-shaders intent: where each program's descriptors come from ----
//
// The references (#3 vesper-shader resource.rs `Source`, lower.rs `handle`/`heap_index`) trace
// every T#, S# and V# to its source and bind the host's own view: a load from a descriptor table
// or heap at a known place is a heap index (address >> 5, samplers >> 4), a descriptor built
// around a root address is a root view, only one each lane has its own goes per lane. Ours finds
// every T# and S# by hashing its words (the binding table) and every buffer access through the
// page table. This survey counts, over the programs a run used, how many descriptor uses each
// way would serve: in program order (registers written once at the start, as compilers emit
// descriptor loads), a lower bound for the static ones.
namespace {

enum class From : uint8_t { Unknown, Const, User, Table, TableDynamic, RootMemory, OtherMemory, PerLane, Count };
const char* from_name(From f) {
  switch (f) {
    case From::Unknown: return "unknown";
    case From::Const: return "constant";
    case From::User: return "root (built around a root address or constant)";
    case From::Table: return "table/heap, fixed place";
    case From::TableDynamic: return "table/heap, place computed from scalars";
    case From::RootMemory: return "loaded from memory a root address names";
    case From::OtherMemory: return "loaded through a loaded pointer";
    case From::PerLane: return "per lane (readfirstlane)";
    default: return "?";
  }
}

struct Prov {
  From from = From::Unknown;
  uint8_t root = 0xFF;  // for User: the root type the register arrived as
  bool derived = false;
};

struct IntentStats {
  uint64_t programs = 0, missing = 0;
  // [use kind][source]: T# (image), S# (sampler), V# (buffer), V# of s_buffer_load
  uint64_t uses[4][static_cast<int>(From::Count)] = {};
  uint64_t programs_images_all_heap = 0, programs_with_images = 0, programs_buffers_all_direct = 0, programs_with_buffers = 0;
  void merge(const IntentStats& o) {
    programs += o.programs;
    missing += o.missing;
    for (int k = 0; k < 4; ++k)
      for (int f = 0; f < static_cast<int>(From::Count); ++f) uses[k][f] += o.uses[k][f];
    programs_images_all_heap += o.programs_images_all_heap;
    programs_with_images += o.programs_with_images;
    programs_buffers_all_direct += o.programs_buffers_all_direct;
    programs_with_buffers += o.programs_with_buffers;
  }
};

void intent_program(const shader::NativeProgram& p, std::span<const uint32_t> code, IntentStats& st) {
  std::array<Prov, 128> s{};
  for (const shader::RootArrival& ra : p.root_layout) {
    for (uint32_t k = 0; k < ra.sgprs && ra.user + k < s.size(); ++k) s[ra.user + k] = {From::User, ra.root, false};
  }
  const auto sgpr = [&](uint32_t r) -> Prov { return r < 106 ? s[r] : Prov{From::Const}; };
  const auto set = [&](uint32_t r, uint32_t n, Prov v) {
    for (uint32_t k = 0; k < n && r + k < s.size(); ++k) s[r + k] = v;
  };
  const auto loaded_from = [](Prov base, bool dynamic) -> Prov {
    switch (base.from) {
      case From::User:
        if (base.root == 3 || base.root == 5 || base.root == 6) return {dynamic || base.derived ? From::TableDynamic : From::Table, base.root};
        return {From::RootMemory, base.root};
      case From::Table:
      case From::TableDynamic:
        return {From::TableDynamic, base.root};  // (a table address read from a table: still the heaps)
      case From::Const: return {From::RootMemory};
      default: return {From::OtherMemory};
    }
  };
  bool images = false, images_heap = true, buffers = false, buffers_direct = true;
  const auto use = [&](int kind, uint32_t r) {
    const Prov v = sgpr(r);
    ++st.uses[kind][static_cast<int>(v.from)];
    const bool heap = v.from == From::Table || v.from == From::TableDynamic;
    if (kind <= 1) {
      images = true;
      images_heap = images_heap && heap;
    } else {
      buffers = true;
      buffers_direct = buffers_direct && (heap || v.from == From::User);
    }
  };
  const rd::ProgramScan scan = rd::scan_program(code);
  for (uint32_t at : scan.starts) {
    rd::Instruction in;
    if (rd::decode(code, at, in) != rd::DecodeStatus::Ok || !in.info) continue;
    const std::string_view name = in.info->name;
    if (in.encoding == rd::Encoding::Smem) {
      const uint32_t base = in.field(rd::Field::SBASE) * 2, d = in.field(rd::Field::SDATA), so = in.field(rd::Field::SOFFSET);
      const bool buffer = name.starts_with("s_buffer_load");
      if (buffer) use(3, base);
      uint32_t n = 1;
      if (name.ends_with("x2")) n = 2;
      else if (name.ends_with("x4")) n = 4;
      else if (name.ends_with("x8")) n = 8;
      else if (name.ends_with("x16")) n = 16;
      if (name.starts_with("s_load") || buffer) set(d, n, buffer ? Prov{From::RootMemory} : loaded_from(sgpr(base), so != 125));
      continue;
    }
    if (in.encoding == rd::Encoding::Mimg) {
      use(0, in.field(rd::Field::SRSRC) * 4);
      if (!name.starts_with("image_load") && !name.starts_with("image_store") && !name.starts_with("image_atomic") &&
          !name.starts_with("image_get_resinfo") && !name.starts_with("image_bvh")) {
        use(1, in.field(rd::Field::SSAMP) * 4);
      }
      continue;
    }
    if (in.encoding == rd::Encoding::Mubuf || in.encoding == rd::Encoding::Mtbuf) {
      use(2, in.field(rd::Field::SRSRC) * 4);
      continue;
    }
    if (name == "v_readfirstlane_b32" || name == "v_readlane_b32") {
      set(in.field(rd::Field::VDST), 1, {From::PerLane});
      continue;
    }
    // Scalar ALU: a register that copies one keeps its source; one computed from one keeps its
    // source's kind as "derived" (a table address plus an offset is still the heaps).
    if (in.encoding == rd::Encoding::Sop1 || in.encoding == rd::Encoding::Sop2 || in.encoding == rd::Encoding::Sopk) {
      if (!in.has_field(rd::Field::SDST)) continue;
      const uint32_t dst = in.field(rd::Field::SDST);
      const uint32_t width = name.ends_with("_b64") || name.ends_with("_u64") || name.ends_with("_i64") ? 2 : 1;
      Prov v{From::Const};
      bool any = false;
      for (const rd::Field f : {rd::Field::SSRC0, rd::Field::SSRC1}) {
        if (!in.has_field(f)) continue;
        const uint32_t r = in.field(f);
        if (r >= 106) continue;  // constants, literals, inline values, EXEC/VCC and other specials
        const Prov a = sgpr(r);
        if (!any || a.from != From::Const) v = a;
        any = true;
      }
      const bool copy = name.starts_with("s_mov") || name.starts_with("s_cmov") || name.starts_with("s_cselect");
      if (!copy && v.from != From::Const) v.derived = true;
      if (in.encoding == rd::Encoding::Sopk && !name.starts_with("s_movk")) v.derived = true;
      set(dst, width, v);
    }
  }
  ++st.programs;
  if (images) {
    ++st.programs_with_images;
    st.programs_images_all_heap += images_heap;
  }
  if (buffers) {
    ++st.programs_with_buffers;
    st.programs_buffers_all_direct += buffers_direct;
  }
}

}  // namespace

int intent(const fs::path& used_file, const fs::path& pack_dir) {
  // The markers (48 digits) and pipeline prefixes (16) a run used (cache\d3d12\used.txt).
  std::set<std::string> wanted;
  std::ifstream in(used_file);
  for (std::string l; std::getline(in, l);) {
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    std::istringstream words(l);
    std::string w;
    while (words >> w) {
      if (w.size() >= 16 && std::all_of(w.begin(), w.begin() + 16, [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)); })) {
        wanted.insert(w.substr(0, 16));
      }
    }
  }
  if (wanted.empty()) {
    std::fprintf(stderr, "no programs in %s\n", narrow(used_file.wstring()).c_str());
    return 1;
  }
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  const auto files = corpus(pack_dir);
  std::atomic<size_t> next{0};
  std::mutex lock;
  IntentStats total;
  std::map<std::string, IntentStats> by_stage;
  std::set<std::string> seen;
  std::vector<std::thread> threads;
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    threads.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < files.size();) {
        std::string e;
        auto v = FileView::open(files[i], e);
        const auto pc = v ? shader::parse_container(v->bytes(), e) : std::nullopt;
        const shader::Part* part = pc ? pc->find("DXIL") : nullptr;
        const auto cs = part ? shader::read_console_shader(part->data, e) : std::nullopt;
        for (size_t bi = 0; cs && bi < cs->blobs.size(); ++bi) {
          for (const shader::NativeProgram& p : cs->blobs[bi].programs) {
            const std::string m = code_marker(cs->blobs[bi].code(p));
            if (!wanted.count(m.substr(0, 16))) continue;
            {
              std::lock_guard<std::mutex> g(lock);
              if (!seen.insert(m).second) continue;
            }
            IntentStats one;
            intent_program(p, as_dwords(cs->blobs[bi].code(p)), one);
            std::lock_guard<std::mutex> g(lock);
            total.merge(one);
            by_stage[shader::hw_stage_name(p.stage)].merge(one);
          }
        }
      }
    });
  }
  for (auto& t : threads) t.join();
  const char* kinds[4] = {"T# (images)", "S# (samplers)", "V# (buffer loads/stores)", "V# (scalar buffer loads)"};
  const auto print = [&](const std::string& title, const IntentStats& st) {
    std::printf("%s: %llu programs; images all from the heaps in %llu of %llu; buffers all heap or root in %llu of %llu\n", title.c_str(),
                static_cast<unsigned long long>(st.programs), static_cast<unsigned long long>(st.programs_images_all_heap),
                static_cast<unsigned long long>(st.programs_with_images), static_cast<unsigned long long>(st.programs_buffers_all_direct),
                static_cast<unsigned long long>(st.programs_with_buffers));
    for (int k = 0; k < 4; ++k) {
      uint64_t all = 0;
      for (const uint64_t n : st.uses[k]) all += n;
      if (!all) continue;
      std::printf("  %-26s %8llu uses:", kinds[k], static_cast<unsigned long long>(all));
      for (int f = 0; f < static_cast<int>(From::Count); ++f) {
        if (st.uses[k][f]) std::printf("  %s %.1f%%", from_name(static_cast<From>(f)), 100.0 * st.uses[k][f] / all);
      }
      std::printf("\n");
    }
  };
  print("all", total);
  for (const auto& [stage, st] : by_stage) print(stage, st);
  std::fprintf(stderr, "%zu of the %zu wanted prefixes found\n", seen.size(), wanted.size());
  return 0;
}

int disasm(const std::string& wanted, const fs::path& pack_dir, const fs::path& raw_dir) {
  fs::path file;
  // A container name prefix, or a program's 48-digit marker (that program alone is listed).
  const bool by_marker = wanted.size() == 48;
  for (const fs::path& f : corpus(pack_dir)) {
    if (by_marker) {
      std::string e;
      auto v = FileView::open(f, e);
      const auto pc = v ? shader::parse_container(v->bytes(), e) : std::nullopt;
      const shader::Part* part = pc ? pc->find("DXIL") : nullptr;
      const auto cs = part ? shader::read_console_shader(part->data, e) : std::nullopt;
      bool found = false;
      for (size_t bi = 0; cs && bi < cs->blobs.size() && !found; ++bi) {
        for (const shader::NativeProgram& p : cs->blobs[bi].programs) found = found || code_marker(cs->blobs[bi].code(p)) == wanted;
      }
      if (found) {
        file = f;
        break;
      }
    } else if (istarts_with_ascii(narrow(f.filename().wstring()), wanted)) {
      file = f;
      break;
    }
  }
  if (file.empty()) {
    std::fprintf(stderr, "no container starts with %s\n", wanted.c_str());
    return 1;
  }
  std::string error;
  auto view = FileView::open(file, error);
  const auto c = view ? shader::parse_container(view->bytes(), error) : std::nullopt;
  const shader::Part* dxil = c ? c->find("DXIL") : nullptr;
  const auto console = dxil ? shader::read_console_shader(dxil->data, error) : std::nullopt;
  if (!console) {
    std::fprintf(stderr, "%s: %s\n", narrow(file.wstring()).c_str(), error.c_str());
    return 1;
  }
  int index = 0;
  for (const shader::NativeBlob& b : console->blobs) {
    for (const shader::NativeProgram& p : b.programs) {
      const auto bytes = b.code(p);
      if (by_marker && code_marker(bytes) != wanted) {
        ++index;
        continue;
      }
      const auto code = as_dwords(bytes);
      if (by_marker) {
        // The program's record (its stage interface from +0x78), for reading by eye.
        const auto record = b.record(p);
        std::printf("; record, %zu bytes:", record.size());
        for (size_t k = 0; k < record.size() && k < 0x200; ++k) std::printf("%s%02x", k % 32 ? " " : "\n;   ", record[k]);
        std::printf("\n");
      }
      std::printf("; %s program %d: %s, %s, %zu dwords, VGPRs %u, SGPRs %u, LDS %u bytes\n",
                  narrow(file.stem().wstring()).c_str(), index, shader::hw_stage_name(p.stage),
                  p.wave32 ? "wave32" : "wave64", code.size(), p.vgprs, p.sgprs, p.lds_bytes);
      if (!raw_dir.empty()) {
        std::error_code ec;
        fs::create_directories(raw_dir, ec);
        const fs::path out = raw_dir / widen(narrow(file.stem().wstring()) + "_" + std::to_string(index) + ".bin");
        std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
      }
      // By control flow: what the program reaches, in address order; the rest is data.
      const rd::ProgramScan scan = rd::scan_program(code);
      size_t next = 0;
      for (uint32_t at : scan.starts) {
        if (at > next) {
          std::printf("%06zx data, %zu dwords\n", next * 4, at - next);
          // What it decodes to (code reached only through indirect jumps shows here).
          for (size_t d = next; d < at;) {
            rd::Instruction insn;
            if (rd::decode(code, d, insn) != rd::DecodeStatus::Ok || !insn.dwords) break;
            std::printf("  ? %06zx %s\n", d * 4, rd::describe(insn).c_str());
            d += insn.dwords;
          }
        }
        rd::Instruction insn;
        rd::decode(code, at, insn);
        std::printf("%06x %d %s\n", at * 4, insn.dwords, rd::describe(insn).c_str());
        next = at + insn.dwords;
      }
      if (next < code.size()) std::printf("%06zx data, %zu dwords (to the end)\n", next * 4, code.size() - next);
      if (scan.errors) {
        std::printf("; %zu errors, first at %06zx: %s\n", scan.errors, scan.first_error * 4, scan.first_error_reason.c_str());
      }
      ++index;
    }
  }
  return 0;
}

}  // namespace am::tools

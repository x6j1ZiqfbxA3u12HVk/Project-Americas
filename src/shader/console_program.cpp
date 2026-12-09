#include "shader/console_program.h"

#include <cstring>

#include "formats/inflate.h"

namespace am::shader {
namespace {

constexpr size_t kXdatAt = 0x18;
constexpr uint32_t kMaxEntries = 64;
constexpr uint32_t kKindNative = 0x0d;
constexpr uint32_t kXbchVersion = 3;
constexpr size_t kXbchHeader = 0x18;
constexpr uint32_t kFssmVersion = 0x101;
constexpr size_t kFssmHeader = 0x10;
constexpr uint64_t kAbsent = 0xDEADBEEFDEADBEEFull;
constexpr uint64_t kMaxUnpacked = 16u << 20;
constexpr uint64_t kRecordSize = 0x54;

struct Slot {
  HwStage stage;
  size_t at;
};
constexpr Slot kSlots[] = {{HwStage::Ls, 0x08}, {HwStage::Hs, 0x10}, {HwStage::Es, 0x18}, {HwStage::Gs, 0x20},
                           {HwStage::Vs, 0x28}, {HwStage::Ps, 0x30}, {HwStage::Ms, 0x48}, {HwStage::Cs, 0x60}};

template <class T>
bool read(std::span<const uint8_t> d, uint64_t at, T& out) {
  if (at > d.size() || d.size() - at < sizeof(T)) return false;
  std::memcpy(&out, d.data() + at, sizeof(T));
  return true;
}

bool tag(std::span<const uint8_t> d, uint64_t at, const char* t) { return at + 4 <= d.size() && std::memcmp(d.data() + at, t, 4) == 0; }

bool read_blob(std::span<const uint8_t> blob, NativeBlob& out, std::string& error) {
  uint32_t version = 0;
  uint64_t packed = 0, unpacked = 0;
  if (!tag(blob, 0, "XBCH") || !read(blob, 4, version) || !read(blob, 8, packed) || !read(blob, 16, unpacked)) {
    error = "native blob lacks its XBCH header";
    return false;
  }
  if (version != kXbchVersion) {
    error = "unknown XBCH version " + std::to_string(version);
    return false;
  }
  if (unpacked > kMaxUnpacked || packed > blob.size() - kXbchHeader) {
    error = "implausible XBCH sizes";
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(unpacked));
  const auto r = formats::inflate_zlib(blob.subspan(kXbchHeader, static_cast<size_t>(packed)), raw);
  if (r.status != formats::InflateStatus::Ok || r.written != unpacked) {
    error = std::string("XBCH stream: ") + formats::inflate_status_name(r.status);
    return false;
  }
  uint32_t fssm_version = 0;
  uint64_t size = 0;
  if (!tag(raw, 0, "FSSM") || !read(std::span<const uint8_t>(raw), 4, fssm_version) || !read(std::span<const uint8_t>(raw), 8, size)) {
    error = "unpacked blob lacks its FSSM header";
    return false;
  }
  if (fssm_version != kFssmVersion) {
    error = "unknown FSSM version " + std::to_string(fssm_version);
    return false;
  }
  if (size > raw.size() - kFssmHeader) {
    error = "FSSM payload out of bounds";
    return false;
  }
  out.payload.assign(raw.begin() + kFssmHeader, raw.begin() + kFssmHeader + static_cast<ptrdiff_t>(size));
  const std::span<const uint8_t> p(out.payload);
  for (const Slot& s : kSlots) {
    uint64_t record = 0;
    if (!read(p, s.at, record)) {
      error = "FSSM slot table truncated";
      return false;
    }
    if (record == kAbsent) continue;
    NativeProgram prog;
    prog.stage = s.stage;
    prog.record_offset = record;
    uint32_t regs = 0;
    if (record > p.size() || p.size() - record < kRecordSize || !read(p, record, prog.code_offset) ||
        !read(p, record + 8, prog.code_size) || !read(p, record + 0x14, prog.flags) ||
        !read(p, record + 0x4c, prog.lds_bytes) || !read(p, record + 0x50, regs)) {
      error = std::string(hw_stage_name(s.stage)) + " record out of bounds";
      return false;
    }
    if (prog.code_offset > p.size() || p.size() - prog.code_offset < prog.code_size || prog.code_size % 4) {
      error = std::string(hw_stage_name(s.stage)) + " code out of bounds";
      return false;
    }
    if (s.stage == HwStage::Cs) {
      const uint64_t e = record + kRecordSize;
      if (!read(p, e + 0x24, prog.cs_rsrc2) || !read(p, e + 0x28, prog.cs_threads[0]) ||
          !read(p, e + 0x2c, prog.cs_threads[1]) || !read(p, e + 0x30, prog.cs_threads[2])) {
        error = "CS stage data out of bounds";
        return false;
      }
    }
    if (s.stage == HwStage::Ps) {
      // Left empty when the record is shorter (the program's other stages still load).
      const uint64_t e = record + kRecordSize;
      read(p, e + 0x134, prog.ps_input_addr);  // 0 when short
      uint32_t count = 0;
      if (read(p, e + 0x124, count) && count <= 32 && e + 0x24 + uint64_t{count} * 8 <= p.size()) {
        for (uint32_t k = 0; k < count; ++k) {
          const uint8_t* q = p.data() + e + 0x24 + k * 8;
          prog.ps_inputs.push_back({q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]});
        }
      }
      read(p, e + 0x128, prog.ps_rsrc2);
      read(p, e + 0x138, prog.ps_db_shader_control);
      if (read(p, e + 0x148, prog.ps_patch_dwords) && prog.ps_patch_dwords <= 10) {
        for (uint32_t mrt = 0; mrt < 8; ++mrt) {
          const uint64_t at = e + 0x14c + uint64_t{mrt} * 404;
          NativeProgram::ExportPatch patch;
          patch.mrt = mrt;
          if (!read(p, at, patch.offset) || patch.offset == 0xFFFFFFFFu || at + 404 > p.size()) continue;
          std::memcpy(patch.code, p.data() + at + 4, sizeof(patch.code));
          prog.ps_patches.push_back(patch);
        }
      }
    }
    if (s.stage == HwStage::Ms) {
      // E + 0x18c + 16: SPI_SHADER_PGM_RSRC2_GS; E + 0x448: u16 lanes, u16 maximum vertices, u16
      // maximum primitives, u8 user SGPRs, u8 output topology (2: triangles).
      const uint64_t e = record + kRecordSize;
      uint64_t info = 0;  // left 0 when the record is shorter (the program's other stages still load)
      read(p, e + 0x18c + 16, prog.ms_rsrc2);
      read(p, e + 0x448, info);
      prog.ms_threads = static_cast<uint32_t>(info & 0xFFFF);
      prog.ms_max_vertices = static_cast<uint32_t>((info >> 16) & 0xFFFF);
      prog.ms_max_primitives = static_cast<uint32_t>((info >> 32) & 0xFFFF);
      prog.ms_user_sgprs = static_cast<uint32_t>((info >> 48) & 0xFF);
      prog.ms_topology = static_cast<uint32_t>((info >> 56) & 0xFF);
    }
    if (s.stage == HwStage::Gs) {
      const uint64_t e = record + kRecordSize;
      read(p, e + 0x284, prog.gs_max_vertices);  // 0 when short
      read(p, e + 0x28c, prog.gs_vertex_dwords);
    }
    // Where the root signature's parameters arrive: record + 0x28 the table (payload-relative),
    // + 0x38 its count; 20-byte entries: u32 root type (0 constants, 1 a 64-bit address, 3 a
    // table, 4 a static sampler, 5 / 6 the resource / sampler heap), u32 table offset, u32 user
    // SGPRs, u32 base register, u8 first user-data dword, u8 root parameter. Left empty when the
    // table does not fit (the program still loads).
    {
      uint64_t table = 0;
      uint32_t count = 0;
      if (read(p, record + 0x28, table) && read(p, record + 0x38, count) && count <= 1024 && table <= p.size() &&
          p.size() - table >= uint64_t{count} * 20) {
        for (uint32_t k = 0; k < count; ++k) {
          const uint64_t at = table + uint64_t{k} * 20;
          uint32_t type = 0, sgprs = 0;
          RootArrival arrival;
          read(p, at, type);
          read(p, at + 4, arrival.table_offset);
          read(p, at + 8, sgprs);
          read(p, at + 12, arrival.base_register);
          arrival.root = static_cast<uint8_t>(type);
          arrival.user = p[at + 16];
          arrival.slot = p[at + 17];
          arrival.sgprs = static_cast<uint8_t>(sgprs);
          prog.root_layout.push_back(arrival);
        }
      }
    }
    // The resources it uses (console_program.h, UsedResource): record + 0x30 the list, + 0x3c
    // its count (none: 0xDEADBEEF... and 0).
    {
      uint64_t list = 0;
      uint32_t count = 0;
      if (read(p, record + 0x30, list) && read(p, record + 0x3c, count) && count <= 4096 && list <= p.size() &&
          p.size() - list >= uint64_t{count} * 20) {
        for (uint32_t k = 0; k < count; ++k) {
          const uint64_t at = list + uint64_t{k} * 20;
          UsedResource u;
          u.kind = p[at];
          u.root = p[at + 1];
          read(p, at + 4, u.table_offset);
          read(p, at + 8, u.reg);
          read(p, at + 12, u.stride);
          u.regs = p[at + 16];
          u.user = p[at + 17];
          u.slot = p[at + 18];
          prog.used.push_back(u);
        }
      }
    }
    // The descriptors it loads (console_program.h, DescriptorLoad); none: B is 0 or past the end.
    {
      uint32_t b = 0, list = 0, zero = 0, bytes = 0;
      uint64_t magic = 0;
      if (read(p, record + 0x70, b) && b && read(p, b, magic) && magic == kAbsent && read(p, b + 8, list) && read(p, b + 12, zero) &&
          read(p, b + 16, bytes) && list <= p.size() && p.size() - list >= bytes) {
        for (uint32_t k = 0; k + 16 <= bytes; k += 16) {
          DescriptorLoad d;
          const uint64_t at = uint64_t{list} + k;
          uint16_t kind = 0;
          read(p, at, d.code_offset);
          d.type = p[at + 4];
          d.cls = p[at + 5];
          read(p, at + 6, kind);
          d.kind = kind;
          read(p, at + 8, d.reg);
          read(p, at + 12, d.space);
          prog.descriptor_loads.push_back(d);
        }
      }
    }
    prog.wave32 = (prog.flags >> 5) & 1;
    prog.vgprs = regs & 0x3FF;
    prog.sgprs = (regs >> 20) & 0xFF;
    out.programs.push_back(prog);
  }
  return true;
}

}  // namespace

const char* hw_stage_name(HwStage s) {
  static const char* const names[] = {"LS", "HS", "ES", "GS", "VS", "PS", "MS", "CS"};
  return names[static_cast<int>(s)];
}

std::optional<ConsoleShader> read_console_shader(std::span<const uint8_t> part, std::string& error) {
  uint32_t count = 0, entry_size = 0;
  if (!tag(part, kXdatAt, "XDAT") || !read(part, kXdatAt + 4, count) || !read(part, kXdatAt + 8, entry_size)) {
    error = "no XDAT index at +0x18";
    return std::nullopt;
  }
  if (count > kMaxEntries) {
    error = "implausible XDAT entry count";
    return std::nullopt;
  }
  ConsoleShader shader;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t kind = 0, offset = 0, size = 0;
    const size_t at = kXdatAt + 12 + 12 * size_t{i};
    if (!read(part, at, kind) || !read(part, at + 4, offset) || !read(part, at + 8, size)) {
      error = "XDAT index truncated";
      return std::nullopt;
    }
    if (kind != kKindNative) continue;
    if (offset > part.size() || part.size() - offset < size) {
      error = "XDAT entry out of bounds";
      return std::nullopt;
    }
    NativeBlob blob;
    if (!read_blob(part.subspan(offset, size), blob, error)) return std::nullopt;
    shader.blobs.push_back(std::move(blob));
  }
  if (shader.blobs.empty()) {
    error = "no native program blob";
    return std::nullopt;
  }
  return shader;
}

std::optional<ConsoleShader> read_fspx_shader(std::span<const uint8_t> accc, std::span<const uint8_t> rts0, std::string& error) {
  uint32_t version = 0, count = 0, total = 0;
  if (!tag(accc, 0, "FSPX") || !read(accc, 4, version) || !read(accc, 8, count) || !read(accc, 12, total)) {
    error = "ACCC part lacks its FSPX header";
    return std::nullopt;
  }
  if (version != 1 || count > 16) {
    error = "unknown FSPX version " + std::to_string(version);
    return std::nullopt;
  }
  std::span<const uint8_t> regs, code, meta;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t kind = 0, offset = 0, size = 0;
    if (!read(accc, 16 + 16 * uint64_t{i}, kind) || !read(accc, 20 + 16 * uint64_t{i}, offset) || !read(accc, 24 + 16 * uint64_t{i}, size) ||
        offset > accc.size() || accc.size() - offset < size) {
      error = "FSPX entry out of bounds";
      return std::nullopt;
    }
    const auto d = accc.subspan(offset, size);
    if (kind == 0) regs = d;
    if (kind == 6) code = d;
    if (kind == 7) meta = d;
  }
  if (regs.size() < 28 || code.size() < 24 || code.size() % 4 || meta.size() < 24) {
    error = "FSPX lacks its registers, code or resource records";
    return std::nullopt;
  }
  NativeBlob blob;
  blob.payload.assign(code.begin(), code.end());
  NativeProgram prog;
  prog.stage = HwStage::Cs;
  prog.code_size = code.size();
  uint32_t xy = 0, zf = 0, rsrc1 = 0;
  read(regs, 12, xy);
  read(regs, 16, zf);
  read(regs, 20, rsrc1);
  read(regs, 24, prog.cs_rsrc2);
  prog.cs_threads[0] = xy & 0xFFFF;
  prog.cs_threads[1] = xy >> 16;
  prog.cs_threads[2] = zf & 0xFFFF;
  prog.wave32 = (zf >> 20) & 1;
  prog.flags = prog.wave32 ? 1u << 5 : 0;
  prog.vgprs = ((rsrc1 & 63) + 1) * (prog.wave32 ? 8 : 4);
  prog.sgprs = (((rsrc1 >> 6) & 15) + 1) * 8;
  prog.lds_bytes = ((prog.cs_rsrc2 >> 15) & 0x1FF) * 512;  // LDS_SIZE: 128-dword granules
  uint32_t meta_version = 0, info = 0;
  read(meta, 0, meta_version);
  read(meta, 20, info);
  if (meta_version != 0x403) {
    error = "unknown FSPX resource records version " + std::to_string(meta_version);
    return std::nullopt;
  }
  for (uint64_t at = 24; at + 32 <= meta.size(); at += 32) {
    uint32_t t = 0;
    read(meta, at, t);
    const uint64_t r = at + 4;
    if (t == 0x41) {
      UsedResource u;
      u.kind = meta[r];
      u.root = meta[r + 1];
      read(meta, r + 4, u.table_offset);
      read(meta, r + 8, u.reg);
      read(meta, r + 12, u.stride);
      u.regs = meta[r + 16];
      u.user = meta[r + 17];
      u.slot = meta[r + 18];
      prog.used.push_back(u);
    } else if (t == 0x42) {
      DescriptorLoad d;
      read(meta, r, d.code_offset);
      d.type = meta[r + 4];
      d.cls = meta[r + 5];
      read(meta, r + 6, d.kind);
      read(meta, r + 8, d.reg);
      read(meta, r + 12, d.space);
      prog.descriptor_loads.push_back(d);
    } else if (t != 0x43) {
      error = "unknown FSPX resource record " + std::to_string(t);
      return std::nullopt;
    }
  }
  if (prog.used.size() != info >> 16) {
    error = "FSPX resource records: " + std::to_string(prog.used.size()) + " used, the header says " + std::to_string(info >> 16);
    return std::nullopt;
  }
  // Where the root parameters arrive: from the root signature (RTS0 1.1), packed in order from
  // the first user SGPR (header byte 1): a table one SGPR, a root descriptor two, constants their
  // count; a table one entry per used descriptor in it (a range nothing uses: one at its start),
  // as the used records place them (8 dwords a resource, 4 a sampler); static samplers apart.
  uint32_t rs_version = 0, n = 0, params = 0, nsamplers = 0, samplers = 0;
  if (!read(rts0, 0, rs_version) || rs_version != 2 || !read(rts0, 4, n) || !read(rts0, 8, params) || !read(rts0, 12, nsamplers) || !read(rts0, 16, samplers) || n > 64 || nsamplers > 64) {
    error = "RTS0 unreadable (or not version 1.1)";
    return std::nullopt;
  }
  uint32_t user = (info >> 8) & 0x7F;
  for (uint32_t k = 0; k < n; ++k) {
    uint32_t type = 0, at = 0;
    if (!read(rts0, params + 12 * uint64_t{k}, type) || !read(rts0, params + 12 * uint64_t{k} + 8, at)) {
      error = "RTS0 parameter out of bounds";
      return std::nullopt;
    }
    RootArrival a;
    a.user = static_cast<uint8_t>(user);
    a.slot = static_cast<uint8_t>(k);
    if (type == 0) {
      uint32_t ranges = 0, first = 0, place = 0;
      if (!read(rts0, at, ranges) || !read(rts0, uint64_t{at} + 4, first) || ranges > 64) {
        error = "RTS0 table out of bounds";
        return std::nullopt;
      }
      a.root = 3;
      a.sgprs = 1;
      for (uint32_t j = 0; j < ranges; ++j) {
        uint32_t rt = 0, num = 0, base = 0, offset = 0;
        const uint64_t q = uint64_t{first} + 24 * uint64_t{j};
        if (!read(rts0, q, rt) || !read(rts0, q + 4, num) || !read(rts0, q + 8, base) || !read(rts0, q + 20, offset)) {
          error = "RTS0 range out of bounds";
          return std::nullopt;
        }
        if (offset != 0xFFFFFFFFu) place = offset;
        const uint32_t dwords = rt == 3 ? 4 : 8;
        static const uint8_t kClass[] = {0, 3, 2, 1};  // SRV, UAV, CBV, sampler -> UsedResource's
        bool any = false;
        for (const UsedResource& u : prog.used) {
          if (u.root != 3 || u.slot != k || u.kind != kClass[rt & 3] || u.reg < base || (num != 0xFFFFFFFFu && u.reg - base >= num)) continue;
          if (u.table_offset != (place + (u.reg - base)) * dwords) {
            error = "FSPX used descriptor t/u" + std::to_string(u.reg) + " not where the root signature's table puts it";
            return std::nullopt;
          }
          a.table_offset = u.table_offset;
          a.base_register = u.reg;
          prog.root_layout.push_back(a);
          any = true;
        }
        if (!any) {
          a.table_offset = place * dwords;
          a.base_register = base;
          prog.root_layout.push_back(a);
        }
        if (num != 0xFFFFFFFFu) place += num;
      }
    } else if (type == 1) {
      uint32_t reg = 0, values = 0;
      read(rts0, at, reg);
      read(rts0, uint64_t{at} + 8, values);
      a.root = 0;
      a.sgprs = static_cast<uint8_t>(values);
      a.base_register = reg;
      prog.root_layout.push_back(a);
    } else if (type >= 2 && type <= 4) {
      read(rts0, at, a.base_register);
      a.root = 1;
      a.sgprs = 2;
      prog.root_layout.push_back(a);
    } else {
      error = "RTS0 parameter type " + std::to_string(type);
      return std::nullopt;
    }
    user += a.sgprs;
    for (const UsedResource& u : prog.used) {
      if (u.root != 4 && u.slot == k && u.user != a.user) {
        error = "FSPX root parameter " + std::to_string(k) + " arrives in s" + std::to_string(u.user) + ", the packing says s" +
                std::to_string(a.user);
        return std::nullopt;
      }
    }
  }
  if (user != ((prog.cs_rsrc2 >> 1) & 31)) {
    error = "FSPX root parameters take " + std::to_string(user) + " user SGPRs, COMPUTE_PGM_RSRC2 " + std::to_string((prog.cs_rsrc2 >> 1) & 31);
    return std::nullopt;
  }
  for (uint32_t k = 0; k < nsamplers; ++k) {
    RootArrival a;
    a.root = 4;
    if (!read(rts0, samplers + 52 * uint64_t{k} + 40, a.base_register)) {
      error = "RTS0 static sampler out of bounds";
      return std::nullopt;
    }
    prog.root_layout.push_back(a);
  }
  blob.programs.push_back(prog);
  ConsoleShader shader;
  shader.blobs.push_back(std::move(blob));
  return shader;
}

}  // namespace am::shader

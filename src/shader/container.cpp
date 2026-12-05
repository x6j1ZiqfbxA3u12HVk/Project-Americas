#include "shader/container.h"

#include <cstring>

namespace am::shader {
namespace {

uint32_t u32_at(std::span<const uint8_t> b, size_t o) {
  uint32_t v;
  std::memcpy(&v, b.data() + o, 4);
  return v;
}

}  // namespace

const Part* Container::find(std::string_view fourcc) const {
  for (const Part& p : parts) {
    if (p.fourcc == fourcc) return &p;
  }
  return nullptr;
}

std::string fourcc_at(std::span<const uint8_t> data, size_t p) {
  if (p + 4 > data.size()) return {};
  std::string s(reinterpret_cast<const char*>(data.data() + p), 4);
  for (char c : s) {
    if (c < 0x20 || c > 0x7E) return {};
  }
  return s;
}

std::optional<Container> parse_container(std::span<const uint8_t> blob, std::string& error) {
  // "DXBC", 16-byte hash, u32 version (1), u32 total size, u32 part count, u32 offsets[count]
  if (blob.size() < 32 || std::memcmp(blob.data(), "DXBC", 4) != 0) {
    error = "not a DXBC container";
    return std::nullopt;
  }
  Container c;
  c.total_size = u32_at(blob, 24);
  const uint32_t count = u32_at(blob, 28);
  if (c.total_size > blob.size() || count > 64 || 32 + uint64_t{count} * 4 > blob.size()) {
    error = "container header out of range";
    return std::nullopt;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t off = u32_at(blob, 32 + i * 4);
    if (uint64_t{off} + 8 > c.total_size) {
      error = "part " + std::to_string(i) + " out of range";
      return std::nullopt;
    }
    const uint32_t size = u32_at(blob, off + 4);
    if (uint64_t{off} + 8 + size > c.total_size) {
      error = "part " + std::to_string(i) + " runs past the container";
      return std::nullopt;
    }
    Part p;
    p.fourcc = fourcc_at(blob, off);
    if (p.fourcc.empty()) p.fourcc = "????";
    p.offset = off + 8;
    p.data = blob.subspan(off + 8, size);
    c.parts.push_back(std::move(p));
  }
  return c;
}

const char* program_kind_name(uint32_t kind) {
  switch (kind) {
    case 0: return "pixel";
    case 1: return "vertex";
    case 2: return "geometry";
    case 3: return "hull";
    case 4: return "domain";
    case 5: return "compute";
    case 6: return "library";
    case 7: return "ray generation";
    case 8: return "intersection";
    case 9: return "any hit";
    case 10: return "closest hit";
    case 11: return "miss";
    case 12: return "callable";
    case 13: return "mesh";
    case 14: return "amplification";
    default: return "other";
  }
}

std::optional<ProgramHeader> read_program_header(std::span<const uint8_t> part) {
  if (part.size() < 24) return std::nullopt;
  ProgramHeader h;
  h.version = u32_at(part, 0);
  h.size_dwords = u32_at(part, 4);
  h.magic = u32_at(part, 8);
  h.dxil_version = u32_at(part, 12);
  h.payload_offset = u32_at(part, 16);
  h.payload_size = u32_at(part, 20);
  if (std::memcmp(part.data() + 8, "DXIL", 4) != 0) return std::nullopt;
  return h;
}

namespace {
void put32(std::vector<uint8_t>& b, uint32_t v) {
  for (int k = 0; k < 4; ++k) b.push_back(static_cast<uint8_t>(v >> (8 * k)));
}
void set32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
  for (int k = 0; k < 4; ++k) b[at + k] = static_cast<uint8_t>(v >> (8 * k));
}
void align4(std::vector<uint8_t>& b) {
  while (b.size() % 4) b.push_back(0);
}
}  // namespace

std::optional<std::vector<uint8_t>> with_console_options(std::span<const uint8_t> blob, const std::vector<ConsoleOption>& options,
                                                         std::string& error) {
  const auto c = parse_container(blob, error);
  if (!c) return std::nullopt;
  std::vector<std::vector<uint8_t>> parts;
  std::vector<std::string> tags;
  for (const Part& p : c->parts) {
    tags.push_back(p.fourcc);
    std::vector<uint8_t> data(p.data.begin(), p.data.end());
    if (p.fourcc == "DXIL") {
      const auto h = read_program_header(p.data);
      if (!h || uint64_t{h->payload_offset} + 8 + h->payload_size > p.data.size()) {
        error = "DXIL part without its program";
        return std::nullopt;
      }
      // The outer header, "XDAT" and its index (kind 7: the program, kind 10: "xbop", the
      // options), the program (a header of its own and the bitcode), the options.
      const std::span<const uint8_t> bitcode = p.data.subspan(8 + h->payload_offset, h->payload_size);
      std::vector<uint8_t> d(p.data.begin(), p.data.begin() + 24);
      const char xdat[] = {'X', 'D', 'A', 'T'};
      d.insert(d.end(), xdat, xdat + 4);
      put32(d, 2);
      put32(d, 0x24);
      const size_t index = d.size();
      for (int k = 0; k < 6; ++k) put32(d, 0);
      const size_t program = d.size();
      d.insert(d.end(), p.data.begin(), p.data.begin() + 24);
      set32(d, program + 16, 16);  // its bitcode right after it
      d.insert(d.end(), bitcode.begin(), bitcode.end());
      align4(d);
      const size_t program_size = d.size() - program;
      set32(d, program + 4, static_cast<uint32_t>(program_size / 4));
      const size_t opts = d.size();
      const char xbop[] = {'x', 'b', 'o', 'p'};
      d.insert(d.end(), xbop, xbop + 4);
      put32(d, static_cast<uint32_t>(options.size()));
      for (const ConsoleOption& o : options) {
        put32(d, o.key);
        put32(d, static_cast<uint32_t>(o.value.size()));
        d.insert(d.end(), o.value.begin(), o.value.end());
      }
      const size_t opts_size = d.size() - opts;
      align4(d);
      const uint32_t entries[6] = {7, static_cast<uint32_t>(program), static_cast<uint32_t>(program_size),
                                   10, static_cast<uint32_t>(opts), static_cast<uint32_t>(opts_size)};
      for (int k = 0; k < 6; ++k) set32(d, index + 4 * k, entries[k]);
      set32(d, 4, static_cast<uint32_t>(d.size() / 4));
      set32(d, 16, static_cast<uint32_t>(program + 24 - 8));  // the bitcode, from the outer magic
      data = std::move(d);
    }
    parts.push_back(std::move(data));
  }
  // The container: its hash left zero (the console runtime does not check it).
  std::vector<uint8_t> out(blob.begin(), blob.begin() + 32);
  std::memset(out.data() + 4, 0, 16);
  set32(out, 28, static_cast<uint32_t>(parts.size()));
  const size_t offsets = out.size();
  for (size_t k = 0; k < parts.size(); ++k) put32(out, 0);
  for (size_t k = 0; k < parts.size(); ++k) {
    set32(out, offsets + 4 * k, static_cast<uint32_t>(out.size()));
    out.insert(out.end(), tags[k].begin(), tags[k].end());
    put32(out, static_cast<uint32_t>(parts[k].size()));
    out.insert(out.end(), parts[k].begin(), parts[k].end());
  }
  set32(out, 24, static_cast<uint32_t>(out.size()));
  return out;
}

}  // namespace am::shader

#pragma once

// DXBC shader containers: a header, then parts tagged with four-character codes. The game's
// containers have the PC's signature and validation parts (ISG1, OSG1, PSV0...) plus a DXIL part
// whose program header is the PC's, but whose payload is console data ("XDAT...") instead of
// LLVM bitcode.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace am::shader {

struct Part {
  std::string fourcc;
  uint32_t offset = 0;  // of the part's data in the container
  std::span<const uint8_t> data;
};

struct Container {
  uint32_t total_size = 0;
  std::vector<Part> parts;
  const Part* find(std::string_view fourcc) const;
};

std::optional<Container> parse_container(std::span<const uint8_t> blob, std::string& error);

enum class ProgramKind : uint8_t {
  Pixel = 0,
  Vertex = 1,
  Geometry = 2,
  Hull = 3,
  Domain = 4,
  Compute = 5,
  Library = 6,
  Mesh = 13,
  Amplification = 14,
};
const char* program_kind_name(uint32_t kind);

// The header at the start of a DXIL part.
struct ProgramHeader {
  uint32_t version = 0;      // (kind << 16) | (major << 4) | minor
  uint32_t size_dwords = 0;  // the part's size
  uint32_t magic = 0;        // "DXIL"
  uint32_t dxil_version = 0;
  uint32_t payload_offset = 0;  // from the magic
  uint32_t payload_size = 0;
  uint32_t kind() const { return version >> 16; }
  uint32_t major() const { return (version >> 4) & 0xF; }
  uint32_t minor() const { return version & 0xF; }
};

std::optional<ProgramHeader> read_program_header(std::span<const uint8_t> dxil_part);

// The four-character code at `p`, printable characters only ("" otherwise).
std::string fourcc_at(std::span<const uint8_t> data, size_t p);

// A console compiler option, as the GDK's front end records it (the "xbop" entry of the DXIL
// part's XDAT index: kind 10; u32 count, then u32 key, u32 length, the value's bytes). Keys
// seen: 0x273, `__XBOX_ENABLE_WAVE32` ("1"). The console's runtime compiles the bitcode with
// these; the !xbox.compiler.options metadata is only a copy.
struct ConsoleOption {
  uint32_t key = 0;
  std::string value;
};
constexpr uint32_t kOptionWave32 = 0x273;
// `blob` (a PC container) with its DXIL part laid out as the console front end writes it: the
// program under an XDAT index with `options`. For the decompile's round trip only.
std::optional<std::vector<uint8_t>> with_console_options(std::span<const uint8_t> blob, const std::vector<ConsoleOption>& options,
                                                         std::string& error);

}  // namespace am::shader

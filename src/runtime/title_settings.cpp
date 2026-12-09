#include "runtime/title_settings.h"

#include <windows.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "runtime/hle/fidelityfx.h"
#include "runtime/log.h"
#include "runtime/process.h"

namespace am::rt {
namespace {

constexpr uint32_t kApplyRva = 0x1d70c40;
// push r15, r14, r13, r12, rsi, rdi, rbp, rbx: twelve bytes, exactly the jump that replaces them.
constexpr uint8_t kApplyEntry[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr size_t kBlockSize = 0x6f8;

// The upscaler pick, frame_upscaler_pick_mode (+0x7e93f0; ref\larp-main hooks.rs UpscalerMode):
// on a Series S it answers 7, AMD's FidelityFX upscaler (amd_fidelityfx_upscaler_xbox.dll, whose
// 20 programs are its own, not the game's archives'), elsewhere 6, the title's own temporal
// upscaler. FidelityFX runs on AMD's PC build (hle/fidelityfx.cpp) when that is there, and the
// pick is kept. Without it the console build's passes are skipped and the 3D picture is black
// (run 66), so then the title's own: the Series S answer `mov ecx, 7` (less one when the caps lack
// 0x40, which FidelityFX's backend always sets) becomes 6, the rest of the function as it was.
// AMERICAS_TITLE_SETTINGS=upscaler=fidelityfx keeps the pick anyway; upscaler=title patches it
// even with the PC build.
constexpr uint32_t kPickRva = 0x7e9414;
// cmp cl, 1; mov ecx, 7; sbb ecx, 0
constexpr uint8_t kPickSeriesS[] = {0x80, 0xF9, 0x01, 0xB9, 0x07, 0x00, 0x00, 0x00, 0x83, 0xD9, 0x00};
constexpr size_t kPickMode = 4;  // the 7

enum class Kind { Bool, I32 };
struct Field {
  const char* name;
  uint32_t at;  // in the block
  Kind kind;
  int32_t ours;  // the value we put in (the user's choice), unless AMERICAS_TITLE_SETTINGS says otherwise
};
// Offsets of the block as ref\larp-main (crates\larp-game\src\settings.rs) reads the title's code.
// Ray tracing off and nothing else (the user, 2026-12-09: a Series S with ray tracing off, every
// other setting the title's own). The fields are quality levels (0 low ... 3 ultra) or switches;
// the first apply logs the title's own values beside ours. They are the title's ray-tracing
// settings, not all its ray tracing: its lighting (screen probes, irradiance cache), distant and
// laser-light shadows trace rays with no setting of their own (runs 58 and 62).
const Field kFields[] = {
    {"rt_directional_shadows", 0x588, Kind::I32, 0},  // ray-traced sun shadows
    {"rt_local_shadows", 0x58c, Kind::I32, 0},        // ray-traced shadows of local lights
    {"rt_lod_light_shadows", 0x590, Kind::Bool, 0},   // ray-traced shadows of distant lights
    {"rt_dynamic_shadows", 0x591, Kind::Bool, 0},     // ray-traced shadows of moving objects
    {"bvh_quality", 0x4f8, Kind::I32, 0},             // the ray-tracing structures' quality
};
constexpr size_t kFieldCount = sizeof kFields / sizeof kFields[0];

struct Choice {
  bool set = false;
  int32_t value = 0;
};
Choice g_choice[kFieldCount];
bool g_keep_title = false;
bool g_fidelityfx = false;  // the title's own upscaler pick (FidelityFX on a Series S)
bool g_title_upscaler = false;  // upscaler=title: the title's temporal upscaler even with FidelityFX's PC build

using Apply = uint64_t (*)(uint64_t manager, uint8_t* block, uint64_t flag, uint64_t r9);
Apply g_apply = nullptr;  // the title's apply, through its stub
std::atomic<int> g_applies{0};

int32_t read_field(const uint8_t* block, const Field& f) {
  if (f.kind == Kind::Bool) return block[f.at];
  int32_t v = 0;
  std::memcpy(&v, block + f.at, 4);
  return v;
}

void write_field(uint8_t* block, const Field& f, int32_t v) {
  if (f.kind == Kind::Bool) {
    block[f.at] = v ? 1 : 0;
  } else {
    std::memcpy(block + f.at, &v, 4);
  }
}

void read_choices() {
  for (size_t k = 0; k < kFieldCount; ++k) g_choice[k] = {true, kFields[k].ours};
  char text[512] = {};
  if (!GetEnvironmentVariableA("AMERICAS_TITLE_SETTINGS", text, sizeof text)) return;
  const std::string s = text;
  if (s == "title") {
    g_keep_title = true;
    g_fidelityfx = true;
    return;
  }
  for (size_t at = 0; at < s.size();) {
    size_t end = s.find(',', at);
    if (end == std::string::npos) end = s.size();
    const std::string item = s.substr(at, end - at);
    const size_t eq = item.find('=');
    bool known = false;
    if (item == "upscaler=fidelityfx") {
      g_fidelityfx = true;
      known = true;
    } else if (item == "upscaler=title") {
      g_title_upscaler = true;
      known = true;
    } else if (eq != std::string::npos) {
      for (size_t k = 0; k < kFieldCount; ++k) {
        if (item.compare(0, eq, kFields[k].name) == 0) {
          const std::string v = item.substr(eq + 1);
          if (v == "title") g_choice[k] = {};
          else g_choice[k] = {true, static_cast<int32_t>(std::strtol(v.c_str(), nullptr, 10))};
          known = true;
        }
      }
    }
    if (!known) logf("title settings: AMERICAS_TITLE_SETTINGS: %s is not a field we know (left out)", item.c_str());
    at = end + 1;
  }
}

// At the entry of the title's apply: our values into the block it is about to make current.
uint64_t applying(uint64_t manager, uint8_t* block, uint64_t flag, uint64_t r9) {
  const int n = g_applies.fetch_add(1, std::memory_order_relaxed);
  if (block && !g_keep_title) {
    std::string told;
    for (size_t k = 0; k < kFieldCount; ++k) {
      if (!g_choice[k].set) continue;
      const int32_t was = read_field(block, kFields[k]);
      write_field(block, kFields[k], g_choice[k].value);
      if (n < 4) told += std::string(" ") + kFields[k].name + " " + std::to_string(was) + "->" + std::to_string(g_choice[k].value);
    }
    if (n < 4) logf("title settings: apply %d (flag %llu): the title's -> ours:%s", n + 1, static_cast<unsigned long long>(flag), told.c_str());
  } else if (block && n < 4) {
    std::string told;
    for (size_t k = 0; k < kFieldCount; ++k) told += std::string(" ") + kFields[k].name + " " + std::to_string(read_field(block, kFields[k]));
    logf("title settings: apply %d (flag %llu), the title's kept (AMERICAS_TITLE_SETTINGS=title):%s", n + 1,
         static_cast<unsigned long long>(flag), told.c_str());
  }
  // The first block as the title made it, for reading its other fields (logs\title-settings-1.bin;
  // our values are in it already where we set any).
  if (block && n == 0) {
    if (TitleProcess* p = process(); p && !p->logs_dir().empty()) {
      std::ofstream(p->logs_dir() / "title-settings-1.bin", std::ios::binary).write(reinterpret_cast<const char*>(block), kBlockSize);
    }
  }
  return g_apply(manager, block, flag, r9);
}

// The title's own temporal upscaler on a Series S too (kPickRva).
void use_title_upscaler(uint8_t* base, size_t size) {
  uint8_t* at = base + kPickRva;
  if (size < kPickRva + sizeof kPickSeriesS || std::memcmp(at, kPickSeriesS, sizeof kPickSeriesS) != 0) {
    logf("title settings: the upscaler pick is not where build 1.0.2.1 has it; the title picks its upscaler");
    return;
  }
  DWORD old = 0;
  if (!VirtualProtect(at + kPickMode, 1, PAGE_EXECUTE_READWRITE, &old)) return;
  at[kPickMode] = 6;
  VirtualProtect(at + kPickMode, 1, old, &old);
  FlushInstructionCache(GetCurrentProcess(), at + kPickMode, 1);
}

}  // namespace

void install_title_settings(uint8_t* base, size_t size) {
  if (size < kApplyRva + sizeof kApplyEntry) return;  // not this title (the test fixture is small)
  read_choices();
  // FidelityFX on the PC build when it is there (hle/fidelityfx.cpp): the title's pick kept.
  const bool pc_fidelityfx = !g_title_upscaler && hle::fidelityfx_on_pc();
  if (!g_fidelityfx && !pc_fidelityfx) use_title_upscaler(base, size);
  if (pc_fidelityfx) g_fidelityfx = true;
  uint8_t* at = base + kApplyRva;
  if (std::memcmp(at, kApplyEntry, sizeof kApplyEntry) != 0) {
    logf("title settings: the settings apply is not where build 1.0.2.1 has it; the title's settings are kept");
    return;
  }
  // The stub: the twelve bytes, then jmp [rip] to the apply's thirteenth byte.
  auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  if (!stub) return;
  std::memcpy(stub, kApplyEntry, sizeof kApplyEntry);
  const uint8_t far_jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
  std::memcpy(stub + sizeof kApplyEntry, far_jump, sizeof far_jump);
  const uint64_t back = reinterpret_cast<uint64_t>(at + sizeof kApplyEntry);
  std::memcpy(stub + sizeof kApplyEntry + sizeof far_jump, &back, 8);
  DWORD old = 0;
  VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), stub, 64);
  g_apply = reinterpret_cast<Apply>(stub);
  // mov rax, applying; jmp rax (rax is free at a call's entry).
  uint8_t jump[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
  const uint64_t target = reinterpret_cast<uint64_t>(&applying);
  std::memcpy(jump + 2, &target, 8);
  if (!VirtualProtect(at, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) return;
  std::memcpy(at, jump, sizeof jump);
  VirtualProtect(at, sizeof jump, old, &old);
  FlushInstructionCache(GetCurrentProcess(), at, sizeof jump);
  std::string ours;
  for (size_t k = 0; k < kFieldCount; ++k) {
    ours += std::string(" ") + kFields[k].name + "=" + (g_choice[k].set ? std::to_string(g_choice[k].value) : std::string("title's"));
  }
  logf("title settings: %s:%s", g_keep_title ? "the title's kept (AMERICAS_TITLE_SETTINGS=title)" : g_fidelityfx ? (pc_fidelityfx ? "ray tracing off, FidelityFX on its PC build, the rest the title's own" : "ray tracing off, the rest the title's own") : "ray tracing off, the title's own temporal upscaler, the rest the title's own",
       g_keep_title ? "" : ours.c_str());
}

}  // namespace am::rt

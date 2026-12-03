// The shader translator, checked on the host GPU: small console programs (assembled with LLVM's
// AMDGPU assembler; the source is beside each word) are translated, compiled with DXC, run,
// and every register compared with what the ISA says. Skipped without a D3D12 GPU of shader
// model 6.6.

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <random>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dxil_compile.h"
#include "gpu_runner.h"
#include "host/dxc_compile.h"
#include "shader/console_program.h"
#include "shader/container.h"
#include "shader/image_bindings.h"
#include "shader/rdna2.h"
#include "shader/translate.h"
#include "test.h"

namespace {

using namespace am::shader;

struct Result {
  bool ran = false;
  bool structured = false;
  uint32_t nv = 0;
  std::vector<uint32_t> dump, memory, bindings;
  std::vector<std::vector<uint8_t>> textures;
  uint32_t s(int i) const { return dump[i]; }
  bool scc() const { return dump[128] != 0; }
  uint32_t v(int lane, int reg) const { return dump[kDumpLanes / 4 + lane * nv + reg]; }
};

// One wave64 group of 64 threads (rsrc2: 2 user SGPRs, group id x), or as given.
Result run(const std::vector<uint32_t>& code, std::vector<uint32_t> user = {}, std::vector<uint32_t> memory = {},
           uint64_t base = 0, uint32_t rsrc2 = (2u << 1) | (1u << 7), const am::test::ImageSetup* images = nullptr,
           bool wave32 = false) {
  Result r;
  TranslateInput in;
  in.code = code;
  in.stage = HwStage::Cs;
  in.wave32 = wave32;
  in.vgprs = 12;
  in.lds_bytes = 16384;
  in.cs_rsrc2 = rsrc2;
  in.cs_threads[0] = 64;
  // AM_SPLIT=<parts>: the program in parts (split mode, through ours), run round after round.
  char split_text[16] = {};
  const uint32_t split_parts = GetEnvironmentVariableA("AM_SPLIT", split_text, sizeof split_text) ? std::atoi(split_text) : 0;
  const bool ours = am::test::use_ours() || split_parts >= 2;
  in.goto_form = ours;
  in.split_parts = split_parts;
  const Translation t = translate(in, Binding::Test);
  CHECK(t.ok);
  r.structured = t.structured;
  if (t.ok && !t.lanes) std::printf("    kept the wave's masks (not lanes as threads)\n");
  if (!t.ok) {
    std::printf("    not translated: %s\n", t.failure.c_str());
    return r;
  }
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped: %s\n", why.c_str());
    return r;
  }
  const am::host::CompileResult c = ours ? am::test::compile_ours(t.hlsl, t.entry, t.profile) : am::host::compile_hlsl(t.hlsl, t.entry, t.profile);
  CHECK(c.ok);
  if (!c.ok) {
    std::printf("    %s: %s\n", ours ? "ours" : "DXC", c.messages.substr(0, 2000).c_str());
    return r;
  }
  std::vector<uint32_t> args(36, 0);
  for (size_t i = 0; i < user.size() && i < 32; ++i) args[i] = user[i];
  args[32] = static_cast<uint32_t>(base);
  args[33] = static_cast<uint32_t>(base >> 32);
  r.nv = t.vgpr_count;
  am::test::SplitRun split;
  if (!t.parts.empty()) {
    for (const std::string& part : t.parts) {
      const am::host::CompileResult pc = am::test::compile_ours(part, t.entry, t.profile);
      CHECK(pc.ok);
      if (!pc.ok) {
        std::printf("    ours (a part): %s\n", pc.messages.substr(0, 2000).c_str());
        return r;
      }
      split.parts.push_back(pc.dxil);
    }
    split.group_bytes = t.split_group_bytes;
    split.record_bytes = t.split_record_bytes;
    split.flags_bytes = Translation::kSplitFlagsBytes;
    split.threads_per_group = 64;
    std::printf("    split into %zu parts\n", t.parts.size());
  } else if (split_parts >= 2) {
    std::printf("    not split (the whole program runs)\n");
  }
  const am::test::GpuRun g =
      am::test::run_compute(c.dxil, 1, args, memory, kDumpLanes / 4 + 64 * r.nv, images, t.parts.empty() ? nullptr : &split);
  if (!t.parts.empty()) {
    if (g.split_unfinished) std::printf("    %u threads not done after %u rounds\n", g.split_unfinished, split.rounds);
    CHECK(g.split_unfinished == 0);
  }
  if (!g.ran) {
    std::printf("    skipped: %s\n", g.why.c_str());
    return r;
  }
  r.ran = true;
  r.dump = g.dump;
  r.memory = g.memory;
  r.bindings = g.bindings;
  r.textures = g.textures;
  return r;
}

float f(uint32_t u) {
  float x;
  std::memcpy(&x, &u, 4);
  return x;
}

}  // namespace

TEST_CASE(translate_scalar_alu_and_loops) {
  const Result r = run({
      0xBE800385,              // s_mov_b32 s0, 5
      0x80018700,              // s_add_u32 s1, s0, 7
      0xBF068C01,              // s_cmp_eq_u32 s1, 12
      0x850285FF, 0x00012345,  // s_cselect_b32 s2, 0x12345, 5
      0xBE830380,              // s_mov_b32 s3, 0
      0x80038103,              // s_add_u32 s3, s3, 1      (loop)
      0xBF0A8A03,              // s_cmp_lt_u32 s3, 10
      0xBF85FFFD,              // s_cbranch_scc1 -3
      0x8F048403,              // s_lshl_b32 s4, s3, 4
      0xBE8603FF, 0x00080004,  // s_mov_b32 s6, 0x80004
      0x938506FF, 0xABCDEF12,  // s_bfe_u32 s5, 0xabcdef12, s6
      0x810781FF, 0x7FFFFFFF,  // s_add_i32 s7, 0x7fffffff, 1
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(0) == 5 && r.s(1) == 12 && r.s(2) == 0x12345);
  CHECK(r.s(3) == 10);  // the loop ran ten times
  CHECK(r.s(4) == 160);
  CHECK(r.s(5) == 0xF1);  // bits 4..11
  CHECK(r.s(7) == 0x80000000u && r.scc());  // signed overflow sets SCC
}

TEST_CASE(translate_vector_alu_and_exec) {
  const Result r = run({
      0x7D88008A,              // v_cmp_gt_u32 vcc, 10, v0        (lanes 0..9)
      0xBE84246A,              // s_and_saveexec_b64 s[4:5], vcc
      0x7E0402AA,              // v_mov_b32 v2, 42                (lanes 0..9 only)
      0xBEFE0404,              // s_mov_b64 exec, s[4:5]
      0x4A060100,              // v_add_nc_u32 v3, v0, v0
      0xD5010004, 0x01A91287,  // v_cndmask_b32_e64 v4, 7, 9, vcc
      0x7E0A0D00,              // v_cvt_f32_u32 v5, v0
      0x0E0C0E80,              // v_mul_legacy_f32 v6, 0, v7     (v7 = 0 here)
      0x100E0AF0,              // v_mul_f32 v7, 0.5, v5
      0xD54B0008, 0x8415E905,  // v_fma_f32 v8, v5, 2.0, -v5
      0xD7650009, 0x020100C1,  // v_mbcnt_lo_u32_b32 v9, -1, 0
      0xD7660009, 0x020212C1,  // v_mbcnt_hi_u32_b32 v9, -1, v9
      0x7E0C0503,              // v_readfirstlane_b32 s6, v3
      0xD548000A, 0x02090300,  // v_bfe_u32 v10, v0, 1, 2
      0xD4D1007E, 0x02012900,  // v_cmpx_lt_u32_e64 v0, 20         (exec: lanes 0..19)
      0x7E160281,              // v_mov_b32 v11, 1
      0xBEFE0404,              // s_mov_b64 exec, s[4:5]
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(106) == 0x3FF && r.s(107) == 0);  // VCC
  CHECK(r.s(4) == 0xFFFFFFFFu && r.s(5) == 0xFFFFFFFFu && r.s(126) == 0xFFFFFFFFu && r.s(127) == 0xFFFFFFFFu);
  CHECK(r.s(6) == 0);
  bool lanes_ok = true;
  for (int l = 0; l < 64; ++l) {
    lanes_ok = lanes_ok && r.v(l, 0) == static_cast<uint32_t>(l);
    lanes_ok = lanes_ok && r.v(l, 2) == (l < 10 ? 42u : 0u);
    lanes_ok = lanes_ok && r.v(l, 3) == static_cast<uint32_t>(2 * l);
    lanes_ok = lanes_ok && r.v(l, 4) == (l < 10 ? 9u : 7u);
    lanes_ok = lanes_ok && f(r.v(l, 5)) == static_cast<float>(l);
    lanes_ok = lanes_ok && r.v(l, 6) == 0;
    lanes_ok = lanes_ok && f(r.v(l, 7)) == l * 0.5f;
    lanes_ok = lanes_ok && f(r.v(l, 8)) == static_cast<float>(l);
    lanes_ok = lanes_ok && r.v(l, 9) == static_cast<uint32_t>(l);
    lanes_ok = lanes_ok && r.v(l, 10) == ((static_cast<uint32_t>(l) >> 1) & 3);
    lanes_ok = lanes_ok && r.v(l, 11) == (l < 20 ? 1u : 0u);
    if (!lanes_ok) {
      std::printf("    lane %d differs: v2 %u v3 %u v4 %u v6 %08x v9 %u v10 %u v11 %u\n", l, r.v(l, 2), r.v(l, 3),
                  r.v(l, 4), r.v(l, 6), r.v(l, 9), r.v(l, 10), r.v(l, 11));
      break;
    }
  }
  CHECK(lanes_ok);
}

// The game's video pass (pixel program 5e9d...): sRGB encoding with EXEC as the branch, its own
// words. v_cmpx keeps the lanes above 0.0031308 for 1.055 x^(1/2.4) - 0.055; s_andn2 turns to
// the others for 12.92 x; EXEC comes back from s[0:1]. Here x = lane / 64.
TEST_CASE(translate_video_srgb_with_exec_branches) {
  const Result r = run({
      0x7E040D00,              // v_cvt_f32_u32 v2, v0
      0x100404FF, 0x3C800000,  // v_mul_f32 v2, 1/64, v2
      0xBE80047E,              // s_mov_b64 s[0:1], exec
      0x7C2204FF, 0x3B4D2E1C,  // v_cmpx_lt_f32 0.0031308, v2
      0x7E044F02,              // v_log_f32 v2, v2
      0xBE8203FF, 0x3F870A3D,  // s_mov_b32 s2, 1.055
      0x0E0404FF, 0x3ED55555,  // v_mul_legacy_f32 v2, 1/2.4, v2
      0x7E044B02,              // v_exp_f32 v2, v2
      0xD54B0002, 0x03FC0502, 0xBD6147AE,  // v_fma_f32 v2, v2, s2, -0.055
      0x8AFE7E00,              // s_andn2_b64 exec, s[0:1], exec
      0x0E0404FF, 0x414EB852,  // v_mul_legacy_f32 v2, 12.92, v2
      0xBEFE0400,              // s_mov_b64 exec, s[0:1]
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  for (int l = 0; l < 64 && ok; ++l) {
    const float x = static_cast<float>(l) / 64.0f;
    const float want = x > 0.0031308f ? 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f : 12.92f * x;
    const float got = f(r.v(l, 2));
    if (std::fabs(got - want) > 1e-3f) {
      std::printf("    lane %d: x %f, got %f, want %f\n", l, x, got, want);
      ok = false;
    }
  }
  CHECK(ok);
  CHECK(r.s(126) == 0xFFFFFFFFu && r.s(127) == 0xFFFFFFFFu);  // EXEC restored
}

TEST_CASE(translate_scalar_vector_and_buffer_memory) {
  // Memory at a 64-bit GPU address: a value, a V# for the buffer at +0x100, the buffer itself.
  const uint64_t base = 0x123400000ull;
  std::vector<uint32_t> memory(1024, 0);
  memory[0] = 1000;
  const uint64_t buf = base + 0x100;
  memory[2] = static_cast<uint32_t>(buf);
  memory[3] = static_cast<uint32_t>(buf >> 32) & 0xFFFF;  // stride 0
  memory[4] = 256;                                         // bytes
  memory[5] = 0;
  for (int i = 0; i < 64; ++i) memory[0x40 + i] = 0x5000 + i;
  const Result r = run(
      {
          0xF4040080, 0xFA000000,  // s_load_dwordx2 s[2:3], s[0:1], 0x0
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x34020082,              // v_lshlrev_b32 v1, 2, v0
          0x4A040002,              // v_add_nc_u32 v2, s2, v0
          0xDC708400, 0x00000201,  // global_store_dword v1, v2, s[0:1] offset:1024
          0xF4080200, 0xFA000008,  // s_load_dwordx4 s[8:11], s[0:1], 0x8
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0xE0301000, 0x80020301,  // buffer_load_dword v3, v1, s[8:11], 0 offen
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  CHECK(r.s(2) == 1000 && r.s(8) == static_cast<uint32_t>(buf) && r.s(10) == 256);
  bool ok = true;
  for (int l = 0; l < 64; ++l) {
    ok = ok && r.memory[256 + l] == 1000u + l;    // the global store
    ok = ok && r.v(l, 3) == 0x5000u + l;         // the buffer load
  }
  CHECK(ok);
}

namespace {
// The half-precision bits of a small whole number (exact below 2048).
uint32_t half_of(uint32_t n) {
  if (n == 0) return 0;
  uint32_t e = 0;
  while ((n >> (e + 1)) != 0) ++e;
  return (e + 15) << 10 | ((n << (10 - e)) & 0x3FF);
}
bool close_to(uint32_t got, float want) { return std::fabs(f(got) - want) <= 1e-6f; }
}  // namespace

TEST_CASE(translate_typed_buffers) {
  // V#s (raw, 4 KiB each): A and B over 8_8_8_8_UNORM elements at +0x400 (B swizzles to Z, Y, X, 1);
  // C at +0x800 for the typed loads, which give their own formats; D at +0x1400 for byte stores;
  // E at +0x1800 over 16_16_16_16_FLOAT.
  const uint64_t base = 0x200000000ull;
  std::vector<uint32_t> memory(2048, 0);
  const auto vsharp = [&](int at, uint32_t offset, uint32_t w3) {
    const uint64_t a = base + offset;
    memory[at] = static_cast<uint32_t>(a);
    memory[at + 1] = static_cast<uint32_t>(a >> 32) & 0xFFFF;
    memory[at + 2] = 0x1000;
    memory[at + 3] = w3;
  };
  const uint32_t identity = 4 | 5 << 3 | 6 << 6 | 7 << 9;
  vsharp(0, 0x400, identity | 56u << 12);
  vsharp(4, 0x400, (6 | 5 << 3 | 4 << 6 | 1 << 9) | 56u << 12);
  vsharp(8, 0x800, identity);
  vsharp(12, 0x1400, identity);
  vsharp(16, 0x1800, identity | 71u << 12);
  for (uint32_t l = 0; l < 64; ++l) {
    memory[0x100 + l] = l | (2 * l) << 8 | 255u << 16;                     // 8_8_8_8 (l, 2l, 255, 0)
    memory[0x200 + l] = half_of(l) | 0xB800u << 16;                        // 16_16_FLOAT (l, -0.5)
    memory[0x300 + l] = (16 * l) | 1023u << 10 | 3u << 30;                  // 2_10_10_10 (16l, max, 0, max)
    memory[0x400 + l] = 0x3C0 | 0x400u << 11 | 0x1C0u << 22;               // 10_11_11_FLOAT (1, 2, 0.5)
  }
  const Result r = run(
      {
          0xF4080100, 0xFA000000,  // s_load_dwordx4 s[4:7], s[0:1], 0x0
          0xF4080200, 0xFA000010,  // s_load_dwordx4 s[8:11], s[0:1], 0x10
          0xF4080300, 0xFA000020,  // s_load_dwordx4 s[12:15], s[0:1], 0x20
          0xF4080400, 0xFA000030,  // s_load_dwordx4 s[16:19], s[0:1], 0x30
          0xF4080500, 0xFA000040,  // s_load_dwordx4 s[20:23], s[0:1], 0x40
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x34020082,              // v_lshlrev_b32 v1, 2, v0
          0x34040083,              // v_lshlrev_b32 v2, 3, v0
          0xE00C1000, 0x80010401,  // buffer_load_format_xyzw v[4:7], v1, s[4:7], 0 offen
          0xE00C1000, 0x80020801,  // buffer_load_format_xyzw v[8:11], v1, s[8:11], 0 offen
          0xE8E91000, 0x80030C01,  // tbuffer_load_format_xy v[12:13], v1, s[12:15], 0 format:[BUF_FMT_16_16_FLOAT] offen
          0xE9931400, 0x80030E01,  // tbuffer_load_format_xyzw v[14:17], v1, s[12:15], 0 format:[BUF_FMT_2_10_10_10_UNORM] offen offset:1024
          0xE9221800, 0x80031201,  // tbuffer_load_format_xyz v[18:20], v1, s[12:15], 0 format:[BUF_FMT_10_11_11_FLOAT] offen offset:2048
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0x7E2A0D00,              // v_cvt_f32_u32 v21, v0
          0x102A2AFF, 0x3B808081,  // v_mul_f32 v21, 0x3b808081, v21        (l / 255)
          0xE80C1000, 0x80041500,  // tbuffer_store_format_x v21, v0, s[16:19], 0 format:[BUF_FMT_8_UNORM] offen
          0x7E300D00,              // v_cvt_f32_u32 v24, v0
          0x7E3202F2,              // v_mov_b32 v25, 1.0
          0x7E3402F5,              // v_mov_b32 v26, -2.0
          0x7E3602F0,              // v_mov_b32 v27, 0.5
          0xE01C1000, 0x80051802,  // buffer_store_format_xyzw v[24:27], v2, s[20:23], 0 offen
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    const float u = l / 255.0f, u2 = 2 * l / 255.0f;
    ok = close_to(r.v(l, 4), u) && close_to(r.v(l, 5), u2) && f(r.v(l, 6)) == 1.0f && r.v(l, 7) == 0;
    ok = ok && f(r.v(l, 8)) == 1.0f && close_to(r.v(l, 9), u2) && close_to(r.v(l, 10), u) && f(r.v(l, 11)) == 1.0f;
    ok = ok && f(r.v(l, 12)) == static_cast<float>(l) && f(r.v(l, 13)) == -0.5f;
    ok = ok && close_to(r.v(l, 14), 16 * l / 1023.0f) && f(r.v(l, 15)) == 1.0f && r.v(l, 16) == 0 && f(r.v(l, 17)) == 1.0f;
    ok = ok && f(r.v(l, 18)) == 1.0f && f(r.v(l, 19)) == 2.0f && f(r.v(l, 20)) == 0.5f;
    ok = ok && ((r.memory[0x500 + l / 4] >> (8 * (l % 4))) & 0xFF) == l;  // bytes from neighbouring lanes
    ok = ok && r.memory[0x600 + 2 * l] == (half_of(l) | 0x3C00u << 16) && r.memory[0x601 + 2 * l] == (0xC000u | 0x3800u << 16);
    if (!ok) {
      std::printf("    lane %u differs: v4..7 %08x %08x %08x %08x  v8..11 %08x %08x %08x %08x  v12,13 %08x %08x\n", l,
                  r.v(l, 4), r.v(l, 5), r.v(l, 6), r.v(l, 7), r.v(l, 8), r.v(l, 9), r.v(l, 10), r.v(l, 11), r.v(l, 12), r.v(l, 13));
      std::printf("      v14..17 %08x %08x %08x %08x  v18..20 %08x %08x %08x  byte %08x  e %08x %08x\n", r.v(l, 14),
                  r.v(l, 15), r.v(l, 16), r.v(l, 17), r.v(l, 18), r.v(l, 19), r.v(l, 20), r.memory[0x500 + l / 4],
                  r.memory[0x600 + 2 * l], r.memory[0x601 + 2 * l]);
    }
  }
  CHECK(ok);
}

// Typed loads of formats whose channels are all 32 bits wide (am_fmt_load's fast path): A over
// 32_32_32_32_FLOAT (format 77) at +0x400, read swizzled W, Z, Y, X, its records ending after 32
// elements (lanes 32-63 read zeros); B over 32_FLOAT (format 22, the parser loop's) at +0x800,
// read as xyzw: Y and Z 0, W 1.0.
TEST_CASE(translate_typed_buffers_32_bit) {
  const uint64_t base = 0x200000000ull;
  std::vector<uint32_t> memory(2048, 0);
  const auto vsharp = [&](int at, uint32_t offset, uint32_t records, uint32_t w3) {
    const uint64_t a = base + offset;
    memory[at] = static_cast<uint32_t>(a);
    memory[at + 1] = static_cast<uint32_t>(a >> 32) & 0xFFFF;
    memory[at + 2] = records;
    memory[at + 3] = w3;
  };
  vsharp(0, 0x400, 32 * 16, (7 | 6 << 3 | 5 << 6 | 4 << 9) | 77u << 12);
  vsharp(4, 0x800, 0x1000, (4 | 5 << 3 | 6 << 6 | 7 << 9) | 22u << 12);
  for (uint32_t l = 0; l < 64; ++l) {
    for (uint32_t k = 0; k < 4; ++k) memory[0x100 + 4 * l + k] = std::bit_cast<uint32_t>(static_cast<float>(10 * l + k));
    memory[0x200 + l] = std::bit_cast<uint32_t>(0.25f * static_cast<float>(l));
  }
  const Result r = run(
      {
          0xF4080100, 0xFA000000,  // s_load_dwordx4 s[4:7], s[0:1], 0x0
          0xF4080200, 0xFA000010,  // s_load_dwordx4 s[8:11], s[0:1], 0x10
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x34020082,              // v_lshlrev_b32 v1, 2, v0
          0x34040084,              // v_lshlrev_b32 v2, 4, v0
          0xE00C1000, 0x80010402,  // buffer_load_format_xyzw v[4:7], v2, s[4:7], 0 offen
          0xE00C1000, 0x80020801,  // buffer_load_format_xyzw v[8:11], v1, s[8:11], 0 offen
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    const float e = l < 32 ? static_cast<float>(10 * l) : 0.0f;
    const bool in = l < 32;
    ok = f(r.v(l, 4)) == (in ? e + 3 : 0.0f) && f(r.v(l, 5)) == (in ? e + 2 : 0.0f) && f(r.v(l, 6)) == (in ? e + 1 : 0.0f) &&
         f(r.v(l, 7)) == e;
    ok = ok && f(r.v(l, 8)) == 0.25f * static_cast<float>(l) && r.v(l, 9) == 0 && r.v(l, 10) == 0 && f(r.v(l, 11)) == 1.0f;
    if (!ok) {
      std::printf("    lane %u differs: v4..7 %08x %08x %08x %08x  v8..11 %08x %08x %08x %08x\n", l, r.v(l, 4), r.v(l, 5), r.v(l, 6),
                  r.v(l, 7), r.v(l, 8), r.v(l, 9), r.v(l, 10), r.v(l, 11));
    }
  }
  CHECK(ok);
}

TEST_CASE(translate_lane_ops_sdwa_dpp_and_mixed_precision) {
  const Result r = run({
      0x7E0402FA, 0xFF091100,  // v_mov_b32_dpp v2, v0 row_shr:1 bound_ctrl:1
      0x4A0600FA, 0xFF001B00,  // v_add_nc_u32_dpp v3, v0, v0 quad_perm:[3,2,1,0]
      0x7E0802E9, 0x05397700,  // v_mov_b32_dpp v4, v0 dpp8:[7,6,5,4,3,2,1,0]
      0x7E0A02FF, 0x00000063,  // v_mov_b32 v5, 99
      0x7E0A02FA, 0xFF011300,  // v_mov_b32_dpp v5, v0 row_shr:3          (no bound_ctrl: row edges keep 99)
      0x7E0C0287,              // v_mov_b32 v6, 7
      0x7E0C02FA, 0x5F016100,  // v_mov_b32_dpp v6, v0 row_xmask:1 row_mask:0x5
      0x7E1002FF, 0x80C1D2E3,  // v_mov_b32 v8, 0x80c1d2e3
      0x4A0E00F9, 0x06010508,  // v_add_nc_u32_sdwa v7, v8, v0 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:BYTE_1
      0x7E1202FF, 0x12345678,  // v_mov_b32 v9, 0x12345678
      0x7E1202F9, 0x00031008,  // v_mov_b32_sdwa v9, v8 dst_sel:BYTE_0 dst_unused:UNUSED_PRESERVE src0_sel:BYTE_3
      0x7E1402F9, 0x000A0608,  // v_mov_b32_sdwa v10, sext(v8) src0_sel:BYTE_2
      0x7E160285,              // v_mov_b32 v11, 5
      0x7D8816F9, 0x06009400,  // v_cmp_gt_u32_sdwa s[20:21], v0, v11 src0_sel:BYTE_0
      0xBE9603FF, 0x89ABCDEF,  // s_mov_b32 s22, 0x89abcdef
      0xBE9703FF, 0x01234567,  // s_mov_b32 s23, 0x1234567
      0xD778000C, 0x005C2D00,  // v_permlanex16_b32 v12, v0, s22, s23      (the other row, mirrored)
      0xD54E000D, 0x02221308,  // v_alignbit_b32 v13, v8, v9, 8
      0x7E1C02F2,              // v_mov_b32 v14, 1.0
      0x7E1E02F5,              // v_mov_b32 v15, -2.0
      0x7E2002F0,              // v_mov_b32 v16, 0.5
      0xD5440011, 0x04421F0E,  // v_cubeid_f32 v17, v14, v15, v16
      0xD5450012, 0x04421F0E,  // v_cubesc_f32 v18, v14, v15, v16
      0xD5460013, 0x04421F0E,  // v_cubetc_f32 v19, v14, v15, v16
      0xD5470014, 0x04421F0E,  // v_cubema_f32 v20, v14, v15, v16
      0x7E2A02FF, 0x40004200,  // v_mov_b32 v21, 0x40004200                (halves 2.0 : 3.0)
      0xCC200816, 0x1C3A2B15,  // v_fma_mix_f32 v22, v21, v21, v14 op_sel:[1,0,0] op_sel_hi:[1,1,0]
      0xCC210015, 0x04421F0E,  // v_fma_mixlo_f16 v21, v14, v15, v16
      0xBE980480,              // s_mov_b64 s[24:25], 0
      0xBE981EA8,              // s_bitset1_b64 s[24:25], 40
      0xBE9B1418,              // s_ff1_i32_b64 s27, s[24:25]
      0xBE9C1018,              // s_bcnt1_i32_b64 s28, s[24:25]
      0xBE9D1519,              // s_flbit_i32_b32 s29, s25
      0xBE9E03C1,              // s_mov_b32 s30, -1
      0xBE9E1B83,              // s_bitset0_b32 s30, 3
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(20) == 0xFFFFFFC0u && r.s(21) == 0xFFFFFFFFu);  // lanes above 5
  CHECK(r.s(24) == 0 && r.s(25) == 0x100 && r.s(27) == 40 && r.s(28) == 1 && r.s(29) == 23 && r.s(30) == 0xFFFFFFF7u);
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    const uint32_t i = l & 15, row = l >> 4;
    const uint32_t want[] = {
        i >= 1 ? l - 1 : 0u,                                   // v2
        ((l & ~3u) | (3 - (l & 3))) + l,                       // v3
        (l & ~7u) | (7 - (l & 7)),                             // v4
        i >= 3 ? l - 3 : 99u,                                  // v5
        row == 0 || row == 2 ? l ^ 1 : 7u,                     // v6
        ((0xD2 + l) & 0xFFFF) << 16,                           // v7
        0x80C1D2E3u, 0x12345680u, 0xFFFFFFC1u, 5u,             // v8..v11
        ((l & ~15u) ^ 16u) | (15 - i),                         // v12
        0xE3123456u,                                           // v13
    };
    for (uint32_t k = 0; k < 12; ++k) {
      if (r.v(l, 2 + k) != want[k]) {
        std::printf("    lane %u: v%u is %08x, not %08x\n", l, 2 + k, r.v(l, 2 + k), want[k]);
        ok = false;
      }
    }
    ok = ok && f(r.v(l, 17)) == 3.0f && f(r.v(l, 18)) == 1.0f && f(r.v(l, 19)) == -0.5f && f(r.v(l, 20)) == -4.0f;
    ok = ok && f(r.v(l, 22)) == 7.0f && r.v(l, 21) == 0x4000BE00u;
    if (!ok) {
      std::printf("    lane %u: cube %08x %08x %08x %08x  mix %08x %08x\n", l, r.v(l, 17), r.v(l, 18), r.v(l, 19), r.v(l, 20),
                  r.v(l, 22), r.v(l, 21));
    }
  }
  CHECK(ok);
}

TEST_CASE(translate_buffer_and_global_atomics) {
  const uint64_t base = 0x300000000ull;
  std::vector<uint32_t> memory(64, 0);
  memory[1] = 1000;
  memory[4] = 0x80000000u;
  memory[0x10] = static_cast<uint32_t>(base);  // a V# over the first 64 bytes
  memory[0x11] = static_cast<uint32_t>(base >> 32);
  memory[0x12] = 64;
  const Result r = run(
      {
          0xF4080200, 0xFA000040,  // s_load_dwordx4 s[8:11], s[0:1], 0x40
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x7E020281,              // v_mov_b32 v1, 1
          0xE0C84000, 0x80020100,  // buffer_atomic_add v1, off, s[8:11], 0 glc
          0x7E040300,              // v_mov_b32 v2, v0
          0xE0D80004, 0x80020200,  // buffer_atomic_umin v2, off, s[8:11], 0 offset:4
          0x4A060081,              // v_add_nc_u32 v3, 1, v0
          0x7E080280,              // v_mov_b32 v4, 0
          0xE0C44008, 0x80020300,  // buffer_atomic_cmpswap v[3:4], off, s[8:11], 0 offset:8 glc
          0xD51A0005, 0x02010300,  // v_lshlrev_b32 v5, v0, 1
          0x7E0C0280,              // v_mov_b32 v6, 0
          0xDCE8800C, 0x00000506,  // global_atomic_or v6, v5, s[0:1] offset:12
          0x4E0E00A0,              // v_subrev_nc_u32 v7, 32, v0
          0xDCDC8010, 0x00000706,  // global_atomic_smax v6, v7, s[0:1] offset:16
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  CHECK(r.memory[0] == 64 && r.memory[1] == 0 && r.memory[3] == 0xFFFFFFFFu && r.memory[4] == 31);
  uint64_t seen = 0;
  int winners = 0;
  bool others_ok = true;
  for (uint32_t l = 0; l < 64; ++l) {
    if (r.v(l, 1) < 64) seen |= 1ull << r.v(l, 1);  // every value before an add, once
    if (r.v(l, 3) == 0) ++winners;
    else others_ok = others_ok && r.v(l, 3) == r.memory[2];
  }
  CHECK(seen == ~0ull);
  CHECK(winners == 1 && others_ok && r.memory[2] >= 1 && r.memory[2] <= 64);
}

namespace {
// A test's T# or S#: words that only have to be distinct (the host's table maps them).
void descriptor(std::vector<uint32_t>& memory, size_t at, uint32_t id, int words, uint32_t* out) {
  for (int k = 0; k < words; ++k) out[k] = memory[at + k] = 0xA0000000u | id << 8 | k;
}
// D3D's cube rules (the PC side's own): the face and the face coordinates of a direction.
void cube_face(float x, float y, float z, int& face, float& u, float& v) {
  const float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
  float sc, tc, ma;
  if (ax >= ay && ax >= az) {
    face = x > 0 ? 0 : 1;
    sc = x > 0 ? -z : z;
    tc = -y;
    ma = ax;
  } else if (ay >= az) {
    face = y > 0 ? 2 : 3;
    sc = x;
    tc = y > 0 ? z : -z;
    ma = ay;
  } else {
    face = z > 0 ? 4 : 5;
    sc = z > 0 ? x : -x;
    tc = -y;
    ma = az;
  }
  u = (sc / ma + 1) / 2;
  v = (tc / ma + 1) / 2;
}
std::vector<uint8_t> bytes_of(const std::vector<uint32_t>& v) {
  std::vector<uint8_t> d(v.size() * 4);
  std::memcpy(d.data(), v.data(), d.size());
  return d;
}
template <typename F>
std::vector<uint8_t> texels(uint32_t w, uint32_t h, F texel) {
  std::vector<uint32_t> d(w * h);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) d[y * w + x] = texel(x, y);
  return bytes_of(d);
}
uint32_t bits(float x) {
  uint32_t u;
  std::memcpy(&u, &x, 4);
  return u;
}
}  // namespace

TEST_CASE(translate_images) {
  using am::test::TextureSpec;
  namespace sh = am::shader;
  const uint64_t base = 0x400000000ull;
  std::vector<uint32_t> memory(512, 0);
  std::vector<sh::ImageBinding> ib(6);
  std::vector<sh::SamplerBinding> sb(2);
  uint32_t missing[8];
  // T#s at 0x00 .. 0x80 and 0xE0, S#s at 0xA0 and 0xB0, a T# the table lacks at 0xC0.
  const size_t at[] = {0x00 / 4, 0x20 / 4, 0x40 / 4, 0x60 / 4, 0x80 / 4, 0xE0 / 4};
  for (uint32_t i = 0; i < 6; ++i) {
    descriptor(memory, at[i], i, 8, ib[i].words);
    ib[i].srv = 3 * i;
    ib[i].alt = 3 * i + 1;
    ib[i].uav = 3 * i + 2;
  }
  descriptor(memory, 0xA0 / 4, 0x10, 4, sb[0].words);
  descriptor(memory, 0xB0 / 4, 0x11, 4, sb[1].words);
  descriptor(memory, 0xC0 / 4, 0x20, 8, missing);
  sb[0].index = 0;
  sb[1].index = 1;
  sb[1].flags = sh::kSamplerCompare;
  ib[1].flags = sh::kImageUint | sh::kImageHasUav | sh::kImageLoadUav;
  ib[4].flags = sh::kImageUint | sh::kImageArray;
  ib[5].flags = sh::kImageUint | sh::kImageHasUav | sh::kImageLoadUav;
  // Per-lane directions for the cube, off the face centres.
  for (uint32_t l = 0; l < 64; ++l) {
    const float a = (l / 6) % 2 ? 0.4f : -0.4f, b = (l / 12) % 2 ? 0.3f : -0.3f;
    float d[3];
    switch (l % 6) {
      case 0: d[0] = 1; d[1] = a; d[2] = b; break;
      case 1: d[0] = -1; d[1] = a; d[2] = b; break;
      case 2: d[0] = a; d[1] = 1; d[2] = b; break;
      case 3: d[0] = a; d[1] = -1; d[2] = b; break;
      case 4: d[0] = a; d[1] = b; d[2] = 1; break;
      default: d[0] = a; d[1] = b; d[2] = -1; break;
    }
    std::memcpy(&memory[0x400 / 4 + 3 * l], d, 12);
  }

  am::test::ImageSetup setup;
  TextureSpec t0;  // 4x4 RGBA8: (16 x, 16 y, 7, 255)
  t0.width = t0.height = 4;
  t0.data = {texels(4, 4, [](uint32_t x, uint32_t y) { return (16 * x) | (16 * y) << 8 | 7u << 16 | 255u << 24; })};
  TextureSpec t1;  // 8x8 R32_UINT, written
  t1.format = DXGI_FORMAT_R32_UINT;
  t1.width = t1.height = 8;
  t1.uav = true;
  TextureSpec t2;  // 2x2 R32_FLOAT with two levels: 1.0, then 5.0
  t2.format = DXGI_FORMAT_R32_FLOAT;
  t2.width = t2.height = 2;
  t2.mips = 2;
  t2.data = {bytes_of({bits(1.0f), bits(1.0f), bits(1.0f), bits(1.0f)}), bytes_of({bits(5.0f)})};
  TextureSpec t3;  // a cube of 2x2 faces: (40 face, 50 + 100 i, 50 + 100 j, 255)
  t3.kind = TextureSpec::Cube;
  t3.width = t3.height = 2;
  t3.depth_or_layers = 6;
  for (uint32_t face = 0; face < 6; ++face) {
    t3.data.push_back(texels(2, 2, [face](uint32_t i, uint32_t j) { return (40 * face) | (50 + 100 * i) << 8 | (50 + 100 * j) << 16 | 255u << 24; }));
  }
  TextureSpec t4;  // 2x2x3 R32_UINT array: 1000 layer + 10 y + x + 1
  t4.format = DXGI_FORMAT_R32_UINT;
  t4.width = t4.height = 2;
  t4.depth_or_layers = 3;
  t4.array = true;
  for (uint32_t z = 0; z < 3; ++z) t4.data.push_back(bytes_of({1000 * z + 1, 1000 * z + 2, 1000 * z + 11, 1000 * z + 12}));
  TextureSpec t5;  // 1x1 R32_UINT for atomics
  t5.format = DXGI_FORMAT_R32_UINT;
  t5.uav = true;
  setup.textures = {t0, t1, t2, t3, t4, t5};
  D3D12_SAMPLER_DESC point{};
  point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  point.MaxAnisotropy = 1;
  point.MaxLOD = D3D12_FLOAT32_MAX;
  D3D12_SAMPLER_DESC cmp = point;
  cmp.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
  cmp.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
  setup.samplers = {point, cmp};
  setup.bindings = sh::build_bindings(ib, sb, 8);
  CHECK(!setup.bindings.empty());

  const Result r = run(
      {
          0xF40C0200, 0xFA000000,              // s_load_dwordx8 s[8:15], s[0:1], 0x0     T0
          0xF40C0400, 0xFA000020,              // s_load_dwordx8 s[16:23], s[0:1], 0x20   T1
          0xF40C0600, 0xFA000040,              // s_load_dwordx8 s[24:31], s[0:1], 0x40   T2
          0xF40C0800, 0xFA000060,              // s_load_dwordx8 s[32:39], s[0:1], 0x60   T3 (cube)
          0xF40C0A00, 0xFA000080,              // s_load_dwordx8 s[40:47], s[0:1], 0x80   T4 (array)
          0xF4080C00, 0xFA0000A0,              // s_load_dwordx4 s[48:51], s[0:1], 0xa0   S0 (point)
          0xF4080D00, 0xFA0000B0,              // s_load_dwordx4 s[52:55], s[0:1], 0xb0   S1 (compare)
          0xF40C0E00, 0xFA0000C0,              // s_load_dwordx8 s[56:63], s[0:1], 0xc0   not in the table
          0xF40C1000, 0xFA0000E0,              // s_load_dwordx8 s[64:71], s[0:1], 0xe0   T5 (atomics)
          0xBF8CC07F,                          // s_waitcnt lgkmcnt(0)
          0x36020087,                          // v_and_b32 v1, 7, v0                   x
          0x2C040083,                          // v_lshrrev_b32 v2, 3, v0               y
          0x36060283,                          // v_and_b32 v3, 3, v1
          0x36080483,                          // v_and_b32 v4, 3, v2
          0xF0001F08, 0x00020503,              // image_load v[5:8], v[3:4], s[8:15] dmask:0xf dim:2D unorm
          0x16120083,                          // v_mul_u32_u24 v9, 3, v0
          0xF0201108, 0x00040901,              // image_store v9, v[1:2], s[16:23] dmask:0x1 dim:2D unorm
          0xF0001108, 0x00040A01,              // image_load v10, v[1:2], s[16:23] dmask:0x1 dim:2D unorm
          0x7E1602F0,                          // v_mov_b32 v11, 0.5
          0x7E1802F0,                          // v_mov_b32 v12, 0.5
          0x7E1A02F2,                          // v_mov_b32 v13, 1.0
          0xF0900108, 0x01860E0B,              // image_sample_l v14, v[11:13], s[24:31], s[48:51] dmask:0x1 dim:2D
          0xF09C0108, 0x01860F0B,              // image_sample_lz v15, v[11:12], s[24:31], s[48:51] dmask:0x1 dim:2D
          0x7E6402FF, 0x38003800,              // v_mov_b32 v50, 0x38003800            (0.5h, 0.5h)
          0x7E6602FF, 0x00003C00,              // v_mov_b32 v51, 0x3c00                 1.0h
          0xF0900108, 0x41863432,              // image_sample_l v52, v[50:51], s[24:31], s[48:51] dmask:0x1 dim:2D a16
          0xF1800308, 0x0186350B,              // image_get_lod v[53:54], v[11:12], s[24:31], s[48:51] dmask:0x3 dim:2D
          0x7E2202F0,                          // v_mov_b32 v17, 0.5
          0xF0BC010A, 0x01A61011, 0x00000C0B,  // image_sample_c_lz v16, [v17, v11, v12], s[24:31], s[52:55] dmask:0x1 dim:2D
          0x162E008C,                          // v_mul_u32_u24 v23, 12, v0
          0xDC3C8400, 0x14000017,              // global_load_dwordx3 v[20:22], v23, s[0:1] offset:1024
          0xBF8C3F70,                          // s_waitcnt vmcnt(0)
          0xD5470018, 0x045A2B14,              // v_cubema_f32 v24, v20, v21, v22
          0xD5450019, 0x045A2B14,              // v_cubesc_f32 v25, v20, v21, v22
          0xD546001A, 0x045A2B14,              // v_cubetc_f32 v26, v20, v21, v22
          0xD544001B, 0x045A2B14,              // v_cubeid_f32 v27, v20, v21, v22
          0xD5AA0118, 0x02010118,              // v_rcp_f32_e64 v24, |v24|
          0x5A323119, 0x3FC00000,              // v_fmaak_f32 v25, v25, v24, 0x3fc00000   s = sc / |ma| + 1.5
          0x5A34311A, 0x3FC00000,              // v_fmaak_f32 v26, v26, v24, 0x3fc00000
          0xF09C0F18, 0x01881C19,              // image_sample_lz v[28:31], v[25:27], s[32:39], s[48:51] dmask:0xf dim:CUBE
          0x2C460084,                          // v_lshrrev_b32 v35, 4, v0               layer 0..3 (3 is out of range)
          0x36420281,                          // v_and_b32 v33, 1, v1
          0x36440481,                          // v_and_b32 v34, 1, v2
          0xF0001128, 0x000A2421,              // image_load v36, v[33:35], s[40:47] dmask:0x1 dim:2D_ARRAY unorm
          0x7E520281,                          // v_mov_b32 v41, 1
          0xF0381F08, 0x00062529,              // image_get_resinfo v[37:40], v41, s[24:31] dmask:0xf dim:2D unorm
          0xF11C0208, 0x01822A0B,              // image_gather4_lz v[42:45], v[11:12], s[8:15], s[48:51] dmask:0x2 dim:2D
          0xF0001108, 0x000E2E01,              // image_load v46, v[1:2], s[56:63] dmask:0x1 dim:2D unorm
          0x7E5E0281,                          // v_mov_b32 v47, 1
          0x7E600280,                          // v_mov_b32 v48, 0
          0x7E620280,                          // v_mov_b32 v49, 0
          0xF0443108, 0x00102F30,              // image_atomic_add v47, v[48:49], s[64:71] dmask:0x1 dim:2D unorm glc
          0x7E6E0280,                          // v_mov_b32 v55, 0
          0xF110020A, 0x0182380B, 0x0000370C,  // image_gather4_l v[56:59], [v11, v12, v55], s[8:15], s[48:51] dmask:0x2 dim:2D
          0xBF8C3F70,                          // s_waitcnt vmcnt(0)
          0xBF810000,                          // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base, (2u << 1) | (1u << 7), &setup);
  if (!r.ran) return;
  const auto unorm = [](uint32_t b) { return b / 255.0f; };
  bool ok = true;
  uint64_t seen = 0;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    const uint32_t x = l & 7, y = l >> 3;
    ok = close_to(r.v(l, 5), unorm(16 * (x & 3))) && close_to(r.v(l, 6), unorm(16 * (y & 3))) && close_to(r.v(l, 7), unorm(7)) &&
         f(r.v(l, 8)) == 1.0f;
    if (!ok) std::printf("    lane %u: load %08x %08x %08x %08x\n", l, r.v(l, 5), r.v(l, 6), r.v(l, 7), r.v(l, 8));
    ok = ok && r.v(l, 10) == 3 * l;
    ok = ok && f(r.v(l, 14)) == 5.0f && f(r.v(l, 15)) == 1.0f && f(r.v(l, 16)) == 1.0f;
    // The same sample_l with 16-bit addresses; the level of uniform coordinates: 0, clamped.
    ok = ok && f(r.v(l, 52)) == 5.0f && f(r.v(l, 53)) == 0.0f && f(r.v(l, 54)) < -10.0f;
    if (!ok) std::printf("    lane %u: a16 sample_l %08x, get_lod %08x %08x\n", l, r.v(l, 52), r.v(l, 53), r.v(l, 54));
    if (!ok) {
      std::printf("    lane %u: uav load %u, sample_l %08x, lz %08x, compare %08x\n", l, r.v(l, 10), r.v(l, 14), r.v(l, 15),
                  r.v(l, 16));
    }
    float d[3];
    std::memcpy(d, &memory[0x400 / 4 + 3 * l], 12);
    int face;
    float u, v;
    cube_face(d[0], d[1], d[2], face, u, v);
    const uint32_t i = u >= 0.5f ? 1 : 0, j = v >= 0.5f ? 1 : 0;
    const bool cube = close_to(r.v(l, 28), unorm(40 * face)) && close_to(r.v(l, 29), unorm(50 + 100 * i)) &&
                      close_to(r.v(l, 30), unorm(50 + 100 * j));
    if (!cube) {
      std::printf("    lane %u: cube (%g %g %g) face %d texel %u,%u: got %08x %08x %08x\n", l, d[0], d[1], d[2], face, i, j,
                  r.v(l, 28), r.v(l, 29), r.v(l, 30));
    }
    ok = ok && cube;
    const uint32_t layer = l >> 4;
    const uint32_t want = layer < 3 ? 1000 * layer + 10 * (y & 1) + (x & 1) + 1 : 0u;
    ok = ok && r.v(l, 36) == want;
    if (!ok) std::printf("    lane %u: array load %u, not %u\n", l, r.v(l, 36), want);
    ok = ok && r.v(l, 37) == 1 && r.v(l, 38) == 1 && r.v(l, 39) == 1 && r.v(l, 40) == 2;
    // Gather of green at the centre of the 4x4: texels (1,2) (2,2) (2,1) (1,1).
    ok = ok && close_to(r.v(l, 42), unorm(32)) && close_to(r.v(l, 43), unorm(32)) && close_to(r.v(l, 44), unorm(16)) &&
         close_to(r.v(l, 45), unorm(16));
    // Gather at level 0 (four SampleLevel reads at texel centres): the same four texels.
    ok = ok && r.v(l, 56) == r.v(l, 42) && r.v(l, 57) == r.v(l, 43) && r.v(l, 58) == r.v(l, 44) && r.v(l, 59) == r.v(l, 45);
    if (!ok) std::printf("    lane %u: gather4_l %08x %08x %08x %08x\n", l, r.v(l, 56), r.v(l, 57), r.v(l, 58), r.v(l, 59));
    if (!ok) {
      std::printf("    lane %u: resinfo %u %u %u %u gather %08x %08x %08x %08x\n", l, r.v(l, 37), r.v(l, 38), r.v(l, 39),
                  r.v(l, 40), r.v(l, 42), r.v(l, 43), r.v(l, 44), r.v(l, 45));
    }
    ok = ok && r.v(l, 46) == 0;
    if (r.v(l, 47) < 64) seen |= 1ull << r.v(l, 47);
  }
  CHECK(ok);
  CHECK(seen == ~0ull);
  // What the store and the atomics left in the textures.
  bool stored = r.textures.size() == 6 && r.textures[1].size() == 8 * 8 * 4;
  for (uint32_t l = 0; stored && l < 64; ++l) {
    uint32_t w;
    std::memcpy(&w, &r.textures[1][4 * l], 4);
    stored = w == 3 * l;
  }
  CHECK(stored);
  uint32_t count = 0;
  if (r.textures.size() == 6) std::memcpy(&count, r.textures[5].data(), 4);
  CHECK(count == 64);
  // The missing T# was queued for the host.
  const uint32_t misses_at = r.bindings[4] / 4;
  CHECK(r.bindings[6] >= 1 && r.bindings[misses_at] == 1 && std::memcmp(&r.bindings[misses_at + 4], missing, 32) == 0);
}

TEST_CASE(translate_structured_control_flow) {
  const Result r = run({
      0xBE800380,  // s_mov_b32 s0, 0                 i
      0xBE820380,  // s_mov_b32 s2, 0                 iterations
      0xBE830380,  // s_mov_b32 s3, 0
      0xBE850380,  // s_mov_b32 s5, 0
      // outer:
      0xBE810380,  // s_mov_b32 s1, 0                 j
      // inner:
      0x80028102,  // s_add_u32 s2, s2, 1
      0xBF068301,  // s_cmp_eq_u32 s1, 3
      0xBF840002,  // s_cbranch_scc0 skip
      0xBF068400,  // s_cmp_eq_u32 s0, 4
      0xBF850008,  // s_cbranch_scc1 done            out of both loops
      // skip:
      0x80018101,  // s_add_u32 s1, s1, 1
      0xBF0A8501,  // s_cmp_lt_u32 s1, 5
      0xBF85FFF8,  // s_cbranch_scc1 inner
      0x80008100,  // s_add_u32 s0, s0, 1
      0xBF0A8A00,  // s_cmp_lt_u32 s0, 10
      0xBF85FFF4,  // s_cbranch_scc1 outer
      0xBE8303FF, 0x0000006F,  // s_mov_b32 s3, 111   (only if the loops end normally)
      // done:
      0xBE840380,  // s_mov_b32 s4, 0
      // count:
      0x80048104,  // s_add_u32 s4, s4, 1
      0x87068104,  // s_and_b32 s6, s4, 1
      0xBF068006,  // s_cmp_eq_u32 s6, 0
      0xBF850001,  // s_cbranch_scc1 count_next      (continue)
      0x80050405,  // s_add_u32 s5, s5, s4
      // count_next:
      0xBF0A8904,  // s_cmp_lt_u32 s4, 9
      0xBF85FFF9,  // s_cbranch_scc1 count
      0xBF089405,  // s_cmp_gt_u32 s5, 20
      0xBF840002,  // s_cbranch_scc0 small
      0xBE870381,  // s_mov_b32 s7, 1
      0xBF820001,  // s_branch joined
      // small:
      0xBE870382,  // s_mov_b32 s7, 2
      // joined:
      0x7E020285,  // v_mov_b32 v1, 5
      0xBE88047E,  // s_mov_b64 s[8:9], exec
      0xBEFE0480,  // s_mov_b64 exec, 0
      0xBF880002,  // s_cbranch_execz after
      0x7E0202FF, 0x00000063,  // v_mov_b32 v1, 99
      // after:
      0xBEFE0408,  // s_mov_b64 exec, s[8:9]
      0x7D88008A,  // v_cmp_gt_u32 vcc, 10, v0
      0xBE8A246A,  // s_and_saveexec_b64 s[10:11], vcc
      0xBF880001,  // s_cbranch_execz no_lanes
      0x7E040287,  // v_mov_b32 v2, 7
      // no_lanes:
      0xBEFE040A,  // s_mov_b64 exec, s[10:11]
      0xBF810000,  // s_endpgm
  });
  CHECK(r.structured);
  if (!r.ran) return;
  CHECK(r.s(0) == 4 && r.s(1) == 3 && r.s(2) == 24 && r.s(3) == 0);  // 4 x 5 + 4 iterations, then out of both
  CHECK(r.s(4) == 9 && r.s(5) == 25 && r.s(7) == 1);                   // 1 + 3 + 5 + 7 + 9
  CHECK(r.s(126) == 0xFFFFFFFFu && r.s(127) == 0xFFFFFFFFu);
  bool ok = true;
  for (int l = 0; l < 64; ++l) ok = ok && r.v(l, 1) == 5 && r.v(l, 2) == (l < 10 ? 7u : 0u);
  CHECK(ok);
}

// Two ways into one loop: not reducible; node splitting (a copy of the block entered from outside)
// makes it structured, with the same results.
TEST_CASE(translate_irreducible_control_flow) {
  const std::vector<uint32_t> code = {
      0xBE810380,  // s_mov_b32 s1, 0
      0xBF068000,  // s_cmp_eq_u32 s0, 0
      0xBF850001,  // s_cbranch_scc1 b
      // a:
      0x80018101,  // s_add_u32 s1, s1, 1
      // b:
      0x80018201,  // s_add_u32 s1, s1, 2
      0xBF0A8A01,  // s_cmp_lt_u32 s1, 10
      0xBF85FFFC,  // s_cbranch_scc1 a
      0xBF810000,  // s_endpgm
  };
  const Result in_at_b = run(code, {0});
  CHECK(in_at_b.structured);
  if (in_at_b.ran) CHECK(in_at_b.s(1) == 11);
  const Result in_at_a = run(code, {1});
  if (in_at_a.ran) CHECK(in_at_a.s(1) == 12);
}

// The bindings table on the CPU: every descriptor in one of its two slots, as the program reads it.
TEST_CASE(image_bindings_table) {
  namespace sh = am::shader;
  std::vector<sh::ImageBinding> images(3000);
  std::vector<sh::SamplerBinding> samplers(500);
  uint32_t x = 12345;
  const auto next = [&x] { return x = x * 1664525u + 1013904223u; };
  for (size_t i = 0; i < images.size(); ++i) {
    for (uint32_t& w : images[i].words) w = next();
    images[i].srv = static_cast<uint32_t>(3 * i);
    images[i].flags = static_cast<uint32_t>(i & 7);
  }
  for (size_t i = 0; i < samplers.size(); ++i) {
    for (uint32_t& w : samplers[i].words) w = next();
    samplers[i].index = static_cast<uint32_t>(i);
  }
  images.push_back(images[17]);  // a descriptor twice: the first entry stands
  images.back().srv = 999999;
  const std::vector<uint32_t> t = sh::build_bindings(images, samplers, 16);
  CHECK(!t.empty());
  if (t.empty()) return;
  const auto find = [&](uint32_t table, uint32_t cap, uint32_t size, const uint32_t* key, int words) -> const uint32_t* {
    uint32_t k[8] = {};
    std::memcpy(k, key, 4 * words);
    const uint32_t h = sh::binding_hash(std::span<const uint32_t, 8>(k, 8));
    for (const uint32_t slot : {h & (cap - 1), sh::binding_hash2(h) & (cap - 1)}) {
      const uint32_t* e = &t[(table + slot * size) / 4];
      if (e[11] != 0 && std::memcmp(e, k, 32) == 0) return e;
    }
    return nullptr;
  };
  bool ok = true;
  for (size_t i = 0; i < 3000 && ok; ++i) {
    const uint32_t* e = find(t[0], t[1], 64, images[i].words, 8);
    ok = e && e[8] == 3 * i && e[11] == ((i & 7) | sh::kBindingValid);
  }
  CHECK(ok);
  for (size_t i = 0; i < samplers.size() && ok; ++i) {
    const uint32_t* e = find(t[2], t[3], 48, samplers[i].words, 4);
    ok = e && e[8] == i;
  }
  CHECK(ok);
  CHECK(t[5] == 16 && t[6] == 0 && t[4] + 16 * 48 == t.size() * 4);  // the miss list: 16 records, none yet
}

TEST_CASE(translate_lds_atomics_st64_and_swizzle) {
  const Result r = run({
      0x7E020280,              // v_mov_b32 v1, 0
      0x7E040281,              // v_mov_b32 v2, 1
      0xD8340000, 0x00000101,  // ds_write_b32 v1, v1                      lds[0] = 0
      0xD8380201, 0x00010101,  // ds_write2_b32 v1, v1, v1 offset0:1 offset1:2   lds[1] = lds[2] = 0
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBF8A0000,              // s_barrier
      0xD8000000, 0x00000201,  // ds_add_u32 v1, v2
      0xD8800004, 0x03000201,  // ds_add_rtn_u32 v3, v1, v2 offset:4
      0x34080082,              // v_lshlrev_b32 v4, 2, v0
      0xD83C0201, 0x00020004,  // ds_write2st64_b32 v4, v0, v2 offset0:1 offset1:2
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xD8E00102, 0x05000004,  // ds_read2st64_b32 v[5:6], v4 offset0:2 offset1:1
      0xD8A00008, 0x07000001,  // ds_max_rtn_u32 v7, v1, v0 offset:8
      0xD8D4003E, 0x08000000,  // ds_swizzle_b32 v8, v0 offset:swizzle(BITMASK_PERM,"pppp1")
      0xD8D4801B, 0x09000000,  // ds_swizzle_b32 v9, v0 offset:swizzle(QUAD_PERM,3,2,1,0)
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBF8A0000,              // s_barrier
      0xD8D80000, 0x0A000001,  // ds_read_b32 v10, v1
      0xD8D80004, 0x0B000001,  // ds_read_b32 v11, v1 offset:4
      0xD8D80008, 0x0C000001,  // ds_read_b32 v12, v1 offset:8
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  uint64_t seen = 0;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 5) == 1 && r.v(l, 6) == l && r.v(l, 7) <= 63 && r.v(l, 8) == (l | 1) &&
         r.v(l, 9) == ((l & ~3u) | (3 - (l & 3))) && r.v(l, 10) == 64 && r.v(l, 11) == 64 && r.v(l, 12) == 63;
    if (!ok) {
      std::printf("    lane %u: v5 %u v6 %u v7 %u v8 %u v9 %u v10 %u v11 %u v12 %u\n", l, r.v(l, 5), r.v(l, 6), r.v(l, 7),
                  r.v(l, 8), r.v(l, 9), r.v(l, 10), r.v(l, 11), r.v(l, 12));
    }
    if (r.v(l, 3) < 64) seen |= 1ull << r.v(l, 3);
  }
  CHECK(ok);
  CHECK(seen == ~0ull);  // each lane got a different value before its add
}

TEST_CASE(translate_d16_buffers_and_24_bit_multiplies) {
  const uint64_t base = 0x500000000ull;
  std::vector<uint32_t> memory(256, 0);
  const uint64_t buf = base + 0x100;
  memory[0] = static_cast<uint32_t>(buf);
  memory[1] = static_cast<uint32_t>(buf >> 32) & 0xFFFF;
  memory[2] = 256;
  memory[3] = (4 | 5 << 3 | 6 << 6 | 7 << 9) | 56u << 12;  // 8_8_8_8_UNORM
  for (int l = 0; l < 64; ++l) memory[0x40 + l] = 0xFF0000FFu;  // (1, 0, 0, 1)
  const Result r = run(
      {
          0xF4080100, 0xFA000000,  // s_load_dwordx4 s[4:7], s[0:1], 0x0
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x34020082,              // v_lshlrev_b32 v1, 2, v0
          0xE20C1000, 0x80010201,  // buffer_load_format_d16_xyzw v[2:3], v1, s[4:7], 0 offen
          0x7E0802FF, 0xABCD0000,  // v_mov_b32 v4, 0xabcd0000
          0xE2001000, 0x80010401,  // buffer_load_format_d16_x v4, v1, s[4:7], 0 offen   (the high half stays)
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0x120A00C3,              // v_mul_i32_i24 v5, -3, v0
          0x140C00FF, 0x00800000,  // v_mul_hi_i32_i24 v6, 0x800000, v0      (-2^23 x lane)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 2) == 0x00003C00u && r.v(l, 3) == 0x3C000000u && r.v(l, 4) == 0xABCD3C00u &&
         r.v(l, 5) == static_cast<uint32_t>(-3 * static_cast<int>(l)) && r.v(l, 6) == (l ? 0xFFFFFFFFu : 0u);
    if (!ok) std::printf("    lane %u: %08x %08x %08x %08x %08x\n", l, r.v(l, 2), r.v(l, 3), r.v(l, 4), r.v(l, 5), r.v(l, 6));
  }
  CHECK(ok);
}

// 16-bit results go to one half of the register and keep the other (GFX9 and later).
TEST_CASE(translate_16_bit_and_packed_alu) {
  const Result r = run({
      0x7E0202FF, 0xABCD8000,  // v_mov_b32 v1, 0xabcd8000
      0x7E040284,              // v_mov_b32 v2, 4
      0xD7070001, 0x02020302,  // v_lshrrev_b16 v1, v2, v1
      0x7E0602FF, 0x40003C00,  // v_mov_b32 v3, 0x40003c00          (halves 2.0 : 1.0)
      0x7E0802FF, 0x12340000,  // v_mov_b32 v4, 0x12340000
      0xD74B4804, 0x040E0703,  // v_fma_f16 v4, v3, v3, v3 op_sel:[1,0,0,1]   (hi * lo + lo, to the high half)
      0x7E0A02FF, 0x44004200,  // v_mov_b32 v5, 0x44004200          (4.0 : 3.0)
      0xCC104006, 0x1A020B03,  // v_pk_mul_f16 v6, v3, v5
      0xCC0A4807, 0x12020705,  // v_pk_add_u16 v7, v5, v3 op_sel:[1,0] op_sel_hi:[0,1]
      0x7E1002FF, 0x55550000,  // v_mov_b32 v8, 0x55550000
      0x7E101503,              // v_cvt_f16_f32 v8, v3        (2.00366 rounds to the nearest half: 0x4002)
      0x64120703,              // v_add_f16 v9, v3, v3
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  for (int l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 1) == 0xABCD0800u && r.v(l, 4) == 0x42000000u && r.v(l, 6) == 0x48004200u && r.v(l, 7) == 0x82008000u &&
         r.v(l, 8) == 0x55554002u && r.v(l, 9) == 0x00004000u;
    if (!ok) {
      std::printf("    lane %d: v1 %08x v4 %08x v6 %08x v7 %08x v8 %08x v9 %08x\n", l, r.v(l, 1), r.v(l, 4), r.v(l, 6), r.v(l, 7),
                  r.v(l, 8), r.v(l, 9));
    }
  }
  CHECK(ok);
}

// Vertex and pixel shaders: a console vertex shader whose fetch leaves POSITION in v4-v7 and
// COLOR in v8-v11 exports them; a pixel shader interpolates attribute 0 and exports it packed
// to halves. Translated, compiled and drawn: one triangle over the lower-left half of a 64 x 64
// target.
TEST_CASE(translate_vertex_and_pixel_shaders_draw) {
  const std::vector<uint32_t> vs_code = {
      0xf80008cf, 0x07060504,  // exp pos0, v4, v5, v6, v7 done
      0xf800020f, 0x0b0a0908,  // exp param0, v8, v9, v10, v11
      0xbf810000,              // s_endpgm
  };
  const std::vector<uint32_t> ps_code = {
      0xc8000000,              // v_interp_p1_f32 v0, v0, attr0.x
      0xc8010001,              // v_interp_p2_f32 v0, v1, attr0.x
      0xc8090101,              // v_interp_p2_f32 v2, v1, attr0.y
      0xc80d0201,              // v_interp_p2_f32 v3, v1, attr0.z
      0xc8190301,              // v_interp_p2_f32 v6, v1, attr0.w
      0x5e080500,              // v_cvt_pkrtz_f16_f32 v4, v0, v2
      0x5e0a0d03,              // v_cvt_pkrtz_f16_f32 v5, v3, v6
      0xf8001c0f, 0x00000504,  // exp mrt0, v4, v4, v5, v5 done compr vm
      0xbf810000,              // s_endpgm
  };
  TranslateInput vs;
  vs.code = vs_code;
  vs.stage = HwStage::Vs;
  vs.vgprs = 12;
  vs.inputs = {{"POSITION", 0, 4, 4}, {"COLOR", 0, 4, 8}};
  vs.outputs = {{"COLOR", 0}};
  TranslateInput ps;
  ps.code = ps_code;
  ps.stage = HwStage::Ps;
  ps.vgprs = 8;
  ps.inputs = {{"COLOR", 0, 4, 0}};
  ps.outputs = {{"SV_Target", 0}};
  // AM_DXIL=1: both in the goto form through our compiler.
  const bool ours = am::test::use_ours();
  vs.goto_form = ps.goto_form = ours;
  const Translation tv = translate(vs, Binding::Test), tp = translate(ps, Binding::Test);
  CHECK(tv.ok && tp.ok && tv.profile == "vs_6_6" && tp.profile == "ps_6_6");
  if (!tv.ok || !tp.ok) {
    std::printf("    not translated: %s / %s\n", tv.failure.c_str(), tp.failure.c_str());
    return;
  }
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped: %s\n", why.c_str());
    return;
  }
  const auto compile = [&](const Translation& t) {
    return ours ? am::test::compile_ours(t.hlsl, t.entry, t.profile) : am::host::compile_hlsl(t.hlsl, t.entry, t.profile);
  };
  const am::host::CompileResult cv = compile(tv), cp = compile(tp);
  CHECK(cv.ok && cp.ok);
  if (!cv.ok || !cp.ok) {
    std::printf("    %s: %s\n%s\n", ours ? "ours" : "DXC", cv.messages.substr(0, 1500).c_str(), cp.messages.substr(0, 1500).c_str());
    return;
  }
  const std::vector<D3D12_INPUT_ELEMENT_DESC> layout = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };
  const std::vector<float> vertices = {
      -1, -1, 0, 1, 0.25f, 0.5f, 0.75f, 1,  //
      1,  -1, 0, 1, 0.25f, 0.5f, 0.75f, 1,  //
      -1, 1,  0, 1, 0.25f, 0.5f, 0.75f, 1,
  };
  const am::test::GraphicsRun g = am::test::run_graphics(cv.dxil, cp.dxil, layout, vertices, 32, 3, 64, 64, std::vector<uint32_t>(36, 0));
  if (!g.ran) {
    std::printf("    skipped: %s\n", g.why.c_str());
    return;
  }
  // Inside the triangle (the lower left): the color; outside (the upper right): still clear.
  const uint8_t* in = &g.pixels[(60 * 64 + 3) * 4];
  const uint8_t* out = &g.pixels[(3 * 64 + 60) * 4];
  CHECK(std::abs(in[0] - 64) <= 1 && std::abs(in[1] - 128) <= 1 && std::abs(in[2] - 191) <= 1 && in[3] == 255);
  CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
}

// A pixel shader exporting depth (exp mrtz): SV_Depth from channel x, the rasterized depth for
// lanes that export none; compiled by DXC.
TEST_CASE(translate_pixel_shader_depth_export) {
  const std::vector<uint32_t> ps_code = {
      0xf800000f, 0x03020100,  // exp mrt0, v0, v1, v2, v3
      0xf8000881, 0x00000004,  // exp mrtz, v4 done
      0xbf810000,              // s_endpgm
  };
  TranslateInput ps;
  ps.code = ps_code;
  ps.stage = HwStage::Ps;
  ps.vgprs = 8;
  ps.outputs = {{"SV_Target", 0}};
  const bool ours = am::test::use_ours();
  ps.goto_form = ours;
  const Translation tp = translate(ps, Binding::Test);
  CHECK(tp.ok);
  if (!tp.ok) {
    std::printf("    not translated: %s\n", tp.failure.c_str());
    return;
  }
  CHECK(tp.hlsl.find("SV_Depth") != std::string::npos);
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped: %s\n", why.c_str());
    return;
  }
  const am::host::CompileResult cp =
      ours ? am::test::compile_ours(tp.hlsl, tp.entry, tp.profile) : am::host::compile_hlsl(tp.hlsl, tp.entry, tp.profile);
  CHECK(cp.ok);
  if (!cp.ok) std::printf("    %s: %s\n", ours ? "ours" : "DXC", cp.messages.substr(0, 1500).c_str());
}

// A pixel shader with the wave's masks (EXEC computed as a number): its wave operations include
// helper lanes, as the console's cross-lane operations do once s_wqm turns them on (shader model
// 6.7's attribute), and EXEC starts from coverage so helper lanes start off. Without it a
// waterfall loop never took a helper lane's bit off. Compiled by DXC, and by ours (goto form).
TEST_CASE(translate_pixel_shader_masks_include_helper_lanes) {
  const std::vector<uint32_t> ps_code = {
      0xbefe097e,              // s_wqm_b32 exec_lo, exec_lo
      0x807e807e,              // s_add_u32 exec_lo, exec_lo, 0 (EXEC as a number: the wave's masks)
      0xf800180f, 0x00000000,  // exp mrt0, v0, v0, v0, v0 done vm
      0xbf810000,              // s_endpgm
  };
  std::string why;
  const bool dxc = am::host::dxc_available(&why);
  if (!dxc) std::printf("    skipped compiling: %s\n", why.c_str());
  for (const bool ours : {false, true}) {
    TranslateInput ps;
    ps.code = ps_code;
    ps.stage = HwStage::Ps;
    ps.wave32 = true;
    ps.vgprs = 4;
    ps.outputs = {{"SV_Target", 0}};
    ps.goto_form = ours;
    const Translation tp = translate(ps, Binding::Test);
    CHECK(tp.ok && !tp.lanes && tp.profile == "ps_6_7");
    if (!tp.ok) {
      std::printf("    not translated: %s\n", tp.failure.c_str());
      return;
    }
    CHECK(tp.hlsl.find("[WaveOpsIncludeHelperLanes]\nAmOut main(") != std::string::npos);
    CHECK(tp.hlsl.find("WaveActiveBallot(am_in.am_cov != 0u)") != std::string::npos);
    if (!dxc) continue;
    const am::host::CompileResult cp =
        ours ? am::test::compile_ours(tp.hlsl, tp.entry, tp.profile) : am::host::compile_hlsl(tp.hlsl, tp.entry, tp.profile);
    CHECK(cp.ok);
    if (!cp.ok) std::printf("    %s: %s\n", ours ? "ours" : "DXC", cp.messages.substr(0, 1500).c_str());
  }
}

// A pixel program after a mesh program whose outputs are packed (more than fit as float4s, each
// then at its own width): linked, its inputs are the mesh outputs as declared there, a narrow
// one read as a float4 (the rest 0). Compiled by DXC; a pixel program reading past the mesh
// outputs is not linked.
TEST_CASE(translate_pixel_shader_linked_to_packed_mesh_outputs) {
  std::vector<StageOutput> mesh = {{"COLOR", 0, 4}};
  for (uint32_t k = 0; k < 16; ++k) mesh.push_back({"TEXCOORD", k, 2});
  CHECK(mesh_output_width(mesh, 0) == 4 && mesh_output_width(mesh, 1) == 2);
  const std::vector<StageOutput> few(mesh.begin(), mesh.begin() + 15);
  CHECK(mesh_output_width(few, 1) == 4);  // they fit as float4s: not packed
  const std::vector<uint32_t> ps_code = {
      0xc8000000,              // v_interp_p1_f32 v0, v0, attr0.x
      0xc8010001,              // v_interp_p2_f32 v0, v1, attr0.x
      0xc8090101,              // v_interp_p2_f32 v2, v1, attr0.y
      0xc81d0501,              // v_interp_p2_f32 v7, v1, attr1.y
      0xc80d0601,              // v_interp_p2_f32 v3, v1, attr1.z (past TEXCOORD0's width: 0)
      0x5e080500,              // v_cvt_pkrtz_f16_f32 v4, v0, v2
      0x5e0a0f03,              // v_cvt_pkrtz_f16_f32 v5, v3, v7
      0xf8001c0f, 0x00000504,  // exp mrt0, v4, v4, v5, v5 done compr vm
      0xbf810000,              // s_endpgm
  };
  TranslateInput ps;
  ps.code = ps_code;
  ps.stage = HwStage::Ps;
  ps.vgprs = 8;
  ps.inputs = {{"COLOR", 0, 4, 0}, {"TEXCOORD", 0, 4, 0}};
  ps.outputs = {{"SV_Target", 0}};
  TranslateInput wide = ps;
  wide.inputs.resize(20, {"TEXCOORD", 0, 4, 0});
  CHECK(!link_to_mesh(wide, mesh));
  CHECK(link_to_mesh(ps, mesh) && ps.inputs.size() == 17 && ps.inputs[1].components == 2 && ps.inputs[16].semantic_index == 15);
  const bool ours = am::test::use_ours();
  ps.goto_form = ours;
  const Translation tp = translate(ps, Binding::Test);
  CHECK(tp.ok && tp.hlsl.find("float2 i1 : TEXCOORD0;") != std::string::npos && tp.hlsl.find("float4 i0 : COLOR0;") != std::string::npos);
  if (!tp.ok) {
    std::printf("    not translated: %s\n", tp.failure.c_str());
    return;
  }
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped: %s\n", why.c_str());
    return;
  }
  const am::host::CompileResult cp =
      ours ? am::test::compile_ours(tp.hlsl, tp.entry, tp.profile) : am::host::compile_hlsl(tp.hlsl, tp.entry, tp.profile);
  CHECK(cp.ok);
  if (!cp.ok) std::printf("    %s: %s\n", ours ? "ours" : "DXC", cp.messages.substr(0, 1500).c_str());
}

// A 64-bit image atomic (image_atomic_umax with dmask:0x3, as the world's visibility-buffer
// pixel programs write depth and id together into a 32_32 target): one 64-bit atomic on the
// texture's R32G32_UINT view with both registers, not a 32-bit one on the low dword. Compiled
// by DXC.
TEST_CASE(translate_image_atomic_64) {
  const std::vector<uint32_t> code = {
      0xF05C1308, 0x00030307,  // image_atomic_umax v[3:4], v[7:8], s[12:19] dmask:0x3 dim:2D
      0xbf810000,              // s_endpgm
  };
  TranslateInput in;
  in.code = code;
  in.stage = HwStage::Cs;
  in.vgprs = 12;
  in.cs_rsrc2 = (20u << 1) | (1u << 7);
  in.cs_threads[0] = 64;
  const Translation t = translate(in, Binding::Test);
  CHECK(t.ok);
  if (!t.ok) {
    std::printf("    not translated: %s\n", t.failure.c_str());
    return;
  }
  CHECK(t.hlsl.find("am_atomic64_2d(im") != std::string::npos && t.hlsl.find("7u, am_u64(v[3], v[4])") != std::string::npos);
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped compile: %s\n", why.c_str());
    return;
  }
  const am::host::CompileResult cp = am::host::compile_hlsl(t.hlsl, t.entry, t.profile);
  CHECK(cp.ok);
  if (!cp.ok) std::printf("    DXC: %s\n", cp.messages.substr(0, 1500).c_str());
}

// A cmpswap's DMASK counts its compare value: 3 is a 32-bit cmpswap (value v3, compare v4), 15 a
// 64-bit one (value v[3:4], compare v[5:6]). The world's CAS loops (9c51) use the 32-bit form; taken
// as 64-bit they never matched and hung the GPU.
TEST_CASE(translate_image_atomic_cmpswap_widths) {
  for (const bool wide : {false, true}) {
    const std::vector<uint32_t> code = {
        wide ? 0xF0401F08u : 0xF0401308u, 0x00030307,  // image_atomic_cmpswap v[3:..], v[7:8], s[12:19] glc dim:2D
        0xbf810000,                                     // s_endpgm
    };
    TranslateInput in;
    in.code = code;
    in.stage = HwStage::Cs;
    in.vgprs = 12;
    in.cs_rsrc2 = (20u << 1) | (1u << 7);
    in.cs_threads[0] = 64;
    const Translation t = translate(in, Binding::Test);
    CHECK(t.ok);
    if (!t.ok) {
      std::printf("    not translated: %s\n", t.failure.c_str());
      return;
    }
    const bool as64 = t.hlsl.find("am_atomic64_2d(im") != std::string::npos;
    CHECK(as64 == wide);
    if (wide) CHECK(t.hlsl.find("1u, am_u64(v[3], v[4]), am_u64(v[5], v[6])") != std::string::npos);
    std::string why;
    if (!am::host::dxc_available(&why)) continue;
    const am::host::CompileResult cp = am::host::compile_hlsl(t.hlsl, t.entry, t.profile);
    CHECK(cp.ok);
    if (!cp.ok) std::printf("    DXC: %s\n", cp.messages.substr(0, 1500).c_str());
  }
}

// A mesh program with more lanes (128) than vertices and primitives (64): lanes past the counts
// export nothing, and a primitive naming a vertex no lane writes (past 64) is culled, as the host
// would otherwise read a vertex nothing set (the world's meshes faulted the GPU so). Compiled by DXC.
TEST_CASE(translate_mesh_exports_stay_within_counts) {
  const std::vector<uint32_t> ms_code = {
      0xf80008cf, 0x07060504,  // exp pos0, v4, v5, v6, v7 done
      0xf8000141, 0x00000000,  // exp prim, v0 (three 9-bit vertex indices)
      0xbf810000,              // s_endpgm
  };
  TranslateInput ms;
  ms.code = ms_code;
  ms.stage = HwStage::Ms;
  ms.vgprs = 8;
  ms.ms_threads = 128;
  ms.ms_max_vertices = 64;
  ms.ms_max_primitives = 64;
  const bool ours = am::test::use_ours();
  ms.goto_form = ours;
  const Translation t = translate(ms, Binding::Test);
  CHECK(t.ok && t.profile == "ms_6_6");
  if (!t.ok) {
    std::printf("    not translated: %s\n", t.failure.c_str());
    return;
  }
  CHECK(t.hlsl.find("#define AM_MS_WRITTEN 64u") != std::string::npos && t.hlsl.find("am_flat < AM_MS_PRIMS") != std::string::npos &&
        t.hlsl.find("any(am_i >= AM_MS_WRITTEN)") != std::string::npos && t.hlsl.find("am_flat < AM_MS_VERTS") != std::string::npos);
  std::string why;
  if (!am::host::dxc_available(&why)) {
    std::printf("    skipped: %s\n", why.c_str());
    return;
  }
  const am::host::CompileResult c =
      ours ? am::test::compile_ours(t.hlsl, t.entry, t.profile) : am::host::compile_hlsl(t.hlsl, t.entry, t.profile);
  CHECK(c.ok);
  if (!c.ok) std::printf("    %s: %s\n", ours ? "ours" : "DXC", c.messages.substr(0, 1500).c_str());
}

// Half-precision compares: VOPC to VCC with an f16 inline constant, VOP3 to an SGPR pair.
TEST_CASE(translate_f16_compares) {
  const Result r = run({
      0x7E02A100,              // v_cvt_f16_u16 v1, v0             (the lane, as a half)
      0x7D9202F6,              // v_cmp_lt_f16 vcc, 4.0, v1         (lanes 5..63)
      0xD4ED0004, 0x0201E901,  // v_cmp_neq_f16_e64 s[4:5], v1, 2.0 (all but lane 2)
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(106) == 0xFFFFFFE0u && r.s(107) == 0xFFFFFFFFu);
  CHECK(r.s(4) == 0xFFFFFFFBu && r.s(5) == 0xFFFFFFFFu);
}

// Relative VGPR moves, indexed by M0.
TEST_CASE(translate_relative_vgpr_moves) {
  const Result r = run({
      0x7E0A028B,  // v_mov_b32 v5, 11
      0x7E0C0296,  // v_mov_b32 v6, 22
      0x7E0E02A1,  // v_mov_b32 v7, 33
      0xBEFC0382,  // s_mov_b32 m0, 2
      0x7E108705,  // v_movrels_b32 v8, v5     (v7)
      0x7E028506,  // v_movreld_b32 v1, v6     (into v3)
      0xBF810000,  // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  for (int l = 0; l < 64 && ok; ++l) ok = r.v(l, 8) == 33 && r.v(l, 3) == 22;
  CHECK(ok);
}

// Subtractions with borrow in and out, 64-bit floats, f16 truncation (the high half stays).
TEST_CASE(translate_borrow_f64_and_f16_trunc) {
  const Result r = run({
      0x7E020285,              // v_mov_b32_e32 v1, 5
      0x7E040287,              // v_mov_b32_e32 v2, 7
      0xBEEA04C1,              // s_mov_b64 vcc, -1
      0x52060501,              // v_sub_co_ci_u32_e32 v3, vcc, v1, v2, vcc      5 - 7 - 1, borrow
      0xBE84046A,              // s_mov_b64 s[4:5], vcc
      0x54080501,              // v_subrev_co_ci_u32_e32 v4, vcc, v1, v2, vcc   7 - 5 - 1, no borrow
      0xBE86046A,              // s_mov_b64 s[6:7], vcc
      0x7E0C0280,              // v_mov_b32_e32 v6, 0
      0x7E0E02FF, 0x3FF80000,  // v_mov_b32_e32 v7, 0x3ff80000                  v[6:7] = 1.5
      0xD5640008, 0x0201E506,  // v_add_f64 v[8:9], v[6:7], 1.0
      0xD54C000A, 0x03C60D06,  // v_fma_f64 v[10:11], v[6:7], v[6:7], -0.5
      0x7E0A02FF, 0xABCD4100,  // v_mov_b32_e32 v5, 0xabcd4100                  (low half 2.5)
      0x7E0ABB05,              // v_trunc_f16_e32 v5, v5
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(4) == 0xFFFFFFFFu && r.s(5) == 0xFFFFFFFFu);
  CHECK(r.s(6) == 0 && r.s(7) == 0);
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 3) == 0xFFFFFFFDu && r.v(l, 4) == 1 && r.v(l, 8) == 0 && r.v(l, 9) == 0x40040000u && r.v(l, 10) == 0 &&
         r.v(l, 11) == 0x3FFC0000u && r.v(l, 5) == 0xABCD4000u;
    if (!ok) {
      std::printf("    lane %u: v3 %08x v4 %08x v[8:9] %08x %08x v[10:11] %08x %08x v5 %08x\n", l, r.v(l, 3), r.v(l, 4), r.v(l, 8),
                  r.v(l, 9), r.v(l, 10), r.v(l, 11), r.v(l, 5));
    }
  }
  CHECK(ok);
}

// Narrow LDS reads (zero- and sign-extended, d16_hi), signed LDS min / max, 16-bit buffer stores.
TEST_CASE(translate_narrow_lds_signed_lds_atomics_and_short_stores) {
  const uint64_t base = 0x500000000ull;
  std::vector<uint32_t> memory(256, 0);
  const uint64_t buf = base + 0x100;
  memory[0] = static_cast<uint32_t>(buf);
  memory[1] = static_cast<uint32_t>(buf >> 32) & 0xFFFF;
  memory[2] = 256;
  memory[3] = (4 | 5 << 3 | 6 << 6 | 7 << 9) | 56u << 12;
  const Result r = run(
      {
          0xF4080100, 0xFA000000,  // s_load_dwordx4 s[4:7], s[0:1], 0x0
          0x7E020280,              // v_mov_b32_e32 v1, 0
          0x7E0402FF, 0x8001FFFE,  // v_mov_b32_e32 v2, 0x8001fffe
          0xD8340000, 0x00000201,  // ds_write_b32 v1, v2
          0x7E100284,              // v_mov_b32_e32 v8, 4
          0xD8340000, 0x00000108,  // ds_write_b32 v8, v1
          0xD8340004, 0x00000108,  // ds_write_b32 v8, v1 offset:4
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0xD8F00002, 0x03000001,  // ds_read_u16 v3, v1 offset:2
          0xD8EC0002, 0x04000001,  // ds_read_i16 v4, v1 offset:2
          0xD8E80001, 0x05000001,  // ds_read_u8 v5, v1 offset:1
          0xD8E40000, 0x06000001,  // ds_read_i8 v6, v1
          0x7E0E02FF, 0x11112222,  // v_mov_b32_e32 v7, 0x11112222
          0xDA9C0000, 0x07000001,  // ds_read_u16_d16_hi v7, v1
          0x4E1200A0,              // v_subrev_nc_u32_e32 v9, 32, v0               lane - 32
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0xD8180000, 0x00000908,  // ds_max_i32 v8, v9
          0xD8140004, 0x00000908,  // ds_min_i32 v8, v9 offset:4
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0xD8D80000, 0x0A000008,  // ds_read_b32 v10, v8
          0xD8D80004, 0x0B000008,  // ds_read_b32 v11, v8 offset:4
          0x34020081,              // v_lshlrev_b32_e32 v1, 1, v0
          0x4A0400FF, 0x00000100,  // v_add_nc_u32_e32 v2, 0x100, v0
          0xE0681000, 0x80010201,  // buffer_store_short v2, v1, s[4:7], 0 offen
          0xBF8C0070,              // s_waitcnt vmcnt(0) lgkmcnt(0)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 3) == 0x8001u && r.v(l, 4) == 0xFFFF8001u && r.v(l, 5) == 0xFFu && r.v(l, 6) == 0xFFFFFFFEu &&
         r.v(l, 7) == 0xFFFE2222u && r.v(l, 10) == 31u && r.v(l, 11) == 0xFFFFFFE0u;
    if (!ok) {
      std::printf("    lane %u: v3 %08x v4 %08x v5 %08x v6 %08x v7 %08x v10 %08x v11 %08x\n", l, r.v(l, 3), r.v(l, 4), r.v(l, 5),
                  r.v(l, 6), r.v(l, 7), r.v(l, 10), r.v(l, 11));
    }
  }
  CHECK(ok);
  bool stored = r.memory.size() >= 0x60;
  for (uint32_t k = 0; k < 32 && stored; ++k) {
    stored = r.memory[0x40 + k] == ((0x100u + 2 * k) | (0x101u + 2 * k) << 16);
    if (!stored) std::printf("    word %u: %08x\n", k, r.memory[0x40 + k]);
  }
  CHECK(stored);
}

// Conversions to and from doubles (to integers they truncate and saturate) and the f64 reciprocal.
TEST_CASE(translate_f64_conversions) {
  const Result r = run({
      0x7E0C0280,              // v_mov_b32_e32 v6, 0
      0x7E0E02FF, 0xC0040000,  // v_mov_b32_e32 v7, 0xc0040000                   v[6:7] = -2.5
      0x7E021F06,              // v_cvt_f32_f64_e32 v1, v[6:7]
      0x7E0408C3,              // v_cvt_f64_i32_e32 v[2:3], -3
      0x7E080706,              // v_cvt_i32_f64_e32 v4, v[6:7]
      0x7E0A2B06,              // v_cvt_u32_f64_e32 v5, v[6:7]
      0x7E1020F0,              // v_cvt_f64_f32_e32 v[8:9], 0.5
      0x7E145EF6,              // v_rcp_f64_e32 v[10:11], 4.0
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 1) == 0xC0200000u && r.v(l, 2) == 0 && r.v(l, 3) == 0xC0080000u && r.v(l, 4) == 0xFFFFFFFEu && r.v(l, 5) == 0 &&
         r.v(l, 8) == 0 && r.v(l, 9) == 0x3FE00000u && r.v(l, 10) == 0 && r.v(l, 11) == 0x3FD00000u;
    if (!ok) {
      std::printf("    lane %u: v1 %08x v[2:3] %08x %08x v4 %08x v5 %08x v[8:9] %08x %08x v[10:11] %08x %08x\n", l, r.v(l, 1),
                  r.v(l, 2), r.v(l, 3), r.v(l, 4), r.v(l, 5), r.v(l, 8), r.v(l, 9), r.v(l, 10), r.v(l, 11));
    }
  }
  CHECK(ok);
}

// A far jump (s_getpc, add, addc, s_setpc to a constant target) is a branch; the scan follows it.
TEST_CASE(translate_far_jumps) {
  const std::vector<uint32_t> code = {
      0x7E020281,  // v_mov_b32_e32 v1, 1
      0xBE841F00,  // s_getpc_b64 s[4:5]            (8)
      0x80049004,  // s_add_u32 s4, s4, 16          -> 24
      0x82058005,  // s_addc_u32 s5, s5, 0
      0xBE802004,  // s_setpc_b64 s[4:5]
      0x7E020282,  // v_mov_b32_e32 v1, 2           (skipped)
      0x7E040283,  // v_mov_b32_e32 v2, 3           (24)
      0xBF810000,  // s_endpgm
  };
  const am::shader::rdna2::ProgramScan scan = am::shader::rdna2::scan_program(code);
  CHECK(!scan.indirect && scan.far_jumps.size() == 1 && am::shader::rdna2::far_jump_target(scan, 4) == 6);
  const Result r = run(code);
  if (!r.ran) return;
  bool ok = true;
  for (int l = 0; l < 64 && ok; ++l) ok = r.v(l, 1) == 1 && r.v(l, 2) == 3;
  CHECK(ok);
}

// A backward far jump: s_sub_u32 / s_subb_u32 from the address s_getpc_b64 gives.
TEST_CASE(translate_backward_far_jumps) {
  const std::vector<uint32_t> code = {
      0xBF820002,  // s_branch 2                     (to dword 3)
      0x7E040283,  // v_mov_b32_e32 v2, 3            (dword 1: the far jump's target)
      0xBF810000,  // s_endpgm
      0x7E020281,  // v_mov_b32_e32 v1, 1
      0xBE841F00,  // s_getpc_b64 s[4:5]            (20)
      0x80849004,  // s_sub_u32 s4, s4, 16          -> 4
      0x82858005,  // s_subb_u32 s5, s5, 0
      0xBE802004,  // s_setpc_b64 s[4:5]
      0x7E020282,  // v_mov_b32_e32 v1, 2           (not reached)
      0xBF810000,  // s_endpgm
  };
  const am::shader::rdna2::ProgramScan scan = am::shader::rdna2::scan_program(code);
  CHECK(!scan.indirect && am::shader::rdna2::far_jump_target(scan, 7) == 1);
  const Result r = run(code);
  if (!r.ran) return;
  bool ok = true;
  for (int l = 0; l < 64 && ok; ++l) ok = r.v(l, 1) == 1 && r.v(l, 2) == 3;
  CHECK(ok);
}

// A program that reads a constant table after its instructions through s_getpc_b64 (the
// colour-grading builder 90d680d5's curve segments): its vector loads read the code. A program
// that also uses the address in scalar code is not served (translate.cpp reads_own_code: 868f80d5
// hung the GPU with its table): its loads read memory there, as before (0 in the tests).
TEST_CASE(translate_reads_own_code) {
  std::vector<uint32_t> code = {
      0xBE841F00,              // s_getpc_b64 s[4:5]            (4)
      0x8004FF04, 0x00000034,  // s_add_u32 s4, s4, 52          -> 56: the table
      0x82058005,              // s_addc_u32 s5, s5, 0
      0x36020083,              // v_and_b32_e32 v1, 3, v0
      0x34020282,              // v_lshlrev_b32_e32 v1, 2, v1
      0xDC308000, 0x03040001,  // global_load_dword v3, v1, s[4:5]
      0xBF800000,              // s_nop 0   (scalar form: s_load_dword s6, s[4:5], 0x4 ...)
      0xBF800000,              // s_nop 0
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBF8C3F70,              // s_waitcnt vmcnt(0)
      0x7E080206,              // v_mov_b32_e32 v4, s6
      0xBF810000,              // s_endpgm
      0x11111111, 0x22222222, 0x33333333, 0x44444444,  // the table (dword 14)
  };
  const Result r = run(code);
  if (r.ran) {
    bool ok = true;
    for (uint32_t l = 0; l < 64 && ok; ++l) {
      ok = r.v(l, 3) == 0x11111111u * ((l & 3) + 1);
      if (!ok) std::printf("    lane %u: v3 %08x\n", l, r.v(l, 3));
    }
    CHECK(ok);
  }
  code[8] = 0xF4000182;  // s_load_dword s6, s[4:5], 0x4
  code[9] = 0xFA000004;
  const Result s = run(code);
  if (s.ran) {
    bool ok = true;
    for (uint32_t l = 0; l < 64 && ok; ++l) {
      ok = s.v(l, 3) == 0u && s.v(l, 4) == 0u;
      if (!ok) std::printf("    lane %u: v3 %08x v4 %08x\n", l, s.v(l, 3), s.v(l, 4));
    }
    CHECK(ok);
  }
}

// A wave32 wave-wide OR, as the probe programs (868f80d5 0x35c-0x398) make it: every lane on
// (s_or_saveexec), the lanes that were off give 0 (v_cndmask on the saved mask), three DPP8 ORs
// within 8 lanes, a row mirror, v_permlanex16 from the other row's lane 0, v_readlane of lane 0.
// Lanes 0-15 on, each with its own bit: the OR is 0xffff in both waves of the group.
TEST_CASE(translate_wave32_or_reduction) {
  const Result r = run(
      {
          0x7E4A0281,              // v_mov_b32 v37, 1
          0x34484B00,              // v_lshlrev_b32 v36, v0, v37              (1 << lane)
          0xBEFE03FF, 0x0000FFFF,  // s_mov_b32 exec_lo, 0xffff               (lanes 0-15 on)
          0xBE813DC1,              // s_or_saveexec_b32 s1, -1
          0xD5010002, 0x00064880,  // v_cndmask_b32 v2, 0, v36, s1
          0x380404E9, 0xDE54C102,  // v_or_b32_dpp v2, v2, v2 dpp8
          0x380404E9, 0x93601202,  // v_or_b32_dpp v2, v2, v2 dpp8
          0x380404E9, 0x00092402,  // v_or_b32_dpp v2, v2, v2 dpp8
          0x380404FA, 0xFF094002,  // v_or_b32_dpp v2, v2, v2 row_mirror
          0xD7780003, 0x02010102,  // v_permlanex16_b32 v3, v2, 0, 0
          0x38040503,              // v_or_b32 v2, v3, v2
          0xD7600002, 0x00010102,  // v_readlane_b32 s2, v2, 0
          0x7E080202,              // v_mov_b32 v4, s2
          0xBF810000,              // s_endpgm
      },
      {}, {}, 0, (2u << 1) | (1u << 7), nullptr, true);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 4) == 0xFFFFu;
    if (!ok) std::printf("    lane %u: v4 %08x (v2 %08x v3 %08x)\n", l, r.v(l, 4), r.v(l, 2), r.v(l, 3));
  }
  CHECK(ok);
}

// Packed math with an inline constant (both halves read it) and v_pack_b32_f16's op_sel and neg.
TEST_CASE(translate_packed_constants_and_pack) {
  const Result r = run({
      0x7E0402FF, 0x42003E00,  // v_mov_b32_e32 v2, 0x42003e00                   (3.0, 1.5)
      0xCC104001, 0x1A01E902,  // v_pk_mul_f16 v1, v2, 2.0
      0x7E0602FF, 0x3C00BC00,  // v_mov_b32_e32 v3, 0x3c00bc00                   (1.0, -1.0)
      0xD7111804, 0x02020702,  // v_pack_b32_f16 v4, v2, v3 op_sel:[1,1,0]
      0xD7110005, 0x22020702,  // v_pack_b32_f16 v5, -v2, v3
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 1) == 0x46004200u && r.v(l, 4) == 0x3C004200u && r.v(l, 5) == 0xBC00BE00u;
    if (!ok) std::printf("    lane %u: v1 %08x v4 %08x v5 %08x\n", l, r.v(l, 1), r.v(l, 4), r.v(l, 5));
  }
  CHECK(ok);
}

// Narrow global stores and loads: 16 bits into their half of a dword, read back zero- and
// sign-extended, one byte of them.
TEST_CASE(translate_narrow_global_memory) {
  const uint64_t base = 0x500000000ull;
  std::vector<uint32_t> memory(256, 0);
  const uint64_t buf = base + 0x100;
  memory[0] = static_cast<uint32_t>(buf);
  memory[1] = static_cast<uint32_t>(buf >> 32);
  const Result r = run(
      {
          0xF4040100, 0xFA000000,  // s_load_dwordx2 s[4:5], s[0:1], 0x0
          0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
          0x34020081,              // v_lshlrev_b32_e32 v1, 1, v0
          0x4A0400FF, 0x00008100,  // v_add_nc_u32_e32 v2, 0x8100, v0
          0xDC688000, 0x00040201,  // global_store_short v1, v2, s[4:5]
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0xDC288000, 0x03040001,  // global_load_ushort v3, v1, s[4:5]
          0xDC2C8000, 0x04040001,  // global_load_sshort v4, v1, s[4:5]
          0xDC208001, 0x05040001,  // global_load_ubyte v5, v1, s[4:5] offset:1
          0xBF8C3F70,              // s_waitcnt vmcnt(0)
          0xBF810000,              // s_endpgm
      },
      {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32)}, memory, base);
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 3) == 0x8100u + l && r.v(l, 4) == 0xFFFF8100u + l && r.v(l, 5) == 0x81u;
    if (!ok) std::printf("    lane %u: v3 %08x v4 %08x v5 %08x\n", l, r.v(l, 3), r.v(l, 4), r.v(l, 5));
  }
  CHECK(ok);
  bool stored = r.memory.size() >= 0x60;
  for (uint32_t k = 0; k < 32 && stored; ++k) stored = r.memory[0x40 + k] == ((0x8100u + 2 * k) | (0x8101u + 2 * k) << 16);
  CHECK(stored);
}

// The ray-tracing node test (kBvhHelpers) on hand-made nodes, as the console SDK's "Raytracing
// hardware design" page lays them out. A ray from the origin along +z against an f32 box node
// (children 0x111 at z 10-11, 0x222 at z 2-3, 0x333 off to the side, none): sorted, 0x222 then
// 0x111. A ray from (0.25, 0.25, 0) against triangle 0 of a triangle node ({V0,V1,V2} at z 5,
// clockwise from the origin): t = 5 / 1, I = V0's weight 0.5, J = V2's 0.25 (return mode 1, the
// remap byte 0x8). The same ray against triangle 1 ({V1,V3,V2}, V3 far off) with the 64-bit
// form: a miss, +infinity / 1.
TEST_CASE(translate_bvh_intersect) {
  const uint64_t base = 0x500000000ull;
  std::vector<uint32_t> memory(128, 0);
  const auto put = [&](uint32_t byte, std::initializer_list<float> xs) {
    for (float x : xs) {
      std::memcpy(&memory[byte / 4], &x, 4);
      byte += 4;
    }
  };
  // Node 1 (byte 64): the box node.
  memory[16] = 0x111;
  memory[17] = 0x222;
  memory[18] = 0x333;
  memory[19] = 0xFFFFFFFFu;
  put(64 + 16, {-1, -1, 10, 1, 1, 11});
  put(64 + 40, {-1, -1, 2, 1, 1, 3});
  put(64 + 64, {5, 5, 0, 6, 6, 1});
  // Node 4 (byte 256): the triangle node.
  put(256, {0, 0, 5, 0, 1, 5, 1, 0, 5, 100, 100, 5, 0, 0, 0});
  memory[256 / 4 + 15] = 0x8;
  const std::vector<uint32_t> tsharp = {static_cast<uint32_t>(base >> 8), 0x80000000u, 15, 0x81000000u};
  std::vector<uint32_t> code;
  const auto mov = [&](uint32_t reg, float x) {
    uint32_t bits;
    std::memcpy(&bits, &x, 4);
    code.push_back(0x7E000200u | (reg << 17) | 0xFFu);  // v_mov_b32 v<reg>, literal
    code.push_back(bits);
  };
  const auto movu = [&](uint32_t reg, uint32_t bits) {
    code.push_back(0x7E000200u | (reg << 17) | 0xFFu);
    code.push_back(bits);
  };
  const float inf = std::numeric_limits<float>::infinity();
  movu(1, (1 << 3) | 5);  // node 1, an f32 box
  mov(2, 100);
  mov(3, 0), mov(4, 0), mov(5, 0);
  mov(6, 0), mov(7, 0), mov(8, 1);
  mov(9, inf), mov(10, inf), mov(11, 1);
  code.insert(code.end(), {0xF1989F01u, 0x00000C01u});  // image_bvh_intersect_ray v[12:15], v[1:11], s[0:3]
  movu(1, 4 << 3);  // node 4, triangle 0
  mov(3, 0.25f), mov(4, 0.25f);
  code.insert(code.end(), {0xF1989F01u, 0x00002801u});  // image_bvh_intersect_ray v[40:43], v[1:11], s[0:3]
  movu(20, (4 << 3) | 1), movu(21, 0);  // node 4, triangle 1, a 64-bit pointer
  mov(22, 100);
  mov(23, 0.25f), mov(24, 0.25f), mov(25, 0);
  mov(26, 0), mov(27, 0), mov(28, 1);
  mov(29, inf), mov(30, inf), mov(31, 1);
  code.insert(code.end(), {0xF19C9F01u, 0x00001014u});  // image_bvh64_intersect_ray v[16:19], v[20:31], s[0:3]
  code.insert(code.end(), {0xBF8C3F70u, 0xBF810000u});  // s_waitcnt vmcnt(0); s_endpgm
  const Result r = run(code, tsharp, memory, base, (4u << 1) | (1u << 7));  // four user SGPRs: the T#
  if (!r.ran) return;
  bool ok = true;
  for (uint32_t l = 0; l < 64 && ok; ++l) {
    ok = r.v(l, 12) == 0x222u && r.v(l, 13) == 0x111u && r.v(l, 14) == 0xFFFFFFFFu && r.v(l, 15) == 0xFFFFFFFFu &&
         f(r.v(l, 40)) == 5.0f && f(r.v(l, 41)) == 1.0f && f(r.v(l, 42)) == 0.5f && f(r.v(l, 43)) == 0.25f &&
         r.v(l, 16) == 0x7F800000u && f(r.v(l, 17)) == 1.0f && r.v(l, 18) == 0u && r.v(l, 19) == 0u;
    if (!ok) std::printf("    lane %u: %08x %08x %08x %08x / %g %g %g %g / %08x %08x %08x %08x\n", l, r.v(l, 12), r.v(l, 13),
                         r.v(l, 14), r.v(l, 15), f(r.v(l, 40)), f(r.v(l, 41)), f(r.v(l, 42)), f(r.v(l, 43)), r.v(l, 16),
                         r.v(l, 17), r.v(l, 18), r.v(l, 19));
  }
  CHECK(ok);
}

// Our compiler against DXC on the game's own compute programs: AM_COMPARE=<the pack folder>
// (cache\shaders\pack), AM_COMPARE_EVERY=N (one container in N, default 20), AM_COMPARE_MAX_KIB
// (programs up to this much HLSL, default 512). Each program is translated twice (the structured
// form for DXC, the goto form for ours), run on the same memory of small numbers and user data
// (pointers into that memory), and every register at its end and the memory compared. DXC's
// build runs twice: a program whose two runs differ (atomics racing) is not compared.
// State in AM_COMPARE_STATE (default <pack>\..\compare): done.txt (a line a program: its name
// and result) and running.txt. A program that hangs the GPU resets the device: the test stops,
// and run again it marks that program "hung" and goes on (tools\compare-ours.cmd loops).
TEST_CASE(translate_ours_matches_dxc_on_game_programs) {
  namespace fs = std::filesystem;
  char dir[512] = {};
  if (!GetEnvironmentVariableA("AM_COMPARE", dir, sizeof dir) || !dir[0]) {
    std::printf("    skipped: AM_COMPARE (the pack folder) not set\n");
    return;
  }
  const auto env_num = [](const char* name, uint32_t fallback) {
    char v[32] = {};
    return GetEnvironmentVariableA(name, v, sizeof v) && v[0] ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : fallback;
  };
  const uint32_t every = std::max(1u, env_num("AM_COMPARE_EVERY", 20)), max_kib = env_num("AM_COMPARE_MAX_KIB", 512);
  char state_dir[512] = {};
  const fs::path state = GetEnvironmentVariableA("AM_COMPARE_STATE", state_dir, sizeof state_dir) && state_dir[0]
                             ? fs::path(state_dir)
                             : fs::path(dir).parent_path() / "compare";
  fs::create_directories(state);
  const fs::path done_file = state / "done.txt", running_file = state / "running.txt";
  std::map<std::string, std::string> done;
  {
    std::ifstream in(done_file);
    for (std::string name, result; in >> name >> result;) done[name] = result;
  }
  {
    std::ifstream in(running_file);
    // The program and the build (dxc or ours) that was on the GPU when it reset.
    std::string name, build;
    if (in >> name && !done.count(name)) {
      in >> build;
      const std::string result = build.empty() ? "hung" : "hung-" + build;
      done[name] = result;
      std::ofstream(done_file, std::ios::app) << name << ' ' << result << '\n';
    }
  }
  std::ofstream(running_file, std::ios::trunc).close();
  const auto record = [&](const std::string& name, const char* result) {
    done[name] = result;
    std::ofstream(done_file, std::ios::app) << name << ' ' << result << '\n';
    std::ofstream(running_file, std::ios::trunc).close();
    std::printf("    %s %s\n", name.c_str(), result);
    std::fflush(stdout);
  };
  fs::remove(state / "finished.txt");
  std::vector<fs::path> files;
  for (const auto& e : fs::directory_iterator(dir)) {
    if (e.path().extension() == L".dxbc") files.push_back(e.path());
  }
  std::sort(files.begin(), files.end());
  bool stopped = false;
  for (size_t fi = 0; fi < files.size() && !stopped; fi += every) {
    std::ifstream in(files[fi], std::ios::binary);
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string error;
    const auto c = parse_container(bytes, error);
    const Part* dxil = c ? c->find("DXIL") : nullptr;
    if (!dxil) continue;
    const auto shader = read_console_shader(dxil->data, error);
    if (!shader) continue;
    int index = 0;
    for (const NativeBlob& b : shader->blobs) {
      for (const NativeProgram& p : b.programs) {
        if (stopped) break;
        const std::string name = files[fi].stem().string().substr(0, 16) + "_" + std::to_string(index++);
        if (p.stage != HwStage::Cs || done.count(name)) continue;
        TranslateInput tin;
        const auto code = b.code(p);
        tin.code = {reinterpret_cast<const uint32_t*>(code.data()), code.size() / 4};
        tin.stage = p.stage;
        tin.wave32 = p.wave32;
        tin.vgprs = p.vgprs;
        tin.lds_bytes = p.lds_bytes;
        tin.cs_rsrc2 = p.cs_rsrc2;
        for (int k = 0; k < 3; ++k) tin.cs_threads[k] = p.cs_threads[k];
        Translation td = translate(tin, Binding::Test);
        tin.goto_form = true;
        Translation to = translate(tin, Binding::Test);
        // Random inputs can keep a loop going: both builds stop it early (a few thousand passes,
        // well inside Windows' two seconds before it resets the GPU and the display) and say so
        // in the dump's spare word (byte 1020), so such a run is not compared.
        for (Translation* t : {&td, &to}) {
          const std::pair<std::string, std::string> edits[] = {
              {"#define AM_SPIN_LIMIT 4194304u", "#define AM_SPIN_LIMIT 16384u"},
              {"#define AM_DISPATCH_LIMIT 16777216u", "#define AM_DISPATCH_LIMIT 65536u"},
              {"AM_SPIN_LIMIT) return;", "AM_SPIN_LIMIT) { am_dump.Store(1020u, 1u); return; }"},
              {"AM_DISPATCH_LIMIT) return;", "AM_DISPATCH_LIMIT) { am_dump.Store(1020u, 1u); return; }"}};
          for (const auto& [from, into] : edits) {
            for (size_t at = t->hlsl.find(from); at != std::string::npos; at = t->hlsl.find(from, at + into.size())) {
              t->hlsl.replace(at, from.size(), into);
            }
          }
        }
        if (!td.ok || !to.ok) {
          record(name, "untranslated");
          continue;
        }
        if (td.hlsl.size() > max_kib * 1024u) {
          record(name, "big");
          continue;
        }
        const am::host::CompileResult cd = am::host::compile_hlsl(td.hlsl, td.entry, td.profile);
        if (!cd.ok) {
          record(name, "dxc-refused");
          continue;
        }
        const am::host::CompileResult co = am::test::compile_ours(to.hlsl, to.entry, to.profile);
        if (!co.ok) {
          std::printf("    %s: ours refused: %s\n", name.c_str(), co.messages.substr(0, 300).c_str());
          record(name, "ours-refused");
          continue;
        }
        // Inputs: small numbers (so loops that count with them end) and small floats; user SGPR
        // pairs that point into the memory (as descriptor tables do).
        constexpr uint64_t kBase = 0x100000000ull;
        constexpr uint32_t kMemoryDwords = 1u << 16;
        std::mt19937 rng(static_cast<uint32_t>(fi * 131 + index));
        std::vector<uint32_t> memory(kMemoryDwords);
        for (size_t k = 0; k < memory.size(); ++k) {
          if (k & 1) {
            const float x = static_cast<float>(rng() % 1000) / 250.0f - 2.0f;
            std::memcpy(&memory[k], &x, 4);
          } else {
            memory[k] = rng() % 64;
          }
        }
        std::vector<uint32_t> args(36, 0);
        for (int i = 0; i < 32; i += 2) {
          args[i] = static_cast<uint32_t>(kBase) + ((rng() % (kMemoryDwords * 4 - 4096)) & ~63u);
          args[i + 1] = static_cast<uint32_t>(kBase >> 32);
        }
        args[32] = static_cast<uint32_t>(kBase);
        args[33] = static_cast<uint32_t>(kBase >> 32);
        const uint32_t threads = std::max(1u, p.cs_threads[0]) * std::max(1u, p.cs_threads[1]) * std::max(1u, p.cs_threads[2]);
        const size_t dump_d = kDumpLanes / 4 + static_cast<size_t>(threads) * td.vgpr_count;
        const size_t dump_o = kDumpLanes / 4 + static_cast<size_t>(threads) * to.vgpr_count;
        std::ofstream(running_file, std::ios::trunc) << name << " dxc\n";
        const am::test::GpuRun d1 = am::test::run_compute(cd.dxil, 1, args, memory, dump_d);
        const am::test::GpuRun d2 = d1.ran ? am::test::run_compute(cd.dxil, 1, args, memory, dump_d) : am::test::GpuRun{};
        std::ofstream(running_file, std::ios::trunc) << name << " ours\n";
        const am::test::GpuRun o = d2.ran ? am::test::run_compute(co.dxil, 1, args, memory, dump_o) : am::test::GpuRun{};
        if (!d1.ran || !d2.ran || !o.ran) {
          const std::string why = !d1.ran ? d1.why : !d2.ran ? d2.why : o.why;
          std::printf("    %s: not run (%s): %s\n", name.c_str(), !d1.ran || !d2.ran ? "DXC's" : "ours", why.c_str());
          if (why.find("did not finish") != std::string::npos || why.find("0x887A0005") != std::string::npos) {
            // The device is gone for this process: stop; the next run marks this program hung.
            std::printf("    stopped: the GPU was reset; run again to go on\n");
            stopped = true;
            break;
          }
          record(name, "not-run");
          continue;
        }
        if (d1.dump != d2.dump || d1.memory != d2.memory) {
          record(name, "racing");
          continue;
        }
        if (d1.dump.size() > 255 && o.dump.size() > 255 && (d1.dump[255] == 1u || o.dump[255] == 1u)) {
          record(name, d1.dump[255] == 1u && o.dump[255] == 1u ? "runaway" : d1.dump[255] == 1u ? "runaway-dxc" : "runaway-ours");
          continue;
        }
        const bool comparable = td.vgpr_count == to.vgpr_count;
        if (comparable && o.dump == d1.dump && o.memory == d1.memory) {
          record(name, "same");
          continue;
        }
        // Not bit-equal: close as floats (DXC may fuse and reorder float arithmetic)?
        size_t bad = 0, first = ~size_t(0);
        const auto close_enough = [](uint32_t a, uint32_t b) {
          if (a == b) return true;
          float x, y;
          std::memcpy(&x, &a, 4);
          std::memcpy(&y, &b, 4);
          if (std::isnan(x) && std::isnan(y)) return true;
          return std::isfinite(x) && std::isfinite(y) && std::fabs(x - y) <= 1e-4f * std::max({1.0f, std::fabs(x), std::fabs(y)});
        };
        const auto scan = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& bb, size_t offset) {
          for (size_t k = 0; k < std::min(a.size(), bb.size()); ++k) {
            if (!close_enough(a[k], bb[k]) && !bad++) first = offset + k;
          }
        };
        if (comparable) scan(d1.dump, o.dump, 0);
        scan(d1.memory, o.memory, 1u << 30);
        if (bad == 0 && comparable) {
          record(name, "close");
        } else {
          std::printf("    %s: %s%zu dwords differ (first: %s %zu)\n", name.c_str(), comparable ? "" : "VGPR counts differ; ", bad,
                      first >= (1u << 30) ? "memory" : "dump", first >= (1u << 30) ? first - (1u << 30) : first);
          record(name, "differ");
        }
      }
    }
  }
  std::map<std::string, uint32_t> totals;
  for (const auto& [name, result] : done) ++totals[result];
  std::printf("    %s; compute programs so far (1 container in %u):", stopped ? "stopped" : "finished", every);
  for (const auto& [result, n] : totals) std::printf(" %s %u,", result.c_str(), n);
  std::printf(" (state in %s)\n", state.string().c_str());
  if (!stopped) {
    std::printf("    compare: all done\n");
    std::ofstream(state / "finished.txt") << "done\n";
  }
  CHECK(!totals.count("differ") && !totals.count("ours-refused"));
}

// LDS kept across a loop (and, with AM_SPLIT, across parts and rounds: each part that uses it
// copies the group's LDS in and out of the scratch buffer): lds[lane] = lane, five times + 1.
TEST_CASE(translate_lds_across_a_loop) {
  const Result r = run({
      0x34020082,              // v_lshlrev_b32 v1, 2, v0
      0xD8340000, 0x00000001,  // ds_write_b32 v1, v0                 lds[lane] = lane
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBE800380,              // s_mov_b32 s0, 0
      0xD8D80000, 0x03000001,  // ds_read_b32 v3, v1                  (loop)
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0x4A060681,              // v_add_nc_u32 v3, 1, v3
      0xD8340000, 0x00000301,  // ds_write_b32 v1, v3
      0x80008100,              // s_add_u32 s0, s0, 1
      0xBF0A8500,              // s_cmp_lt_u32 s0, 5
      0xBF85FFF7,              // s_cbranch_scc1 -9
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xD8D80000, 0x04000001,  // ds_read_b32 v4, v1
      0xBF8CC07F,              // s_waitcnt lgkmcnt(0)
      0xBF810000,              // s_endpgm
  });
  if (!r.ran) return;
  CHECK(r.s(0) == 5);
  uint32_t wrong = 0;
  for (uint32_t l = 0; l < 64; ++l) wrong += r.v(static_cast<int>(l), 4) != l + 5;
  if (wrong) std::printf("    %u lanes wrong (lane 1: %u)\n", wrong, r.v(1, 4));
  CHECK(wrong == 0);
}

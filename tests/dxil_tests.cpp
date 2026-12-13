// Our own DXIL: modules written by the translator (shader/dxil), made into signed containers by
// DXC's assembler and validator, run on the host GPU.

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <cstring>
#include <string>
#include <vector>

#include "dxil_compile.h"
#include "gpu_runner.h"
#include "host/dxc_compile.h"
#include "shader/container.h"
#include "shader/dxil/dxil.h"
#include "shader/dxil/hlsl.h"
#include "test.h"

namespace {

// The LLVM bitcode inside a DXIL container's DXIL part (after its 24-byte program header).
std::vector<uint8_t> bitcode_of(const std::vector<uint8_t>& container) {
  std::string error;
  const auto c = am::shader::parse_container(container, error);
  const am::shader::Part* part = c ? c->find("DXIL") : nullptr;
  if (!part || part->data.size() < 24) return {};
  uint32_t offset = 0, size = 0;
  std::memcpy(&offset, part->data.data() + 16, 4);  // DxilBitcodeHeader: magic, version, offset, size
  std::memcpy(&size, part->data.data() + 20, 4);
  const size_t at = 8 + offset;
  if (at + size > part->data.size()) return {};
  return std::vector<uint8_t>(part->data.begin() + static_cast<std::ptrdiff_t>(at), part->data.begin() + static_cast<std::ptrdiff_t>(at + size));
}

// Our module into a signed container. When the validator computes other shader flags than ours,
// takes its flags and says so (the flags are worked out in Module::finish).
am::host::CompileResult assemble(am::shader::dxil::Module& m) {
  std::string error;
  if (!m.finish(error)) {
    am::host::CompileResult r;
    r.messages = error;
    return r;
  }
  const std::vector<uint8_t> bitcode = am::shader::dxil::write_bitcode(m);
  char dump[512];
  if (GetEnvironmentVariableA("AM_DXIL_DUMP", dump, sizeof dump)) {  // our bitcode, for llvm-bcanalyzer
    std::ofstream(dump, std::ios::binary).write(reinterpret_cast<const char*>(bitcode.data()), static_cast<std::streamsize>(bitcode.size()));
  }
  am::host::CompileResult r = am::host::assemble_dxil(bitcode);
  uint64_t flags = 0;
  if (!r.ok && am::shader::dxil::validator_flags(r.messages, flags)) {
    std::printf("    the validator wants flags 0x%llx (ours 0x%llx)\n", static_cast<unsigned long long>(flags),
                static_cast<unsigned long long>(m.shader_flags()));
    m.set_flags(flags);
    r = am::host::assemble_dxil(am::shader::dxil::write_bitcode(m));
  }
  return r;
}

uint32_t collatz_steps(uint32_t x) {
  uint32_t n = 0;
  while (x != 1u) {
    x = (x & 1u) ? 3u * x + 1u : x >> 1;
    ++n;
  }
  return n;
}

}  // namespace

// DXC's assembler makes a signed container from a module: with LLVM IR text (if it parses it)
// and with bitcode.
TEST_CASE(dxil_assembler_makes_containers) {
  using namespace am;
  std::string why;
  if (!host::dxc_available(&why)) return;
  const host::CompileResult c = host::compile_hlsl(
      "RWByteAddressBuffer o : register(u0);\n[numthreads(64, 1, 1)] void main(uint i : SV_GroupIndex) { o.Store(i * 4, i * 3u); }\n",
      "main", "cs_6_6");
  CHECK(c.ok);
  if (!c.ok) return;
  const std::vector<uint8_t> bitcode = bitcode_of(c.dxil);
  CHECK(!bitcode.empty());
  const host::CompileResult from_bitcode = host::assemble_dxil(bitcode);
  std::printf("    from bitcode: %s (%zu bytes) %s\n", from_bitcode.ok ? "ok" : "failed", from_bitcode.dxil.size(),
              from_bitcode.messages.substr(0, 300).c_str());
  CHECK(from_bitcode.ok);
  const char* text =
      "target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"\n"
      "target triple = \"dxil-ms-dx\"\n";
  const host::CompileResult from_text = host::assemble_dxil(std::vector<uint8_t>(text, text + std::strlen(text)));
  std::printf("    from text: %s %s\n", from_text.ok ? "ok" : "failed", from_text.messages.substr(0, 300).c_str());
}

// A program built in our own DXIL, with branches HLSL would have had to nest: a loop whose body
// is an if/else, registers as variables (made SSA by the module), memory through a bound raw
// buffer and a constant buffer. Runs on the GPU and is checked against the CPU.
TEST_CASE(dxil_own_module_runs_on_the_gpu) {
  using namespace am::shader::dxil;
  std::string why;
  if (!am::host::dxc_available(&why)) return;
  Module m;
  m.set_compute(64, 1, 1);
  const uint32_t X = m.variable(m.i32()), S = m.variable(m.i32());
  const Block head = m.block(), body = m.block(), odd = m.block(), even = m.block(), latch = m.block(), done = m.block();
  m.at(0);
  const Value cb = m.bind_cbuffer(0, 0, 80);
  const Value mem = m.bind_raw_buffer(ResourceClass::Uav, 0, 0);
  const Value off = m.shl(m.thread_id(0), m.u32(2));
  const Value x0 = m.extract(m.raw_load(m.i32(), mem, off, 1, 4), 0);
  m.write(X, m.add(x0, m.extract(m.cbuffer_row(cb, m.u32(0)), 1)));
  m.write(S, m.u32(0));
  m.br(head);
  m.at(head);
  m.cond_br(m.cmp(Pred::IEq, m.read(X), m.u32(1)), done, body);
  m.at(body);
  m.cond_br(m.cmp(Pred::INe, m.and_(m.read(X), m.u32(1)), m.u32(0)), odd, even);
  m.at(odd);
  m.write(X, m.add(m.mul(m.read(X), m.u32(3)), m.u32(1)));
  m.br(latch);
  m.at(even);
  m.write(X, m.lshr(m.read(X), m.u32(1)));
  m.br(latch);
  m.at(latch);
  m.write(S, m.add(m.read(S), m.u32(1)));
  m.br(head);
  m.at(done);
  m.raw_store(mem, off, {m.read(S)}, 4);
  m.ret();

  const am::host::CompileResult c = assemble(m);
  std::printf("    our module: %s (%zu bytes of container) %s\n", c.ok ? "ok" : "refused", c.dxil.size(),
              c.messages.substr(0, 600).c_str());
  std::fflush(stdout);
  CHECK(c.ok);
  if (!c.ok) return;
  constexpr uint32_t kThreads = 256, kAdd = 5;
  std::vector<uint32_t> memory(kThreads), args(40, 0);
  for (uint32_t i = 0; i < kThreads; ++i) memory[i] = i + 1;
  args[1] = kAdd;  // row 0, .y
  const am::test::GpuRun g = am::test::run_compute(c.dxil, kThreads / 64, args, memory, 64);
  if (!g.ran) {
    std::printf("    not run: %s\n", g.why.c_str());
    return;
  }
  uint32_t wrong = 0;
  for (uint32_t i = 0; i < kThreads; ++i) wrong += g.memory[i] != collatz_steps(i + 1 + kAdd);
  std::printf("    %u of %u threads wrong (thread 0: %u, wanted %u)\n", wrong, kThreads, g.memory[0], collatz_steps(1 + kAdd));
  CHECK(wrong == 0);
}

// The lift's one-row layout (lift.cpp, kLinearLanesHint): a group of 4 x 8 threads declared as
// one row of 32, x and y from the flat index, holds them in its lanes as the console's waves do
// (lane = x + 4 y, a quad four lanes of a row): QuadReadAcrossX / Y / Diagonal read x ^ 1, x ^ 2,
// x ^ 3 of the same row and lane 5 is thread (1, 1). The same group declared 4 x 8 is printed
// beside it: D3D12 makes its quads 2 x 2 (AMD's driver places its lanes so).
TEST_CASE(dxil_one_row_group_keeps_the_consoles_lanes) {
  using namespace am::shader::dxil;
  std::string why;
  if (!am::host::dxc_available(&why)) return;
  for (int rows = 0; rows < 2; ++rows) {  // one row (the lift's), then the group as declared
    Module m;
    if (rows == 0) m.set_compute(32, 1, 1, 32);
    else m.set_compute(4, 8, 1, 32);
    m.at(0);
    m.bind_cbuffer(0, 0, 80);
    const Value mem = m.bind_raw_buffer(ResourceClass::Uav, 0, 0);
    const Value flat = rows == 0 ? m.thread_id_in_group(0) : m.flat_thread_id_in_group();
    const Value x = rows == 0 ? m.bin(Bin::URem, flat, m.u32(4)) : m.thread_id_in_group(0);
    const Value y = rows == 0 ? m.bin(Bin::UDiv, flat, m.u32(4)) : m.thread_id_in_group(1);
    const Value me = m.add(x, m.mul(y, m.u32(100)));
    const Value lane = m.dx_call(111, "waveGetLaneIndex", kNone, m.i32(), {}, Attr::ReadOnly, {});
    std::vector<Value> out = {lane};
    for (uint8_t k = 0; k < 3; ++k) out.push_back(m.dx_call(123, "quadOp", m.i32(), m.i32(), {m.i32(), m.i8()}, Attr::None, {me, m.u8(k)}));
    out.push_back(m.dx_call(117, "waveReadLaneAt", m.i32(), m.i32(), {m.i32(), m.i32()}, Attr::None, {me, m.u32(5)}));
    const Value at = m.mul(flat, m.u32(20));
    m.raw_store(mem, at, {out[0], out[1], out[2], out[3]}, 4);
    m.raw_store(mem, m.add(at, m.u32(16)), {out[4]}, 4);
    m.ret();
    const am::host::CompileResult c = assemble(m);
    if (!c.ok) std::printf("    rows %d: refused %s\n", rows, c.messages.substr(0, 600).c_str());
    CHECK(c.ok);
    if (!c.ok) return;
    const am::test::GpuRun g = am::test::run_compute(c.dxil, 1, std::vector<uint32_t>(40, 0), std::vector<uint32_t>(32 * 5, 0), 64);
    if (!g.ran) {
      std::printf("    not run: %s\n", g.why.c_str());
      return;
    }
    uint32_t unlike = 0;
    for (uint32_t t = 0; t < 32; ++t) {
      const uint32_t tx = t % 4, ty = t / 4, want[5] = {t, (tx ^ 1) + 100 * ty, (tx ^ 2) + 100 * ty, (tx ^ 3) + 100 * ty, 101};
      for (uint32_t k = 0; k < 5; ++k) unlike += g.memory[t * 5 + k] != want[k];
    }
    std::printf("    %s: %u of 160 values unlike the console's (thread 2: lane %u, across Y %u)\n", rows == 0 ? "one row of 32" : "4 x 8 as declared", unlike,
                g.memory[2 * 5], g.memory[2 * 5 + 2]);
    if (rows == 0) CHECK(unlike == 0);
  }
}

// HLSL compiled by our own compiler (shader/dxil/hlsl.h): a macro, a helper inlined, a loop, an
// if/else and a goto, through the tests' bindings. Checked against the CPU.
TEST_CASE(dxil_hlsl_subset_runs_on_the_gpu) {
  using namespace am::shader::dxil;
  std::string why;
  if (!am::host::dxc_available(&why)) return;
  const char* src = R"(
cbuffer am_args : register(b0) { uint4 am_user[8]; uint2 am_base; uint2 am_pad; };
RWByteAddressBuffer am_memory : register(u0);
#define AM_STEP(x) select(((x) & 1u) != 0u, 3u * (x) + 1u, (x) >> 1)
uint am_steps(uint x) {
  uint n = 0u;
  [loop] for (; x != 1u; ++n) x = AM_STEP(x);
  return n;
}
[numthreads(64, 1, 1)]
[WaveSize(64)]
void main(uint3 am_tid : SV_GroupThreadID, uint3 am_gid : SV_GroupID, uint am_flat : SV_GroupIndex) {
  uint i = am_gid.x * 64u + am_flat;
  uint x = am_memory.Load(i * 4u) + am_user[0].y;
  uint r = am_steps(x);
  if (r > 100u) r = 100u + (r & 1u);
  else { r += 0u; }
  am_memory.Store(i * 4u, r);
  goto am_done;
  am_memory.Store(i * 4u, 0u);
am_done:
  return;
}
)";
  Module m;
  std::string error;
  const bool compiled = compile_hlsl(src, "main", m, error);
  std::printf("    compiled: %s %s\n", compiled ? "yes" : "no", error.c_str());
  CHECK(compiled);
  if (!compiled) return;
  const am::host::CompileResult c = assemble(m);
  std::printf("    container: %s (%zu bytes) %s\n", c.ok ? "ok" : "refused", c.dxil.size(), c.messages.substr(0, 600).c_str());
  std::fflush(stdout);
  CHECK(c.ok);
  if (!c.ok) return;
  constexpr uint32_t kThreads = 256, kAdd = 3;
  std::vector<uint32_t> memory(kThreads), args(40, 0);
  for (uint32_t i = 0; i < kThreads; ++i) memory[i] = i + 1;
  args[1] = kAdd;
  const am::test::GpuRun g = am::test::run_compute(c.dxil, kThreads / 64, args, memory, 64);
  if (!g.ran) {
    std::printf("    not run: %s\n", g.why.c_str());
    return;
  }
  uint32_t wrong = 0;
  for (uint32_t i = 0; i < kThreads; ++i) {
    uint32_t want = collatz_steps(i + 1 + kAdd);
    if (want > 100) want = 100 + (want & 1);
    wrong += g.memory[i] != want;
  }
  std::printf("    %u of %u threads wrong\n", wrong, kThreads);
  CHECK(wrong == 0);
}

namespace {

// A random program for the flatten's test (shader/dxil/flatten.cpp), run on the GPU and the CPU
// alike: registers as variables; an outer loop whose body holds an inner loop; two-way branches
// and switches forward between the bodies' blocks; breaks out of one loop or both (some programs
// only leave their loops at the latches, so the exit reads the header's values themselves); and
// values of each type a variable holds (i32, f32, i1, i64). Copies make two registers hold one
// value, so a loop's exit can read a header's value its latch has already replaced (the lost copy).
constexpr int kFlatRegs = 6;
constexpr uint32_t kFlatStride = 16;  // dwords a thread: its registers in, every variable out

struct FlatOp {
  uint8_t kind, a, b, c;
  uint32_t k;
};
struct FlatBlock {
  enum End : uint8_t { Jump, Cond, Switch, InnerLatch, OuterLatch, Exit };
  std::vector<FlatOp> ops;
  End end = Jump;
  uint8_t reg = 0, bit = 0;  // Cond: (r[reg] >> bit) & 1 (or the flag); Switch: r[reg] & 3
  bool flag = false;
  std::vector<int> to;  // Jump: 1; Cond: taken, not; Switch: cases 0, 1, 2, default; latch: back, out
};

struct FlatRng {
  uint64_t s;
  uint32_t next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return static_cast<uint32_t>(s >> 11);
  }
  uint32_t below(uint32_t n) { return next() % n; }
};

std::vector<FlatBlock> flat_program(uint32_t seed) {
  FlatRng g{0x9E3779B97F4A7C15ull ^ (uint64_t{seed} * 0xD1B54A32D192ED03ull)};
  for (int i = 0; i < 4; ++i) g.next();
  const int k1 = 3 + static_cast<int>(g.below(10)), m = 2 + static_cast<int>(g.below(7)), k2 = 3 + static_cast<int>(g.below(10));
  const bool breaks = seed & 1;
  // 0 entry, 1 the outer header, part 1, the inner header, the inner body, the inner latch,
  // part 2, the outer latch, the exit.
  const int H = 1, P1 = 2, IH = P1 + k1, I0 = IH + 1, IL = I0 + m, P2 = IL + 1, L = P2 + k2, X = L + 1;
  std::vector<FlatBlock> b(X + 1);
  const auto ops = [&](FlatBlock& x) {
    for (uint32_t n = 1 + g.below(4); n--;) {
      FlatOp o{static_cast<uint8_t>(g.below(12)), static_cast<uint8_t>(g.below(kFlatRegs)), static_cast<uint8_t>(g.below(kFlatRegs)),
               static_cast<uint8_t>(g.below(kFlatRegs)), g.next()};
      x.ops.push_back(o);
    }
  };
  // A forward end among `targets` (distinct; a jump where there are too few).
  const auto end = [&](FlatBlock& x, std::vector<int> targets) {
    for (size_t i = targets.size(); i > 1; --i) std::swap(targets[i - 1], targets[g.below(static_cast<uint32_t>(i))]);
    const uint32_t r = g.below(20);
    x.reg = static_cast<uint8_t>(g.below(kFlatRegs));
    x.bit = static_cast<uint8_t>(g.below(32));
    x.flag = g.below(4) == 0;
    if (r < 4 && targets.size() >= 4) {
      x.end = FlatBlock::Switch;
      x.to.assign(targets.begin(), targets.begin() + 4);
    } else if (r < 16 && targets.size() >= 2) {
      x.end = FlatBlock::Cond;
      x.to.assign(targets.begin(), targets.begin() + 2);
    } else {
      x.end = FlatBlock::Jump;
      x.to = {targets[0]};
    }
  };
  b[0].end = FlatBlock::Jump;
  b[0].to = {H};
  // The outer level's nodes in order: part 1, the inner loop (by its header), part 2, the latch.
  std::vector<int> outer;
  for (int i = P1; i < IH; ++i) outer.push_back(i);
  outer.push_back(IH);
  for (int i = P2; i < L; ++i) outer.push_back(i);
  outer.push_back(L);
  const auto later_outer = [&](int from) {  // outer nodes after `from` (H: all)
    std::vector<int> t;
    bool after = from == H;
    for (int n : outer) {
      if (after) t.push_back(n);
      if (n == from) after = true;
    }
    if (breaks) t.push_back(X);
    return t;
  };
  ops(b[H]);
  end(b[H], later_outer(H));
  // The header enters the body at its first block (else the optimizer may leave no join to flatten).
  if (const auto p = std::find(b[H].to.begin(), b[H].to.end(), P1); p != b[H].to.end()) {
    std::iter_swap(b[H].to.begin(), p);
  } else {
    b[H].to[0] = P1;
  }
  for (int i = P1; i < IH; ++i) {
    ops(b[i]);
    end(b[i], later_outer(i));
  }
  for (int i = P2; i < L; ++i) {
    ops(b[i]);
    end(b[i], later_outer(i));
  }
  // The inner loop: forward in its body, to its latch, or out to part 2, the outer latch (the exit).
  std::vector<int> out_of_inner;
  for (int i = P2; i <= L; ++i) out_of_inner.push_back(i);
  if (breaks) out_of_inner.push_back(X);
  for (int i = IH; i < IL; ++i) {
    ops(b[i]);
    std::vector<int> t;
    for (int j = (i == IH ? I0 : i + 1); j <= IL; ++j) t.push_back(j);
    if (breaks || i == IH) t.insert(t.end(), out_of_inner.begin(), out_of_inner.end());
    end(b[i], t);
  }
  ops(b[IL]);
  b[IL].end = FlatBlock::InnerLatch;
  b[IL].to = {IH, P2};
  ops(b[L]);
  b[L].end = FlatBlock::OuterLatch;
  b[L].to = {H, X};
  b[X].end = FlatBlock::Exit;
  return b;
}

// The lost copy, made sure of: the header copies r0 into r1 and switches to three arms or the
// latch (a switch: the optimizer makes no selects of it); the latch changes r0 and goes back or out;
// the exit reads r1, the header's own value of r0, after the latch has left the next value for
// the header.
std::vector<FlatBlock> flat_lost_copy() {
  std::vector<FlatBlock> b(7);
  b[0].to = {1};
  b[1].ops = {{10, 1, 0, 0, 0}};  // r1 = r0
  b[1].end = FlatBlock::Switch;
  b[1].reg = 2;
  b[1].to = {2, 3, 4, 5};
  b[2].ops = {{0, 2, 2, 3, 0}};  // r2 = r2 + r3
  b[3].ops = {{1, 2, 2, 3, 1}};  // r2 = r2 ^ (r3 << 1)
  b[4].ops = {{0, 5, 5, 2, 0}};  // r5 = r5 + r2
  b[2].to = b[3].to = b[4].to = {5};
  b[5].ops = {{0, 0, 0, 4, 0}};  // r0 = r0 + r4
  b[5].end = FlatBlock::OuterLatch;
  b[5].to = {1, 6};
  b[6].end = FlatBlock::Exit;
  return b;
}

struct FlatState {
  uint32_t r[kFlatRegs];
  float f;
  bool flag;
  uint64_t w;
  uint32_t c, d, lim;
};

FlatState flat_start(const uint32_t* in) {
  FlatState s{};
  for (int k = 0; k < kFlatRegs; ++k) s.r[k] = in[k];
  s.f = static_cast<float>(s.r[0] & 0xFFFu);
  s.flag = (s.r[1] & 1u) != 0;
  s.w = s.r[2];
  s.lim = (s.r[3] & 7u) + 1u;
  return s;
}

void flat_run_cpu(const std::vector<FlatBlock>& prog, const uint32_t* in, uint32_t* out) {
  FlatState s = flat_start(in);
  for (int at = 0;;) {
    const FlatBlock& x = prog[static_cast<size_t>(at)];
    for (const FlatOp& o : x.ops) {
      uint32_t* r = s.r;
      switch (o.kind) {
        case 0: r[o.a] = r[o.b] + r[o.c]; break;
        case 1: r[o.a] = r[o.b] ^ (r[o.c] << (o.k & 15u)); break;
        case 2: r[o.a] = r[o.b] * (o.k | 1u) + (o.k >> 16); break;
        case 3: r[o.a] = s.flag ? r[o.b] : r[o.c]; break;
        case 4: s.flag = r[o.a] < r[o.b]; break;
        case 5: s.f = s.f + static_cast<float>(r[o.a] & 0xFFFu); break;
        case 6: r[o.a] ^= static_cast<uint32_t>(s.f); break;
        case 7: s.w = s.w * (uint64_t{r[o.a] | 1u}) + r[o.b]; break;
        case 8: r[o.a] = static_cast<uint32_t>(s.w >> 32) + static_cast<uint32_t>(s.w); break;
        case 9: r[o.a] = r[o.b] >> (o.k & 31u); break;
        default: r[o.a] = r[o.b]; break;  // a copy: two registers, one value
      }
    }
    const bool cond = x.flag ? s.flag : ((s.r[x.reg] >> x.bit) & 1u) != 0;
    switch (x.end) {
      case FlatBlock::Jump: at = x.to[0]; break;
      case FlatBlock::Cond: at = cond ? x.to[0] : x.to[1]; break;
      case FlatBlock::Switch: at = x.to[s.r[x.reg] & 3u]; break;
      case FlatBlock::InnerLatch: s.d += 1; at = (s.d & 3u) != 0 ? x.to[0] : x.to[1]; break;
      case FlatBlock::OuterLatch: s.c += 1; at = s.c < s.lim ? x.to[0] : x.to[1]; break;
      case FlatBlock::Exit: {
        for (int k = 0; k < kFlatRegs; ++k) out[k] = s.r[k];
        std::memcpy(&out[6], &s.f, 4);
        out[7] = s.flag ? 1u : 0u;
        out[8] = static_cast<uint32_t>(s.w);
        out[9] = static_cast<uint32_t>(s.w >> 32);
        out[10] = s.c;
        out[11] = s.d;
        return;
      }
    }
  }
}

void flat_build(am::shader::dxil::Module& m, const std::vector<FlatBlock>& prog) {
  using namespace am::shader::dxil;
  m.set_compute(64, 1, 1);
  uint32_t R[kFlatRegs];
  for (uint32_t& v : R) v = m.variable(m.i32());
  const uint32_t F = m.variable(m.f32()), B = m.variable(m.i1()), W = m.variable(m.i64());
  const uint32_t C = m.variable(m.i32()), D = m.variable(m.i32()), LIM = m.variable(m.i32());
  std::vector<Block> blk(prog.size(), 0);
  for (size_t i = 1; i < prog.size(); ++i) blk[i] = m.block();
  m.at(0);
  const Value mem = m.bind_raw_buffer(ResourceClass::Uav, 0, 0);
  const Value base = m.mul(m.thread_id(0), m.u32(kFlatStride * 4));
  const auto at = [&](uint32_t k) { return m.add(base, m.u32(4 * k)); };
  for (int k = 0; k < kFlatRegs; ++k) m.write(R[k], m.extract(m.raw_load(m.i32(), mem, at(k), 1, 4), 0));
  m.write(F, m.cast(Cast::UiToFp, m.and_(m.read(R[0]), m.u32(0xFFF)), m.f32()));
  m.write(B, m.cmp(Pred::INe, m.and_(m.read(R[1]), m.u32(1)), m.u32(0)));
  m.write(W, m.cast(Cast::ZExt, m.read(R[2]), m.i64()));
  m.write(LIM, m.add(m.and_(m.read(R[3]), m.u32(7)), m.u32(1)));
  m.write(C, m.u32(0));
  m.write(D, m.u32(0));
  for (size_t i = 0; i < prog.size(); ++i) {
    const FlatBlock& x = prog[i];
    m.at(blk[i]);
    for (const FlatOp& o : x.ops) {
      const auto r = [&](uint8_t k) { return m.read(R[k]); };
      switch (o.kind) {
        case 0: m.write(R[o.a], m.add(r(o.b), r(o.c))); break;
        case 1: m.write(R[o.a], m.xor_(r(o.b), m.shl(r(o.c), m.u32(o.k & 15u)))); break;
        case 2: m.write(R[o.a], m.add(m.mul(r(o.b), m.u32(o.k | 1u)), m.u32(o.k >> 16))); break;
        case 3: m.write(R[o.a], m.select(m.read(B), r(o.b), r(o.c))); break;
        case 4: m.write(B, m.cmp(Pred::IUlt, r(o.a), r(o.b))); break;
        case 5: m.write(F, m.add(m.read(F), m.cast(Cast::UiToFp, m.and_(r(o.a), m.u32(0xFFF)), m.f32()))); break;
        case 6: m.write(R[o.a], m.xor_(r(o.a), m.cast(Cast::FpToUi, m.read(F), m.i32()))); break;
        case 7:
          m.write(W, m.add(m.mul(m.read(W), m.cast(Cast::ZExt, m.or_(r(o.a), m.u32(1)), m.i64())), m.cast(Cast::ZExt, r(o.b), m.i64())));
          break;
        case 8:
          m.write(R[o.a], m.add(m.cast(Cast::Trunc, m.lshr(m.read(W), m.u64(32)), m.i32()), m.cast(Cast::Trunc, m.read(W), m.i32())));
          break;
        case 9: m.write(R[o.a], m.lshr(r(o.b), m.u32(o.k & 31u))); break;
        default: m.write(R[o.a], r(o.b)); break;
      }
    }
    const auto cond = [&]() {
      if (x.flag) return m.read(B);
      return m.cmp(Pred::INe, m.and_(m.lshr(m.read(R[x.reg]), m.u32(x.bit)), m.u32(1)), m.u32(0));
    };
    switch (x.end) {
      case FlatBlock::Jump: m.br(blk[x.to[0]]); break;
      case FlatBlock::Cond: m.cond_br(cond(), blk[x.to[0]], blk[x.to[1]]); break;
      case FlatBlock::Switch:
        m.switch_(m.and_(m.read(R[x.reg]), m.u32(3)), blk[x.to[3]], {{0, blk[x.to[0]]}, {1, blk[x.to[1]]}, {2, blk[x.to[2]]}});
        break;
      case FlatBlock::InnerLatch: {
        const Value d = m.add(m.read(D), m.u32(1));
        m.write(D, d);
        m.cond_br(m.cmp(Pred::INe, m.and_(d, m.u32(3)), m.u32(0)), blk[x.to[0]], blk[x.to[1]]);
        break;
      }
      case FlatBlock::OuterLatch: {
        const Value c = m.add(m.read(C), m.u32(1));
        m.write(C, c);
        m.cond_br(m.cmp(Pred::IUlt, c, m.read(LIM)), blk[x.to[0]], blk[x.to[1]]);
        break;
      }
      case FlatBlock::Exit: {
        for (int k = 0; k < kFlatRegs; ++k) m.raw_store(mem, at(k), {m.read(R[k])}, 4);
        m.raw_store(mem, at(6), {m.bitcast(m.read(F), m.i32())}, 4);
        m.raw_store(mem, at(7), {m.cast(Cast::ZExt, m.read(B), m.i32())}, 4);
        m.raw_store(mem, at(8), {m.cast(Cast::Trunc, m.read(W), m.i32())}, 4);
        m.raw_store(mem, at(9), {m.cast(Cast::Trunc, m.lshr(m.read(W), m.u64(32)), m.i32())}, 4);
        m.raw_store(mem, at(10), {m.read(C)}, 4);
        m.raw_store(mem, at(11), {m.read(D)}, 4);
        m.ret();
        break;
      }
    }
  }
}

}  // namespace

// The flatten (shader/dxil/flatten.cpp) keeps what every lane computes: random programs with
// loops, forward branches, switches and breaks, flattened at every join (AMERICAS_FLATTEN_JOINS=2,
// so every level is rewritten) and run on the GPU, each lane against the CPU; unflattened and in
// the lift's PC form (DXC's layout, chains kept, branch hints, ray queries) too. Lanes of a wave
// take different paths and leave the loops after different counts. A last program holds the lost
// copy (flat_lost_copy), which the random ones need not reach.
TEST_CASE(dxil_flatten_keeps_every_lanes_results) {
  using namespace am::shader::dxil;
  std::string why;
  if (!am::host::dxc_available(&why)) return;
  char kept[32] = {};
  const bool had = GetEnvironmentVariableA("AMERICAS_FLATTEN_JOINS", kept, sizeof kept) != 0;
  constexpr uint32_t kThreads = 256, kSeeds = 24;
  uint32_t programs = 0, flattened = 0, wrong_lanes = 0;
  for (uint32_t seed = 0; seed <= kSeeds; ++seed) {  // the random programs, then the lost copy
    const std::vector<FlatBlock> prog = seed < kSeeds ? flat_program(seed) : flat_lost_copy();
    std::vector<uint32_t> memory(kThreads * kFlatStride, 0), want(kThreads * kFlatStride, 0);
    FlatRng g{0xA0761D6478BD642Full + seed};
    for (uint32_t t = 0; t < kThreads; ++t) {
      for (int k = 0; k < kFlatRegs; ++k) memory[t * kFlatStride + k] = g.next() ^ (g.next() << 21);
      flat_run_cpu(prog, &memory[t * kFlatStride], &want[t * kFlatStride]);
    }
    for (int form = 0; form < 3; ++form) {  // unflattened, flattened, the PC form flattened
      Module m;
      if (form == 2) {
        m.set_dxc_layout();
        m.set_chains_kept();
        m.set_branch_hints();
        m.set_ray_queries();
      }
      if (form > 0) m.set_flatten();
      flat_build(m, prog);
      const size_t blocks = m.block_count();
      SetEnvironmentVariableA("AMERICAS_FLATTEN_JOINS", "2");
      const am::host::CompileResult c = assemble(m);
      SetEnvironmentVariableA("AMERICAS_FLATTEN_JOINS", had ? kept : nullptr);
      if (!c.ok) {
        std::printf("    seed %u form %d: refused %s\n", seed, form, c.messages.substr(0, 600).c_str());
        CHECK(c.ok);
        continue;
      }
      ++programs;
      if (form > 0 && m.block_count() > blocks) ++flattened;
      if (form > 0 && m.block_count() <= blocks) std::printf("    seed %u form %d: not flattened (%zu blocks)\n", seed, form, blocks);
      const am::test::GpuRun r = am::test::run_compute(c.dxil, kThreads / 64, std::vector<uint32_t>(40, 0), memory, 64);
      if (!r.ran) {
        std::printf("    not run: %s\n", r.why.c_str());
        SetEnvironmentVariableA("AMERICAS_FLATTEN_JOINS", had ? kept : nullptr);
        return;
      }
      uint32_t wrong = 0;
      for (uint32_t t = 0; t < kThreads; ++t) {
        for (uint32_t k = 0; k < 12; ++k) {
          const uint32_t i = t * kFlatStride + k;
          if (r.memory[i] == want[i]) continue;
          if (wrong == 0) {
            std::printf("    seed %u form %d (%zu blocks): thread %u dword %u is 0x%08x, wanted 0x%08x\n", seed, form, blocks, t, k,
                        r.memory[i], want[i]);
          }
          ++wrong;
          break;
        }
      }
      wrong_lanes += wrong;
      CHECK(wrong == 0);
    }
  }
  std::printf("    %u programs run (%u flattened), %u lanes wrong\n", programs, flattened, wrong_lanes);
  CHECK(flattened == 2 * (kSeeds + 1));
}

// Not a test: AM_OURS_HLSL=<file.hlsl> AM_OURS_OUT=<file.dxil> [AM_OURS_PROFILE=cs_6_6] compiles a
// translated program's HLSL (edited by hand, for an experiment) with our compiler into DXIL.
TEST_CASE(dxil_compile_file) {
  char in[1024] = {}, out[1024] = {}, profile[32] = {};
  if (!GetEnvironmentVariableA("AM_OURS_HLSL", in, sizeof in) || !GetEnvironmentVariableA("AM_OURS_OUT", out, sizeof out)) return;
  GetEnvironmentVariableA("AM_OURS_PROFILE", profile, sizeof profile);
  std::ifstream f(in, std::ios::binary);
  const std::string hlsl((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  const am::host::CompileResult c = am::test::compile_ours(hlsl, "main", profile[0] ? profile : "cs_6_6");
  std::printf("    %s: %s (%zu bytes of DXIL) %s\n", in, c.ok ? "compiled" : "refused", c.dxil.size(), c.messages.substr(0, 400).c_str());
  CHECK(c.ok);
  if (c.ok) std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(c.dxil.data()), static_cast<std::streamsize>(c.dxil.size()));
}

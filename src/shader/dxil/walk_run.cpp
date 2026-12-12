// Running one structure walk of a lifted program for one lane (walk_run.h).

#include "shader/dxil/walk_run.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <functional>

namespace am::shader::dxil {

namespace {

float as_f(uint64_t b) { return std::bit_cast<float>(static_cast<uint32_t>(b)); }
uint64_t of_f(float f) { return std::bit_cast<uint32_t>(f); }

float half_to_float(uint16_t h) {
  const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
  float v;
  if (exp == 0) v = std::ldexp(static_cast<float>(man), -24);
  else if (exp == 31) v = man ? NAN : INFINITY;
  else v = std::ldexp(static_cast<float>(man | 1024), static_cast<int>(exp) - 25);
  return sign ? -v : v;
}

uint16_t float_to_half(float f) {
  // Round to nearest even, as the hardware's conversion.
  const uint32_t x = std::bit_cast<uint32_t>(f);
  const uint32_t sign = (x >> 16) & 0x8000;
  const int32_t exp = static_cast<int32_t>((x >> 23) & 255) - 127 + 15;
  uint32_t man = x & 0x7FFFFF;
  if (((x >> 23) & 255) == 255) return static_cast<uint16_t>(sign | 0x7C00 | (man ? 0x200 : 0));
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00);
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    man |= 0x800000;
    const uint32_t shift = static_cast<uint32_t>(14 - exp);
    uint32_t h = man >> shift;
    const uint32_t rem = man & ((1u << shift) - 1), half = 1u << (shift - 1);
    if (rem > half || (rem == half && (h & 1))) ++h;
    return static_cast<uint16_t>(sign | h);
  }
  uint32_t h = (static_cast<uint32_t>(exp) << 10) | (man >> 13);
  const uint32_t rem = man & 0x1FFF;
  if (rem > 0x1000 || (rem == 0x1000 && (h & 1))) ++h;
  return static_cast<uint16_t>(sign | h);
}

}  // namespace

bool WalkRun::pure_inst(const Inst& in) const {
  switch (in.op) {
    case Op::Bin:
    case Op::Cast:
    case Op::Cmp:
    case Op::Select:
    case Op::Extract: return true;
    case Op::Call: {
      const std::string& name = m_.functions_[m_.values_[in.ops[0]].bits].name;
      if (name == "am.rt.desc" || name == "am.rt.load") return true;
      if (!name.starts_with("dx.op.") || in.ops.size() < 2) return false;
      const uint64_t op = m_.values_[in.ops[1]].bits;
      return (op >= 6 && op <= 46) || op == 130 || op == 131 || (op >= 110 && op <= 118) || op == 135 || op == 136;
    }
    default: return false;
  }
}

WalkTrace WalkRun::run(const WalkWorld& world) const {
  WalkTrace out;
  const Module& m = m_;
  std::map<Value, uint64_t>& vals = out.values;
  std::map<Value, std::vector<uint64_t>> aggs;   // aggregate values
  std::map<uint64_t, uint64_t> local;            // LDS and local arrays: (base value << 32 | index)
  std::map<Value, uint64_t> outer;               // values outside the walk it read
  // Which descriptor reads each value is made from (its data, not its branches or memory): the
  // ones that reach a node test are the walk's structure. Registers the walk only carries (a
  // short stack's slots holding another walk's structure on entry) reach none.
  std::map<Value, std::set<Value>> from_desc;
  std::map<uint64_t, std::set<Value>> local_from;  // the same for local arrays' slots
  const auto flow = [&](Value to, Value v) {
    const auto it = from_desc.find(m.resolve(v));
    if (it != from_desc.end() && to != kNone) from_desc[to].insert(it->second.begin(), it->second.end());
  };
  std::string error;
  std::function<void(uint32_t, std::map<Value, uint64_t>&)>* exec = nullptr;
  const auto pure = [&](const Inst& in) { return pure_inst(in); };

  const auto bits_of = [&](Type t) -> uint32_t {
    const TypeInfo& ti = m.types_[t];
    if (ti.kind == TypeKind::Int) return ti.n;
    if (ti.kind == TypeKind::Half) return 16;
    if (ti.kind == TypeKind::Float) return 32;
    if (ti.kind == TypeKind::Double) return 64;
    return 64;
  };
  const auto trunc = [&](uint64_t v, Type t) -> uint64_t {
    const uint32_t n = bits_of(t);
    return n >= 64 ? v : v & ((uint64_t{1} << n) - 1);
  };
  const auto sext = [&](uint64_t v, uint32_t n) -> int64_t {
    if (n >= 64) return static_cast<int64_t>(v);
    const uint64_t s = uint64_t{1} << (n - 1);
    v &= (uint64_t{1} << n) - 1;
    return static_cast<int64_t>((v ^ s) - s);
  };
  const auto inside = [&](Value v, int64_t* inst) -> bool {
    const ValueInfo& vi = m.values_[v];
    if (vi.kind != ValueKind::Inst) return false;
    if (inst) *inst = static_cast<int64_t>(vi.bits);
    return true;
  };
  std::vector<Block> block_of(m.insts_.size(), kNone);
  for (Block b : m.order_) {
    for (const auto* list : {&m.blocks_[b].phis, &m.blocks_[b].insts}) {
      for (uint32_t ii : *list) block_of[ii] = b;
    }
  }
  const auto get = [&](Value v) -> uint64_t {
    v = m.resolve(v);
    const ValueInfo& vi = m.values_[v];
    switch (vi.kind) {
      case ValueKind::Int:
      case ValueKind::Float: return vi.bits;
      case ValueKind::Null:
      case ValueKind::Undef: return 0;
      case ValueKind::Global: return static_cast<uint64_t>(v) << 32;
      case ValueKind::Inst: {
        if (walk_.count(block_of[vi.bits])) {
          const auto it = vals.find(v);
          if (it == vals.end()) {
            if (error.empty()) error = "a value of the walk read before it is made";
            return 0;
          }
          return it->second;
        }
        if (const auto it = world.inputs.find(v); it != world.inputs.end()) return it->second;
        // An array outside the walk (an alloca): its address.
        if (m.insts_[vi.bits].op == Op::Alloca) return static_cast<uint64_t>(v) << 32;
        if (const auto it = outer.find(v); it != outer.end()) return it->second;
        // A pure value outside the walk (the structure's root pointer, the descriptor's base):
        // computed; anything else is the world's `outside`.
        if (pure(m.insts_[vi.bits])) {
          (*exec)(static_cast<uint32_t>(vi.bits), outer);
          if (const auto it = outer.find(v); it != outer.end()) return it->second;
        }
        outer[v] = trunc(world.outside, vi.type);
        out.defaulted.insert(v);
        return outer[v];
      }
      default:
        if (error.empty()) error = "an operand of a kind the run does not know";
        return 0;
    }
  };
  const auto agg = [&](Value v) -> std::vector<uint64_t> {
    v = m.resolve(v);
    if (const auto it = aggs.find(v); it != aggs.end()) return it->second;
    if (m.values_[v].kind == ValueKind::Aggregate) {
      std::vector<uint64_t> r;
      for (Value e : m.aggregates_[m.values_[v].bits]) r.push_back(m.values_[e].bits);
      return r;
    }
    // One made outside the walk: computed when pure, else the world's `outside` in each element.
    if (m.values_[v].kind == ValueKind::Inst && !walk_.count(block_of[m.values_[v].bits])) {
      if (pure(m.insts_[m.values_[v].bits])) {
        (*exec)(static_cast<uint32_t>(m.values_[v].bits), outer);
        if (const auto it = aggs.find(v); it != aggs.end()) return it->second;
      }
      return std::vector<uint64_t>(8, world.outside);
    }
    if (error.empty()) error = "an aggregate the run did not make";
    return {};
  };
  const auto fail = [&](const std::string& why) {
    if (error.empty()) error = why;
  };

  std::function<void(uint32_t, std::map<Value, uint64_t>&)> exec_one = [&](uint32_t ii, std::map<Value, uint64_t>& vals) {
    const Inst& in = m.insts_[ii];
    const Value r = in.result;
    const Type rt = r != kNone ? m.values_[r].type : 0;
    switch (in.op) {
      case Op::Bin: {
        const Type t = m.values_[m.resolve(in.ops[0])].type;
        const uint64_t a = get(in.ops[0]), c = get(in.ops[1]);
        const TypeInfo& ti = m.types_[t];
        if (ti.kind == TypeKind::Float) {
          const float x = as_f(a), y = as_f(c);
          float z = 0;
          switch (static_cast<Bin>(in.code)) {
            case Bin::Add: z = x + y; break;
            case Bin::Sub: z = x - y; break;
            case Bin::Mul: z = x * y; break;
            case Bin::SDiv: z = x / y; break;
            case Bin::SRem: z = std::fmod(x, y); break;
            default: fail("a float operator the run does not know");
          }
          vals[r] = of_f(z);
          break;
        }
        if (ti.kind != TypeKind::Int) {
          fail("an operator on a type the run does not know");
          break;
        }
        const uint32_t n = ti.n;
        uint64_t z = 0;
        switch (static_cast<Bin>(in.code)) {
          case Bin::Add: z = a + c; break;
          case Bin::Sub: z = a - c; break;
          case Bin::Mul: z = a * c; break;
          case Bin::UDiv: z = c ? a / c : 0; break;
          case Bin::SDiv: z = c ? static_cast<uint64_t>(sext(a, n) / sext(c, n)) : 0; break;
          case Bin::URem: z = c ? a % c : 0; break;
          case Bin::SRem: z = c ? static_cast<uint64_t>(sext(a, n) % sext(c, n)) : 0; break;
          case Bin::Shl: z = a << (c % n); break;
          case Bin::LShr: z = trunc(a, t) >> (c % n); break;
          case Bin::AShr: z = static_cast<uint64_t>(sext(a, n) >> (c % n)); break;
          case Bin::And: z = a & c; break;
          case Bin::Or: z = a | c; break;
          case Bin::Xor: z = a ^ c; break;
        }
        vals[r] = trunc(z, t);
        break;
      }
      case Op::Cast: {
        const Value src = m.resolve(in.ops[0]);
        const Type st = m.values_[src].type;
        const uint64_t a = get(src);
        const uint32_t sn = bits_of(st);
        uint64_t z = 0;
        const auto to_float = [&](double d) -> uint64_t {
          const TypeInfo& ti = m.types_[rt];
          if (ti.kind == TypeKind::Half) return float_to_half(static_cast<float>(d));
          return of_f(static_cast<float>(d));
        };
        const auto from_float = [&]() -> double {
          const TypeInfo& ti = m.types_[st];
          if (ti.kind == TypeKind::Half) return half_to_float(static_cast<uint16_t>(a));
          return as_f(a);
        };
        switch (static_cast<Cast>(in.code)) {
          case Cast::Trunc: z = a; break;
          case Cast::ZExt: z = trunc(a, st); break;
          case Cast::SExt: z = static_cast<uint64_t>(sext(a, sn)); break;
          case Cast::FpToUi: {
            const double d = from_float();
            z = d <= 0 || std::isnan(d) ? 0 : d >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint64_t>(d);
            break;
          }
          case Cast::FpToSi: {
            const double d = from_float();
            z = std::isnan(d) ? 0 : static_cast<uint64_t>(static_cast<int64_t>(std::fmax(-2147483648.0, std::fmin(2147483647.0, d))));
            break;
          }
          case Cast::UiToFp: z = to_float(static_cast<double>(trunc(a, st))); break;
          case Cast::SiToFp: z = to_float(static_cast<double>(sext(a, sn))); break;
          case Cast::FpTrunc:
          case Cast::FpExt: z = to_float(from_float()); break;
          case Cast::Bitcast: z = a; break;
          default: fail("a cast the run does not know");
        }
        vals[r] = trunc(z, rt);
        break;
      }
      case Op::Cmp: {
        const Value x = m.resolve(in.ops[0]);
        const Type t = m.values_[x].type;
        const uint64_t a = get(x), c = get(in.ops[1]);
        const Pred p = static_cast<Pred>(in.code);
        bool z = false;
        if (static_cast<uint8_t>(p) < 32) {
          const double fx = m.types_[t].kind == TypeKind::Half ? half_to_float(static_cast<uint16_t>(a)) : as_f(a);
          const double fy = m.types_[t].kind == TypeKind::Half ? half_to_float(static_cast<uint16_t>(c)) : as_f(c);
          const bool uno = std::isnan(fx) || std::isnan(fy);
          switch (p) {
            case Pred::FFalse: z = false; break;
            case Pred::FOeq: z = !uno && fx == fy; break;
            case Pred::FOgt: z = !uno && fx > fy; break;
            case Pred::FOge: z = !uno && fx >= fy; break;
            case Pred::FOlt: z = !uno && fx < fy; break;
            case Pred::FOle: z = !uno && fx <= fy; break;
            case Pred::FOne: z = !uno && fx != fy; break;
            case Pred::FOrd: z = !uno; break;
            case Pred::FUno: z = uno; break;
            case Pred::FUeq: z = uno || fx == fy; break;
            case Pred::FUgt: z = uno || fx > fy; break;
            case Pred::FUge: z = uno || fx >= fy; break;
            case Pred::FUlt: z = uno || fx < fy; break;
            case Pred::FUle: z = uno || fx <= fy; break;
            case Pred::FUne: z = uno || fx != fy; break;
            case Pred::FTrue: z = true; break;
            default: break;
          }
        } else {
          const uint32_t n = bits_of(t);
          const uint64_t ua = trunc(a, t), uc = trunc(c, t);
          const int64_t sa = sext(a, n), sc = sext(c, n);
          switch (p) {
            case Pred::IEq: z = ua == uc; break;
            case Pred::INe: z = ua != uc; break;
            case Pred::IUgt: z = ua > uc; break;
            case Pred::IUge: z = ua >= uc; break;
            case Pred::IUlt: z = ua < uc; break;
            case Pred::IUle: z = ua <= uc; break;
            case Pred::ISgt: z = sa > sc; break;
            case Pred::ISge: z = sa >= sc; break;
            case Pred::ISlt: z = sa < sc; break;
            case Pred::ISle: z = sa <= sc; break;
            default: break;
          }
        }
        vals[r] = z ? 1 : 0;
        break;
      }
      case Op::Select: {
        const bool c = get(in.ops[0]) & 1;
        const Value pick = c ? in.ops[1] : in.ops[2];
        vals[r] = get(pick);
        if (const auto it = aggs.find(m.resolve(pick)); it != aggs.end()) aggs[r] = it->second;
        break;
      }
      case Op::Extract: {
        const std::vector<uint64_t> a = agg(in.ops[0]);
        const uint32_t k = in.ops[1];
        if (k >= a.size()) fail("an extract past its aggregate");
        else vals[r] = a[k];
        break;
      }
      case Op::Insert: {
        std::vector<uint64_t> a = agg(in.ops[0]);
        const uint32_t k = in.ops[2];
        if (k >= a.size()) a.resize(k + 1);
        a[k] = get(in.ops[1]);
        aggs[r] = a;
        break;
      }
      case Op::Gep: {
        uint64_t p = get(in.ops[0]);
        // Arrays of scalars: [0, i] or [i].
        uint64_t index = 0;
        for (size_t k = 1; k < in.ops.size(); ++k) index += get(in.ops[k]);
        vals[r] = (p & 0xFFFFFFFF00000000ull) | ((p + index) & 0xFFFFFFFFull);
        break;
      }
      case Op::Load: vals[r] = local[get(in.ops[0])]; break;
      case Op::Store: local[get(in.ops[0])] = trunc(get(in.ops[1]), m.values_[m.resolve(in.ops[1])].type); break;
      case Op::AtomicRmw: {
        const uint64_t p = get(in.ops[0]);
        const uint64_t old = local[p], v = get(in.ops[1]);
        uint64_t z = old;
        switch (static_cast<Rmw>(in.code)) {
          case Rmw::Xchg: z = v; break;
          case Rmw::Add: z = old + v; break;
          case Rmw::Sub: z = old - v; break;
          case Rmw::And: z = old & v; break;
          case Rmw::Or: z = old | v; break;
          case Rmw::Xor: z = old ^ v; break;
          case Rmw::UMax: z = std::max(old, v); break;
          case Rmw::UMin: z = std::min(old, v); break;
          default: fail("an atomic the run does not know");
        }
        local[p] = trunc(z, rt);
        vals[r] = old;
        break;
      }
      case Op::CmpXchg: {
        const uint64_t p = get(in.ops[0]);
        const uint64_t old = local[p];
        if (old == get(in.ops[1])) local[p] = get(in.ops[2]);
        aggs[r] = {old, old == get(in.ops[1]) ? 1u : 0u};
        break;
      }
      case Op::Call: {
        const ValueInfo& f = m.values_[in.ops[0]];
        const std::string& name = m.functions_[f.bits].name;
        const auto arg = [&](size_t k) { return get(in.ops[k]); };
        if (name == "am.rt.desc") {
          const uint64_t k = arg(2);
          vals[r] = k < 8 ? world.descriptor[k] : 0;
        } else if (name == "am.rt.load") {
          const uint32_t at = static_cast<uint32_t>(arg(1) + arg(3) + arg(4));
          const auto it = world.memory.find(at);
          vals[r] = it == world.memory.end() ? 0 : it->second;
        } else if (name == "am.rt.test32" || name == "am.rt.test64") {
          const bool wide = name == "am.rt.test64";
          const uint64_t ptr = wide ? (arg(1) & 0xFFFFFFFF) | (arg(2) << 32) : arg(1);
          const size_t t0 = wide ? 13 : 12;
          const uint64_t base = (arg(t0) & 0xFFFFFFFF) | ((arg(t0 + 1) & 0xFF) << 32);
          // (The pointer's high bits carry a tag the node test does not read; the structures here
          // are below 4 GiB.)
          const uint64_t at = ((base << 8) + ((ptr >> 3) << 6)) & 0xFFFFFFFFull;
          const float extent = as_f(arg(wide ? 3 : 2));
          out.tested.push_back(at);
          out.extents.push_back(extent);
          const auto it = world.tests.find(at);
          if (it == world.tests.end()) {
            fail("a node test of a node the probe did not lay out");
            break;
          }
          aggs[r] = {it->second[0], it->second[1], it->second[2], it->second[3]};
          // A triangle is hit only nearer than the test's extent (rt-hardware-design: t_num /
          // t_denom < extent); past it the test gives a miss.
          if ((ptr & 7) < 4 && !(as_f(it->second[0]) / as_f(it->second[1]) < extent)) {
            aggs[r] = {0x7F800000, 0x3F800000, 0, 0};
          }
        } else if (name.starts_with("dx.op.")) {
          const uint32_t op = static_cast<uint32_t>(arg(1));
          switch (op) {
            case 6: vals[r] = of_f(std::fabs(as_f(arg(2)))); break;            // FAbs
            case 7: vals[r] = of_f(std::fmin(1.f, std::fmax(0.f, as_f(arg(2))))); break;  // Saturate
            case 8: vals[r] = std::isnan(as_f(arg(2))) ? 1 : 0; break;
            case 9: vals[r] = std::isinf(as_f(arg(2))) ? 1 : 0; break;
            case 10: vals[r] = std::isfinite(as_f(arg(2))) ? 1 : 0; break;
            case 11: vals[r] = std::isnormal(as_f(arg(2))) ? 1 : 0; break;
            case 12: vals[r] = of_f(std::cos(as_f(arg(2)))); break;
            case 13: vals[r] = of_f(std::sin(as_f(arg(2)))); break;
            case 21: vals[r] = of_f(std::exp2(as_f(arg(2)))); break;
            case 22: vals[r] = of_f(as_f(arg(2)) - std::floor(as_f(arg(2)))); break;
            case 23: vals[r] = of_f(std::log2(as_f(arg(2)))); break;
            case 24: vals[r] = of_f(std::sqrt(as_f(arg(2)))); break;
            case 25: vals[r] = of_f(1.f / std::sqrt(as_f(arg(2)))); break;
            case 26: vals[r] = of_f(std::nearbyint(as_f(arg(2)))); break;
            case 27: vals[r] = of_f(std::floor(as_f(arg(2)))); break;
            case 28: vals[r] = of_f(std::ceil(as_f(arg(2)))); break;
            case 29: vals[r] = of_f(std::trunc(as_f(arg(2)))); break;
            case 30: vals[r] = std::popcount(static_cast<uint32_t>(arg(2))); break;  // Countbits
            case 32: {  // FirstbitLo
              const uint32_t x = static_cast<uint32_t>(arg(2));
              vals[r] = x ? static_cast<uint32_t>(std::countr_zero(x)) : 0xFFFFFFFFu;
              break;
            }
            case 33: {  // FirstbitHi (from the top)
              const uint32_t x = static_cast<uint32_t>(arg(2));
              vals[r] = x ? static_cast<uint32_t>(std::countl_zero(x)) : 0xFFFFFFFFu;
              break;
            }
            case 35: vals[r] = of_f(std::fmax(as_f(arg(2)), as_f(arg(3)))); break;
            case 36: vals[r] = of_f(std::fmin(as_f(arg(2)), as_f(arg(3)))); break;
            case 37: vals[r] = static_cast<uint32_t>(std::max(static_cast<int32_t>(arg(2)), static_cast<int32_t>(arg(3)))); break;
            case 38: vals[r] = static_cast<uint32_t>(std::min(static_cast<int32_t>(arg(2)), static_cast<int32_t>(arg(3)))); break;
            case 39: vals[r] = std::max(static_cast<uint32_t>(arg(2)), static_cast<uint32_t>(arg(3))); break;
            case 40: vals[r] = std::min(static_cast<uint32_t>(arg(2)), static_cast<uint32_t>(arg(3))); break;
            case 46: vals[r] = of_f(as_f(arg(2)) * as_f(arg(3)) + as_f(arg(4))); break;  // FMad
            case 130: vals[r] = float_to_half(as_f(arg(2))); break;                    // LegacyF32ToF16
            case 131: vals[r] = of_f(half_to_float(static_cast<uint16_t>(arg(2)))); break;  // LegacyF16ToF32
            // One lane, lane 0, alone in its wave.
            case 110: vals[r] = 1; break;                       // WaveIsFirstLane
            case 111: vals[r] = 0; break;                       // WaveGetLaneIndex
            case 113: vals[r] = arg(2) & 1; break;              // WaveAnyTrue
            case 114: vals[r] = arg(2) & 1; break;              // WaveAllTrue
            case 116: aggs[r] = {arg(2) & 1, 0, 0, 0}; break;   // WaveActiveBallot
            case 117:                                           // WaveReadLaneAt
              if (static_cast<uint32_t>(arg(3)) != 0) fail("a read of a lane that is not running");
              vals[r] = arg(2);
              break;
            case 118: vals[r] = arg(2); break;                  // WaveReadLaneFirst
            case 135: vals[r] = arg(2) & 1; break;              // WaveAllBitCount
            case 136: vals[r] = 0; break;                       // WavePrefixBitCount
            // The any-hit body's resource reads.
            case 218:
            case 216: vals[r] = 0; break;  // handles
            case 59:
            case 60:
            case 62:
            case 66:
            case 68:
            case 139:
              aggs[r] = {world.resource_value, world.resource_value, world.resource_value, world.resource_value, 0};
              ++out.resources;
              break;
            case 72: aggs[r] = {64, 64, 1, 1}; break;  // GetDimensions
            default: fail("dx.op " + std::to_string(op) + " in a walk");
          }
        } else {
          fail("a call of " + name + " in a walk");
        }
        break;
      }
      case Op::Br:
      case Op::CondBr:
      case Op::Switch:
      case Op::Read:
      case Op::Write: break;
      default: fail("an instruction the run does not know (op " + std::to_string(static_cast<int>(in.op)) + ")");
    }
    // The descriptor reads the result is made from.
    if (r != kNone) from_desc.erase(r);
    switch (in.op) {
      case Op::Bin:
      case Op::Cmp:
        flow(r, in.ops[0]);
        flow(r, in.ops[1]);
        break;
      case Op::Cast:
      case Op::Extract: flow(r, in.ops[0]); break;
      case Op::Insert:
        flow(r, in.ops[0]);
        flow(r, in.ops[1]);
        break;
      case Op::Select: flow(r, (get(in.ops[0]) & 1) ? in.ops[1] : in.ops[2]); break;
      case Op::Gep:
        for (const Value o : in.ops) flow(r, o);
        break;
      case Op::Load:
        if (const auto it = local_from.find(get(in.ops[0])); it != local_from.end()) from_desc[r] = it->second;
        break;
      case Op::Store: {
        const auto it = from_desc.find(m.resolve(in.ops[1]));
        if (it != from_desc.end()) local_from[get(in.ops[0])] = it->second;
        else local_from.erase(get(in.ops[0]));
        break;
      }
      case Op::Call: {
        const std::string& name = m.functions_[m.values_[in.ops[0]].bits].name;
        if (name == "am.rt.desc") {
          from_desc[r] = {r};
        } else if (name == "am.rt.test32" || name == "am.rt.test64") {
          for (size_t k = 1; k < in.ops.size(); ++k) {
            if (const auto it = from_desc.find(m.resolve(in.ops[k])); it != from_desc.end()) out.descs.insert(it->second.begin(), it->second.end());
          }
        } else if (name.starts_with("dx.op.")) {
          for (size_t k = 2; k < in.ops.size(); ++k) flow(r, in.ops[k]);
        }
        // (A node's memory carries no descriptor: what a walk reads from its nodes is not a base.)
        break;
      }
      default: break;
    }
  };
  exec = &exec_one;

  Block b = entry_, from = pred_;
  const uint32_t kMaxSteps = 200000;
  while (error.empty()) {
    if (!walk_.count(b)) {
      out.from = from;
      out.to = b;
      out.ok = true;
      return out;
    }
    if (++out.steps > kMaxSteps) {
      out.error = "the walk did not end";
      return out;
    }
    out.visited.insert(b);
    const BlockInfo& bi = m.blocks_[b];
    // Phis, all read before any is written.
    std::vector<std::pair<Value, uint64_t>> phis;
    for (uint32_t ii : bi.phis) {
      const Inst& in = m.insts_[ii];
      bool found = false;
      for (size_t k = 0; k + 1 < in.ops.size(); k += 2) {
        if (in.ops[k + 1] == from) {
          phis.push_back({in.result, get(in.ops[k])});
          if (const auto it = aggs.find(m.resolve(in.ops[k])); it != aggs.end()) aggs[in.result] = it->second;
          from_desc.erase(in.result);
          flow(in.result, in.ops[k]);
          found = true;
          break;
        }
      }
      if (!found) fail("a phi without the edge the run came by");
    }
    for (const auto& [r, v] : phis) {
      const auto f = world.forced.find(r);
      vals[r] = f != world.forced.end() ? f->second : v;
    }
    Block next = kNone;
    for (uint32_t ii : bi.insts) {
      if (!error.empty()) break;
      const Inst& in = m.insts_[ii];
      if (in.op == Op::Br) next = in.ops[0];
      else if (in.op == Op::CondBr) {
        const bool c = get(in.ops[0]) & 1;
        next = c ? in.ops[1] : in.ops[2];
        if (out.branches.size() < 64) out.branches.push_back({m.resolve(in.ops[0]), c});
      }
      else if (in.op == Op::Switch) {
        const uint64_t c = get(in.ops[0]);
        next = in.ops[1];
        for (size_t k = 2; k + 1 < in.ops.size(); k += 2) {
          if (m.values_[in.ops[k]].bits == c) next = in.ops[k + 1];
        }
      } else {
        exec_one(ii, vals);
        if (const Inst& e = m.insts_[ii]; e.result != kNone) {
          if (const auto f = world.forced.find(e.result); f != world.forced.end()) vals[e.result] = f->second;
        }
      }
    }
    if (!error.empty()) break;
    if (next == kNone) {
      out.error = "a block that does not branch";
      return out;
    }
    from = b;
    b = next;
  }
  out.error = error;
  return out;
}

}  // namespace am::shader::dxil

namespace am::shader::dxil {

std::vector<Value> WalkRun::outside_reads() const {
  const Module& m = m_;
  std::set<uint32_t> inside;
  for (Block b : walk_) {
    for (const auto* list : {&m.blocks_[b].phis, &m.blocks_[b].insts}) inside.insert(list->begin(), list->end());
  }
  std::set<Value> out;
  for (const uint32_t ii : inside) {
    const Inst& in = m.insts_[ii];
    if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && m.resolve(in.result) != in.result)) continue;  // dead
    const size_t first = in.op == Op::Call ? 1 : 0;
    for (size_t k = first; k < in.ops.size(); k += in.op == Op::Phi ? 2 : 1) {
      if (in.op == Op::Br || ((in.op == Op::CondBr || in.op == Op::Switch) && k > 0)) break;
      const Value v = m.resolve(in.ops[k]);
      const ValueInfo& vi = m.values_[v];
      if (vi.kind == ValueKind::Inst && !inside.count(static_cast<uint32_t>(vi.bits)) && m.insts_[vi.bits].op != Op::Alloca) out.insert(v);
    }
  }
  return {out.begin(), out.end()};
}

std::vector<Value> WalkRun::outside_candidates(const std::map<Value, uint64_t>& set) const {
  const Module& m = m_;
  // Structure reads and wave lane masks are traversal plumbing, never D3D ray flags, mask or t min.
  const auto plumbing = [&](const Inst& in) {
    if (in.op != Op::Call) return false;
    const std::string& name = m.functions_[m.values_[in.ops[0]].bits].name;
    if (name == "am.rt.desc" || name == "am.rt.load") return true;
    if (!name.starts_with("dx.op.") || in.ops.size() < 2) return false;
    const uint64_t op = m.values_[in.ops[1]].bits;
    return op == 110 || op == 111 || op == 113 || op == 114 || op == 116 || op == 135 || op == 136;
  };
  const auto made = [&](Value x) {
    const ValueInfo& xi = m.values_[m.resolve(x)];
    return xi.kind == ValueKind::Inst && !pure_inst(m.insts_[xi.bits]);
  };
  const auto roots_of = [&](Value start) {
    std::set<Value> seen, roots;
    std::vector<Value> work{start};
    while (!work.empty()) {
      const Value v = m.resolve(work.back());
      work.pop_back();
      if (set.count(v) || !seen.insert(v).second) continue;
      const ValueInfo& vi = m.values_[v];
      if (vi.kind != ValueKind::Inst) continue;
      const Inst& in = m.insts_[vi.bits];
      if (in.op == Op::Alloca || plumbing(in)) continue;
      if (!pure_inst(in) || (in.op == Op::Extract && made(in.ops[0]))) {
        roots.insert(v);
        continue;
      }
      const size_t first = in.op == Op::Call ? (m.functions_[m.values_[in.ops[0]].bits].name.starts_with("dx.op.") ? 2 : 1) : 0;
      const size_t end = in.op == Op::Extract ? 1 : in.ops.size();
      for (size_t k = first; k < end; ++k) work.push_back(in.ops[k]);
    }
    return roots;
  };
  std::set<Value> out;
  for (const Value r : outside_reads()) {
    if (set.count(r)) continue;
    const std::set<Value> roots = roots_of(r);
    if (roots.empty()) continue;
    out.insert(r);
    // A single integer root feeding flag/mask bit arithmetic (e.g. `flags | 0x204` before the walk).
    if (roots.size() == 1 && m.types_[m.values_[*roots.begin()].type].kind == TypeKind::Int) out.insert(*roots.begin());
  }
  return {out.begin(), out.end()};
}

bool WalkRun::depends_on(Value v, Value target) const {
  const Module& m = m_;
  target = m.resolve(target);
  v = m.resolve(v);
  if (v == target) return false;
  std::set<Value> seen;
  std::vector<Value> work{v};
  while (!work.empty()) {
    const Value x = m.resolve(work.back());
    work.pop_back();
    if (x == target) return true;
    if (!seen.insert(x).second) continue;
    const ValueInfo& vi = m.values_[x];
    if (vi.kind != ValueKind::Inst) continue;
    const Inst& in = m.insts_[vi.bits];
    if (!pure_inst(in)) continue;
    const size_t first = in.op == Op::Call ? (m.functions_[m.values_[in.ops[0]].bits].name.starts_with("dx.op.") ? 2 : 1) : 0;
    const size_t end = in.op == Op::Extract ? 1 : in.ops.size();
    for (size_t k = first; k < end; ++k) work.push_back(in.ops[k]);
  }
  return false;
}

}  // namespace am::shader::dxil

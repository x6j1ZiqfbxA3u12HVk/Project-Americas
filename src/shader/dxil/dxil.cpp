#include "shader/dxil/dxil.h"
#include "shader/lift.h"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <unordered_set>

namespace am::shader::dxil {
namespace {

bool is_terminator(Op op) {
  return op == Op::Br || op == Op::CondBr || op == Op::Switch || op == Op::Ret || op == Op::Unreachable;
}

// A terminator's successors, one per edge.
template <typename F>
void each_successor(const Inst& t, F&& f) {
  switch (t.op) {
    case Op::Br: f(t.ops[0]); break;
    case Op::CondBr: f(t.ops[1]); f(t.ops[2]); break;
    case Op::Switch:
      f(t.ops[1]);
      for (size_t k = 3; k < t.ops.size(); k += 2) f(t.ops[k]);
      break;
    default: break;
  }
}

void key_u32(std::string& k, uint32_t v) { k.append(reinterpret_cast<const char*>(&v), 4); }

// Shader flags (DXIL's bits, as the validator computes them).
constexpr uint64_t kFlagDouble = 1ull << 2;
constexpr uint64_t kFlagDoubleExtensions = 1ull << 6;
constexpr uint64_t kFlagTiledResources = 1ull << 12;
constexpr uint64_t kFlagBarycentrics = 1ull << 22;
constexpr uint64_t kFlagRawBuffers = 1ull << 4;
constexpr uint64_t kFlagLowPrecision = 1ull << 5;  // min precision (half without native 16-bit types)
constexpr uint64_t kFlagUavsEveryStage = 1ull << 16;
constexpr uint64_t kFlagWaveOps = 1ull << 19;
constexpr uint64_t kFlagInt64 = 1ull << 20;
constexpr uint64_t kFlagHeapResources = 1ull << 30;
constexpr uint64_t kFlagHeapSamplers = 1ull << 31;

}  // namespace

Module::Module() {
  void_ = intern({TypeKind::Void, 0, {}, {}});
  i1_ = int_type(1);
  i8_ = int_type(8);
  i32_ = int_type(32);
  i64_ = int_type(64);
  f16_ = intern({TypeKind::Half, 0, {}, {}});
  f32_ = intern({TypeKind::Float, 0, {}, {}});
  f64_ = intern({TypeKind::Double, 0, {}, {}});
  handle_ = named_struct("dx.types.Handle", {pointer(i8_)});
  res_bind_ = named_struct("dx.types.ResBind", {i32_, i32_, i32_, i8_});
  res_props_ = named_struct("dx.types.ResourceProperties", {i32_, i32_});
  main_ = declare("main", function(void_, {}), Attr::None);
  functions_[values_[main_].bits].body = true;
  block();
}

void Module::fail(const char* what) const {
  std::fprintf(stderr, "dxil: %s\n", what);
  std::abort();
}

Type Module::intern(TypeInfo t) {
  std::string k(1, static_cast<char>(t.kind));
  key_u32(k, t.n);
  for (Type s : t.sub) key_u32(k, s);
  if (t.kind == TypeKind::Struct && !t.name.empty()) k = "S" + t.name;  // named: one per name
  const auto it = type_keys_.find(k);
  if (it != type_keys_.end()) {
    need(types_[it->second].sub == t.sub, "a named struct made again with other members");
    return it->second;
  }
  types_.push_back(std::move(t));
  const Type id = static_cast<Type>(types_.size() - 1);
  type_keys_.emplace(std::move(k), id);
  return id;
}

Type Module::int_type(uint32_t bits) { return intern({TypeKind::Int, bits, {}, {}}); }
Type Module::pointer(Type pointee, uint32_t space) { return intern({TypeKind::Pointer, space, {pointee}, {}}); }
Type Module::array(Type element, uint32_t n) { return intern({TypeKind::Array, n, {element}, {}}); }
Type Module::vector(Type element, uint32_t n) { return intern({TypeKind::Vector, n, {element}, {}}); }

Type Module::function(Type result, const std::vector<Type>& params) {
  std::vector<Type> sub{result};
  sub.insert(sub.end(), params.begin(), params.end());
  return intern({TypeKind::Function, 0, std::move(sub), {}});
}

Type Module::named_struct(std::string_view name, const std::vector<Type>& members) {
  return intern({TypeKind::Struct, 0, members, std::string(name)});
}

bool Module::is_float(Type t) const {
  const TypeKind k = types_[t].kind;
  return k == TypeKind::Half || k == TypeKind::Float || k == TypeKind::Double;
}

Value Module::add_value(ValueKind k, Type t, uint64_t bits) {
  values_.push_back({k, t, bits});
  return static_cast<Value>(values_.size() - 1);
}

Value Module::constant(ValueKind k, Type t, uint64_t bits) {
  std::string key(1, static_cast<char>(k));
  key_u32(key, t);
  key.append(reinterpret_cast<const char*>(&bits), 8);
  const auto it = const_keys_.find(key);
  if (it != const_keys_.end()) return it->second;
  const Value v = add_value(k, t, bits);
  constants_.push_back(v);
  const_keys_.emplace(std::move(key), v);
  return v;
}

Value Module::const_int(Type t, uint64_t v) {
  need(is_int(t), "an integer constant of a type not an integer");
  const uint32_t bits = types_[t].n;
  if (bits < 64) v &= (1ull << bits) - 1;
  return constant(ValueKind::Int, t, v);
}

Value Module::f32c(float v) {
  uint32_t b = 0;
  std::memcpy(&b, &v, 4);
  return const_float(f32_, b);
}

Value Module::const_float(Type t, uint64_t bits) {
  need(is_float(t), "a float constant of a type not a float");
  return constant(ValueKind::Float, t, bits);
}

Value Module::undef(Type t) { return constant(ValueKind::Undef, t, 0); }
Value Module::null(Type t) { return constant(ValueKind::Null, t, 0); }
// Zero as the one constant a number type has for it (a phi of zeros is then trivial).
Value Module::zero(Type t) {
  if (is_int(t)) return const_int(t, 0);
  if (is_float(t)) return const_float(t, 0);
  return null(t);
}

Value Module::aggregate(Type t, const std::vector<Value>& elements) {
  std::string key("A");
  key_u32(key, t);
  for (Value e : elements) {
    need(is_constant(e), "an aggregate of values not constants");
    key_u32(key, e);
  }
  const auto it = const_keys_.find(key);
  if (it != const_keys_.end()) return it->second;
  aggregates_.push_back(elements);
  const Value v = add_value(ValueKind::Aggregate, t, aggregates_.size() - 1);
  constants_.push_back(v);
  const_keys_.emplace(std::move(key), v);
  return v;
}

bool Module::is_constant(Value v) const {
  const ValueKind k = values_[v].kind;
  return k == ValueKind::Int || k == ValueKind::Float || k == ValueKind::Null || k == ValueKind::Undef || k == ValueKind::Aggregate;
}

bool Module::constant_int(Value v, uint64_t& out) const {
  v = resolve(v);
  if (values_[v].kind == ValueKind::Int) {
    out = values_[v].bits;
    return true;
  }
  if (values_[v].kind == ValueKind::Null && is_int(values_[v].type)) {
    out = 0;
    return true;
  }
  return false;
}

Value Module::declare(std::string_view name, Type fn, Attr attr) {
  const std::string n(name);
  const auto it = function_names_.find(n);
  if (it != function_names_.end()) {
    need(functions_[it->second].type == fn, "a function declared again with another type");
    return functions_[it->second].value;
  }
  need(types_[fn].kind == TypeKind::Function, "a declaration of a type not a function");
  const Value v = add_value(ValueKind::Function, pointer(fn), functions_.size());
  functions_.push_back({n, fn, attr, v, false});
  function_names_.emplace(n, static_cast<uint32_t>(functions_.size() - 1));
  return v;
}

void Module::keep_global(Value g) { globals_[values_[g].bits].keep = true; }

Value Module::global(std::string_view name, Type t, uint32_t space, uint32_t align, Value init) {
  need(init == kNone || (is_constant(init) && type_of(init) == t), "a global's initializer not a constant of its type");
  const Value v = add_value(ValueKind::Global, pointer(t, space), globals_.size());
  globals_.push_back({std::string(name), t, space, align, v, init});
  return v;
}

Md Module::md_string(std::string_view s) {
  const std::string k(s);
  const auto it = md_strings_.find(k);
  if (it != md_strings_.end()) return it->second;
  md_.push_back({MdInfo::String, k, 0, {}});
  const Md m = static_cast<Md>(md_.size() - 1);
  md_strings_.emplace(k, m);
  return m;
}

Md Module::md_value(Value v) {
  md_.push_back({MdInfo::Value, {}, v, {}});
  return static_cast<Md>(md_.size() - 1);
}

Md Module::md_node(const std::vector<Md>& ops) {
  md_.push_back({MdInfo::Node, {}, 0, ops});
  return static_cast<Md>(md_.size() - 1);
}

void Module::named_metadata(std::string_view name, const std::vector<Md>& nodes) { named_.emplace_back(std::string(name), nodes); }

Block Module::block() {
  blocks_.emplace_back();
  return static_cast<Block>(blocks_.size() - 1);
}

bool Module::terminated(Block b) const {
  const auto& in = blocks_[b].insts;
  return !in.empty() && is_terminator(insts_[in.back()].op);
}

uint32_t Module::add_inst(Inst i) {
  insts_.push_back(std::move(i));
  return static_cast<uint32_t>(insts_.size() - 1);
}

Value Module::emit(Op op, Type result, std::vector<uint32_t> ops, uint8_t code, uint32_t aux, Type type) {
  need(!finished_, "an instruction after finish()");
  need(cur_ < blocks_.size() && !terminated(cur_), "an instruction after its block's end");
  Inst in;
  in.op = op;
  in.code = code;
  in.aux = aux;
  in.type = type;
  in.ops = std::move(ops);
  const uint32_t index = static_cast<uint32_t>(insts_.size());
  if (result != void_) in.result = add_value(ValueKind::Inst, result, index);
  const Value r = in.result;
  add_inst(std::move(in));
  blocks_[cur_].insts.push_back(index);
  return r;
}

Value Module::bin(Bin op, Value a, Value b, uint32_t flags) {
  const Type t = type_of(a);
  need(t == type_of(b), "a binary operator on two types");
  if (is_float(t)) {
    need(op == Bin::Add || op == Bin::Sub || op == Bin::Mul || op == Bin::SDiv || op == Bin::SRem, "an integer operator on floats");
  } else {
    need(is_int(t), "a binary operator on a type not a number");
  }
  const bool commutative = op == Bin::Add || op == Bin::Mul || op == Bin::And || op == Bin::Or || op == Bin::Xor;
  if (dxc_layout_ && commutative && is_constant(a) && !is_constant(b)) std::swap(a, b);
  return emit(Op::Bin, t, {a, b}, static_cast<uint8_t>(op), flags, t);
}

Value Module::cast(Cast op, Value v, Type to) {
  const Type from = type_of(v);
  switch (op) {
    case Cast::Trunc: need(is_int(from) && is_int(to) && types_[to].n < types_[from].n, "trunc to a type not narrower"); break;
    case Cast::ZExt:
    case Cast::SExt: need(is_int(from) && is_int(to) && types_[to].n > types_[from].n, "an extension to a type not wider"); break;
    case Cast::FpToUi:
    case Cast::FpToSi: need(is_float(from) && is_int(to), "a float to integer cast of other types"); break;
    case Cast::UiToFp:
    case Cast::SiToFp: need(is_int(from) && is_float(to), "an integer to float cast of other types"); break;
    case Cast::FpTrunc:
    case Cast::FpExt: need(is_float(from) && is_float(to), "a float cast of types not floats"); break;
    case Cast::Bitcast: break;
    default: break;
  }
  return emit(Op::Cast, to, {v}, static_cast<uint8_t>(op), 0, to);
}

Value Module::cmp(Pred p, Value a, Value b, uint32_t flags) {
  const Type t = type_of(a);
  need(t == type_of(b), "a compare of two types");
  need(static_cast<uint8_t>(p) >= 32 ? is_int(t) : is_float(t), "a compare predicate of the other kind");
  return emit(Op::Cmp, i1_, {a, b}, static_cast<uint8_t>(p), static_cast<uint8_t>(p) >= 32 ? 0u : flags, i1_);
}

Value Module::select(Value c, Value a, Value b) {
  need(type_of(c) == i1_, "a select on a condition not i1");
  need(type_of(a) == type_of(b), "a select of two types");
  return emit(Op::Select, type_of(a), {c, a, b}, 0, 0, type_of(a));
}

Value Module::call(Value fn, const std::vector<Value>& args) {
  need(values_[fn].kind == ValueKind::Function, "a call of a value not a function");
  const Type ft = functions_[values_[fn].bits].type;
  const TypeInfo& t = types_[ft];
  need(t.sub.size() == args.size() + 1, "a call with the wrong number of arguments");
  for (size_t k = 0; k < args.size(); ++k) {
    if (type_of(args[k]) != t.sub[k + 1]) fail(("a call argument of the wrong type: " + functions_[values_[fn].bits].name).c_str());
  }
  std::vector<uint32_t> ops{fn};
  ops.insert(ops.end(), args.begin(), args.end());
  const Type result = t.sub[0];
  return emit(Op::Call, result, std::move(ops), 0, 0, ft);
}

Value Module::load(Type t, Value ptr, uint32_t align) {
  const TypeInfo& p = types_[type_of(ptr)];
  need(p.kind == TypeKind::Pointer && p.sub[0] == t, "a load through a pointer to another type");
  return emit(Op::Load, t, {ptr}, 0, align, t);
}

void Module::store(Value ptr, Value v, uint32_t align) {
  const TypeInfo& p = types_[type_of(ptr)];
  need(p.kind == TypeKind::Pointer && p.sub[0] == type_of(v), "a store through a pointer to another type");
  emit(Op::Store, void_, {ptr, v}, 0, align, type_of(v));
}

Value Module::gep(Type source, Value base, const std::vector<Value>& indices, bool inbounds) {
  const TypeInfo bt = types_[type_of(base)];
  need(bt.kind == TypeKind::Pointer && bt.sub[0] == source, "a getelementptr on a pointer to another type");
  need(!indices.empty(), "a getelementptr without indices");
  Type t = source;
  for (size_t k = 1; k < indices.size(); ++k) {
    const TypeInfo ti = types_[t];
    if (ti.kind == TypeKind::Array || ti.kind == TypeKind::Vector) {
      t = ti.sub[0];
    } else if (ti.kind == TypeKind::Struct) {
      uint64_t c = 0;
      need(constant_int(indices[k], c) && c < ti.sub.size(), "a struct index not a constant member");
      t = ti.sub[c];
    } else {
      fail("a getelementptr into a type without members");
    }
  }
  std::vector<uint32_t> ops{base};
  ops.insert(ops.end(), indices.begin(), indices.end());
  return emit(Op::Gep, pointer(t, bt.n), std::move(ops), 0, inbounds ? 0 : 1, source);  // aux 1: not inbounds
}

Value Module::alloca_(Type t, uint32_t align) {
  const Block keep = cur_;
  const bool ended = terminated(0);
  uint32_t term = 0;
  if (ended) {
    term = blocks_[0].insts.back();
    blocks_[0].insts.pop_back();
  }
  cur_ = 0;
  const Value r = emit(Op::Alloca, pointer(t), {u32(1)}, 0, align, t);
  if (ended) blocks_[0].insts.push_back(term);
  cur_ = keep;
  return r;
}

Value Module::insert(Value aggregate, Value element, uint32_t index) {
  const Type t = type_of(aggregate);
  const TypeInfo& ti = types_[t];
  need(ti.kind == TypeKind::Struct && index < ti.sub.size() && type_of(element) == ti.sub[index], "an insertvalue of another type");
  return emit(Op::Insert, t, {aggregate, element, index}, 0, 0, t);
}

Type Module::literal_struct(const std::vector<Type>& members) { return intern({TypeKind::Struct, 0, members, {}}); }

Value Module::extract(Value aggregate, uint32_t index) {
  const TypeInfo t = types_[type_of(aggregate)];
  need((t.kind == TypeKind::Struct || t.kind == TypeKind::Array) && (t.kind == TypeKind::Array ? index < t.n : index < t.sub.size()),
       "an extractvalue past the aggregate");
  const Type r = t.kind == TypeKind::Array ? t.sub[0] : t.sub[index];
  return emit(Op::Extract, r, {aggregate, index}, 0, 0, r);
}

Value Module::atomic_rmw(Rmw op, Value ptr, Value v) {
  const TypeInfo& p = types_[type_of(ptr)];
  need(p.kind == TypeKind::Pointer && p.sub[0] == type_of(v), "an atomic on a pointer to another type");
  return emit(Op::AtomicRmw, type_of(v), {ptr, v}, static_cast<uint8_t>(op), 0, type_of(v));
}

Value Module::cmpxchg(Value ptr, Value expected, Value desired) {
  const Type t = type_of(expected);
  const TypeInfo& p = types_[type_of(ptr)];
  need(p.kind == TypeKind::Pointer && p.sub[0] == t && type_of(desired) == t, "a cmpxchg of other types");
  const Type pair = intern({TypeKind::Struct, 0, {t, i1_}, {}});
  const Value r = emit(Op::CmpXchg, pair, {ptr, expected, desired}, 0, 0, pair);
  return extract(r, 0);
}

void Module::terminate(Op op, std::vector<uint32_t> ops, const std::vector<Block>& succ) {
  const Block from = cur_;
  emit(op, void_, std::move(ops));
  for (Block s : succ) {
    need(s < blocks_.size(), "a branch to a block that is not made");
    blocks_[s].preds.push_back(from);
  }
}

void Module::br(Block to) { terminate(Op::Br, {to}, {to}); }

uint32_t Module::open_end(Block b) {
  need(b < blocks_.size() && terminated(b), "an end opened of a block not ended");
  const uint32_t t = blocks_[b].insts.back();
  blocks_[b].insts.pop_back();
  return t;
}

void Module::close_end(Block b, uint32_t terminator) { blocks_[b].insts.push_back(terminator); }

void Module::retarget(Block b, Block from, Block to) {
  need(b < blocks_.size() && !blocks_[b].insts.empty() && to < blocks_.size(), "a retarget of a block not ended");
  Inst& t = insts_[blocks_[b].insts.back()];
  const size_t first = t.op == Op::CondBr ? 1 : 0;
  need(t.op == Op::Br || t.op == Op::CondBr, "a retarget of a block not ended by a branch");
  for (size_t k = first; k < t.ops.size(); ++k) {
    if (t.ops[k] != from) continue;
    t.ops[k] = to;
    auto& p = blocks_[from].preds;
    p.erase(std::find(p.begin(), p.end(), b));
    blocks_[to].preds.push_back(b);
    return;
  }
  need(false, "a retarget of an edge the block does not have");
}

void Module::cond_br(Value c, Block then_block, Block else_block) {
  need(type_of(c) == i1_, "a branch on a condition not i1");
  terminate(Op::CondBr, {c, then_block, else_block}, {then_block, else_block});
}

void Module::switch_(Value v, Block default_block, const std::vector<std::pair<uint32_t, Block>>& cases) {
  need(type_of(v) == i32_, "a switch on a value not i32");
  std::vector<uint32_t> ops{v, default_block};
  std::vector<Block> succ{default_block};
  for (const auto& [k, b] : cases) {
    ops.push_back(u32(k));
    ops.push_back(b);
    succ.push_back(b);
  }
  terminate(Op::Switch, std::move(ops), succ);
}

void Module::ret() { terminate(Op::Ret, {}, {}); }
void Module::unreachable() { terminate(Op::Unreachable, {}, {}); }

uint32_t Module::variable(Type t) {
  var_types_.push_back(t);
  return static_cast<uint32_t>(var_types_.size() - 1);
}

Value Module::read(uint32_t var) { return emit(Op::Read, var_types_[var], {}, 0, var, var_types_[var]); }

void Module::write(uint32_t var, Value v) {
  if (type_of(v) != var_types_[var]) fail("a variable written with a value of another type");
  emit(Op::Write, void_, {v}, 0, var, var_types_[var]);
}

void Module::permute(size_t from, const std::vector<size_t>& order) {
  need(!finished_, "an instruction after finish()");
  auto& list = blocks_[cur_].insts;
  need(from + order.size() == list.size(), "a permutation of other than a block's last instructions");
  const std::vector<uint32_t> was(list.begin() + static_cast<std::ptrdiff_t>(from), list.end());
  std::vector<bool> seen(order.size());
  for (size_t k = 0; k < order.size(); ++k) {
    need(order[k] < order.size() && !seen[order[k]], "a permutation that is not one");
    seen[order[k]] = true;
    list[from + k] = was[order[k]];
  }
}

void Module::write_before_end(Block b, uint32_t var, Value v) {
  need(!finished_, "an instruction after finish()");
  need(b < blocks_.size() && terminated(b), "a write before the end of a block not ended");
  if (type_of(v) != var_types_[var]) fail("a variable written with a value of another type");
  Inst in;
  in.op = Op::Write;
  in.aux = var;
  in.type = var_types_[var];
  in.ops = {v};
  const uint32_t index = add_inst(std::move(in));
  auto& list = blocks_[b].insts;
  list.insert(list.end() - 1, index);
}

Value Module::resolve(Value v) const {
  while (v < forward_.size() && forward_[v] != kNone) v = forward_[v];
  return v;
}

// ---- DXIL intrinsics ----

namespace {
const char* overload_name(const TypeInfo& t) {
  switch (t.kind) {
    case TypeKind::Half: return "f16";
    case TypeKind::Float: return "f32";
    case TypeKind::Double: return "f64";
    case TypeKind::Int:
      switch (t.n) {
        case 1: return "i1";
        case 8: return "i8";
        case 16: return "i16";
        case 32: return "i32";
        case 64: return "i64";
        default: break;
      }
      break;
    default: break;
  }
  return "void";
}
}  // namespace

Value Module::dx_call(uint32_t opcode, std::string_view klass, Type overload, Type result, const std::vector<Type>& params,
                      Attr attr, const std::vector<Value>& args) {
  std::string name = "dx.op.";
  name += klass;
  if (overload != kNone) {
    name += '.';
    name += overload_name(types_[overload]);
  }
  // Sample, SampleBias, SampleCmp, DerivCoarseX / Y, DerivFineX / Y, CalculateLOD.
  if (opcode == 60 || opcode == 61 || opcode == 64 || (opcode >= 83 && opcode <= 86) || opcode == 81) derivatives_ = true;
  std::vector<Type> p{i32_};
  p.insert(p.end(), params.begin(), params.end());
  const Value fn = declare(name, function(result, p), attr);
  std::vector<Value> a{u32(opcode)};
  a.insert(a.end(), args.begin(), args.end());
  return call(fn, a);
}

Value Module::thread_id(uint32_t axis) { return dx_call(93, "threadId", i32_, i32_, {i32_}, Attr::ReadNone, {u32(axis)}); }
Value Module::group_id(uint32_t axis) { return dx_call(94, "groupId", i32_, i32_, {i32_}, Attr::ReadNone, {u32(axis)}); }
Value Module::thread_id_in_group(uint32_t axis) {
  return dx_call(95, "threadIdInGroup", i32_, i32_, {i32_}, Attr::ReadNone, {u32(axis)});
}
Value Module::flat_thread_id_in_group() { return dx_call(96, "flattenedThreadIdInGroup", i32_, i32_, {}, Attr::ReadNone, {}); }

namespace {
// DXIL's resource properties (the annotateHandle constant): kind in bits 0-7, UAV bit 12.
constexpr uint32_t kPropsUav = 1u << 12;
constexpr uint32_t kPropsRov = 1u << 13;  // a rasterizer ordered UAV
constexpr uint32_t kPropsSamplerCmp = 1u << 15;  // a comparison sampler
}  // namespace

uint32_t Module::declare_resource(const Resource& r) {
  const bool uav = r.c == ResourceClass::Uav;
  if (r.c == ResourceClass::CBuffer) {
    const uint32_t rows = (r.bytes + 15) / 16;
    const Type st = named_struct("struct.am.cbuffer." + std::to_string(rows), {array(vector(i32_, 4), rows)});
    const uint32_t id = static_cast<uint32_t>(cbuffers_.size());
    cbuffers_.push_back(md_node({md_u32(id), md_value(undef(pointer(st))), md_string(""), md_u32(r.space), md_u32(r.reg), md_u32(1),
                                 md_u32(rows * 16), kNone}));
  } else if (r.c == ResourceClass::Sampler) {
    // Sampler type: 0 default, 1 comparison.
    const Type st = named_struct(r.cmp ? "struct.SamplerComparisonState" : "struct.SamplerState", {i32_});
    const uint32_t id = static_cast<uint32_t>(samplers_.size());
    samplers_.push_back(md_node({md_u32(id), md_value(undef(pointer(st))), md_string(""), md_u32(r.space), md_u32(r.reg), md_u32(1),
                                 md_u32(r.cmp ? 1 : 0), kNone}));
  } else {
    Type st = 0;
    Md ext = kNone;
    if (r.kind == ResourceKind::RawBuffer) {
      st = named_struct(uav ? "struct.RWByteAddressBuffer" : "struct.ByteAddressBuffer", {i32_});
      flags_ |= kFlagRawBuffers;
    } else if (r.kind == ResourceKind::StructuredBuffer) {
      need(r.bytes > 0, "a structured buffer without a stride");
      st = named_struct(std::string(uav ? "class.am.RWStructured." : "class.am.Structured.") + std::to_string(r.bytes),
                        {array(i8_, r.bytes)});
      ext = md_node({md_u32(1), md_u32(r.bytes)});  // tag 1: the stride
      flags_ |= kFlagRawBuffers;
    } else if (r.kind == ResourceKind::RTAccelerationStructure) {
      // DXC's declaration of a RaytracingAccelerationStructure: element type tag i32 (4).
      st = named_struct("struct.RaytracingAccelerationStructure", {i32_});
      ext = md_node({md_u32(0), md_u32(4)});
    } else {
      need(r.comps >= 1 && r.comps <= 4, "a typed resource of more than four components");
      const Type elem = r.comp_type == 9 ? f32_ : r.comp_type == 8 ? f16_ : r.comp_type == 6 || r.comp_type == 7 ? i64_ : i32_;
      st = named_struct(std::string(uav ? "class.am.RWTyped." : "class.am.Typed.") + std::to_string(static_cast<int>(r.kind)) + "." +
                            std::to_string(r.comp_type) + "." + std::to_string(r.comps),
                        {r.comps == 1 ? elem : vector(elem, r.comps)});
      // Tag 0: the element type; a UAV of 64-bit integers also tag 3 (DXC's kDxilAtomic64UseTag: its
      // 64-bit atomics, PSV0's UsedByAtomic64).
      if (uav && (r.comp_type == 6 || r.comp_type == 7)) ext = md_node({md_u32(0), md_u32(r.comp_type), md_u32(3), md_value(boolean(true))});
      else ext = md_node({md_u32(0), md_u32(r.comp_type)});
    }
    std::vector<Md>& list = uav ? uavs_ : srvs_;
    const uint32_t id = static_cast<uint32_t>(list.size());
    std::vector<Md> rec{md_u32(id), md_value(undef(pointer(st))), md_string(""), md_u32(r.space), md_u32(r.reg), md_u32(1),
                        md_u32(static_cast<uint32_t>(r.kind))};
    if (uav) {
      // Globally coherent, has a counter, rasterizer ordered.
      const Md f = md_value(boolean(false));
      rec.insert(rec.end(), {f, f, md_value(boolean(r.rov)), ext});
    } else {
      rec.insert(rec.end(), {md_u32(0), ext});
    }
    list.push_back(md_node(rec));
  }
  resources_.push_back(r);
  return static_cast<uint32_t>(resources_.size() - 1);
}

Value Module::resource_handle(uint32_t resource) {
  const Resource& r = resources_[resource];
  const Value bind = aggregate(res_bind_, {u32(r.reg), u32(r.reg), u32(r.space), u8(static_cast<uint8_t>(r.c))});
  return dx_call(217, "createHandleFromBinding", kNone, handle_, {res_bind_, i32_, i1_}, Attr::ReadNone, {bind, u32(r.reg), boolean(false)});
}

Value Module::annotate(Value handle, uint32_t resource) {
  const Resource& r = resources_[resource];
  const uint32_t uav = r.c == ResourceClass::Uav ? kPropsUav : 0u;
  uint32_t p0 = static_cast<uint32_t>(r.kind) | uav | (r.rov ? kPropsRov : 0u), p1 = 0;
  if (r.c == ResourceClass::CBuffer) {
    p0 = static_cast<uint32_t>(ResourceKind::CBuffer);
    p1 = (r.bytes + 15) / 16 * 16;
  } else if (r.c == ResourceClass::Sampler) {
    p0 = static_cast<uint32_t>(ResourceKind::Sampler) | (r.cmp ? kPropsSamplerCmp : 0u);
  } else if (r.kind == ResourceKind::StructuredBuffer) {
    p1 = r.bytes;
  } else if (r.kind != ResourceKind::RawBuffer && r.kind != ResourceKind::RTAccelerationStructure) {
    p1 = r.comp_type | (uint32_t{r.comps} << 8);
  }
  const Value props = aggregate(res_props_, {u32(p0), u32(p1)});
  return dx_call(216, "annotateHandle", kNone, handle_, {handle_, res_props_}, Attr::ReadNone, {handle, props});
}

Value Module::bind_raw_buffer(ResourceClass c, uint32_t space, uint32_t reg) {
  need(c == ResourceClass::Uav || c == ResourceClass::Srv, "a raw buffer bound as neither SRV nor UAV");
  const uint32_t r = declare_resource({c, ResourceKind::RawBuffer, space, reg});
  return annotate(resource_handle(r), r);
}

Value Module::bind_cbuffer(uint32_t space, uint32_t reg, uint32_t bytes) {
  Resource d{ResourceClass::CBuffer, ResourceKind::CBuffer, space, reg};
  d.bytes = bytes;
  const uint32_t r = declare_resource(d);
  return annotate(resource_handle(r), r);
}

Value Module::heap_raw_buffer(Value index, bool uav, bool non_uniform) {
  flags_ |= kFlagRawBuffers;
  return heap_handle(index, false, non_uniform, static_cast<uint32_t>(ResourceKind::RawBuffer) | (uav ? kPropsUav : 0u), 0);
}

Value Module::heap_handle(Value index, bool sampler_heap, bool non_uniform, uint32_t props0, uint32_t props1) {
  flags_ |= sampler_heap ? kFlagHeapSamplers : kFlagHeapResources;
  if (!sampler_heap && (props0 & kPropsUav)) heap_uavs_ = true;
  // An index the program does not know as a constant: at most the heap's null slot (lift.h).
  if (values_[index].kind != ValueKind::Int) {
    index = dx_call(40, "binary", i32_, i32_, {i32_, i32_}, Attr::ReadNone,
                    {index, u32(sampler_heap ? am::shader::kLiftSamplerNullSlot : am::shader::kLiftViewNullSlot)});  // UMin
  }
  const Value h = dx_call(218, "createHandleFromHeap", kNone, handle_, {i32_, i1_, i1_}, Attr::ReadNone,
                          {index, boolean(sampler_heap), boolean(non_uniform)});
  const Value props = aggregate(res_props_, {u32(props0), u32(props1)});
  return dx_call(216, "annotateHandle", kNone, handle_, {handle_, res_props_}, Attr::ReadNone, {h, props});
}

// A heap structured buffer's stride, a heap constant buffer's size (kSizeFromUses): the least its
// accesses need (DXC writes the declared type's; the console compiler does not read it: lab, the
// same code with 4 and 256). A structured buffer: the furthest byte an access reaches in the
// element, rounded up to 4; a constant buffer: 16 bytes a row up to the last row read.
bool Module::size_heap_handles(std::string& error) {
  std::unordered_map<Value, uint32_t> size;  // annotateHandle's result -> bytes
  for (const Inst& in : insts_) {
    if (in.op != Op::Call || in.ops.size() < 4 || functions_[values_[in.ops[0]].bits].name != "dx.op.annotateHandle") continue;
    const Value props = resolve(in.ops[3]);
    if (values_[props].kind != ValueKind::Aggregate) continue;
    uint64_t p1 = 0;
    if (constant_int(aggregate_elements(props)[1], p1) && p1 == kSizeFromUses) size[in.result] = 0;
  }
  if (size.empty()) return true;
  for (const Inst& in : insts_) {
    if (in.op != Op::Call || in.ops.size() < 3 || (in.result != kNone && resolve(in.result) != in.result)) continue;
    const auto it = size.find(resolve(in.ops[2]));
    if (it == size.end()) continue;
    const std::string& n = functions_[values_[in.ops[0]].bits].name;
    const uint32_t width = n.ends_with("16") ? 2 : n.ends_with("64") ? 8 : 4;
    uint64_t at = 0, mask = 0;
    if (n.starts_with("dx.op.rawBufferLoad.") && in.ops.size() >= 6 && constant_int(in.ops[4], at) && constant_int(in.ops[5], mask)) {
      it->second = std::max<uint32_t>(it->second, static_cast<uint32_t>(at) + width * static_cast<uint32_t>(std::bit_width(mask)));
    } else if (n.starts_with("dx.op.rawBufferStore.") && in.ops.size() >= 10 && constant_int(in.ops[4], at) && constant_int(in.ops[9], mask)) {
      it->second = std::max<uint32_t>(it->second, static_cast<uint32_t>(at) + width * static_cast<uint32_t>(std::bit_width(mask)));
    } else if (n.starts_with("dx.op.cbufferLoadLegacy.") && in.ops.size() >= 4 && constant_int(in.ops[3], at)) {
      it->second = std::max<uint32_t>(it->second, (static_cast<uint32_t>(at) + 1) * 16);
    } else if (n != "dx.op.getDimensions") {
      error = "a heap structured or constant buffer read by " + n + " at an offset not constant (its size is not in the code)";
      return false;
    }
  }
  for (Inst& in : insts_) {
    if (in.op != Op::Call || in.result == kNone) continue;
    const auto it = size.find(in.result);
    if (it == size.end()) continue;
    const Value props = resolve(in.ops[3]);
    in.ops[3] = aggregate(res_props_, {aggregate_elements(props)[0], u32(std::max<uint32_t>(4, (it->second + 3) & ~3u))});
  }
  return true;
}

Value Module::raw_load(Type t, Value handle, Value offset, uint32_t mask, uint32_t align, Value in_element) {
  const std::string n = std::string("dx.types.ResRet.") + overload_name(types_[t]);
  const Type rr = named_struct(n, {t, t, t, t, i32_});
  return dx_call(139, "rawBufferLoad", t, rr, {handle_, i32_, i32_, i8_, i32_}, Attr::ReadOnly,
                 {handle, offset, in_element == kNone ? undef(i32_) : in_element, u8(static_cast<uint8_t>(mask)), u32(align)});
}

void Module::raw_store(Value handle, Value offset, const std::vector<Value>& v, uint32_t align, Value in_element) {
  need(!v.empty() && v.size() <= 4, "a raw store of no values or more than four");
  const Type t = type_of(v[0]);
  std::vector<Value> args{handle, offset, in_element == kNone ? undef(i32_) : in_element};
  for (size_t k = 0; k < 4; ++k) args.push_back(k < v.size() ? v[k] : undef(t));
  args.push_back(u8(static_cast<uint8_t>((1u << v.size()) - 1u)));
  args.push_back(u32(align));
  dx_call(140, "rawBufferStore", t, void_, {handle_, i32_, i32_, t, t, t, t, i8_, i32_}, Attr::None, args);
}

Value Module::bind_typed(ResourceClass c, ResourceKind kind, uint32_t space, uint32_t reg, uint8_t comp_type, uint8_t comps) {
  need(c == ResourceClass::Uav || c == ResourceClass::Srv, "a typed resource bound as neither SRV nor UAV");
  Resource d{c, kind, space, reg};
  d.comp_type = comp_type;
  d.comps = comps;
  const uint32_t r = declare_resource(d);
  return annotate(resource_handle(r), r);
}

Value Module::buffer_load(Type t, Value handle, Value index) {
  const std::string n = std::string("dx.types.ResRet.") + overload_name(types_[t]);
  const Type rr = named_struct(n, {t, t, t, t, i32_});
  return dx_call(68, "bufferLoad", t, rr, {handle_, i32_, i32_}, Attr::ReadOnly, {handle, index, undef(i32_)});
}

void Module::buffer_store(Value handle, Value index, const std::vector<Value>& v4, uint8_t mask) {
  need(v4.size() == 4, "a typed buffer store of other than four values");
  const Type t = type_of(v4[0]);
  dx_call(69, "bufferStore", t, void_, {handle_, i32_, i32_, t, t, t, t, i8_}, Attr::None,
          {handle, index, undef(i32_), v4[0], v4[1], v4[2], v4[3], u8(mask)});
}

Value Module::cbuffer_row(Value handle, Value row) {
  const Type cr = named_struct("dx.types.CBufRet.i32", {i32_, i32_, i32_, i32_});
  return dx_call(59, "cbufferLoadLegacy", i32_, cr, {handle_, i32_}, Attr::ReadOnly, {handle, row});
}

void Module::set_compute(uint32_t x, uint32_t y, uint32_t z, uint32_t wave_size) {
  stage_ = Stage::Compute;
  threads_[0] = x;
  threads_[1] = y;
  threads_[2] = z;
  wave_size_ = wave_size;
}

uint32_t Module::add_input(const SigElement& e) {
  inputs_.push_back(e);
  return static_cast<uint32_t>(inputs_.size() - 1);
}

uint32_t Module::add_output(const SigElement& e) {
  outputs_.push_back(e);
  return static_cast<uint32_t>(outputs_.size() - 1);
}

Value Module::load_input(uint32_t id, uint8_t col, bool is_float) {
  const Type t = is_float ? f32_ : i32_;
  return dx_call(4, "loadInput", t, t, {i32_, i32_, i8_, i32_}, Attr::ReadNone, {u32(id), u32(0), u8(col), undef(i32_)});
}

void Module::store_output(uint32_t id, uint8_t col, Value v) {
  const Type t = type_of(v);
  dx_call(5, "storeOutput", t, void_, {i32_, i32_, i8_, t}, Attr::None, {u32(id), u32(0), u8(col), v});
}

void Module::set_mesh(uint32_t x, uint32_t y, uint32_t z, uint32_t max_vertices, uint32_t max_primitives, uint32_t topology) {
  stage_ = Stage::Mesh;
  threads_[0] = x;
  threads_[1] = y;
  threads_[2] = z;
  mesh_vertices_ = max_vertices;
  mesh_primitives_ = max_primitives;
  mesh_topology_ = topology;
}

void Module::set_geometry(uint32_t input_primitive, uint32_t max_vertices, uint32_t topology) {
  stage_ = Stage::Geometry;
  gs_input_ = input_primitive;
  gs_max_vertices_ = max_vertices;
  gs_topology_ = topology;
}

Value Module::load_input_vertex(uint32_t id, uint8_t col, uint32_t vertex, bool is_float) {
  const Type t = is_float ? f32_ : i32_;
  return dx_call(4, "loadInput", t, t, {i32_, i32_, i8_, i32_}, Attr::ReadNone, {u32(id), u32(0), u8(col), u32(vertex)});
}

void Module::emit_stream(uint8_t stream) {
  dx_call(97, "emitStream", kNone, void_, {i8_}, Attr::None, {u8(stream)});
}

void Module::cut_stream(uint8_t stream) {
  dx_call(98, "cutStream", kNone, void_, {i8_}, Attr::None, {u8(stream)});
}

void Module::store_vertex_output(uint32_t id, uint8_t col, Value v, Value vertex) {
  const Type t = type_of(v);
  dx_call(171, "storeVertexOutput", t, void_, {i32_, i32_, i8_, t, i32_}, Attr::None, {u32(id), u32(0), u8(col), v, vertex});
}

Value Module::attribute_at_vertex(uint32_t id, uint8_t col, uint8_t vertex) {
  return dx_call(137, "attributeAtVertex", f32_, f32_, {i32_, i32_, i8_, i8_}, Attr::ReadNone, {u32(id), u32(0), u8(col), u8(vertex)});
}

// ---- finishing: SSA, checks, metadata ----

// Reachable blocks in reverse postorder, and their predecessors (from reachable blocks only).
bool Module::compute_order(std::string& error) {
  // Reachable blocks in reverse postorder (an explicit stack: programs have 100,000s of blocks).
  const size_t nb = blocks_.size();
  std::vector<uint8_t> seen(nb, 0);
  // Successors are visited first to last, so a branch's first target follows it (as compilers
  // lay blocks out: a loop's body before its exit).
  struct Visit {
    Block b;
    size_t next;
    std::vector<Block> succ;
  };
  std::vector<Visit> stack;
  std::vector<Block> post;
  const auto successors = [&](Block b) {
    std::vector<Block> s;
    if (!terminated(b)) return s;
    each_successor(insts_[blocks_[b].insts.back()], [&](uint32_t x) { s.push_back(x); });
    return s;
  };
  seen[0] = 1;
  stack.push_back({0, 0, successors(0)});
  while (!stack.empty()) {
    Visit& v = stack.back();
    if (v.next == v.succ.size()) {
      post.push_back(v.b);
      stack.pop_back();
      continue;
    }
    const Block s = v.succ[v.next++];
    if (!seen[s]) {
      seen[s] = 1;
      stack.push_back({s, 0, successors(s)});
    }
  }
  order_.assign(post.rbegin(), post.rend());
  for (Block b : order_) {
    if (!terminated(b)) {
      error = "block " + std::to_string(b) + " has no terminator";
      return false;
    }
  }
  // Predecessors from reachable blocks only.
  for (auto& b : blocks_) b.preds.clear();
  for (Block b : order_) each_successor(insts_[blocks_[b].insts.back()], [&](uint32_t s) { blocks_[s].preds.push_back(b); });
  return true;
}

// A pixel program's arbitrary inputs no loadInput or attributeAtVertex reads: out of its signature,
// the others' ids renumbered in their reads.
void Module::drop_unread_inputs() {
  std::vector<uint8_t> read(inputs_.size(), 0);
  std::vector<Inst*> reads;
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      Inst& in = insts_[ii];
      if (in.op != Op::Call || (in.result != kNone && resolve(in.result) != in.result)) continue;
      const std::string& n = functions_[values_[in.ops[0]].bits].name;
      if (n.rfind("dx.op.loadInput.", 0) != 0 && n.rfind("dx.op.attributeAtVertex.", 0) != 0) continue;
      uint64_t id = 0;
      if (!constant_int(in.ops[2], id) || id >= inputs_.size()) return;  // (an id not known: all kept)
      read[id] = 1;
      reads.push_back(&in);
    }
  }
  std::vector<uint32_t> now(inputs_.size(), kNone);
  std::vector<SigElement> kept;
  std::vector<uint8_t> masks;
  for (size_t k = 0; k < inputs_.size(); ++k) {
    if (!read[k] && inputs_[k].kind == 0) continue;
    now[k] = static_cast<uint32_t>(kept.size());
    kept.push_back(inputs_[k]);
    masks.push_back(input_masks_[k]);
  }
  if (kept.size() == inputs_.size()) return;
  for (Inst* in : reads) {
    uint64_t id = 0;
    constant_int(in->ops[2], id);
    in->ops[2] = u32(now[id]);
  }
  inputs_ = std::move(kept);
  input_masks_ = std::move(masks);
  // dx.viewIdState ({input scalars, output scalars, then a mask a scalar}): as many input scalars as
  // the kept rows reach (the dropped ones had no output depending on them).
  if (view_id_state_.size() >= 2) {
    uint32_t n = 0;
    for (const SigElement& e : inputs_) {
      if (e.row >= 0) n = std::max<uint32_t>(n, (static_cast<uint32_t>(e.row) + e.rows - 1) * 4 + e.col + e.cols);
    }
    if (n < view_id_state_[0]) {
      view_id_state_[0] = n;
      view_id_state_.resize(2 + size_t{n});
    }
  }
}

bool Module::finish(std::string& error) {
  if (finished_) return true;
  if (!compute_order(error)) return false;
  build_ssa();
  // AM_DXIL_NO_OPT=1: the module as made (to compare what the optimizer does).
  if (!GetEnvironmentVariableA("AM_DXIL_NO_OPT", nullptr, 0)) optimize();
  if (!size_heap_handles(error)) return false;
  // The walks of the console's ray-tracing structures (the PC form; the console form keeps them).
  if (ray_queries_ && !ray_queries(error)) return false;
  if (mesh_guard_ && !mesh_count_guard(error)) return false;
  if (dxc_layout_) {
    mesh_outputs();
    if (!chains_kept_) index_arrays();
    bool_flags();
    retype_floats();
    hoist_common();
    sink_to_uses();
  }
  if (flatten_ && !flatten_unstructured(error)) return false;
  // Blocks in the order the maker gave (where it gave one; the entry first; dominators must come
  // before what they dominate, as a forward-only program's code order has it).
  if (!layout_.empty() && !order_.empty()) {
    const auto key = [&](Block b) { return b < layout_.size() ? layout_[b] : UINT64_MAX; };
    std::stable_sort(order_.begin() + 1, order_.end(), [&](Block a, Block b) { return key(a) < key(b); });
  }
  // Lab (scripts\orders.py): AM_MOVE=<block>:<from>:<to>[;...] moves the block's (in written order)
  // instruction `from` to `to`, if nothing it crosses depends on it or it on that, and no memory
  // write or synchronization is crossed by a memory access. Finds the order DXC made a program in.
  char moves[512] = {};
  const DWORD moves_n = moves_.empty() ? GetEnvironmentVariableA("AM_MOVE", moves, sizeof moves) : 0;
  if (!moves_.empty() && moves_.size() < sizeof moves) std::memcpy(moves, moves_.data(), moves_.size());
  const bool any_moves = !moves_.empty() || (moves_n && moves_n < sizeof moves);
  char* rest = nullptr;
  for (char* mv = any_moves ? strtok_s(moves, ";", &rest) : nullptr; mv; mv = strtok_s(nullptr, ";", &rest)) {
    unsigned bi = 0, from = 0, to = 0;
    char x = 0;
    if (sscanf_s(mv, "%u:%u:%c", &bi, &from, &x, 1u) == 3 && x == 'x' && bi < order_.size()) {
      // <block>:<i>:x swaps a commutative instruction's two operands.
      size_t n = 0;
      for (const uint32_t ii : blocks_[order_[bi]].insts) {
        Inst& in = insts_[ii];
        if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
        if (n++ != from) continue;
        const auto c = static_cast<Bin>(in.code);
        if (in.op == Op::Bin && (c == Bin::Add || c == Bin::Mul || c == Bin::And || c == Bin::Or || c == Bin::Xor)) {
          std::swap(in.ops[0], in.ops[1]);
        } else {
          std::fprintf(stderr, "AM_MOVE %s: refused\n", mv);
        }
        break;
      }
      continue;
    }
    if (sscanf_s(mv, "%u:%u:%u", &bi, &from, &to) == 3 && bi < order_.size()) {
      std::vector<uint32_t>& list = blocks_[order_[bi]].insts;
      const auto touches_memory = [&](const Inst& in, bool& writes) {
        writes = false;
        switch (in.op) {
          case Op::Load: return true;
          case Op::Store:
          case Op::AtomicRmw:
          case Op::CmpXchg: writes = true; return true;
          case Op::Call: {
            const Attr a = functions_[values_[in.ops[0]].bits].attr;
            writes = a != Attr::ReadNone && a != Attr::ReadOnly;
            return a != Attr::ReadNone;
          }
          default: return false;
        }
      };
      const auto uses = [&](const Inst& user, uint32_t def) {
        if (insts_[def].result == kNone) return false;
        for (size_t k = user.op == Op::Call ? 1 : 0; k < user.ops.size(); ++k) {
          if (user.op == Op::Extract && k > 0) break;
          if (user.op == Op::Br || ((user.op == Op::CondBr || user.op == Op::Switch) && k > 0)) break;
          if (resolve(user.ops[k]) == resolve(insts_[def].result)) return true;
        }
        return false;
      };
      // Positions count the instructions written (not reads of registers, nor forwarded values).
      std::vector<size_t> at;
      for (size_t k = 0; k < list.size(); ++k) {
        const Inst& in = insts_[list[k]];
        if (in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result)) at.push_back(k);
      }
      bool ok = from != to && from + 1 < at.size() && to + 1 < at.size();
      for (size_t k = std::min(from, to); ok && k <= std::max(from, to); ++k) {
        if (k == from) continue;
        const uint32_t a = list[at[from]], c = list[at[k]];
        ok = !(to < from ? uses(insts_[a], c) : uses(insts_[c], a));
        bool wa = false, wc = false;
        if (ok && touches_memory(insts_[a], wa) && touches_memory(insts_[c], wc)) ok = !wa && !wc;
      }
      if (ok) {
        const uint32_t a = list[at[from]];
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(at[from]));
        // Before the instruction at `to` moving up, after it moving down (the erase shifted it).
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(at[to]), a);
      } else {
        std::fprintf(stderr, "AM_MOVE %s: refused\n", mv);
      }
    }
  }
  // [branch] on each conditional branch whose targets both come later (an if, not a loop's
  // latch): its aux 1, and one distinct node {itself, "dx.controlflow.hints", 1} for them all.
  if (branch_hints_) {
    std::vector<uint32_t> at(blocks_.size(), UINT32_MAX);
    for (size_t i = 0; i < order_.size(); ++i) at[order_[i]] = static_cast<uint32_t>(i);
    for (size_t i = 0; i < order_.size(); ++i) {
      Inst& t = insts_[blocks_[order_[i]].insts.back()];
      if (t.op != Op::CondBr) continue;
      const uint32_t a = at[t.ops[1]], b = at[t.ops[2]];
      t.aux = a != UINT32_MAX && b != UINT32_MAX && a > i && b > i ? 1 : 0;
      if (t.aux && branch_hint_ == kNone) {
        const Md s = md_string("dx.controlflow.hints"), one = md_u32(1);
        md_.push_back({MdInfo::Distinct, {}, 0, {kNone, s, one}});
        branch_hint_ = static_cast<Md>(md_.size() - 1);
        md_[branch_hint_].ops[0] = branch_hint_;
      }
    }
  }
  // Declarations and globals something left uses (an instruction dropped may have been their last).
  for (auto& f : functions_) f.used = f.body;
  for (auto& g : globals_) g.used = g.keep;
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
        const bool blocks_in_ops = in.op == Op::Br || in.op == Op::CondBr || in.op == Op::Switch || in.op == Op::Phi;
        for (size_t k = 0; k < in.ops.size(); ++k) {
          // Blocks are not values: a br has only its block; a conditional branch or switch, its
          // condition first; a phi, value and block pairs.
          if (blocks_in_ops && (in.op == Op::Br || (in.op == Op::Phi ? (k & 1) != 0 : k > 0))) continue;
          if ((in.op == Op::Extract && k > 0) || (in.op == Op::Insert && k > 1)) break;
          const Value v = resolve(in.ops[k]);
          if (v >= values_.size()) continue;
          if (values_[v].kind == ValueKind::Function) {
            functions_[values_[v].bits].used = true;
          }
          if (values_[v].kind == ValueKind::Global) globals_[values_[v].bits].used = true;
        }
      }
    }
  }
  // Shader flags from what the program does; the signatures' usage masks from its loads and
  // stores (attributeAtVertex reads count for no mask, as DXC has it).
  input_masks_.assign(inputs_.size(), 0);
  output_masks_.assign(outputs_.size(), 0);
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.op == Op::Read || in.op == Op::Write) continue;
      if (in.result != kNone && resolve(in.result) != in.result) continue;  // folded or dead: not written
      if (in.result != kNone) {
        const Type t = values_[in.result].type;
        if (t == i64_) flags_ |= kFlagInt64;
        if (t == f16_) flags_ |= kFlagLowPrecision;
        if (t == f64_) flags_ |= kFlagDouble;
        // Double division and conversions between doubles and integers need DXIL's double
        // extensions (as DXC decides it).
        if (in.op == Op::Bin && t == f64_ && static_cast<Bin>(in.code) == Bin::SDiv) flags_ |= kFlagDoubleExtensions;
        if (in.op == Op::Cast) {
          const Cast c = static_cast<Cast>(in.code);
          if ((c == Cast::UiToFp || c == Cast::SiToFp) && t == f64_) flags_ |= kFlagDoubleExtensions;
          if ((c == Cast::FpToUi || c == Cast::FpToSi) && values_[in.ops[0]].type == f64_) flags_ |= kFlagDoubleExtensions;
        }
      }
      if (in.op == Op::Call) {
        const std::string& n = functions_[values_[in.ops[0]].bits].name;
        uint64_t opcode = 0;
        if (n == "dx.op.tertiary.f64" && constant_int(in.ops[1], opcode) && opcode == 47) flags_ |= kFlagDoubleExtensions;  // fma
        // A sample's clamp (its last operand) that is neither undef nor zero: tiled resources.
        const auto starts = [&](std::string_view p) { return std::string_view(n).substr(0, p.size()) == p; };
        if (starts("dx.op.sampleGrad.") || starts("dx.op.sample.") ||
            starts("dx.op.sampleBias.") || starts("dx.op.sampleCmp.")) {
          const Value clamp = resolve(in.ops.back());
          if (!(is_constant(clamp) && values_[clamp].bits == 0)) flags_ |= kFlagTiledResources;
        }
        if (starts("dx.op.loadInput.") || starts("dx.op.storeOutput.") || starts("dx.op.storeVertexOutput.")) {
          const bool load = starts("dx.op.loadInput.");
          uint64_t id = 0, col = 0;
          std::vector<uint8_t>& masks = load ? input_masks_ : output_masks_;
          if (constant_int(in.ops[2], id) && constant_int(in.ops[4], col) && id < masks.size() && col < 8) {
            masks[id] |= static_cast<uint8_t>(1u << col);
            if (load && inputs_[id].kind == 28) flags_ |= kFlagBarycentrics;
          }
        }
        if (starts("dx.op.attributeAtVertex.")) flags_ |= kFlagBarycentrics;
        if (n.compare(0, 10, "dx.op.wave") == 0 || n.compare(0, 10, "dx.op.quad") == 0) flags_ |= kFlagWaveOps;
        if (n == "dx.op.createHandleFromHeap") {
          uint64_t sampler = 0;
          if (constant_int(in.ops[3], sampler) && sampler) flags_ |= kFlagHeapSamplers;
        }
      }
    }
  }
  if (stage_ != Stage::Compute && stage_ != Stage::Pixel && !uavs_.empty()) flags_ |= kFlagUavsEveryStage;
  if (drop_unread_inputs_ && stage_ == Stage::Pixel) drop_unread_inputs();
  entry_metadata();
  finished_ = true;
  return true;
}

void Module::entry_metadata() {
  // Drivers read the producer's name: AMD's compiler crashes on a module without one.
  named_metadata("llvm.ident", {md_node({md_string(producer_)})});
  // Shader model 6.6; 6.7 for helper lanes in wave operations (6.6 has no such attribute).
  const uint32_t minor = helper_lanes_ ? 7u : 6u;
  named_metadata("dx.version", {md_node({md_u32(1), md_u32(minor)})});
  // Validator 1.6 (1.7): the first for the shader model, so any newer validator takes the module.
  // Derivatives in compute (SM 6.6) pass only validator 1.8's per-stage operation masks.
  named_metadata("dx.valver", {md_node({md_u32(1), md_u32(stage_ == Stage::Compute && derivatives_ ? 8u : minor)})});
  const char* kind = stage_ == Stage::Compute ? "cs" : stage_ == Stage::Vertex ? "vs" : stage_ == Stage::Pixel ? "ps" : stage_ == Stage::Geometry ? "gs" : "ms";
  named_metadata("dx.shaderModel", {md_node({md_string(kind), md_u32(6), md_u32(minor)})});
  Md resources = kNone;
  if (!srvs_.empty() || !uavs_.empty() || !cbuffers_.empty() || !samplers_.empty()) {
    const auto list = [&](const std::vector<Md>& l) { return l.empty() ? kNone : md_node(l); };
    resources = md_node({list(srvs_), list(uavs_), list(cbuffers_), list(samplers_)});
    named_metadata("dx.resources", {resources});
  }
  flags_md_ = md_value(u64(flags_));
  std::vector<Md> props{md_u32(0), flags_md_};
  if (stage_ == Stage::Compute) {
    props.push_back(md_u32(4));
    props.push_back(md_node({md_u32(threads_[0]), md_u32(threads_[1]), md_u32(threads_[2])}));
  }
  if (stage_ == Stage::Mesh) {
    // The mesh state: {group, most vertices, most primitives, topology, payload bytes}.
    props.push_back(md_u32(9));
    props.push_back(md_node({md_node({md_u32(threads_[0]), md_u32(threads_[1]), md_u32(threads_[2])}), md_u32(mesh_vertices_),
                             md_u32(mesh_primitives_), md_u32(mesh_topology_), md_u32(0)}));
  }
  if (stage_ == Stage::Geometry) {
    // The geometry state: {input primitive, most vertices, stream mask, topology, instances}.
    props.push_back(md_u32(1));
    props.push_back(md_node({md_u32(gs_input_), md_u32(gs_max_vertices_), md_u32(1), md_u32(gs_topology_), md_u32(1)}));
  }
  if (wave_size_) {
    props.push_back(md_u32(11));
    props.push_back(md_node({md_u32(wave_size_)}));
  }
  // Signatures: {inputs, outputs, patch constants}; each element {id, name, component type,
  // semantic kind, {indices}, interpolation, rows, columns, start row, start column, {3: mask}}.
  Md signatures = kNone;
  if (!inputs_.empty() || !outputs_.empty()) {
    const auto i8md = [&](int v) { return md_value(u8(static_cast<uint8_t>(v))); };
    const auto list = [&](const std::vector<SigElement>& els, const std::vector<uint8_t>& masks) {
      if (els.empty()) return kNone;
      std::vector<Md> nodes;
      for (size_t k = 0; k < els.size(); ++k) {
        const SigElement& e = els[k];
        const Md ext = masks[k] ? md_node({md_u32(3), md_u32(masks[k])}) : kNone;
        nodes.push_back(md_node({md_u32(static_cast<uint32_t>(k)), md_string(e.name), i8md(e.comp), i8md(e.kind),
                                 md_node({md_u32(e.index)}), i8md(e.interp), md_u32(e.rows), i8md(e.cols),
                                 md_u32(static_cast<uint32_t>(e.row)), i8md(e.col), ext}));
      }
      return md_node(nodes);
    };
    signatures = md_node({list(inputs_, input_masks_), list(outputs_, output_masks_), kNone});
  }
  if (!view_id_state_.empty()) {
    std::vector<Value> words;
    for (const uint32_t w : view_id_state_) words.push_back(u32(w));
    named_metadata("dx.viewIdState", {md_node({md_value(aggregate(array(i32_, static_cast<uint32_t>(words.size())), words))})});
  }
  const Md entry = md_node({md_value(main_), md_string("main"), signatures, resources, md_node(props)});
  named_metadata("dx.entryPoints", {entry});
}

// Branches the driver need not see: a small triangle or diamond whose arms only compute (no
// stores, calls with effects, wave or quad operations, derivatives, or loads from memory a bad
// index could miss) runs both arms in the block that branched, the join's phis becoming selects;
// a block with one successor that has no other predecessor is merged with it. What DXC's
// SimplifyCFG does for the programs it compiles; every block costs the driver's compiler.
void Module::simplify_cfg() {
  constexpr size_t kSpeculate = 48;  // instructions both arms may hold together
  const auto term = [&](Block x) -> Inst& { return insts_[blocks_[x].insts.back()]; };
  const auto live = [&](const Inst& in) { return in.result == kNone || resolve(in.result) == in.result; };
  const auto only_pred = [&](Block x, Block p) { return blocks_[x].preds.size() == 1 && blocks_[x].preds[0] == p; };
  const auto br_to = [&](Block x, Block& to) {
    const Inst& t = term(x);
    if (t.op != Op::Br) return false;
    to = t.ops[0];
    return true;
  };
  const auto has_live_phi = [&](Block x) {
    for (uint32_t pi : blocks_[x].phis) {
      if (live(insts_[pi])) return true;
    }
    return false;
  };
  const auto incoming = [&](const Inst& phi, Block from) -> Value {
    for (size_t k = 0; k + 1 < phi.ops.size(); k += 2) {
      if (phi.ops[k + 1] == from) return phi.ops[k];
    }
    return kNone;
  };
  // The cost of running a block's body unconditionally, or kNone if it must not be.
  const auto spec_cost = [&](Block x) -> size_t {
    size_t cost = 0;
    const auto& list = blocks_[x].insts;
    for (size_t k = 0; k + 1 < list.size(); ++k) {
      const Inst& in = insts_[list[k]];
      if (in.op == Op::Read || in.op == Op::Write || !live(in)) continue;
      switch (in.op) {
        case Op::Cast:
        case Op::Cmp:
        case Op::Select:
        case Op::Gep:
        case Op::Insert:
        case Op::Extract: break;
        case Op::Bin: {
          const Bin op = static_cast<Bin>(in.code);
          uint64_t d = 0;
          const bool division = op == Bin::UDiv || op == Bin::SDiv || op == Bin::URem || op == Bin::SRem;
          if (division && is_int(values_[in.result].type) && !(constant_int(in.ops[1], d) && d != 0)) return kNone;
          break;
        }
        case Op::Call: {
          if (in.result == kNone) return kNone;
          const FunctionInfo& f = functions_[values_[in.ops[0]].bits];
          if (f.attr != Attr::ReadNone && f.attr != Attr::ReadOnly) return kNone;
          const std::string_view n(f.name);
          if (n.substr(0, 10) == "dx.op.wave" || n.substr(0, 10) == "dx.op.quad" || n.substr(0, 18) == "dx.op.isHelperLane") return kNone;
          uint64_t opcode = 0;
          if (constant_int(in.ops[1], opcode) && opcode >= 83 && opcode <= 86) return kNone;  // derivatives
          break;
        }
        default: return kNone;
      }
      ++cost;
    }
    return cost;
  };
  const auto move_body = [&](Block from, Block into) {
    auto& dst = blocks_[into].insts;
    const uint32_t t = dst.back();
    dst.pop_back();
    const auto& src = blocks_[from].insts;
    dst.insert(dst.end(), src.begin(), src.end() - 1);
    dst.push_back(t);
    blocks_[from].insts.clear();
    blocks_[from].phis.clear();
  };
  const auto add_select = [&](Block into, Value c, Value a, Value b) {
    const Type t = values_[resolve(a)].type;
    Inst in;
    in.op = Op::Select;
    in.type = t;
    in.ops = {c, a, b};
    const uint32_t index = static_cast<uint32_t>(insts_.size());
    in.result = add_value(ValueKind::Inst, t, index);
    insts_.push_back(std::move(in));
    auto& list = blocks_[into].insts;
    list.insert(list.end() - 1, index);
    forward_.resize(values_.size(), kNone);
    return insts_[index].result;
  };
  const auto fwd = [&](Value from, Value to) {
    forward_.resize(values_.size(), kNone);
    forward_[from] = to;
  };
  std::string error;
  for (int sweep = 0; sweep < 64; ++sweep) {
    bool changed = false;
    std::vector<uint8_t> touched(blocks_.size(), 0);
    const auto free = [&](std::initializer_list<Block> bs) {
      for (Block x : bs) {
        if (touched[x]) return false;
      }
      return true;
    };
    const auto touch = [&](std::initializer_list<Block> bs) {
      for (Block x : bs) touched[x] = 1;
    };
    const std::vector<Block> order = order_;
    for (const Block b : order) {
      if (blocks_[b].insts.empty() || touched[b]) continue;
      Inst& t = term(b);
      if (t.op == Op::CondBr) {
        const Value c = t.ops[0];
        const Block bt = t.ops[1], bf = t.ops[2];
        if (bt == bf || bt == b || bf == b) continue;
        Block jt = kNone, jf = kNone;
        // (Under DXC's layout the branches are DXC's: the console code kept them.)
        const bool arm_t = !dxc_layout_ && only_pred(bt, b) && br_to(bt, jt) && !has_live_phi(bt);
        const bool arm_f = !dxc_layout_ && only_pred(bf, b) && br_to(bf, jf) && !has_live_phi(bf);
        // A diamond: both arms meet at a block with only them before it.
        if (arm_t && arm_f && jt == jf && jt != b && blocks_[jt].preds.size() == 2 && free({b, bt, bf, jt})) {
          const size_t ct = spec_cost(bt), cf = spec_cost(bf);
          if (ct != kNone && cf != kNone && ct + cf <= kSpeculate) {
            move_body(bt, b);
            move_body(bf, b);
            for (uint32_t pi : blocks_[jt].phis) {
              const Inst& p = insts_[pi];
              if (!live(p)) continue;
              fwd(p.result, add_select(b, c, incoming(p, bt), incoming(p, bf)));
            }
            Inst& nt = term(b);
            nt.op = Op::Br;
            nt.ops = {jt};
            touch({b, bt, bf, jt});
            changed = true;
            continue;
          }
        }
        // A triangle: one arm goes on to the other target.
        for (int side = 0; side < 2; ++side) {
          const Block arm = side == 0 ? bt : bf, other = side == 0 ? bf : bt;
          const bool ok = side == 0 ? arm_t && jt == other : arm_f && jf == other;
          if (!ok || blocks_[other].preds.size() != 2 || !free({b, arm, other})) continue;
          const size_t cost = spec_cost(arm);
          if (cost == kNone || cost > kSpeculate) continue;
          move_body(arm, b);
          for (uint32_t pi : blocks_[other].phis) {
            const Inst& p = insts_[pi];
            if (!live(p)) continue;
            const Value va = incoming(p, arm), vb = incoming(p, b);
            fwd(p.result, side == 0 ? add_select(b, c, va, vb) : add_select(b, c, vb, va));
          }
          Inst& nt = term(b);
          nt.op = Op::Br;
          nt.ops = {other};
          touch({b, arm, other});
          changed = true;
          break;
        }
        continue;
      }
      // A chain: b goes only to j, and j is reached only from b.
      Block j = kNone;
      if (br_to(b, j) && j != b && j != order_[0] && only_pred(j, b) && free({b, j})) {
        for (uint32_t pi : blocks_[j].phis) {
          const Inst& p = insts_[pi];
          if (live(p)) fwd(p.result, incoming(p, b));
        }
        std::vector<Block> succ;
        each_successor(term(j), [&](uint32_t x) { succ.push_back(x); });
        auto& dst = blocks_[b].insts;
        dst.pop_back();
        dst.insert(dst.end(), blocks_[j].insts.begin(), blocks_[j].insts.end());
        blocks_[j].insts.clear();
        blocks_[j].phis.clear();
        for (const Block x : succ) {
          for (uint32_t pi : blocks_[x].phis) {
            Inst& p = insts_[pi];
            for (size_t k = 1; k < p.ops.size(); k += 2) {
              if (p.ops[k] == j) p.ops[k] = b;
            }
          }
          touched[x] = 1;
        }
        touch({b, j});
        changed = true;
      }
    }
    if (!changed) break;
    compute_order(error);
  }
}

// ---- optimizing: folding and dead code, after SSA ----

// A conditional branch on a constant becomes a jump (the other successor's phis lose this
// block's entry; a block nothing reaches then drops out of the order).
void Module::fold_constant_branches() {
  bool changed = false;
  for (Block b : order_) {
    Inst& t = insts_[blocks_[b].insts.back()];
    uint64_t k = 0;
    if (t.op != Op::CondBr || !constant_int(t.ops[0], k)) continue;
    const Block keep = k ? t.ops[1] : t.ops[2], drop = k ? t.ops[2] : t.ops[1];
    // One edge goes (when both lead to one block, its phis keep one entry of the two).
    for (uint32_t pi : blocks_[drop].phis) {
      Inst& p = insts_[pi];
      for (size_t j = 0; j + 1 < p.ops.size(); j += 2) {
        if (p.ops[j + 1] == b) {
          p.ops.erase(p.ops.begin() + static_cast<std::ptrdiff_t>(j), p.ops.begin() + static_cast<std::ptrdiff_t>(j + 2));
          break;
        }
      }
    }
    t.op = Op::Br;
    t.ops = {keep};
    changed = true;
  }
  if (!changed) return;
  std::string error;
  compute_order(error);
  // Blocks nothing reaches now were predecessors of others: their phis keep one entry per
  // edge that is left.
  std::unordered_map<Block, uint32_t> edges;
  for (Block b : order_) {
    if (blocks_[b].phis.empty()) continue;
    edges.clear();
    for (Block p : blocks_[b].preds) ++edges[p];
    for (uint32_t pi : blocks_[b].phis) {
      Inst& p = insts_[pi];
      std::unordered_map<Block, uint32_t> left = edges;
      std::vector<uint32_t> kept;
      for (size_t j = 0; j + 1 < p.ops.size(); j += 2) {
        auto it = left.find(p.ops[j + 1]);
        if (it == left.end() || it->second == 0) continue;
        --it->second;
        kept.push_back(p.ops[j]);
        kept.push_back(p.ops[j + 1]);
      }
      p.ops = std::move(kept);
    }
  }
}

// Blocks that only jump on (no live phis, a lone br) go: their predecessors branch to the target,
// whose phis take the value that came through the block from each of them (not done where a
// predecessor already reaches the target directly with another value). The goto form and
// inlined helpers leave many (3db4: 10,084 of 25,210 blocks), which LLVM's SimplifyCFG removes
// for DXC; AMD's compiler otherwise has them all to structure.
void Module::remove_empty_blocks() {
  const auto live_phi = [&](Block x) {
    for (uint32_t pi : blocks_[x].phis) {
      if (resolve(insts_[pi].result) == insts_[pi].result) return true;
    }
    return false;
  };
  const auto incoming = [&](const Inst& phi, Block from) -> Value {
    for (size_t k = 0; k + 1 < phi.ops.size(); k += 2) {
      if (phi.ops[k + 1] == from) return resolve(phi.ops[k]);
    }
    return kNone;
  };
  // Only the branch is written (a register's reads and writes, values made again elsewhere, are not).
  const auto lone_branch = [&](Block x) {
    const auto& list = blocks_[x].insts;
    for (size_t k = 0; k + 1 < list.size(); ++k) {
      const Inst& in = insts_[list[k]];
      if (in.op == Op::Read || in.op == Op::Write || (in.result != kNone && resolve(in.result) != in.result)) continue;
      return false;
    }
    return !list.empty();
  };
  bool changed = false;
  for (Block b : order_) {
    // (An else side the lift opened stays where it held the join's copies, 2c380acc.)
    const bool lone = blocks_[b].insts.size() == 1 || (lone_branch(b) && !kept_blocks_.count(b));
    if (b == order_[0] || !lone || blocks_[b].preds.empty() || live_phi(b)) continue;
    Inst& t = insts_[blocks_[b].insts.back()];
    if (t.op != Op::Br) continue;
    const Block to = t.ops[0];
    if (to == b) continue;
    // The target's phis: each predecessor of b must give the value b gave (or not reach the target already).
    bool ok = true;
    for (uint32_t pi : blocks_[to].phis) {
      const Inst& p = insts_[pi];
      if (resolve(p.result) != p.result) continue;
      const Value via = incoming(p, b);
      for (Block q : blocks_[b].preds) {
        const Value direct = incoming(p, q);
        if (direct != kNone && direct != via) ok = false;
      }
    }
    if (!ok) continue;
    // Redirect the predecessors' branches.
    for (Block q : blocks_[b].preds) {
      Inst& qt = insts_[blocks_[q].insts.back()];
      switch (qt.op) {
        case Op::Br:
          if (qt.ops[0] == b) qt.ops[0] = to;
          break;
        case Op::CondBr:
          if (qt.ops[1] == b) qt.ops[1] = to;
          if (qt.ops[2] == b) qt.ops[2] = to;
          break;
        case Op::Switch:
          if (qt.ops[1] == b) qt.ops[1] = to;
          for (size_t k = 3; k < qt.ops.size(); k += 2) {
            if (qt.ops[k] == b) qt.ops[k] = to;
          }
          break;
        default: break;
      }
    }
    // The target's phis: b's entry becomes one per edge into b.
    for (uint32_t pi : blocks_[to].phis) {
      Inst& p = insts_[pi];
      const Value via = incoming(p, b);
      if (via == kNone) continue;
      for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
        if (p.ops[k + 1] == b) {
          p.ops.erase(p.ops.begin() + static_cast<std::ptrdiff_t>(k), p.ops.begin() + static_cast<std::ptrdiff_t>(k + 2));
          break;
        }
      }
      for (Block q : blocks_[b].preds) {
        p.ops.push_back(via);
        p.ops.push_back(q);
      }
    }
    // Predecessor lists, kept current for the blocks after this one.
    auto& tp = blocks_[to].preds;
    for (size_t k = 0; k < tp.size(); ++k) {
      if (tp[k] == b) {
        tp.erase(tp.begin() + static_cast<std::ptrdiff_t>(k));
        break;
      }
    }
    tp.insert(tp.end(), blocks_[b].preds.begin(), blocks_[b].preds.end());
    blocks_[b].preds.clear();
    changed = true;
  }
  if (changed) {
    std::string error;
    compute_order(error);
  }
}

// Immediate dominators of the reachable blocks (Cooper, Harvey and Kennedy), by block.
std::vector<Block> Module::idoms() const {
  const size_t nb = blocks_.size();
  std::vector<uint32_t> rpo(nb, kNone);
  for (size_t i = 0; i < order_.size(); ++i) rpo[order_[i]] = static_cast<uint32_t>(i);
  std::vector<Block> idom(nb, kNone);
  if (order_.empty()) return idom;
  idom[order_[0]] = order_[0];
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 1; i < order_.size(); ++i) {
      const Block b = order_[i];
      Block nd = kNone;
      for (Block p : blocks_[b].preds) {
        if (idom[p] == kNone) continue;
        if (nd == kNone) {
          nd = p;
          continue;
        }
        Block x = p, y = nd;
        while (x != y) {
          while (rpo[x] > rpo[y]) x = idom[x];
          while (rpo[y] > rpo[x]) y = idom[y];
        }
        nd = x;
      }
      if (idom[b] != nd) {
        idom[b] = nd;
        changed = true;
      }
    }
  }
  return idom;
}

// A vector or array read at an index (`v[i]`): DXC writes a local array (lab h2: `alloca [4 x
// float]`, a store of each element, `getelementptr` at i and a load) and the console back end
// turns it into its own chain, compare 1 then its select, compare 2, ... (005ffbaf). The lift
// reads that chain back as select(i == N-1, xN-1, ... select(i == 1, x1, x0)); left so, the
// compares came out in another order (`v_cmp_eq 1 | 3`, 509 pixel programs). Such a chain of 3 or
// more elements (inner selects used once) becomes the array again: the alloca in the entry, the
// stores and the load right before the chain's last select.
void Module::index_arrays() {
  forward_.resize(values_.size(), kNone);
  if (order_.empty()) return;
  const auto def = [&](Value v) -> Inst* {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
  };
  const auto live = [&](const Inst& in) { return in.result == kNone || resolve(in.result) == in.result; };
  std::unordered_map<Value, uint32_t> uses;
  const auto count = [&](Value v) { ++uses[resolve(v)]; };
  for (Block b : order_) {
    for (uint32_t pi : blocks_[b].phis) {
      const Inst& p = insts_[pi];
      if (!live(p)) continue;
      for (size_t k = 0; k < p.ops.size(); k += 2) count(p.ops[k]);
    }
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (!live(in)) continue;
      if (in.op == Op::Br) continue;
      if (in.op == Op::CondBr || in.op == Op::Switch) {
        count(in.ops[0]);
        continue;
      }
      const size_t n = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : in.ops.size();
      for (size_t k = in.op == Op::Call ? 1 : 0; k < n; ++k) count(in.ops[k]);
    }
  }
  // One step of a chain: select(icmp eq i, k, x, rest) -> i, k, x, rest.
  const auto step = [&](const Inst& s, Value& i, uint64_t& k, Value& x, Value& rest) {
    if (s.op != Op::Select) return false;
    const Inst* c = def(s.ops[0]);
    if (!c || c->op != Op::Cmp || static_cast<Pred>(c->code) != Pred::IEq) return false;
    const Value a = resolve(c->ops[0]), b = resolve(c->ops[1]);
    if (constant_int(b, k) && !is_constant(a)) i = a;
    else if (constant_int(a, k) && !is_constant(b)) i = b;
    else return false;
    x = resolve(s.ops[1]);
    rest = resolve(s.ops[2]);
    return true;
  };
  std::unordered_set<uint32_t> inner;
  for (Block b : order_) {
    for (size_t pos = blocks_[b].insts.size(); pos-- > 0;) {
      const uint32_t top = blocks_[b].insts[pos];
      if (inner.count(top) || !live(insts_[top]) || insts_[top].result == kNone) continue;
      Value i = kNone, x = kNone, rest = kNone;
      uint64_t k = 0;
      if (!step(insts_[top], i, k, x, rest) || k < 2) continue;
      const Type t = values_[insts_[top].result].type;
      if (values_[i].type != i32_) continue;
      // A chain on i == 1 .. k is k selects in this block: a larger constant is no chain (and
      // must not size the arrays below).
      if (k > pos) continue;
      std::vector<Value> xs(k + 1, kNone);  // x0 .. x_k
      std::vector<uint32_t> members{top};
      xs[k] = x;
      bool ok = true;
      for (uint64_t want = k - 1; want >= 1 && ok; --want) {
        Inst* s = def(rest);
        Value i2 = kNone, x2 = kNone, r2 = kNone;
        uint64_t k2 = 0;
        if (!s || uses[resolve(rest)] != 1 || !step(*s, i2, k2, x2, r2) || i2 != i || k2 != want) {
          ok = false;
          break;
        }
        members.push_back(static_cast<uint32_t>(values_[resolve(rest)].bits));
        xs[want] = x2;
        rest = r2;
      }
      if (!ok) continue;
      xs[0] = rest;
      for (Value v : xs) ok = ok && values_[v].type == t;
      if (!ok) continue;
      for (uint32_t mm : members) inner.insert(mm);
      // The element type decides the back end's compare order (lab d1/d2 on 005ffbaf: a float
      // array gives the game's 1, 2, 3; a uint array of the same words 3, 2, 1). Words read
      // only as floats (every use a bitcast to float) were a float array: one of floats, the
      // bitcasts then read its load.
      std::vector<uint32_t> as_float;
      if (t == i32_) {
        for (Block cb : order_) {
          for (uint32_t ci : blocks_[cb].insts) {
            const Inst& c = insts_[ci];
            if (c.op == Op::Cast && static_cast<Cast>(c.code) == Cast::Bitcast && live(c) && c.result != kNone &&
                values_[c.result].type == f32_ && resolve(c.ops[0]) == insts_[top].result) {
              as_float.push_back(ci);
            }
          }
        }
        if (as_float.size() != uses[insts_[top].result]) as_float.clear();
      }
      const Type et = as_float.empty() ? t : f32_;
      // The array, its stores and the load, made at the block's end and moved before `top`.
      const Type at = array(et, static_cast<uint32_t>(k + 1));
      const Value arr = alloca_(at, 4);
      // alloca_ put it before the entry's terminator: in front of the stores where the chain is
      // in the entry (DXC's place), else at the entry's start.
      const uint32_t alloca_inst = static_cast<uint32_t>(values_[arr].bits);
      {
        std::vector<uint32_t>& entry = blocks_[0].insts;  // alloca_ writes into block 0
        entry.erase(std::remove(entry.begin(), entry.end(), alloca_inst), entry.end());
        if (b != 0) entry.insert(entry.begin(), alloca_inst);
      }
      std::vector<uint32_t>& list = blocks_[b].insts;
      const uint32_t term = list.back();
      list.pop_back();
      const size_t before = list.size();
      const Block keep = cur_;
      cur_ = b;
      for (uint64_t e = 0; e <= k; ++e) {
        const Value word = et == t ? xs[e] : bitcast(xs[e], et);
        store(gep(at, arr, {u32(0), u32(static_cast<uint32_t>(e))}), word, 4);
      }
      const Value loaded = load(et, gep(at, arr, {u32(0), i}, false), 4);  // DXC: a dynamic index is not inbounds
      const Value got = et == t ? loaded : bitcast(loaded, t);
      cur_ = keep;
      std::vector<uint32_t> made(list.begin() + static_cast<std::ptrdiff_t>(before), list.end());
      if (b == 0) made.insert(made.begin(), alloca_inst);
      list.resize(before);
      list.push_back(term);
      const auto it = std::find(list.begin(), list.end(), top);
      list.insert(it, made.begin(), made.end());
      forward_.resize(values_.size(), kNone);
      forward_[insts_[top].result] = got;
      for (uint32_t ci : as_float) forward_[insts_[ci].result] = loaded;
      // The inner selects had their one use in the chain: dead, and no longer users of the words
      // (retype_floats then reads a load whose words are only floats as an f32 load).
      for (size_t mi = 1; mi < members.size(); ++mi) forward_[insts_[members[mi]].result] = undef(t);
      pos = static_cast<size_t>(std::find(list.begin(), list.end(), top) - list.begin()) - made.size();
    }
  }
}

// A heap descriptor used in blocks none of which dominates the others (`if (c) a = t.Sample(..);
// b = t.Sample(..);` with `Texture2D t = ResourceDescriptorHeap[i]` above): DXC writes one
// createHandleFromHeap + annotateHandle where the variable is declared and the console back end
// loads the descriptor once there (lab h1, 07f9d0d0: the game's code loads its three descriptors
// before the first branch). The lifter makes a handle at each use and shares it only where the
// first dominates, so the back end loaded it on each path. One copy of the pair goes right after
// the index's definition (DXC's declaration after its index); cse() then merges the rest into
// it. Not ByteAddressBuffers (their annotateHandle is made at each access anyway).
void Module::hoist_heap_handles() {
  forward_.resize(values_.size(), kNone);
  if (order_.empty()) return;
  const std::vector<Block> idom = idoms();
  const size_t nb = blocks_.size();
  std::vector<uint32_t> depth(nb, 0);
  for (size_t i = 1; i < order_.size(); ++i) depth[order_[i]] = depth[idom[order_[i]]] + 1;
  const auto ncd = [&](Block a, Block b) {
    while (a != b) {
      if (depth[a] >= depth[b]) a = idom[a];
      else b = idom[b];
    }
    return a;
  };
  const auto dominates = [&](Block a, Block b) {
    while (depth[b] > depth[a]) b = idom[b];
    return a == b;
  };
  std::unordered_map<uint32_t, Block> block_of;  // instruction -> block (phis too)
  for (Block b : order_) {
    for (uint32_t i : blocks_[b].phis) block_of[i] = b;
    for (uint32_t i : blocks_[b].insts) block_of[i] = b;
  }
  const auto name_of = [&](const Inst& in) -> const std::string& { return functions_[values_[in.ops[0]].bits].name; };
  // The annotateHandle of each live createHandleFromHeap (the one right after it in its block).
  struct Pair {
    uint32_t create, annotate;
    Block block;
  };
  std::map<std::vector<uint64_t>, std::vector<Pair>> groups;
  for (Block b : order_) {
    const std::vector<uint32_t>& list = blocks_[b].insts;
    for (size_t k = 0; k + 1 < list.size(); ++k) {
      const Inst& c = insts_[list[k]];
      const Inst& a = insts_[list[k + 1]];
      if (c.op != Op::Call || a.op != Op::Call || c.result == kNone || a.result == kNone || resolve(c.result) != c.result ||
          resolve(a.result) != a.result || c.ops.size() < 5 || a.ops.size() < 4 || name_of(c) != "dx.op.createHandleFromHeap" ||
          name_of(a) != "dx.op.annotateHandle" || resolve(a.ops[2]) != c.result) {
        continue;
      }
      const Value props = resolve(a.ops[3]);
      if (values_[props].kind != ValueKind::Aggregate) continue;
      std::vector<uint64_t> key{resolve(c.ops[2]), resolve(c.ops[3]), resolve(c.ops[4])};
      for (Value e : aggregate_elements(props)) {
        uint64_t x = 0;
        if (!constant_int(e, x)) {
          key.clear();
          break;
        }
        key.push_back(x);
      }
      if (key.size() < 4 || (key[3] & 0xff) == static_cast<uint64_t>(ResourceKind::RawBuffer)) continue;
      groups[key].push_back({list[k], list[k + 1], b});
    }
  }
  // An index used as more than one kind (a Texture2D and a Texture2DArray of one descriptor,
  // 554534b4): left where it is (both hoisted, the back end merged their loads; the game's
  // code loads each on its own path).
  std::unordered_map<uint64_t, uint32_t> kinds;
  for (const auto& [key, pairs] : groups) ++kinds[key[0]];
  for (auto& [key, pairs] : groups) {
    if (pairs.size() < 2 || kinds[key[0]] > 1) continue;
    Block at = pairs[0].block;
    for (const Pair& p : pairs) at = ncd(at, p.block);
    bool covered = false;  // a copy in the common dominator dominates the rest (cse merges them)
    for (const Pair& p : pairs) covered |= p.block == at;
    if (covered) continue;
    // Right after the index's definition where it dominates the common dominator, else at the
    // common dominator's start.
    const Value index = static_cast<Value>(key[0]);
    Block to = at;
    size_t pos = 0;
    if (values_[index].kind == ValueKind::Inst) {
      const uint32_t di = static_cast<uint32_t>(values_[index].bits);
      if (const auto it = block_of.find(di); it != block_of.end() && dominates(it->second, at)) {
        to = it->second;
        const std::vector<uint32_t>& list = blocks_[to].insts;
        const auto f = std::find(list.begin(), list.end(), di);
        pos = f == list.end() ? 0 : static_cast<size_t>(f - list.begin()) + 1;  // a phi: the block's start
      }
    }
    const Pair p = pairs[0];
    std::vector<uint32_t>& from = blocks_[p.block].insts;
    from.erase(std::remove_if(from.begin(), from.end(), [&](uint32_t i) { return i == p.create || i == p.annotate; }), from.end());
    std::vector<uint32_t>& list = blocks_[to].insts;
    pos = std::min(pos, list.empty() ? size_t{0} : list.size() - 1);  // before the terminator
    list.insert(list.begin() + static_cast<std::ptrdiff_t>(pos), {p.create, p.annotate});
  }
}

// Common subexpressions (what DXC's GVN does): an instruction with no effect that computes
// what one dominating it already computed (the same operation, flags, type and operands; the
// operands of commutative ones in either order) becomes that one. Without it a translated
// program made a descriptor-heap handle at every load (3db4: 7,080 against DXC's 429) and
// repeated its address arithmetic, and AMD's compiler passed 10 GB in 18 s on it. Loads,
// atomics and wave operations are not merged (memory and the wave can change between them).
void Module::cse() {
  forward_.resize(values_.size(), kNone);
  const std::vector<Block> idom = idoms();
  const size_t nb = blocks_.size();
  if (order_.empty()) return;
  std::vector<uint32_t> child_start(nb + 1, 0);
  for (Block b : order_) {
    if (b != order_[0]) ++child_start[idom[b] + 1];
  }
  for (size_t i = 0; i < nb; ++i) child_start[i + 1] += child_start[i];
  std::vector<Block> children(order_.size());
  {
    std::vector<uint32_t> fill(child_start.begin(), child_start.end() - 1);
    for (Block b : order_) {
      if (b != order_[0]) children[fill[idom[b]]++] = b;
    }
  }
  std::unordered_map<std::string, Value> table;
  std::vector<std::pair<std::string, Value>> undo;  // a key and what it held before (kNone: nothing)
  std::string key;
  // Facts the branch into a block gives the blocks it dominates (a block entered from one
  // conditional branch only): the condition's value, and x == k or x != k for a compare of x
  // with a constant. Translated code is full of them: a vector write is select(lane active, new,
  // old) inside a branch that skips the inactive lanes, so the select is the new value there.
  std::unordered_map<Value, bool> known;                       // an i1 value and its value
  std::map<std::pair<Value, Value>, bool> equal;               // (x, constant k): whether x == k
  std::vector<std::pair<Value, int>> known_undo;               // value, previous (-1: none)
  std::vector<std::pair<std::pair<Value, Value>, int>> equal_undo;
  const auto def_of = [&](Value v) -> const Inst* {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
  };
  // (0 - zext b), (0 - sext b), zext b, sext b of an i1: b; else kNone (a lane mask spread over a
  // register and its bool).
  const auto mask_bool = [&](Value v) -> Value {
    const Inst* d = def_of(v);
    if (d && d->op == Op::Bin && static_cast<Bin>(d->code) == Bin::Sub) {
      uint64_t k = 1;
      if (!constant_int(d->ops[0], k) || k != 0) return kNone;
      d = def_of(d->ops[1]);
    }
    if (!d || d->op != Op::Cast) return kNone;
    const Cast c = static_cast<Cast>(d->code);
    const Value x = resolve(d->ops[0]);
    return (c == Cast::ZExt || c == Cast::SExt) && values_[x].type == i1_ ? x : kNone;
  };
  const auto set_known = [&](Value c, bool v) {
    c = resolve(c);
    const auto it = known.find(c);
    known_undo.emplace_back(c, it == known.end() ? -1 : static_cast<int>(it->second));
    known[c] = v;
    // A wave test: WaveActiveAllTrue(x) true says x holds in this lane too, WaveActiveAnyTrue(x)
    // false that it does not (the goto form's branches on lane masks).
    if (const Inst* w = def_of(c); w && w->op == Op::Call && w->ops.size() == 3) {
      const std::string& n = functions_[values_[w->ops[0]].bits].name;
      if ((n == "dx.op.waveAllTrue" && v) || (n == "dx.op.waveAnyTrue" && !v)) {
        const Value x = resolve(w->ops[2]);
        const auto kx = known.find(x);
        known_undo.emplace_back(x, kx == known.end() ? -1 : static_cast<int>(kx->second));
        known[x] = v;
        // and what x says in turn (a compare of a mask with zero)
        const Inst* d2 = def_of(x);
        if (d2 && d2->op == Op::Cmp) {
          const Pred p = static_cast<Pred>(d2->code);
          uint64_t k = 0;
          const Value xx = resolve(d2->ops[0]), kv = resolve(d2->ops[1]);
          if ((p == Pred::IEq || p == Pred::INe) && constant_int(kv, k)) {
            const bool eq = p == Pred::IEq ? v : !v;
            const auto key2 = std::make_pair(xx, kv);
            const auto e = equal.find(key2);
            equal_undo.emplace_back(key2, e == equal.end() ? -1 : static_cast<int>(e->second));
            equal[key2] = eq;
          }
        }
      }
    }
    // A compare of x with a constant: x == k (or not) holds too; a mask's bool likewise.
    const Inst* d = def_of(c);
    if (d && d->op == Op::Cmp) {
      const Pred p = static_cast<Pred>(d->code);
      uint64_t k = 0;
      const Value x = resolve(d->ops[0]), kv = resolve(d->ops[1]);
      if ((p == Pred::IEq || p == Pred::INe) && constant_int(kv, k)) {
        const bool eq = p == Pred::IEq ? v : !v;
        const auto key2 = std::make_pair(x, kv);
        const auto e = equal.find(key2);
        equal_undo.emplace_back(key2, e == equal.end() ? -1 : static_cast<int>(e->second));
        equal[key2] = eq;
        // x is a mask (0 - zext b): x == 0 says b is false, x != 0 that it is true.
        if (const Value b = mask_bool(x); b != kNone && k == 0) {
          const auto kb = known.find(b);
          known_undo.emplace_back(b, kb == known.end() ? -1 : static_cast<int>(kb->second));
          known[b] = !eq;
        }
      }
    }
  };
  // What an instruction is, from the facts: kNone if they say nothing.
  const auto from_facts = [&](const Inst& in) -> Value {
    const auto is_known = [&](Value v, bool& out) {
      const auto it = known.find(resolve(v));
      if (it == known.end()) return false;
      out = it->second;
      return true;
    };
    bool kc = false;
    switch (in.op) {
      case Op::Select: {
        uint64_t k = 0;
        if (constant_int(in.ops[0], k)) return k ? in.ops[1] : in.ops[2];
        if (is_known(in.ops[0], kc)) return kc ? in.ops[1] : in.ops[2];
        break;
      }
      case Op::Cmp: {
        const Pred p = static_cast<Pred>(in.code);
        if (p != Pred::IEq && p != Pred::INe) break;
        const Value x = resolve(in.ops[0]), kv = resolve(in.ops[1]);
        uint64_t k = 0;
        if (!constant_int(kv, k)) break;
        const auto e = equal.find(std::make_pair(x, kv));
        if (e != equal.end()) return boolean(p == Pred::IEq ? e->second : !e->second);
        // (0 - zext b) != 0 is b.
        if (const Value b = mask_bool(x); b != kNone && k == 0) {
          if (p == Pred::INe) return b;
          if (is_known(b, kc)) return boolean(!kc);
        }
        break;
      }
      case Op::Bin: {
        if (values_[in.result].type != i1_) break;
        const Bin op = static_cast<Bin>(in.code);
        if (op != Bin::And && op != Bin::Or) break;
        for (int s = 0; s < 2; ++s) {
          if (!is_known(in.ops[s], kc)) continue;
          if (op == Bin::And) return kc ? in.ops[1 - s] : boolean(false);
          return kc ? boolean(true) : in.ops[1 - s];
        }
        break;
      }
      case Op::Cast: {
        const Cast c = static_cast<Cast>(in.code);
        if ((c == Cast::ZExt || c == Cast::SExt) && is_known(in.ops[0], kc)) {
          return const_int(in.type, kc ? (c == Cast::ZExt ? 1u : ~0ull) : 0u);
        }
        break;
      }
      default: break;
    }
    return kNone;
  };
  // Wave and quad operations: the same call on the same values gives the same result within a
  // block (the lanes taking part cannot change inside one), not across blocks. Each first-lane
  // read was a ballot of the lane masks of its own (24ea: 1,990, several a block alike).
  const auto wave_op = [&](const Inst& in) {
    if (in.op != Op::Call) return false;
    const std::string& n = functions_[values_[in.ops[0]].bits].name;
    return n.compare(0, 10, "dx.op.wave") == 0 || n.compare(0, 10, "dx.op.quad") == 0;
  };
  const auto pure = [&](const Inst& in) {
    switch (in.op) {
      case Op::Bin:
      case Op::Cast:
      case Op::Cmp:
      case Op::Select:
      case Op::Gep:
      case Op::Insert:
      case Op::Extract: return true;
      case Op::Call: {
        const FunctionInfo& f = functions_[values_[in.ops[0]].bits];
        if (dxc_layout_ && f.name == "dx.op.annotateHandle") return false;
        return f.attr == Attr::ReadNone || wave_op(in);
      }
      default: return false;
    }
  };
  const auto visit = [&](Block b) {
    // Entered only from a conditional branch: its condition is known here and below.
    if (blocks_[b].preds.size() == 1) {
      const Block p = blocks_[b].preds[0];
      const Inst& t = insts_[blocks_[p].insts.back()];
      if (t.op == Op::CondBr && t.ops[1] != t.ops[2] && (t.ops[1] == b || t.ops[2] == b)) set_known(t.ops[0], t.ops[1] == b);
    }
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.result == kNone || in.op == Op::Read || in.op == Op::Write || resolve(in.result) != in.result || !pure(in)) continue;
      if (const Value to = from_facts(in); to != kNone && resolve(to) != in.result) {
        forward_.resize(values_.size(), kNone);
        forward_[in.result] = resolve(to);
        continue;
      }
      key.assign(1, static_cast<char>(in.op));
      key += static_cast<char>(in.code);
      key_u32(key, in.aux);
      key_u32(key, in.type);
      key_u32(key, values_[in.result].type);
      if (wave_op(in)) key_u32(key, b);  // within this block only
      std::vector<uint32_t> ops(in.ops.begin(), in.ops.end());
      const size_t values = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : ops.size();  // indices are numbers
      for (size_t k = 0; k < values; ++k) ops[k] = resolve(ops[k]);
      const bool commutative =
          (in.op == Op::Bin && (static_cast<Bin>(in.code) == Bin::Add || static_cast<Bin>(in.code) == Bin::Mul ||
                                static_cast<Bin>(in.code) == Bin::And || static_cast<Bin>(in.code) == Bin::Or ||
                                static_cast<Bin>(in.code) == Bin::Xor)) ||
          (in.op == Op::Cmp && (static_cast<Pred>(in.code) == Pred::IEq || static_cast<Pred>(in.code) == Pred::INe));
      if (commutative && ops.size() == 2 && ops[0] > ops[1]) std::swap(ops[0], ops[1]);
      for (uint32_t o : ops) key_u32(key, o);
      const auto it = table.find(key);
      if (it != table.end()) {
        forward_.resize(values_.size(), kNone);
        forward_[in.result] = it->second;
        continue;
      }
      undo.emplace_back(key, kNone);
      table.emplace(key, in.result);
    }
  };
  struct Frame {
    Block b;
    uint32_t next;
    size_t mark, known_mark, equal_mark;
  };
  std::vector<Frame> frames;
  const auto enter = [&](Block b) {
    const size_t mark = undo.size(), km = known_undo.size(), em = equal_undo.size();
    visit(b);
    frames.push_back({b, child_start[b], mark, km, em});
  };
  enter(order_[0]);
  while (!frames.empty()) {
    Frame& f = frames.back();
    if (f.next < child_start[f.b + 1]) {
      const Block c = children[f.next++];
      enter(c);
      continue;
    }
    while (undo.size() > f.mark) {
      table.erase(undo.back().first);
      undo.pop_back();
    }
    while (known_undo.size() > f.known_mark) {
      if (known_undo.back().second < 0) known.erase(known_undo.back().first);
      else known[known_undo.back().first] = known_undo.back().second != 0;
      known_undo.pop_back();
    }
    while (equal_undo.size() > f.equal_mark) {
      if (equal_undo.back().second < 0) equal.erase(equal_undo.back().first);
      else equal[equal_undo.back().first] = equal_undo.back().second != 0;
      equal_undo.pop_back();
    }
    frames.pop_back();
  }
}

// Values whose operands are constants, or whose operation does nothing, become what they are
// (forwarded: the writer skips an instruction whose value is forwarded); then every instruction
// nothing with an effect depends on goes (forwarded to undef: nothing uses it). The translated
// programs compute much they never use, and convert booleans back and forth: this keeps the
// module small for the driver's compiler.
// DXC's types where the lifter reads registers as i32 and casts where an operation wants floats:
// a bitcast of a constant is that constant; a load whose components are only used as floats is
// the .f32 overload (its extracts floats, the casts gone); a store of floats (each value a
// bitcast of a float, or undef) is the .f32 overload; casts nothing uses any more are dropped.
void Module::bool_flags() {
  forward_.resize(values_.size(), kNone);
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  std::unordered_map<Value, std::vector<uint32_t>> users;
  std::unordered_set<Value> cand;
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (!live(in)) continue;
        if (in.op == Op::Phi && values_[in.result].type == i32_) cand.insert(in.result);
        switch (in.op) {
          case Op::Br: break;
          case Op::CondBr:
          case Op::Switch: users[resolve(in.ops[0])].push_back(ii); break;
          case Op::Phi:
            for (size_t k = 0; k < in.ops.size(); k += 2) users[resolve(in.ops[k])].push_back(ii);
            break;
          case Op::Extract: users[resolve(in.ops[0])].push_back(ii); break;
          case Op::Insert:
            users[resolve(in.ops[0])].push_back(ii);
            users[resolve(in.ops[1])].push_back(ii);
            break;
          case Op::Call:
            for (size_t k = 1; k < in.ops.size(); ++k) users[resolve(in.ops[k])].push_back(ii);
            break;
          default:
            for (const uint32_t o : in.ops) users[resolve(o)].push_back(ii);
            break;
        }
      }
    }
  }
  const auto flag_const = [&](Value v, bool& set) {
    uint64_t c = 0;
    if (!constant_int(v, c)) return false;
    set = c != 0;
    return c == 0 || c == 0xFFFFFFFFull;
  };
  // A compare of a flag with 0 or -1, eq or ne: the flag's other operand (kNone: not one).
  const auto flag_cmp = [&](const Inst& c, Value flag, bool& when_set) {
    if (c.op != Op::Cmp) return false;
    const Pred p = static_cast<Pred>(c.code);
    if (p != Pred::IEq && p != Pred::INe) return false;
    const Value a = resolve(c.ops[0]), b = resolve(c.ops[1]);
    const Value other = a == flag ? b : b == flag ? a : kNone;
    bool set = false;
    if (other == kNone || other == flag || !flag_const(other, set)) return false;
    when_set = (p == Pred::IEq) == set;  // true when the compare is true exactly for a set flag
    return true;
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (auto it = cand.begin(); it != cand.end();) {
      const Value p = *it;
      const Inst& ph = insts_[values_[p].bits];
      bool ok = true;
      for (size_t k = 0; ok && k < ph.ops.size(); k += 2) {
        const Value x = resolve(ph.ops[k]);
        bool set = false;
        ok = cand.count(x) || flag_const(x, set);
      }
      for (const uint32_t u : ok ? users[p] : std::vector<uint32_t>{}) {
        const Inst& ui = insts_[u];
        bool w = false;
        if ((ui.op == Op::Phi && cand.count(ui.result)) || flag_cmp(ui, p, w)) continue;
        ok = false;
        break;
      }
      if (!ok) {
        it = cand.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
  }
  if (cand.empty()) return;
  const Value t = const_int(i1_, 1), f = const_int(i1_, 0);
  for (const Value p : cand) {
    Inst& ph = insts_[values_[p].bits];
    ph.type = i1_;
    values_[p].type = i1_;
    for (size_t k = 0; k < ph.ops.size(); k += 2) {
      const Value x = resolve(ph.ops[k]);
      bool set = false;
      if (!cand.count(x) && flag_const(x, set)) ph.ops[k] = set ? t : f;
    }
  }
  for (const Value p : cand) {
    for (const uint32_t u : users[p]) {
      Inst& ui = insts_[u];
      bool when_set = false;
      if (!flag_cmp(ui, p, when_set)) continue;
      if (when_set) {
        forward_.resize(values_.size(), kNone);
        forward_[ui.result] = p;
      } else {
        // The flag clear: `xor flag, true` where the compare was.
        ui.op = Op::Bin;
        ui.code = static_cast<uint8_t>(Bin::Xor);
        ui.aux = 0;
        ui.ops = {p, t};
      }
    }
  }
}

void Module::retype_floats() {
  forward_.resize(values_.size(), kNone);
  const auto fwd = [&](Value from, Value to) {
    forward_.resize(values_.size(), kNone);
    forward_[from] = to;
  };
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  const auto is_bitcast = [&](const Inst& in) { return in.op == Op::Cast && static_cast<Cast>(in.code) == Cast::Bitcast; };
  const auto def = [&](Value v) -> Inst* {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
  };
  // Bitcasts of constants and of bitcasts.
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (!live(in) || !is_bitcast(in)) continue;
      const Value x = resolve(in.ops[0]);
      const Type to = values_[in.result].type;
      if (values_[x].kind == ValueKind::Int && is_float(to)) fwd(in.result, const_float(to, values_[x].bits));
      else if (values_[x].kind == ValueKind::Float && is_int(to)) fwd(in.result, const_int(to, values_[x].bits));
      else if (values_[x].kind == ValueKind::Undef) fwd(in.result, undef(to));
      else if (const Inst* d = def(x); d && is_bitcast(*d) && type_of(resolve(d->ops[0])) == to) fwd(in.result, resolve(d->ops[0]));
    }
  }
  // Who uses each value.
  std::unordered_map<Value, std::vector<uint32_t>> users;
  const auto count_users = [&] {
    users.clear();
    for (Block b : order_) {
      for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
        for (uint32_t ii : *list) {
          const Inst& in = insts_[ii];
          if (!live(in)) continue;
          switch (in.op) {
            case Op::Br: break;
            case Op::CondBr:
            case Op::Switch: users[resolve(in.ops[0])].push_back(ii); break;
            case Op::Phi:
              for (size_t k = 0; k < in.ops.size(); k += 2) users[resolve(in.ops[k])].push_back(ii);
              break;
            case Op::Extract: users[resolve(in.ops[0])].push_back(ii); break;
            case Op::Insert:
              users[resolve(in.ops[0])].push_back(ii);
              users[resolve(in.ops[1])].push_back(ii);
              break;
            case Op::Call:
              for (size_t k = 1; k < in.ops.size(); ++k) users[resolve(in.ops[k])].push_back(ii);
              break;
            default:
              for (const uint32_t o : in.ops) users[resolve(o)].push_back(ii);
              break;
          }
        }
      }
    }
  };
  count_users();
  // Phis that merge loaded floats: an i32 phi only bitcast to f32 (or merged again into such a
  // phi), whose incoming values are constants or a component a call returns, is DXC's `phi float`
  // (002cbeed: a constant buffer member picked by a switch; with the i32 phi the back end compares
  // in scalar registers). A returned component gets a bitcast at its edge's end, which the loads'
  // retyping below folds away. (Phis of computed floats, bitcast in: as many programs further as
  // closer, 2026-12-07; left as i32.)
  {
    std::unordered_set<Value> cand;
    for (Block b : order_) {
      for (uint32_t ii : blocks_[b].phis) {
        const Inst& in = insts_[ii];
        if (live(in) && in.type == i32_ && users.count(in.result)) cand.insert(in.result);
      }
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (auto it = cand.begin(); it != cand.end();) {
        bool ok = true;
        for (const uint32_t u : users[*it]) {
          const Inst& ui = insts_[u];
          if (ui.op == Op::Phi && cand.count(ui.result)) continue;
          if (is_bitcast(ui) && values_[ui.result].type == f32_) continue;
          ok = false;
          break;
        }
        const Inst& ph = insts_[values_[*it].bits];
        for (size_t k = 0; ok && k < ph.ops.size(); k += 2) {
          const Value x = resolve(ph.ops[k]);
          const ValueKind kind = values_[x].kind;
          if (kind == ValueKind::Int || kind == ValueKind::Undef || cand.count(x)) continue;
          const Inst* d = def(x);
          if (d && d->op == Op::Extract && d->ops[1] < 4) {
            const Inst* agg = def(d->ops[0]);
            if (agg && agg->op == Op::Call) continue;
          }
          ok = false;
        }
        if (!ok) {
          it = cand.erase(it);
          changed = true;
        } else {
          ++it;
        }
      }
    }
    for (const Value p : cand) {
      const uint32_t pi = static_cast<uint32_t>(values_[p].bits);
      insts_[pi].type = f32_;
      values_[p].type = f32_;
      for (size_t k = 0; k < insts_[pi].ops.size(); k += 2) {
        Inst& ph = insts_[pi];
        const Value x = resolve(ph.ops[k]);
        const ValueKind kind = values_[x].kind;
        if (cand.count(x)) continue;
        if (kind == ValueKind::Int) {
          ph.ops[k] = const_float(f32_, values_[x].bits);
          continue;
        }
        if (kind == ValueKind::Undef) {
          ph.ops[k] = undef(f32_);
          continue;
        }
        // A returned component: bitcast at the end of the edge's block.
        Inst c;
        c.op = Op::Cast;
        c.code = static_cast<uint8_t>(Cast::Bitcast);
        c.type = f32_;
        c.ops = {x};
        const uint32_t index = static_cast<uint32_t>(insts_.size());
        c.result = add_value(ValueKind::Inst, f32_, index);
        const Value r = c.result;
        add_inst(std::move(c));
        auto& list = blocks_[insts_[pi].ops[k + 1]].insts;
        list.insert(list.end() - 1, index);
        insts_[pi].ops[k] = r;
      }
      for (const uint32_t u : users[p]) {
        const Inst& ui = insts_[u];
        if (is_bitcast(ui)) fwd(ui.result, p);
      }
    }
    if (!cand.empty()) count_users();
  }
  const auto ends_with_i32 = [](const std::string& n) { return n.size() > 4 && n.compare(n.size() - 4, 4, ".i32") == 0; };
  const auto f32_name = [](const std::string& n) { return n.substr(0, n.size() - 4) + ".f32"; };
  // An extract of a load's component only bitcast to f32.
  const auto float_extract = [&](const Inst& e) {
    const auto it = users.find(e.result);
    if (it == users.end() || it->second.empty()) return false;
    for (const uint32_t c : it->second) {
      if (!is_bitcast(insts_[c]) || values_[insts_[c].result].type != f32_) return false;
    }
    return true;
  };
  std::vector<std::pair<uint32_t, std::vector<uint32_t>>> splits;  // a row read both ways: the call, its float extracts
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      Inst& in = insts_[ii];
      if (!live(in) || in.op != Op::Call) continue;
      const FunctionInfo fi = functions_[values_[in.ops[0]].bits];
      if (!ends_with_i32(fi.name)) continue;
      const std::string base = fi.name.substr(0, fi.name.size() - 4);
      const bool load = base == "dx.op.rawBufferLoad" || base == "dx.op.bufferLoad" || base == "dx.op.cbufferLoadLegacy" || base == "dx.op.textureLoad";
      size_t first_value = 0, end_value = 0;
      if (base == "dx.op.rawBufferStore" || base == "dx.op.bufferStore") first_value = 5, end_value = 9;
      else if (base == "dx.op.textureStore") first_value = 6, end_value = 10;
      if (load) {
        // Every component (0-3) only bitcast to f32, one at least; the status (4) stays i32.
        bool ok = true, any = false;
        for (const uint32_t u : users[in.result]) {
          const Inst& e = insts_[u];
          if (e.op != Op::Extract) {
            ok = false;
            break;
          }
          if (e.ops[1] >= 4) continue;
          for (const uint32_t c : users[e.result]) {
            const Inst& ci = insts_[c];
            if (is_bitcast(ci) && values_[ci.result].type == f32_) any = true;
            else ok = false;
          }
        }
        if (!ok && any && base == "dx.op.cbufferLoadLegacy") {
          // DXC reads a row once per type: its float members by cbufferLoadLegacy.f32, the others
          // by .i32, two functions its GVN never merges (5 programs: the back end loaded a float
          // member again in the block that reads it). The float components of a row read both
          // ways get an f32 load of their own (below).
          std::vector<uint32_t> floats;
          bool extracts = true;
          for (const uint32_t u : users[in.result]) {
            const Inst& e = insts_[u];
            if (e.op != Op::Extract) extracts = false;
            else if (float_extract(e)) floats.push_back(u);
          }
          if (extracts && !floats.empty()) splits.emplace_back(ii, std::move(floats));
          continue;
        }
        if (!ok || !any) continue;
        const bool cbuffer = base == "dx.op.cbufferLoadLegacy";
        const Type ret = cbuffer ? named_struct("dx.types.CBufRet.f32", {f32_, f32_, f32_, f32_})
                                 : named_struct("dx.types.ResRet.f32", {f32_, f32_, f32_, f32_, i32_});
        std::vector<Type> params(types_[fi.type].sub.begin() + 1, types_[fi.type].sub.end());
        const Type ft = function(ret, params);
        in.ops[0] = declare(f32_name(fi.name), ft, fi.attr);
        in.type = ft;
        values_[in.result].type = ret;
        for (const uint32_t u : users[in.result]) {
          Inst& e = insts_[u];
          if (e.ops[1] >= 4) continue;
          e.type = f32_;
          values_[e.result].type = f32_;
          for (const uint32_t c : users[e.result]) fwd(insts_[c].result, e.result);
        }
      } else if (end_value) {
        // Every value a bitcast of a float or undef, one a bitcast at least.
        bool ok = true, any = false;
        for (size_t k = first_value; k < end_value && k < in.ops.size(); ++k) {
          const Value v = resolve(in.ops[k]);
          if (values_[v].kind == ValueKind::Undef) continue;
          const Inst* d = def(v);
          if (d && is_bitcast(*d) && type_of(resolve(d->ops[0])) == f32_) any = true;
          else ok = false;
        }
        if (!ok || !any) continue;
        std::vector<Type> params(types_[fi.type].sub.begin() + 1, types_[fi.type].sub.end());
        for (size_t k = first_value; k < end_value; ++k) params[k - 1] = f32_;  // params[k - 1] is ops[k]
        const Type ft = function(types_[fi.type].sub[0], params);
        in.ops[0] = declare(f32_name(fi.name), ft, fi.attr);
        in.type = ft;
        for (size_t k = first_value; k < end_value; ++k) {
          const Value v = resolve(in.ops[k]);
          in.ops[k] = values_[v].kind == ValueKind::Undef ? undef(f32_) : resolve(def(v)->ops[0]);
        }
      }
    }
  }
  // The f32 loads: where the first float component is read when that block dominates the
  // others' (as DXC's GVN keeps the first of its loads), else beside the i32 load.
  if (!splits.empty()) {
    const std::vector<Block> idom = idoms();
    std::vector<uint32_t> rank(blocks_.size(), UINT32_MAX);
    for (size_t i = 0; i < order_.size(); ++i) rank[order_[i]] = static_cast<uint32_t>(i);
    std::unordered_map<uint32_t, Block> block_of;
    for (Block b : order_) {
      for (uint32_t ii : blocks_[b].insts) block_of[ii] = b;
    }
    const auto dominates = [&](Block a, Block b) {
      while (b != a) {
        if (b == order_[0] || idom[b] == kNone) return false;
        b = idom[b];
      }
      return true;
    };
    const auto position = [&](Block b, uint32_t ii) {
      const auto& list = blocks_[b].insts;
      return static_cast<size_t>(std::find(list.begin(), list.end(), ii) - list.begin());
    };
    for (auto& [ci, floats] : splits) {
      uint32_t first = floats[0];
      for (const uint32_t u : floats) {
        const Block bu = block_of[u], bf = block_of[first];
        if (rank[bu] < rank[bf] || (bu == bf && position(bu, u) < position(bf, first))) first = u;
      }
      bool dom = true;
      for (const uint32_t u : floats) dom = dom && dominates(block_of[first], block_of[u]);
      const Block at = dom ? block_of[first] : block_of[ci];
      const size_t pos = dom ? position(at, first) : position(at, ci) + 1;
      Inst call = insts_[ci];
      const FunctionInfo fi = functions_[values_[call.ops[0]].bits];
      const Type ret = named_struct("dx.types.CBufRet.f32", {f32_, f32_, f32_, f32_});
      std::vector<Type> params(types_[fi.type].sub.begin() + 1, types_[fi.type].sub.end());
      const Type ft = function(ret, params);
      call.ops[0] = declare(f32_name(fi.name), ft, fi.attr);
      call.type = ft;
      const uint32_t index = static_cast<uint32_t>(insts_.size());
      call.result = add_value(ValueKind::Inst, ret, index);
      const Value r = call.result;
      add_inst(std::move(call));
      auto& list = blocks_[at].insts;
      list.insert(list.begin() + static_cast<std::ptrdiff_t>(pos), index);
      block_of[index] = at;
      for (const uint32_t u : floats) {
        Inst& e = insts_[u];
        e.ops[0] = r;
        e.type = f32_;
        values_[e.result].type = f32_;
        for (const uint32_t c : users[e.result]) fwd(insts_[c].result, e.result);
      }
    }
  }
  // Casts and other pure values nothing reads any more.
  for (bool changed = true; changed;) {
    changed = false;
    count_users();
    for (Block b : order_) {
      for (uint32_t ii : blocks_[b].insts) {
        const Inst& in = insts_[ii];
        if (!live(in) || in.result == kNone) continue;
        const bool pure = in.op == Op::Cast || in.op == Op::Bin || in.op == Op::Cmp || in.op == Op::Select || in.op == Op::Extract || in.op == Op::Insert;
        if (pure && users.find(in.result) == users.end()) {
          fwd(in.result, undef(values_[in.result].type));
          changed = true;
        }
      }
    }
  }
}

// DXC's dxil-gvn-hoist (DxilSimpleGVNHoist.cpp; it runs after GVN, docs/notes/decompile.md): at a
// conditional branch whose two targets have no other way in, an instruction both targets compute
// from the very same operands is made once, before the branch. The targets' instructions are
// numbered by what they compute (the then target's, then the else target's; operators, casts,
// compares, selects, insert / extractvalue, readnone calls and the reads the pass counts safe:
// constant buffers, textures through Sample / Load / Gather, dimensions; not SampleLevel nor
// buffer loads); in the else target's order, each the then target has too goes up (the then
// target's copy, to the end of the branching block) and the copies use it. Blocks in postorder:
// an inner if's first, so what rose out of it may rise again. 697c20c4: both sides of an if
// build the same { half, half } pairs from a load made before it (lab9 br1.hlsl).
void Module::hoist_common() {
  forward_.resize(values_.size(), kNone);
  const auto callee = [&](const Inst& in) -> const FunctionInfo& { return functions_[values_[in.ops[0]].bits]; };
  const auto numbered = [&](const Inst& in) {
    if (in.result == kNone || in.op == Op::Read || in.op == Op::Write || resolve(in.result) != in.result) return false;
    switch (in.op) {
      case Op::Bin:
      case Op::Cast:
      case Op::Cmp:
      case Op::Select:
      case Op::Gep:
      case Op::Insert:
      case Op::Extract: return true;
      case Op::Call: {
        const FunctionInfo& f = callee(in);
        // (Handles are annotated after the pass, at each use; wave operations are not pure.)
        if (f.name == "dx.op.annotateHandle" || f.name.starts_with("dx.op.wave") || f.name.starts_with("dx.op.quad")) return false;
        if (f.attr == Attr::ReadNone) return true;
        if (f.attr != Attr::ReadOnly) return false;
        static const char* const safe[] = {"dx.op.cbufferLoadLegacy.", "dx.op.sample.", "dx.op.sampleBias.", "dx.op.sampleCmp.",
                                           "dx.op.sampleCmpLevel.", "dx.op.sampleCmpLevelZero.", "dx.op.sampleGrad.",
                                           "dx.op.checkAccessFullyMapped.", "dx.op.getDimensions", "dx.op.textureLoad.",
                                           "dx.op.textureGather.", "dx.op.textureGatherCmp.", "dx.op.texture2DMSGetSamplePosition",
                                           "dx.op.renderTargetGetSampleCount", "dx.op.renderTargetGetSamplePosition", "dx.op.calculateLOD."};
        for (const char* s : safe) {
          if (f.name.starts_with(s)) return true;
        }
        return false;
      }
      default: return false;
    }
  };
  const auto swapped = [](Pred p) {
    switch (p) {
      case Pred::FOgt: return Pred::FOlt;
      case Pred::FOlt: return Pred::FOgt;
      case Pred::FOge: return Pred::FOle;
      case Pred::FOle: return Pred::FOge;
      case Pred::FUgt: return Pred::FUlt;
      case Pred::FUlt: return Pred::FUgt;
      case Pred::FUge: return Pred::FUle;
      case Pred::FUle: return Pred::FUge;
      case Pred::IUgt: return Pred::IUlt;
      case Pred::IUlt: return Pred::IUgt;
      case Pred::IUge: return Pred::IUle;
      case Pred::IUle: return Pred::IUge;
      case Pred::ISgt: return Pred::ISlt;
      case Pred::ISlt: return Pred::ISgt;
      case Pred::ISge: return Pred::ISle;
      case Pred::ISle: return Pred::ISge;
      default: return p;
    }
  };
  const auto operands = [](const Inst& in) { return in.op == Op::Extract ? size_t{1} : in.op == Op::Insert ? size_t{2} : in.ops.size(); };
  // Not where a side holds a loop: the back end splits a loop guard's skip edge into a block of
  // its copies (a0c4da85: `tid.y << 2` in the skip block and before the loop), so the lift has
  // two sides there where DXC's guard went straight to the loop's exit (two ways in: no hoist).
  // The dominator tree's intervals say what a side dominates; a back edge is one to a block that
  // dominates its source.
  const std::vector<Block> idom = idoms();
  const size_t nb = blocks_.size();
  std::vector<uint32_t> enter(nb, 0), leave(nb, 0);
  {
    std::vector<std::vector<Block>> kids(nb);
    for (const Block b : order_) {
      if (b != order_[0] && idom[b] != kNone) kids[idom[b]].push_back(b);
    }
    uint32_t clock = 0;
    std::vector<std::pair<Block, size_t>> stack{{order_[0], 0}};
    enter[order_[0]] = clock++;
    while (!stack.empty()) {
      auto& [b, k] = stack.back();
      if (k < kids[b].size()) {
        const Block c = kids[b][k++];
        enter[c] = clock++;
        stack.push_back({c, 0});
      } else {
        leave[b] = clock++;
        stack.pop_back();
      }
    }
  }
  const auto dominates = [&](Block a, Block b) { return enter[a] <= enter[b] && leave[b] <= leave[a]; };
  std::vector<Block> loop_heads;  // a back edge's target
  for (const Block b : order_) {
    each_successor(insts_[blocks_[b].insts.back()], [&](uint32_t h) {
      if (dominates(h, b)) loop_heads.push_back(h);
    });
  }
  const auto holds_loop = [&](Block side) {
    return std::any_of(loop_heads.begin(), loop_heads.end(), [&](Block h) { return dominates(side, h); });
  };
  std::string key;
  for (auto bi = order_.rbegin(); bi != order_.rend(); ++bi) {
    const Block bb = *bi;
    const Inst& t = insts_[blocks_[bb].insts.back()];
    if (t.op != Op::CondBr) continue;
    const Block s0 = t.ops[1], s1 = t.ops[2];
    if (s0 == s1 || s0 == bb || s1 == bb || blocks_[s0].preds.size() != 1 || blocks_[s1].preds.size() != 1) continue;
    if (holds_loop(s0) || holds_loop(s1)) continue;
    std::unordered_map<Value, uint32_t> number;
    std::unordered_map<std::string, uint32_t> exprs;
    uint32_t next = 1;
    const auto number_of = [&](Value v) {
      const auto [it, fresh] = number.try_emplace(resolve(v), next);
      if (fresh) ++next;
      return it->second;
    };
    std::unordered_map<uint32_t, std::vector<uint32_t>> made;  // a number -> its instructions (s0's, then s1's)
    std::vector<uint32_t> candidates;
    for (const Block s : {s0, s1}) {
      for (const uint32_t ii : blocks_[s].insts) {
        const Inst& in = insts_[ii];
        if (!numbered(in)) continue;
        const size_t nv = operands(in);
        std::vector<uint32_t> ops(in.ops.size());
        for (size_t k = 0; k < in.ops.size(); ++k) ops[k] = k < nv ? number_of(in.ops[k]) : in.ops[k];
        uint8_t code = in.code;
        const bool commutative = in.op == Op::Bin && (static_cast<Bin>(in.code) == Bin::Add || static_cast<Bin>(in.code) == Bin::Mul ||
                                                      static_cast<Bin>(in.code) == Bin::And || static_cast<Bin>(in.code) == Bin::Or ||
                                                      static_cast<Bin>(in.code) == Bin::Xor);
        if ((commutative || in.op == Op::Cmp) && ops.size() == 2 && ops[0] > ops[1]) {
          std::swap(ops[0], ops[1]);
          if (in.op == Op::Cmp) code = static_cast<uint8_t>(swapped(static_cast<Pred>(in.code)));
        }
        key.assign(1, static_cast<char>(in.op));
        key += static_cast<char>(code);
        key_u32(key, in.aux);
        key_u32(key, in.type);
        key_u32(key, values_[in.result].type);
        for (const uint32_t o : ops) key_u32(key, o);
        const auto [it, fresh] = exprs.try_emplace(key, next);
        if (fresh) ++next;
        number[in.result] = it->second;
        if (s == s0) {
          made[it->second].push_back(ii);
        } else if (const auto m = made.find(it->second); m != made.end()) {
          m->second.push_back(ii);
          candidates.push_back(it->second);
        }
      }
    }
    std::unordered_set<uint32_t> done;
    for (const uint32_t c : candidates) {
      if (!done.insert(c).second) continue;
      const std::vector<uint32_t>& group = made[c];
      const Inst& first = insts_[group[0]];
      bool same = true;
      for (size_t g = 1; g < group.size() && same; ++g) {
        const Inst& o = insts_[group[g]];
        same = o.ops.size() == first.ops.size();
        for (size_t k = 0; k < first.ops.size() && same; ++k) {
          same = k < operands(first) ? resolve(o.ops[k]) == resolve(first.ops[k]) : o.ops[k] == first.ops[k];
        }
      }
      if (!same) continue;
      auto& from = blocks_[s0].insts;
      from.erase(std::find(from.begin(), from.end(), group[0]));
      auto& to = blocks_[bb].insts;
      to.insert(to.end() - 1, group[0]);
      for (size_t g = 1; g < group.size(); ++g) forward_[insts_[group[g]].result] = first.result;
    }
  }
}

// A mesh program's counts made safe (the PC form, set_mesh_count_guard). The lift takes the console
// compiler's own check off (1 and 1 where a count is 0 or past the record's maxima, a culled
// primitive, the exports only where the counts are good), so the output stores can go in the ifs
// that compute them (mesh_outputs). AMD's PC compiler puts back only the zero case (both 0 where
// one is, gfx1200): a count past the maxima reaches the hardware's output request as it is, and
// the GPU stands still (the frame lab's losses at indirect mesh dispatches, runs 183-236:
// 327a80d5's count is min(start + 2^k, limit) - start, about 4 billion for a group past the
// limit). Here each count, read anywhere after both are made, is 0 where the console's check
// fails it (and at most the declared maximum where the PC form declares fewer): such a group
// requests nothing and its ifs store nothing, as the console's draws nothing. The compute ifs and
// the stores still test the same value, so mesh_outputs joins them as before.
bool Module::mesh_count_guard(std::string& error) {
  if (!mesh_guard_ || stage_ != Stage::Mesh || order_.empty()) return true;
  const auto callee = [&](const Inst& in) -> const FunctionInfo& { return functions_[values_[in.ops[0]].bits]; };
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  const auto is_call = [&](const Inst& in, std::string_view prefix) { return in.op == Op::Call && callee(in).name.starts_with(prefix); };
  std::vector<Block> home(values_.size(), kNone);
  uint32_t call = kNone;
  for (const Block b : order_) {
    for (const uint32_t pi : blocks_[b].phis) {
      if (insts_[pi].result != kNone) home[insts_[pi].result] = b;
    }
    for (const uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.result != kNone) home[in.result] = b;
      if (!live(in) || !is_call(in, "dx.op.setMeshOutputCounts")) continue;
      if (call != kNone) {
        error = "mesh count guard: SetMeshOutputCounts twice";
        return false;
      }
      call = ii;
    }
  }
  if (call == kNone) return true;  // no request: nothing is drawn
  // The counts as the source gave them: through the capped form's UMin(n, declared) and the back
  // end's WaveReadLaneFirst (what the guards read too, mesh_outputs' first_lane_of).
  const auto source_of = [&](Value o, uint32_t declared) {
    o = resolve(o);
    for (int k = 0; k < 2 && values_[o].kind == ValueKind::Inst; ++k) {
      const Inst& in = insts_[values_[o].bits];
      uint64_t op = 0, d = 0;
      if (is_call(in, "dx.op.binary.") && in.ops.size() == 4 && constant_int(in.ops[1], op) && op == 40 && constant_int(in.ops[3], d) && d == declared) {
        o = resolve(in.ops[2]);
      } else if (is_call(in, "dx.op.waveReadLaneFirst.") && in.ops.size() == 3) {
        o = resolve(in.ops[2]);
      } else {
        break;
      }
    }
    return o;
  };
  Value count[2];
  bool varies[2];
  for (int k = 0; k < 2; ++k) {
    count[k] = source_of(insts_[call].ops[2 + k], mesh_guard_declared_[k]);
    varies[k] = values_[count[k]].kind == ValueKind::Inst;
  }
  if (!varies[0] && !varies[1]) return true;  // the source's own constants
  if (count[0] == count[1] && (mesh_guard_max_[0] != mesh_guard_max_[1] || mesh_guard_declared_[0] != mesh_guard_declared_[1])) {
    error = "mesh count guard: one value for both counts, with different maxima";
    return false;
  }
  const std::vector<Block> idom = idoms();
  const auto dominates = [&](Block a, Block b) {
    for (;;) {
      if (a == b) return true;
      if (b == order_[0] || idom[b] == kNone || idom[b] == b) return false;
      b = idom[b];
    }
  };
  // Where the later of the two is made: the start of its block's instructions (a phi), or just
  // after it. Reads before that are the program's work with the count as the console has it
  // (a count read before the other is made: 0058061c's vertex count); from there on every read
  // takes the safe count. The request and every output store must come after it.
  Block at = kNone;
  size_t after = 0;
  for (int k = 0; k < 2; ++k) {
    if (!varies[k]) continue;
    const Block b = home[count[k]];
    if (b == kNone) {
      error = "mesh count guard: a count made in no block";
      return false;
    }
    const uint32_t di = static_cast<uint32_t>(values_[count[k]].bits);
    size_t pos = 0;
    if (insts_[di].op != Op::Phi) {
      const auto& list = blocks_[b].insts;
      pos = static_cast<size_t>(std::find(list.begin(), list.end(), di) - list.begin()) + 1;
    }
    if (at == kNone || (b == at && pos > after) || (b != at && dominates(at, b))) {
      at = b;
      after = pos;
    } else if (b != at && !dominates(b, at)) {
      error = "mesh count guard: the counts are made where neither comes first";
      return false;
    }
  }
  const auto is_count = [&](Value v) {
    v = resolve(v);
    return (varies[0] && v == count[0]) || (varies[1] && v == count[1]);
  };
  // After the counts: in a block they dominate, or in their own block from `after` on.
  const auto past = [&](Block u, size_t i) { return u == at ? i >= after : dominates(at, u); };
  // The operands that are values (as mesh_outputs reads them).
  const auto operands = [&](const Inst& in) -> std::pair<size_t, size_t> {
    const size_t n = in.op == Op::Extract ? 1
                     : in.op == Op::Insert ? 2
                     : in.op == Op::Br     ? 0
                     : (in.op == Op::CondBr || in.op == Op::Switch) ? 1
                                                                     : in.ops.size();
    return {in.op == Op::Call ? 1 : 0, n};
  };
  // A group the check fails does nothing on the console but its work: a program that wrote
  // memory (none of the 8291 mesh programs, 2026-12-13) would lose that work where its ifs test
  // the safe count.
  for (const Block u : order_) {
    const auto& list = blocks_[u].insts;
    for (size_t i = 0; i < list.size(); ++i) {
      const Inst& in = insts_[list[i]];
      if (!live(in) || in.op != Op::Call) continue;
      if (is_call(in, "dx.op.bufferStore.") || is_call(in, "dx.op.rawBufferStore.") || is_call(in, "dx.op.textureStore") ||
          is_call(in, "dx.op.atomicBinOp.") || is_call(in, "dx.op.atomicCompareExchange.")) {
        error = "mesh count guard: a mesh program that writes memory";
        return false;
      }
      const bool output = list[i] == call || is_call(in, "dx.op.storeVertexOutput.") || is_call(in, "dx.op.storePrimitiveOutput.") ||
                          is_call(in, "dx.op.emitIndices");
      if (output && !past(u, i)) {
        error = "mesh count guard: an output written before the counts are made";
        return false;
      }
    }
  }
  // The broadcast's barrier wants every thread through `at` once: no way from the entry to an end
  // past it, and no way from it back to it.
  std::vector<std::vector<Block>> succ(blocks_.size());
  for (const Block b : order_) {
    for (const Block q : blocks_[b].preds) {
      if (std::find(succ[q].begin(), succ[q].end(), b) == succ[q].end()) succ[q].push_back(b);
    }
  }
  const auto reaches = [&](Block from, const auto& stop, Block avoid) {
    std::vector<uint8_t> seen(blocks_.size(), 0);
    std::vector<Block> work{from};
    while (!work.empty()) {
      const Block b = work.back();
      work.pop_back();
      if (b == avoid || seen[b]) continue;
      seen[b] = 1;
      if (stop(b)) return true;
      for (const Block s : succ[b]) work.push_back(s);
    }
    return false;
  };
  const bool ends_past = at != order_[0] && reaches(order_[0], [&](Block b) { return succ[b].empty(); }, at);
  bool loops = false;
  for (const Block s : succ[at]) loops |= reaches(s, [&](Block b) { return b == at; }, kNone);
  if (ends_past || loops) {
    error = ends_past ? "mesh count guard: a thread can end without passing where the counts are made"
                      : "mesh count guard: the counts are made in a loop";
    return false;
  }
  // bad = either 0 or past the record's maxima (the console's check); each count 0 where bad.
  const Block scratch = block();
  const Block was = cur_;
  cur_ = scratch;
  Value bad = kNone;
  for (int k = 0; k < 2; ++k) {
    const Value b = or_(cmp(Pred::IEq, count[k], u32(0)), cmp(Pred::IUgt, count[k], u32(mesh_guard_max_[k])));
    bad = bad == kNone ? b : or_(bad, b);
  }
  Value safe[2];
  for (int k = 0; k < 2; ++k) {
    Value c = count[k];
    const uint32_t declared = mesh_guard_declared_[k];
    if (declared < mesh_guard_max_[k]) c = select(cmp(Pred::IUlt, c, u32(declared)), c, u32(declared));
    safe[k] = select(bad, u32(0), c);
  }
  const std::vector<uint32_t> made(blocks_[scratch].insts.begin(), blocks_[scratch].insts.end());
  blocks_[scratch].insts.clear();
  // Thread 0's counts to every thread (`if (tid == 0) lds = counts; barrier; counts = lds`): the
  // hardware is asked for thread 0's (AMD's compiler sends wave 0's first lane, as the console's
  // back end does), and each lane's stores test its own count. Where the counts differ across the
  // group, which the game's data never makes (its draws would export past what they asked for)
  // but stale buffers do (the frame lab, run 238: 5ff180d5's start of a group is
  // `base + tid / (W + 1)`), a lane stored past the request. ref\larp (lower.rs emit_mesh_alloc,
  // `lds_slot`) broadcasts them so. J, a new block, takes the rest of `at`; T stores.
  Value sent[2] = {safe[0], safe[1]};
  const Block t0 = block(), j = block();
  const Type pair = array(i32_, 2);
  const Value lds = global("am.mesh_counts", pair, 3, 4);
  cur_ = t0;
  for (int k = 0; k < 2; ++k) store(gep(pair, lds, {u32(0), u32(k)}), safe[k], 4);
  br(j);
  cur_ = j;
  dx_call(80, "barrier", kNone, void_, {i32_}, Attr::NoDuplicate, {u32(9)});  // GroupMemoryBarrierWithGroupSync
  for (int k = 0; k < 2; ++k) sent[k] = load(i32_, gep(pair, lds, {u32(0), u32(k)}), 4);
  cur_ = was;
  const auto sent_of = [&](Value v) { return resolve(v) == count[0] ? sent[0] : sent[1]; };
  for (const Block u : order_) {
    for (const uint32_t pi : blocks_[u].phis) {
      Inst& p = insts_[pi];
      if (!live(p)) continue;
      for (size_t k = 0; k + 1 < p.ops.size(); k += 2) {
        if (is_count(p.ops[k]) && dominates(at, p.ops[k + 1])) p.ops[k] = sent_of(p.ops[k]);  // (at the end of its block)
      }
    }
    const auto& list = blocks_[u].insts;
    for (size_t i = 0; i < list.size(); ++i) {
      Inst& in = insts_[list[i]];
      if (!live(in) || !past(u, i)) continue;
      const auto [lo, hi] = operands(in);
      for (size_t q = lo; q < hi; ++q) {
        if (is_count(in.ops[q])) in.ops[q] = sent_of(in.ops[q]);
      }
    }
  }
  // `at`: what it had up to the counts, the check, then `br tid == 0, T, J`; J: the rest.
  std::vector<uint32_t>& list = blocks_[at].insts;
  std::vector<uint32_t> rest(list.begin() + static_cast<std::ptrdiff_t>(after), list.end());
  list.resize(after);
  list.insert(list.end(), made.begin(), made.end());
  std::vector<uint32_t>& jl = blocks_[j].insts;
  jl.insert(jl.end(), rest.begin(), rest.end());
  for (const Block s : succ[at]) {  // (`at`'s edges are J's now)
    for (Block& q : blocks_[s].preds) {
      if (q == at) q = j;
    }
    for (const uint32_t pi : blocks_[s].phis) {
      Inst& ph = insts_[pi];
      for (size_t k = 1; k < ph.ops.size(); k += 2) {
        if (ph.ops[k] == at) ph.ops[k] = j;
      }
    }
  }
  cur_ = at;
  cond_br(cmp(Pred::IEq, flat_thread_id_in_group(), u32(0)), t0, j);
  cur_ = was;
  order_.insert(std::find(order_.begin(), order_.end(), at) + 1, {t0, j});
  if (layout_key(at) != UINT64_MAX) {
    set_layout(t0, layout_key(at));
    set_layout(j, layout_key(at));
  }
  return true;
}

// A mesh program's outputs as its source wrote them: SetMeshOutputCounts first, then
// `if (tid < n) { compute; store }`. The console compiler computes the outputs above its output
// request and stores them after it, in ifs on the same conditions; the lift has that order
// (`if (c) x = ...; SetMeshOutputCounts; if (c) store x`), which the back end lowers otherwise
// (v_cmp + s_and_saveexec where the game has v_cmpx, and a check of the packed primitive the
// game has not: lab, docs/notes/decompile-ms.md). Here each store block (`br c, E, K`, E one
// block of output stores and what only they read) goes to the end of the earlier if on the same
// c (`br c, X .. Xend, J`, J joining only the two), J's phis read as Xend gives them, and the
// call goes up, with the pure values it reads, to the end of the first such if's block.
void Module::mesh_outputs() {
  if (stage_ != Stage::Mesh || order_.empty()) return;
  const auto callee = [&](const Inst& in) -> const FunctionInfo& { return functions_[values_[in.ops[0]].bits]; };
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  const auto is_call = [&](const Inst& in, std::string_view prefix) { return in.op == Op::Call && callee(in).name.starts_with(prefix); };
  const auto output = [&](const Inst& in) {
    return is_call(in, "dx.op.storeVertexOutput.") || is_call(in, "dx.op.storePrimitiveOutput.") || is_call(in, "dx.op.emitIndices");
  };
  // Where each value is made, and the dominator tree's intervals.
  const size_t nb = blocks_.size();
  std::vector<Block> home(values_.size(), kNone);
  uint32_t call = kNone;
  Block call_block = kNone;
  for (const Block b : order_) {
    for (const uint32_t pi : blocks_[b].phis) home[insts_[pi].result] = b;
    for (const uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.result != kNone) home[in.result] = b;
      if (live(in) && is_call(in, "dx.op.setMeshOutputCounts")) {
        if (call != kNone) return;
        call = ii;
        call_block = b;
      }
    }
  }
  if (call == kNone) return;
  const std::vector<Block> idom = idoms();
  std::vector<uint32_t> enter(nb, 0), leave(nb, 0);
  {
    std::vector<std::vector<Block>> kids(nb);
    for (const Block b : order_) {
      if (b != order_[0] && idom[b] != kNone) kids[idom[b]].push_back(b);
    }
    uint32_t clock = 0;
    std::vector<std::pair<Block, size_t>> stack{{order_[0], 0}};
    enter[order_[0]] = clock++;
    while (!stack.empty()) {
      auto& [b, k] = stack.back();
      if (k < kids[b].size()) {
        const Block c = kids[b][k++];
        enter[c] = clock++;
        stack.push_back({c, 0});
      } else {
        leave[b] = clock++;
        stack.pop_back();
      }
    }
  }
  const auto dominates = [&](Block a, Block b) { return enter[a] <= enter[b] && leave[b] <= leave[a]; };
  // A value is there at the end of block b: not an instruction's, or made in a block that dominates b.
  const auto there = [&](Value v, Block b) {
    v = resolve(v);
    return values_[v].kind != ValueKind::Inst || (home[v] != kNone && dominates(home[v], b));
  };
  // Uses of each value (live instructions and phis).
  std::unordered_map<Value, std::vector<Block>> users;
  for (const Block b : order_) {
    for (const uint32_t pi : blocks_[b].phis) {
      const Inst& p = insts_[pi];
      if (resolve(p.result) != p.result) continue;
      for (size_t k = 0; k + 1 < p.ops.size(); k += 2) users[resolve(p.ops[k])].push_back(b);
    }
    for (const uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (!live(in)) continue;
      const size_t n = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : in.op == Op::Br ? 0 : in.op == Op::CondBr ? 1 : in.ops.size();
      for (size_t k = in.op == Op::Call ? 1 : 0; k < n; ++k) users[resolve(in.ops[k])].push_back(b);
    }
  }
  const auto incoming = [&](const Inst& phi, Block from) -> Value {
    for (size_t k = 0; k + 1 < phi.ops.size(); k += 2) {
      if (phi.ops[k + 1] == from) return resolve(phi.ops[k]);
    }
    return kNone;
  };
  // The counts as the source gave them: the back end reads a count it cannot prove uniform with
  // v_readfirstlane (the lift's WaveReadLaneFirst), and its export guards compare that copy
  // (`n' > tid`) where the source's if compares n (`tid < n`; 00104e0e).
  const auto first_lane_of = [&](Value v) {
    v = resolve(v);
    if (values_[v].kind != ValueKind::Inst) return v;
    const Inst& in = insts_[values_[v].bits];
    return is_call(in, "dx.op.waveReadLaneFirst.") && in.ops.size() == 3 ? resolve(in.ops[2]) : v;
  };
  const auto same_condition = [&](Value a, Value b) {
    a = resolve(a), b = resolve(b);
    if (a == b) return true;
    if (values_[a].kind != ValueKind::Inst || values_[b].kind != ValueKind::Inst) return false;
    const Inst& x = insts_[values_[a].bits];
    const Inst& y = insts_[values_[b].bits];
    if (x.op != Op::Cmp || y.op != Op::Cmp || x.ops.size() != 2 || y.ops.size() != 2) return false;
    const Value x0 = first_lane_of(x.ops[0]), x1 = first_lane_of(x.ops[1]);
    const Value y0 = first_lane_of(y.ops[0]), y1 = first_lane_of(y.ops[1]);
    const auto swapped = [](Pred p) {
      switch (p) {
        case Pred::IUgt: return Pred::IUlt;
        case Pred::IUlt: return Pred::IUgt;
        case Pred::IUge: return Pred::IUle;
        case Pred::IUle: return Pred::IUge;
        case Pred::ISgt: return Pred::ISlt;
        case Pred::ISlt: return Pred::ISgt;
        case Pred::ISge: return Pred::ISle;
        case Pred::ISle: return Pred::ISge;
        default: return p;
      }
    };
    const Pred px = static_cast<Pred>(x.code), py = static_cast<Pred>(y.code);
    return (x0 == y0 && x1 == y1 && px == py) || (x0 == y1 && x1 == y0 && px == swapped(py));
  };
  struct Move {
    Block be, e, xend, j;
  };
  std::vector<Move> moves;
  Block first = kNone;  // the first producing if's block
  for (const Block be : order_) {
    if (!dominates(call_block, be)) continue;  // (the call's own block too: its branch is after it)
    const Inst& t = insts_[blocks_[be].insts.back()];
    if (t.op != Op::CondBr) continue;
    const Value c = resolve(t.ops[0]);
    const Block e = t.ops[1], k = t.ops[2];
    if (e == k || blocks_[e].preds.size() != 1 || !blocks_[e].phis.empty()) continue;
    const Inst& et = insts_[blocks_[e].insts.back()];
    if (et.op != Op::Br || et.ops[0] != k) continue;
    bool live_phi = false;
    for (const uint32_t pi : blocks_[k].phis) live_phi |= resolve(insts_[pi].result) == insts_[pi].result;
    if (live_phi) continue;
    // E: output stores and values only E reads.
    bool ok = true, stores = false;
    for (size_t q = 0; q + 1 < blocks_[e].insts.size() && ok; ++q) {
      const Inst& in = insts_[blocks_[e].insts[q]];
      if (!live(in)) continue;
      if (output(in)) {
        stores = true;
        continue;
      }
      const bool pure = in.op == Op::Bin || in.op == Op::Cast || in.op == Op::Cmp || in.op == Op::Select || in.op == Op::Extract ||
                        (in.op == Op::Call && callee(in).attr == Attr::ReadNone);
      if (!pure || in.result == kNone) ok = false;
      else if (const auto u = users.find(in.result); u != users.end()) {
        for (const Block ub : u->second) ok &= ub == e;
      }
    }
    if (!ok || !stores) continue;
    // The if on c that computed what E stores, before it.
    Move mv{be, e, kNone, kNone};
    for (const Block bp : order_) {
      if (bp == be || !dominates(bp, be)) continue;
      const Inst& pt = insts_[blocks_[bp].insts.back()];
      if (pt.op != Op::CondBr || !same_condition(pt.ops[0], c)) continue;
      const Block x = pt.ops[1], j = pt.ops[2];
      if (x == j || blocks_[x].preds.size() != 1 || blocks_[j].preds.size() != 2) continue;
      const Block xend = blocks_[j].preds[0] == bp ? blocks_[j].preds[1] : blocks_[j].preds[1] == bp ? blocks_[j].preds[0] : kNone;
      if (xend == kNone || xend == bp || !dominates(x, xend) || !dominates(j, be)) continue;
      if (insts_[blocks_[xend].insts.back()].op != Op::Br) continue;
      mv.xend = xend;
      mv.j = j;
      if (first == kNone || dominates(bp, first)) first = bp;
      break;
    }
    if (mv.xend == kNone) continue;
    // What E reads from outside: there at Xend's end, or J's phis (Xend's value).
    for (const uint32_t ii : blocks_[e].insts) {
      const Inst& in = insts_[ii];
      if (!live(in) || in.op == Op::Br) continue;
      const size_t n = in.op == Op::Extract ? 1 : in.ops.size();
      for (size_t q = in.op == Op::Call ? 1 : 0; q < n && ok; ++q) {
        const Value v = resolve(in.ops[q]);
        if (values_[v].kind == ValueKind::Inst && home[v] == e) continue;
        if (there(v, mv.xend)) continue;
        const uint32_t vi = values_[v].kind == ValueKind::Inst ? static_cast<uint32_t>(values_[v].bits) : kNone;
        ok = vi != kNone && insts_[vi].op == Op::Phi && home[v] == mv.j && incoming(insts_[vi], mv.xend) != kNone &&
             there(incoming(insts_[vi], mv.xend), mv.xend);
      }
    }
    if (ok) moves.push_back(mv);
  }
  if (moves.empty() || first == kNone || !dominates(first, call_block)) return;
  // The call's counts, made again at the end of `first` where they are not there: pure values
  // whose operands are (no division: it may fault where the source did not divide).
  std::vector<uint32_t> chain;  // in order, operands first
  std::unordered_set<Value> seen;
  bool movable = true;
  const std::function<void(Value)> need_at = [&](Value v) {
    v = resolve(v);
    if (!movable || there(v, first) || !seen.insert(v).second) return;
    if (values_[v].kind != ValueKind::Inst) return;
    const uint32_t vi = static_cast<uint32_t>(values_[v].bits);
    const Inst& in = insts_[vi];
    const bool divides = in.op == Op::Bin && (static_cast<Bin>(in.code) == Bin::UDiv || static_cast<Bin>(in.code) == Bin::SDiv ||
                                              static_cast<Bin>(in.code) == Bin::URem || static_cast<Bin>(in.code) == Bin::SRem);
    const bool pure = (in.op == Op::Bin && !divides) || in.op == Op::Cast || in.op == Op::Cmp || in.op == Op::Select ||
                      (in.op == Op::Call && callee(in).attr == Attr::ReadNone);
    if (!pure) {
      movable = false;
      return;
    }
    for (size_t q = in.op == Op::Call ? 1 : 0; q < in.ops.size(); ++q) need_at(in.ops[q]);
    chain.push_back(vi);
  };
  // The counts without the back end's WaveReadLaneFirst (it reads them so again); one only the
  // call read goes.
  std::vector<std::pair<size_t, Value>> plain;
  for (size_t q = 2; q < insts_[call].ops.size(); ++q) {
    const Value o = resolve(insts_[call].ops[q]), f = first_lane_of(o);
    if (f != o) plain.push_back({q, f});
  }
  for (size_t q = 1; q < insts_[call].ops.size(); ++q) {
    const auto it = std::find_if(plain.begin(), plain.end(), [&](const auto& pq) { return pq.first == q; });
    need_at(it != plain.end() ? it->second : insts_[call].ops[q]);
  }
  if (!movable) return;
  std::vector<Value> stripped;
  for (const auto& [q, f] : plain) {
    stripped.push_back(resolve(insts_[call].ops[q]));
    insts_[call].ops[q] = f;
  }
  for (const uint32_t ii : chain) {  // (pure: each has a result)
    auto& from = blocks_[home[insts_[ii].result]].insts;
    from.erase(std::find(from.begin(), from.end(), ii));
    auto& list = blocks_[first].insts;
    list.insert(list.end() - 1, ii);
    home[insts_[ii].result] = first;
  }
  {
    auto& from = blocks_[call_block].insts;
    from.erase(std::find(from.begin(), from.end(), call));
    auto& list = blocks_[first].insts;
    list.insert(list.end() - 1, call);
  }
  for (const Move& mv : moves) {
    std::vector<uint32_t> body(blocks_[mv.e].insts.begin(), blocks_[mv.e].insts.end() - 1);
    for (const uint32_t ii : body) {
      Inst& in = insts_[ii];
      const size_t n = in.op == Op::Extract ? 1 : in.ops.size();
      for (size_t q = in.op == Op::Call ? 1 : 0; q < n; ++q) {
        const Value v = resolve(in.ops[q]);
        if (values_[v].kind == ValueKind::Inst && home[v] == mv.j && insts_[values_[v].bits].op == Op::Phi)
          in.ops[q] = incoming(insts_[values_[v].bits], mv.xend);
      }
    }
    auto& e = blocks_[mv.e].insts;
    e.erase(e.begin(), e.end() - 1);
    auto& list = blocks_[mv.xend].insts;
    list.insert(list.end() - 1, body.begin(), body.end());
    for (const uint32_t ii : body) {
      if (insts_[ii].result != kNone) home[insts_[ii].result] = mv.xend;
    }
    insts_[blocks_[mv.be].insts.back()].ops[0] = boolean(false);
    // A 16-bit output the lift read back from its packed dword (through J's phi it could not see
    // the halves the dword was made of: lift_vs.cpp's halves): `fptrunc(f16tof32(w))` with w
    // `lo | hi << 16` (or `w >> 16`) of `f32tof16(fpext h)` halves is h. Both halves of a packed
    // dword or neither: the console compiler joins the two at the first of their stores, where a
    // value sink_to_uses puts at the second's store is not made yet (sink_to_uses, Mesh).
    std::map<std::tuple<uint64_t, uint64_t, uint64_t>, std::pair<uint32_t, Value>> halves;  // (id, row, col) -> store, h
    for (const uint32_t ii : body) {
      Inst& in = insts_[ii];
      if (!is_call(in, "dx.op.storeVertexOutput.f16") && !is_call(in, "dx.op.storePrimitiveOutput.f16")) continue;
      if (in.ops.size() < 6) continue;
      const auto def = [&](Value v) -> const Inst* {
        v = resolve(v);
        return values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
      };
      const auto bin = [&](Value v, Bin b, Value& x, uint64_t& k) {
        const Inst* d = def(v);
        if (!d || d->op != Op::Bin || static_cast<Bin>(d->code) != b || !constant_int(d->ops[1], k)) return false;
        x = d->ops[0];
        return true;
      };
      const auto half_of = [&](Value v) -> Value {  // f32tof16(fpext h): h
        const Inst* c = def(v);
        if (!c || !is_call(*c, "dx.op.legacyF32ToF16") || c->ops.size() != 3) return kNone;
        const Inst* e = def(c->ops[2]);
        if (!e || e->op != Op::Cast || static_cast<Cast>(e->code) != Cast::FpExt || values_[resolve(e->ops[0])].type != f16_) return kNone;
        return resolve(e->ops[0]);
      };
      const auto parts = [&](Value w, Value& lo, Value& hi) {  // lo | hi << 16
        const Inst* o = def(w);
        if (!o || o->op != Op::Bin || static_cast<Bin>(o->code) != Bin::Or) return false;
        for (int s = 0; s < 2; ++s) {
          Value x = kNone;
          uint64_t k = 0;
          if (bin(o->ops[1 - s], Bin::Shl, x, k) && k == 16) {
            lo = o->ops[s];
            hi = x;
            return true;
          }
        }
        return false;
      };
      const auto folded = [&]() -> Value {
        const Inst* t = def(in.ops[5]);
        if (!t || t->op != Op::Cast || static_cast<Cast>(t->code) != Cast::FpTrunc) return kNone;
        const Inst* f = def(t->ops[0]);
        if (!f || !is_call(*f, "dx.op.legacyF16ToF32") || f->ops.size() != 3) return kNone;
        Value w = f->ops[2], lo = kNone, hi = kNone, sh = kNone;
        uint64_t k = 0;
        if (bin(w, Bin::LShr, sh, k) && k == 16 && parts(sh, lo, hi)) return half_of(lo) != kNone ? half_of(hi) : kNone;
        if (parts(w, lo, hi)) return half_of(hi) != kNone ? half_of(lo) : kNone;
        return kNone;
      };
      uint64_t id = 0, row = 0, col = 0;
      if (!constant_int(in.ops[2], id) || !constant_int(in.ops[3], row) || !constant_int(in.ops[4], col)) {
        id = UINT64_MAX;  // (not paired: never folded)
        row = ii;
      }
      halves[{id, row, col}] = {ii, id == UINT64_MAX ? kNone : folded()};
    }
    for (const auto& [key, store] : halves) {
      const auto& [id, row, col] = key;
      const auto partner = halves.find({id, row, col ^ 1});
      if (store.second == kNone || (partner != halves.end() && partner->second.second == kNone)) continue;
      insts_[store.first].ops[5] = store.second;
    }
  }
  fold_constant_branches();
  remove_dead();  // (J's phis only the stores read, the guards' compares)
  // A WaveReadLaneFirst of a count that nothing reads now goes (a wave operation: kept by
  // remove_dead).
  if (stripped.empty()) return;
  std::unordered_set<Value> read;
  for (const Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (const uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (!live(in)) continue;
        if (in.op == Op::Phi) {
          for (size_t k = 0; k + 1 < in.ops.size(); k += 2) read.insert(resolve(in.ops[k]));
          continue;
        }
        if (in.op == Op::Br) continue;
        const size_t n = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : in.op == Op::CondBr || in.op == Op::Switch ? 1 : in.ops.size();
        for (size_t k = in.op == Op::Call ? 1 : 0; k < n; ++k) read.insert(resolve(in.ops[k]));
      }
    }
  }
  for (const Value o : stripped) {
    if (read.count(o)) continue;
    forward_.resize(values_.size(), kNone);
    forward_[o] = undef(values_[o].type);
  }
}

// DXC's order within a block: a value is computed where the source asks for it, just before its
// first use (its operands before it, in turn); the parts of a vector result are taken out right
// after the call that makes it. So instructions go in units: a call or instruction with its
// extracts in this block (by index) after it, or a single instruction. Taken from the last unit
// up: an operator, a cast, a compare, a select, a constant buffer read (and extracts of values
// from other blocks) move to just before their first user in the block (before the
// annotateHandle calls that user reads, which DXC writes right at the use); one no user in the
// block reads goes last. Everything else (loads, stores, barriers, wave operations, system
// values, handles, annotations) keeps its order.
void Module::sink_to_uses() {
  const auto live = [&](const Inst& in) {
    return in.op != Op::Read && in.op != Op::Write && (in.result == kNone || resolve(in.result) == in.result);
  };
  const auto callee = [&](const Inst& in) -> const FunctionInfo& { return functions_[values_[in.ops[0]].bits]; };
  // Math calls (dx.op.unary, binary, tertiary, ...). They keep their order, as the console code
  // has them: moved to their uses like operators, they won 5 programs and lost 6 (the operand
  // order DXC's reassociation leaves does not say which operand it computed first: 1104715c's
  // 10 / w - 1; bdd3f447's weights, a vector DXC made whole that the code reads as scalars).
  // A vector operation's calls go together (a group, below) where the last of them is.
  const auto math_call = [&](const Inst& in) {
    if (in.op != Op::Call || in.result == kNone) return false;
    const std::string& n = callee(in).name;
    return n.starts_with("dx.op.unary.") || n.starts_with("dx.op.unaryBits.") || n.starts_with("dx.op.binary.") ||
           n.starts_with("dx.op.tertiary.") || n.starts_with("dx.op.quaternary.") || n.starts_with("dx.op.dot") ||
           n.starts_with("dx.op.isSpecialFloat.") || n == "dx.op.legacyF32ToF16" || n == "dx.op.legacyF16ToF32";
  };
  const auto movable = [&](const Inst& in) {
    switch (in.op) {
      case Op::Bin:
      case Op::Cast:
      case Op::Cmp:
      case Op::Select:
      case Op::Insert:
      case Op::Extract: return in.result != kNone;
      case Op::Call: {
        const std::string& n = callee(in).name;
        return n.starts_with("dx.op.cbufferLoadLegacy.") || n.starts_with("dx.op.rawBufferLoad.") || n.starts_with("dx.op.bufferLoad.") ||
               n.starts_with("dx.op.textureLoad.") || n.starts_with("dx.op.sampleLevel.") || n.starts_with("dx.op.textureGather.") ||
               n == "dx.op.getDimensions";
      }
      default: return false;
    }
  };
  // getDimensions reads the descriptor, not memory: it goes to its use past writes (the lift
  // makes it where the back end decoded the descriptor, often above them; 2a082263).
  const auto is_dims = [&](const Inst& in) { return in.op == Op::Call && callee(in).name == "dx.op.getDimensions"; };
  // An and / or of conditions.
  const auto logic_node = [&](const Inst& in) {
    if (in.op != Op::Bin || in.result == kNone || values_[in.result].type != i1_) return false;
    const Bin b = static_cast<Bin>(in.code);
    return b == Bin::And || b == Bin::Or;
  };
  constexpr uint32_t kNode = UINT32_MAX;
  // What a read may not move past: a call that writes or synchronizes, an atomic, a store.
  const auto writes = [&](const Inst& in) {
    switch (in.op) {
      case Op::Store:
      case Op::AtomicRmw:
      case Op::CmpXchg: return true;
      case Op::Call: {
        // A stage's output is not memory: a read may come after it (DXC loads a cbuffer row at
        // its first use, after outputs stored before it: 16f436d3).
        if (callee(in).name.starts_with("dx.op.storeOutput.")) return false;
        if (stage_ == Stage::Mesh && callee(in).name.starts_with("dx.op.storeVertexOutput.")) return false;
        const Attr a = callee(in).attr;
        return a != Attr::ReadNone && a != Attr::ReadOnly;
      }
      default: return false;
    }
  };
  const auto is_read = [&](const Inst& in) { return in.op == Op::Call && callee(in).attr == Attr::ReadOnly; };
  const auto is_annotation = [&](const Inst& in) { return in.op == Op::Call && callee(in).name == "dx.op.annotateHandle"; };
  // The annotateHandle a resource read takes its handle from (kNone if none): ops[2].
  const auto annotation_of = [&](const Inst& in) -> uint32_t {
    if (in.op != Op::Call || in.ops.size() < 3) return kNone;
    const Value h = resolve(in.ops[2]);
    if (values_[h].kind != ValueKind::Inst) return kNone;
    const uint32_t a = static_cast<uint32_t>(values_[h].bits);
    return is_annotation(insts_[a]) ? a : kNone;
  };
  // A read of an SRV (a texture or buffer the dispatch cannot write): DXC may have written it
  // after a store to a UAV, which the console compiler moved it above.
  const auto srv_read = [&](const Inst& in) {
    const std::string& n = callee(in).name;
    if (n.starts_with("dx.op.cbufferLoadLegacy.")) return false;
    const uint32_t a = annotation_of(in);
    if (a == kNone) return false;
    const Value props = resolve(insts_[a].ops[3]);
    if (values_[props].kind != ValueKind::Aggregate) return false;
    uint64_t p0 = 0;
    return constant_int(aggregate_elements(props)[0], p0) && (p0 & kPropsUav) == 0;
  };
  // How many instructions use each value (an annotation used by one read moves with it).
  std::unordered_map<Value, uint32_t> uses;
  for (const Block b : order_) {
    for (const uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (!live(in)) continue;
      const size_t n = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : in.ops.size();
      for (size_t k = in.op == Op::Call ? 1 : 0; k < n; ++k) ++uses[resolve(in.ops[k])];
    }
  }
  const auto reads = [&](const Inst& user, Value v) {
    const size_t n = user.op == Op::Extract ? 1 : user.op == Op::Insert ? 2 : user.ops.size();
    for (size_t k = user.op == Op::Call ? 1 : 0; k < n; ++k) {
      if (resolve(user.ops[k]) == v) return true;
    }
    return false;
  };
  for (Block b : order_) {
    std::vector<uint32_t>& list = blocks_[b].insts;
    if (list.size() < 3) continue;
    // A vertex program's outputs: DXC stores them at the return (the entry's returned struct),
    // after all the code, in their order (lab a1 on c82ac5b6).
    if (stage_ == Stage::Vertex && insts_[list.back()].op == Op::Ret) {
      std::vector<uint32_t> rest, outs;
      for (size_t i = 0; i + 1 < list.size(); ++i) {
        const Inst& in = insts_[list[i]];
        const bool out = in.op == Op::Call && callee(in).name.starts_with("dx.op.storeOutput.");
        (out ? outs : rest).push_back(list[i]);
      }
      rest.insert(rest.end(), outs.begin(), outs.end());
      rest.push_back(list.back());
      list = std::move(rest);
    }
    // A mesh program's vertex outputs: each block's go to its end, in their order. With signature
    // packing (fp16_pack2) the console compiler joins the two halves of a packed dword at the
    // first of their stores, so the second half's value must be made before it: stored as the
    // lift reads them (each where its export was), 4,328 of 8,765 mesh programs stopped the
    // console compiler ("Instruction does not dominate all uses", F16toF32 into <2 x half>).
    if (stage_ == Stage::Mesh) {
      std::vector<uint32_t> rest, outs;
      for (size_t i = 0; i + 1 < list.size(); ++i) {
        const Inst& in = insts_[list[i]];
        const bool out = in.op == Op::Call && callee(in).name.starts_with("dx.op.storeVertexOutput.");
        (out ? outs : rest).push_back(list[i]);
      }
      if (!outs.empty()) {
        rest.insert(rest.end(), outs.begin(), outs.end());
        rest.push_back(list.back());
        list = std::move(rest);
      }
    }
    // Units: each live instruction but the terminator leads one, except an extract of a value
    // made in this block, which joins its maker's.
    std::vector<uint32_t> dead;
    std::unordered_map<uint32_t, std::vector<uint32_t>> parts;  // leader -> its extracts
    std::unordered_map<uint32_t, uint32_t> annotation;           // a read -> the annotation it alone uses
    std::vector<uint32_t> leaders;
    std::unordered_set<uint32_t> here, carried;
    for (size_t i = 0; i + 1 < list.size(); ++i) {
      if (live(insts_[list[i]])) here.insert(list[i]);
    }
    // The texture's annotation goes right before its read (DXC writes them together).
    for (size_t i = 0; i + 1 < list.size(); ++i) {
      const Inst& in = insts_[list[i]];
      if (!live(in) || !movable(in) || in.op != Op::Call) continue;
      const uint32_t a = annotation_of(in);
      if (a != kNone && here.count(a) && uses[insts_[a].result] == 1) {
        annotation[list[i]] = a;
        carried.insert(a);
      }
    }
    for (size_t i = 0; i + 1 < list.size(); ++i) {
      const uint32_t ii = list[i];
      const Inst& in = insts_[ii];
      if (!live(in)) {
        dead.push_back(ii);
        continue;
      }
      if (carried.count(ii)) continue;
      if (in.op == Op::Extract) {
        const Value agg = resolve(in.ops[0]);
        if (values_[agg].kind == ValueKind::Inst && here.count(static_cast<uint32_t>(values_[agg].bits))) {
          parts[static_cast<uint32_t>(values_[agg].bits)].push_back(ii);
          continue;
        }
      }
      leaders.push_back(ii);
    }
    const auto index_of = [&](uint32_t ii) {
      const Inst& in = insts_[ii];
      return in.ops.size() > 1 ? in.ops[1] : 0u;  // an extract's indices are numbers
    };
    for (auto& [leader, list_of] : parts) {
      std::stable_sort(list_of.begin(), list_of.end(), [&](uint32_t a, uint32_t c) { return index_of(a) < index_of(c); });
    }
    // Vector operations: DXC scalarizes one into its components' instructions, one after another
    // in component order, operation by operation (a5096b26: uitofp x, y, z, then fmul x, y, z,
    // ...). Groups of like instructions, a lane each, move as one unit. Seeds: a store's values
    // (component order); the two operands, each used once, of an instruction (a reduction such
    // as min(v.x, v.y)). Grown through operands where the lanes' operands are like instructions
    // (the same value in every lane is a scalar the operation shares; a vector may be used again
    // elsewhere, 1104715c). A group not seeded by a store
    // needs evidence that it was one operation: an operand shared by the lanes (an equal
    // constant too), or the parts of one vector (extracts of one value) - else it may be scalar
    // code, which DXC writes operand by operand (x * y + z * w).
    std::unordered_map<uint32_t, uint32_t> group_of;  // instruction -> group
    std::vector<std::vector<uint32_t>> groups;
    const auto lane_math = [&](const Inst& in) {
      if (in.result == kNone) return false;
      if (in.op == Op::Bin) return !logic_node(in);
      return in.op == Op::Cast || in.op == Op::Select || math_call(in);
    };
    const auto lane_of = [&](uint32_t op) -> uint32_t {
      const Value v = resolve(op);
      if (values_[v].kind != ValueKind::Inst) return kNone;
      const uint32_t d = static_cast<uint32_t>(values_[v].bits);
      return here.count(d) && lane_math(insts_[d]) && !group_of.count(d) ? d : kNone;
    };
    const auto like = [&](uint32_t a, uint32_t c) {
      const Inst& x = insts_[a];
      const Inst& y = insts_[c];
      if (x.op != y.op || x.code != y.code || x.aux != y.aux || x.type != y.type || x.ops.size() != y.ops.size()) return false;
      if (values_[x.result].type != values_[y.result].type) return false;
      return x.op != Op::Call || (x.ops[0] == y.ops[0] && resolve(x.ops[1]) == resolve(y.ops[1]));
    };
    const auto first_operand = [&](const Inst& in) -> size_t { return in.op == Op::Call ? 2 : 0; };  // past a dx op's opcode
    const auto evidence = [&](const std::vector<uint32_t>& lanes) {
      const Inst& f = insts_[lanes[0]];
      for (size_t k = first_operand(f); k < f.ops.size(); ++k) {
        bool same = true, parts_of_one = true;
        Value agg = kNone;
        for (const uint32_t l : lanes) {
          const Value v = resolve(insts_[l].ops[k]);
          same = same && v == resolve(f.ops[k]);
          const Inst* d = values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
          if (!d || d->op != Op::Extract) {
            parts_of_one = false;
          } else {
            if (agg == kNone) agg = resolve(d->ops[0]);
            parts_of_one = parts_of_one && resolve(d->ops[0]) == agg;
          }
        }
        if (same || parts_of_one) return true;
      }
      return false;
    };
    const auto try_group = [&](const std::vector<uint32_t>& lanes, bool need_evidence) {
      if (lanes.size() < 2) return;
      for (size_t a = 0; a < lanes.size(); ++a) {
        if (lanes[a] == kNone || !like(lanes[0], lanes[a])) return;
        for (size_t c = 0; c < a; ++c) {
          if (lanes[a] == lanes[c]) return;
        }
      }
      // Lanes that read each other are not one operation's (a group is laid out in lane order:
      // e06b8767's [x * k, y * k, k] put k after its users).
      for (const uint32_t a : lanes) {
        for (const Value op : insts_[a].ops) {
          const Value v = resolve(op);
          for (const uint32_t c : lanes) {
            if (c != a && insts_[c].result == v) return;
          }
        }
      }
      if (need_evidence && !evidence(lanes)) return;
      const uint32_t g = static_cast<uint32_t>(groups.size());
      for (const uint32_t l : lanes) group_of[l] = g;
      groups.push_back(lanes);
    };
    std::set<std::pair<uint64_t, uint64_t>> stored_outputs;  // the output elements (id, row) grouped
    for (size_t i = list.size() - 1; i-- > 0;) {
      const Inst& in = insts_[list[i]];
      if (!live(in)) continue;
      size_t fv = 0, ev = 0;
      if (in.op == Op::Call) {
        const std::string& n = callee(in).name;
        if (n.starts_with("dx.op.rawBufferStore.") || n.starts_with("dx.op.bufferStore.")) fv = 5, ev = 9;
        else if (n.starts_with("dx.op.textureStore.")) fv = 6, ev = 10;
        else if (stage_ == Stage::Vertex && n.starts_with("dx.op.storeOutput.") && in.ops.size() == 6) {
          // A vertex program's output vector: a storeOutput per component, the element's last
          // seeds the group of the element's values in component order (054982396142). Vertex
          // only: in pixel programs the group can go above a value its members share
          // (02e03d34: `%33` after its users; the open dominance bug).
          const Value id = resolve(in.ops[2]), row = resolve(in.ops[3]);
          if (!stored_outputs.insert({values_[id].bits, values_[row].bits}).second) continue;
          std::vector<std::pair<uint64_t, uint32_t>> cols;
          for (const uint32_t j : list) {
            const Inst& o = insts_[j];
            if (o.op != Op::Call || o.ops.size() != 6 || !callee(o).name.starts_with("dx.op.storeOutput.")) continue;
            if (resolve(o.ops[2]) != id || resolve(o.ops[3]) != row) continue;
            cols.push_back({values_[resolve(o.ops[4])].bits, j});
          }
          std::stable_sort(cols.begin(), cols.end());
          std::vector<uint32_t> lanes;
          for (const auto& [col, j] : cols) {
            const Value v = resolve(insts_[j].ops[5]);
            if (values_[v].kind != ValueKind::Inst) continue;
            const uint32_t d = lane_of(insts_[j].ops[5]);
            if (d == kNone) {
              lanes.clear();
              break;
            }
            if (std::find(lanes.begin(), lanes.end(), d) == lanes.end()) lanes.push_back(d);
          }
          try_group(lanes, false);
          continue;
        }
      }
      if (ev) {
        std::vector<uint32_t> lanes;
        for (size_t k = fv; k < ev && k < in.ops.size(); ++k) {
          const Value v = resolve(in.ops[k]);
          if (values_[v].kind != ValueKind::Inst) continue;  // a constant component
          const uint32_t d = lane_of(in.ops[k]);
          if (d == kNone) {
            lanes.clear();
            break;
          }
          if (std::find(lanes.begin(), lanes.end(), d) == lanes.end()) lanes.push_back(d);
        }
        try_group(lanes, false);
      } else if (logic_node(in)) {
        // A vector compare reduced (`all(uint2(v) > id)`): DXC makes each operand vector whole
        // before the compares (aab6ef71: both fptoui, then both icmp). The tree's leaves, like
        // compares in operand order, seed a group per operand.
        std::vector<uint32_t> leaves;
        bool ok = true;
        // Inner trees first, then the leaves (`and z, (and x, y)` is x, y, z after reassociation).
        const auto collect = [&](auto& self, const Inst& node) -> void {
          uint32_t d[2];
          for (size_t k = 0; k < 2; ++k) {
            const Value v = resolve(node.ops[k]);
            d[k] = values_[v].kind == ValueKind::Inst ? static_cast<uint32_t>(values_[v].bits) : kNone;
            if (d[k] == kNone || !here.count(d[k]) || uses[v] != 1) ok = false;
          }
          if (!ok) return;
          for (size_t k = 0; k < 2 && ok; ++k) {
            if (logic_node(insts_[d[k]]) && insts_[d[k]].code == node.code) self(self, insts_[d[k]]);
          }
          for (size_t k = 0; k < 2 && ok; ++k) {
            if (logic_node(insts_[d[k]]) && insts_[d[k]].code == node.code) continue;
            if (insts_[d[k]].op == Op::Cmp) leaves.push_back(d[k]);
            else ok = false;
          }
        };
        collect(collect, in);
        for (size_t l = 1; ok && l < leaves.size(); ++l) {
          const Inst& x = insts_[leaves[0]];
          const Inst& y = insts_[leaves[l]];
          ok = x.code == y.code && x.ops.size() == y.ops.size() && type_of(resolve(x.ops[0])) == type_of(resolve(y.ops[0]));
        }
        if (ok && leaves.size() >= 2) {
          for (size_t k = 0; k < insts_[leaves[0]].ops.size(); ++k) {
            std::vector<uint32_t> lanes;
            for (const uint32_t l : leaves) lanes.push_back(lane_of(insts_[l].ops[k]));
            try_group(lanes, true);
          }
        }
      } else if (lane_math(in) && in.op != Op::Cast && in.ops.size() == first_operand(in) + 2) {
        const size_t f = first_operand(in);
        const uint32_t a = lane_of(in.ops[f]), c = lane_of(in.ops[f + 1]);
        if (a != kNone && c != kNone && uses[insts_[a].result] == 1 && uses[insts_[c].result] == 1) try_group({a, c}, true);
      }
    }
    for (size_t gi = 0; gi < groups.size(); ++gi) {
      const std::vector<uint32_t> lanes = groups[gi];
      const Inst& f = insts_[lanes[0]];
      for (size_t k = first_operand(f); k < f.ops.size(); ++k) {
        bool same = true;
        for (const uint32_t l : lanes) same = same && resolve(insts_[l].ops[k]) == resolve(f.ops[k]);
        if (same) continue;
        std::vector<uint32_t> next;
        for (const uint32_t l : lanes) {
          const uint32_t d = lane_of(insts_[l].ops[k]);
          if (d == kNone) {
            next.clear();
            break;
          }
          next.push_back(d);
        }
        // Lanes with unlike constants at one operand (`id & -2`, `(id << 1) & 2`) are scalar parts
        // of a vector built from them, each written in turn (lab a1 / a3 on c82ac5b6).
        bool unlike_constants = false;
        if (next.size() == lanes.size() && stage_ == Stage::Vertex) {
          const Inst& g = insts_[next[0]];
          for (size_t j = first_operand(g); j < g.ops.size() && !unlike_constants; ++j) {
            bool all_constant = true, differ = false;
            for (const uint32_t l : next) {
              if (j >= insts_[l].ops.size()) {
                all_constant = false;  // not like lanes (try_group refuses them)
                break;
              }
              const Value v = resolve(insts_[l].ops[j]);
              all_constant = all_constant && (values_[v].kind == ValueKind::Int || values_[v].kind == ValueKind::Float);
              differ = differ || v != resolve(g.ops[j]);
            }
            unlike_constants = all_constant && differ;
          }
        }
        if (next.size() == lanes.size() && !unlike_constants) try_group(next, false);
      }
    }
    std::vector<uint32_t> placed;  // the block from the current point on, in order
    placed.reserve(list.size());
    placed.push_back(list.back());  // the terminator
    // The user each moved instruction went before. The operand of `user` that `i` was moved for
    // (`i` itself, or what it is an operand of, transitively); kNone if none.
    std::unordered_map<uint32_t, uint32_t> moved_for;
    const auto sibling = [&](uint32_t i, uint32_t user) -> uint32_t {
      for (auto it = moved_for.find(i); it != moved_for.end(); it = moved_for.find(it->second)) {
        if (it->second == user) return it->first;
      }
      return kNone;
    };
    // Where an operand's chain goes among its siblings: by operand position, except that a
    // store's values come before its address (DXC evaluates the value first).
    const auto rank = [&](uint32_t user, const std::vector<uint32_t>& unit) -> uint32_t {
      const Inst& u = insts_[user];
      size_t first_value = 0, end_value = 0;
      if (u.op == Op::Call) {
        const std::string& n = callee(u).name;
        if (n.starts_with("dx.op.rawBufferStore.") || n.starts_with("dx.op.bufferStore.")) first_value = 5, end_value = 9;
        else if (n.starts_with("dx.op.textureStore.")) first_value = 6, end_value = 10;
      }
      for (size_t k = 0; k < u.ops.size(); ++k) {
        for (const uint32_t m : unit) {
          if (insts_[m].result != kNone && resolve(u.ops[k]) == insts_[m].result) {
            return static_cast<uint32_t>(k >= first_value && k < end_value ? k : 1000 + k);
          }
        }
      }
      return 100000;
    };
    std::unordered_map<uint32_t, uint32_t> rank_of;  // a moved unit's leader -> its rank at its user
    std::unordered_map<uint32_t, uint32_t> leader_of;
    // Conditions made of and / or in this block, by their root: each leaf's place in the order
    // DXC has them, kNode for the and / or (inner trees, used once, belong to the root's).
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> trees;
    const auto inst_here = [&](uint32_t op) -> uint32_t {
      const Value v = resolve(op);
      if (values_[v].kind != ValueKind::Inst) return kNone;
      const uint32_t d = static_cast<uint32_t>(values_[v].bits);
      return here.count(d) ? d : kNone;
    };
    const auto inner = [&](uint32_t d) { return d != kNone && logic_node(insts_[d]) && uses[insts_[d].result] == 1; };
    const auto flatten = [&](auto& self, uint32_t node, std::unordered_map<uint32_t, uint32_t>& flat, uint32_t& next) -> void {
      flat[node] = kNode;
      const Inst& in = insts_[node];
      for (size_t k = 0; k < 2; ++k) {
        if (const uint32_t d = inst_here(in.ops[k]); inner(d)) self(self, d, flat, next);
      }
      for (size_t k = 0; k < 2; ++k) {
        if (const uint32_t d = inst_here(in.ops[k]); d != kNone && !inner(d) && !flat.count(d)) flat[d] = next++;
      }
    };
    // Values no user in the block reads, and what was moved for them: they keep their order at
    // the block's end (b196735f: two loop-invariant products before the loops, x's first).
    std::unordered_set<uint32_t> tail;
    // The units: a group's lanes together (component order), else a leader each. Placed users
    // first (each after every unit of this block that reads it), the latest ready one first, the
    // unmovable ones in their order. Without groups that is the block's order backwards; with
    // them a lane's users and the other lanes' operands, which may lie between the lanes, go
    // first. Lanes that read each other (a cycle) leave the block without groups.
    std::vector<std::vector<uint32_t>> units;
    std::vector<uint32_t> unit_leader;
    std::vector<size_t> unit_at;  // its latest leader's place in `leaders`
    std::vector<uint32_t> order;  // units in the order they are placed
    std::unordered_map<uint32_t, uint32_t> member_unit, member_lane;
    std::vector<bool> is_group;
    for (const bool with_groups : {true, false}) {
      if (!with_groups && order.size() == units.size()) break;
      units.clear();
      unit_leader.clear();
      unit_at.clear();
      order.clear();
      std::unordered_map<uint32_t, uint32_t> group_unit;
      for (size_t i = 0; i < leaders.size(); ++i) {
        const uint32_t ii = leaders[i];
        const auto g = with_groups ? group_of.find(ii) : group_of.end();
        if (g != group_of.end()) {
          const auto [it, fresh] = group_unit.try_emplace(g->second, static_cast<uint32_t>(units.size()));
          if (fresh) {
            units.emplace_back();
            unit_leader.push_back(ii);
            unit_at.push_back(i);
          }
          unit_at[it->second] = i;
          continue;
        }
        units.emplace_back();
        unit_leader.push_back(ii);
        unit_at.push_back(i);
      }
      member_unit.clear();
      member_lane.clear();
      is_group.assign(units.size(), false);
      const auto add_lane = [&](uint32_t u, uint32_t l, uint32_t lane) {
        std::vector<uint32_t>& unit = units[u];
        const size_t from = unit.size();
        if (const auto it = annotation.find(l); it != annotation.end()) unit.push_back(it->second);
        unit.push_back(l);
        if (const auto it = parts.find(l); it != parts.end()) unit.insert(unit.end(), it->second.begin(), it->second.end());
        for (size_t k = from; k < unit.size(); ++k) {
          member_unit[unit[k]] = u;
          member_lane[unit[k]] = lane;
        }
      };
      for (size_t u = 0; u < units.size(); ++u) {
        const auto g = with_groups ? group_of.find(unit_leader[u]) : group_of.end();
        if (g != group_of.end()) {
          is_group[u] = true;
          uint32_t lane = 0;
          for (const uint32_t l : groups[g->second]) add_lane(static_cast<uint32_t>(u), l, lane++);
        } else {
          add_lane(static_cast<uint32_t>(u), unit_leader[u], 0);
        }
      }
      std::unordered_map<Value, uint32_t> made_by;  // a member's result -> its unit
      for (size_t u = 0; u < units.size(); ++u) {
        for (const uint32_t m : units[u]) {
          if (insts_[m].result != kNone) made_by[insts_[m].result] = static_cast<uint32_t>(u);
        }
      }
      std::vector<std::vector<uint32_t>> reads_from(units.size());  // the units a unit reads (and the unmovable one before it)
      std::vector<uint32_t> waiting(units.size(), 0);                // users (and the next unmovable unit) not placed yet
      uint32_t last_fixed = kNone;
      for (size_t u = 0; u < units.size(); ++u) {
        std::unordered_set<uint32_t> from;
        for (const uint32_t m : units[u]) {
          const Inst& in = insts_[m];
          const size_t n = in.op == Op::Extract ? 1 : in.op == Op::Insert ? 2 : in.ops.size();
          for (size_t k = in.op == Op::Call ? 1 : 0; k < n; ++k) {
            const auto it = made_by.find(resolve(in.ops[k]));
            if (it != made_by.end() && it->second != u) from.insert(it->second);
          }
        }
        if (!movable(insts_[unit_leader[u]])) {
          if (last_fixed != kNone) from.insert(last_fixed);
          last_fixed = static_cast<uint32_t>(u);
        }
        for (const uint32_t f : from) {
          reads_from[u].push_back(f);
          ++waiting[f];
        }
      }
      std::vector<uint32_t> ready;  // a heap by place
      const auto later = [&](uint32_t a, uint32_t c) { return unit_at[a] < unit_at[c]; };
      for (size_t u = 0; u < units.size(); ++u) {
        if (waiting[u] == 0) ready.push_back(static_cast<uint32_t>(u));
      }
      std::make_heap(ready.begin(), ready.end(), later);
      while (!ready.empty()) {
        std::pop_heap(ready.begin(), ready.end(), later);
        const uint32_t u = ready.back();
        ready.pop_back();
        order.push_back(u);
        for (const uint32_t f : reads_from[u]) {
          if (--waiting[f] == 0) {
            ready.push_back(f);
            std::push_heap(ready.begin(), ready.end(), later);
          }
        }
      }
    }
    for (const uint32_t un : order) {
      const uint32_t ii = unit_leader[un];
      const std::vector<uint32_t>& unit = units[un];
      if (!movable(insts_[ii])) {
        placed.insert(placed.begin(), unit.begin(), unit.end());
        continue;
      }
      size_t at = placed.size() - 1;  // no user here: last, before the terminator
      bool found = false;
      for (size_t k = 0; k + 1 < placed.size() && at == placed.size() - 1; ++k) {
        for (const uint32_t u : unit) {
          if (insts_[u].result != kNone && reads(insts_[placed[k]], insts_[u].result)) {
            at = k;
            found = true;
            break;
          }
        }
        // A read stops at the first write after it (an SRV's read only where it is used).
        if (at == placed.size() - 1 && is_read(insts_[ii]) && !srv_read(insts_[ii]) && !is_dims(insts_[ii]) && writes(insts_[placed[k]])) {
          at = k;
          found = true;
        }
      }
      const bool in_tail = !found || tail.count(placed[at]) != 0;
      if (!found) {
        for (size_t k = 0; k + 1 < placed.size(); ++k) {
          if (tail.count(placed[k])) {
            at = k;
            break;
          }
        }
      }
      // A group's operands go before its first lane (DXC makes the operand vectors first), by
      // operand, then lane (a vector built of unlike parts: uint2(p & 0xffff, p >> 16)).
      const auto user_unit = found ? member_unit.find(placed[at]) : member_unit.end();
      const bool to_group = user_unit != member_unit.end() && is_group[user_unit->second];
      if (to_group) {
        while (at > 0 && member_unit.count(placed[at - 1]) && member_unit[placed[at - 1]] == user_unit->second) --at;
      }
      // A mesh program's 16-bit output, the second half of a packed dword: made before the first
      // half's store, where the console compiler joins the two (the Mesh order above).
      if (found && stage_ == Stage::Mesh && at > 0) {
        const Inst& s2 = insts_[placed[at]];
        const Inst& s1 = insts_[placed[at - 1]];
        uint64_t c2 = 0, c1 = 0;
        const auto half_store = [&](const Inst& s) {
          return s.op == Op::Call && s.ops.size() == 7 &&
                 (callee(s).name == "dx.op.storeVertexOutput.f16" || callee(s).name == "dx.op.storePrimitiveOutput.f16");
        };
        if (half_store(s2) && half_store(s1) && s1.ops[0] == s2.ops[0] && resolve(s1.ops[2]) == resolve(s2.ops[2]) &&
            resolve(s1.ops[3]) == resolve(s2.ops[3]) && resolve(s1.ops[6]) == resolve(s2.ops[6]) && constant_int(s2.ops[4], c2) &&
            constant_int(s1.ops[4], c1) && (c2 & 1) && c1 + 1 == c2)
          --at;
      }
      // Before the annotateHandle calls written right at that use, and before the chains of the
      // operands already moved there that rank after this one.
      const uint32_t user = placed[at];
      uint32_t mine = rank(user, unit) * 64;
      if (to_group) {
        mine = UINT32_MAX;
        for (const uint32_t m : units[user_unit->second]) {
          const uint32_t r = rank(m, unit);
          if (r != 100000) mine = std::min(mine, r * 64 + member_lane[m]);
        }
        if (mine == UINT32_MAX) mine = 100000 * 64;
      }
      // A condition made of and / or (a tree): its leaves (compares) first, inner trees' before
      // outer ones', each tree's in operand order; then its and / or, inner first. DXC's order
      // for `all(id < d)`, a vector compare scalarized: x, y, z, then `and z, (and x, y)` after
      // reassociation (2a082263); `and x, y` is x, y (0e96362d).
      if (logic_node(insts_[user])) {
        uint32_t root = user;
        for (auto it = moved_for.find(root); it != moved_for.end() && logic_node(insts_[it->second]); it = moved_for.find(it->second)) {
          root = it->second;
        }
        auto& flat = trees[root];
        if (flat.empty()) {
          uint32_t next = 0;
          flatten(flatten, root, flat, next);
        }
        const auto mine_at = flat.find(ii);
        if (mine_at != flat.end()) {
          std::unordered_set<uint32_t> above{user};
          for (auto it = moved_for.find(user); it != moved_for.end() && above.insert(it->second).second; it = moved_for.find(it->second)) {}
          const bool leaf = mine_at->second != kNode;
          while (at > 0) {
            const uint32_t prev = placed[at - 1];
            const auto p = flat.find(prev);
            if (p == flat.end()) break;
            const bool before = p->second == kNode ? above.count(prev) == 0 : leaf && p->second > mine_at->second;
            if (!before) break;
            --at;
          }
        }
      }
      while (at > 0) {
        const uint32_t prev = placed[at - 1];
        if (is_annotation(insts_[prev]) && reads(insts_[user], insts_[prev].result)) {
          --at;
          continue;
        }
        const uint32_t s = sibling(prev, user);
        if (s == kNone || rank_of[leader_of[s]] <= mine) break;
        --at;
      }
      for (const uint32_t u : unit) {
        moved_for[u] = found ? user : placed.back();
        leader_of[u] = ii;
        if (in_tail) tail.insert(u);
      }
      rank_of[ii] = mine;
      placed.insert(placed.begin() + static_cast<std::ptrdiff_t>(at), unit.begin(), unit.end());
    }
    // Dead instructions are not written; they go first, in any order.
    dead.insert(dead.end(), placed.begin(), placed.end());
    list = std::move(dead);
    // A group shared address is made where it is used (DXC makes the element's pointer at the
    // access, after the value an atomic adds: db814317), its index where the lift had it.
    // Evaluation sample: 7 gained, none lost or further (found by scripts\orders.py).
    {
      for (size_t i = 0; i < list.size(); ++i) {
        const Inst& g = insts_[list[i]];
        if (g.op != Op::Gep || !live(g)) continue;
        size_t j = i + 1;
        while (j < list.size() && !(live(insts_[list[j]]) && reads(insts_[list[j]], g.result))) ++j;
        if (j >= list.size() || j == i + 1) continue;
        const uint32_t moved = list[i];
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(j - 1), moved);
        --i;
      }
    }
  }
}

// The console hands a mesh (or compute) wave its lanes as the wave's index in the group (s3 bits
// 24-27) and v_mbcnt's lane: the code puts the thread's index together as wave * 64 + lane, and
// the lift writes that from SV_GroupIndex taken apart: ((i >> 6) & 15) << 6 + (i & 63) (000c62f8).
// That is i itself (a group has at most 1,024 threads, i < 1024), and DXC's program uses i: the
// back end then compares lanes with v0 itself (`v_cmpx_gt_u32 n, v0`), where the put-together
// form made it mask v0 with 0x3ff first (7,376 mesh programs, the game's two v_cmpx). A value is
// tracked as a field of i, (i >> lo) & (2^w - 1) placed at bit sh; shifts, masks with 2^k - 1 and
// add / or of fields that do not overlap keep it one. A field of all of i's 10 bits in place is i.
void Module::fold_thread_fields() {
  forward_.resize(values_.size(), kNone);
  struct Field {
    Value of = kNone;
    int lo = 0, w = 0, sh = 0;
  };
  std::unordered_map<Value, Field> fields;
  const auto field = [&](Value v, Field& f) {
    const auto it = fields.find(resolve(v));
    if (it == fields.end()) return false;
    f = it->second;
    return true;
  };
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.result == kNone || resolve(in.result) != in.result || values_[in.result].type != i32_) continue;
      if (in.op == Op::Call) {
        if (functions_[values_[in.ops[0]].bits].name == "dx.op.flattenedThreadIdInGroup.i32") fields[in.result] = {in.result, 0, 10, 0};
        continue;
      }
      if (in.op != Op::Bin) continue;
      const Bin op = static_cast<Bin>(in.code);
      uint64_t c = 0;
      Field f, g;
      bool made = false;
      if ((op == Bin::LShr || op == Bin::Shl || op == Bin::And) && field(in.ops[0], f) && constant_int(in.ops[1], c)) {
        made = true;
        if (op == Bin::LShr) {
          if (c >= 32) {
            made = false;
          } else if (f.sh >= static_cast<int>(c)) {
            f.sh -= static_cast<int>(c);
          } else {
            const int cut = static_cast<int>(c) - f.sh;
            f.lo += cut;
            f.w -= cut;
            f.sh = 0;
          }
        } else if (op == Bin::Shl) {
          if (c >= 32) made = false;
          f.sh += static_cast<int>(c);
          f.w = std::min(f.w, 32 - f.sh);
        } else {
          // A mask of the low k bits only.
          if (c == 0 || ((c + 1) & c) != 0 || c > 0xffffffffu) {
            made = false;
          } else {
            int k = 0;
            while (k < 32 && ((c >> k) & 1)) ++k;
            f.w = std::min(f.w, k - f.sh);
          }
        }
        made = made && f.w > 0;
      } else if ((op == Bin::Add || op == Bin::Or) && field(in.ops[0], f) && field(in.ops[1], g) && f.of == g.of &&
                 f.sh == f.lo && g.sh == g.lo) {
        // Two fields of i in place that meet: one field (an add of fields that do not overlap is an or).
        if (f.lo > g.lo) std::swap(f, g);
        if (f.lo + f.w == g.lo) {
          f.w += g.w;
          made = true;
        }
      }
      if (!made) continue;
      if (f.lo == 0 && f.sh == 0 && f.w >= 10) {
        forward_[in.result] = f.of;
        continue;
      }
      fields[in.result] = f;
    }
  }
}

void Module::optimize() {
  fold_thread_fields();
  forward_.resize(values_.size(), kNone);
  const auto def = [&](Value v) -> const Inst* {
    v = resolve(v);
    return values_[v].kind == ValueKind::Inst ? &insts_[values_[v].bits] : nullptr;
  };
  const auto fwd = [&](Value from, Value to) {
    forward_.resize(values_.size(), kNone);
    forward_[from] = to;
  };
  // A zext or sext of an i1: that i1, else kNone.
  const auto bool_widened = [&](Value v) -> Value {
    const Inst* d = def(v);
    if (!d || d->op != Op::Cast) return kNone;
    const Cast c = static_cast<Cast>(d->code);
    const Value x = resolve(d->ops[0]);
    return (c == Cast::ZExt || c == Cast::SExt) && values_[x].type == i1_ ? x : kNone;
  };
  const auto sext_bits = [](uint64_t k, uint32_t bits) {
    return bits >= 64 ? static_cast<int64_t>(k) : static_cast<int64_t>(k << (64 - bits)) >> (64 - bits);
  };
  // A register pair made 64 bits (the translator's am_u64: (zext hi << 32) | zext lo, either
  // order): lo (i32), the zext of lo and the shifted part's operand (hi's zext, or what it is).
  // DXC sees through taking such a pair apart again (uint(r), uint(r >> 32)); without it a giant
  // kept 20,000 64-bit shifts DXC has none of.
  const auto pair_parts = [&](Value v, Value& lo, Value& lo_ext, Value& hi_ext) {
    const Inst* o = def(v);
    if (!o || o->op != Op::Bin || static_cast<Bin>(o->code) != Bin::Or || values_[resolve(v)].type != i64_) return false;
    for (int s = 0; s < 2; ++s) {
      const Inst* sh = def(o->ops[s]);
      const Inst* z = def(o->ops[1 - s]);
      uint64_t k = 0;
      if (!sh || sh->op != Op::Bin || static_cast<Bin>(sh->code) != Bin::Shl || !constant_int(sh->ops[1], k) || k != 32) continue;
      if (!z || z->op != Op::Cast || static_cast<Cast>(z->code) != Cast::ZExt || values_[resolve(z->ops[0])].type != i32_) continue;
      lo = resolve(z->ops[0]);
      lo_ext = resolve(o->ops[1 - s]);
      hi_ext = resolve(sh->ops[0]);
      return true;
    }
    return false;
  };
  // Folding; then common subexpressions and what branches say (which leaves constants for
  // folding again); then branches on constants become jumps and the CFG is simplified.
  for (int pass = 0; pass < 3; ++pass) {
  if (pass == 1) {
    if (dxc_layout_) hoist_heap_handles();
    cse();
  }
  if (pass == 2) {
    fold_constant_branches();
    simplify_cfg();
    remove_empty_blocks();
    simplify_cfg();
  }
  for (int round = 0; round < 16; ++round) {
    bool changed = false;
    for (Block b : order_) {
      for (uint32_t pi : blocks_[b].phis) {
        const Inst& p = insts_[pi];
        if (resolve(p.result) != p.result) continue;
        Value same = kNone;
        bool trivial = true;
        for (size_t k = 0; k < p.ops.size(); k += 2) {
          const Value o = resolve(p.ops[k]);
          if (o == p.result || o == same) continue;
          if (same != kNone) {
            trivial = false;
            break;
          }
          same = o;
        }
        if (trivial && same != kNone) {
          fwd(p.result, same);
          changed = true;
        }
      }
      for (uint32_t ii : blocks_[b].insts) {
        const Inst& in = insts_[ii];
        if (in.result == kNone || in.op == Op::Read || in.op == Op::Write || resolve(in.result) != in.result) continue;
        const Value r = in.result;
        const Type t = values_[r].type;
        Value to = kNone;
        uint64_t ka = 0, kb = 0;
        switch (in.op) {
          case Op::Cast: {
            const Cast c = static_cast<Cast>(in.code);
            const Value x = resolve(in.ops[0]);
            const Type ft = values_[x].type;
            if (is_int(t) && is_int(ft) && constant_int(x, ka)) {
              if (c == Cast::ZExt || c == Cast::Trunc) to = const_int(t, ka);
              else if (c == Cast::SExt) to = const_int(t, static_cast<uint64_t>(sext_bits(ka, types_[ft].n)));
            } else if (c == Cast::Trunc || c == Cast::Bitcast) {
              const Inst* d = def(x);
              Value lo = kNone, lo_ext = kNone, hi_ext = kNone;
              if (d && d->op == Op::Cast) {
                const Cast dc = static_cast<Cast>(d->code);
                const Value inner = resolve(d->ops[0]);
                const bool undoes = c == Cast::Trunc ? (dc == Cast::ZExt || dc == Cast::SExt) : dc == Cast::Bitcast;
                if (undoes && values_[inner].type == t) to = inner;
              } else if (c == Cast::Trunc && t == i32_ && pair_parts(x, lo, lo_ext, hi_ext)) {
                to = lo;  // uint(am_u64(lo, hi))
              }
            }
            break;
          }
          case Op::Cmp: {
            const Pred p = static_cast<Pred>(in.code);
            const Value a = resolve(in.ops[0]), b2 = resolve(in.ops[1]);
            if (static_cast<uint8_t>(p) < static_cast<uint8_t>(Pred::IEq) || !is_int(values_[a].type)) break;
            const uint32_t bits = types_[values_[a].type].n;
            if (constant_int(a, ka) && constant_int(b2, kb)) {
              const int64_t sa = sext_bits(ka, bits), sb = sext_bits(kb, bits);
              bool v = false;
              switch (p) {
                case Pred::IEq: v = ka == kb; break;
                case Pred::INe: v = ka != kb; break;
                case Pred::IUgt: v = ka > kb; break;
                case Pred::IUge: v = ka >= kb; break;
                case Pred::IUlt: v = ka < kb; break;
                case Pred::IUle: v = ka <= kb; break;
                case Pred::ISgt: v = sa > sb; break;
                case Pred::ISge: v = sa >= sb; break;
                case Pred::ISlt: v = sa < sb; break;
                case Pred::ISle: v = sa <= sb; break;
                default: break;
              }
              to = boolean(v);
            } else if (a == b2) {
              to = boolean(p == Pred::IEq || p == Pred::IUge || p == Pred::IUle || p == Pred::ISge || p == Pred::ISle);
            } else if (const Value w = bool_widened(a); w != kNone && constant_int(b2, kb)) {
              // (zext b) != 0, (zext b) > 0, (zext b) == 1: b.
              if (kb == 0 && (p == Pred::INe || p == Pred::IUgt)) to = w;
              if (kb == 1 && p == Pred::IEq && static_cast<Cast>(def(a)->code) == Cast::ZExt) to = w;
            }
            break;
          }
          case Op::Select: {
            const Value c = resolve(in.ops[0]), a = resolve(in.ops[1]), b2 = resolve(in.ops[2]);
            if (a == b2) to = a;
            else if (constant_int(c, ka)) to = ka ? a : b2;
            else if (t == i1_ && constant_int(a, ka) && constant_int(b2, kb) && ka == 1 && kb == 0) to = c;
            break;
          }
          case Op::Bin: {
            if (!is_int(t)) break;
            const Bin op = static_cast<Bin>(in.code);
            const Value a = resolve(in.ops[0]), b2 = resolve(in.ops[1]);
            const bool ca = constant_int(a, ka), cb = constant_int(b2, kb);
            const uint32_t bits = types_[t].n;
            const uint64_t ones = bits >= 64 ? ~0ull : (1ull << bits) - 1;
            if (ca && cb) {
              bool ok = true;
              uint64_t v = 0;
              switch (op) {
                case Bin::Add: v = ka + kb; break;
                case Bin::Sub: v = ka - kb; break;
                case Bin::Mul: v = ka * kb; break;
                case Bin::And: v = ka & kb; break;
                case Bin::Or: v = ka | kb; break;
                case Bin::Xor: v = ka ^ kb; break;
                case Bin::Shl: v = kb < bits ? ka << kb : 0; ok = kb < bits; break;
                case Bin::LShr: v = kb < bits ? ka >> kb : 0; ok = kb < bits; break;
                case Bin::AShr: v = static_cast<uint64_t>(sext_bits(ka, bits) >> kb); ok = kb < bits; break;
                case Bin::UDiv: ok = kb != 0; v = ok ? ka / kb : 0; break;
                case Bin::URem: ok = kb != 0; v = ok ? ka % kb : 0; break;
                default: ok = false; break;
              }
              if (ok) to = const_int(t, v & ones);
              break;
            }
            const bool a0 = ca && ka == 0, b0 = cb && kb == 0, a1 = ca && ka == 1, b1 = cb && kb == 1;
            const bool aall = ca && ka == ones, ball = cb && kb == ones;
            switch (op) {
              case Bin::Add:
              case Bin::Or:
              case Bin::Xor:
                if (b0) to = a;
                else if (a0) to = b2;
                else if (op == Bin::Or && a == b2) to = a;
                else if (op == Bin::Xor && a == b2) to = const_int(t, 0);
                else if (op == Bin::Or && (aall || ball)) to = const_int(t, ones);
                break;
              case Bin::Sub:
                if (b0) to = a;
                else if (a == b2) to = const_int(t, 0);
                break;
              case Bin::Shl:
              case Bin::LShr:
              case Bin::AShr:
                if (b0) to = a;
                else if (a0) to = a;
                else if (op == Bin::LShr && t == i64_ && cb && kb == 32) {
                  // am_u64(lo, hi) >> 32: hi's zext (its top half is zero).
                  Value lo = kNone, lo_ext = kNone, hi_ext = kNone;
                  if (pair_parts(a, lo, lo_ext, hi_ext)) {
                    const Inst* z = def(hi_ext);
                    if (z && z->op == Op::Cast && static_cast<Cast>(z->code) == Cast::ZExt && values_[resolve(z->ops[0])].type == i32_) to = hi_ext;
                  }
                }
                break;
              case Bin::Mul:
                if (b1) to = a;
                else if (a1) to = b2;
                else if (a0 || b0) to = const_int(t, 0);
                break;
              case Bin::And:
                if (a0 || b0) to = const_int(t, 0);
                else if (ball) to = a;
                else if (aall) to = b2;
                else if (a == b2) to = a;
                else if (const Inst* da = def(a); cb && da && da->op == Op::Bin && static_cast<Bin>(da->code) == Bin::And &&
                                                  constant_int(da->ops[1], ka) && (ka & kb) == ka) {
                  to = a;  // (x & 0xffff) & 0xffffff: instcombine's (c7ce1dcb: a 24-bit multiply's mask on a 16-bit field)
                }
                else if (t == i64_ && cb && kb == 0xFFFFFFFFull) {
                  Value lo = kNone, lo_ext = kNone, hi_ext = kNone;
                  if (pair_parts(a, lo, lo_ext, hi_ext)) to = lo_ext;  // am_u64(lo, hi) & 0xFFFFFFFF
                }
                break;
              case Bin::UDiv:
                if (b1) to = a;
                break;
              default: break;
            }
            break;
          }
          default: break;
        }
        if (to != kNone && to != r) {
          fwd(r, to);
          changed = true;
        }
      }
    }
    if (!changed) break;
  }
  }

  cse();

  remove_dead();
}

// Dead code: from what has an effect (stores, atomics, calls that write or synchronize,
// terminators), every instruction whose value it uses, transitively; the rest is forwarded to undef.
void Module::remove_dead() {
  std::vector<uint8_t> live(insts_.size(), 0);
  std::vector<uint32_t> work;
  const auto use = [&](Value v) {
    v = resolve(v);
    if (values_[v].kind != ValueKind::Inst) return;
    const uint32_t i = static_cast<uint32_t>(values_[v].bits);
    if (!live[i]) {
      live[i] = 1;
      work.push_back(i);
    }
  };
  const auto has_effect = [&](const Inst& in) {
    switch (in.op) {
      case Op::Store:
      case Op::AtomicRmw:
      case Op::CmpXchg:
      case Op::Br:
      case Op::CondBr:
      case Op::Switch:
      case Op::Ret:
      case Op::Unreachable: return true;
      case Op::Call: {
        const Attr a = functions_[values_[in.ops[0]].bits].attr;
        return in.result == kNone || (a != Attr::ReadNone && a != Attr::ReadOnly);
      }
      default: return false;
    }
  };
  for (Block b : order_) {
    for (uint32_t ii : blocks_[b].insts) {
      const Inst& in = insts_[ii];
      if (in.op == Op::Read || in.op == Op::Write) continue;
      if (has_effect(in)) {
        live[ii] = 1;
        work.push_back(ii);
      }
    }
  }
  while (!work.empty()) {
    const Inst& in = insts_[work.back()];
    work.pop_back();
    switch (in.op) {
      case Op::Phi:
        for (size_t k = 0; k < in.ops.size(); k += 2) use(in.ops[k]);
        break;
      case Op::Br: break;
      case Op::CondBr:
      case Op::Switch: use(in.ops[0]); break;
      case Op::Extract: use(in.ops[0]); break;
      case Op::Insert:
        use(in.ops[0]);
        use(in.ops[1]);
        break;
      case Op::Call:
        for (size_t k = 1; k < in.ops.size(); ++k) use(in.ops[k]);
        break;
      default:
        for (const uint32_t o : in.ops) use(o);
        break;
    }
  }
  for (Block b : order_) {
    for (const auto* list : {&blocks_[b].phis, &blocks_[b].insts}) {
      for (uint32_t ii : *list) {
        const Inst& in = insts_[ii];
        if (live[ii] || in.result == kNone || in.op == Op::Read || in.op == Op::Write || resolve(in.result) != in.result) continue;
        forward_.resize(values_.size(), kNone);
        forward_[in.result] = undef(values_[in.result].type);
      }
    }
  }
}

// Registers into SSA values: phis where a register's definitions meet (the iterated dominance
// frontier of its writes), only where it is live; then each read takes the definition that
// reaches it, walking the dominator tree. Explicit stacks throughout: no recursion.
void Module::build_ssa() {
  const size_t nb = blocks_.size(), nv = var_types_.size();
  forward_.assign(values_.size(), kNone);
  if (nv == 0 || order_.empty()) return;
  std::vector<uint32_t> rpo(nb, kNone);
  for (size_t i = 0; i < order_.size(); ++i) rpo[order_[i]] = static_cast<uint32_t>(i);

  // Dominators (Cooper, Harvey and Kennedy's iteration over reverse postorder).
  std::vector<Block> idom(nb, kNone);
  idom[order_[0]] = order_[0];
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 1; i < order_.size(); ++i) {
      const Block b = order_[i];
      Block nd = kNone;
      for (Block p : blocks_[b].preds) {
        if (idom[p] == kNone) continue;
        if (nd == kNone) {
          nd = p;
          continue;
        }
        Block x = p, y = nd;
        while (x != y) {
          while (rpo[x] > rpo[y]) x = idom[x];
          while (rpo[y] > rpo[x]) y = idom[y];
        }
        nd = x;
      }
      if (idom[b] != nd) {
        idom[b] = nd;
        changed = true;
      }
    }
  }
  // Dominance frontiers.
  std::vector<std::vector<Block>> df(nb);
  for (Block b : order_) {
    const auto& preds = blocks_[b].preds;
    if (preds.size() < 2) continue;
    for (Block p : preds) {
      for (Block r = p; r != idom[b]; r = idom[r]) {
        if (df[r].empty() || df[r].back() != b) df[r].push_back(b);
      }
    }
  }
  // Per variable: the blocks that write it, and the blocks that read it before writing it.
  std::vector<std::vector<Block>> defs(nv), uses(nv);
  {
    std::vector<Block> wrote(nv, kNone), used(nv, kNone);
    for (Block b : order_) {
      for (uint32_t ii : blocks_[b].insts) {
        const Inst& in = insts_[ii];
        if (in.op == Op::Read) {
          if (wrote[in.aux] != b && used[in.aux] != b) {
            used[in.aux] = b;
            uses[in.aux].push_back(b);
          }
        } else if (in.op == Op::Write) {
          if (wrote[in.aux] != b) {
            wrote[in.aux] = b;
            defs[in.aux].push_back(b);
          }
        }
      }
    }
  }
  // Phis: the iterated frontier of the writes, where the variable is live on entry.
  std::vector<uint32_t> live(nb, kNone), is_def(nb, kNone), has_phi(nb, kNone), queued(nb, kNone);
  std::vector<Block> work;
  for (uint32_t v = 0; v < nv; ++v) {
    if (uses[v].empty() || defs[v].empty()) continue;
    for (Block b : defs[v]) is_def[b] = v;
    work.clear();
    for (Block b : uses[v]) {
      live[b] = v;
      work.push_back(b);
    }
    while (!work.empty()) {
      const Block b = work.back();
      work.pop_back();
      for (Block p : blocks_[b].preds) {
        if (live[p] == v || is_def[p] == v) continue;
        live[p] = v;
        work.push_back(p);
      }
    }
    work.assign(defs[v].begin(), defs[v].end());
    for (Block b : defs[v]) queued[b] = v;
    while (!work.empty()) {
      const Block b = work.back();
      work.pop_back();
      for (Block f : df[b]) {
        if (has_phi[f] == v) continue;
        has_phi[f] = v;
        if (live[f] == v) {
          Inst phi;
          phi.op = Op::Phi;
          phi.aux = v;
          phi.type = var_types_[v];
          phi.result = add_value(ValueKind::Inst, var_types_[v], insts_.size());
          blocks_[f].phis.push_back(add_inst(std::move(phi)));
        }
        if (queued[f] != v) {
          queued[f] = v;
          work.push_back(f);
        }
      }
    }
  }
  forward_.resize(values_.size(), kNone);

  // Renaming down the dominator tree.
  std::vector<uint32_t> child_start(nb + 1, 0);
  for (Block b : order_) {
    if (b != order_[0]) ++child_start[idom[b] + 1];
  }
  for (size_t i = 0; i < nb; ++i) child_start[i + 1] += child_start[i];
  std::vector<Block> children(order_.size());
  {
    std::vector<uint32_t> fill(child_start.begin(), child_start.end() - 1);
    for (Block b : order_) {
      if (b != order_[0]) children[fill[idom[b]]++] = b;
    }
  }
  std::vector<Value> cur(nv, kNone);
  struct Undo {
    uint32_t var;
    Value old;
  };
  std::vector<Undo> undo;
  struct Frame {
    Block b;
    uint32_t next;
    size_t mark;
  };
  std::vector<Frame> frames;
  const auto enter = [&](Block b) {
    const size_t mark = undo.size();
    for (uint32_t pi : blocks_[b].phis) {
      const Inst& p = insts_[pi];
      undo.push_back({p.aux, cur[p.aux]});
      cur[p.aux] = p.result;
    }
    for (uint32_t ii : blocks_[b].insts) {
      Inst& in = insts_[ii];
      if (in.op == Op::Read) {
        // A variable read before any write reads zero, not undef: the validator refuses
        // instructions that read undef (a masked write keeps the register's old value).
        const Value c = cur[in.aux];
        const Value r = in.result;
        const Value u = c != kNone ? c : zero(var_types_[in.aux]);
        forward_.resize(values_.size(), kNone);
        forward_[r] = u;
      } else if (in.op == Op::Write) {
        undo.push_back({in.aux, cur[in.aux]});
        cur[in.aux] = resolve(in.ops[0]);
      }
    }
    each_successor(insts_[blocks_[b].insts.back()], [&](uint32_t s) {
      for (uint32_t pi : blocks_[s].phis) {
        const uint32_t var = insts_[pi].aux;
        const Value c = cur[var] != kNone ? cur[var] : zero(var_types_[var]);
        insts_[pi].ops.push_back(c);
        insts_[pi].ops.push_back(b);
      }
    });
    frames.push_back({b, child_start[b], mark});
  };
  enter(order_[0]);
  while (!frames.empty()) {
    Frame& f = frames.back();
    if (f.next < child_start[f.b + 1]) {
      const Block c = children[f.next++];
      enter(c);
      continue;
    }
    while (undo.size() > f.mark) {
      cur[undo.back().var] = undo.back().old;
      undo.pop_back();
    }
    frames.pop_back();
  }
  forward_.resize(values_.size(), kNone);

  // Trivial phis (one value besides themselves) become that value, until none is left.
  for (bool again = true; again;) {
    again = false;
    for (Block b : order_) {
      for (uint32_t pi : blocks_[b].phis) {
        const Inst& p = insts_[pi];
        if (forward_[p.result] != kNone) continue;
        Value same = kNone;
        bool trivial = true;
        for (size_t k = 0; k < p.ops.size(); k += 2) {
          const Value o = resolve(p.ops[k]);
          if (o == p.result || o == same) continue;
          if (same != kNone) {
            trivial = false;
            break;
          }
          same = o;
        }
        if (!trivial) continue;
        const Value r = p.result;
        const Value to = same != kNone ? same : zero(p.type);
        forward_.resize(values_.size(), kNone);
        forward_[r] = to;
        again = true;
      }
    }
  }
}

void Module::set_flags(uint64_t f) {
  need(finished_, "flags set before finish()");
  flags_ = f;
  md_[flags_md_].value = u64(f);
}

bool validator_flags(std::string_view messages, uint64_t& actual) {
  const size_t at = messages.find("actual=");
  if (at == std::string_view::npos) return false;
  size_t k = at + 7;
  if (k >= messages.size() || messages[k] < '0' || messages[k] > '9') return false;
  uint64_t v = 0;
  while (k < messages.size() && messages[k] >= '0' && messages[k] <= '9') v = v * 10 + static_cast<uint64_t>(messages[k++] - '0');
  actual = v;
  return true;
}

}  // namespace am::shader::dxil

#pragma once

// Our own DXIL. A Module holds one entry function; write_bitcode() writes it as LLVM 3.7 bitcode
// (the form DXIL is) and DXC's assembler and validator make the signed container from that
// (host::assemble_dxil). Console programs keep their own branches this way: HLSL cannot express a
// control flow graph that does not nest, or nests deeper than DXC's 256 levels.
//
// Building: make blocks (block()), pick one (at()), add instructions to it; every block ends in
// one terminator (br, cond_br, switch_, ret, unreachable). Console registers are variables
// (variable(), read(), write()); finish() makes them SSA values (phis where paths join, pruned to
// where the register is live), so a program is built in any order with no phis by hand.
//
// Values, types, blocks and metadata are indices; operands are checked when they are added (a
// mismatch is a translator bug and aborts with a message rather than writing a bad module).

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace am::shader::dxil {

using Type = uint32_t;
using Value = uint32_t;
using Block = uint32_t;
using Md = uint32_t;
constexpr uint32_t kNone = 0xFFFFFFFFu;

enum class TypeKind : uint8_t { Void, Label, Metadata, Int, Half, Float, Double, Pointer, Struct, Array, Vector, Function };

struct TypeInfo {
  TypeKind kind = TypeKind::Void;
  uint32_t n = 0;         // Int: bits; Array, Vector: elements; Pointer: address space
  std::vector<Type> sub;  // Pointer: pointee; Array, Vector: element; Struct: members; Function: result, then parameters
  std::string name;       // a named struct
};

// Attribute sets of declared functions (each also nounwind).
enum class Attr : uint8_t { None, ReadNone, ReadOnly, NoDuplicate };

enum class ValueKind : uint8_t { Global, Function, Int, Float, Null, Undef, Aggregate, Inst };

struct ValueInfo {
  ValueKind kind = ValueKind::Undef;
  Type type = 0;
  // Int, Float: the bits (zero-extended); Global, Function, Aggregate: its index in its table;
  // Inst: its instruction.
  uint64_t bits = 0;
};

enum class Op : uint8_t {
  Bin, Cast, Cmp, Select, Call, Load, Store, Gep, Alloca, Extract, Phi, AtomicRmw, CmpXchg, Insert,
  Br, CondBr, Switch, Ret, Unreachable,
  Read, Write,  // variables, until finish()
};

// LLVM's binary operators; floating point types make them fadd, fsub, ...
enum class Bin : uint8_t { Add, Sub, Mul, UDiv, SDiv, URem, SRem, Shl, LShr, AShr, And, Or, Xor };
enum class Cast : uint8_t { Trunc, ZExt, SExt, FpToUi, FpToSi, UiToFp, SiToFp, FpTrunc, FpExt, PtrToInt, IntToPtr, Bitcast };
enum class Pred : uint8_t {
  FFalse = 0, FOeq, FOgt, FOge, FOlt, FOle, FOne, FOrd, FUno, FUeq, FUgt, FUge, FUlt, FUle, FUne, FTrue,
  IEq = 32, INe, IUgt, IUge, IUlt, IUle, ISgt, ISge, ISlt, ISle,
};
enum class Rmw : uint8_t { Xchg, Add, Sub, And, Nand, Or, Xor, Max, Min, UMax, UMin };

// Fast-math flags on floating point operators (LLVM's bits).
constexpr uint32_t kFastMath = 0x1Fu;

struct Inst {
  Op op = Op::Ret;
  uint8_t code = 0;   // Bin, Cast, Pred, Rmw
  uint32_t aux = 0;   // Bin: flags; Load, Store, Alloca: alignment in bytes; Read, Write: the variable
  Type type = 0;      // the result's type (Load: loaded; Alloca: allocated; Gep: the source element)
  Value result = kNone;
  // Operands. Phi: value, block pairs. Br: block. CondBr: condition, then, else. Switch:
  // condition, default, then case value, block pairs. Call: callee, arguments. Insert: aggregate, element, then indices (numbers). Extract:
  // aggregate, then indices (numbers). Gep: base, indices.
  std::vector<uint32_t> ops;
};

struct BlockInfo {
  std::vector<uint32_t> phis;   // made by finish()
  std::vector<uint32_t> insts;  // the last is the terminator
  std::vector<Block> preds;     // one per edge (a switch can have several to one block)
};

// Resource kinds and classes as DXIL numbers them.
enum class ResourceKind : uint8_t {
  Texture1D = 1, Texture2D, Texture2DMS, Texture3D, TextureCube, Texture1DArray, Texture2DArray, Texture2DMSArray,
  TextureCubeArray, TypedBuffer, RawBuffer, StructuredBuffer, CBuffer, Sampler, TBuffer, RTAccelerationStructure,
};
enum class ResourceClass : uint8_t { Srv, Uav, CBuffer, Sampler };

enum class Stage : uint8_t { Compute, Vertex, Pixel, Mesh, Geometry };

// A signature element, in DXIL's terms: semantic name (without its index) and index, component
// type (9 f32, 5 u32, 4 i32), semantic kind (0 arbitrary, 1 vertex id, 2 instance id,
// 3 position, 16 target, 17 depth, 28 barycentrics, ...), interpolation mode, its rows and
// columns, and where it is packed (row and column; -1 and -1: not packed).
struct SigElement {
  std::string name;
  uint32_t index = 0;
  uint8_t comp = 9, kind = 0, interp = 0, rows = 1, cols = 4;
  int32_t row = 0;
  int8_t col = 0;
};

class WalkRun;  // walk_run.h

class Module {
 public:
  Module();

  // Types (interned).
  Type void_type() const { return void_; }
  Type i1() const { return i1_; }
  Type i8() const { return i8_; }
  Type i16() { return int_type(16); }
  Type i32() const { return i32_; }
  Type i64() const { return i64_; }
  Type f16() const { return f16_; }
  Type f32() const { return f32_; }
  Type f64() const { return f64_; }
  Type int_type(uint32_t bits);
  Type pointer(Type pointee, uint32_t space = 0);
  Type array(Type element, uint32_t n);
  Type vector(Type element, uint32_t n);
  Type function(Type result, const std::vector<Type>& params);
  Type named_struct(std::string_view name, const std::vector<Type>& members);
  Type literal_struct(const std::vector<Type>& members);  // { a, b } without a name
  const TypeInfo& type(Type t) const { return types_[t]; }
  const std::vector<TypeInfo>& types() const { return types_; }

  // Constants (interned).
  Value const_int(Type t, uint64_t v);
  Value u32(uint32_t v) { return const_int(i32_, v); }
  Value u64(uint64_t v) { return const_int(i64_, v); }
  Value u8(uint8_t v) { return const_int(i8_, v); }
  Value boolean(bool v) { return const_int(i1_, v ? 1u : 0u); }
  Value f32c(float v);
  Value const_float(Type t, uint64_t bits);
  Value undef(Type t);
  Value null(Type t);
  Value zero(Type t);  // 0 or 0.0 of a number type (as const_int / const_float make it), else null
  Value aggregate(Type t, const std::vector<Value>& elements);
  const ValueInfo& value(Value v) const { return values_[v]; }
  Type type_of(Value v) const { return values_[v].type; }
  size_t value_count() const { return values_.size(); }
  bool is_constant(Value v) const;
  const std::vector<Value>& aggregate_elements(Value v) const { return aggregates_[values_[v].bits]; }
  // The constant's value, when `v` is an integer constant.
  bool constant_int(Value v, uint64_t& out) const;

  // Declarations and globals.
  Value declare(std::string_view name, Type fn, Attr attr);
  // A global variable of `t` in address space `space` (3: groupshared): undefined at the start,
  // or with `init` (a constant) and constant (a static const array).
  Value global(std::string_view name, Type t, uint32_t space, uint32_t align, Value init = kNone);
  // A global written even when no instruction uses it (a `static const` array the code folded:
  // DXC keeps it, and the console back end writes its data after the code).
  void keep_global(Value g);
  // A block kept even when it only jumps on: an empty else side of a divergent if (SI_ELSE with only
  // the join's copies in it), which DXC's IR had (2c380acc).
  void keep_block(Block b) { kept_blocks_.insert(b); }

  // Metadata.
  Md md_string(std::string_view s);
  Md md_value(Value v);
  Md md_node(const std::vector<Md>& ops);  // kNone: a null operand
  Md md_u32(uint32_t v) { return md_value(u32(v)); }
  void named_metadata(std::string_view name, const std::vector<Md>& nodes);

  // The entry function's blocks; block 0 is the entry.
  Block block();
  // Where block `b` goes in the function (lowest first; the entry stays first). Blocks without
  // one keep reverse postorder after those with one.
  void set_layout(Block b, uint64_t key) {
    if (layout_.size() <= b) layout_.resize(b + 1, UINT64_MAX);
    layout_[b] = key;
  }
  uint64_t layout_key(Block b) const { return b < layout_.size() ? layout_[b] : UINT64_MAX; }
  size_t layout_count() const { return layout_.size(); }
  void at(Block b) { cur_ = b; }
  Block current() const { return cur_; }
  bool terminated(Block b) const;
  // The current block's instruction count; its instructions from `from` on put in `order`
  // (places counted from `from`): what the lifter just made, in the order DXC writes it.
  size_t mark() const { return blocks_[cur_].insts.size(); }
  void permute(size_t from, const std::vector<size_t>& order);
  size_t block_count() const { return blocks_.size(); }
  const BlockInfo& block_info(Block b) const { return blocks_[b]; }
  const Inst& inst(uint32_t i) const { return insts_[i]; }
  size_t inst_count() const { return insts_.size(); }

  // Instructions, added to the current block.
  Value bin(Bin op, Value a, Value b, uint32_t flags = 0);
  Value add(Value a, Value b) { return bin(Bin::Add, a, b); }
  Value sub(Value a, Value b) { return bin(Bin::Sub, a, b); }
  Value mul(Value a, Value b) { return bin(Bin::Mul, a, b); }
  Value and_(Value a, Value b) { return bin(Bin::And, a, b); }
  Value or_(Value a, Value b) { return bin(Bin::Or, a, b); }
  Value xor_(Value a, Value b) { return bin(Bin::Xor, a, b); }
  Value shl(Value a, Value b) { return bin(Bin::Shl, a, b); }
  Value lshr(Value a, Value b) { return bin(Bin::LShr, a, b); }
  Value ashr(Value a, Value b) { return bin(Bin::AShr, a, b); }
  Value cast(Cast op, Value v, Type to);
  Value bitcast(Value v, Type to) { return cast(Cast::Bitcast, v, to); }
  Value cmp(Pred p, Value a, Value b, uint32_t flags = 0);  // flags: fast-math, for floats
  Value select(Value c, Value a, Value b);
  Value call(Value fn, const std::vector<Value>& args);  // kNone for a void function
  Value load(Type t, Value ptr, uint32_t align);
  void store(Value ptr, Value v, uint32_t align);
  Value gep(Type source, Value base, const std::vector<Value>& indices, bool inbounds = true);
  Value alloca_(Type t, uint32_t align);  // made in the entry block, before its terminator
  Value extract(Value aggregate, uint32_t index);
  Value insert(Value aggregate, Value element, uint32_t index);  // insertvalue
  Value atomic_rmw(Rmw op, Value ptr, Value v);  // sequentially consistent
  Value cmpxchg(Value ptr, Value expected, Value desired);  // the old value
  void br(Block to);
  // Block `b`'s terminator goes to `to` where it went to `from` (one edge).
  void retarget(Block b, Block from, Block to);
  // Instructions added to ended block `b` before its terminator: open_end takes the terminator off
  // (the block takes instructions again, at(b)), close_end puts it back.
  uint32_t open_end(Block b);
  void close_end(Block b, uint32_t terminator);
  void cond_br(Value c, Block then_block, Block else_block);
  void switch_(Value v, Block default_block, const std::vector<std::pair<uint32_t, Block>>& cases);
  void ret();
  void unreachable();

  // Variables: written and read in any block, made SSA by finish().
  uint32_t variable(Type t);
  Value read(uint32_t var);
  void write(uint32_t var, Value v);
  // A write placed before block `b`'s terminator (`b` ended already: a join's phis decided
  // after its predecessors were made).
  void write_before_end(Block b, uint32_t var, Value v);
  size_t variable_count() const { return var_types_.size(); }

  // DXIL intrinsics (dx.op calls); each declaration is made on first use.
  Value dx_call(uint32_t opcode, std::string_view klass, Type overload, Type result, const std::vector<Type>& params,
                Attr attr, const std::vector<Value>& args);
  Value thread_id(uint32_t axis);           // SV_DispatchThreadID
  Value group_id(uint32_t axis);            // SV_GroupID
  Value thread_id_in_group(uint32_t axis);  // SV_GroupThreadID
  Value flat_thread_id_in_group();          // SV_GroupIndex
  // Handles. A bound resource is listed in dx.resources; heap ones index the descriptor heap.
  Value bind_raw_buffer(ResourceClass c, uint32_t space, uint32_t reg);  // (RW)ByteAddressBuffer
  Value bind_cbuffer(uint32_t space, uint32_t reg, uint32_t bytes);
  Value heap_raw_buffer(Value index, bool uav, bool non_uniform);
  // Any heap handle, annotated with DXIL's resource properties (two dwords).
  Value heap_handle(Value index, bool sampler_heap, bool non_uniform, uint32_t props0, uint32_t props1);
  // props1 of a heap structured buffer (its stride) or constant buffer (its size), which the code
  // does not hold: finish() sets the least the accesses through the handle need.
  static constexpr uint32_t kSizeFromUses = UINT32_MAX;
  // A raw buffer load of `mask` (1, 3, 7, 15) elements of `t` at byte `offset`: the ResRet struct.
  // A structured buffer: `offset` is the element and `in_element` the byte in it.
  Value raw_load(Type t, Value handle, Value offset, uint32_t mask, uint32_t align, Value in_element = kNone);
  void raw_store(Value handle, Value offset, const std::vector<Value>& v, uint32_t align, Value in_element = kNone);
  Value cbuffer_row(Value handle, Value row);  // 16 bytes: CBufRet.i32
  // A typed resource (Buffer, RWBuffer, the textures) bound at `reg` in `space`: its kind, its
  // elements' component type (DXIL's: 4 i32, 5 u32, 9 f32, ...) and count.
  Value bind_typed(ResourceClass c, ResourceKind kind, uint32_t space, uint32_t reg, uint8_t comp_type, uint8_t comps = 4);
  // Typed buffer access (bufferLoad, bufferStore) of elements of `t` (i32 or f32): the load's
  // ResRet; the store's four values (undef where `mask` leaves a component out).
  Value buffer_load(Type t, Value handle, Value index);
  void buffer_store(Value handle, Value index, const std::vector<Value>& v4, uint8_t mask);
  Type handle_type() const { return handle_; }
  // Resources declared ahead and their handles made apart, as DXC lays them out: ids in
  // declaration order (each class its own; PSV0 lists them so), every handle made at the
  // entry's start (the last declared first), annotated at each use. The bind_* calls above do
  // all three at once.
  struct Resource {
    ResourceClass c = ResourceClass::Srv;
    ResourceKind kind = ResourceKind::RawBuffer;
    uint32_t space = 0, reg = 0;
    uint8_t comp_type = 9, comps = 4;  // a typed resource's elements (DXIL's component type, count)
    uint32_t bytes = 0;                // a cbuffer's size; a structured buffer's stride
    bool cmp = false;                  // a sampler: SamplerComparisonState
    bool rov = false;                  // a UAV: rasterizer ordered (RasterizerOrderedTexture2D...)
  };
  uint32_t declare_resource(const Resource& r);
  Value resource_handle(uint32_t resource);  // createHandleFromBinding, where the caller is
  Value annotate(Value handle, uint32_t resource);
  const Resource& resource(uint32_t r) const { return resources_[r]; }

  // The entry point.
  void set_compute(uint32_t x, uint32_t y, uint32_t z, uint32_t wave_size = 0);
  void set_graphics(Stage s) { stage_ = s; }
  // A pixel shader whose wave operations include helper lanes ([WaveOpsIncludeHelperLanes]:
  // the entry's "waveops-include-helper-lanes" attribute; shader model 6.7).
  void set_helper_lanes() { helper_lanes_ = true; }
  bool helper_lanes() const { return helper_lanes_; }
  // A mesh shader: its group, most vertices and primitives, topology (1 lines, 2 triangles).
  void set_mesh(uint32_t x, uint32_t y, uint32_t z, uint32_t max_vertices, uint32_t max_primitives, uint32_t topology);
  // A geometry shader (one stream): its input primitive (DXIL's: 1 points, 2 lines, 3 triangles,
  // 6 / 7 with adjacency), most vertices out, output topology (1 points, 3 line strips, 5
  // triangle strips).
  void set_geometry(uint32_t input_primitive, uint32_t max_vertices, uint32_t topology);
  // Signatures: elements in order (their ids), packed by the caller. Usage masks are found in
  // finish() from the loads and stores.
  uint32_t add_input(const SigElement& e);
  uint32_t add_output(const SigElement& e);
  const std::vector<SigElement>& inputs() const { return inputs_; }
  const std::vector<SigElement>& outputs() const { return outputs_; }
  Value load_input(uint32_t id, uint8_t col, bool is_float);  // f32 or i32
  Value load_input_vertex(uint32_t id, uint8_t col, uint32_t vertex, bool is_float);  // a geometry shader's input vertex
  void emit_stream(uint8_t stream);  // EmitStream / CutStream (geometry)
  void cut_stream(uint8_t stream);
  void store_output(uint32_t id, uint8_t col, Value v);
  Value attribute_at_vertex(uint32_t id, uint8_t col, uint8_t vertex);  // f32
  void store_vertex_output(uint32_t id, uint8_t col, Value v, Value vertex);  // mesh: vertex `vertex`'s output

  // Makes variables SSA and checks every block ends. False with `error` if not.
  bool finish(std::string& error);
  void drop_unread_inputs();  // (finish, set_drop_unread_inputs)
  // Lab (scripts\orders.py): moves finish() applies, as AM_MOVE=<block>:<from>:<to>[;...] does.
  void set_moves(std::string moves) { moves_ = std::move(moves); }
  bool finished() const { return finished_; }
  // After finish(): what each value became (variables' reads, trivial phis).
  Value resolve(Value v) const;
  const std::vector<Block>& order() const { return order_; }  // reachable blocks, reverse postorder

  // For the writer.
  struct FunctionInfo {
    std::string name;
    Type type = 0;  // the function type
    Attr attr = Attr::None;
    Value value = 0;
    bool body = false;
    bool used = true;  // after finish(): something left calls it (the validator refuses unused declarations)
  };
  struct GlobalInfo {
    std::string name;
    Type type = 0;  // the variable's type (not the pointer)
    uint32_t space = 0, align = 0;
    Value value = 0;
    Value init = kNone;  // a constant: the global is constant and internal
    bool used = true;    // after finish(): an instruction left uses it
    bool keep = false;   // written even when nothing uses it (keep_global)
  };
  struct MdInfo {
    enum Kind : uint8_t { String, Value, Node, Distinct } kind = String;  // Distinct: may name itself
    std::string text;
    uint32_t value = 0;
    std::vector<Md> ops;
  };
  const std::vector<FunctionInfo>& functions() const { return functions_; }
  const std::vector<GlobalInfo>& globals() const { return globals_; }
  const std::vector<Value>& constants() const { return constants_; }
  const std::vector<MdInfo>& metadata() const { return md_; }
  const std::vector<std::pair<std::string, std::vector<Md>>>& named() const { return named_; }
  uint64_t shader_flags() const { return flags_; }
  // Whether the program takes an unordered access view from the resource heap (a handle from the
  // heap with the UAV bit): what it may write is then any heap slot's resource, not only its
  // tables' (the runtime's copy-back, copy_back.h; written beside the installed program).
  bool heap_uavs() const { return heap_uavs_; }
  // Flags a front end knows from the source (typed UAV loads of more than one component: bit 13),
  // as DXC sets them.
  void add_flags(uint64_t f) { flags_ |= f; }
  // After finish(): other flags (the ones the validator computed, when ours differ).
  void set_flags(uint64_t f);
  // Before finish(): the producer's name (llvm.ident). Measurements change it to have the
  // driver build a module afresh (it caches builds by their bytes).
  void set_producer(std::string_view name) { producer_ = name; }
  // The target triple: "dxil-ms-dx" (PC); the console's front end writes "dxil-ms-xb2" (Xbox
  // Series), and its compiler reads the front end's options (!xbox.compiler.options) only then.
  void set_triple(std::string_view t) { triple_ = t; }
  // dx.viewIdState (graphics): input scalars, output scalars, each input scalar's output mask.
  void set_view_id_state(std::vector<uint32_t> v) { view_id_state_ = std::move(v); }
  const std::string& triple() const { return triple_; }
  // Before any instruction: lay the module out as DXC writes it. Every annotateHandle call kept
  // (one per use, never merged); a constant operand of a commutative operator on the right; and
  // in finish(), each value computed just before its first use in its block (source order, where
  // console code is scheduled). The console compiler's scheduling depends on the order it is
  // given, so the decompile's round trip needs it (docs/notes/decompile.md); the translator's
  // output is unchanged.
  void set_dxc_layout() { dxc_layout_ = true; }
  void set_ray_queries() { ray_queries_ = true; }  // the PC form: walks to RayQuery (ray_query.cpp)
  // The PC form of a mesh program whose console check the lift took off: its counts made 0 where
  // that check failed them (mesh_count_guard). The record's maxima, then those declared.
  void set_mesh_count_guard(uint32_t max_v, uint32_t max_p, uint32_t declared_v, uint32_t declared_p) {
    mesh_guard_ = true;
    mesh_guard_max_[0] = max_v, mesh_guard_max_[1] = max_p;
    mesh_guard_declared_[0] = declared_v, mesh_guard_declared_[1] = declared_p;
  }
  // The PC form: levels of the control flow joined at kJoinsToFlatten edges or more as one if per
  // block (flatten.cpp).
  void set_flatten() { flatten_ = true; }
  static constexpr uint32_t kJoinsToFlatten = 33;  // measured: docs/notes/flatten.md
  // The PC form: a pixel program's arbitrary inputs it never reads are left out of its signature
  // (a mesh or vertex program then need not write them to link; ms-pair.py).
  void set_drop_unread_inputs() { drop_unread_inputs_ = true; }
  // A program for this PC's GPU (the lift's PC form): select chains on an index stay chains, the
  // console code's own form. DXC's local array (index_arrays) is only for the console compiler's
  // round trip: AMD's PC compiler keeps each such array in scratch memory, per lane, and the driver
  // sizes its scratch ring for the largest program at full occupancy (1.6 GiB of video memory for
  // 24ea80d5 alone, run 223; docs/notes/memory-plan.md, step 3).
  void set_chains_kept() { chains_kept_ = true; }
  // Every forward conditional branch as HLSL's `[branch] if` (DXC's `!dx.controlflow.hints`
  // {1}): the console compiler keeps it a branch, where it would make small arms selects. A
  // branch in console code is one the source kept, so the decompile marks them all (lab:
  // docs/notes/decompile.md, "[branch]").
  void set_branch_hints() { branch_hints_ = true; }
  // After finish(): the hint's node (kNone: no branch has it).
  Md branch_hint() const { return branch_hint_; }

 private:
  friend class WalkRun;
  bool dxc_layout_ = false;
  bool ray_queries_ = false;
  bool drop_unread_inputs_ = false;
  bool chains_kept_ = false;
  bool branch_hints_ = false;
  Md branch_hint_ = kNone;
  // dxc_layout_: flags kept in a VGPR as 0 / -1 (the back end's form of an i1 phi): i32 phis of 0,
  // -1 and each other, read only by eq / ne against 0 or -1, as i1 phis of false / true (HLSL's
  // `bool valid = false; if (...) valid = true;`; lab: docs/notes/decompile.md).
  void bool_flags();
  void retype_floats();  // dxc_layout_: float loads and stores as floats, constants of their type
  void hoist_common();   // dxc_layout_: what both sides of an if compute alike, made before it
  void hoist_heap_handles();  // dxc_layout_: one heap handle where its index is, for uses no copy dominates
  void fold_thread_fields();  // SV_GroupIndex taken apart into bit fields and put together again: the index
  void index_arrays();   // dxc_layout_: select chains on i == 1 .. N-1 as DXC's local array (alloca, stores, load)
  void sink_to_uses();   // dxc_layout_: values just before their first use
  void mesh_outputs();   // dxc_layout_: a mesh program's output stores in the ifs that compute them
  bool mesh_count_guard(std::string& error);  // set_mesh_count_guard
  bool mesh_guard_ = false;
  uint32_t mesh_guard_max_[2] = {}, mesh_guard_declared_[2] = {};
  void remove_dead();    // what nothing with an effect reads, forwarded to undef
  bool ray_queries(std::string& error);  // ray_query.cpp: the walks of the console's structures to RayQuery (the PC form)
  bool size_heap_handles(std::string& error);  // kSizeFromUses
  bool flatten_unstructured(std::string& error);  // flatten.cpp (set_flatten)
  bool flatten_ = false;
  std::string producer_ = "Project Americas DXIL writer";
  std::string triple_ = "dxil-ms-dx";
  std::vector<uint32_t> view_id_state_;
  Type intern(TypeInfo t);
  Value constant(ValueKind k, Type t, uint64_t bits);
  Value add_value(ValueKind k, Type t, uint64_t bits);
  uint32_t add_inst(Inst i);
  Value emit(Op op, Type result, std::vector<uint32_t> ops, uint8_t code = 0, uint32_t aux = 0, Type type = 0);
  void terminate(Op op, std::vector<uint32_t> ops, const std::vector<Block>& succ);
  [[noreturn]] void fail(const char* what) const;
  void need(bool ok, const char* what) const {
    if (!ok) fail(what);
  }
  bool is_int(Type t) const { return types_[t].kind == TypeKind::Int; }
  bool is_float(Type t) const;
  void build_ssa();
  void optimize();  // folding and dead code, after build_ssa()
  void cse();       // common subexpressions, down the dominator tree
  void fold_constant_branches();
  void remove_empty_blocks();
  std::vector<Block> idoms() const;
  void simplify_cfg();  // small branches into selects, chains of blocks merged
  bool compute_order(std::string& error);  // order_ and preds
  void entry_metadata();

  std::vector<TypeInfo> types_;
  std::unordered_map<std::string, Type> type_keys_;
  std::vector<ValueInfo> values_;
  std::unordered_map<std::string, Value> const_keys_;
  std::vector<Value> constants_;
  std::vector<std::vector<Value>> aggregates_;
  std::vector<FunctionInfo> functions_;
  std::unordered_map<std::string, uint32_t> function_names_;
  std::vector<GlobalInfo> globals_;
  std::vector<MdInfo> md_;
  std::unordered_map<std::string, Md> md_strings_;
  std::vector<std::pair<std::string, std::vector<Md>>> named_;
  std::vector<Inst> insts_;
  std::vector<BlockInfo> blocks_;
  std::vector<Type> var_types_;
  std::vector<Value> forward_;  // per value: what it became (kNone: itself)
  std::vector<Block> order_;
  std::vector<uint64_t> layout_;  // set_layout
  std::unordered_set<Block> kept_blocks_;  // keep_block
  Block cur_ = 0;
  bool finished_ = false;
  std::string moves_;

  Type void_, i1_, i8_, i32_, i64_, f16_, f32_, f64_, handle_, res_bind_, res_props_;
  Value main_ = 0;
  // Resources listed in dx.resources.
  std::vector<Md> srvs_, uavs_, cbuffers_, samplers_;
  std::vector<Resource> resources_;
  Stage stage_ = Stage::Compute;
  bool helper_lanes_ = false;
  bool derivatives_ = false;  // an op with implicit derivatives (sample, ddx, ...)
  std::vector<SigElement> inputs_, outputs_;
  std::vector<uint8_t> input_masks_, output_masks_;  // components read or written (finish())
  uint32_t threads_[3] = {1, 1, 1};
  uint32_t wave_size_ = 0;
  uint32_t mesh_vertices_ = 0, mesh_primitives_ = 0, mesh_topology_ = 2;
  uint32_t gs_input_ = 3, gs_max_vertices_ = 0, gs_topology_ = 5;
  uint64_t flags_ = 0;
  bool heap_uavs_ = false;
  Md flags_md_ = kNone;
};

// The module as LLVM 3.7 bitcode (after finish()).
std::vector<uint8_t> write_bitcode(const Module& m);

// Shader flags (the entry's flags word) the validator wants: reads its "Flags declared=X,
// actual=Y" note. False if the messages have none.
bool validator_flags(std::string_view messages, uint64_t& actual);

}  // namespace am::shader::dxil

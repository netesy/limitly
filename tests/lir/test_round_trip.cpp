// =============================================================================
// tests/lir/test_round_trip.cpp
//
// Round-trip test for the LIR tagged binary serializer (C17).
//
// Builds an LIR_Function with instructions that exercise every field of
// LIR_Inst — op, result_type/type_a/type_b, dst/a/b, imm, const_val of every
// tagged-union variant, func_name, type_name, call_args, call_arg_types, loc,
// and comment — then serializes it to bytes and deserializes it back, and
// asserts that every field round-trips byte-for-byte.
//
// Build & run:
// make lir-test
// =============================================================================
#include "../../src/lir/lir.hh"
#include "../../src/lir/optimizer.hh"
#include "../../src/lir/functions.hh"
#include "../../src/lir/function_registry.hh"
#include "../../src/lir/verifier.hh"
#include "../../src/lir/metrics.hh"
#include "../../src/lir/serializer.hh"
#include "../../src/backend/vm/vm_value.hh"
#include "../../src/backend/vm/vm_runtime.hh"
#include "../../src/backend/vm/register.hh"
#include "memory/effect_analysis.hh"
#include "memory/region_analysis.hh"
#include "memory/numeric_conversion.hh"
#include "backend/native/frame_lowering.hh"
#include "backend/native/string_lowering.hh"

#include <cassert>
#include <cstdint>
#include <cstring>
#include "backend/vm/vm_string.hh"
#include <iostream>
#include <string>
#include <vector>
#include <limits>

using namespace LM::LIR;

// -----------------------------------------------------------------------------
// Failure reporting helpers
// -----------------------------------------------------------------------------
static int g_failures = 0;

#define CHECK(cond, msg) \
 do { \
 if (!(cond)) { \
 std::cerr << "FAIL: " << (msg) << " (line " << __LINE__ << ")\n"; \
 ++g_failures; \
 } \
 } while (0)

// -----------------------------------------------------------------------------
// Value comparison helpers (Backend::Value is a tagged uint64_t; some payload
// bits live on the heap, so we compare structurally rather than by raw bits).
// -----------------------------------------------------------------------------
static bool values_equal(LM::Backend::Value a, LM::Backend::Value b) {
 // Immediate sentinels first.
 if (a == VAL_NIL && b == VAL_NIL) return true;
 if (a == VAL_TRUE && b == VAL_TRUE) return true;
 if (a == VAL_FALSE && b == VAL_FALSE) return true;
 // Smi (immediate ints) compare by their boxed payload.
 if (IS_INT(a) && IS_INT(b)) {
 return UNBOX_INT(a) == UNBOX_INT(b);
 }
 // Heap objects: must both be pointers, then compare by header type and
 // payload.
 if (!IS_PTR(a) || !IS_PTR(b)) {
 // Mismatched representations (e.g. nil vs heap) -> not equal.
 return (a == b);
 }
 ObjHeader* ha = static_cast<ObjHeader*>(UNBOX_PTR(a));
 ObjHeader* hb = static_cast<ObjHeader*>(UNBOX_PTR(b));
 if (!ha || !hb) return (ha == hb);
 if (ha->type_id != hb->type_id) return false;

 switch (ha->type_id) {
 case TYPE_STRING: {
 auto* sa = reinterpret_cast<LmStringHeader*>(ha); auto* sb = reinterpret_cast<LmStringHeader*>(hb);
 return sa->len == sb->len && std::memcmp(sa->data, sb->data, sa->len) == 0;
 }
 case TYPE_I64:
 return reinterpret_cast<ObjI64*>(ha)->value ==
 reinterpret_cast<ObjI64*>(hb)->value;
 case TYPE_U64:
 return reinterpret_cast<ObjU64*>(ha)->value ==
 reinterpret_cast<ObjU64*>(hb)->value;
 case TYPE_I128:
 return reinterpret_cast<ObjI128*>(ha)->value ==
 reinterpret_cast<ObjI128*>(hb)->value;
 case TYPE_U128:
 return reinterpret_cast<ObjU128*>(ha)->value ==
 reinterpret_cast<ObjU128*>(hb)->value;
 case TYPE_FLOAT:
 return reinterpret_cast<ObjFloat*>(ha)->value ==
 reinterpret_cast<ObjFloat*>(hb)->value;
 case TYPE_BOX: {
 LmBox* ba = reinterpret_cast<LmBox*>(ha);
 LmBox* bb = reinterpret_cast<LmBox*>(hb);
 if (ba->type != bb->type) return false;
 switch (ba->type) {
 case LM_BOX_INT:
 return ba->value.as_int == bb->value.as_int;
 case LM_BOX_FLOAT:
 return ba->value.as_float == bb->value.as_float;
 case LM_BOX_BOOL:
 return ba->value.as_bool == bb->value.as_bool;
 case LM_BOX_STRING: {
 const char* sa = static_cast<const char*>(ba->value.as_ptr);
 const char* sb = static_cast<const char*>(bb->value.as_ptr);
 if (!sa || !sb) return sa == sb;
 return std::strcmp(sa, sb) == 0;
 }
 case LM_BOX_NULLPTR:
 return true;
 default:
 return false;
 }
 }
 default:
 // We don't model other heap kinds in the serializer's ConstTag
 // table — these get dropped to NIL on serialize. Anything that
 // makes it here is unexpected.
 return false;
 }
}

// -----------------------------------------------------------------------------
// Instruction-level comparison
// -----------------------------------------------------------------------------
//
// Note: LIR_Inst's constructors do not value-initialize the POD members of
// LIR_SourceLoc (line/column). The serializer drops `loc` entirely when
// `loc.file` is empty, so two instructions with different uninitialized
// loc.line/column but the same (empty) loc.file still serialize to the same
// bytes and must be considered equal. We normalize accordingly here.
static LIR_SourceLoc normalize_loc(const LIR_SourceLoc& l) {
 if (l.file.empty()) return LIR_SourceLoc{"", 0, 0};
 return l;
}

static bool instructions_equal(const LIR_Inst& a, const LIR_Inst& b) {
 if (a.op != b.op) {
 std::cerr << " op mismatch: " << lir_op_to_string(a.op) << " vs "
 << lir_op_to_string(b.op) << "\n";
 return false;
 }
 if (a.result_type != b.result_type) return false;
 if (a.type_a != b.type_a) return false;
 if (a.type_b != b.type_b) return false;
 if (a.dst != b.dst) return false;
 if (a.a != b.a) return false;
 if (a.b != b.b) return false;
 if (a.imm != b.imm) return false;
 if (!values_equal(a.const_val, b.const_val)) return false;
 if (a.func_name != b.func_name) return false;
 if (a.type_name != b.type_name) return false;
 if (a.call_args != b.call_args) return false;
 if (a.call_arg_types != b.call_arg_types) return false;
 if (a.comment != b.comment) return false;
 LIR_SourceLoc la = normalize_loc(a.loc);
 LIR_SourceLoc lb = normalize_loc(b.loc);
 if (la.file != lb.file) return false;
 if (la.line != lb.line) return false;
 if (la.column != lb.column) return false;
 return true;
}

static bool functions_equal(const LIR_Function& a, const LIR_Function& b) {
 if (a.name != b.name) {
 std::cerr << " function name mismatch: '" << a.name << "' vs '"
 << b.name << "'\n";
 return false;
 }
 if (a.param_count != b.param_count) {
 std::cerr << " param_count mismatch: " << a.param_count << " vs "
 << b.param_count << "\n";
 return false;
 }
 if (a.register_count != b.register_count) {
 std::cerr << " register_count mismatch: " << a.register_count
 << " vs " << b.register_count << "\n";
 return false;
 }
 if (a.instructions.size() != b.instructions.size()) {
 std::cerr << " instruction count mismatch: " << a.instructions.size()
 << " vs " << b.instructions.size() << "\n";
 return false;
 }
 for (size_t i = 0; i < a.instructions.size(); ++i) {
 if (!instructions_equal(a.instructions[i], b.instructions[i])) {
 std::cerr << " instruction " << i << " ("
 << lir_op_to_string(a.instructions[i].op)
 << ") differs after round-trip\n";
 return false;
 }
 }
 return true;
}

// =============================================================================
// Test cases
// =============================================================================

// Build a function exercising every ConstTag variant in the serializer.
static LIR_Function build_const_val_function() {
 LIR_Function f("const_zoo", /*param_count=*/0);
 f.register_count = 4;

 auto add = [&](LIR_Op op, LM::Backend::Value v) {
 LIR_Inst inst(op, LM::LIR::Type::I64, /*dst=*/0, v);
 // LIR_Inst's constructors don't value-init LIR_SourceLoc, so force
 // zero-init here to keep the round-trip comparison deterministic.
 inst.loc = LIR_SourceLoc{"", 0, 0};
 f.instructions.push_back(inst);
 };

 add(LIR_Op::LoadConst, VAL_NIL);
 add(LIR_Op::LoadConst, VAL_TRUE);
 add(LIR_Op::LoadConst, VAL_FALSE);
 add(LIR_Op::LoadConst, BOX_INT(0));
 add(LIR_Op::LoadConst, BOX_INT(42));
 add(LIR_Op::LoadConst, BOX_INT(-123456789));
 add(LIR_Op::LoadConst, lm_alloc_i64(INT64_C(-9007199254740993))); // outside Smi range
 add(LIR_Op::LoadConst, lm_alloc_i64(INT64_C(9007199254740992)));
 add(LIR_Op::LoadConst, lm_alloc_u64(UINT64_C(18446744073709551615)));
 add(LIR_Op::LoadConst, lm_alloc_float(3.141592653589793));
 add(LIR_Op::LoadConst, lm_alloc_float(-0.0));
 {
 __int128 big = static_cast<__int128>(1) << 100;
 add(LIR_Op::LoadConst, lm_alloc_i128(big));
 }
 {
 unsigned __int128 ubig = static_cast<unsigned __int128>(1) << 110;
 add(LIR_Op::LoadConst, lm_alloc_u128(ubig));
 }
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_int(9876543210LL)));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_float(2.718281828459045)));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_bool(1)));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_bool(0)));
 add(LIR_Op::LoadConst, BOX_PTR(lm_str_from_bytes("closure\0target",14)));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_string("hello, lir!")));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_string(""))); // empty string
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_string("multi\1\2\3byte")));
 add(LIR_Op::LoadConst, BOX_PTR(lm_box_nullptr()));

 return f;
}

// Build a function exercising call_args / call_arg_types / func_name / type_name
// / loc / comment / imm.
static LIR_Function build_metadata_function() {
 LIR_Function f("meta_func", /*param_count=*/2);
 f.register_count = 8;

 // FuncDef with func_name + a typed call signature in call_args / call_arg_types.
 {
 LIR_Inst inst(LIR_Op::Call, /*dst=*/0, std::string("printf"),
 std::vector<Reg>{1, 2, 3},
 std::vector<LM::LIR::Type>{LM::LIR::Type::Ptr, LM::LIR::Type::I32, LM::LIR::Type::F64});
 inst.imm = 3;
 inst.result_type = LM::LIR::Type::I32;
 inst.comment = "call printf(fmt, count, val)";
 inst.loc.file = "tests/basic/hello.lm";
 inst.loc.line = 17;
 inst.loc.column = 4;
 f.instructions.push_back(inst);
 }

 // CallIndirect with no func_name, only call_args.
 {
 LIR_Inst inst(LIR_Op::CallIndirect, std::string(""),
 std::vector<Reg>{0, 1});
 inst.call_arg_types = {LM::LIR::Type::I64, LM::LIR::Type::I64};
 inst.result_type = LM::LIR::Type::Void;
 f.instructions.push_back(inst);
 }

 // MakeEnum with type_name set.
 {
 LIR_Inst inst(LIR_Op::MakeEnum, LM::LIR::Type::I64, /*dst=*/5, /*a=*/6, /*b=*/0,
 /*imm=*/7);
 inst.type_name = "Color";
 inst.comment = "color.Red(7)";
 f.instructions.push_back(inst);
 }

 // Jump with imm = label id and no func_name.
 {
 LIR_Inst inst(LIR_Op::Jump, /*dst=*/UINT32_MAX, /*a=*/UINT32_MAX,
 /*b=*/UINT32_MAX, /*imm=*/static_cast<int64_t>(f.instructions.size()+1));
 f.instructions.push_back(inst);
 }

 // Label marker (imm = label id).
 {
 LIR_Inst inst(LIR_Op::Label, /*dst=*/UINT32_MAX, /*a=*/UINT32_MAX,
 /*b=*/UINT32_MAX, /*imm=*/static_cast<int64_t>(f.instructions.size()));
 f.instructions.push_back(inst);
 }

 // Return.
 {
 LIR_Inst inst(LIR_Op::Return, /*dst=*/0);
 f.instructions.push_back(inst);
 }

 return f;
}

// Build a tiny "real" function that mixes everything.
static LIR_Function build_mixed_function() {
 LIR_Function f("mixed", /*param_count=*/1);
 f.register_count = 6;

 {
 LIR_Inst inst(LIR_Op::LoadConst, LM::LIR::Type::I64, /*dst=*/1, BOX_INT(10));
 inst.loc = {"src.lm", 1, 1};
 f.instructions.push_back(inst);
 }
 {
 LIR_Inst inst(LIR_Op::LoadConst, LM::LIR::Type::I64, /*dst=*/2, BOX_INT(20));
 inst.loc = {"src.lm", 2, 1};
 f.instructions.push_back(inst);
 }
 {
 LIR_Inst inst(LIR_Op::Add, LM::LIR::Type::I64, /*dst=*/3, /*a=*/1, /*b=*/2);
 inst.loc = {"src.lm", 3, 1};
 inst.comment = "3 = 1 + 2";
 f.instructions.push_back(inst);
 }
 {
 LIR_Inst inst(LIR_Op::Call, /*dst=*/4, std::string("print_int"),
 std::vector<Reg>{3}, std::vector<LM::LIR::Type>{LM::LIR::Type::I64});
 inst.result_type = LM::LIR::Type::Void;
 inst.loc = {"src.lm", 4, 1};
 f.instructions.push_back(inst);
 }
 {
 LIR_Inst inst(LIR_Op::Return, /*dst=*/4);
 f.instructions.push_back(inst);
 }

 return f;
}

// =============================================================================
// main
// =============================================================================
int main() {
 std::cout << "=== LIR serializer round-trip test (C17) ===\n";

 {
 using namespace LM::Memory;
 using namespace LM::Backend::Native;
 CHECK(truncate_i64(std::numeric_limits<double>::quiet_NaN())==0,"NaN integer conversion unsafe");
 CHECK(truncate_i64(std::numeric_limits<double>::infinity())==0,"infinite integer conversion unsafe");
 CHECK(truncate_i64(0x1p63)==0,"out-of-range integer conversion unsafe");
 CHECK(truncate_i64(-0x1p63)==INT64_MIN,"minimum integer conversion changed");
 auto inst = [](LIR_Op op, Reg dst = UINT32_MAX, Reg a = UINT32_MAX, Reg b = UINT32_MAX) {
     return LIR_Inst(op, LM::LIR::Type::I64, dst, a, b);
 };
 LIR_Function a("effect_a",0), b("effect_b",0);
 auto call = inst(LIR_Op::Call,0); call.func_name="effect_b"; a.instructions={call};
 call.func_name="effect_a"; b.instructions={call};
 RuntimeEffectAnalysis pure({&a,&b});
 CHECK(pure.effects(a.name)==0,"recursive pure effect inference failed to converge");
 LIR_Function external("external_signature_only",0);
 RuntimeEffectAnalysis opaque_body({&external});
 CHECK(!opaque_body.cannot_invalidate_or_publish(external.name),"signature-only function assumed pure");
 b.instructions.push_back(inst(LIR_Op::MemoryAlloc,1));
 RuntimeEffectAnalysis allocating({&a,&b});
 CHECK(allocating.effects(a.name)==AllRuntimeEffects,"recursive allocation effects lost");
 b.instructions.back()=inst(LIR_Op::CallIndirect,1);
 RuntimeEffectAnalysis indirect({&a,&b});
 CHECK(!indirect.cannot_invalidate_or_publish(a.name),"opaque call proven safe");
 b.instructions={}; b.inferred_effects.parameters={Retain};
 RuntimeEffectAnalysis retained({&a,&b});
 CHECK(!retained.cannot_invalidate_or_publish(a.name),"retention effect lost");
 LIR_Function storing("storing_alias",2);
 storing.instructions={inst(LIR_Op::FrameSetField,0,0,1)};
 RuntimeEffectAnalysis stored_alias({&storing});
 CHECK(!stored_alias.cannot_invalidate_or_publish(storing.name),"field storage assumed nonescaping without value proof");
 auto scalar_value=inst(LIR_Op::LoadConst,1); scalar_value.const_val=BOX_INT(3);
 storing.instructions.insert(storing.instructions.begin(),scalar_value);
 RuntimeEffectAnalysis stored_scalar({&storing});
 CHECK(stored_scalar.cannot_invalidate_or_publish(storing.name),"proven scalar field store treated as alias publication");

 LIR_Function scalar("scalar_promotion",1); scalar.register_count=2;
 auto constant=inst(LIR_Op::LoadConst,1); constant.const_val=BOX_INT(7);
 auto promote=inst(LIR_Op::RegionMove,UINT32_MAX,1); promote.imm=0;
 scalar.instructions={constant,promote,inst(LIR_Op::Return,UINT32_MAX,1)};
 CHECK(eliminate_proven_scalar_promotions(scalar),"proven scalar promotion retained");
 CHECK(scalar.instructions[1].op==LIR_Op::Nop,"scalar promotion not erased");
 scalar.instructions={promote,inst(LIR_Op::Return,UINT32_MAX,1)};
 CHECK(!eliminate_proven_scalar_promotions(scalar),"undefined scalar promotion erased");
 promote.a=0; scalar.instructions={promote,inst(LIR_Op::Return,UINT32_MAX,0)};
 CHECK(!eliminate_proven_scalar_promotions(scalar),"erased parameter promotion erased");
 auto conditional=inst(LIR_Op::JumpIf,UINT32_MAX,0); conditional.imm=1;
 auto jump=inst(LIR_Op::Jump); jump.imm=2;
 auto left=inst(LIR_Op::Label); left.imm=1;
 auto join=inst(LIR_Op::Label); join.imm=2;
 promote.a=1;
 scalar.instructions={conditional,constant,jump,left,inst(LIR_Op::Mov,1,0),join,promote,inst(LIR_Op::Return,UINT32_MAX,1)};
 CHECK(!eliminate_proven_scalar_promotions(scalar),"mixed CFG scalar/unknown promotion erased");
 promote.imm=999;
 scalar.instructions={constant,promote,inst(LIR_Op::Return,UINT32_MAX,1)};
 bool invalid_target_rejected=false;
 try { Optimizer optimizer(scalar); optimizer.optimize(); }
 catch (const std::exception&) { invalid_target_rejected=true; }
 CHECK(invalid_target_rejected,"scalar promotion hid an invalid region target");

 // Non-escaping managed construction removal and escape refusals
 {
 auto proof = [](LIR_Function& f) { return prove_non_escaping_managed_constructs(f); };
 LIR_Function dead_frame("dead_frame",0); dead_frame.register_count=5;
 dead_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   inst(LIR_Op::Mov,3,1),
   inst(LIR_Op::LoadConst,4),
   inst(LIR_Op::Return,UINT32_MAX,4)
 };
 CHECK(proof(dead_frame).allocations.count(0),"non-escaping frame not proven");
 CHECK(eliminate_non_escaping_managed_constructs(dead_frame),"non-escaping frame not removed");
 CHECK(dead_frame.instructions[0].op==LIR_Op::Nop,"frame allocation not erased");
 CHECK(dead_frame.instructions[1].op==LIR_Op::Nop,"frame field write not erased");
 CHECK(dead_frame.instructions[2].op==LIR_Op::Nop,"frame alias copy not erased");

 LIR_Function dead_list("dead_list",0); dead_list.register_count=5;
 dead_list.instructions={
   inst(LIR_Op::ListCreate,1),
   inst(LIR_Op::ListAppend,UINT32_MAX,1,2),
   inst(LIR_Op::LoadConst,4),
   inst(LIR_Op::Return,UINT32_MAX,4)
 };
 CHECK(proof(dead_list).allocations.count(0),"non-escaping list not proven");
 CHECK(eliminate_non_escaping_managed_constructs(dead_list),"non-escaping list not removed");

 LIR_Function ret_frame("ret_frame",0); ret_frame.register_count=5;
 ret_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   inst(LIR_Op::Return,1)
 };
 CHECK(proof(ret_frame).allocations.empty(),"returned frame treated as non-escaping");

 LIR_Function call_frame("call_frame",0); call_frame.register_count=5;
 LIR_Inst sink(LIR_Op::Call, 4, std::string("sink"), std::vector<Reg>{1});
 call_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   sink,
   inst(LIR_Op::Return,UINT32_MAX,0)
 };
 CHECK(proof(call_frame).allocations.empty(),"frame passed to call treated as non-escaping");

 LIR_Function store_frame("store_frame",0); store_frame.register_count=5;
 store_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   inst(LIR_Op::NewFrame,3),
   inst(LIR_Op::FrameSetField,3,0,1),
   inst(LIR_Op::Return,UINT32_MAX,0)
 };
 CHECK(proof(store_frame).allocations.count(0)==0,"frame stored into another object treated as non-escaping");

 LIR_Function global_frame("global_frame",0); global_frame.register_count=5;
 global_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   inst(LIR_Op::StoreGlobal,UINT32_MAX,1,UINT32_MAX),
   inst(LIR_Op::Return,UINT32_MAX,0)
 };
 CHECK(proof(global_frame).allocations.empty(),"frame stored to global treated as non-escaping");

 LIR_Function read_frame("read_frame",0); read_frame.register_count=5;
 read_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::FrameSetField,1,0,2),
   inst(LIR_Op::FrameGetField,3,1,0),
   inst(LIR_Op::Return,UINT32_MAX,3)
 };
 CHECK(proof(read_frame).allocations.empty(),"read frame treated as non-escaping");

 LIR_Function own_frame("own_frame",0); own_frame.register_count=5;
 auto own_alloc = inst(LIR_Op::NewFrame,1); own_alloc.ownership.defines={7};
 own_frame.instructions={ own_alloc, inst(LIR_Op::FrameSetField,1,0,2), inst(LIR_Op::Return,UINT32_MAX,0) };
 CHECK(proof(own_frame).allocations.empty(),"ownership-bearing construction removed");

 LIR_Function mismatch_frame("mismatch_frame",0); mismatch_frame.register_count=5;
 mismatch_frame.instructions={
   inst(LIR_Op::NewFrame,1),
   inst(LIR_Op::ListSet,1,0,2),
   inst(LIR_Op::Return,UINT32_MAX,0)
 };
 CHECK(proof(mismatch_frame).allocations.empty(),"mismatched construction write treated as safe");

 LIR_Function esc_list("esc_list",0); esc_list.register_count=5;
 LIR_Inst use_list(LIR_Op::Call, 4, std::string("sink"), std::vector<Reg>{1});
 esc_list.instructions={ inst(LIR_Op::ListCreate,1), use_list, inst(LIR_Op::Return,UINT32_MAX,0) };
 CHECK(proof(esc_list).allocations.empty(),"list passed to call treated as non-escaping");

 // Cross-block non-escaping construction and refusals
 LIR_Function diamond("diamond_frame",0); diamond.register_count=5;
 auto diamond_cond = inst(LIR_Op::LoadConst,4); diamond_cond.const_val=VAL_TRUE;
 auto diamond_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); diamond_branch.imm=2;
 auto diamond_then = inst(LIR_Op::FrameSetField,1,1,2);
 auto diamond_jump = inst(LIR_Op::Jump); diamond_jump.imm=3;
 auto diamond_else_label = inst(LIR_Op::Label); diamond_else_label.imm=2;
 auto diamond_else = inst(LIR_Op::FrameSetField,1,2,2);
 auto diamond_join_label = inst(LIR_Op::Label); diamond_join_label.imm=3;
 auto diamond_result = inst(LIR_Op::LoadConst,3); diamond_result.const_val=BOX_INT(1);
 diamond.instructions={ diamond_cond, inst(LIR_Op::NewFrame,1), diamond_branch,
                        diamond_then, diamond_jump, diamond_else_label, diamond_else,
                        diamond_join_label, diamond_result,
                        inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(diamond).allocations.count(1),"cross-block frame not proven");
 CHECK(eliminate_non_escaping_managed_constructs(diamond),"cross-block frame not removed");
 CHECK(diamond.instructions[1].op==LIR_Op::Nop,"cross-block allocation not erased");
 CHECK(diamond.instructions[3].op==LIR_Op::Nop,"then-branch write not erased");
 CHECK(diamond.instructions[6].op==LIR_Op::Nop,"else-branch write not erased");

 LIR_Function cross_list("cross_list",0); cross_list.register_count=5;
 auto cross_list_jump = inst(LIR_Op::Jump); cross_list_jump.imm=1;
 auto cross_list_label = inst(LIR_Op::Label); cross_list_label.imm=1;
 auto cross_list_result = inst(LIR_Op::LoadConst,4); cross_list_result.const_val=BOX_INT(0);
 cross_list.instructions={ inst(LIR_Op::ListCreate,1), cross_list_jump, cross_list_label,
                           inst(LIR_Op::ListAppend,UINT32_MAX,1,2), cross_list_result,
                           inst(LIR_Op::Return,UINT32_MAX,4) };
 CHECK(proof(cross_list).allocations.count(0),"cross-block list not proven");
 CHECK(eliminate_non_escaping_managed_constructs(cross_list),"cross-block list not removed");

 LIR_Function cross_return("cross_return",0); cross_return.register_count=5;
 auto cross_return_jump = inst(LIR_Op::Jump); cross_return_jump.imm=1;
 auto cross_return_label = inst(LIR_Op::Label); cross_return_label.imm=1;
 cross_return.instructions={ inst(LIR_Op::NewFrame,1), inst(LIR_Op::FrameSetField,1,0,2),
                             cross_return_jump, cross_return_label, inst(LIR_Op::Return,1) };
 CHECK(proof(cross_return).allocations.empty(),"cross-block returned frame treated as non-escaping");

 LIR_Function cross_call("cross_call",0); cross_call.register_count=5;
 auto cross_call_jump = inst(LIR_Op::Jump); cross_call_jump.imm=1;
 auto cross_call_label = inst(LIR_Op::Label); cross_call_label.imm=1;
 LIR_Inst cross_sink(LIR_Op::Call, 4, std::string("sink"), std::vector<Reg>{1});
 auto cross_call_result = inst(LIR_Op::LoadConst,3); cross_call_result.const_val=BOX_INT(0);
 cross_call.instructions={ inst(LIR_Op::NewFrame,1), inst(LIR_Op::FrameSetField,1,0,2),
                           cross_call_jump, cross_call_label, cross_sink, cross_call_result,
                           inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(cross_call).allocations.empty(),"cross-block call argument treated as non-escaping");

 LIR_Function not_dominated("not_dominated",0); not_dominated.register_count=5;
 auto nd_cond = inst(LIR_Op::LoadConst,4); nd_cond.const_val=VAL_TRUE;
 auto nd_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); nd_branch.imm=2;
 auto nd_jump = inst(LIR_Op::Jump); nd_jump.imm=3;
 auto nd_skip = inst(LIR_Op::Label); nd_skip.imm=2;
 auto nd_join = inst(LIR_Op::Label); nd_join.imm=3;
 auto nd_result = inst(LIR_Op::LoadConst,3); nd_result.const_val=BOX_INT(0);
 not_dominated.instructions={ nd_cond, nd_branch, inst(LIR_Op::NewFrame,1), nd_jump,
                              nd_skip, nd_join, inst(LIR_Op::FrameSetField,1,0,2),
                              nd_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(not_dominated).allocations.empty(),"allocation not dominating join treated as non-escaping");

 LIR_Function mixed_alias("mixed_alias",0); mixed_alias.register_count=5;
 auto ma_cond = inst(LIR_Op::LoadConst,4); ma_cond.const_val=VAL_TRUE;
 auto ma_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); ma_branch.imm=2;
 auto ma_overwrite = inst(LIR_Op::LoadConst,1); ma_overwrite.const_val=BOX_INT(5);
 auto ma_jump = inst(LIR_Op::Jump); ma_jump.imm=3;
 auto ma_then = inst(LIR_Op::Label); ma_then.imm=2;
 auto ma_join = inst(LIR_Op::Label); ma_join.imm=3;
 auto ma_result = inst(LIR_Op::LoadConst,3); ma_result.const_val=BOX_INT(0);
 mixed_alias.instructions={ ma_cond, inst(LIR_Op::NewFrame,1), ma_branch, ma_overwrite, ma_jump,
                            ma_then, ma_join, inst(LIR_Op::FrameSetField,1,0,2),
                            ma_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(mixed_alias).allocations.empty(),"conditionally overwritten alias treated as non-escaping");

 LIR_Function cross_store("cross_store",0); cross_store.register_count=5;
 auto cs_jump = inst(LIR_Op::Jump); cs_jump.imm=1;
 auto cs_label = inst(LIR_Op::Label); cs_label.imm=1;
 auto cs_result = inst(LIR_Op::LoadConst,4); cs_result.const_val=BOX_INT(0);
 cross_store.instructions={ inst(LIR_Op::NewFrame,1), inst(LIR_Op::NewFrame,3),
                            cs_jump, cs_label, inst(LIR_Op::FrameSetField,3,0,1),
                            cs_result, inst(LIR_Op::Return,UINT32_MAX,4) };
 CHECK(proof(cross_store).allocations.count(0)==0,"cross-block stored frame treated as non-escaping");

 LIR_Function loop_frame("loop_frame",0); loop_frame.register_count=5;
 auto loop_label = inst(LIR_Op::Label); loop_label.imm=1;
 auto loop_jump = inst(LIR_Op::Jump); loop_jump.imm=1;
 auto loop_result = inst(LIR_Op::LoadConst,3); loop_result.const_val=BOX_INT(0);
 loop_frame.instructions={ inst(LIR_Op::NewFrame,1), loop_label,
                           inst(LIR_Op::FrameSetField,1,0,2), loop_jump,
                           loop_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(loop_frame).allocations.empty(),"cyclic construction region treated as non-escaping");

 // Loop-body construction whose taint dies at the block boundary is removable.
 LIR_Function loop_body("loop_body",0); loop_body.register_count=6;
 auto lb_cond = inst(LIR_Op::LoadConst,4); lb_cond.const_val=BOX_INT(0);
 auto lb_entry = inst(LIR_Op::Jump); lb_entry.imm=1;
 auto lb_header = inst(LIR_Op::Label); lb_header.imm=1;
 auto lb_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); lb_branch.imm=2;
 auto lb_back = inst(LIR_Op::Jump); lb_back.imm=1;
 auto lb_exit = inst(LIR_Op::Label); lb_exit.imm=2;
 auto lb_result = inst(LIR_Op::LoadConst,3); lb_result.const_val=BOX_INT(0);
 loop_body.instructions={ lb_cond, lb_entry, lb_header, lb_branch,
                          inst(LIR_Op::NewFrame,1),
                          inst(LIR_Op::FrameSetField,1,0,2), lb_back,
                          lb_exit, lb_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(loop_body).allocations.count(4),"dead loop-body frame not proven");
 CHECK(eliminate_non_escaping_managed_constructs(loop_body),"dead loop-body frame not removed");
 CHECK(loop_body.instructions[4].op==LIR_Op::Nop,"loop-body allocation not erased");
 CHECK(loop_body.instructions[5].op==LIR_Op::Nop,"loop-body write not erased");

 // Loop-carried alias used after the back edge is refused.
 LIR_Function loop_carried("loop_carried",0); loop_carried.register_count=6;
 auto lc_cond = inst(LIR_Op::LoadConst,0); lc_cond.const_val=BOX_INT(0);
 auto lc_entry = inst(LIR_Op::Jump); lc_entry.imm=1;
 auto lc_header = inst(LIR_Op::Label); lc_header.imm=1;
 auto lc_use = inst(LIR_Op::FrameSetField,2,0,0);
 auto lc_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,0); lc_branch.imm=2;
 auto lc_alias = inst(LIR_Op::Mov,2,1);
 auto lc_back = inst(LIR_Op::Jump); lc_back.imm=1;
 auto lc_exit = inst(LIR_Op::Label); lc_exit.imm=2;
 loop_carried.instructions={ lc_cond, lc_entry, lc_header, lc_use, lc_branch,
                             inst(LIR_Op::NewFrame,1),
                             inst(LIR_Op::FrameSetField,1,0,0),
                             lc_alias, lc_back, lc_exit, inst(LIR_Op::Return,UINT32_MAX,0) };
 CHECK(proof(loop_carried).allocations.empty(),"loop-carried alias treated as non-escaping");

 // Unreachable blocks do not block removal.
 LIR_Function unreachable_use("unreachable_use",0); unreachable_use.register_count=5;
 auto ur_result = inst(LIR_Op::LoadConst,3); ur_result.const_val=BOX_INT(1);
 unreachable_use.instructions={ inst(LIR_Op::NewFrame,1),
                                 inst(LIR_Op::FrameSetField,1,0,2), ur_result,
                                 inst(LIR_Op::Return,UINT32_MAX,3),
                                 inst(LIR_Op::FrameGetField,4,1,0),
                                 inst(LIR_Op::Return,UINT32_MAX,4) };
 CHECK(proof(unreachable_use).allocations.count(0),"unreachable use blocked removal");

 // Multiple constructions in one function.
 LIR_Function multiple("multiple_constructions",0); multiple.register_count=6;
 auto mc_result = inst(LIR_Op::LoadConst,5); mc_result.const_val=BOX_INT(0);
 multiple.instructions={ inst(LIR_Op::NewFrame,1),
                         inst(LIR_Op::FrameSetField,1,0,2),
                         inst(LIR_Op::ListCreate,3),
                         inst(LIR_Op::ListAppend,UINT32_MAX,3,2),
                         mc_result, inst(LIR_Op::Return,UINT32_MAX,5) };
 {
 auto mp = proof(multiple);
 CHECK(mp.allocations.count(0) && mp.allocations.count(2),"multiple constructions not proven");
 }

 // Nested frame stored into another frame: outer removed, inner retained.
 LIR_Function nested("nested",0); nested.register_count=6;
 auto ns_result = inst(LIR_Op::LoadConst,5); ns_result.const_val=BOX_INT(0);
 nested.instructions={ inst(LIR_Op::NewFrame,1),
                       inst(LIR_Op::NewFrame,3),
                       inst(LIR_Op::FrameSetField,1,0,3), ns_result,
                       inst(LIR_Op::Return,UINT32_MAX,5) };
 {
 auto np = proof(nested);
 CHECK(np.allocations.count(0),"outer nested construction not proven");
 CHECK(np.allocations.count(1)==0,"inner nested construction removed while escaping");
 }

 // Cross-block alias chain.
 LIR_Function alias_chain("alias_chain",0); alias_chain.register_count=6;
 auto ac_jump = inst(LIR_Op::Jump); ac_jump.imm=1;
 auto ac_label = inst(LIR_Op::Label); ac_label.imm=1;
 auto ac_result = inst(LIR_Op::LoadConst,5); ac_result.const_val=BOX_INT(0);
 alias_chain.instructions={ inst(LIR_Op::NewFrame,1), inst(LIR_Op::Mov,2,1), ac_jump,
                            ac_label, inst(LIR_Op::Mov,3,2),
                            inst(LIR_Op::FrameSetField,3,0,4),
                            ac_result, inst(LIR_Op::Return,UINT32_MAX,5) };
 CHECK(proof(alias_chain).allocations.count(0),"cross-block alias chain not proven");
 CHECK(eliminate_non_escaping_managed_constructs(alias_chain),"cross-block alias chain not removed");

 // Partial overwrite on one path refuses removal.
 LIR_Function partial_overwrite("partial_overwrite",0); partial_overwrite.register_count=6;
 auto po_cond = inst(LIR_Op::LoadConst,4); po_cond.const_val=VAL_TRUE;
 auto po_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); po_branch.imm=2;
 auto po_overwrite = inst(LIR_Op::LoadConst,2); po_overwrite.const_val=BOX_INT(5);
 auto po_jump = inst(LIR_Op::Jump); po_jump.imm=3;
 auto po_then = inst(LIR_Op::Label); po_then.imm=2;
 auto po_join = inst(LIR_Op::Label); po_join.imm=3;
 auto po_result = inst(LIR_Op::LoadConst,3); po_result.const_val=BOX_INT(0);
 partial_overwrite.instructions={ po_cond, inst(LIR_Op::NewFrame,1), inst(LIR_Op::Mov,2,1),
                                   po_branch, po_overwrite, po_jump, po_then, po_join,
                                   inst(LIR_Op::FrameSetField,2,0,0), po_result,
                                   inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(partial_overwrite).allocations.empty(),"partial overwrite treated as non-escaping");

 // Overwrite on every path before use: construction is dead.
 LIR_Function full_overwrite("full_overwrite",0); full_overwrite.register_count=4;
 auto fo_new = inst(LIR_Op::LoadConst,1); fo_new.const_val=BOX_INT(5);
 auto fo_result = inst(LIR_Op::LoadConst,3); fo_result.const_val=BOX_INT(0);
 full_overwrite.instructions={ inst(LIR_Op::NewFrame,1), fo_new, fo_result,
                                inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(full_overwrite).allocations.count(0),"fully overwritten construction not proven");

 // Branches with different escape behavior refuse removal.
 LIR_Function branch_escape("branch_escape",0); branch_escape.register_count=6;
 auto be_cond = inst(LIR_Op::LoadConst,4); be_cond.const_val=VAL_TRUE;
 auto be_branch = inst(LIR_Op::JumpIfFalse,UINT32_MAX,4); be_branch.imm=2;
 auto be_jump = inst(LIR_Op::Jump); be_jump.imm=3;
 auto be_else = inst(LIR_Op::Label); be_else.imm=2;
 auto be_join = inst(LIR_Op::Label); be_join.imm=3;
 auto be_result = inst(LIR_Op::LoadConst,3); be_result.const_val=BOX_INT(0);
 branch_escape.instructions={ be_cond, inst(LIR_Op::NewFrame,1), be_branch,
                               inst(LIR_Op::FrameSetField,1,0,2), be_jump,
                               be_else, inst(LIR_Op::Return,1), be_join,
                               be_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(branch_escape).allocations.empty(),"escaping branch treated as non-escaping");

 // Cross-block field read refuses removal.
 LIR_Function cross_read("cross_read",0); cross_read.register_count=6;
 auto cr_jump = inst(LIR_Op::Jump); cr_jump.imm=1;
 auto cr_label = inst(LIR_Op::Label); cr_label.imm=1;
 cross_read.instructions={ inst(LIR_Op::NewFrame,1),
                           inst(LIR_Op::FrameSetField,1,0,2), cr_jump, cr_label,
                           inst(LIR_Op::FrameGetField,3,1,0),
                           inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(cross_read).allocations.empty(),"cross-block field read treated as non-escaping");

 // Ownership-bearing construction write refuses removal.
 LIR_Function owned_write("owned_write",0); owned_write.register_count=6;
 auto ow_jump = inst(LIR_Op::Jump); ow_jump.imm=1;
 auto ow_label = inst(LIR_Op::Label); ow_label.imm=1;
 auto ow_store = inst(LIR_Op::FrameSetField,1,0,2);
 ow_store.ownership.reads={11};
 auto ow_result = inst(LIR_Op::LoadConst,3); ow_result.const_val=BOX_INT(0);
 owned_write.instructions={ inst(LIR_Op::NewFrame,1), ow_jump, ow_label, ow_store,
                             ow_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(owned_write).allocations.empty(),"ownership-bearing write treated as non-escaping");

 // Cross-block store to a global refuses removal.
 LIR_Function cross_global("cross_global",0); cross_global.register_count=6;
 auto cg_jump = inst(LIR_Op::Jump); cg_jump.imm=1;
 auto cg_label = inst(LIR_Op::Label); cg_label.imm=1;
 auto cg_result = inst(LIR_Op::LoadConst,3); cg_result.const_val=BOX_INT(0);
 cross_global.instructions={ inst(LIR_Op::NewFrame,1),
                             inst(LIR_Op::FrameSetField,1,0,2), cg_jump, cg_label,
                             inst(LIR_Op::StoreGlobal,UINT32_MAX,1,UINT32_MAX),
                             cg_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(cross_global).allocations.empty(),"cross-block global store treated as non-escaping");

 // Cross-block store into a container refuses removal of the stored frame.
 LIR_Function cross_container("cross_container",0); cross_container.register_count=6;
 auto cc_jump = inst(LIR_Op::Jump); cc_jump.imm=1;
 auto cc_label = inst(LIR_Op::Label); cc_label.imm=1;
 auto cc_result = inst(LIR_Op::LoadConst,3); cc_result.const_val=BOX_INT(0);
 cross_container.instructions={ inst(LIR_Op::NewFrame,1), inst(LIR_Op::ListCreate,2),
                                cc_jump, cc_label,
                                inst(LIR_Op::ListAppend,UINT32_MAX,2,1),
                                cc_result, inst(LIR_Op::Return,UINT32_MAX,3) };
 CHECK(proof(cross_container).allocations.count(0)==0,"cross-block stored frame treated as non-escaping");

 // Dead pure field-value producers are removed; helper calls are kept.
 LIR_Function dead_producer("dead_producer",0); dead_producer.register_count=8;
 LIR_Inst helper(LIR_Op::Call, 7, std::string("helper"), std::vector<Reg>{});
 auto dp_seven = inst(LIR_Op::LoadConst,5); dp_seven.const_val=BOX_INT(7);
 auto dp_two = inst(LIR_Op::LoadConst,3); dp_two.const_val=BOX_INT(2);
 auto dp_mul = inst(LIR_Op::Mul,4,5,3);
 auto dp_result = inst(LIR_Op::LoadConst,6); dp_result.const_val=BOX_INT(1);
 dead_producer.instructions={ dp_seven, dp_two, dp_mul, inst(LIR_Op::NewFrame,1),
                              inst(LIR_Op::FrameSetField,1,0,4), helper, dp_result,
                              inst(LIR_Op::Return,UINT32_MAX,6) };
 CHECK(eliminate_non_escaping_managed_constructs(dead_producer),"dead producer construction not removed");
 CHECK(dead_producer.instructions[0].op==LIR_Op::Nop,"dead constant producer kept");
 CHECK(dead_producer.instructions[2].op==LIR_Op::Nop,"dead multiply producer kept");
 CHECK(dead_producer.instructions[3].op==LIR_Op::Nop,"frame allocation kept");
 CHECK(dead_producer.instructions[4].op==LIR_Op::Nop,"frame write kept");
 CHECK(dead_producer.instructions[5].op==LIR_Op::Call,"helper call was removed");
 }

 LIR_Function frame("frame_view",0); frame.register_count=3;
 frame.instructions={inst(LIR_Op::NewFrame,0),inst(LIR_Op::FrameGetField,1,0,1),inst(LIR_Op::FrameGetField,2,0,0)};
 RuntimeEffectAnalysis frame_effects({&frame});
 CHECK(prove_frame_views(frame,{&frame},frame_effects).cached.count(2),"fresh frame view not reused");
 frame.instructions.insert(frame.instructions.begin()+2,inst(LIR_Op::FrameSetField,0,0,1));
 CHECK(prove_frame_views(frame,{&frame},frame_effects).cached.empty(),"frame mutation barrier ignored");
 frame.instructions.erase(frame.instructions.begin()+2);
 frame.instructions.erase(frame.instructions.begin()); frame.param_count=1;
 CHECK(prove_frame_views(frame,{&frame},frame_effects).cached.empty(),"borrowed frame assumed unpublished");

 LIR_Function slice("slice_proof",4); slice.register_count=6;
 auto substring=inst(LIR_Op::CallBuiltin,4); substring.func_name="_builtin_substring"; substring.call_args={0,1,2};
 slice.instructions={substring,inst(LIR_Op::CmpEQ,5,4,3),inst(LIR_Op::Return,UINT32_MAX,5)};
 CHECK(prove_substring_comparisons(slice).count(0),"substring comparison not fused");
 slice.instructions[0].ownership.consumes={1};
 CHECK(prove_substring_comparisons(slice).empty(),"substring ownership transition eliminated");
 slice.instructions[0].ownership.consumes.clear();
 slice.instructions.push_back(inst(LIR_Op::Return,UINT32_MAX,4));
 CHECK(prove_substring_comparisons(slice).empty(),"escaped substring eliminated");
 slice.instructions.pop_back(); slice.instructions.insert(slice.instructions.begin()+1,inst(LIR_Op::CallIndirect,5));
 CHECK(prove_substring_comparisons(slice).empty(),"substring call barrier ignored");
 }

 {
 auto fn = std::make_shared<LIRFunction>("registration_memory_contract",
     std::vector<LIRParameter>{{"owner", LM::LIR::Type::Ptr}}, LM::LIR::Type::Ptr, nullptr);
 fn->register_count_ = 7;
 fn->memory_effects_.parameters = {LM::Memory::Ownership::ReadBorrow};
 fn->memory_effects_.result = LM::Memory::Ownership::ReadBorrow;
 fn->memory_effects_.borrowed_parameter = 0;
 LIRFunctionManager::getInstance().registerFunction(fn);
 auto* registered = FunctionRegistry::getInstance().getFunction(fn->getName());
 CHECK(registered != nullptr, "function registration missing");
 if (registered) {
 CHECK(registered->register_count == 7, "registration lost register count");
 CHECK(registered->memory_effects.parameters == fn->memory_effects_.parameters, "registration lost parameter effects");
 CHECK(registered->memory_effects.borrowed_parameter == 0, "registration lost alias provenance");
 }

 }
 {
 int64_t memory=0;
 LIR_Function f("alias_probe",0); f.register_count=5;
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,0,make_i64(reinterpret_cast<uintptr_t>(&memory)));
 f.instructions.emplace_back(LIR_Op::Mov,LM::LIR::Type::I64,1,0,UINT32_MAX);
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,2,make_i64(1));
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,3,make_i64(2));
 f.instructions.emplace_back(LIR_Op::MemoryStore,LM::LIR::Type::Void,UINT32_MAX,0,2,6);
 f.instructions.emplace_back(LIR_Op::MemoryStore,LM::LIR::Type::Void,UINT32_MAX,1,3,6);
 f.instructions.emplace_back(LIR_Op::MemoryLoad,LM::LIR::Type::I64,4,0,UINT32_MAX,6);
 LIR_Inst store(LIR_Op::StoreGlobal,LM::LIR::Type::Void,UINT32_MAX,4,UINT32_MAX); store.func_name="result";f.instructions.push_back(store);
 f.instructions.emplace_back(LIR_Op::Return,LM::LIR::Type::I64,UINT32_MAX,4,UINT32_MAX);
 LM::Backend::VM::Register::RegisterVM vm;
 vm.execute(f);
 CHECK(as_i64(vm.get_global("result")) == 2, "optimizer_alias baseline result");
 vm.reset();
 Optimizer optimizer(f);
 CHECK(!optimizer.redundant_memory_elimination(), "unsafe pass remains quarantined");
 vm.execute(f);
 CHECK(as_i64(vm.get_global("result")) == 2, "optimizer_alias changed observable output");
 }
 {
 int64_t memory=0;
 LIR_Function f("alias_probe",0); f.register_count=5;
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,0,make_i64(reinterpret_cast<uintptr_t>(&memory)));
 f.register_count=6;
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,1,make_i64(0));
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,2,make_i64(2));
 f.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,3,make_i64(1));
 f.instructions.emplace_back(LIR_Op::Label,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,4);
 f.instructions.emplace_back(LIR_Op::CmpLT,LM::LIR::Type::Bool,4,1,2);
 f.instructions.emplace_back(LIR_Op::JumpIfFalse,LM::LIR::Type::Void,UINT32_MAX,4,UINT32_MAX,12);
 f.instructions.emplace_back(LIR_Op::MemoryStore,LM::LIR::Type::Void,UINT32_MAX,0,1,6);
 f.instructions.emplace_back(LIR_Op::MemoryLoad,LM::LIR::Type::I64,5,0,UINT32_MAX,6);
 LIR_Inst store(LIR_Op::StoreGlobal,LM::LIR::Type::Void,UINT32_MAX,5,UINT32_MAX);store.func_name="result";f.instructions.push_back(store);
 f.instructions.emplace_back(LIR_Op::Add,LM::LIR::Type::I64,1,1,3);
 f.instructions.emplace_back(LIR_Op::Jump,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,4);
 f.instructions.emplace_back(LIR_Op::Label,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,12);
 f.instructions.emplace_back(LIR_Op::Return,LM::LIR::Type::I64,UINT32_MAX,5,UINT32_MAX);
 LM::Backend::VM::Register::RegisterVM vm;
 vm.execute(f);
 CHECK(as_i64(vm.get_global("result")) == 1, "optimizer_licm baseline result");
 vm.reset();
 Optimizer optimizer(f);
 CHECK(!optimizer.loop_invariant_code_motion(), "unsafe pass remains quarantined");
 vm.execute(f);
 CHECK(as_i64(vm.get_global("result")) == 1, "optimizer_licm changed observable output");
 }
 {
 for (int failure = 0; failure < 3; ++failure) {
 LIR_Function region("invalid_region_exit", 0);
 region.register_count = 1;
 if (failure != 0) region.instructions.emplace_back(LIR_Op::RegionEnter, 0, 0, 0, 17);
 if (failure != 1) region.instructions.emplace_back(LIR_Op::RegionExit, 0, 0, 0, failure == 2 ? 18 : 17);
 region.instructions.emplace_back(LIR_Op::Ret, LM::LIR::Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX);
 std::vector<std::string> errors;
 CHECK(!Verifier::verify_memory_regions(region, errors), "invalid region cleanup accepted");
 }
 LIR_Function balanced("balanced_regions", 0);
 balanced.instructions.emplace_back(LIR_Op::RegionEnter, 0, 0, 0, 17);
 balanced.instructions.emplace_back(LIR_Op::RegionExit, 0, 0, 0, 17);
 balanced.instructions.emplace_back(LIR_Op::Ret, LM::LIR::Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX);
 std::vector<std::string> errors;
 CHECK(Verifier::verify_memory_regions(balanced, errors), "balanced regions rejected");
 LIR_Function branching("numeric_branch_regions", 0);
 branching.register_count = 1;
 branching.instructions.emplace_back(LIR_Op::LoadConst, LM::LIR::Type::Bool, 0, VAL_TRUE);
 branching.instructions.emplace_back(LIR_Op::RegionEnter, 0, 0, 0, 17);
 branching.instructions.emplace_back(LIR_Op::JumpIfFalse, LM::LIR::Type::Void, UINT32_MAX, 0, UINT32_MAX, 5);
 branching.instructions.emplace_back(LIR_Op::RegionExit, 0, 0, 0, 17);
 branching.instructions.emplace_back(LIR_Op::Jump, LM::LIR::Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX, 6);
 branching.instructions.emplace_back(LIR_Op::RegionExit, 0, 0, 0, 17);
 branching.instructions.emplace_back(LIR_Op::Ret, LM::LIR::Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX);
 errors.clear();
 CHECK(Verifier::verify_memory_regions(branching, errors), "numeric CFG successors lost");
 branching.instructions[5] = LIR_Inst(LIR_Op::Nop);
 errors.clear();
 CHECK(!Verifier::verify_memory_regions(branching, errors), "cleanup bypass at CFG join accepted");
 bool registration_rejected = false;
 try { FunctionRegistry::getInstance().registerFunction(branching.name, std::make_unique<LIR_Function>(branching)); }
 catch (const std::exception&) { registration_rejected = true; }
 CHECK(registration_rejected, "registration bypassed region verification");
 }
 {
 LIR_Function contract("memory_contract", 1);
 contract.register_count = 3;
 contract.memory_effects.parameters = {LM::Memory::Ownership::ReadBorrow};
 contract.memory_effects.result = LM::Memory::Ownership::ReadBorrow;
 contract.memory_effects.borrowed_parameter = 0;
 LIR_Inst call(LIR_Op::Call, 1, "borrowed", std::vector<Reg>{0});
 call.call_arg_ownership = {LM::Memory::Ownership::ReadBorrow};
 contract.instructions.push_back(call);
 auto encoded = Serializer::serialize(contract);
 auto decoded = Serializer::deserialize(encoded);
 CHECK(decoded.memory_effects.parameters == contract.memory_effects.parameters, "parameter effects lost");
 CHECK(decoded.memory_effects.result == contract.memory_effects.result, "return effect lost");
 CHECK(decoded.memory_effects.borrowed_parameter == 0, "borrow origin lost");
 CHECK(decoded.instructions[0].call_arg_ownership == call.call_arg_ownership, "call effects lost");
 encoded.push_back(0);
 bool threw = false;
 try { (void)Serializer::deserialize(encoded); } catch (const std::exception&) { threw = true; }
 CHECK(threw, "trailing bytes accepted");
 }
 {
 for (int malformed = 0; malformed < 3; ++malformed) {
 LIR_Function invalid("invalid_capability", 0); invalid.register_count = 2;
 LIR_Inst ref(LIR_Op::RefCreate, LM::LIR::Type::U64, 1, 0, UINT32_MAX);
 if (malformed == 0) ref.imm = 4; // Bits 0/1 encode writable/nullable; all others are invalid.
 if (malformed == 1) ref.result_type = LM::LIR::Type::F64;
 if (malformed == 2) ref.dst = UINT32_MAX;
 invalid.instructions.push_back(ref);
 bool rejected = false;
 try { (void)Serializer::deserialize(Serializer::serialize(invalid)); }
 catch (const std::exception&) { rejected = true; }
 CHECK(rejected, "malformed capability accepted from precompiled LIR");
 }
 }
 // --- Test 1: empty function round-trips -------------------------------
 {
 LIR_Function empty("empty", 0);
 auto buf = Serializer::serialize(empty);
 CHECK(!buf.empty(), "serialize(empty) returned empty buffer");
 CHECK(buf.size() >= 5, "serialize(empty) too small for header");
 CHECK(std::memcmp(buf.data(), "LIR1", 4) == 0,
 "serialize(empty) missing 'LIR1' magic");
 CHECK(buf[4] == 4, "serialize(empty) wrong version byte");
 auto back = Serializer::deserialize(buf);
 CHECK(functions_equal(empty, back),
 "empty function did not round-trip");
 }

 // --- Test 2: const_val zoo (every ConstTag variant) -------------------
 {
 auto f = build_const_val_function();
 auto buf = Serializer::serialize(f);
 CHECK(!buf.empty(), "serialize(const_zoo) returned empty buffer");
 auto back = Serializer::deserialize(buf);
 CHECK(functions_equal(f, back),
 "const_val zoo function did not round-trip");
 }

 // --- Test 3: metadata (func_name / type_name / call_args / loc / ...) -
 {
 auto f = build_metadata_function();
 auto buf = Serializer::serialize(f);
 CHECK(!buf.empty(), "serialize(meta_func) returned empty buffer");
 auto back = Serializer::deserialize(buf);
 CHECK(functions_equal(f, back),
 "metadata function did not round-trip");
 }

 // --- Test 4: mixed function (realistic shape) -------------------------
 {
 auto f = build_mixed_function();
 auto buf = Serializer::serialize(f);
 CHECK(!buf.empty(), "serialize(mixed) returned empty buffer");
 auto back = Serializer::deserialize(buf);
 CHECK(functions_equal(f, back),
 "mixed function did not round-trip");
 }

 // --- Test 5: deserialize rejects bad magic ----------------------------
 {
 std::vector<uint8_t> bad = {'B', 'A', 'D', '!', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
 bool threw = false;
 try {
 (void)Serializer::deserialize(bad);
 } catch (const std::runtime_error&) {
 threw = true;
 }
 CHECK(threw, "deserialize(bad magic) should throw");
 }

 // --- Test 6: deserialize rejects bad version --------------------------
 {
 LIR_Function empty("v", 0);
 auto buf = Serializer::serialize(empty);
 buf[4] = 99; // bad version
 bool threw = false;
 try {
 (void)Serializer::deserialize(buf);
 } catch (const std::runtime_error&) {
 threw = true;
 }
 CHECK(threw, "deserialize(bad version) should throw");
 }

 // --- Test 7: deserialize rejects truncated buffer ---------------------
 {
 LIR_Function f("trunc", 0);
 f.register_count = 1;
 f.instructions.push_back(LIR_Inst(LIR_Op::Nop));
 auto buf = Serializer::serialize(f);
 // Truncate to just past the header.
 buf.resize(5 + 4 + 4 + 4 + 4);
 bool threw = false;
 try {
 (void)Serializer::deserialize(buf);
 } catch (const std::runtime_error&) {
 threw = true;
 }
 CHECK(threw, "deserialize(truncated buffer) should throw");
 }

 // --- Test 8: round-trip preserves call_arg_types ordering -------------
 {
 LIR_Function f("argtypes", 0);
 f.register_count = 3;
 LIR_Inst inst(LIR_Op::Call, /*dst=*/0, std::string("fn"),
 std::vector<Reg>{1, 2},
 std::vector<LM::LIR::Type>{LM::LIR::Type::F32, LM::LIR::Type::Bool, LM::LIR::Type::U8});
 f.instructions.push_back(inst);
 auto buf = Serializer::serialize(f);
 auto back = Serializer::deserialize(buf);
 const auto& back_inst = back.instructions.at(0);
 CHECK(back_inst.call_arg_types.size() == 3,
 "call_arg_types count lost in round-trip");
 if (back_inst.call_arg_types.size() == 3) {
 CHECK(back_inst.call_arg_types[0] == LM::LIR::Type::F32,
 "call_arg_types[0] lost");
 CHECK(back_inst.call_arg_types[1] == LM::LIR::Type::Bool,
 "call_arg_types[1] lost");
 CHECK(back_inst.call_arg_types[2] == LM::LIR::Type::U8,
 "call_arg_types[2] lost");
 }
 }

 // --- Test 9: metrics & OptimizationReport unit test ---------------------
 {
 LIR_Function f("opt_test", 0);
 f.register_count = 5;

 // Inst 0: LoadConst 10 -> r0
 f.instructions.push_back(LIR_Inst(LIR_Op::LoadConst, LM::LIR::Type::I64, 0, BOX_INT(10)));
 // Inst 1: LoadConst 20 -> r1
 f.instructions.push_back(LIR_Inst(LIR_Op::LoadConst, LM::LIR::Type::I64, 1, BOX_INT(20)));
 // Inst 2: Add r0, r1 -> r2
 f.instructions.push_back(LIR_Inst(LIR_Op::Add, LM::LIR::Type::I64, 2, 0, 1));
 // Inst 3: LoadConst 0 -> r3
 f.instructions.push_back(LIR_Inst(LIR_Op::LoadConst, LM::LIR::Type::I64, 3, BOX_INT(0)));
 // Inst 4: Add r2, r3 -> r4 (Strength reduction: x + 0 -> x)
 f.instructions.push_back(LIR_Inst(LIR_Op::Add, LM::LIR::Type::I64, 4, 2, 3));
 // Inst 5: Ret r4
 f.instructions.push_back(LIR_Inst(LIR_Op::Ret, 4));

 size_t initial_mem_ops = MetricsCollector::count_memory_ops(f);
 size_t initial_inst_count = f.instructions.size();
 CHECK(initial_inst_count == 6, "Initial instruction count should be 6");
 CHECK(initial_mem_ops == 0, "Initial memory ops should be 0");

 Optimizer opt(f);
 bool opt_res = opt.optimize();
 CHECK(opt_res, "Optimizer should optimize test function");

 const auto& report = opt.get_report();
 CHECK(report.initial_instructions == initial_inst_count, "Report initial instructions baseline must be immutable");
 CHECK(report.final_instructions < report.initial_instructions, "Report final instructions should be less than initial");
 CHECK(report.passes.size() > 0, "Report should contain recorded pass records");
 }

 {
 // Gate B facts must survive serialization and manager registration.
 LIR_Function facts("ownership_metadata", 1); facts.register_count = 2;
 facts.ownership_parameters = {100}; facts.inferred_effects.parameters = {LM::Memory::Read | LM::Memory::Retain};
 facts.inferred_effects.return_projections = {0};
 LIR_Inst marker(LIR_Op::Nop); marker.ownership.reads = {100}; marker.ownership.defines = {101}; marker.ownership.aliases = {{101,100}};
 facts.instructions.push_back(marker);
 facts.instructions.emplace_back(LIR_Op::Ret, LM::LIR::Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX);
 LM::Memory::NodeOwnership provenance; provenance.binding = 101; provenance.managed = true; provenance.origins = {200};
 facts.ownership_provenance[1] = provenance;
 auto decoded = Serializer::deserialize(Serializer::serialize(facts));
 CHECK(decoded.inferred_effects == facts.inferred_effects, "semantic effects lost in serialization");
 CHECK(decoded.ownership_parameters == facts.ownership_parameters, "binding identities lost in serialization");
 CHECK(decoded.instructions[0].ownership == marker.ownership, "ownership events lost in serialization");
 CHECK(decoded.ownership_provenance.at(1).origins == provenance.origins, "allocation provenance lost in serialization");
 FunctionRegistry::getInstance().registerFunction(decoded.name, std::make_unique<LIR_Function>(decoded));
 CHECK(FunctionRegistry::getInstance().getFunction(decoded.name)->inferred_effects == facts.inferred_effects, "registration lost inferred effects");
 }
 {
 // A released, moved, expired, or read-only reference cannot satisfy a
 // statically contradicted validity obligation, including after deserialization.
 for (int failure = 0; failure < 6; ++failure) {
 LIR_Function invalid("invalid_reference_flow",0); invalid.register_count = 4;
 invalid.instructions.emplace_back(LIR_Op::RegionEnter,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,1);
 invalid.instructions.emplace_back(LIR_Op::ListCreate,LM::LIR::Type::Ptr,0,UINT32_MAX,UINT32_MAX);
 invalid.instructions.emplace_back(LIR_Op::RefCreate,LM::LIR::Type::U64,1,0,UINT32_MAX,failure==5 ? 2 : 0);
 if (failure == 0) invalid.instructions.emplace_back(LIR_Op::RefRelease,LM::LIR::Type::Void,UINT32_MAX,1,UINT32_MAX);
 if (failure == 1 || failure == 4) invalid.instructions.emplace_back(LIR_Op::RefMove,LM::LIR::Type::U64,2,1,UINT32_MAX,0);
 if (failure == 2) invalid.instructions.emplace_back(LIR_Op::RegionExit,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,1);
 invalid.instructions.emplace_back(LIR_Op::RefResolve,LM::LIR::Type::Ptr,3,failure==4 ? 2 : 1,UINT32_MAX,failure==5 ? 3 : failure>=3 ? 1 : 0);
 if (failure != 2) invalid.instructions.emplace_back(LIR_Op::RegionExit,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,1);
 invalid.instructions.emplace_back(LIR_Op::Ret,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX);
 std::vector<std::string> errors;
 CHECK(!Verifier::verify_ownership(invalid,errors),"invalid reference dataflow accepted");
 bool rejected = false;
 try { (void)Serializer::deserialize(Serializer::serialize(invalid)); } catch(const std::exception&) {rejected=true;}
 CHECK(rejected,"deserialization bypassed reference/lifetime verification");
 }
 }
 // Read resolution must never authorize subsequent writes, even for a
 // writable token and after a pointer copy or serialization.
 for (auto operation : {LIR_Op::FrameSetField, LIR_Op::FrameSetFieldAtomic,
                         LIR_Op::FrameFieldAtomicAdd, LIR_Op::ListSet, LIR_Op::ListAppend, LIR_Op::Call}) {
 for (bool writable : {false, true}) {
 LIR_Function permissions("resolved_pointer_permissions",0); permissions.register_count=5;
 permissions.instructions.emplace_back(LIR_Op::ListCreate,LM::LIR::Type::Ptr,0,UINT32_MAX,UINT32_MAX);
 permissions.instructions.emplace_back(LIR_Op::LoadConst,LM::LIR::Type::I64,4,make_i64(1));
 permissions.instructions.emplace_back(LIR_Op::RefCreate,LM::LIR::Type::U64,1,0,UINT32_MAX,1);
 permissions.instructions.emplace_back(LIR_Op::RefResolve,LM::LIR::Type::Ptr,2,1,UINT32_MAX,writable?1:0);
 permissions.instructions.emplace_back(LIR_Op::Mov,LM::LIR::Type::Ptr,3,2,UINT32_MAX);
 if(operation==LIR_Op::ListAppend) permissions.instructions.emplace_back(operation,LM::LIR::Type::Void,UINT32_MAX,3,4);
 else if(operation==LIR_Op::Call){
     LIR_Inst mutation(LIR_Op::Call,"mutable_callee",std::vector<Reg>{3});
     mutation.call_arg_ownership={LM::Memory::Ownership::WriteBorrow};permissions.instructions.push_back(mutation);
 } else permissions.instructions.emplace_back(operation,LM::LIR::Type::Void,3,0,4);
 permissions.instructions.emplace_back(LIR_Op::Ret,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX);
 std::vector<std::string> errors;
 CHECK(Verifier::verify_ownership(permissions,errors)==writable,"resolved pointer write permission lost");
 bool accepted=true;try{(void)Serializer::deserialize(Serializer::serialize(permissions));}catch(const std::exception&){accepted=false;}
 CHECK(accepted==writable,"serialized pointer write permission lost");
 }}
 // Sparse reference facts must retain all future reads, including stores and
 // reads whose results are unused. Only overwritten/dead facts may disappear.
 for (int variant = 0; variant < 5; ++variant) {
 LIR_Function joined("reference_live_join", 1); joined.register_count = 6;
 auto emit = [&](LIR_Op op, LM::LIR::Type type, Reg dst, Reg a, Reg b, int64_t imm=0) {
     joined.instructions.emplace_back(op,type,dst,a,b,imm);
 };
 emit(LIR_Op::RegionEnter,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,1);
 emit(LIR_Op::ListCreate,LM::LIR::Type::Ptr,1,UINT32_MAX,UINT32_MAX);
 emit(LIR_Op::RefCreate,LM::LIR::Type::U64,2,1,UINT32_MAX);
 if (variant==2) {
     emit(LIR_Op::RefResolve,LM::LIR::Type::Ptr,4,2,UINT32_MAX);
     emit(LIR_Op::Mov,LM::LIR::Type::Ptr,5,4,UINT32_MAX);
 }
 emit(LIR_Op::JumpIfFalse,LM::LIR::Type::Void,UINT32_MAX,0,UINT32_MAX,11);
 if (variant==1 || variant==2 || variant==4)
     emit(LIR_Op::RefRelease,LM::LIR::Type::Void,UINT32_MAX,2,UINT32_MAX);
 emit(LIR_Op::Jump,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,12);
 emit(LIR_Op::Label,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,11);
 emit(LIR_Op::Nop,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX);
 emit(LIR_Op::Label,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,12);
 if (variant==4) emit(LIR_Op::RefCreate,LM::LIR::Type::U64,2,1,UINT32_MAX,1);
 if (variant==2) emit(LIR_Op::FrameSetField,LM::LIR::Type::Void,5,UINT32_MAX,0);
 else emit(LIR_Op::RefResolve,LM::LIR::Type::Ptr,4,2,UINT32_MAX,variant>=3 ? 1 : 0);
 emit(LIR_Op::RegionExit,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX,1);
 emit(LIR_Op::Ret,LM::LIR::Type::Void,UINT32_MAX,UINT32_MAX,UINT32_MAX);
 std::map<int64_t,size_t> labels;
 for (size_t index=0; index<joined.instructions.size(); ++index)
     if (joined.instructions[index].op==LIR_Op::Label) labels[joined.instructions[index].imm]=index;
 for (auto& inst : joined.instructions)
     if (inst.op==LIR_Op::Label || inst.op==LIR_Op::Jump || inst.op==LIR_Op::JumpIfFalse) inst.imm=labels.at(inst.imm);
 std::vector<std::string> errors;
 CHECK(Verifier::verify_memory_regions(joined,errors),"reference liveness fixture has invalid region/CFG structure");
 errors.clear();
 CHECK(Verifier::verify_ownership(joined,errors)==(variant==0 || variant==4),"sparse reference join lost a validity or permission obligation");
 bool restored = true;
 try { (void)Serializer::deserialize(Serializer::serialize(joined)); } catch(const std::exception& e) {restored=false; if(variant==0 || variant==4) std::cerr << e.what() << "\n";}
 CHECK(restored==(variant==0 || variant==4),"restored reference join changed verification");
 }
 if (g_failures == 0) {
 std::cout << "\nALL CHECKS PASSED [x]\n";
 return 0;
 }
 std::cout << "\n" << g_failures << " CHECK(S) FAILED [ ]\n";
 return 1;
}

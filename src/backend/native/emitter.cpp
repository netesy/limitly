#include "emitter.hh"
#include "abi.hh"
#include "scalar_lowering.hh"
#include "aggregate_lowering.hh"
#include "frame_lowering.hh"
#include "string_lowering.hh"
#include "direct_operations.hh"
#include "process_arguments.hh"
#include "memory/region_analysis.hh"
#include "lir/builtin_callable.hh"
#include "backend/vm/vm_list.hh"
#include "backend/vm/vm_dict.hh"
#include "backend/vm/vm_tuple.hh"
#include <cstddef>
#include "backend/vm/vm_runtime.hh"
#include "backend/vm/vm_string.hh"
#include "backend/vm/vm_value.hh"
#include "lir/builtin_functions.hh"
#include "lir/function_registry.hh"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#include <process.h>
#endif

namespace LM::Backend::Native {
namespace {
std::string quote(const std::string &text) {
  std::ostringstream out;
  out << '"';
  for (unsigned char c : text) {
    if (c >= 32 && c <= 126 && c != '"' && c != '\\')
      out << c;
    else
      out << '\\' << std::oct << std::setw(3) << std::setfill('0')
          << static_cast<unsigned>(c) << std::dec;
  }
  return out.str() + '"';
}
[[maybe_unused]] std::string shell_quote(const std::string &text) {
  std::string result = "'";
  for (char c : text)
    result += c == '\'' ? "'\\''" : std::string(1, c);
  return result + "'";
}
struct Emitter {
  std::ostringstream out;
  std::unordered_map<std::string, size_t> names;
  std::vector<const LIR::LIR_Function *> functions;
  std::unordered_set<size_t> reference_functions;
  std::unordered_map<size_t, std::unordered_set<LIR::Reg>> pair_factories;
  std::unique_ptr<Memory::RuntimeEffectAnalysis> runtime_effects;
  std::string raw(uint32_t r) {
    return r == UINT32_MAX ? "N(2ULL)" : "r[" + std::to_string(r) + "]";
  }
  std::string reg(uint32_t r) {
    return r == UINT32_MAX ? "2ULL" : raw(r) + ".boxed(api,ctx)";
  }
  std::string index(uint32_t r) {
    return "(" + raw(r) + ".small()?" + raw(r) + ".integer():api->read_int(" + reg(r) + "))";
  }
  std::string direct_builtin(const LIR::LIR_Inst& inst) {
    const auto& name = inst.func_name;
    std::string field;
    size_t count = 2;
    if (name == "len" && inst.call_args.size() == 1)
      return "native_length(api,ctx," + reg(inst.call_args[0]) + ")";
    if (name == "_builtin_string_contains") field = "string_contains";
    else if (name == "_builtin_string_starts_with") field = "string_starts_with";
    else if (name == "_builtin_string_ends_with") field = "string_ends_with";
    else if (name == "_builtin_string_index_of") field = "string_index_of";
    else if (name == "_builtin_string_byte_at") field = "string_byte_at";
    else if (name == "_builtin_string_byte_len") { field = "string_byte_length"; count = 1; }
    else return {};
    if (inst.call_args.size() != count) return {};
    auto result = "ops->" + field + "(" + reg(inst.call_args[0]);
    if (count == 2) result += "," + (field == "string_byte_at" ? index(inst.call_args[1]) : reg(inst.call_args[1]));
    return result + ")";
  }
  std::string integer(int64_t i) {
    if (fits_smi_i64(i)) return std::to_string(BOX_INT(i)) + "ULL";
    return "api->integer(" + std::to_string(i) + "LL)";
  }
  std::string helper(Helper h, const std::string &a = "2ULL",
                     const std::string &b = "2ULL",
                     const std::string &c = "2ULL",
                     const std::string &text = "nullptr",
                     const std::string &args = "nullptr", size_t count = 0) {
    return "api->helper(ctx," + std::to_string(static_cast<unsigned>(h)) + "," +
           a + "," + b + "," + c + "," + text + "," + args + "," +
           std::to_string(count) + ")";
  }
  std::string constant(LmValue value) {
    if (IS_INT(value))
      return integer(UNBOX_INT(value));
    if (IS_BOOL(value) || IS_NIL(value) || !value)
      return std::to_string(value) + "ULL";
    if (auto *header = IS_PTR(value)
                           ? static_cast<ObjHeader *>(UNBOX_PTR(value))
                           : nullptr) {
      if (header->type_id == TYPE_STRING) {
        auto *s = reinterpret_cast<LmStringHeader *>(header);
        return helper(Helper::StringNew, integer(s->len), "2ULL", "2ULL",
                      quote(std::string(s->data, s->len)));
      }
      if (is_integer(value))
        return integer(as_i64(value));
      if (is_float(value)) {
        std::ostringstream x;
        x << std::hexfloat << as_float(value);
        return "api->floating(" + x.str() + ")";
      }
      if (header->type_id == TYPE_LIST &&
          reinterpret_cast<LmList *>(header)->size == 0)
        return helper(Helper::ListNew);
    }
    throw std::runtime_error("Unsupported native constant object");
  }
  void discover(const LIR::LIR_Function &root, const std::string &module) {
    auto &registry = LIR::FunctionRegistry::getInstance();
    std::vector<const LIR::LIR_Function *> pending{&root};
    for (const auto &name : registry.getFunctionNames())
      if (name.starts_with(module + "."))
        pending.push_back(registry.getFunction(name));
    for (size_t i = 0; i < pending.size(); ++i) {
      auto *function = pending[i];
      if (!function || names.count(function->name) ||
          LIR::BuiltinUtils::isBuiltinFunction(function->name))
        continue;
      names[function->name] = functions.size();
      functions.push_back(function);
      for (const auto& inst : function->instructions)
        if (inst.op == LIR::LIR_Op::RefCreate || inst.op == LIR::LIR_Op::RefResolve || inst.op == LIR::LIR_Op::RefMove ||
            inst.op == LIR::LIR_Op::RefRelease || inst.op == LIR::LIR_Op::OwnershipConsume)
          reference_functions.insert(functions.size() - 1);
      for (const auto &inst : function->instructions) {
        if (inst.op == LIR::LIR_Op::LoadConst && IS_PTR(inst.const_val)) {
          auto *header = static_cast<ObjHeader *>(UNBOX_PTR(inst.const_val));
          if (header->type_id == TYPE_STRING) {
            auto *text = reinterpret_cast<LmStringHeader *>(header);
            if (auto *target =
                    registry.getFunction(std::string(text->data, text->len)))
              pending.push_back(target);
            const std::string name(text->data, text->len);
            if (LIR::BuiltinUtils::isBuiltinFunction(name))
              for (const auto& candidate : registry.getFunctionNames())
                if (LIR::builtin_callable_target(candidate) == name)
                  pending.push_back(registry.getFunction(candidate));
          }
        }
        if (inst.op == LIR::LIR_Op::Call || inst.op == LIR::LIR_Op::CallVoid ||
            inst.op == LIR::LIR_Op::CallVariadic) {
          if (auto *target = registry.getFunction(inst.func_name))
            pending.push_back(target);
        }
      }
    }
  }
  void emit_function(const LIR::LIR_Function &function, size_t id, bool pair_factory=false) {
    out << "// " << function.name << "\n";
    out << "static N f" << id << (pair_factory ? "_pair" : "")
        << "(const Api* api,void* ctx,const N* args,size_t count) {\n";
    size_t registers = function.register_count + 1;
    for (const auto &inst : function.instructions) {
      for (auto r : {inst.a, inst.b, inst.dst})
        if (r != UINT32_MAX)
          registers = std::max(registers, static_cast<size_t>(r) + 1);
      for (auto r : inst.call_args)
        registers = std::max(registers, static_cast<size_t>(r) + 1);
    }
    out << "N r[" << registers
        << "]; std::vector<V> staged_params; for(auto& v:r) v=N(2ULL); for(size_t "
           "i=0;i<count && i<"
        << registers << ";++i) r[i]=args[i];\n";
    out << "NativeScope scope(api,ctx," << (Memory::runtime_regions_proven_unnecessary(function) ? "false" : "true") << ");\n";
    auto frame_proof = prove_frame_views(function, functions, *runtime_effects);
    auto substring_proof = prove_substring_comparisons(function);
    std::unordered_map<size_t, size_t> fused_comparisons;
    for (const auto& [call, proof] : substring_proof) fused_comparisons[proof.comparison] = call;
    for (auto site : frame_proof.establish) out << "const V* frame_view_" << site << "=nullptr;\n";
    const bool direct = std::any_of(function.instructions.begin(), function.instructions.end(), [&](const auto& in) {
      using Op = LIR::LIR_Op;
      switch (in.op) {
      case Op::StringIndex: case Op::FrameGetField: case Op::FrameSetField:
      case Op::FrameGetFieldAtomic: case Op::FrameSetFieldAtomic:
      case Op::ListAppend: case Op::ListIndex: case Op::ListSet: case Op::ListLen:
      case Op::DictGet: case Op::DictSet: case Op::DictHas: case Op::DictLen:
      case Op::TupleGet: case Op::TupleSet: return true;
      case Op::Call: case Op::CallVoid: case Op::CallBuiltin: case Op::CallVariadic: return !direct_builtin(in).empty();
      default: return false;
      }
    });
    if (direct) out << "const auto* ops=direct_operations(api,ctx);\n";

    using Op = LIR::LIR_Op;
    const bool references = std::any_of(function.instructions.begin(), function.instructions.end(), [](const auto& in) {
      return in.op == Op::RefCreate || in.op == Op::RefResolve || in.op == Op::RefMove ||
             in.op == Op::RefRelease || in.op == Op::OwnershipConsume;
    });
    auto numeric_type = [](LIR::Type t) { return t == LIR::Type::F64 || t == LIR::Type::F32 || t == LIR::Type::I64; };
    auto known_numeric = [&](uint32_t r, LIR::Type hint) {
      if (numeric_type(hint)) return true;
      auto it = function.register_types.find(r);
      return it != function.register_types.end() && numeric_type(it->second);
    };
    if (!references) {
      for (uint32_t param = 0; param < function.param_count; ++param) {
        auto type = function.register_types.find(param);
        if (type != function.register_types.end() &&
            (type->second == LIR::Type::F64 || type->second == LIR::Type::F32))
          out << raw(param) << ".cache_float(api);\n";
      }
    }
    for (size_t i = 0; i < function.instructions.size(); ++i) {
      const auto &inst = function.instructions[i];
      out << "L" << i << ": { ";
      std::string a = reg(inst.a), b = reg(inst.b), d = reg(inst.dst), expr;
      auto h = [&](Helper type) { return helper(type, a, b); };
      const bool typed = !references && known_numeric(inst.a, inst.type_a) && known_numeric(inst.b, inst.type_b);
      auto arith = [&](Helper type) {
        return "arithmetic(api,ctx," + std::to_string(static_cast<unsigned>(type)) + "," + raw(inst.a) + "," + raw(inst.b) + "," + (references ? "false" : "true") + ")";
      };
      switch (inst.op) {
      case Op::LoadConst:
        if (!references && is_float(inst.const_val)) {
          std::ostringstream number; number << std::hexfloat << as_float(inst.const_val);
          expr = "real(api,ctx," + number.str() + ")";
        } else expr = constant(inst.const_val);
        break;
      case Op::Mov:
      case Op::Copy:
        expr = raw(inst.a);
        break;
      case Op::MakeTraitObject:
        expr = a;
        break;
      case Op::Add:
        expr = arith(Helper::Add);
        break;
      case Op::Sub:
        expr = arith(Helper::Sub);
        break;
      case Op::Mul:
        expr = arith(Helper::Mul);
        break;
      case Op::Div:
        expr = arith(Helper::Div);
        break;
      case Op::Mod:
        expr = arith(Helper::Mod);
        break;
      case Op::IAdd_Unchecked:
        expr = "api->integer(api->read_int(" + a + ") + api->read_int(" + b + "))";
        break;
      case Op::IXor_Unchecked:
      case Op::IAnd_Unchecked:
      case Op::IOr_Unchecked: {
        const char *op = inst.op == Op::IXor_Unchecked ? "^"
                         : inst.op == Op::IAnd_Unchecked ? "&" : "|";
        expr = "api->integer(api->read_int(" + a + ")" + op + "api->read_int(" + b + "))";
        break;
      }
      case Op::Neg:
        expr = "arithmetic(api,ctx," + std::to_string(static_cast<unsigned>(Helper::Sub)) + ",N(1ULL)," + raw(inst.a) + "," + (!references && known_numeric(inst.a, inst.type_a) ? "true" : "false") + ")";
        break;
      case Op::And:
      case Op::Or:
      case Op::Xor: {
        const char *op = inst.op == Op::And  ? "&"
                         : inst.op == Op::Or ? "|"
                                             : "^";
        expr = "api->integer(api->read_int(" + a + ")" + op + "api->read_int(" +
               b + "))";
        break;
      }
      case Op::Shl:
        expr = "api->integer(static_cast<int64_t>(static_cast<uint64_t>(api->"
               "read_int(" +
               a + ")) << (api->read_int(" + b + ")&63)))";
        break;
      case Op::Shr:
        expr = "api->integer(api->read_int(" + a + ") >> (api->read_int(" + b +
               ")&63))";
        break;
      case Op::CmpEQ:
        if (fused_comparisons.count(i)) expr = raw(function.instructions[fused_comparisons[i]].dst);
        else expr = "(equal(api,ctx," + raw(inst.a) + "," + raw(inst.b) + "," + (typed ? "true" : "false") + ")?18ULL:10ULL)";
        break;
      case Op::CmpNEQ:
        if (fused_comparisons.count(i)) expr = "(api->truthy(" + reg(function.instructions[fused_comparisons[i]].dst) + ")?10ULL:18ULL)";
        else expr = "(!equal(api,ctx," + raw(inst.a) + "," + raw(inst.b) + "," + (typed ? "true" : "false") + ")?18ULL:10ULL)";
        break;
      case Op::CmpLT:
      case Op::CmpLE:
      case Op::CmpGT:
      case Op::CmpGE: {
        const char *op = inst.op == Op::CmpLT   ? "<"
                         : inst.op == Op::CmpLE ? "<="
                         : inst.op == Op::CmpGT ? ">"
                                                : ">=";
        expr = "(compare(api,ctx," + raw(inst.a) + "," + raw(inst.b) + "," + (typed ? "true" : "false") + ")" + op + "0?18ULL:10ULL)";
        break;
      }
      case Op::Jump:
        out << "goto L" << inst.imm << ";";
        break;
      case Op::JumpIf:
      case Op::JumpIfFalse:
        out << "if(" << (inst.op == Op::JumpIfFalse ? "!" : "")
            << "api->truthy(" << a << ")) goto L" << inst.imm << ";";
        break;
      case Op::Return:
      case Op::Ret:
        out << "scope.result=" << raw(inst.a) << ".value?" << raw(inst.a) << ".value:2ULL;return " << raw(inst.a) << ";";
        break;
      case Op::Cast:
        expr = helper(Helper::Cast, a, integer(static_cast<unsigned>(inst.result_type)));
        if (!references && inst.result_type == LIR::Type::I64)
          expr = "(" + raw(inst.a) + ".floating() && std::isfinite(" + raw(inst.a) + ".number(api)) && " + raw(inst.a) + ".number(api)>=-0x1p60 && " + raw(inst.a) + ".number(api)<0x1p60 ? N((static_cast<V>(static_cast<int64_t>(" + raw(inst.a) + ".number(api)))<<3)|1ULL):N(" + expr + "))";
        if (!references && (inst.result_type == LIR::Type::F64 || inst.result_type == LIR::Type::F32))
          expr = "(" + raw(inst.a) + ".numeric()?real(api,ctx," + raw(inst.a) + ".number(api)):N(" + expr + "))";
        break;
      case Op::ToString:
        expr = h(Helper::ToString);
        break;
      case Op::STR_CONCAT:
        expr = h(Helper::Concat);
        break;
      case Op::STR_FORMAT:
        expr = h(Helper::Format);
        break;
      case Op::StringIndex:
        expr = "ops->string_index(" + a + "," + index(inst.b) + ")";
        break;
      case Op::NewFrame:
        expr = helper(Helper::FrameNew, integer(inst.imm), "2ULL", "2ULL",
                      quote(inst.type_name));
        break;
      case Op::FrameGetField:
      case Op::FrameGetFieldAtomic:
        if (frame_proof.cached.count(i)) expr = "frame_view_" + std::to_string(frame_proof.cached_sources.at(i)) + "[" + std::to_string(inst.b) + "]";
        else expr = "ops->frame_get(ctx," + a + "," + std::to_string(inst.b) + "," + (inst.op == Op::FrameGetFieldAtomic ? "true" : "false") + ")";
        if (frame_proof.establish.count(i)) {
          out << "V checked_field=" << expr << "; std::memcpy(&frame_view_" << i
              << ",reinterpret_cast<const unsigned char*>(" << a << ")+" << offsetof(LmFrame, fields)
              << ",sizeof(frame_view_" << i << ")); ";
          expr = "checked_field";
        }
        break;
      case Op::FrameSetField:
      case Op::FrameSetFieldAtomic:
        expr = "ops->frame_set(ctx," + d + "," + std::to_string(inst.a) + "," + b + "," + (inst.op == Op::FrameSetFieldAtomic ? "true" : "false") + ")";
        break;
      case Op::FrameFieldAtomicAdd: case Op::FrameFieldAtomicSub:
        out << "V argv[]={" << d << "," << integer(inst.a) << "," << b << "};";
        out << helper(Helper::Builtin, "2ULL", "2ULL", "2ULL",
            inst.op == Op::FrameFieldAtomicAdd ? "\"_builtin_frame_atomic_add\"" : "\"_builtin_frame_atomic_sub\"", "argv", 3) << ";";
        break;
      case Op::ListCreate:
        expr = helper(Helper::ListNew);
        break;
      case Op::ListAppend:
        expr = "ops->list_append(ctx," + a + "," + b + ")";
        break;
      case Op::ListIndex:
        expr = "ops->sequence_get(" + a + "," + index(inst.b) + ")";
        break;
      case Op::ListSet:
        expr = "ops->sequence_set(ctx," + d + "," + a + "," + b + ")";
        break;
      case Op::ListLen:
        expr = "ops->list_length(" + a + ")";
        break;
      case Op::DictCreate:
        expr = helper(Helper::DictNew);
        break;
      case Op::DictGet:
        expr = "ops->dict_get(" + a + "," + b + ")";
        break;
      case Op::DictSet:
        expr = "ops->sequence_set(ctx," + d + "," + a + "," + b + ")";
        break;
      case Op::DictHas:
        expr = "ops->dict_has(" + a + "," + b + ")";
        break;
      case Op::DictLen:
        expr = "ops->dict_length(" + a + ")";
        break;
      case Op::DictItems:
        expr = h(Helper::DictItems);
        break;
      case Op::TupleCreate:
        expr = pair_factory ? "native_pair()" : helper(Helper::TupleNew, integer(inst.imm));
        break;
      case Op::TupleGet:
        expr = "(" + raw(inst.a) + ".pair ? N((" + index(inst.b) + ">=0 && " + index(inst.b) + "<2)?" + raw(inst.a) + ".fields[" + index(inst.b) + "]:2ULL) : N(ops->sequence_get(" + a + "," + index(inst.b) + ")))";
        break;
      case Op::TupleSet:
        if (pair_factory) {
          out << "native_pair_set(api,ctx," << raw(inst.dst) << "," << index(inst.a) << "," << raw(inst.b) << ");";
          break;
        }
        expr = "ops->sequence_set(ctx," + d + "," + a + "," + b + ")";
        break;
      case Op::TupleLen:
        expr = h(Helper::TupleLen);
        break;
      case Op::ConstructOk:
        expr = h(Helper::Ok);
        break;
      case Op::ConstructError:
        out << "V error_payload=" << a
            << "; if(!staged_params.empty()) { "
               "error_payload=staged_params.back(); staged_params.pop_back(); "
               "} ";
        expr = helper(Helper::Error, "error_payload");
        break;
      case Op::IsError:
        expr = h(Helper::IsError);
        break;
      case Op::Unwrap:
        expr = h(Helper::Unwrap);
        break;
      case Op::UnwrapOr:
        expr = h(Helper::UnwrapOr);
        break;
      case Op::MakeEnum:
        expr = helper(Helper::Enum, a, integer(inst.imm), "2ULL",
                      quote(inst.func_name));
        break;
      case Op::GetTag:
        expr = h(Helper::Tag);
        break;
      case Op::GetPayload:
        expr = h(Helper::Payload);
        break;
      case Op::LoadGlobal:
        expr = helper(Helper::GlobalGet, "2ULL", "2ULL", "2ULL",
                      quote(inst.func_name));
        break;
      case Op::StoreGlobal:
        expr =
            helper(Helper::GlobalSet, a, "2ULL", "2ULL", quote(inst.func_name));
        break;
      case Op::Call:
      case Op::CallVoid:
      case Op::CallBuiltin:
      case Op::CallVariadic: {
        if (auto fused = substring_proof.find(i); fused != substring_proof.end()) {
          expr = "substring_equal(api,ctx," + reg(inst.call_args[0]) + "," + reg(inst.call_args[1]) + "," +
              reg(inst.call_args[2]) + "," + reg(fused->second.needle) + ")";
          break;
        }
        if (auto direct = direct_builtin(inst); !direct.empty()) {
          expr = direct;
          break;
        }
        auto target = names.find(inst.func_name);
        const bool internal = target != names.end() && inst.op != Op::CallBuiltin;
        if (internal) {
          std::unordered_set<uint32_t> materialized;
          const auto& callee = *functions[target->second];
          for (size_t index = 0; index < inst.call_args.size(); ++index) {
            auto param_type = callee.register_types.find(index);
            const bool numeric_parameter = param_type != callee.register_types.end() && numeric_type(param_type->second);
            auto arg = inst.call_args[index];
            if ((!numeric_parameter || reference_functions.count(target->second)) && materialized.insert(arg).second)
              out << raw(arg) << "=" << raw(arg) << ".arg_value(api,ctx);";
          }
        }
        out << (internal ? "N" : "V") << " argv[] = {";
        for (auto arg : inst.call_args) out << (internal ? raw(arg) : reg(arg)) << ",";
        out << (internal ? "N(2ULL)" : "2ULL") << "}; ";
        if (internal) {
          const bool projected_pair = pair_factories.count(target->second) &&
              pair_result_is_projected(function, inst.dst);
          expr = "f" + std::to_string(target->second) + (projected_pair ? "_pair" : "") + "(api,ctx,argv," + std::to_string(inst.call_args.size()) + ")";
          if (!projected_pair && inst.op != Op::CallVoid && inst.dst != UINT32_MAX && !known_numeric(inst.dst, inst.result_type))
            expr = "N(" + expr + ".boxed(api,ctx))";
        } else expr = helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", quote(inst.func_name), "argv", inst.call_args.size());
        break;
      }
      case Op::CallIndirect: {
        std::unordered_set<uint32_t> materialized;
        for (auto arg : inst.call_args) if (materialized.insert(arg).second)
          out << raw(arg) << "=" << raw(arg) << ".arg_value(api,ctx);";
        out << "N argv[] = {";
        // Unknown callable effects form an erased boundary.
        for (auto arg : inst.call_args) out << "N(" << reg(arg) << "),";
        out << "N(2ULL)}; ";
        expr = "indirect(api,ctx," + a + ",argv," +
               std::to_string(inst.call_args.size()) + ")";
        break;
      }
      case Op::ResourceCreate:
        expr = h(Helper::ResourceCreate);
        break;
      case Op::ResourceDestroy:
        expr = h(Helper::ResourceDestroy);
        break;
      case Op::ResourceCall: {
        out << "V argv[] = {";
        for (size_t n = 2; n < inst.call_args.size(); ++n)
          out << reg(inst.call_args[n]) << ",";
        out << "2ULL}; ";
        expr = helper(
            Helper::ResourceCall, a,
            inst.b == UINT32_MAX ? integer(inst.imm) : b, "2ULL", "nullptr",
            "argv", inst.call_args.size() > 2 ? inst.call_args.size() - 2 : 0);
        break;
      }
      // Allocations remain in the caller's region, retaining all aliases
      // until control returns to the VM's scope-exit ownership machinery.
      case Op::RefCreate:
        expr = helper(Helper::RefCreate, a, integer(inst.imm)); break;
      case Op::RefResolve:
        expr = helper(Helper::RefResolve, a, integer(inst.imm)); break;
      case Op::RefMove:
        expr = helper(Helper::RefMove, a, integer(inst.imm)); break;
      case Op::RefRelease:
        out << helper(Helper::RefRelease, a, integer(inst.imm)) << ";"; break;
      case Op::OwnershipConsume:
        out << helper(Helper::OwnershipConsume, a) << ";"; break;
      case Op::RegionEnter:
      case Op::RegionExit: {
        out << "V argv[]={" << integer(inst.imm) << "};";
        out << helper(Helper::Builtin, "2ULL", "2ULL", "2ULL",
            inst.op == Op::RegionEnter ? "\"_builtin_region_enter\"" : "\"_builtin_region_exit\"", "argv", 1) << ";";
        break;
      }
      case Op::RegionMove:
        // A virtual scalar has no allocation graph to promote. Boxing it
        // solely for promotion would allocate an unused object in the parent
        // region. Keep target validation, passing nil for the absent graph.
        out << "V argv[]={" << raw(inst.a) << ".value?" << raw(inst.a) << ".value:2ULL," << integer(inst.imm) << "};";
        out << helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_builtin_region_move\"", "argv", 2) << ";";
        break;
      case Op::FrameCallDeinit:
        out << "V argv[]={" << a << "};";
        out << helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_builtin_frame_deinit\"", "argv", 1) << ";";
        break;
      case Op::Nop:
      case Op::Label:
        break;
      case Op::Param:
        out << "staged_params.push_back(" << d << ");";
        break;
      case Op::FuncDef:
      case Op::BeginModule:
      case Op::EndModule:
      case Op::ImportModule:
      case Op::ExportSymbol:
      case Op::FrameCallInit:
      case Op::FrameCallMethod:
        break;
      // ffi intrinsics: forwarded to the host Api helper table as "_ffi_*"
      // builtins, which RegisterVM::native_ffi_call executes through the same
      // interpreter implementations (raw memory, pointer math, dynamic
      // linking, lymarrt foreign calls).
      case Op::MemoryAlloc: case Op::MemoryFree: case Op::MemoryResize:
      case Op::MemoryLoad: case Op::MemoryStore: case Op::MemoryCopy:
      case Op::MemoryFill: case Op::MemoryCompare:
      case Op::PtrAdd: case Op::PtrSub: case Op::PtrDiff:
      case Op::PtrAlign: case Op::PtrIsAligned:
      case Op::LibraryLoad: case Op::LibraryUnload: case Op::LibrarySymbol:
      case Op::ForeignCall: {
        const char* ffi_name = nullptr;
        switch (inst.op) {
        case Op::MemoryAlloc: ffi_name = "_ffi_alloc"; break;
        case Op::MemoryFree: ffi_name = "_ffi_free"; break;
        case Op::MemoryResize: ffi_name = "_ffi_resize"; break;
        case Op::MemoryLoad: ffi_name = "_ffi_load"; break;
        case Op::MemoryStore: ffi_name = "_ffi_store"; break;
        case Op::MemoryCopy: ffi_name = "_ffi_copy"; break;
        case Op::MemoryFill: ffi_name = "_ffi_fill"; break;
        case Op::MemoryCompare: ffi_name = "_ffi_compare"; break;
        case Op::PtrAdd: ffi_name = "_ffi_ptr_add"; break;
        case Op::PtrSub: ffi_name = "_ffi_ptr_sub"; break;
        case Op::PtrDiff: ffi_name = "_ffi_ptr_diff"; break;
        case Op::PtrAlign: ffi_name = "_ffi_ptr_align"; break;
        case Op::PtrIsAligned: ffi_name = "_ffi_ptr_is_aligned"; break;
        case Op::LibraryLoad: ffi_name = "_ffi_lib_load"; break;
        case Op::LibraryUnload: ffi_name = "_ffi_lib_unload"; break;
        case Op::LibrarySymbol: ffi_name = "_ffi_lib_symbol"; break;
        case Op::ForeignCall:
          ffi_name = inst.func_name == "std.ffi.foreign_call" ||
                             inst.func_name == "ffi.foreign_call"
                         ? "_ffi_foreign_call" : "_ffi_foreign_direct";
          break;
        default: break;
        }
        std::vector<uint32_t> operands;
        if (!inst.call_args.empty()) operands = inst.call_args;
        else {
          if (inst.a != UINT32_MAX) operands.push_back(inst.a);
          if (inst.b != UINT32_MAX) operands.push_back(inst.b);
        }
        const bool is_load_store = inst.op == Op::MemoryLoad || inst.op == Op::MemoryStore;
        const bool is_void = inst.op == Op::MemoryFree || inst.op == Op::MemoryStore ||
                             inst.op == Op::MemoryFill || inst.op == Op::MemoryCopy ||
                             inst.op == Op::LibraryUnload;
        const bool foreign_direct = inst.op == Op::ForeignCall &&
            !(inst.func_name == "std.ffi.foreign_call" || inst.func_name == "ffi.foreign_call");
        size_t argc = operands.size() + (is_load_store ? 1 : 0) + (foreign_direct ? 1 : 0);
        out << "V argv[] = {";
        for (auto r : operands) out << reg(r) << ",";
        if (is_load_store) out << integer(inst.imm) << ",";
        if (foreign_direct) out << integer(static_cast<unsigned>(inst.result_type)) << ",";
        out << "2ULL}; ";
        expr = helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", quote(ffi_name), "argv", argc);
        if (is_void) { out << expr << ";"; expr.clear(); }
        break;
      }
      case Op::ForeignCallDirect: {
        // Direct foreign calls carry the callee name in func_name; route them
        // through the same foreign_call machinery by passing operands plus the
        // LIR result type. The VM-side name check only distinguishes the
        // generic foreign_call signature, so any other name takes the direct
        // path.
        if (inst.call_args.empty())
          throw std::runtime_error("Native shared-module lowering: ForeignCallDirect without call_args in " + function.name);
        size_t argc = inst.call_args.size() + 1;
        out << "V argv[] = {";
        for (auto r : inst.call_args) out << reg(r) << ",";
        out << integer(static_cast<unsigned>(inst.result_type)) << ",2ULL}; ";
        expr = helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_ffi_foreign_direct\"", "argv", argc);
        break;
      }
      default:
        throw std::runtime_error(
            "Native shared-module lowering missing opcode " +
            LIR::lir_op_to_string(inst.op) + " in " + function.name);
      }
      if (!expr.empty()) {
        const bool mutation =
            inst.op == Op::FrameSetField ||
            inst.op == Op::FrameSetFieldAtomic || inst.op == Op::ListSet ||
            inst.op == Op::DictSet || inst.op == Op::TupleSet ||
            inst.op == Op::ListAppend || inst.op == Op::StoreGlobal ||
            inst.op == Op::ResourceDestroy || inst.op == Op::CallVoid ||
            inst.op == Op::RegionMove;
        if (inst.dst != UINT32_MAX && !mutation)
          {
            out << raw(inst.dst) << "=scope.track(" << expr << ");";
            auto type = function.register_types.find(inst.dst);
            if (!references && (inst.result_type == LIR::Type::F64 || inst.result_type == LIR::Type::F32 ||
                (type != function.register_types.end() && (type->second == LIR::Type::F64 || type->second == LIR::Type::F32))))
              out << raw(inst.dst) << ".cache_float(api);";
          }
        else out << expr << ";";
      }
      out << " }\n";
    }
    out << "L" << function.instructions.size() << ": return 2ULL; }\n";
  }
};
} // namespace
bool emit_shared_module(const LIR::LIR_Function &root,
                        const std::string &module, const std::string &output,
                        int optimization, std::string &error,
                        const std::vector<std::string> &native_objects) {
  std::string temporary;
  try {
    Emitter emitter;
    emitter.discover(root, module);
    emitter.runtime_effects = std::make_unique<Memory::RuntimeEffectAnalysis>(emitter.functions);
    emitter.out << R"CPP(#include <cstdint>
#include <cstddef>
#include <array>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include <string_view>
#include <cstring>
#include <cmath>
using V=uint64_t;
#ifdef _WIN32
#define LM_EXPORT __declspec(dllexport)
#else
#define LM_EXPORT __attribute__((visibility("default")))
#endif
struct Api { uint32_t version; uint32_t size;
V(*helper)(void*,uint32_t,V,V,V,const char*,const V*,size_t);
V(*integer)(int64_t); V(*floating)(double); int64_t(*read_int)(V); double(*read_float)(V);
int(*equal)(V,V); int(*compare)(V,V); bool(*truthy)(V); const char*(*string_data)(V); };
)CPP";
    emitter.out << "extern \"C\" LM_EXPORT uint32_t lymar_module_abi_version() { return " << ABI_VERSION << "; }\n";
    emitter.out << "constexpr uint32_t HBuiltin=" << static_cast<unsigned>(Helper::Builtin)
        << ", HAdd=" << static_cast<unsigned>(Helper::Add) << ", HSub=" << static_cast<unsigned>(Helper::Sub)
        << ", HMul=" << static_cast<unsigned>(Helper::Mul) << ", HDiv=" << static_cast<unsigned>(Helper::Div)
        << ", HMod=" << static_cast<unsigned>(Helper::Mod)
        << ", HFloat=" << TYPE_FLOAT
        << ", HPairNew=" << static_cast<unsigned>(Helper::TupleNew)
        << ", HPairSet=" << static_cast<unsigned>(Helper::TupleSet)
        << ", HPairGet=" << static_cast<unsigned>(Helper::TupleGet)
        << ";\n" << scalar_lowering_source;
    emitter.out << "constexpr uint32_t HDirectOperations=" << static_cast<unsigned>(Helper::DirectOperations) << ";\n";
    emitter.out << direct_operations_source;
    emitter.out << "static V substring_equal(const Api* api,void* ctx,V source,V begin,V end,V needle) {\n"
        "if(source && !(source&7ULL) && needle && !(needle&7ULL)) { uint32_t a,b; "
        "std::memcpy(&a,reinterpret_cast<const void*>(source),sizeof(a)); std::memcpy(&b,reinterpret_cast<const void*>(needle),sizeof(b));\n"
        "if(a==" << TYPE_STRING << " && b==" << TYPE_STRING << ") { uint64_t length,expected; const char* data; const char* wanted;\n"
        "std::memcpy(&length,reinterpret_cast<const unsigned char*>(source)+" << offsetof(LmStringHeader, len) << ",sizeof(length));\n"
        "std::memcpy(&expected,reinterpret_cast<const unsigned char*>(needle)+" << offsetof(LmStringHeader, len) << ",sizeof(expected));\n"
        "data=reinterpret_cast<const char*>(source)+" << offsetof(LmStringHeader, data) << ";\n"
        "wanted=reinterpret_cast<const char*>(needle)+" << offsetof(LmStringHeader, data) << ";\n"
        "int64_t first=api->read_int(begin),last=api->read_int(end); uint64_t count=0,offset=0;\n"
        "if(first>=0) { uint64_t finish=last<0?0:std::min(length,static_cast<uint64_t>(last)); "
        "offset=static_cast<uint64_t>(first); if(offset<finish) count=finish-offset; }\n"
        "return expected==count && (!count || std::memcmp(data+offset,wanted,count)==0)?18ULL:10ULL; } }\n"
        "V args[]={source,begin,end}; V part=api->helper(ctx,HBuiltin,2ULL,2ULL,2ULL,\"_builtin_substring\",args,3); "
        "return api->equal(part,needle)?18ULL:10ULL; }\n";
    // Layout constants come from the canonical runtime structs, not a second
    // ABI definition. memcpy avoids aliasing assumptions in generated code.
    emitter.out << "static V native_length(const Api* api,void* ctx,V value) {\n"
        "if(value==2ULL) return 1ULL; if(value && !(value&7ULL)) {\n"
        "const auto* data=reinterpret_cast<const unsigned char*>(value); uint32_t type; "
        "std::memcpy(&type,data+" << offsetof(ObjHeader, type_id) << ",sizeof(type)); size_t offset;\n"
        "switch(type) {\n"
        "case " << TYPE_STRING << ": offset=" << offsetof(LmStringHeader, len) << "; break;\n"
        "case " << TYPE_LIST << ": offset=" << offsetof(LmList, size) << "; break;\n"
        "case " << TYPE_DICT << ": offset=" << offsetof(LmDict, size) << "; break;\n"
        "default: goto generic; } uint64_t length; std::memcpy(&length,data+offset,sizeof(length));\n"
        "if(length<=(uint64_t(1)<<60)-1) return (length<<3)|1ULL; }\n"
        "generic: V args[]={value}; return api->helper(ctx,HBuiltin,2ULL,2ULL,2ULL,\"len\",args,1); }\n";
    emitter.out << "struct NativeScope { const Api* api; void* ctx; V depth=0; V result=2ULL; bool managed; "
        "NativeScope(const Api* a,void* c,bool m=true):api(a),ctx(c),managed(m){if(managed)depth="
        << emitter.helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_builtin_region_call_enter\"")
        << ";} V track(V value){ if(!managed || (value&7ULL)!=0 || !value) return value; V argv[]={value}; return "
        << emitter.helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_builtin_track\"", "argv", 1)
        << "; } N track(N n){if(n.value)track(n.value);return n;} ~NativeScope(){ if(!managed)return; V argv[]={depth,result}; "
        << emitter.helper(Helper::Builtin, "2ULL", "2ULL", "2ULL", "\"_builtin_region_call_leave\"", "argv", 2)
        << ";} };\n";
    emitter.out << "static N indirect(const Api*,void*,V,const N*,size_t);\n";
    for (size_t i = 0; i < emitter.functions.size(); ++i)
      emitter.out << "static N f" << i
                  << "(const Api*,void*,const N*,size_t);\n";
    // Emit specializations only for proven projected call sites, avoiding
    // duplicate bodies for every exported tuple-returning function.
    for (const auto* caller : emitter.functions) {
      for (const auto& call : caller->instructions) {
        if (call.op != LIR::LIR_Op::Call) continue;
        auto target = emitter.names.find(call.func_name);
        if (target == emitter.names.end() || emitter.pair_factories.count(target->second) ||
            !pair_result_is_projected(*caller, call.dst)) continue;
        if (auto proof = immediate_pair_factory(*emitter.functions[target->second]))
          emitter.pair_factories.emplace(target->second, *proof);
      }
    }
    for (const auto& [id, proof] : emitter.pair_factories)
      emitter.out << "static N f" << id << "_pair(const Api*,void*,const N*,size_t);\n";
    for (size_t i = 0; i < emitter.functions.size(); ++i) {
      emitter.emit_function(*emitter.functions[i], i);
      if (emitter.pair_factories.count(i)) emitter.emit_function(*emitter.functions[i], i, true);
    }
    emitter.out
        << "static N indirect(const Api* api,void* ctx,V target,const N* "
           "args,size_t count) { std::string_view name=api->string_data("
        << emitter.helper(Helper::CallableName, "target")
        << "); std::vector<N> bound(args,args+count); if(api->truthy("
        << emitter.helper(Helper::ClosureBound, "target")
        << ")) bound.push_back(target);\n";
    for (size_t i = 0; i < emitter.functions.size(); ++i) {
      auto builtin = LIR::builtin_callable_target(emitter.functions[i]->name);
      emitter.out << "if(name==" << quote(emitter.functions[i]->name);
      if (!builtin.empty()) emitter.out << " || (name==" << quote(builtin) << " && count==" << emitter.functions[i]->param_count << ")";
      emitter.out
                  << ") return f" << i
                  << "(api,ctx,bound.data(),bound.size());\n";
    }
    emitter.out
        << "std::vector<V> boxed; for(const auto& arg:bound)boxed.push_back(arg.boxed(api,ctx)); return api->helper(ctx," << static_cast<unsigned>(Helper::Callback)
        << ",target,2ULL,2ULL,name.data(),boxed.data(),boxed.size()); }\n";
    for (size_t i = 0; i < emitter.functions.size(); ++i) {
      const auto &function = *emitter.functions[i];
      if (!function.name.starts_with(module + "."))
        continue;
      emitter.out
          << "extern \"C\" LM_EXPORT V export"
          << i << "(const Api*,void*,const V*,size_t) asm("
          << quote(function.name) << ");\n";
      emitter.out
          << "extern \"C\" LM_EXPORT V export"
          << i
          << "(const Api* api,void* ctx,const V* args,size_t count) { if(!api "
             "|| api->version!=" << ABI_VERSION << " || api->size!=sizeof(Api)) throw "
             "std::runtime_error(\"Lymar native module ABI mismatch\"); "
             "if(count!="
          << function.param_count
          << ") throw std::runtime_error(\"Lymar native argument count "
             "mismatch\"); std::array<N,"
          << function.param_count
          << "> native;for(size_t i=0;i<count;i++)native[i]=N(args[i]);return f"
          << i << "(api,ctx,native.data(),count).boxed(api,ctx); }\n";
    }
    temporary =
        output + ".lymar-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) +
        ".cpp";
    {
      std::ofstream file(temporary);
      if (!file)
        throw std::runtime_error("Cannot write native module source");
      file << emitter.out.str();
    }
    const char *configured = std::getenv("LYMAR_NATIVE_CXX");
    const std::string compiler = configured ? configured : "c++";
#ifdef _WIN32
    // system() uses cmd.exe even when Lymar was launched from MSYS2. Pass
    // arguments directly, preserving spaces and avoiding POSIX shell quoting.
    const std::string level = "-O" + std::to_string(std::clamp(optimization, 0, 3));
    std::vector<std::string> unquoted = {compiler, "-std=c++20", "-shared",
        level, "-fvisibility=hidden", temporary};
    // Foreign objects join the same link step as the generated module source.
    for (const auto& object : native_objects) unquoted.push_back(object);
    unquoted.insert(unquoted.end(), {"-o", output});
    std::vector<std::string> quoted;
    for (const auto& argument : unquoted)
      quoted.push_back(quote_windows_argument(argument));
    std::vector<const char*> arguments;
    for (const auto& argument : quoted) arguments.push_back(argument.c_str());
    arguments.push_back(nullptr);
    const auto compilation_status = _spawnvp(_P_WAIT, compiler.c_str(), arguments.data());
#else
    std::string link_objects;
    for (const auto& object : native_objects) link_objects += " " + shell_quote(object);
    const std::string command =
        shell_quote(compiler) + " -std=c++20 -shared -fPIC -O" +
        std::to_string(std::clamp(optimization, 0, 3)) +
        " -fvisibility=hidden " + shell_quote(temporary) + link_objects + " -o " +
        shell_quote(output);
    // Explicit exported visibility is required despite hidden internal helpers.
    const auto compilation_status = std::system(command.c_str());
#endif
    if (compilation_status != 0)
      throw std::runtime_error(
          "Host native C++ compilation failed; generated source retained at " +
          temporary);
    if (!std::getenv("LYMAR_KEEP_NATIVE_SOURCE"))
      std::filesystem::remove(temporary);
    return true;
  } catch (const std::exception &exception) {
    error = exception.what();
    return false;
  }
}
} // namespace LM::Backend::Native

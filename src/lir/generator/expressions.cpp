#include <functional>
#include "../generator.hh"
#include "../../memory/reference_flags.hh"
#include "../functions.hh"
#include "../intrinsic_registry.hh"
#include "../../backend/vm/constant_utils.hh"
#include "../../frontend/module_manager.hh"
#include "../function_registry.hh"
#include "../builtin_functions.hh"
#include "../../frontend/ast.hh"
#include "../../frontend/scanner.hh"
#include "../../backend/native/binding_generator.hh"
#include <algorithm>
#include <map>
#include <limits>

using namespace LM::LIR;

namespace LM {
namespace LIR {

namespace {

// Map a compound-assignment operator (`+=`, `-=`, `&=`, ...) onto the binary
// LIR opcode it stands for. Returns LIR_Op::Nop for anything that is not a
// compound operator (plain `=` or an unsupported one), letting each assignment
// target decide how to report the error in its own context.
LIR_Op compound_binary_op(LM::Frontend::TokenType op) {
    switch (op) {
        case LM::Frontend::TokenType::PLUS_EQUAL:     return LIR_Op::Add;
        case LM::Frontend::TokenType::MINUS_EQUAL:    return LIR_Op::Sub;
        case LM::Frontend::TokenType::STAR_EQUAL:     return LIR_Op::Mul;
        case LM::Frontend::TokenType::SLASH_EQUAL:    return LIR_Op::Div;
        case LM::Frontend::TokenType::MODULUS_EQUAL:  return LIR_Op::Mod;
        case LM::Frontend::TokenType::AMPERSAND_EQUAL: return LIR_Op::And;
        case LM::Frontend::TokenType::PIPE_EQUAL:      return LIR_Op::Or;
        case LM::Frontend::TokenType::CARET_EQUAL:     return LIR_Op::Xor;
        case LM::Frontend::TokenType::LESS_LESS_EQUAL: return LIR_Op::Shl;
        case LM::Frontend::TokenType::GREATER_GREATER_EQUAL: return LIR_Op::Shr;
        default:                                      return LIR_Op::Nop;
    }
}

bool resolve_enum_variant_info(TypeSystem* type_system,
                               TypePtr enum_type_hint,
                               const std::string& variant_ref,
                               int64_t& out_tag,
                               size_t& out_arity) {
    TypePtr enum_type = enum_type_hint;
    std::string variant_name = variant_ref;
    std::string bare_variant = variant_ref;
    size_t last_dot = variant_ref.rfind('.');
    if (last_dot != std::string::npos) {
        bare_variant = variant_ref.substr(last_dot + 1);
    }

    // 1. Try directly in enum_type_hint
    if (enum_type && (enum_type->tag == TypeTag::Enum || enum_type->tag == TypeTag::UserDefined || enum_type->tag == TypeTag::Frame)) {
        if (auto* enum_info = std::get_if<EnumType>(&enum_type->extra)) {
            // Try as is (qualified or not)
            auto it = std::find(enum_info->values.begin(), enum_info->values.end(), variant_name);
            
            // Try unqualified (bare variant name after last dot)
            if (it == enum_info->values.end()) {
                it = std::find(enum_info->values.begin(), enum_info->values.end(), bare_variant);
            }
            
            if (it != enum_info->values.end()) {
                out_tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                auto arity_it = enum_info->variantTypes.find(*it);
                out_arity = (arity_it != enum_info->variantTypes.end()) ? arity_it->second.size() : 0;
                return true;
            }
        }
    }

    // 2. Try via qualified name
    if (last_dot != std::string::npos && type_system) {
        std::string enum_name = variant_ref.substr(0, last_dot);
        std::vector<std::string> candidates = {enum_name};
        size_t first_dot = enum_name.find('.');
        if (first_dot != std::string::npos) {
            candidates.push_back(enum_name.substr(first_dot + 1));
        }
        for (const auto& cand : candidates) {
            auto found = type_system->getType(cand);
            if (found && (found->tag == TypeTag::Enum || found->tag == TypeTag::UserDefined || found->tag == TypeTag::Frame)) {
                if (auto* enum_info = std::get_if<EnumType>(&found->extra)) {
                    auto it = std::find(enum_info->values.begin(), enum_info->values.end(), bare_variant);
                    if (it == enum_info->values.end()) {
                        it = std::find(enum_info->values.begin(), enum_info->values.end(), variant_ref);
                    }
                    if (it != enum_info->values.end()) {
                        out_tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                        auto arity_it = enum_info->variantTypes.find(*it);
                        out_arity = (arity_it != enum_info->variantTypes.end()) ? arity_it->second.size() : 0;
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

std::string get_expr_qualified_path(const LM::Frontend::AST::Expression* e) {
    if (!e) return "";
    if (auto var = dynamic_cast<const LM::Frontend::AST::VariableExpr*>(e)) {
        return var->name;
    }
    if (auto mem = dynamic_cast<const LM::Frontend::AST::MemberExpr*>(e)) {
        std::string base = get_expr_qualified_path(mem->object.get());
        if (!base.empty()) {
            return base + "." + mem->name;
        }
    }
    return "";
}
}

Reg Generator::emit_expr(LM::Frontend::AST::Expression& expr) {
    if (expr.line > 0) {
        current_source_loc_.line = expr.line;
        current_source_loc_.file = current_module_;
    }
    auto result = emit_expr_impl(expr);
    if (ownership_facts_ && current_function_) {
        auto found = ownership_facts_->nodes.find(expr.memory_info.semantic_id);
        if (found != ownership_facts_->nodes.end()) {
            const auto& fact = found->second;
            current_function_->ownership_provenance[result] = fact;
            auto annotate_call = [&](std::vector<LIR_Inst>& instructions) {
                for (auto it = instructions.rbegin(); it != instructions.rend(); ++it) {
                    if (it->dst == result && (it->op == LIR_Op::Call || it->op == LIR_Op::CallIndirect || it->op == LIR_Op::CallBuiltin)) {
                        if (fact.arguments.size() == it->call_args.size()) it->call_arg_ownership = fact.arguments;
                        break;
                    }
                }
            };
            if (dynamic_cast<LM::Frontend::AST::CallExpr*>(&expr)) {
                if (cfg_context_.building_cfg && cfg_context_.current_block) annotate_call(cfg_context_.current_block->instructions);
                else annotate_call(current_function_->instructions);
            }
            emit_ownership_event(fact.event);
            if (auto assignment = dynamic_cast<LM::Frontend::AST::AssignExpr*>(&expr);
                assignment && !assignment->object && !assignment->member && !assignment->index) {
                auto old = checked_references_.find(fact.binding);
                const auto existing_handle = old == checked_references_.end() ? UINT32_MAX : old->second;
                if (old != checked_references_.end()) {
                    emit_instruction(LIR_Inst(LIR_Op::RefRelease, Type::Void, UINT32_MAX, old->second, UINT32_MAX, Memory::ReferenceNullable));
                    checked_references_.erase(old);
                }
                const bool assigned_nil = assignment->value && assignment->value->inferred_type && assignment->value->inferred_type->tag == TypeTag::Nil;
                if ((fact.managed && fact.unknown_origin) || (existing_handle != UINT32_MAX && (fact.managed || assigned_nil))) {
                    auto handle = existing_handle == UINT32_MAX ? allocate_register() : existing_handle;
                    auto permission = Memory::ReferenceNullable | (ownership_facts_->writable_bindings.count(fact.binding) ? Memory::ReferenceWritable : 0);
                    emit_instruction(LIR_Inst(LIR_Op::RefCreate, Type::U64, handle, result, UINT32_MAX, permission));
                    uint32_t target_region = 0;
                    for (size_t scope = scope_stack_.size(); scope > 0; --scope) {
                        if (scope_stack_[scope - 1].vars.count(assignment->name)) {
                            if (scope <= generator_region_stack_.size()) target_region = generator_region_stack_[scope - 1];
                            break;
                        }
                    }
                    if (!generator_region_stack_.empty() && generator_region_stack_.back() != target_region) {
                        emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, UINT32_MAX, result, UINT32_MAX, target_region));
                        auto promoted_handle = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::RefMove, Type::U64, promoted_handle, handle, UINT32_MAX, target_region | Memory::ReferenceMoveNullable));
                        emit_instruction(LIR_Inst(LIR_Op::Mov, Type::U64, handle, promoted_handle, UINT32_MAX));
                    }
                    checked_references_[fact.binding] = handle;
                }
            }
            if (auto variable = dynamic_cast<LM::Frontend::AST::VariableExpr*>(&expr)) {
                auto checked = checked_references_.find(fact.binding);
                if (checked != checked_references_.end()) {
                    auto resolved = allocate_register();
                    emit_instruction(LIR_Inst(LIR_Op::RefResolve, Type::Ptr, resolved, checked->second, UINT32_MAX, Memory::ReferenceNullable));
                    return resolved;
                }
            }
            // Collection literals end element leases at completion when that
            // read was the binding's last use, matching hoisted `val` scoping.
            auto literal_ends = ownership_facts_->literal_borrow_ends.find(expr.memory_info.semantic_id);
            if (literal_ends != ownership_facts_->literal_borrow_ends.end()) {
                for (auto binding : literal_ends->second) {
                    auto handle = checked_references_.find(binding);
                    if (handle == checked_references_.end()) continue;
                    emit_instruction(LIR_Inst(LIR_Op::RefRelease, Type::Void, UINT32_MAX, handle->second, UINT32_MAX, Memory::ReferenceNullable));
                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::U64, handle->second, make_u64(0)));
                    checked_references_.erase(handle);
                }
            }
        }
    }
    return result;
}

Reg Generator::emit_expr_impl(LM::Frontend::AST::Expression& expr) {
    if (auto literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(&expr)) {
        return emit_literal_expr(*literal, nullptr);
    } else if (auto variable = dynamic_cast<LM::Frontend::AST::VariableExpr*>(&expr)) {
        return emit_variable_expr(*variable);
    } else if (auto interpolated = dynamic_cast<LM::Frontend::AST::InterpolatedStringExpr*>(&expr)) {
        return emit_interpolated_string_expr(*interpolated);
    } else if (auto binary = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(&expr)) {
        return emit_binary_expr(*binary);
    } else if (auto unary = dynamic_cast<LM::Frontend::AST::UnaryExpr*>(&expr)) {
        return emit_unary_expr(*unary);
    } else if (auto assign = dynamic_cast<LM::Frontend::AST::AssignExpr*>(&expr)) {
        return emit_assign_expr(*assign);
    } else if (auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(&expr)) {
        return emit_call_expr(*call);
    } else if (auto closure_call = dynamic_cast<LM::Frontend::AST::CallClosureExpr*>(&expr)) {
        return emit_call_closure_expr(*closure_call);
    } else if (auto list = dynamic_cast<LM::Frontend::AST::ListExpr*>(&expr)) {
        return emit_list_expr(*list);
    } else if (auto grouping = dynamic_cast<LM::Frontend::AST::GroupingExpr*>(&expr)) {
        return emit_grouping_expr(*grouping);
    } else if (auto index = dynamic_cast<LM::Frontend::AST::IndexExpr*>(&expr)) {
        return emit_index_expr(*index);
    } else if (auto member = dynamic_cast<LM::Frontend::AST::MemberExpr*>(&expr)) {
        return emit_member_expr(*member);
    } else if (auto tuple = dynamic_cast<LM::Frontend::AST::TupleExpr*>(&expr)) {
        return emit_tuple_expr(*tuple);
    } else if (auto dict = dynamic_cast<LM::Frontend::AST::DictExpr*>(&expr)) {
        return emit_dict_expr(*dict);
    } else if (auto range = dynamic_cast<LM::Frontend::AST::RangeExpr*>(&expr)) {
        return emit_range_expr(*range);
    } else if (auto lambda = dynamic_cast<LM::Frontend::AST::LambdaExpr*>(&expr)) {
        return emit_lambda_expr(*lambda);
    } else if (auto error_construct = dynamic_cast<LM::Frontend::AST::ErrorConstructExpr*>(&expr)) {
        return emit_error_construct_expr(*error_construct);
    } else if (auto ok_construct = dynamic_cast<LM::Frontend::AST::OkConstructExpr*>(&expr)) {
        return emit_ok_construct_expr(*ok_construct);
    } else if (auto fallible = dynamic_cast<LM::Frontend::AST::FallibleExpr*>(&expr)) {
        return emit_fallible_expr(*fallible);
    } else if (auto cast = dynamic_cast<LM::Frontend::AST::CastExpr*>(&expr)) {
        return emit_cast_expr(*cast);
    } else if (auto frame_inst = dynamic_cast<LM::Frontend::AST::FrameInstantiationExpr*>(&expr)) {
        return emit_frame_instantiation_expr(*frame_inst);
    } else if (auto staged_expr = dynamic_cast<LM::Frontend::AST::StagedExpr*>(&expr)) {
        // Stream-fusion synthesized blocks mark their inner ListIndex ops as
        // bound-proven (imm & 0x1) so the Fyra backend can lower a straight-line
        // vectorizable body instead of the safety CFG. Hand-written `staged { ... }`
        // blocks leave the flag false, so nothing changes for them.
        const bool entered_synthesized = staged_expr->synthesized;
        if (entered_synthesized) synthesized_fused_depth_++;
        struct ScopeGuard {
            int& counter;
            bool active;
            ~ScopeGuard() { if (active) counter--; }
        } guard{synthesized_fused_depth_, entered_synthesized};

        if (staged_expr->expression) {
            return emit_expr(*staged_expr->expression);
        }
        if (staged_expr->block) {
            Reg last_reg = Reg();
            for (auto& stmt : staged_expr->block->statements) {
                if (auto expr_stmt = dynamic_cast<LM::Frontend::AST::ExprStatement*>(stmt.get())) {
                    if (expr_stmt->expression) {
                        last_reg = emit_expr(*expr_stmt->expression);
                    }
                } else {
                    emit_stmt(*stmt);
                }
            }
            return last_reg;
        }
    } else if (auto hole = dynamic_cast<LM::Frontend::AST::TypedHoleExpr*>(&expr)) {
        Reg dst = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, dst, make_i64(0)));
        return dst;
    } else if (auto this_expr = dynamic_cast<LM::Frontend::AST::ThisExpr*>(&expr)) {
        return emit_this_expr(*this_expr);
    } else if (auto channel_offer = dynamic_cast<LM::Frontend::AST::ChannelOfferExpr*>(&expr)) {
        return emit_channel_offer_expr(*channel_offer);
    } else if (auto channel_poll = dynamic_cast<LM::Frontend::AST::ChannelPollExpr*>(&expr)) {
        return emit_channel_poll_expr(*channel_poll);
    } else if (auto channel_send = dynamic_cast<LM::Frontend::AST::ChannelSendExpr*>(&expr)) {
        return emit_channel_send_expr(*channel_send);
    } else if (auto channel_recv = dynamic_cast<LM::Frontend::AST::ChannelRecvExpr*>(&expr)) {
        return emit_channel_recv_expr(*channel_recv);
    } else {
        report_error("Unknown expression type at line " + std::to_string(expr.line));
        return 0;
    }
    return 0;
}


TypePtr Generator::get_promoted_numeric_type(TypePtr left_type, TypePtr right_type) {
    // If either type is null, default to Int64
    if (!left_type || !right_type) {
        return std::make_shared<::Type>(::TypeTag::Int64);
    }
    
    // If either is string, result is string
    if (left_type->tag == ::TypeTag::String || right_type->tag == ::TypeTag::String) {
        return std::make_shared<::Type>(::TypeTag::String);
    }
    
    // If either is float, promote to the larger float type
    bool left_is_float = (left_type->tag == ::TypeTag::Float32 || left_type->tag == ::TypeTag::Float64);
    bool right_is_float = (right_type->tag == ::TypeTag::Float32 || right_type->tag == ::TypeTag::Float64);
    
    if (left_is_float || right_is_float) {
        if (left_type->tag == ::TypeTag::Float64 || right_type->tag == ::TypeTag::Float64) {
            return std::make_shared<::Type>(::TypeTag::Float64);
        }
        return std::make_shared<::Type>(::TypeTag::Float32);
    }
    
    // Both are integers - use the "smaller matches larger" strategy
    int left_rank = get_type_rank(left_type);
    int right_rank = get_type_rank(right_type);
    
    // If ranks are equal, prefer unsigned over signed to preserve unsigned semantics
    if (left_rank == right_rank) {
        bool left_is_unsigned = !is_signed_integer_type(left_type);
        bool right_is_unsigned = !is_signed_integer_type(right_type);
        
        if (left_is_unsigned) return left_type;
        if (right_is_unsigned) return right_type;
        
        // Both signed, return either
        return left_type;
    }
    
    // Return the type with higher rank (larger/more complex type)
    // But if the higher rank type is signed and lower rank is unsigned, 
    // and they're close in rank, prefer unsigned to avoid signed overflow
    TypePtr higher_type = (left_rank > right_rank) ? left_type : right_type;
    TypePtr lower_type = (left_rank > right_rank) ? right_type : left_type;
    
    bool higher_is_unsigned = !is_signed_integer_type(higher_type);
    bool lower_is_unsigned = !is_signed_integer_type(lower_type);
    
    // If lower is unsigned and higher is signed, and ranks are close, use unsigned version of higher
    if (lower_is_unsigned && !higher_is_unsigned && (left_rank - right_rank <= 2 || right_rank - left_rank <= 2)) {
        return get_unsigned_version(higher_type);
    }
    
    return higher_type;
}


int Generator::get_type_rank(TypePtr type) {
    if (!type) return 0;
    
    switch (type->tag) {
        case ::TypeTag::Int8: case ::TypeTag::UInt8: return 1;
        case ::TypeTag::Int16: case ::TypeTag::UInt16: return 2;
        case ::TypeTag::Int32: case ::TypeTag::UInt32: return 3;
        case ::TypeTag::Int: case ::TypeTag::UInt: case ::TypeTag::Int64: case ::TypeTag::UInt64: return 4;
        case ::TypeTag::Int128: case ::TypeTag::UInt128: return 5;
        case ::TypeTag::Float32: return 6;
        case ::TypeTag::Float64: return 7;
        case ::TypeTag::String: return 8;
        case ::TypeTag::Bool: return 0;
        default: return 0;
    }
}


bool Generator::is_signed_integer_type(TypePtr type) {
    if (!type) return false;
    return (type->tag == ::TypeTag::Int || type->tag == ::TypeTag::Int8 || 
            type->tag == ::TypeTag::Int16 || type->tag == ::TypeTag::Int32 || 
            type->tag == ::TypeTag::Int64 || type->tag == ::TypeTag::Int128);
}


bool Generator::is_decimal_type(TypePtr type) {
    return type && (type->tag == ::TypeTag::Decimal2 || type->tag == ::TypeTag::Decimal4 || type->tag == ::TypeTag::Decimal6);
}


int Generator::get_decimal_scale(TypePtr type) {
    if (!type) return 0;
    switch (type->tag) {
        case ::TypeTag::Decimal2: return 2;
        case ::TypeTag::Decimal4: return 4;
        case ::TypeTag::Decimal6: return 6;
        default: return 0;
    }
}


TypePtr Generator::get_wider_integer_type(TypePtr left_type, TypePtr right_type) {
    if (!left_type || !right_type) {
        return std::make_shared<::Type>(::TypeTag::Int64);
    }
    
    // Define type precedence (from narrowest to widest)
    std::map<TypeTag, int> type_rank = {
        {::TypeTag::Int8, 1}, {::TypeTag::UInt8, 1},
        {::TypeTag::Int16, 2}, {::TypeTag::UInt16, 2},
        {::TypeTag::Int32, 3}, {::TypeTag::UInt32, 3},
        {::TypeTag::Int, 4}, {::TypeTag::UInt, 4},
        {::TypeTag::Int64, 5}, {::TypeTag::UInt64, 5},
        {::TypeTag::Int128, 6}, {::TypeTag::UInt128, 6}
    };
    
    int left_rank = type_rank[left_type->tag];
    int right_rank = type_rank[right_type->tag];
    
    if (left_rank >= right_rank) {
        return left_type;
    } else {
        return right_type;
    }
}


TypePtr Generator::get_unsigned_version(TypePtr type) {
    if (!type) return std::make_shared<::Type>(::TypeTag::UInt64);
    
    switch (type->tag) {
        case ::TypeTag::Int8: return std::make_shared<::Type>(::TypeTag::UInt8);
        case ::TypeTag::Int16: return std::make_shared<::Type>(::TypeTag::UInt16);
        case ::TypeTag::Int32: return std::make_shared<::Type>(::TypeTag::UInt32);
        case ::TypeTag::Int: 
        case ::TypeTag::Int64: return std::make_shared<::Type>(::TypeTag::UInt64);
        case ::TypeTag::Int128: return std::make_shared<::Type>(::TypeTag::UInt128);
        case ::TypeTag::UInt8: 
        case ::TypeTag::UInt16: 
        case ::TypeTag::UInt32: 
        case ::TypeTag::UInt: 
        case ::TypeTag::UInt64: 
        case ::TypeTag::UInt128: return type; // Already unsigned
        default: return std::make_shared<::Type>(::TypeTag::UInt64);
    }
}


TypePtr Generator::get_best_integer_type(const std::string& value_str, bool prefer_signed) {
    try {
        // Try to parse as unsigned long long to check the magnitude
        unsigned long long ull_val = std::stoull(value_str);
        
        // Check system support for 128-bit integers
        bool has_int128 = false;
#ifdef __SIZEOF_INT128__
        has_int128 = true;
#endif
        
        if (prefer_signed) {
            // For signed integers, check if it fits in various ranges
            if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<int8_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::Int8);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<int16_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::Int16);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<int32_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::Int32);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<int64_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::Int64);
            } else if (has_int128) {
                return std::make_shared<::Type>(::TypeTag::Int128);
            } else {
                // Fallback to unsigned if too large for signed
                return get_best_integer_type(value_str, false);
            }
        } else {
            // For unsigned integers
            if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<uint8_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::UInt8);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<uint16_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::UInt16);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<uint32_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::UInt32);
            } else if (ull_val <= static_cast<unsigned long long>(std::numeric_limits<uint64_t>::max())) {
                return std::make_shared<::Type>(::TypeTag::UInt64);
            } else if (has_int128) {
                return std::make_shared<::Type>(::TypeTag::UInt128);
            } else {
                // If no 128-bit support, this is an overflow situation
                return std::make_shared<::Type>(::TypeTag::UInt64);
            }
        }
    } catch (const std::exception&) {
        // If parsing fails, default to Int64
        return std::make_shared<::Type>(::TypeTag::Int64);
    }
}


bool Generator::is_numeric_string(const std::string& str) {
    if (str.empty()) return false;
    
    char first = str[0];
    if (!(std::isdigit(first) || first == '+' || first == '-' || first == '.')) {
        return false;
    }
    
    // Check if all characters are valid for a number
    for (char c : str) {
        if (!std::isdigit(c) && c != '.' && c != '+' && c != '-' && 
            c != 'e' && c != 'E' && c != 'u' && c != 'U' && 
            c != 'l' && c != 'L' && c != 'f' && c != 'F') {
            return false;
        }
    }
    return true;
}


bool Generator::types_match(TypePtr type1, TypePtr type2) {
    if (!type1 || !type2) return false;
    return type1->tag == type2->tag;
}

// Expression handlers

Reg Generator::emit_literal_expr(LM::Frontend::AST::LiteralExpr& expr, TypePtr expected_type) {
    Reg dst = allocate_register();
    
    // CRITICAL FIX: Use AST's inferred type first, then expected type, then default inference
    // For decimals, prioritize explicit expected_type context
    TypePtr target_type = (expected_type && is_decimal_type(expected_type)) ? expected_type : (expr.inferred_type ? expr.inferred_type : expected_type);
    
    // Create ValuePtr based on literal value
    ValuePtr const_val;
    
    if (std::holds_alternative<std::string>(expr.value)) {
        std::string stringValue = std::get<std::string>(expr.value);

        if (target_type && is_decimal_type(target_type)) {
            int scale = get_decimal_scale(target_type);
            const_val = std::make_shared<Value>(target_type, stringValue);
            Type abi_type = Type::I64;
            set_register_language_type(dst, target_type);
            LIR_Inst inst(LIR_Op::LoadConst, abi_type, dst, LM::Backend::VM::compiler_value_to_backend_value(const_val));
            inst.type_name = "d" + std::to_string(scale);
            emit_instruction(inst);
            return dst;
        }
        
        bool isStringLiteral = (expr.literalType == LM::Frontend::TokenType::STRING) ||
                              (expr.inferred_type && expr.inferred_type->tag == ::TypeTag::String);
        
        // Try to determine if this string represents a pure number
        bool isNumeric = false;
        bool isFloat = false;
        
        if (!isStringLiteral && !stringValue.empty()) {
            char first = stringValue[0];
            if (std::isdigit(first) || first == '+' || first == '-' || first == '.') {
                // Check if the ENTIRE string is a valid number
                bool hasInvalidChars = false;
                int dotCount = 0;
                for (char c : stringValue) {
                    if (c == '.') dotCount++;
                    if (!std::isdigit(c) && c != '.' && c != '+' && c != '-' && 
                        c != 'e' && c != 'E' && c != 'u' && c != 'U' && 
                        c != 'l' && c != 'L' && c != 'f' && c != 'F') {
                        hasInvalidChars = true;
                        break;
                    }
                }
                if (dotCount > 1) {
                    hasInvalidChars = true;
                }
                
                if (!hasInvalidChars) {
                    isNumeric = true;
                    // Check if it's a float
                    if (stringValue.find('.') != std::string::npos || 
                        stringValue.find('e') != std::string::npos || 
                        stringValue.find('E') != std::string::npos) {
                        isFloat = true;
                    }
                }
            }
        }
        
        if (isNumeric) {
            if (isFloat) {
                // Create float value
                auto float_type = target_type ? target_type : std::make_shared<::Type>(::TypeTag::Float64);
                try {
                    // For very small or very large numbers, preserve the original string representation
                    // to avoid precision loss during double conversion
                    bool isVerySmallOrLarge = (stringValue.find("e-") != std::string::npos || 
                                             stringValue.find("E-") != std::string::npos ||
                                             stringValue.find("e+") != std::string::npos ||
                                             stringValue.find("E+") != std::string::npos);
                    
                    if (isVerySmallOrLarge) {
                        // Preserve original string representation for scientific notation
                        const_val = std::make_shared<Value>(float_type, stringValue);
                    } else {
                        // For normal numbers, parse and convert
                        long double floatVal = std::stold(stringValue);
                        const_val = std::make_shared<Value>(float_type, floatVal);
                    }
                } catch (const std::exception& e) {
                    // If parsing fails, treat as string
                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                    const_val = std::make_shared<Value>(string_type, stringValue);
                }
            } else {
                // Create integer value - use target type if provided
                TypePtr int_type = target_type;
                
                if (!int_type) {
                    // Use expected type if available, otherwise infer from the literal value
                    if (expected_type) {
                        int_type = expected_type;
                    } else {
                        // For simple small literals, default to Int64 to avoid type mismatches
                        // This is a conservative approach that works well with mixed operations
                        try {
                            int64_t test_val = std::stoll(stringValue);
                            // If it fits in int64 and is a small number, use Int64
                            if (test_val >= 0 && test_val <= 1000000) {
                                int_type = std::make_shared<::Type>(::TypeTag::Int64);
                            } else {
                                // For larger values, use automatic type selection
                                int_type = get_best_integer_type(stringValue, true);
                            }
                        } catch (const std::exception&) {
                            // If parsing as signed fails, use automatic selection
                            int_type = get_best_integer_type(stringValue, true);
                        }
                    }
                }
                
                try {
                    // Check if it's a negative number
                    if (stringValue[0] == '-') {
                        // Parse as signed integer
                        int64_t intVal = std::stoll(stringValue);
                        const_val = std::make_shared<Value>(int_type, intVal);
                    } else {
                        // Check if the expected type is unsigned
                        bool expectUnsigned = (int_type && 
                                             (int_type->tag == TypeTag::UInt || int_type->tag == TypeTag::UInt8 ||
                                              int_type->tag == TypeTag::UInt16 || int_type->tag == TypeTag::UInt32 ||
                                              int_type->tag == TypeTag::UInt64 || int_type->tag == TypeTag::UInt128));
                        
                        if (expectUnsigned) {
                            // Expected type is unsigned, parse as unsigned
                            uint64_t uintVal = std::stoull(stringValue);
                           // std::cout << "[DEBUG] Parsing unsigned literal '" << stringValue
                           //           << "' as uint64_t: " << uintVal << std::endl;
                            const_val = std::make_shared<Value>(int_type, uintVal);
                           // std::cout << "[DEBUG] Created Value with data: '" << const_val->data 
                           //           << "' and type tag: " << static_cast<int>(const_val->type->tag) << std::endl;
                        } else {
                            // Expected type is signed or no specific expectation
                            uint64_t uintVal = std::stoull(stringValue);
                            
                            // Check if it fits in signed int64 range
                            if (uintVal <= 9223372036854775807ULL) {
                                // Fits in signed range, use as signed
                                int64_t intVal = static_cast<int64_t>(uintVal);
                                const_val = std::make_shared<Value>(int_type, intVal);
                            } else {
                                // Too large for signed, use as unsigned
                                const_val = std::make_shared<Value>(int_type, uintVal);
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    // If parsing fails, treat as string
                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                    const_val = std::make_shared<Value>(string_type, stringValue);
                }
            }
        } else {
            // String value (already parsed, quotes removed by parser)
            // For quoted string literals from the parser, always treat as string type
            auto string_type = std::make_shared<::Type>(::TypeTag::String);
            const_val = std::make_shared<Value>(string_type, stringValue);
        }
    } else if (std::holds_alternative<bool>(expr.value)) {
        // Create boolean value
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        bool boolVal = std::get<bool>(expr.value);
        const_val = std::make_shared<Value>(bool_type, boolVal);
    } else if (std::holds_alternative<std::nullptr_t>(expr.value)) {
        // Create nil value
        auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
        const_val = std::make_shared<Value>(nil_type, std::string("nil"));
    } else {
        // Default to nil
        auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
        const_val = std::make_shared<Value>(nil_type, "");
    }
    
    // Set type BEFORE emitting so it's available during emit_instruction
    if (const_val) {
        // Use the target type (AST inferred type takes priority)
        TypePtr final_type = target_type ? target_type : const_val->type;
        
        Type abi_type = language_type_to_abi_type(final_type);
        set_register_language_type(dst, final_type);
        set_register_type(dst, final_type);
        
        // Update the const_val type to match the target type
        if (target_type && target_type != const_val->type) {
            const_val->type = target_type;
        }
        
        LIR_Inst inst(LIR_Op::LoadConst, abi_type, dst, LM::Backend::VM::compiler_value_to_backend_value(const_val));
        if (final_type && is_decimal_type(final_type)) {
            inst.type_name = "d" + std::to_string(get_decimal_scale(final_type));
        }
        emit_instruction(inst);
    } else {
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, dst, LM::Backend::VM::compiler_value_to_backend_value(const_val)));
    }
    return dst;
}


bool Generator::is_atomic_binding(const LM::Frontend::AST::Node& node) const {
    if (!ownership_facts_) return false;
    auto found = ownership_facts_->nodes.find(node.memory_info.semantic_id);
    return found != ownership_facts_->nodes.end() && ownership_facts_->atomic_bindings.count(found->second.binding);
}
Reg Generator::atomic_cell(const std::string& name) {
    if (env_register_ != UINT32_MAX) {
        auto capture = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), name);
        if (capture != current_lambda_captures_.end()) {
            Reg index = allocate_register(), cell = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index, make_i64(1 + std::distance(current_lambda_captures_.begin(), capture))));
            emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, cell, env_register_, index));
            return cell;
        }
    }
    Reg cell = resolve_variable(name);
    if (cell != UINT32_MAX) return cell;
    cell = allocate_register();
    LIR_Inst load(LIR_Op::LoadGlobal, Type::Ptr, cell, 0, 0);
    load.func_name = (!current_module_.empty() && current_module_ != "root") ? current_module_ + "." + name : name;
    emit_instruction(load);
    return cell;
}
Reg Generator::atomic_read(Reg cell) {
    Reg result = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::FrameGetFieldAtomic, Type::I64, result, cell, 0));
    set_register_language_type(result, std::make_shared<::Type>(::TypeTag::Int64));
    return result;
}
Reg Generator::emit_variable_expr(LM::Frontend::AST::VariableExpr& expr) {
    if (is_atomic_binding(expr)) return atomic_read(atomic_cell(expr.name));
    // Check if this is a captured variable in a lambda
    if (env_register_ != UINT32_MAX) {
        auto it = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), expr.name);
        if (it != current_lambda_captures_.end()) {
            size_t index = std::distance(current_lambda_captures_.begin(), it);
            Reg result = allocate_register();
            
            // In Tuple: (lambda_name, capture0, capture1, ...)
            // Captured variables start at index 1
            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(index + 1)));
            
            Type abi_type = Type::I64;
            if (expr.inferred_type) {
                abi_type = language_type_to_abi_type(expr.inferred_type);
            }
            
            emit_instruction(LIR_Inst(LIR_Op::TupleGet, abi_type, result, env_register_, idx_reg));
            
            if (expr.inferred_type) {
                set_register_language_type(result, expr.inferred_type);
            }
            return result;
        }
    }

    // Check regular variable scope
    Reg reg = resolve_variable(expr.name);
    if (reg != UINT32_MAX) return reg;

    // Check if it's a function name used as a value (first-class functions)
    if (function_table_.find(expr.name) != function_table_.end() || 
        LIRFunctionManager::getInstance().hasFunction(expr.name) ||
        BuiltinUtils::isBuiltinFunction(expr.name)) {
        
        Reg func_reg = allocate_register();
        auto func_type = std::make_shared<::Type>(::TypeTag::Function);
        // In our LIR/VM, functions are referred to by name strings. Module-level
        // functions are registered under their qualified name, so qualify the
        // reference the same way call sites do.
        std::string value_name = expr.name;
        if (!current_module_.empty() && current_module_ != "root" && value_name.find('.') == std::string::npos) {
            value_name = current_module_ + "." + value_name;
        }
        auto string_type = std::make_shared<::Type>(::TypeTag::String);
        Backend::Value name_val = BOX_PTR(lm_str_from_cstr(value_name.c_str()));
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, func_reg, name_val));
        set_register_language_type(func_reg, func_type);
        set_register_abi_type(func_reg, Type::Ptr);
        return func_reg;
    }

    // First check if this is a module variable access (e.g., "math.pi")
    size_t dot_pos = expr.name.rfind('.');
    if (dot_pos != std::string::npos) {
        std::string module_name = expr.name.substr(0, dot_pos);
        std::string symbol_name = expr.name.substr(dot_pos + 1);
        
        // Check for alias mapping
        auto alias_it = import_aliases_.find(module_name);
        if (alias_it != import_aliases_.end()) {
            module_name = alias_it->second;
        }
        
        // Resolve module symbol
        std::string qualified_name = module_name + "." + symbol_name;
        ModuleSymbolInfo* symbol = resolve_module_symbol(qualified_name);
        if (symbol && symbol->is_variable) {
            if (!can_access_module_symbol(*symbol, current_module_)) {
                report_error("Cannot access private/protected variable: " + qualified_name);
                return 0;
            }
            
            // Load the actual module variable value using LoadGlobal
            Reg result = allocate_register();
            LIR_Inst load_inst(LIR_Op::LoadGlobal, Type::Ptr, result, 0, 0);
            load_inst.func_name = qualified_name;
            emit_instruction(load_inst);
            return result;
        }
    }

    // Check if it's a global module variable accessed directly
    std::string qualified_name = (!current_module_.empty() && current_module_ != "root") ? (current_module_ + "." + expr.name) : expr.name;

    // A bare name that does not resolve to a function under its own qualified
    // name may be a show-imported symbol (`import std.events show
    // push_quit_event`): the callable/global only exists under the defining
    // module's name. Resolve it so it lowers correctly instead of emitting a
    // LoadGlobal that can only miss. Qualified names that ARE known functions
    // keep their own-module resolution (a local fn shadows an import).
    if (expr.name.find('.') == std::string::npos &&
        !function_table_.count(qualified_name) &&
        !LIRFunctionManager::getInstance().hasFunction(qualified_name) &&
        !current_module_declares_var(expr.name)) {
        std::string imported_name = resolve_imported_symbol_name(expr.name);
        if (!imported_name.empty()) {
            return emit_module_member_value(imported_name, expr.inferred_type);
        }
    }

    return emit_module_member_value(qualified_name, expr.inferred_type);
}


Reg Generator::emit_interpolated_string_expr(LM::Frontend::AST::InterpolatedStringExpr& expr) {
    auto string_type = std::make_shared<::Type>(::TypeTag::String);

    if (expr.parts.empty()) {
        Reg result = allocate_register();
        Backend::Value result_val = BOX_PTR(lm_str_from_cstr(""));
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, result, result_val));
        set_register_language_type(result, string_type);
        return result;
    }

    // Check for constant folding opportunity
    bool all_parts_are_string_literals = true;
    std::string folded_result = "";
    
    for (const auto& part : expr.parts) {
        if (std::holds_alternative<std::string>(part)) {
            folded_result += std::get<std::string>(part);
        } else {
            all_parts_are_string_literals = false;
            break;
        }
    }
    
    // Constant folding: if all parts are string literals, fold them
    if (all_parts_are_string_literals) {
        Reg result = allocate_register();
        Backend::Value result_val = BOX_PTR(lm_str_from_cstr(folded_result.c_str()));
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, result, result_val));
        set_register_language_type(result, string_type);
        return result;
    }

    // For complex interpolations, use STR_FORMAT
    // Build format string and collect argument registers
    std::string format_string = "";
    std::vector<Reg> arg_regs;
    arg_regs.reserve(expr.parts.size());
    
    for (const auto& part : expr.parts) {
        if (std::holds_alternative<std::string>(part)) {
            format_string += std::get<std::string>(part);
        } else if (std::holds_alternative<std::shared_ptr<LM::Frontend::AST::Expression>>(part)) {
            format_string += "%s" ; // Use standard format marker
            auto expr_part = std::get<std::shared_ptr<LM::Frontend::AST::Expression>>(part);
            Reg expr_reg = emit_expr(*expr_part);
            arg_regs.push_back(expr_reg);
        }
    }
    
    // Emit STR_FORMAT instruction
    Reg result = allocate_register();
    Reg format_reg = allocate_register();
    Backend::Value format_val = BOX_PTR(lm_str_from_cstr(format_string.c_str()));
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, format_reg, format_val));
    
    // Handle multiple arguments by chaining STR_FORMAT calls
    Reg current_result = format_reg;
    for (size_t i = 0; i < arg_regs.size(); i++) {
        Type arg_abi = get_register_abi_type(arg_regs[i]);
        if (i == 0) {
            // First argument: format with first arg
            LIR_Inst inst(LIR_Op::STR_FORMAT, Type::Ptr, result, format_reg, arg_regs[i]);
            inst.type_a = Type::Ptr;
            inst.type_b = arg_abi;
            emit_instruction(inst);
            current_result = result;
        } else {
            // Subsequent arguments: format previous result with next arg
            Reg temp_result = allocate_register();
            LIR_Inst inst(LIR_Op::STR_FORMAT, Type::Ptr, temp_result, current_result, arg_regs[i]);
            inst.type_a = Type::Ptr;
            inst.type_b = arg_abi;
            emit_instruction(inst);
            current_result = temp_result;
            if (i == arg_regs.size() - 1) {
                // Final result is in temp_result, move to result register
                emit_instruction(LIR_Inst(LIR_Op::Mov, result, temp_result, 0));
            }
        }
    }
    
    set_register_language_type(result, string_type);
    return result;
}


Reg Generator::emit_binary_expr(LM::Frontend::AST::BinaryExpr& expr) {
    if (expr.op == LM::Frontend::TokenType::AND || expr.op == LM::Frontend::TokenType::OR) {
        Reg result = allocate_register();
        set_register_language_type(result, std::make_shared<::Type>(::TypeTag::Bool));
        Reg left = emit_expr(*expr.left);
        
        if (cfg_context_.building_cfg) {
            LIR_BasicBlock* right_block = create_basic_block("logic_right");
            LIR_BasicBlock* end_block = create_basic_block("logic_end");
            if (expr.op == LM::Frontend::TokenType::AND) {
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, left, 0));
                emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, left, 0, end_block->id));
            } else {
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, left, 0));
                emit_instruction(LIR_Inst(LIR_Op::JumpIf, 0, left, 0, end_block->id));
            }
            add_block_edge(get_current_block(), right_block);
            add_block_edge(get_current_block(), end_block);
            set_current_block(right_block);
            Reg right = emit_expr(*expr.right);
            emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, right, 0));
            if (get_current_block() && !get_current_block()->has_terminator()) {
                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, end_block->id));
                add_block_edge(get_current_block(), end_block);
            }
            set_current_block(end_block);
        } else {
            if (expr.op == LM::Frontend::TokenType::AND) {
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, left, 0));
                size_t jump_to_patch = current_function_->instructions.size();
                emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, Type::Void, 0, left, 0, 0));
                Reg right = emit_expr(*expr.right);
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, right, 0));
                current_function_->instructions[jump_to_patch].imm = current_function_->instructions.size();
            } else {
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, left, 0));
                size_t jump_to_patch = current_function_->instructions.size();
                emit_instruction(LIR_Inst(LIR_Op::JumpIf, Type::Void, 0, left, 0, 0));
                Reg right = emit_expr(*expr.right);
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Bool, result, right, 0));
                current_function_->instructions[jump_to_patch].imm = current_function_->instructions.size();
            }
        }
        return result;
    }

    // Evaluate each operand exactly once, including side-effecting reader calls.
    Reg left = emit_expr(*expr.left);
    Reg right = emit_expr(*expr.right);
    // Handle PLUS operator - check for string concatenation first
    if (expr.op == LM::Frontend::TokenType::PLUS) {
        TypePtr left_type = get_register_type(left);
        TypePtr right_type = get_register_type(right);

        // Check if EITHER operand is a string type
        bool left_is_string = (left_type && left_type->tag == ::TypeTag::String);
        bool right_is_string = (right_type && right_type->tag == ::TypeTag::String);

        if (left_is_string || right_is_string) {
            // Convert non-string operand to string using ToString
            if (!left_is_string) {
                Reg str_left = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ToString, Type::Ptr, str_left, left, 0));
                auto string_type = std::make_shared<::Type>(::TypeTag::String);
                set_register_language_type(str_left, string_type);
                left = str_left;
            }
            if (!right_is_string) {
                Reg str_right = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ToString, Type::Ptr, str_right, right, 0));
                auto string_type = std::make_shared<::Type>(::TypeTag::String);
                set_register_language_type(str_right, string_type);
                right = str_right;
            }

            // Perform string concatenation
            Reg dst = allocate_register();
            auto string_type = std::make_shared<::Type>(::TypeTag::String);
            set_register_language_type(dst, string_type);
            emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, dst, left, right));
            return dst;
        }

        if (left_type && left_type->tag == ::TypeTag::List && right_type && right_type->tag == ::TypeTag::List) {
            Reg dst = allocate_register();
            TypePtr res_type = expr.inferred_type ? expr.inferred_type : left_type;
            set_register_type(dst, res_type);
            set_register_language_type(dst, res_type);
            emit_instruction(LIR_Inst(LIR_Op::ListCreate, Type::Ptr, dst, 0u, 0u, 0u));

            TypePtr elem_lang = std::make_shared<::Type>(::TypeTag::Any);
            if (auto* lt = std::get_if<ListType>(&res_type->extra); lt && lt->elementType) {
                elem_lang = lt->elementType;
            }
            Type elem_abi = language_type_to_abi_type(elem_lang);

            auto emit_append_all = [&](Reg src_list) {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, src_list));
                Reg idx_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(0)));
                Reg one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));

                LIR_BasicBlock* loop_bb = create_basic_block("list_cat_loop");
                LIR_BasicBlock* body_bb = create_basic_block("list_cat_body");
                LIR_BasicBlock* end_bb = create_basic_block("list_cat_end");

                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_bb->id));
                add_block_edge(get_current_block(), loop_bb);
                set_current_block(loop_bb);

                Reg cond_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, Type::Bool, cond_reg, idx_reg, len_reg));
                emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cond_reg, 0, end_bb->id));
                add_block_edge(loop_bb, body_bb);
                add_block_edge(loop_bb, end_bb);

                set_current_block(body_bb);
                Reg elem_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ListIndex, elem_abi, elem_reg, src_list, idx_reg, 1u));
                set_register_type(elem_reg, elem_lang);
                set_register_language_type(elem_reg, elem_lang);
                emit_instruction(LIR_Inst(LIR_Op::ListAppend, Type::Void, 0, dst, elem_reg));
                Reg next_idx = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, Type::I64, next_idx, idx_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::I64, idx_reg, next_idx));
                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_bb->id));
                add_block_edge(body_bb, loop_bb);

                set_current_block(end_bb);
            };
            emit_append_all(left);
            emit_append_all(right);
            return dst;
        }
    }

    if (expr.op == LM::Frontend::TokenType::IN) {
        Reg dst = allocate_register();
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        set_register_type(dst, bool_type);
        set_register_language_type(dst, bool_type);
        TypePtr right_type = get_register_type(right);
        if (right_type && right_type->tag == ::TypeTag::Dict) {
            emit_instruction(LIR_Inst(LIR_Op::DictHas, Type::Bool, dst, right, left));
            return dst;
        }
        TypePtr elem_lang = std::make_shared<::Type>(::TypeTag::Any);
        if (right_type && right_type->tag == ::TypeTag::List) {
            if (auto* lt = std::get_if<ListType>(&right_type->extra); lt && lt->elementType) {
                elem_lang = lt->elementType;
            }
        }
        Type elem_abi = language_type_to_abi_type(elem_lang);

        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Bool, dst, VAL_FALSE));
        Reg len_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, right));
        Reg idx_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(0)));
        Reg one_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));

        LIR_BasicBlock* loop_bb = create_basic_block("in_loop");
        LIR_BasicBlock* body_bb = create_basic_block("in_body");
        LIR_BasicBlock* found_bb = create_basic_block("in_found");
        LIR_BasicBlock* next_bb = create_basic_block("in_next");
        LIR_BasicBlock* end_bb = create_basic_block("in_end");

        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_bb->id));
        add_block_edge(get_current_block(), loop_bb);
        set_current_block(loop_bb);

        Reg cond_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpLT, Type::Bool, cond_reg, idx_reg, len_reg));
        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cond_reg, 0, end_bb->id));
        add_block_edge(loop_bb, body_bb);
        add_block_edge(loop_bb, end_bb);

        set_current_block(body_bb);
        Reg elem_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListIndex, elem_abi, elem_reg, right, idx_reg, 1u));
        set_register_type(elem_reg, elem_lang);
        set_register_language_type(elem_reg, elem_lang);
        Reg eq_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpEQ, Type::Bool, eq_reg, elem_reg, left));
        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, eq_reg, 0, next_bb->id));
        add_block_edge(body_bb, found_bb);
        add_block_edge(body_bb, next_bb);

        set_current_block(found_bb);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Bool, dst, VAL_TRUE));
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, end_bb->id));
        add_block_edge(found_bb, end_bb);

        set_current_block(next_bb);
        Reg next_idx = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::Add, Type::I64, next_idx, idx_reg, one_reg));
        emit_instruction(LIR_Inst(LIR_Op::Mov, Type::I64, idx_reg, next_idx));
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_bb->id));
        add_block_edge(next_bb, loop_bb);

        set_current_block(end_bb);
        return dst;
    }

    // Handle as arithmetic operation
    Reg dst = allocate_register();

    // Check if both operands are provably integers for unchecked operations
    TypePtr left_type = get_register_type(left);
    TypePtr right_type = get_register_type(right);

    bool left_is_int = left_type &&
        (left_type->tag == ::TypeTag::Int || left_type->tag == ::TypeTag::Int64 ||
         left_type->tag == ::TypeTag::Int32 || left_type->tag == ::TypeTag::Int16 ||
         left_type->tag == ::TypeTag::Int8 || left_type->tag == ::TypeTag::UInt ||
         left_type->tag == ::TypeTag::UInt64 || left_type->tag == ::TypeTag::UInt32 ||
         left_type->tag == ::TypeTag::UInt16 || left_type->tag == ::TypeTag::UInt8);

    bool right_is_int = right_type &&
        (right_type->tag == ::TypeTag::Int || right_type->tag == ::TypeTag::Int64 ||
         right_type->tag == ::TypeTag::Int32 || right_type->tag == ::TypeTag::Int16 ||
         right_type->tag == ::TypeTag::Int8 || right_type->tag == ::TypeTag::UInt ||
         right_type->tag == ::TypeTag::UInt64 || right_type->tag == ::TypeTag::UInt32 ||
         right_type->tag == ::TypeTag::UInt16 || right_type->tag == ::TypeTag::UInt8);

    bool use_unchecked = left_is_int && right_is_int;

    // Map operator to LIR operation
    LIR_Op op;
    if (expr.op == LM::Frontend::TokenType::PLUS) op = use_unchecked ? LIR_Op::IAdd_Unchecked : LIR_Op::Add;
    else if (expr.op == LM::Frontend::TokenType::MINUS) op = LIR_Op::Sub;
    else if (expr.op == LM::Frontend::TokenType::STAR) op = LIR_Op::Mul;
    else if (expr.op == LM::Frontend::TokenType::SLASH) {
        // Handle division with proper type checking
        // Use already-declared left_type and right_type from above

        if (left_is_int && right_is_int) {
            // INTEGER DIVISION: 284/4 = 71 (no decimal)
            op = LIR_Op::Div;
        } else {
            // FLOAT DIVISION: 10/2.847 = 3.512... (with decimal)
            op = LIR_Op::Div;
            
            // Convert integer operands to float for division
            if (left_is_int) {
                Reg float_left = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Cast, Type::F64, float_left, left, 0));
                left = float_left;
            }
            if (right_is_int) {
                Reg float_right = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Cast, Type::F64, float_right, right, 0));
                right = float_right;
            }
        }
    }
    else if (expr.op == LM::Frontend::TokenType::MODULUS) op = LIR_Op::Mod;
    else if (expr.op == LM::Frontend::TokenType::POWER) {
        Reg res = allocate_register();
        auto float_type = std::make_shared<::Type>(::TypeTag::Float64);
        Reg f_left = left;
        if (get_register_type(left) && get_register_type(left)->tag != ::TypeTag::Float64) {
            f_left = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::Cast, Type::F64, f_left, left, 0));
        }
        Reg f_right = right;
        if (get_register_type(right) && get_register_type(right)->tag != ::TypeTag::Float64) {
            f_right = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::Cast, Type::F64, f_right, right, 0));
        }
        LIR_Inst call_inst(LIR_Op::CallBuiltin, Type::F64, res, 0, 0);
        call_inst.func_name = "pow";
        emit_instruction(call_inst);
        set_register_type(res, float_type);
        return res;
    }
    else if (expr.op == LM::Frontend::TokenType::EQUAL_EQUAL) op = LIR_Op::CmpEQ;
    else if (expr.op == LM::Frontend::TokenType::BANG_EQUAL) op = LIR_Op::CmpNEQ;
    else if (expr.op == LM::Frontend::TokenType::LESS) op = LIR_Op::CmpLT;
    else if (expr.op == LM::Frontend::TokenType::LESS_EQUAL) op = LIR_Op::CmpLE;
    else if (expr.op == LM::Frontend::TokenType::GREATER) op = LIR_Op::CmpGT;
    else if (expr.op == LM::Frontend::TokenType::GREATER_EQUAL) op = LIR_Op::CmpGE;
    else if (expr.op == LM::Frontend::TokenType::AMPERSAND) op = use_unchecked ? LIR_Op::IAnd_Unchecked : LIR_Op::And;
    else if (expr.op == LM::Frontend::TokenType::PIPE) op = use_unchecked ? LIR_Op::IOr_Unchecked : LIR_Op::Or;
    else if (expr.op == LM::Frontend::TokenType::CARET) op = use_unchecked ? LIR_Op::IXor_Unchecked : LIR_Op::Xor;
    else if (expr.op == LM::Frontend::TokenType::LESS_LESS) op = LIR_Op::Shl;
    else if (expr.op == LM::Frontend::TokenType::GREATER_GREATER) op = LIR_Op::Shr;
    else {
        report_error("Unknown binary operator");
        return 0;
    }
    
    // Infer result type based on operands and operation
    TypePtr result_type = nullptr;
    // Use already-declared left_type and right_type from above

    // For arithmetic operations, determine result type
    if (op == LIR_Op::Add || op == LIR_Op::Sub || op == LIR_Op::Mul || op == LIR_Op::Div || op == LIR_Op::Mod ||
        op == LIR_Op::IAdd_Unchecked || op == LIR_Op::IXor_Unchecked || op == LIR_Op::IAnd_Unchecked || op == LIR_Op::IOr_Unchecked) {
        if (is_decimal_type(left_type) || is_decimal_type(right_type)) {
            // Decimal arithmetic
            int left_scale = get_decimal_scale(left_type);
            int right_scale = get_decimal_scale(right_type);
            int max_scale = std::max(left_scale, right_scale);

            // Map common arithmetic to decimal opcodes
            if (op == LIR_Op::Add) op = LIR_Op::DecAdd;
            else if (op == LIR_Op::Sub) op = LIR_Op::DecSub;
            else if (op == LIR_Op::Mul) op = LIR_Op::DecMul;
            else if (op == LIR_Op::Div) op = LIR_Op::DecDiv;
            else if (op == LIR_Op::Mod) op = LIR_Op::DecMod;

            // Handle implicit rescaling
            if (left_scale < max_scale) {
                Reg rescaled_left = allocate_register();
                Type target_abi = Type::I64;
                TypePtr target_type = (max_scale == 4) ? type_system_->getType("d4") : (max_scale == 6 ? type_system_->getType("d6") : type_system_->getType("d2"));
                uint32_t imm = 0x80000000U | ((uint32_t)(left_scale & 0xFF) << 8) | (uint32_t)(max_scale & 0xFF);
                emit_instruction(LIR_Inst(LIR_Op::DecRescale, target_abi, rescaled_left, left, 0, imm));
                set_register_language_type(rescaled_left, target_type);
                set_register_type(rescaled_left, target_type);
                left = rescaled_left;
                left_type = target_type;
            }
            if (right_scale < max_scale) {
                Reg rescaled_right = allocate_register();
                Type target_abi = Type::I64;
                TypePtr target_type = (max_scale == 4) ? type_system_->getType("d4") : (max_scale == 6 ? type_system_->getType("d6") : type_system_->getType("d2"));
                uint32_t imm = 0x80000000U | ((uint32_t)(right_scale & 0xFF) << 8) | (uint32_t)(max_scale & 0xFF);
                emit_instruction(LIR_Inst(LIR_Op::DecRescale, target_abi, rescaled_right, right, 0, imm));
                set_register_language_type(rescaled_right, target_type);
                set_register_type(rescaled_right, target_type);
                right = rescaled_right;
                right_type = target_type;
            }

            result_type = left_type; // Both now have max_scale
            set_register_type(dst, result_type);
            emit_instruction(LIR_Inst(op, Type::I64, dst, left, right));
            return dst;
        }

        // If either operand is float, result is float
        if ((left_type && left_type->tag == ::TypeTag::Float64) || 
            (right_type && right_type->tag == ::TypeTag::Float64)) {
            result_type = std::make_shared<::Type>(::TypeTag::Float64);
        } else if ((left_type && left_type->tag == ::TypeTag::Float32) || 
                   (right_type && right_type->tag == ::TypeTag::Float32)) {
            result_type = std::make_shared<::Type>(::TypeTag::Float32);
        } else {
            // For integer operations, preserve signedness and promote to wider type
            result_type = get_promoted_numeric_type(left_type, right_type);
        }
        
        // Check for type mismatches and re-emit if needed
        if (left_type && right_type && result_type) {
            // Implement "smaller matches larger" strategy
            int left_rank = get_type_rank(left_type);
            int right_rank = get_type_rank(right_type);
            
            // Re-emit the smaller/lower rank operand to match the larger one
            if (left_rank < right_rank) {
                if (auto left_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.left.get())) {
                    left = emit_literal_expr(*left_literal, right_type);
                    left_type = right_type;
                }
            } else if (right_rank < left_rank) {
                if (auto right_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.right.get())) {
                    right = emit_literal_expr(*right_literal, left_type);
                    right_type = left_type;
                }
            }
            // If ranks are equal but types differ, prefer signed to avoid unsigned promotion issues
            else if (left_rank == right_rank && !types_match(left_type, right_type)) {
                bool left_is_signed = is_signed_integer_type(left_type);
                bool right_is_signed = is_signed_integer_type(right_type);
                
                if (!left_is_signed && right_is_signed) {
                    auto left_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.left.get());
                    if (left_literal) {
                        left = emit_literal_expr(*left_literal, right_type);
                        left_type = right_type;
                    }
                } else if (left_is_signed && !right_is_signed) {
                    auto right_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.right.get());
                    if (right_literal) {
                        right = emit_literal_expr(*right_literal, left_type);
                        right_type = left_type;
                    }
                }
            }
        }
    } else if (op == LIR_Op::CmpEQ || op == LIR_Op::CmpNEQ || op == LIR_Op::CmpLT || 
               op == LIR_Op::CmpLE || op == LIR_Op::CmpGT || op == LIR_Op::CmpGE) {
        // Comparison operations return bool
        result_type = std::make_shared<::Type>(::TypeTag::Bool);
        
        // For comparisons, ensure operands have compatible types
        // This is important for comparing literals with variables of specific types
        if (left_type && right_type && !types_match(left_type, right_type)) {
            int left_rank = get_type_rank(left_type);
            int right_rank = get_type_rank(right_type);
            
            // Re-emit the smaller/lower rank operand to match the larger one
            if (left_rank < right_rank) {
                if (auto left_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.left.get())) {
                    left = emit_literal_expr(*left_literal, right_type);
                    left_type = right_type;
                }
            } else if (right_rank < left_rank) {
                if (auto right_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.right.get())) {
                    right = emit_literal_expr(*right_literal, left_type);
                    right_type = left_type;
                }
            }
            // If ranks are equal but types differ, prefer unsigned to avoid signed/unsigned issues
            else if (left_rank == right_rank && !types_match(left_type, right_type)) {
                bool left_is_signed = is_signed_integer_type(left_type);
                bool right_is_signed = is_signed_integer_type(right_type);
                
                if (left_is_signed && !right_is_signed) {
                    auto left_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.left.get());
                    if (left_literal) {
                        left = emit_literal_expr(*left_literal, right_type);
                        left_type = right_type;
                    }
                } else if (!left_is_signed && right_is_signed) {
                    auto right_literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.right.get());
                    if (right_literal) {
                        right = emit_literal_expr(*right_literal, left_type);
                        right_type = left_type;
                    }
                }
            }
        }
    } else if (op == LIR_Op::And || op == LIR_Op::Or) {
        if (expr.op == LM::Frontend::TokenType::AND || expr.op == LM::Frontend::TokenType::OR) {
            result_type = std::make_shared<::Type>(::TypeTag::Bool);
        } else {
            result_type = get_promoted_numeric_type(left_type, right_type);
        }
    } else if (op == LIR_Op::Xor || op == LIR_Op::IXor_Unchecked || op == LIR_Op::Shl || op == LIR_Op::Shr) {
        result_type = get_promoted_numeric_type(left_type, right_type);
    }
    
    // Enum equality is value semantics, so it cannot be left to the backends' boxed-value
    // comparison: a variant is a heap object, and CmpEQ on the two registers is pointer identity.
    // Lower it here over GetTag/GetPayload -- the instructions `match` already depends on, so every
    // backend implements them faithfully -- which gives the language one equality definition instead
    // of three value-equality helpers that disagree (see docs/roadmaps.md, item 1).
    if ((op == LIR_Op::CmpEQ || op == LIR_Op::CmpNEQ) && left_type && right_type &&
        left_type->tag == ::TypeTag::Enum && right_type->tag == ::TypeTag::Enum) {
        auto enum_name = [](const TypePtr& t) -> std::string {
            if (auto* e = std::get_if<EnumType>(&t->extra)) return e->name;
            return std::string();
        };
        const std::string left_enum = enum_name(left_type);
        const std::string right_enum = enum_name(right_type);
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        set_register_type(dst, bool_type);

        // Values of two different enums are never equal whatever their tags say -- Color.Red and
        // Status.Active are both tag 0 -- so answer statically rather than comparing payloads.
        if (!left_enum.empty() && !right_enum.empty() && left_enum != right_enum) {
            Backend::Value constant = (op == LIR_Op::CmpNEQ) ? VAL_TRUE : VAL_FALSE;
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Bool, dst, constant));
            return dst;
        }

        const bool negated = (op == LIR_Op::CmpNEQ);
        const LIR_Op pair_op = negated ? LIR_Op::CmpNEQ : LIR_Op::CmpEQ;
        // `==` needs the payload only when the tags matched, `!=` only when they did not. The join
        // is a jump rather than And/Or: those two LIR ops are bitwise, and `as_i64` of the boolean
        // immediates VAL_TRUE/VAL_FALSE is 0, so ANDing two bools would answer false on the VM.
        // This mirrors how the generator already lowers `and`/`or` above.
        const LIR_Op skip_op = negated ? LIR_Op::JumpIf : LIR_Op::JumpIfFalse;

        Reg tag_left = allocate_register();
        Reg tag_right = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::GetTag, Type::I64, tag_left, left));
        emit_instruction(LIR_Inst(LIR_Op::GetTag, Type::I64, tag_right, right));

        // dst holds the tag answer, which is also the answer when the payload is not consulted.
        emit_instruction(LIR_Inst(pair_op, Type::Bool, dst, tag_left, tag_right));
        set_register_type(dst, bool_type);

        // An enum with no payload variants stores nil on both sides, so the payload compare can
        // only ever be true and the tag answer is final. Skipping it keeps unit-variant equality a
        // single compare with no join -- the shape `match` emits.
        auto has_payload_variants = [](const TypePtr& t) -> bool {
            if (auto* e = std::get_if<EnumType>(&t->extra)) {
                for (const auto& variant : e->variantTypes) {
                    if (!variant.second.empty()) return true;
                }
            }
            return false;
        };
        if (!has_payload_variants(left_type) && !has_payload_variants(right_type)) {
            return dst;
        }

        if (cfg_context_.building_cfg) {
            LIR_BasicBlock* payload_block = create_basic_block("enum_cmp_payload");
            LIR_BasicBlock* end_block = create_basic_block("enum_cmp_end");
            emit_instruction(LIR_Inst(skip_op, 0, dst, 0, end_block->id));
            add_block_edge(get_current_block(), payload_block);
            add_block_edge(get_current_block(), end_block);
            set_current_block(payload_block);
            Reg pay_left = allocate_register();
            Reg pay_right = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, pay_left, left));
            emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, pay_right, right));
            emit_instruction(LIR_Inst(pair_op, Type::Bool, dst, pay_left, pay_right));
            set_register_type(dst, bool_type);
            if (get_current_block() && !get_current_block()->has_terminator()) {
                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, end_block->id));
                add_block_edge(get_current_block(), end_block);
            }
            set_current_block(end_block);
        } else {
            size_t jump_to_patch = current_function_->instructions.size();
            emit_instruction(LIR_Inst(skip_op, Type::Void, 0, dst, 0, 0));
            Reg pay_left = allocate_register();
            Reg pay_right = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, pay_left, left));
            emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, pay_right, right));
            emit_instruction(LIR_Inst(pair_op, Type::Bool, dst, pay_left, pay_right));
            set_register_type(dst, bool_type);
            current_function_->instructions[jump_to_patch].imm = current_function_->instructions.size();
        }
        return dst;
    }

    // Frame equality for Comparable frames: `==`/`!=` must dispatch to the
    // frame's `compare()` contract (compare() == 0 / != 0) instead of pointer
    // identity. The type checker already admits Comparable frames for
    // `T: Equatable` bounds, so std.algorithm.contains/unique rely on this.
    // Frames without Comparable keep reference equality, and `x == nil`
    // never reaches here (the other operand is not a Frame type).
    if ((op == LIR_Op::CmpEQ || op == LIR_Op::CmpNEQ) && left_type && right_type &&
        left_type->tag != ::TypeTag::Union && right_type->tag != ::TypeTag::Union &&
        left_type->tag != ::TypeTag::ErrorUnion && right_type->tag != ::TypeTag::ErrorUnion) {
        // Union/optional operands are excluded: unwrapping them could dispatch
        // compare() on a nil payload. `x == nil` never reaches here anyway.
        TypePtr cmp_left_type = resolve_underlying_type(left_type);
        TypePtr cmp_right_type = resolve_underlying_type(right_type);
        auto frame_name_of = [](const TypePtr& t) -> std::string {
            if (t && t->tag == ::TypeTag::Frame) {
                if (auto* f = std::get_if<FrameType>(&t->extra)) return f->name;
            }
            return std::string();
        };
        const std::string left_frame = frame_name_of(cmp_left_type);
        const std::string right_frame = frame_name_of(cmp_right_type);
        if (!left_frame.empty() && left_frame == right_frame) {
            const std::string resolved_frame = resolve_frame_name_for_method(left_frame, "compare");
            auto frame_it = frame_table_.find(resolved_frame);
            bool is_comparable = false;
            if (frame_it != frame_table_.end()) {
                for (const auto& tr : frame_it->second.implements) {
                    const std::string& tname = tr;
                    if (tname == "Comparable" ||
                        (tname.size() > 10 && tname.compare(tname.size() - 10, 10, ".Comparable") == 0)) {
                        is_comparable = true;
                        break;
                    }
                }
            }
            const std::string compare_method = is_comparable ? find_frame_or_trait_method(resolved_frame, "compare") : std::string();
            if (!compare_method.empty()) {
                auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
                Reg cmp_res = allocate_register();
                LIR_Inst call_inst(LIR_Op::Call, cmp_res, compare_method, {left, right});
                call_inst.func_name = compare_method;
                for (TypePtr arg_lang : {cmp_left_type, cmp_right_type}) {
                    call_inst.call_arg_types.push_back(arg_lang ? language_type_to_abi_type(arg_lang) : Type::I64);
                }
                call_inst.result_type = Type::I64;
                set_register_language_type(cmp_res, std::make_shared<::Type>(::TypeTag::Int64));
                set_register_abi_type(cmp_res, Type::I64);
                emit_instruction(call_inst);

                Reg zero_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, zero_reg, make_i64(0)));
                set_register_language_type(zero_reg, std::make_shared<::Type>(::TypeTag::Int64));
                emit_instruction(LIR_Inst(op, Type::Bool, dst, cmp_res, zero_reg));
                set_register_type(dst, bool_type);
                set_register_language_type(dst, bool_type);
                return dst;
            }
        }
    }

    // Set type BEFORE emitting so it's available during emit_instruction
    if (result_type) {
        set_register_type(dst, result_type);
        Type abi_type = language_type_to_abi_type(result_type);
        emit_instruction(LIR_Inst(op, abi_type, dst, left, right));
    } else {
        // Fallback for operations without result type
       // std::cout << "[DEBUG] Emitting instruction: op=" << static_cast<int>(op) << " dst=" << dst << " left=" << left << " right=" << right << std::endl;
        emit_instruction(LIR_Inst(op, dst, left, right));
    }
    
    return dst;
}


Reg Generator::emit_unary_expr(LM::Frontend::AST::UnaryExpr& expr) {
    // Fold negation of integer literals into the literal text itself. Wide
    // values such as i128 MIN cannot survive a Neg round-trip: the positive
    // magnitude wraps to the MIN bit pattern and Neg then overflows to nil.
    if (expr.op == LM::Frontend::TokenType::MINUS) {
        if (auto lit = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.right.get())) {
            if (lit->literalType == LM::Frontend::TokenType::INT_LITERAL &&
                std::holds_alternative<std::string>(lit->value)) {
                const std::string& digits = std::get<std::string>(lit->value);
                size_t first = (!digits.empty() && digits[0] == '-') ? 1 : 0;
                bool plain = first < digits.size() &&
                    std::all_of(digits.begin() + first, digits.end(),
                                [](char c) { return c >= '0' && c <= '9'; });
                if (plain) {
                    lit->value = (first == 1) ? digits.substr(1) : ("-" + digits);
                    return emit_expr(*expr.right);
                }
            }
        }
    }
    Reg operand = emit_expr(*expr.right);
    Reg dst = allocate_register();
    TypePtr operand_type = get_register_type(operand);
    TypePtr result_type = nullptr;
    
    if (expr.op == LM::Frontend::TokenType::MINUS) {
        // Result type is same as operand type
        result_type = operand_type;
        set_register_type(dst, result_type);
        // Use Neg operation for unary minus (more efficient than Sub from 0)
        emit_instruction(LIR_Inst(LIR_Op::Neg, dst, operand, 0));
    } else if (expr.op == LM::Frontend::TokenType::PLUS) {
        // Result type is same as operand type
        result_type = operand_type;
        set_register_type(dst, result_type);
        // Unary plus - just copy the value (no operation needed)
        emit_instruction(LIR_Inst(LIR_Op::Mov, dst, operand, 0));
    } else if (expr.op == LM::Frontend::TokenType::BANG || expr.op == LM::Frontend::TokenType::NOT) {
        // Result type is bool
        result_type = std::make_shared<::Type>(::TypeTag::Bool);
        set_register_type(dst, result_type);
        // Logical NOT - compare with true and negate (operand != true gives us !operand)
        Reg true_reg = allocate_register();
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        Backend::Value true_val = VAL_TRUE;
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Bool, true_reg, true_val));
        set_register_type(true_reg, bool_type);
        emit_instruction(LIR_Inst(LIR_Op::CmpNEQ, dst, operand, true_reg));
    } else if (expr.op == LM::Frontend::TokenType::TILDE) {
        // Result type is int
        auto int_type = std::make_shared<::Type>(::TypeTag::Int);
        result_type = int_type;
        set_register_type(dst, result_type);
        // Bitwise NOT - XOR with all bits set (for 64-bit: -1)
        Reg all_bits = allocate_register();
        Backend::Value neg_one_val = make_i64(-1);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, all_bits, neg_one_val));
        set_register_type(all_bits, int_type);
        emit_instruction(LIR_Inst(LIR_Op::Xor, dst, operand, all_bits));
    } else if (expr.op == LM::Frontend::TokenType::QUESTION) {
        // Error propagation operator (?)
        // This should check if operand is an error, and if so, return early from the function
        // Pattern: if (is_error(operand)) return operand; else return unwrap(operand);
        
        // Check if operand is an error
        Reg is_error_reg = allocate_register();
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        set_register_type(is_error_reg, bool_type);
        emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_error_reg, operand, 0));
        
        if (cfg_context_.building_cfg) {
            // CFG mode: create blocks for error handling
            LIR_BasicBlock* error_block = create_basic_block("error_propagation");
            LIR_BasicBlock* success_block = create_basic_block("success_unwrap");
            
            // If it's an error, jump to error propagation block
            emit_instruction(LIR_Inst(LIR_Op::JumpIf, Type::Void, 0, is_error_reg, 0, error_block->id));
            
            // Add unconditional jump to success block (fall-through case)
            emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, success_block->id));
            
            // Set up CFG edges
            add_block_edge(get_current_block(), error_block);
            add_block_edge(get_current_block(), success_block);
            
            // === Success Block: unwrap the value ===
            set_current_block(success_block);
            
            // Create a register for the unwrapped value
            Reg unwrapped_reg = allocate_register();

            // The result is the success payload, not the fallible union:
            // derive it from the operand's ErrorUnion/union type so the dst
            // register is not mistagged (a str payload unwrapped as i64
            // corrupts every later use).
            result_type = operand_type;
            if (operand_type && operand_type->tag == ::TypeTag::ErrorUnion) {
                if (auto* eu = std::get_if<ErrorUnionType>(&operand_type->extra)) {
                    if (eu->successType) result_type = eu->successType;
                }
            } else if (operand_type && operand_type->tag == ::TypeTag::Union) {
                if (auto* ut = std::get_if<UnionType>(&operand_type->extra)) {
                    for (auto& member : ut->types)
                        if (member && member->tag != TypeTag::Nil) { result_type = member; break; }
                }
            }
            set_register_type(unwrapped_reg, result_type);
            set_register_type(dst, result_type);

            // Unwrap the value (this will be the success case)
            emit_instruction(LIR_Inst(LIR_Op::Unwrap, language_type_to_abi_type(result_type), unwrapped_reg, operand, 0));

            // Move unwrapped value to destination
            emit_instruction(LIR_Inst(LIR_Op::Mov, language_type_to_abi_type(result_type), dst, unwrapped_reg, 0));
            
            // === Error Block: propagate error by returning ===
            set_current_block(error_block);
            
            // For proper error propagation, return the error value directly.
            // Return carries the value in `a` (not `dst`), and heap frames
            // need RegionMove to promote them into the caller's region.
            emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, operand, 0, 0));
            LIR_Inst ret_inst(LIR_Op::Return);
            ret_inst.a = operand;
            emit_instruction(ret_inst);
            
            // Mark error block as terminated since it has a return
            error_block->terminated = true;
            
            // Switch back to success block for continuation
            set_current_block(success_block);
            
            // Note: The success block intentionally doesn't have a terminator
            // because it continues with the next statement in the calling context
            
        } else {
            // Linear mode: use labels and jumps
            uint32_t error_label = generate_label();
            uint32_t continue_label = generate_label();
            
            // If it's an error, jump to error propagation
            emit_label_jump(LIR_Op::JumpIf, is_error_reg, error_label);
            
            // Success path: unwrap the value
            Reg unwrapped_reg = allocate_register();

            // Same payload-type derivation as the CFG branch above.
            result_type = operand_type;
            if (operand_type && operand_type->tag == ::TypeTag::ErrorUnion) {
                if (auto* eu = std::get_if<ErrorUnionType>(&operand_type->extra)) {
                    if (eu->successType) result_type = eu->successType;
                }
            } else if (operand_type && operand_type->tag == ::TypeTag::Union) {
                if (auto* ut = std::get_if<UnionType>(&operand_type->extra)) {
                    for (auto& member : ut->types)
                        if (member && member->tag != TypeTag::Nil) { result_type = member; break; }
                }
            }
            set_register_type(unwrapped_reg, result_type);
            set_register_type(dst, result_type);

            // Unwrap the value (this will be the success case)
            emit_instruction(LIR_Inst(LIR_Op::Unwrap, language_type_to_abi_type(result_type), unwrapped_reg, operand, 0));

            // Move unwrapped value to destination
            emit_instruction(LIR_Inst(LIR_Op::Mov, language_type_to_abi_type(result_type), dst, unwrapped_reg, 0));
            
            // Jump to continue execution
            emit_label_jump(LIR_Op::Jump, 0, continue_label);
            
            // Error propagation block
            place_label(error_label);
            
            // For proper error propagation, return the error value directly.
            // Return carries the value in `a` (not `dst`), and heap frames
            // need RegionMove to promote them into the caller's region.
            emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, operand, 0, 0));
            LIR_Inst ret_inst(LIR_Op::Return);
            ret_inst.a = operand;
            emit_instruction(ret_inst);
            
            // Continue execution label
            place_label(continue_label);
        }
        
       // std::cout << "[DEBUG] Generated error propagation (?) for register " << operand 
      //            << " -> " << dst << std::endl;
    } else {
        report_error("Unknown unary operator");
        return 0;
    }
    
    return dst;
}


// Map a C type to the LIR ABI type describing the extern's true signature.
// Used only for ForeignCallDirect's type_a (precise C return width/sign) —
// arguments always pass as i64/f64 words per the SysV/Win64 register ABIs.
static Type c_direct_lir_type(const LM::Backend::Native::CType& t) {
    using CType = LM::Backend::Native::CType;
    switch (t.kind) {
        case CType::Void:     return Type::Void;
        case CType::Bool:     return Type::Bool;
        case CType::Char:     return t.is_unsigned ? Type::U8  : Type::I8;
        case CType::Short:    return t.is_unsigned ? Type::U16 : Type::I16;
        case CType::Int:      return t.is_unsigned ? Type::U32 : Type::I32;
        case CType::Long:
        case CType::LongLong: return t.is_unsigned ? Type::U64 : Type::I64;
        case CType::Float:    return Type::F32;
        case CType::Double:   return Type::F64;
        case CType::Ptr:      return Type::Ptr;
        case CType::FixedWidth:
            if (t.width <= 8)  return t.is_unsigned ? Type::U8  : Type::I8;
            if (t.width <= 16) return t.is_unsigned ? Type::U16 : Type::I16;
            if (t.width <= 32) return t.is_unsigned ? Type::U32 : Type::I32;
            return t.is_unsigned ? Type::U64 : Type::I64;
        case CType::Custom:   return Type::I64;
        // Struct-by-value returns surface as a pubptr to the result bytes.
        case CType::Struct:   return Type::Ptr;
    }
    return Type::I64;
}

bool Generator::try_emit_c_direct_call(LM::Frontend::AST::CallExpr& expr,
                                       const std::string& resolved_name,
                                       const std::vector<Reg>& arg_regs, Reg result) {
    if (!aot_mode_) return false;
    const auto* sig = LM::Backend::Native::find_c_direct_signature(resolved_name);
    if (!sig || arg_regs.size() != sig->arg_types.size()) return false;

    const bool void_ret = sig->return_type.kind == LM::Backend::Native::CType::Void;
    Type res_abi = void_ret ? Type::Void
        : (expr.inferred_type ? language_type_to_abi_type(expr.inferred_type) : Type::I64);

    LIR_Inst inst(LIR_Op::ForeignCallDirect, res_abi, result);
    inst.func_name = sig->symbol;
    // type_name carries the registry key so the AOT builder can recover the
    // full C signature (struct layouts) for native ABI packing.
    inst.type_name = resolved_name;
    // type_a carries the precise C return type so AOT declares the extern with
    // the correct ABI width and sign/zero-extends the result. The wrapper-path
    // ForeignCallDirect leaves type_a == Void and keeps result_type semantics.
    inst.type_a = c_direct_lir_type(sig->return_type);
    inst.call_args = arg_regs;
    for (const auto& at : sig->arg_types) {
        // call_arg_types describes the C ABI: f32 params take Type::F32 so the
        // backend narrows the (always f64-stored) Lymar float at the boundary.
        inst.call_arg_types.push_back(
            at.kind == LM::Backend::Native::CType::Double ? Type::F64
            : at.kind == LM::Backend::Native::CType::Float ? Type::F32
            : Type::I64);
    }
    if (expr.inferred_type) {
        set_register_type(result, expr.inferred_type);
        set_register_language_type(result, expr.inferred_type);
        set_register_abi_type(result, res_abi);
    }
    emit_instruction(inst);
    return true;
}

Reg Generator::emit_call_expr(LM::Frontend::AST::CallExpr& expr) {
    // Trusted-index opt-in: `_builtin_assume_in_bounds(idx, xs)` registers a
    // trusted range fact so xs[idx] is treated as bound-proven for the rest
    // of the current function. The programmer asserts 0 <= idx < xs.len().
    if (auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.callee.get())) {
        if (var_expr->name == "_builtin_assume_in_bounds" && expr.arguments.size() == 2) {
            auto idx_var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.arguments[0].get());
            auto list_var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.arguments[1].get());
            if (idx_var && list_var) {
                emit_expr(*expr.arguments[0]);
                emit_expr(*expr.arguments[1]);
                Reg ivr = resolve_variable(idx_var->name);
                Reg lvr = resolve_variable(list_var->name);
                RangeBoundProof proof;
                proof.function = current_function_.get();
                proof.loop_var = idx_var->name;
                proof.list_var = list_var->name;
                proof.loop_var_reg = ivr;
                proof.list_reg = lvr;
                proof.body_start = 0;
                proof.trusted = true;
                range_bound_proofs_.push_back(proof);
            }
            Reg nil_reg = allocate_register();
            Backend::Value nil_val = VAL_NIL;
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, nil_reg, nil_val));
            return nil_reg;
        }
    }
    // A staged fn call is folded to a compile-time constant by the type checker; emit
    // the constant instead of a runtime call (identical on VM and AOT backends).
    if (expr.foldedConst) {
        return emit_expr(*expr.foldedConst);
    }
    auto argument_effect = [&](size_t index) {
        if (ownership_facts_) {
            auto fact = ownership_facts_->nodes.find(expr.memory_info.semantic_id);
            if (fact != ownership_facts_->nodes.end() && index < fact->second.arguments.size())
                return fact->second.arguments[index];
        }
        return Memory::Ownership::Unspecified;
    };
    auto emit_argument = [&](LM::Frontend::AST::Expression& argument, size_t index) {
        auto value = emit_expr(argument);
        return argument_effect(index) == Memory::Ownership::WriteBorrow
            ? emit_checked_dereference(argument, value, true, true) : value;
    };
    if (auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.callee.get())) {
        std::string func_name = var_expr->name;
        
        // --- 0. Variable / Indirect Call check ---
        bool is_variable = (resolve_variable(func_name) != UINT32_MAX);
        if (!is_variable && env_register_ != UINT32_MAX) {
            if (std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), func_name) != current_lambda_captures_.end()) {
                is_variable = true;
            }
        }
        if (func_name == "channel" && !is_variable) {
            Reg capacity_reg = UINT32_MAX;
            uint32_t policy = 0;
            if (!expr.arguments.empty()) {
                if (auto bounded = dynamic_cast<LM::Frontend::AST::CallExpr*>(expr.arguments[0].get())) {
                    if (bounded->arguments.size() == 1) {
                        capacity_reg = emit_expr(*bounded->arguments.front());
                    }
                    if (expr.arguments.size() > 1) {
                        if (auto policy_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.arguments[1].get())) {
                            if (policy_expr->name == "Reject") policy = 1;
                            else if (policy_expr->name == "DropOldest") policy = 2;
                        }
                    }
                }
            }
            Reg result = allocate_register();
            LIR_Inst inst;
            inst.op = LIR_Op::ChanInit;
            inst.dst = result;
            inst.a = capacity_reg;
            if (capacity_reg != UINT32_MAX) inst.type_a = Type::I64;
            inst.imm = (capacity_reg != UINT32_MAX ? 1u : 0u) | (policy << 1);
            inst.result_type = Type::Ptr;
            emit_instruction(inst);
            if (expr.inferred_type) {
                set_register_type(result, expr.inferred_type);
                set_register_language_type(result, expr.inferred_type);
            }
            return result;
        }
        if (is_variable) {
            Reg closure_reg = emit_variable_expr(*var_expr);
            std::vector<Reg> arg_regs;
            arg_regs.reserve(expr.arguments.size());
            for (const auto& arg : expr.arguments) arg_regs.push_back(emit_argument(*arg, arg_regs.size()));
            Reg result = allocate_register();
            Type abi_type = Type::Void;
            if (expr.inferred_type) abi_type = language_type_to_abi_type(expr.inferred_type);
            LIR_Inst call_inst(LIR_Op::CallIndirect, abi_type, result, closure_reg, 0);
            call_inst.call_args = arg_regs;
            emit_instruction(call_inst);
            if (expr.inferred_type) {
                set_register_type(result, expr.inferred_type);
                set_register_language_type(result, expr.inferred_type);
            } else {
                set_register_type(result, std::make_shared<::Type>(::TypeTag::Int));
            }
            return result;
        }
        
        // --- 1. Intrinsic lookup ---
        std::string registry_lookup_name = func_name;
        size_t d_pos = func_name.rfind('.');
        if (d_pos != std::string::npos) {
            std::string mod_name = func_name.substr(0, d_pos);
            std::string sym_name = func_name.substr(d_pos + 1);
            auto a_it = import_aliases_.find(mod_name);
            if (a_it != import_aliases_.end()) mod_name = a_it->second;
            registry_lookup_name = mod_name + "." + sym_name;
        }

        auto intrinsic = IntrinsicRegistry::getInstance().getIntrinsic(registry_lookup_name);
        // Module-internal calls use bare names (e.g. `library_load(path)`
        // inside std.ffi). The registry keys on qualified names, so fall
        // back to `current_module_.name` — this is what lets std.ffi's own
        // helpers reach the VM intrinsics their stub bodies shadow.
        if (!intrinsic.has_value() && func_name.find('.') == std::string::npos &&
            !current_module_.empty() && current_module_ != "root") {
            std::string mod_qualified = current_module_ + "." + func_name;
            auto mod_intrinsic = IntrinsicRegistry::getInstance().getIntrinsic(mod_qualified);
            if (mod_intrinsic.has_value()) {
                intrinsic = mod_intrinsic;
                registry_lookup_name = mod_qualified;
            }
        }

        if (intrinsic.has_value()) {
            const bool is_direct_c = (intrinsic->opcode == LIR_Op::ForeignCallDirect);
            std::vector<Reg> arg_regs;
            arg_regs.reserve(expr.arguments.size());
            for (size_t ai = 0; ai < expr.arguments.size(); ++ai) {
                // c_call_* arg1 is a string-literal symbol name: compile-time
                // metadata for AOT (func_name), never a runtime value. Skip
                // emitting it so no string allocation/edge occurs per call.
                // `ai` (not arg_regs.size()) stays the true argument index for
                // ownership-fact lookup.
                if (is_direct_c && ai == 1) continue;
                arg_regs.push_back(emit_argument(*expr.arguments[ai], ai));
            }
            Reg result = allocate_register();
            Type abi_res_type = (expr.inferred_type) ? language_type_to_abi_type(expr.inferred_type) : Type::Void;
            if (expr.inferred_type) set_register_language_type(result, expr.inferred_type);

            if (is_direct_c) {
                // c_call_* (`import "c:"` bindings): (fnptr, "symbol", args...).
                // arg0's register stays in `a` so the VM can call through the
                // resolved pointer; arg1's string literal becomes func_name so
                // AOT emits a link-time extern call; call_args holds only the
                // actual C arguments (arg_regs[1..] == expr.arguments[2..]).
                auto* sym_lit = expr.arguments.size() > 1
                    ? dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.arguments[1].get())
                    : nullptr;
                if (!sym_lit || sym_lit->literalType != LM::Frontend::TokenType::STRING ||
                    !std::holds_alternative<std::string>(sym_lit->value)) {
                    report_error("Direct C call requires a string literal symbol name");
                    return result;
                }
                LIR_Inst inst(LIR_Op::ForeignCallDirect, abi_res_type, result);
                inst.func_name = std::get<std::string>(sym_lit->value);
                if (!arg_regs.empty()) inst.a = arg_regs[0];
                for (size_t k = 1; k < arg_regs.size(); ++k) {
                    inst.call_args.push_back(arg_regs[k]);
                    size_t src_idx = k + 1;  // expr.arguments index (arg1 skipped)
                    Type arg_abi = Type::I64;
                    if (expr.arguments[src_idx] && expr.arguments[src_idx]->inferred_type) {
                        arg_abi = language_type_to_abi_type(expr.arguments[src_idx]->inferred_type);
                    } else if (auto lang_type = get_register_language_type(arg_regs[k])) {
                        arg_abi = language_type_to_abi_type(lang_type);
                    } else {
                        arg_abi = get_register_abi_type(arg_regs[k]);
                    }
                    inst.call_arg_types.push_back(arg_abi);
                }
                emit_instruction(inst);
                return result;
            }

            LIR_Inst inst(intrinsic->opcode, abi_res_type, result, 0, 0, 0);
            inst.imm = intrinsic->type_id; 
            inst.func_name = registry_lookup_name;
            if (arg_regs.size() > 0) inst.a = arg_regs[0];
            if (arg_regs.size() > 1) inst.b = arg_regs[1];
            for (size_t k = 0; k < arg_regs.size(); ++k) inst.call_args.push_back(arg_regs[k]);
            emit_instruction(inst);
            return result;
        }

        // --- 2. Builtin Check ---
        std::vector<Reg> arg_regs;
        arg_regs.reserve(expr.arguments.size());
        for (const auto& arg : expr.arguments) arg_regs.push_back(emit_argument(*arg, arg_regs.size()));
        Reg result = allocate_register();
        
        std::string vm_name = func_name;
        LIR_Op op = LIR_Op::Call;
        bool is_builtin = false;
        
        if (func_name == "len" || func_name == "length" || func_name == "_builtin_len" || 
            (func_name.length() >= 4 && func_name.substr(func_name.length()-4) == ".len") ||
            (func_name.length() >= 7 && func_name.substr(func_name.length()-7) == ".length")) {
            op = LIR_Op::CallBuiltin; vm_name = "len"; is_builtin = true;
        } else if (func_name == "print" || func_name == "assert") {
            op = LIR_Op::CallBuiltin; vm_name = func_name; is_builtin = true;
        } else if (func_name.length() >= 9 && func_name.substr(0, 9) == "_builtin_") {
            op = LIR_Op::CallBuiltin;
            if (LIR::BuiltinUtils::isBuiltinFunction(func_name)) {
                vm_name = func_name;
            } else {
                vm_name = func_name.substr(9);
            }
            is_builtin = true;
        }
        
        if (is_builtin) {
            LIR_Inst inst;
            inst.op = op; inst.dst = result; inst.func_name = vm_name; inst.call_args = arg_regs;
            inst.result_type = (expr.inferred_type) ? language_type_to_abi_type(expr.inferred_type) : Type::I64;
            if (expr.inferred_type) set_register_type(result, expr.inferred_type);
            for (size_t i = 0; i < arg_regs.size(); ++i) {
                Type arg_abi = Type::I64;
                if (expr.arguments[i] && expr.arguments[i]->inferred_type) {
                    arg_abi = language_type_to_abi_type(expr.arguments[i]->inferred_type);
                } else if (auto lang_type = get_register_language_type(arg_regs[i])) {
                    arg_abi = language_type_to_abi_type(lang_type);
                } else {
                    arg_abi = get_register_abi_type(arg_regs[i]);
                }
                inst.call_arg_types.push_back(arg_abi);
            }
            emit_instruction(inst);
            return result;
        }

        // --- 3. Frame instantiation ---
        func_name = resolve_qualified_frame_name(func_name);
        auto frame_it = frame_table_.find(func_name);
        if (frame_it != frame_table_.end()) {
            // A type alias (`pub type Foo = sub.Foo;`) shares the underlying FrameInfo, whose
            // `name` is the canonical frame. Construction must run the canonical init().
            const std::string canonical_name = frame_it->second.name.empty() ? func_name : frame_it->second.name;
            LIR_Inst new_inst(LIR_Op::NewFrame, Type::Ptr, result, 0, 0, (uint32_t)frame_it->second.total_field_size);
            new_inst.type_name = canonical_name;
            emit_instruction(new_inst);
            set_register_type(result, expr.inferred_type);
            set_register_language_type(result, expr.inferred_type);
            
            if (!scope_stack_.empty() && frame_it->second.has_deinit) {
                scope_stack_.back().frame_instances.push_back({canonical_name, result});
            }
            
            const auto& frame_decl = frame_it->second.declaration;
            if (frame_decl) {
                for (size_t i = 0; i < frame_decl->fields.size(); ++i) {
                    const auto& field = frame_decl->fields[i];
                    if (field->defaultValue) {
                        Reg field_val_reg = emit_expr(*field->defaultValue);
                        emit_instruction(LIR_Inst(LIR_Op::FrameSetField, Type::Void, result, static_cast<uint32_t>(i), field_val_reg));
                    }
                }
            }
            
            if (frame_it->second.has_init) {
                std::vector<Reg> args;
                args.reserve(arg_regs.size() + 1);
                args.push_back(result);
                for (Reg r : arg_regs) args.push_back(r);

                std::vector<Type> arg_types;
                arg_types.reserve(args.size());
                arg_types.push_back(Type::Ptr);
                for (size_t i = 0; i < arg_regs.size(); ++i) {
                    Type arg_abi = Type::I64;
                    if (i < expr.arguments.size() && expr.arguments[i] && expr.arguments[i]->inferred_type) {
                        arg_abi = language_type_to_abi_type(expr.arguments[i]->inferred_type);
                    } else if (auto lang_type = get_register_language_type(arg_regs[i])) {
                        arg_abi = language_type_to_abi_type(lang_type);
                    } else {
                        arg_abi = get_register_abi_type(arg_regs[i]);
                    }
                    arg_types.push_back(arg_abi);
                }

                Reg dummy = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Call, dummy, canonical_name + ".init", args, arg_types));
            } else {
                if (frame_decl) {
                    for (size_t i = 0; i < frame_decl->fields.size(); ++i) {
                        const auto& field = frame_decl->fields[i];
                        for (const auto& [arg_name, arg_expr] : expr.namedArgs) {
                            if (arg_name == field->name) {
                                Reg field_val_reg = emit_expr(*arg_expr);
                                emit_instruction(LIR_Inst(LIR_Op::FrameSetField, Type::Void, result, static_cast<uint32_t>(i), field_val_reg));
                                break;
                            }
                        }
                    }
                }
            }
            return result;
        }

        // --- 4. Normal function call ---
        if (!current_module_.empty() && current_module_ != "root" && func_name.find('.') == std::string::npos) {
            std::string qname = current_module_ + "." + func_name;
            if (function_table_.count(qname) || LIRFunctionManager::getInstance().hasFunction(qname)) vm_name = qname;
        }
        // Bare names that are not declared in the current module may be
        // show-imported symbols (`import std.geometry show test_aabb_aabb`):
        // the function only exists under its defining module's qualified
        // name, so an unresolved bare Call would dispatch to nothing.
        if (vm_name == func_name && func_name.find('.') == std::string::npos &&
            !current_module_declares_function(func_name)) {
            std::string imported_name = resolve_imported_symbol_name(func_name);
            if (!imported_name.empty()) vm_name = imported_name;
        }

        if (aot_mode_ && try_emit_c_direct_call(expr, vm_name, arg_regs, result)) {
            return result;
        }

        LIR_Inst inst(LIR_Op::Call, result, vm_name, arg_regs);
        inst.func_name = vm_name;
        for (size_t i = 0; i < arg_regs.size(); ++i) {
            inst.call_arg_types.push_back(expr.arguments[i] && expr.arguments[i]->inferred_type ? language_type_to_abi_type(expr.arguments[i]->inferred_type) : Type::I64);
        }
        if (expr.inferred_type) {
            inst.result_type = language_type_to_abi_type(expr.inferred_type);
            set_register_type(result, expr.inferred_type);
        }
        emit_instruction(inst);
        return result;
    } 
    
    // Member method call: obj.method()
    else if (auto member_expr = dynamic_cast<LM::Frontend::AST::MemberExpr*>(expr.callee.get())) {
        std::string method_name = member_expr->name;

        // Check if object is a module alias (direct or chained) or variable
        std::string obj_mod_path = get_expr_qualified_path(member_expr->object.get());
        auto alias_it = obj_mod_path.empty() ? import_aliases_.end() : import_aliases_.find(obj_mod_path);
        auto var_obj = dynamic_cast<LM::Frontend::AST::VariableExpr*>(member_expr->object.get());

        if (var_obj || alias_it != import_aliases_.end()) {
            if (var_obj) {
                // First check if this could be an enum variant construction (before module alias check)
            int64_t tag = 0;
            size_t expected_arity = 0;
            std::string qualified_variant = var_obj->name + "." + method_name;
            TypePtr enum_hint = member_expr->object->inferred_type;
            if ((!enum_hint || enum_hint->tag != TypeTag::Enum) && type_system_) {
                enum_hint = type_system_->getType(var_obj->name);
            }

            // Also check the inferred type of the entire member expression
            if (!enum_hint && expr.inferred_type && expr.inferred_type->tag == TypeTag::Enum) {
                enum_hint = expr.inferred_type;
            }

            // If the inferred type is an Enum, try to extract variant info from it
            bool is_enum_variant = false;
            if (enum_hint && enum_hint->tag == TypeTag::Enum) {
                if (auto* enum_info = std::get_if<EnumType>(&enum_hint->extra)) {
                    auto it = std::find(enum_info->values.begin(), enum_info->values.end(), method_name);
                    if (it != enum_info->values.end()) {
                        tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                        auto arity_it = enum_info->variantTypes.find(*it);
                        expected_arity = (arity_it != enum_info->variantTypes.end()) ? arity_it->second.size() : 0;
                        is_enum_variant = true;
                    }
                }
            }

            // Also try the resolver as a fallback
            if (!is_enum_variant && resolve_enum_variant_info(type_system_.get(), enum_hint, qualified_variant, tag, expected_arity)) {
                is_enum_variant = true;
            }

            // If still not found, try to get the enum type directly from userDefinedTypes
            if (!is_enum_variant && type_system_) {
                TypePtr direct_enum_type = type_system_->getType(var_obj->name);
                if (direct_enum_type && direct_enum_type->tag == TypeTag::Enum) {
                    if (auto* enum_info = std::get_if<EnumType>(&direct_enum_type->extra)) {
                        auto it = std::find(enum_info->values.begin(), enum_info->values.end(), method_name);
                        if (it != enum_info->values.end()) {
                            tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                            auto arity_it = enum_info->variantTypes.find(*it);
                            expected_arity = (arity_it != enum_info->variantTypes.end()) ? arity_it->second.size() : 0;
                            // If we have arguments but type system says arity 0, use argument count instead
                            if (expected_arity == 0 && !expr.arguments.empty()) {
                                expected_arity = expr.arguments.size();
                            }
                            is_enum_variant = true;
                        }
                    }
                }
            }

            // Fallback: if we have arguments and the variant name exists, treat it as enum variant
            if (!is_enum_variant && !expr.arguments.empty() && type_system_) {
                TypePtr direct_enum_type = type_system_->getType(var_obj->name);
                if (direct_enum_type && direct_enum_type->tag == TypeTag::Enum) {
                    if (auto* enum_info = std::get_if<EnumType>(&direct_enum_type->extra)) {
                        auto it = std::find(enum_info->values.begin(), enum_info->values.end(), method_name);
                        if (it != enum_info->values.end()) {
                            tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                            expected_arity = expr.arguments.size(); // Use argument count as arity
                            is_enum_variant = true;
                        }
                    }
                }
            }

            if (is_enum_variant) {
                // This is an enum variant construction
                std::vector<Reg> arg_regs;
                arg_regs.reserve(expr.arguments.size());
                for (const auto& arg : expr.arguments) arg_regs.push_back(emit_argument(*arg, arg_regs.size()));
                Reg result = allocate_register();

                if (expected_arity == 0) {
                    // Unit variant
                    LIR_Inst inst(LIR_Op::MakeEnum, Type::Ptr, result, UINT32_MAX, 0, static_cast<uint32_t>(tag));
                    inst.imm = static_cast<uint32_t>(tag);
                    inst.func_name = method_name;
                    emit_instruction(inst);
                } else {
                    // Variant with associated values - create tuple payload
                    Reg payload = allocate_register();
                    // Optimization: for single-element variants, use the value directly as payload
                    if (arg_regs.size() == 1) {
                        payload = arg_regs[0];
                    } else {
                        LIR_Inst tuple_inst(LIR_Op::TupleCreate, Type::Ptr, payload);
                        tuple_inst.imm = static_cast<uint32_t>(arg_regs.size());
                        emit_instruction(tuple_inst);
                        for (size_t i = 0; i < arg_regs.size(); ++i) {
                            Reg idx_reg = allocate_register();
                            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(static_cast<int64_t>(i))));
                            // TupleSet: dst = tuple, a = index, b = value
                            emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, payload, idx_reg, arg_regs[i]));
                        }
                    }
                    // Create enum with payload
                    LIR_Inst inst(LIR_Op::MakeEnum, Type::Ptr, result, payload, 0, static_cast<uint32_t>(tag));
                    inst.imm = static_cast<uint32_t>(tag);
                    inst.func_name = method_name;
                    emit_instruction(inst);
                }

                if (expr.inferred_type) {
                    set_register_language_type(result, expr.inferred_type);
                    set_register_abi_type(result, Type::Ptr);
                }
                return result;
            }
            }

            // Then check for module alias — but a local binding whose name
            // matches the alias shadows the module namespace.
            if (alias_it != import_aliases_.end() && !qualified_path_is_local(obj_mod_path)) {
                std::string qualified_name = LM::Frontend::ModuleManager::getInstance().canonical_symbol(alias_it->second + "." + method_name);

                // Frame instantiation via module alias check
                auto frame_it = frame_table_.find(qualified_name);
                if (frame_it != frame_table_.end()) {
                    std::vector<Reg> arg_regs;
                    arg_regs.reserve(expr.arguments.size());
                    for (const auto& arg : expr.arguments) arg_regs.push_back(emit_argument(*arg, arg_regs.size()));
                    Reg result = allocate_register();
                    
                    const std::string canonical_name = frame_it->second.name.empty() ? qualified_name : frame_it->second.name;
                    LIR_Inst new_inst(LIR_Op::NewFrame, Type::Ptr, result, 0, 0, (uint32_t)frame_it->second.total_field_size);
                    new_inst.type_name = canonical_name;
                    emit_instruction(new_inst);
                    set_register_type(result, expr.inferred_type);
                    set_register_language_type(result, expr.inferred_type);
                    
                    if (!scope_stack_.empty() && frame_it->second.has_deinit) {
                        scope_stack_.back().frame_instances.push_back({canonical_name, result});
                    }
                    
                    const auto& frame_decl = frame_it->second.declaration;
                    if (frame_decl) {
                        for (size_t i = 0; i < frame_decl->fields.size(); ++i) {
                            const auto& field = frame_decl->fields[i];
                            if (field->defaultValue) {
                                Reg field_val_reg = emit_expr(*field->defaultValue);
                                emit_instruction(LIR_Inst(LIR_Op::FrameSetField, Type::Void, result, static_cast<uint32_t>(i), field_val_reg));
                            }
                        }
                    }
                    
                    if (frame_it->second.has_init) {
                        std::vector<Reg> args;
                        args.reserve(arg_regs.size() + 1);
                        args.push_back(result);
                        for (Reg r : arg_regs) args.push_back(r);
                        Reg dummy = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::Call, dummy, canonical_name + ".init", args));
                    } else {
                        if (frame_decl) {
                            for (size_t i = 0; i < frame_decl->fields.size(); ++i) {
                                const auto& field = frame_decl->fields[i];
                                for (const auto& [arg_name, arg_expr] : expr.namedArgs) {
                                    if (arg_name == field->name) {
                                        Reg field_val_reg = emit_expr(*arg_expr);
                                        emit_instruction(LIR_Inst(LIR_Op::FrameSetField, Type::Void, result, static_cast<uint32_t>(i), field_val_reg));
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    return result;
                }

                const bool is_direct_c_q =
                    IntrinsicRegistry::getInstance().getIntrinsic(qualified_name)
                    && IntrinsicRegistry::getInstance().getIntrinsic(qualified_name)->opcode == LIR_Op::ForeignCallDirect;
                std::vector<Reg> arg_regs;
                arg_regs.reserve(expr.arguments.size());
                for (size_t ai = 0; ai < expr.arguments.size(); ++ai) {
                    // c_call_* arg1 is a string-literal symbol name: compile-time
                    // metadata for AOT (func_name), never a runtime value.
                    if (is_direct_c_q && ai == 1) continue;
                    arg_regs.push_back(emit_argument(*expr.arguments[ai], ai));
                }
                Reg result = allocate_register();

                // ── Intrinsic check (mirrors the VariableExpr path at line 1323) ──
                if (auto intrinsic = IntrinsicRegistry::getInstance().getIntrinsic(qualified_name)) {
                    Type abi_res_type = (expr.inferred_type) ? language_type_to_abi_type(expr.inferred_type) : Type::Void;
                    if (expr.inferred_type) set_register_language_type(result, expr.inferred_type);
                    if (intrinsic->opcode == LIR_Op::ForeignCallDirect) {
                        // c_call_* (`import "c:"` bindings): (fnptr, "symbol", args...).
                        auto* sym_lit = expr.arguments.size() > 1
                            ? dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.arguments[1].get())
                            : nullptr;
                        if (!sym_lit || sym_lit->literalType != LM::Frontend::TokenType::STRING ||
                            !std::holds_alternative<std::string>(sym_lit->value)) {
                            report_error("Direct C call requires a string literal symbol name");
                            return result;
                        }
                        LIR_Inst inst(LIR_Op::ForeignCallDirect, abi_res_type, result);
                        inst.func_name = std::get<std::string>(sym_lit->value);
                        if (!arg_regs.empty()) inst.a = arg_regs[0];
                        for (size_t k = 1; k < arg_regs.size(); ++k) {
                            inst.call_args.push_back(arg_regs[k]);
                            size_t src_idx = k + 1;
                            Type arg_abi = Type::I64;
                            if (expr.arguments[src_idx] && expr.arguments[src_idx]->inferred_type) {
                                arg_abi = language_type_to_abi_type(expr.arguments[src_idx]->inferred_type);
                            } else if (auto lang_type = get_register_language_type(arg_regs[k])) {
                                arg_abi = language_type_to_abi_type(lang_type);
                            } else {
                                arg_abi = get_register_abi_type(arg_regs[k]);
                            }
                            inst.call_arg_types.push_back(arg_abi);
                        }
                        emit_instruction(inst);
                        return result;
                    }
                    // Unused operand slots must be UINT32_MAX, not 0: register
                    // 0 is a valid operand (first parameter) and backends treat
                    // UINT32_MAX as "no register".
                    LIR_Inst inst(intrinsic->opcode, abi_res_type, result, UINT32_MAX, UINT32_MAX, 0);
                    inst.imm = intrinsic->type_id;
                    inst.func_name = qualified_name;
                    if (arg_regs.size() > 0) inst.a = arg_regs[0];
                    if (arg_regs.size() > 1) inst.b = arg_regs[1];
                    for (size_t k = 0; k < arg_regs.size(); ++k) inst.call_args.push_back(arg_regs[k]);
                    emit_instruction(inst);
                    return result;
                }

                std::string vm_name = qualified_name;
                LIR_Op op = LIR_Op::Call;
                if (qualified_name == "len" || qualified_name == "length" || qualified_name == "_builtin_len" ||
                    (qualified_name.length() >= 4 && qualified_name.substr(qualified_name.length()-4) == ".len") ||
                    (qualified_name.length() >= 7 && qualified_name.substr(qualified_name.length()-7) == ".length")) {
                    op = LIR_Op::CallBuiltin; vm_name = "len";
                } else if (qualified_name.length() >= 9 && qualified_name.substr(0, 9) == "_builtin_") {
                    op = LIR_Op::CallBuiltin;
                    if (LIR::BuiltinUtils::isBuiltinFunction(qualified_name)) {
                        vm_name = qualified_name;
                    } else {
                        vm_name = qualified_name.substr(9);
                    }
                }

                if (op == LIR_Op::Call && aot_mode_ &&
                    try_emit_c_direct_call(expr, vm_name, arg_regs, result)) {
                    return result;
                }

                LIR_Inst inst;
                inst.op = op; inst.dst = result; inst.func_name = vm_name; inst.call_args = arg_regs;
                if (expr.inferred_type) {
                    inst.result_type = language_type_to_abi_type(expr.inferred_type);
                    set_register_type(result, expr.inferred_type);
                    set_register_language_type(result, expr.inferred_type);
                    set_register_abi_type(result, language_type_to_abi_type(expr.inferred_type));
                } else {
                    inst.result_type = Type::I64;
                }
                emit_instruction(inst);
                return result;
            }
        }

        Reg object_reg = emit_checked_dereference(*member_expr->object, emit_expr(*member_expr->object), argument_effect(0) == Memory::Ownership::WriteBorrow);
        std::vector<Reg> arg_regs;
        arg_regs.reserve(expr.arguments.size() + 1);
        arg_regs.push_back(object_reg);
        for (const auto& arg : expr.arguments) arg_regs.push_back(emit_argument(*arg, arg_regs.size()));
        
        Reg result = allocate_register();
        TypePtr object_type = (dynamic_cast<LM::Frontend::AST::ThisExpr*>(member_expr->object.get()) && this_register_ != UINT32_MAX)
            ? get_register_language_type(this_register_)
            : member_expr->object->inferred_type;
        if (!object_type) {
            object_type = get_register_language_type(object_reg);
        }
        if (!object_type) {
            object_type = get_register_type(object_reg);
        }

        // Built-in methods
        if (object_type && (object_type->tag == TypeTag::List || object_type->tag == TypeTag::String)) {
            if (method_name == "append") {
                if (arg_regs.size() > 1) {
                    emit_instruction(LIR_Inst(LIR_Op::ListAppend, Type::Void, result, object_reg, arg_regs[1]));
                }
                return result;
            }
            if (method_name == "pop" && object_type->tag == TypeTag::List) {
                LIR_Inst inst;
                inst.op = LIR_Op::CallBuiltin;
                inst.dst = result;
                inst.func_name = "_builtin_list_pop";
                inst.call_args.push_back(object_reg);
                if (auto* lt = std::get_if<ListType>(&object_type->extra); lt && lt->elementType) {
                    inst.result_type = language_type_to_abi_type(lt->elementType);
                    set_register_type(result, lt->elementType);
                    set_register_language_type(result, lt->elementType);
                } else {
                    inst.result_type = Type::Ptr;
                    tag_register_erased(result);
                }
                emit_instruction(inst);
                return result;
            }
            if (method_name == "reserve") {
                if (arg_regs.size() > 1) {
                    LIR_Inst inst;
                    inst.op = LIR_Op::CallBuiltin; inst.dst = result; inst.func_name = "_builtin_list_reserve";
                    inst.call_args.push_back(object_reg);
                    inst.call_args.push_back(arg_regs[1]);
                    inst.result_type = Type::Void;
                    emit_instruction(inst);
                }
                return result;
            }
            if (method_name == "len" || method_name == "length") {
                if (object_type->tag == TypeTag::List) {
                    // ListLen inlines to a header load in AOT; the generic
                    // `len` builtin pays an extern call per evaluation, which
                    // dominates `iter (i in 0..xs.len())` loop headers.
                    emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, result, object_reg));
                    set_register_language_type(result, std::make_shared<::Type>(::TypeTag::Int64));
                    return result;
                }
                LIR_Inst inst;
                inst.op = LIR_Op::CallBuiltin; inst.dst = result; inst.func_name = "len";
                inst.call_args.push_back(object_reg);
                inst.result_type = Type::I64;
                emit_instruction(inst);
                return result;
            }
        }
        
        if (object_type && object_type->tag == TypeTag::Dict) {
            if (method_name == "items") {
                emit_instruction(LIR_Inst(LIR_Op::DictItems, Type::Ptr, result, object_reg));
                set_register_language_type(result, std::make_shared<::Type>(::TypeTag::List));
                return result;
            }
            if (method_name == "len" || method_name == "length") {
                emit_instruction(LIR_Inst(LIR_Op::DictLen, Type::I64, result, object_reg));
                set_register_language_type(result, std::make_shared<::Type>(::TypeTag::Int64));
                return result;
            }
        }
        
        if (object_type && object_type->tag == TypeTag::Channel) {
            LIR_Op op = LIR_Op::Call; 
            if (method_name == "send" || method_name == "push") op = LIR_Op::ChannelSend;
            else if (method_name == "recv" || method_name == "pop") op = LIR_Op::ChannelRecv;
            else if (method_name == "close") op = LIR_Op::ChannelClose;
            else if (method_name == "offer") op = LIR_Op::ChannelOffer;
            else if (method_name == "drain_batch") op = LIR_Op::ChanDrain;
            else if (method_name == "rejected_count" || method_name == "dropped_count") op = LIR_Op::ChanCount;
            else if (method_name == "poll") op = LIR_Op::ChannelPoll;
            else if (method_name == "has_data") op = LIR_Op::ChannelHasData;
            
            if (op != LIR_Op::Call) {
                LIR_Inst call_inst;
                call_inst.op = op; 
                call_inst.dst = result;
                call_inst.a = object_reg;
                if (arg_regs.size() > 1) {
                    call_inst.b = arg_regs[1];
                } else {
                    call_inst.b = UINT32_MAX;
                }
                call_inst.call_args = arg_regs;
                call_inst.result_type = (expr.inferred_type ? language_type_to_abi_type(expr.inferred_type) : Type::I64);
                if (op == LIR_Op::ChanDrain) {
                    call_inst.imm = static_cast<uint32_t>(
                        Metadata::ChannelDrainMode::BatchNonBlock);
                } else if (op == LIR_Op::ChanCount) {
                    call_inst.imm = method_name == "dropped_count" ? 1 : 0;
                }
                emit_instruction(call_inst);
                if (expr.inferred_type) {
                    set_register_language_type(result, expr.inferred_type);
                    set_register_abi_type(result, call_inst.result_type);
                }
                // recv/poll return tagged LmValue words whose representation
                // is governed by the register's language type, not
                // result_type. Without this the AOT backend untags them as
                // raw pointers (Any -> Ptr) and corrupts every payload.
                if (op == LIR_Op::ChannelRecv || op == LIR_Op::ChannelPoll) {
                    set_register_language_type(result, expr.inferred_type ? expr.inferred_type
                        : std::make_shared<::Type>(::TypeTag::Any));
                }
                return result;
            }
        }

        TypePtr resolved_object_type = resolve_underlying_type(object_type);

        // Devirtualization: If receiver has a concrete frame type, call frame method directly
        if (resolved_object_type && resolved_object_type->tag == TypeTag::Frame) {
            auto ft = std::get_if<FrameType>(&resolved_object_type->extra);
            if (ft) {
                std::string resolved_frame_name = resolve_frame_name_for_method(ft->name, method_name);
                std::string concrete_method = find_frame_or_trait_method(resolved_frame_name, method_name);
                if (!concrete_method.empty()) {
                    if (expr.inferred_type) {
                        set_register_language_type(result, expr.inferred_type);
                        set_register_abi_type(result, language_type_to_abi_type(expr.inferred_type));
                    }
                    LIR_Inst inst(LIR_Op::Call, result, concrete_method, arg_regs);
                    inst.func_name = concrete_method;
                    for (size_t i = 0; i < arg_regs.size(); ++i) {
                        Type arg_abi = Type::I64;
                        if (i < expr.arguments.size() + 1) {
                            TypePtr arg_lang = (i == 0) ? object_type : expr.arguments[i - 1]->inferred_type;
                            if (arg_lang) arg_abi = language_type_to_abi_type(arg_lang);
                        }
                        inst.call_arg_types.push_back(arg_abi);
                    }
                    inst.result_type = (expr.inferred_type ? language_type_to_abi_type(expr.inferred_type) : Type::I64);
                    emit_instruction(inst);
                    return result;
                }
            }
        }

        // Trait or TraitObject method call (fallback for existential boxed trait objects)
        if (resolved_object_type && (resolved_object_type->tag == TypeTag::Trait || resolved_object_type->tag == TypeTag::TraitObject)) {
            std::string trait_name;
            if (resolved_object_type->tag == TypeTag::Trait) {
                if (auto tt = std::get_if<TraitType>(&resolved_object_type->extra)) {
                    trait_name = tt->name;
                }
            } else {
                if (auto tot = std::get_if<TraitObjectType>(&resolved_object_type->extra)) {
                    trait_name = tot->traitName;
                }
            }

            if (!trait_name.empty()) {
                trait_name = resolve_canonical_trait_name(trait_name);
                TypePtr call_result_type = expr.inferred_type;
                if (!call_result_type) {
                    // Trait default bodies are not type-checked, so calls inside
                    // them carry no inferred_type. Recover the declared return
                    // type from the trait signature; otherwise the result
                    // register is misclassified as a scalar and pointer returns
                    // (str, frames, `any`) lose their kind under AOT.
                    std::vector<std::string> worklist{trait_name};
                    std::unordered_set<std::string> seen_traits;
                    while (!worklist.empty() && !call_result_type) {
                        std::string tname = worklist.back();
                        worklist.pop_back();
                        if (!seen_traits.insert(tname).second) continue;
                        auto tit = trait_table_.find(tname);
                        if (tit == trait_table_.end() || !tit->second.declaration) continue;
                        for (const auto& tm : tit->second.declaration->methods) {
                            if (tm->name == method_name && tm->returnType.has_value()) {
                                call_result_type = convert_ast_type_to_lir_type(tm->returnType.value());
                                break;
                            }
                        }
                        for (const auto& parent : tit->second.extends) worklist.push_back(parent);
                    }
                }
                if (call_result_type) {
                    set_register_language_type(result, call_result_type);
                    set_register_abi_type(result, language_type_to_abi_type(call_result_type));
                }
                LIR_Inst inst(LIR_Op::TraitCallMethod, result, 0, 0);
                inst.result_type = (call_result_type ? language_type_to_abi_type(call_result_type) : Type::I64);
                inst.func_name = method_name;
                inst.type_name = trait_name;
                inst.call_args = arg_regs;
                emit_instruction(inst);
                return result;
            }
        }

        // Frame method call
        std::string full_name;
        if (resolved_object_type && resolved_object_type->tag == TypeTag::Frame) {
            auto ft = std::get_if<FrameType>(&resolved_object_type->extra);
            if (ft) {
                std::string resolved_frame_name = resolve_frame_name_for_method(ft->name, method_name);
                
                // Check if this is a field access (function pointer stored in a field)
                // rather than a method call
                std::string frame_method_name = find_frame_or_trait_method(resolved_frame_name, method_name);
                auto frame_it = frame_table_.find(resolved_frame_name);
                if (frame_method_name.empty() && frame_it != frame_table_.end() && frame_it->second.declaration) {
                    const auto& frame_decl = frame_it->second.declaration;
                    for (size_t i = 0; i < frame_decl->fields.size(); ++i) {
                        const auto& field = frame_decl->fields[i];
                        if (field->name == method_name) {
                            // This is a field, not a method
                            // Get the field value and use CallIndirect
                            Reg field_reg = allocate_register();
                            emit_instruction(LIR_Inst(LIR_Op::FrameGetField, Type::Ptr, field_reg, object_reg, static_cast<uint32_t>(i)));
                            
                            // Now call through the function pointer. The explicit
                            // arguments were already emitted into arg_regs (after the
                            // receiver slot) above; reusing them avoids evaluating
                            // side-effecting argument expressions a second time.
                            std::vector<Reg> indirect_args(arg_regs.begin() + 1, arg_regs.end());
                            
                            Type abi_type = Type::Void;
                            if (expr.inferred_type) {
                                abi_type = language_type_to_abi_type(expr.inferred_type);
                                set_register_language_type(result, expr.inferred_type);
                            }
                            
                            LIR_Inst call_inst(LIR_Op::CallIndirect, abi_type, result, field_reg, 0);
                            call_inst.call_args = indirect_args;
                            emit_instruction(call_inst);
                            return result;
                        }
                    }
                }
                
                full_name = find_frame_or_trait_method(resolved_frame_name, method_name);
                if (full_name.empty()) {
                    full_name = resolved_frame_name + "." + method_name;
                }
            }
        }

        if (!full_name.empty()) {
            LIR_Inst inst(LIR_Op::Call, result, full_name, arg_regs);
            inst.func_name = full_name;
            for (size_t i = 0; i < arg_regs.size(); ++i) {
                Type arg_abi = Type::I64;
                if (i > 0 && i - 1 < expr.arguments.size() && expr.arguments[i - 1] && expr.arguments[i - 1]->inferred_type) {
                    arg_abi = language_type_to_abi_type(expr.arguments[i - 1]->inferred_type);
                } else if (auto lang_type = get_register_language_type(arg_regs[i])) {
                    arg_abi = language_type_to_abi_type(lang_type);
                } else {
                    arg_abi = get_register_abi_type(arg_regs[i]);
                }
                inst.call_arg_types.push_back(arg_abi);
            }
            if (expr.inferred_type) {
                inst.result_type = language_type_to_abi_type(expr.inferred_type);
                set_register_type(result, expr.inferred_type);
                set_register_language_type(result, expr.inferred_type);
                set_register_abi_type(result, language_type_to_abi_type(expr.inferred_type));
            }
            emit_instruction(inst);
            return result;
        }

        report_error("Unresolved method: " + method_name);
        return 0;
    }

    // A callable expression (including a returned callable) uses the same
    // evaluated target and ownership events as a callable variable.
    Reg callable = emit_expr(*expr.callee);
    std::vector<Reg> arguments;
    for (const auto& argument : expr.arguments) arguments.push_back(emit_argument(*argument, arguments.size()));
    Reg result = allocate_register();
    Type result_type = expr.inferred_type ? language_type_to_abi_type(expr.inferred_type) : Type::Ptr;
    LIR_Inst call(LIR_Op::CallIndirect, result_type, result, callable, UINT32_MAX);
    call.call_args = arguments;
    emit_instruction(call);
    if (expr.inferred_type) {
        set_register_type(result, expr.inferred_type);
        set_register_language_type(result, expr.inferred_type);
    }
    return result;
}


Reg Generator::emit_assign_expr(LM::Frontend::AST::AssignExpr& expr) {
    // Destructive string-concat rewrite: `x = x + rhs` lowers to the same
    // destructive form as `x += rhs` (STR_CONCAT dst, dst, rhs) so the VM can
    // append in place when x is exclusively owned. Only applies to plain
    // variable assignment of an already-bound String local that is neither
    // atomic nor closure-captured.
    if (!expr.name.empty() && !expr.object &&
        expr.op == LM::Frontend::TokenType::EQUAL && !is_atomic_binding(expr) &&
        (env_register_ == UINT32_MAX ||
         std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(),
                   expr.name) == current_lambda_captures_.end())) {
        auto binary = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr.value);
        if (binary && binary->op == LM::Frontend::TokenType::PLUS && binary->left) {
            std::vector<std::shared_ptr<LM::Frontend::AST::Expression>> terms;
            std::function<void(const std::shared_ptr<LM::Frontend::AST::Expression>&)> flatten = [&](const std::shared_ptr<LM::Frontend::AST::Expression>& e) {
                auto b = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(e);
                if (b && b->op == LM::Frontend::TokenType::PLUS) {
                    flatten(b->left);
                    flatten(b->right);
                } else {
                    terms.push_back(e);
                }
            };
            flatten(expr.value);
            auto first_var = terms.empty() ? nullptr : std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(terms[0]);
            if (first_var && first_var->name == expr.name && terms.size() >= 2) {
                Reg dst = resolve_variable(expr.name);
                TypePtr dst_type = dst != UINT32_MAX ? get_register_type(dst) : nullptr;
                if (dst_type && dst_type->tag == TypeTag::String) {
                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                    for (size_t ti = 1; ti < terms.size(); ++ti) {
                        Reg value = emit_expr(*terms[ti]);
                        emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, dst, dst, value));
                        set_register_type(dst, string_type);
                        mark_binding_dirty(dst);
                    }
                    return dst;
                }
            }
        }
    }

    Reg value = emit_expr(*expr.value);
    if (!expr.name.empty() && !expr.object && is_atomic_binding(expr)) {
        Reg cell = atomic_cell(expr.name);
        LIR_Op operation;
        if (expr.op == LM::Frontend::TokenType::EQUAL) operation = LIR_Op::FrameSetFieldAtomic;
        else if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL) operation = LIR_Op::FrameFieldAtomicAdd;
        else if (expr.op == LM::Frontend::TokenType::MINUS_EQUAL) operation = LIR_Op::FrameFieldAtomicSub;
        else { report_error("Unsupported atomic compound assignment operator"); return value; }
        emit_instruction(LIR_Inst(operation, Type::Void, cell, 0, value));
        return atomic_read(cell);
    }


    // Ownership transfer: If we assign a frame instance to a field, 
    // it's no longer managed by the current scope.
    if (expr.object && expr.member) {
        // Find if 'value' corresponds to a frame instance in current scope
        Reg source_reg = value;

        // Follow Mov chains to find original allocation
        for (auto it = current_function_->instructions.rbegin(); it != current_function_->instructions.rend(); ++it) {
            if (it->op == LIR_Op::Mov && it->dst == source_reg) {
                source_reg = it->a;
            }
        }

        if (!scope_stack_.empty()) {
            auto& scope = scope_stack_.back();
            for (auto it = scope.frame_instances.begin(); it != scope.frame_instances.end(); ++it) {
                if (it->second == source_reg) {
                    // Transfer ownership to the object field
                    scope.frame_instances.erase(it);
                    // Emit RegionMove to transfer ownership to container's region
                    if (!generator_region_stack_.empty()) {
                        uint32_t target_region = generator_region_stack_.back();
                        emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, value, target_region, 0));
                    }
                    break;
                }
            }
        }
    }
    
    // For assignments to captured variables inside a closure, write through the
    // closure environment tuple so subsequent reads and calls observe the update.
    if (!expr.name.empty() && env_register_ != UINT32_MAX) {
        auto captured_it = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), expr.name);
        if (captured_it != current_lambda_captures_.end()) {
            size_t captured_index = std::distance(current_lambda_captures_.begin(), captured_it);
            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(static_cast<int64_t>(captured_index + 1))));
            emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, env_register_, idx_reg, value));
            return value;
        }
    }

    // For simple variable assignment
    if (!expr.name.empty()) {
        // Track length aliases: `n = xs.len()`.
        if (expr.op == LM::Frontend::TokenType::EQUAL && expr.value) {
            auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(expr.value.get());
            if (call && call->arguments.empty() && call->namedArgs.empty()) {
                auto mem = dynamic_cast<LM::Frontend::AST::MemberExpr*>(call->callee.get());
                if (mem && mem->name == "len" && !mem->isSafeAccess) {
                    if (auto var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(mem->object.get())) {
                        record_length_alias(expr.name, var->name);
                    }
                }
            }
        }
        // Get the existing register for this variable
        Reg dst = resolve_variable(expr.name);
        if (dst == UINT32_MAX) {
            std::string global_name = (!current_module_.empty() && current_module_ != "root") ? (current_module_ + "." + expr.name) : expr.name;
            if (global_variables_.count(global_name) || global_variables_.count(expr.name)) {
                std::string target_name = global_variables_.count(global_name) ? global_name : expr.name;
                if (expr.op != LM::Frontend::TokenType::EQUAL) {
                    Reg cur_val = allocate_register();
                    LIR_Inst load_inst(LIR_Op::LoadGlobal, Type::Ptr, cur_val, 0, 0);
                    load_inst.func_name = target_name;
                    emit_instruction(load_inst);
                    Type abi_type = language_type_to_abi_type(expr.inferred_type);
                    LIR_Op bin_op = compound_binary_op(expr.op);
                    emit_instruction(LIR_Inst(bin_op, abi_type, cur_val, cur_val, value));
                    value = cur_val;
                }
                LIR_Inst store_inst(LIR_Op::StoreGlobal, Type::Void, 0, value, 0);
                store_inst.func_name = target_name;
                emit_instruction(store_inst);
                return value;
            }
            // Variable doesn't exist, allocate a new one
            dst = allocate_register();
            bind_variable(expr.name, dst);
        }
        
        // Handle compound assignment operators
        if (expr.op != LM::Frontend::TokenType::EQUAL) {
            // For compound assignment (+=, -=, *=, /=, %=), we need to:
            // 1. Load current value
            // 2. Perform operation with new value
            // 3. Store result back
            
            // Convert the TypePtr to ABI Type for the instruction
            Type abi_type = language_type_to_abi_type(expr.inferred_type);
            
            // Check if this should be string concatenation instead of arithmetic
            if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL) {
                // Get the type of the left operand (current variable value)
                TypePtr dst_type = get_register_type(dst);
                if (dst_type && dst_type->tag == TypeTag::String) {
                    // String += something -> use string concatenation
                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                    emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, dst, dst, value));
                    set_register_type(dst, string_type);
                    mark_binding_dirty(dst);
                    return dst;
                }
            }
            
            LIR_Op bin_op = compound_binary_op(expr.op);
            if (bin_op == LIR_Op::Nop) {
                report_error("Unsupported compound assignment operator");
                return value;
            }
            // Compute into a temporary, then Mov into dst — the same shape a
            // plain `dst = dst op rhs` assignment produces. Writing the binop
            // result directly into dst skips the domain conversion the Mov
            // performs: an `any`-typed rhs makes the binop yield a tagged
            // LmValue word, which must be untagged before it lands in an
            // int-typed local's raw-int64 slot.
            Reg folded = allocate_register();
            emit_instruction(LIR_Inst(bin_op, abi_type, folded, dst, value));
            set_register_type(folded, expr.inferred_type
                ? expr.inferred_type : get_register_type(value));
            emit_instruction(LIR_Inst(LIR_Op::Mov, abi_type, dst, folded, 0));
        } else {
            // Simple assignment - just move the value
            // Set type BEFORE emitting so it's available during emit_instruction
            set_register_type(dst, get_register_type(value));
            
            // Convert the TypePtr to ABI Type for the instruction
            Type abi_type = language_type_to_abi_type(expr.inferred_type);
            
            emit_instruction(LIR_Inst(LIR_Op::Mov, abi_type, dst, value, 0));
        }
        // No need to update binding since we're using the existing register
        mark_binding_dirty(dst);
        return dst;
    } else if (expr.object) {
        // For member or index assignment
        if (expr.member.has_value()) {
            // Module variable write (e.g., `state.counter = 41`): lower to a
            // StoreGlobal on the qualified module symbol, mirroring the
            // member-read path, instead of frame-field storage.
            std::string assign_obj_path = get_expr_qualified_path(expr.object.get());
            if (!assign_obj_path.empty() && !qualified_path_is_local(assign_obj_path)) {
                auto alias_it = import_aliases_.find(assign_obj_path);
                if (alias_it != import_aliases_.end()) {
                    std::string qualified_name = alias_it->second + "." + expr.member.value();
                    if (global_variables_.count(qualified_name)) {
                        Reg stored = value;
                        if (expr.op != LM::Frontend::TokenType::EQUAL) {
                            Reg cur_val = allocate_register();
                            LIR_Inst load_inst(LIR_Op::LoadGlobal, Type::Ptr, cur_val, 0, 0);
                            load_inst.func_name = qualified_name;
                            emit_instruction(load_inst);
                            Type abi_type = language_type_to_abi_type(expr.inferred_type);
                            LIR_Op bin_op = compound_binary_op(expr.op);
                            if (bin_op == LIR_Op::Nop) {
                                report_error("Unsupported compound assignment operator");
                                return value;
                            }
                            emit_instruction(LIR_Inst(bin_op, abi_type, cur_val, cur_val, value));
                            stored = cur_val;
                        }
                        LIR_Inst store_inst(LIR_Op::StoreGlobal, Type::Void, 0, stored, 0);
                        store_inst.func_name = qualified_name;
                        emit_instruction(store_inst);
                        return stored;
                    }
                }
            }
            // Field assignment: obj.field = value
            Reg object_reg = emit_checked_dereference(*expr.object, emit_expr(*expr.object), true);
            std::string field_name = expr.member.value();
            
            // Get the type of the object to find the correct frame
            TypePtr object_type = (dynamic_cast<LM::Frontend::AST::ThisExpr*>(expr.object.get()) && this_register_ != UINT32_MAX)
                ? get_register_language_type(this_register_)
                : expr.object->inferred_type;
            TypePtr resolved_object_type = resolve_underlying_type(object_type);
            if (resolved_object_type && resolved_object_type->tag == TypeTag::Frame) {
                auto frame_type_info = std::get_if<FrameType>(&resolved_object_type->extra);
                if (frame_type_info) {
                    std::string resolved_name = resolve_qualified_frame_name(frame_type_info->name);
                    // Short frame names can collide across modules; try every
                    // same-named frame and use the one that declares the field,
                    // mirroring the member-read path below.
                    std::vector<std::string> candidates;
                    candidates.push_back(resolved_name);
                    std::string wsuffix = frame_type_info->name;
                    size_t wsd = wsuffix.rfind('.');
                    if (wsd != std::string::npos) wsuffix = wsuffix.substr(wsd + 1);
                    for (const auto& [frame_key, frame_info] : frame_table_) {
                        if (frame_key == resolved_name || frame_key == wsuffix) continue;
                        if (frame_key.length() > wsuffix.length() &&
                            frame_key.substr(frame_key.length() - wsuffix.length() - 1) == "." + wsuffix) {
                            candidates.push_back(frame_key);
                        }
                    }
                    for (const auto& cand_name : candidates) {
                    auto it = frame_table_.find(cand_name);
                    if (it == frame_table_.end()) continue;
                    auto offset_it = it->second.field_offsets.find(field_name);
                    if (offset_it == it->second.field_offsets.end()) continue;
                    {
                        // Check visibility
                        auto vis_it = it->second.field_visibilities.find(field_name);
                        if (vis_it != it->second.field_visibilities.end()) {
                            if (!is_visible(vis_it->second, cand_name)) {
                                report_error("Cannot access " + LM::Frontend::AST::visibilityToString(vis_it->second) +
                                           " field '" + field_name + "' of frame '" + cand_name + "'");
                                return 0;
                            }
                        }

                            // Found the field - emit FrameSetField
                            LIR_Op set_op = LIR_Op::FrameSetField;
                            if (is_in_concurrency_context()) {
                                if (expr.op == LM::Frontend::TokenType::EQUAL) {
                                    set_op = LIR_Op::FrameSetFieldAtomic;
                                } else if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL) {
                                    set_op = LIR_Op::FrameFieldAtomicAdd;
                                } else if (expr.op == LM::Frontend::TokenType::MINUS_EQUAL) {
                                    set_op = LIR_Op::FrameFieldAtomicSub;
                                }
                            }

                            // `obj.field op= rhs` is a read-modify-write. The atomic
                            // opcodes selected above fold the current value in, but a
                            // plain FrameSetField stores exactly what it is handed, and
                            // `value` here is only the right-hand side. Storing it
                            // directly discarded the field's previous contents, so
                            // `x = 5; x.field += 1` yielded 1 instead of 6.
                            Reg stored = value;
                            if (!is_in_concurrency_context() &&
                                expr.op != LM::Frontend::TokenType::EQUAL) {
                                LIR_Op bin_op = compound_binary_op(expr.op);
                                if (bin_op == LIR_Op::Nop) {
                                    report_error("Unsupported compound assignment operator on field");
                                    return value;
                                }

                                size_t field_index = static_cast<size_t>(offset_it->second);
                                TypePtr field_lang_type =
                                    (field_index < it->second.fields.size())
                                        ? it->second.fields[field_index].second
                                        : expr.inferred_type;
                                Type field_abi_type = language_type_to_abi_type(field_lang_type);

                                Reg current = allocate_register();
                                emit_instruction(LIR_Inst(LIR_Op::FrameGetField, field_abi_type, current,
                                                          object_reg, static_cast<uint32_t>(offset_it->second)));
                                set_register_language_type(current, field_lang_type);
                                set_register_abi_type(current, field_abi_type);
                                set_register_type(current, field_lang_type);

                                if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL && field_lang_type &&
                                    field_lang_type->tag == TypeTag::String) {
                                    // `field += str` concatenates rather than adds.
                                    emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, current, current, value));
                                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                                    set_register_language_type(current, string_type);
                                    set_register_type(current, string_type);
                                } else {
                                    emit_instruction(LIR_Inst(bin_op, field_abi_type, current, current, value));
                                }
                                stored = current;
                            }

                            emit_instruction(LIR_Inst(set_op, Type::Void, object_reg, static_cast<uint32_t>(offset_it->second), stored));
                            return stored;
                        }
                    }
                }
            } else {
                // Fallback: search all frames
                for (const auto& [frame_name, frame_info] : frame_table_) {
                    auto offset_it = frame_info.field_offsets.find(field_name);
                    if (offset_it != frame_info.field_offsets.end()) {
                        // Same read-modify-write contract as the resolved path above:
                        // a plain FrameSetField stores exactly what it is handed, so a
                        // compound operator must fold in the field's current value.
                        Reg stored = value;
                        if (expr.op != LM::Frontend::TokenType::EQUAL) {
                            LIR_Op bin_op = compound_binary_op(expr.op);
                            if (bin_op == LIR_Op::Nop) {
                                report_error("Unsupported compound assignment operator on field");
                                return value;
                            }
                            size_t field_index = static_cast<size_t>(offset_it->second);
                            TypePtr field_lang_type =
                                (field_index < frame_info.fields.size())
                                    ? frame_info.fields[field_index].second
                                    : expr.inferred_type;
                            Type field_abi_type = language_type_to_abi_type(field_lang_type);

                            Reg current = allocate_register();
                            emit_instruction(LIR_Inst(LIR_Op::FrameGetField, field_abi_type, current,
                                                      object_reg, static_cast<uint32_t>(offset_it->second)));
                            set_register_language_type(current, field_lang_type);
                            set_register_abi_type(current, field_abi_type);
                            set_register_type(current, field_lang_type);

                            if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL && field_lang_type &&
                                field_lang_type->tag == TypeTag::String) {
                                emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, current, current, value));
                                auto string_type = std::make_shared<::Type>(::TypeTag::String);
                                set_register_language_type(current, string_type);
                                set_register_type(current, string_type);
                            } else {
                                emit_instruction(LIR_Inst(bin_op, field_abi_type, current, current, value));
                            }
                            stored = current;
                        }
                        emit_instruction(LIR_Inst(LIR_Op::FrameSetField, Type::Void, object_reg,
                                                  static_cast<uint32_t>(offset_it->second), stored));
                        return stored;
                    }
                }
            }
            
            report_error("Unknown field for assignment: " + field_name +
                         " (line " + std::to_string(expr.line) + ", fn " + current_function_name_ +
                         ", module " + current_module_ + ")");
            return 0;
        } else {
            // Index assignment - handle dict/list/tuple element assignment
            Reg object_reg = emit_checked_dereference(*expr.object, emit_expr(*expr.object), true);
            Reg index_reg = emit_expr(*expr.index);
            
            TypePtr object_type = get_register_language_type(object_reg);
            if (!object_type && expr.object && expr.object->inferred_type) {
                object_type = expr.object->inferred_type;
            }

            // Pick the container-specific read/write opcodes up front. The RegisterVM
            // happens to dispatch ListSet/DictSet on the runtime type_id, so emitting
            // DictSet for a tuple would work there, but other backends must implement
            // the exact instruction the LIR names (AGENTS.md backend conformance), so
            // the generator has to be truthful about which container it is targeting.
            bool is_tuple = object_type &&
                (object_type->tag == ::TypeTag::Tuple || object_type->tag == ::TypeTag::Frame);
            bool is_dict = object_type && object_type->tag == ::TypeTag::Dict;
            bool is_list = object_type && object_type->tag == ::TypeTag::List;

            // Unknown/`any` containers keep the historical fallback (read via
            // ListIndex, write via DictSet); only a proven list/tuple is dispatched
            // to its dedicated opcode.
            LIR_Op get_op = is_dict ? LIR_Op::DictGet : (is_tuple ? LIR_Op::TupleGet : LIR_Op::ListIndex);
            LIR_Op set_op = is_list ? LIR_Op::ListSet : (is_tuple ? LIR_Op::TupleSet : LIR_Op::DictSet);

            // Bound-proven range-loop store: same proof as bound-proven
            // ListIndex fetches — the loop header re-reads xs.len() and
            // compares i < len immediately before the body, and neither the
            // index nor list registers may be rewritten between the header
            // check and this access. imm|=0x1 lets the AOT backend emit a
            // straight-line store with no bounds/null/type CFG.
            const bool index_bound_proven = is_list &&
                range_index_bound_proven(expr.object.get(), expr.index.get(),
                                         object_reg, index_reg) ? 1 : 0;

            // `coll[i] op= rhs` is a read-modify-write too, exactly like the field
            // case above: the Set opcodes store precisely the value they are given,
            // and `value` is only the right-hand side. Reading the current element
            // and folding in the operator is what makes `l[0] += 5` yield 10 rather
            // than 5.
            Reg stored = value;
            if (expr.op != LM::Frontend::TokenType::EQUAL) {
                LIR_Op bin_op = compound_binary_op(expr.op);
                if (bin_op == LIR_Op::Nop) {
                    report_error("Unsupported compound assignment operator on index");
                    return value;
                }

                TypePtr result_type = expr.inferred_type
                    ? expr.inferred_type
                    : std::make_shared<::Type>(::TypeTag::Any);
                Type abi_type = language_type_to_abi_type(result_type);

                Reg current = allocate_register();
                emit_instruction(LIR_Inst(get_op, abi_type, current, object_reg, index_reg, index_bound_proven));
                set_register_language_type(current, result_type);
                set_register_abi_type(current, abi_type);
                set_register_type(current, result_type);

                if (expr.op == LM::Frontend::TokenType::PLUS_EQUAL && result_type &&
                    result_type->tag == TypeTag::String) {
                    // Element-wise string concatenation, not arithmetic addition.
                    emit_instruction(LIR_Inst(LIR_Op::STR_CONCAT, Type::Ptr, current, current, value));
                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                    set_register_language_type(current, string_type);
                    set_register_type(current, string_type);
                } else {
                    emit_instruction(LIR_Inst(bin_op, abi_type, current, current, value));
                }
                stored = current;
            }

            emit_instruction(LIR_Inst(set_op, Type::Void, object_reg, index_reg, stored, index_bound_proven));
            return stored;
        }
    } else {
        report_error("Invalid assignment target");
        return 0;
    }
}


Reg Generator::emit_call_closure_expr(LM::Frontend::AST::CallClosureExpr& expr) {
    // Handle closure calls - calling a function stored in a variable
    // This enables first-order functions and closures
    
    // Evaluate the closure expression
    Reg closure_reg = emit_expr(*expr.closure);
    
    // Evaluate all positional arguments
    std::vector<Reg> arg_regs;
    arg_regs.reserve(expr.arguments.size());
    for (const auto& arg : expr.arguments) {
        Reg arg_reg = emit_expr(*arg);
        arg_regs.push_back(arg_reg);
    }
    
    // Handle named arguments
    std::unordered_map<std::string, Reg> named_arg_regs;
    for (const auto& [name, arg] : expr.namedArgs) {
        Reg arg_reg = emit_expr(*arg);
        named_arg_regs[name] = arg_reg;
    }
    
    // Create a result register
    Reg result = allocate_register();
    
    // Emit closure call instruction
    Type abi_type = Type::Void;
    if (expr.inferred_type) {
        abi_type = language_type_to_abi_type(expr.inferred_type);
    }

    LIR_Inst call_inst(LIR_Op::CallIndirect, abi_type, result, closure_reg, 0);
    call_inst.call_args = arg_regs;
    emit_instruction(call_inst);
    
    // Set return type based on inference
    if (expr.inferred_type) {
        set_register_type(result, expr.inferred_type);
    } else {
        set_register_type(result, std::make_shared<::Type>(::TypeTag::Int));
    }
    
    return result;
}


Reg Generator::emit_list_expr(LM::Frontend::AST::ListExpr& expr) {
    // Create a new list using ListCreate operation
    Reg list_reg = allocate_register();
    Type abi_type = language_type_to_abi_type(expr.inferred_type);
    
    // Emit ListCreate instruction with initial capacity hint
    emit_instruction(LIR_Inst(LIR_Op::ListCreate, abi_type, list_reg, 0, 0, static_cast<Imm>(expr.elements.size())));
    set_register_type(list_reg, expr.inferred_type);
    set_register_language_type(list_reg, expr.inferred_type);
    
    // Append elements to the list
    for (const auto& element : expr.elements) {
        Reg element_reg = emit_expr(*element);
        Reg temp = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListAppend, Type::Void, temp, list_reg, element_reg));
    }
    
    return list_reg;
}


Reg Generator::emit_grouping_expr(LM::Frontend::AST::GroupingExpr& expr) {
    return emit_expr(*expr.expression);
}


// Nullable references may be compared or copied, but dereferencing one must
// execute the strict validity obligation. Proven-local objects have no handle.
Reg Generator::emit_checked_dereference(LM::Frontend::AST::Expression& object, Reg value, bool writable, bool nullable) {
    if (!ownership_facts_) return value;
    auto fact = ownership_facts_->nodes.find(object.memory_info.semantic_id);
    if (fact == ownership_facts_->nodes.end()) return value;
    auto handle = checked_references_.find(fact->second.binding);
    if (handle == checked_references_.end()) return value;
    auto resolved = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::RefResolve, Type::Ptr, resolved, handle->second, UINT32_MAX,
                             (writable ? Memory::ReferenceWritable : 0) | (nullable ? Memory::ReferenceNullable : 0)));
    if (object.inferred_type) set_register_language_type(resolved, object.inferred_type);
    return resolved;
}

// `xs[i]` inside `iter (i in 0..xs.len())` is provably in bounds when:
//  - the index object/index are plain variables matching an active
//    RangeBoundProof (same names, same resolved registers, same function),
//  - neither the loop variable nor the list register is written by any
//    instruction emitted between the body start and this access. Writes
//    after this point cannot affect this fetch; writes in earlier
//    iterations are re-checked by the header's fresh xs.len() compare.
// Calls cannot shrink a builtin list (no remove/pop ops exist; append only
// grows, and the header re-reads len), and captured-variable accesses
// resolve to different registers so they fail the reg equality checks.
bool Generator::range_index_bound_proven(LM::Frontend::AST::IndexExpr& expr, Reg object_reg, Reg index_reg) {
    return range_index_bound_proven(expr.object.get(), expr.index.get(), object_reg, index_reg);
}

bool Generator::range_index_bound_proven(LM::Frontend::AST::Expression* object_expr,
                                         LM::Frontend::AST::Expression* index_expr,
                                         Reg object_reg, Reg index_reg) {
    auto obj_var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(object_expr);
    auto idx_var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(index_expr);
    if (!obj_var || !idx_var || object_reg == UINT32_MAX || index_reg == UINT32_MAX) return false;
    for (auto it = range_bound_proofs_.rbegin(); it != range_bound_proofs_.rend(); ++it) {
        const auto& p = *it;
        if (p.loop_var != idx_var->name || p.list_var != obj_var->name) continue;
        if (p.function != current_function_.get()) continue;
        if (p.trusted) {
            // Trusted facts do not track a fixed register or write set; the
            // programmer asserts the index stays in bounds.
            return true;
        }
        if (p.loop_var_reg == UINT32_MAX || p.list_reg == UINT32_MAX) continue;
        if (resolve_variable(p.loop_var) != p.loop_var_reg ||
            resolve_variable(p.list_var) != p.list_reg) continue;
        if (object_reg != p.list_reg || index_reg != p.loop_var_reg) continue;
        bool written = false;
        const auto& instrs = current_function_->instructions;
        size_t scan_end = (p.body_end > p.body_start) ? p.body_end : instrs.size();
        for (size_t pc = p.body_start; pc < scan_end; ++pc) {
            const auto& in = instrs[pc];
            if (in.dst != p.loop_var_reg && in.dst != p.list_reg) continue;
            if (in.result_type == LIR::Type::Void) continue;
            switch (in.op) {
                case LIR::LIR_Op::Jump: case LIR::LIR_Op::JumpIfFalse: case LIR::LIR_Op::JumpIf:
                case LIR::LIR_Op::Label: case LIR::LIR_Op::Nop: case LIR::LIR_Op::Return:
                case LIR::LIR_Op::Ret:
                    break;
                default:
                    written = true;
                    break;
            }
            if (written) break;
        }
        if (!written) return true;
        return false;
    }
    return false;
}

Reg Generator::emit_index_expr(LM::Frontend::AST::IndexExpr& expr) {
    // Evaluate the object (list/dict/tuple/string)
    Reg object_reg = emit_checked_dereference(*expr.object, emit_expr(*expr.object));
    
    // Evaluate the index
    Reg index_reg = emit_expr(*expr.index);
    
    // Determine result type
    TypePtr result_type = nullptr;
    if (expr.inferred_type) {
        result_type = expr.inferred_type;
    } else {
        // Default to any type if not inferred
        result_type = std::make_shared<::Type>(::TypeTag::Any);
    }
    
    // Check the object type to use the appropriate operation
    TypePtr object_type = get_register_language_type(object_reg);
    if (!object_type && expr.object && expr.object->inferred_type) {
        object_type = expr.object->inferred_type;
    }
    if (object_type && (object_type->tag == ::TypeTag::Tuple || object_type->tag == ::TypeTag::Frame)) {
        // Use TupleGet for tuples
        Reg result_reg = allocate_register();
        Type abi_type = language_type_to_abi_type(result_type);
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, abi_type, result_reg, object_reg, index_reg));
        set_register_type(result_reg, result_type);
        set_register_language_type(result_reg, result_type);
        return result_reg;
    } else if (object_type && object_type->tag == ::TypeTag::Dict) {
        // Use DictGet for dictionaries. Dict storage is uniformly tagged
        // LmValue words and a missing key yields nil, so the result must
        // stay in the erased domain even when the declared value type is
        // scalar — a raw int/float register cannot represent nil.
        Reg result_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::DictGet, Type::Ptr, result_reg, object_reg, index_reg));
        tag_register_erased(result_reg);
        return result_reg;
    } else if (object_type && object_type->tag == ::TypeTag::String) {
        // Use StringIndex for strings
        Reg result_reg = allocate_register();
        Type abi_type = language_type_to_abi_type(result_type);
        emit_instruction(LIR_Inst(LIR_Op::StringIndex, abi_type, result_reg, object_reg, index_reg));
        set_register_type(result_reg, result_type);
        set_register_language_type(result_reg, result_type);  // Ensure language type is set
        return result_reg;
    } else {
        // Use ListIndex for lists and other types
        Reg result_reg = allocate_register();
        const bool proven = (synthesized_fused_depth_ > 0) ||
                            range_index_bound_proven(expr, object_reg, index_reg);
        // A non-proven access can yield nil on out-of-bounds; raw scalar
        // domains (int/uint/float/bool/decimal element types) cannot
        // represent nil, so those results stay in the erased tagged-word
        // domain — the same contract DictGet uses. Proven accesses cannot
        // go out of bounds and keep the element's raw scalar domain.
        auto needs_erased = [](const TypePtr& t) -> bool {
            if (!t) return false;
            switch (t->tag) {
                case ::TypeTag::Bool:
                case ::TypeTag::Int: case ::TypeTag::Int8: case ::TypeTag::Int16:
                case ::TypeTag::Int32: case ::TypeTag::Int64:
                case ::TypeTag::UInt: case ::TypeTag::UInt8: case ::TypeTag::UInt16:
                case ::TypeTag::UInt32: case ::TypeTag::UInt64:
                case ::TypeTag::Float32: case ::TypeTag::Float64:
                case ::TypeTag::Decimal2: case ::TypeTag::Decimal4: case ::TypeTag::Decimal6:
                    return true;
                default:
                    return false;
            }
        };
        const bool erase_result = !proven && needs_erased(result_type);
        Type abi_type = erase_result ? Type::Ptr : language_type_to_abi_type(result_type);
        LIR_Inst inst(LIR_Op::ListIndex, abi_type, result_reg, object_reg, index_reg, proven ? 1u : 0u);
        emit_instruction(inst);
        if (erase_result) {
            tag_register_erased(result_reg);
        } else {
            set_register_type(result_reg, result_type);
            set_register_language_type(result_reg, result_type);  // Ensure language type is set
        }
        return result_reg;
    }
}


Reg Generator::emit_module_member_value(const std::string& qualified_name, const TypePtr& inferred_type) {
    // Functions are not stored in globals_ -- only module variables are
    // (global_variables_ is fully populated in Pass 0). A function used as a
    // value must lower to its name string, the same representation
    // emit_variable_expr uses for same-module fn names. The discriminator is
    // "fn-typed and not a known module variable": a module `pub var` of
    // function type must still LoadGlobal, while `mod.fn` must not.
    ModuleSymbolInfo* symbol = resolve_module_symbol(qualified_name);
    const bool is_known_var = global_variables_.count(qualified_name) != 0;
    const bool looks_fn = (inferred_type && inferred_type->tag == TypeTag::Function) ||
        function_table_.count(qualified_name) ||
        LIRFunctionManager::getInstance().hasFunction(qualified_name) ||
        BuiltinUtils::isBuiltinFunction(qualified_name);
    const bool is_fn_value = !is_known_var && ((symbol && symbol->is_function) || looks_fn);
    if (is_fn_value) {
        Reg func_reg = allocate_register();
        auto func_type = std::make_shared<::Type>(::TypeTag::Function);
        Backend::Value name_val = BOX_PTR(lm_str_from_cstr(qualified_name.c_str()));
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, func_reg, name_val));
        set_register_language_type(func_reg, func_type);
        set_register_abi_type(func_reg, Type::Ptr);
        return func_reg;
    }

    Reg result = allocate_register();
    LIR_Inst load_inst(LIR_Op::LoadGlobal, Type::Ptr, result, 0, 0);
    load_inst.func_name = qualified_name;
    emit_instruction(load_inst);

    if (inferred_type) {
        set_register_language_type(result, inferred_type);
        set_register_abi_type(result, language_type_to_abi_type(inferred_type));
    } else {
        auto any_type = std::make_shared<::Type>(::TypeTag::Any);
        set_register_language_type(result, any_type);
        set_register_abi_type(result, language_type_to_abi_type(any_type));
    }
    return result;
}

std::string Generator::resolve_imported_symbol_name(const std::string& name) {
    // Bare names (no module qualifier) that reach the variable fallback may be
    // show-imported symbols: `import std.events show push_quit_event` binds the
    // name for calls, but the symbol only exists under its defining module's
    // qualified name. Scan loaded module ASTs for module-level functions and
    // variables whose unqualified name matches. ModuleManager is populated
    // before generation, so this works regardless of signature pass ordering.
    if (name.find('.') != std::string::npos) return "";

    std::vector<std::string> candidates;
    auto& manager = LM::Frontend::ModuleManager::getInstance();
    for (const auto& [path, module] : manager.get_all_modules()) {
        if (path == "root" || !module || !module->ast) continue;
        for (const auto& stmt : module->ast->statements) {
            if (!stmt) continue;
            if (auto func = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(stmt)) {
                if (!func->isStaged && func->name == name) {
                    candidates.push_back(path + "." + name);
                }
            } else if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(stmt)) {
                if (var->name == name) {
                    candidates.push_back(path + "." + name);
                }
            }
        }
    }
    if (candidates.empty()) return "";
    if (candidates.size() == 1) return candidates[0];

    // Multiple modules export this name: prefer the current module, then any
    // module actually imported into the current context.
    std::unordered_set<std::string> preferred;
    if (!current_module_.empty() && current_module_ != "root") {
        preferred.insert(current_module_);
    }
    for (const auto& [alias, mod_path] : import_aliases_) {
        preferred.insert(mod_path);
    }
    for (const auto& candidate : candidates) {
        const size_t dot = candidate.find_last_of('.');
        if (dot != std::string::npos && preferred.count(candidate.substr(0, dot))) {
            return candidate;
        }
    }
    std::sort(candidates.begin(), candidates.end());
    return candidates[0];
}

bool Generator::current_module_declares_var(const std::string& name) {
    // True when the CURRENT module (including the root file, which
    // resolve_imported_symbol_name skips) declares a top-level variable
    // with this unqualified name. Local declarations must win over
    // same-named symbols in other modules.
    std::string path = (current_module_.empty() || current_module_ == "root") ? "root" : current_module_;
    auto& manager = LM::Frontend::ModuleManager::getInstance();
    auto modules = manager.get_all_modules();
    auto it = modules.find(path);
    if (it == modules.end() || !it->second || !it->second->ast) return false;
    for (const auto& stmt : it->second->ast->statements) {
        if (!stmt) continue;
        if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(stmt)) {
            if (var->name == name) return true;
        }
    }
    return false;
}

bool Generator::current_module_declares_function(const std::string& name) {
    // True when the CURRENT module declares a top-level function with this
    // unqualified name. Local functions must win over same-named symbols in
    // other modules when resolving bare call targets.
    std::string path = (current_module_.empty() || current_module_ == "root") ? "root" : current_module_;
    auto& manager = LM::Frontend::ModuleManager::getInstance();
    auto modules = manager.get_all_modules();
    auto it = modules.find(path);
    if (it == modules.end() || !it->second || !it->second->ast) return false;
    for (const auto& stmt : it->second->ast->statements) {
        if (!stmt) continue;
        if (auto func = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(stmt)) {
            if (!func->isStaged && func->name == name) return true;
        }
    }
    return false;
}

Reg Generator::emit_member_expr(LM::Frontend::AST::MemberExpr& expr) {
    if (!current_function_) {
        report_error("Cannot emit member expression outside of a function context");
        return 0;
    }

    // Enum unit variant access: EnumName.Variant or alias.EnumName.Variant
    std::string enum_path = get_expr_qualified_path(expr.object.get());
    if (!enum_path.empty()) {
        std::string qualified_variant = enum_path + "." + expr.name;
        TypePtr enum_hint = expr.object->inferred_type;
        if ((!enum_hint || enum_hint->tag != TypeTag::Enum) && type_system_) {
            enum_hint = type_system_->getType(enum_path);
            if (!enum_hint || enum_hint->tag != TypeTag::Enum) {
                size_t dot_pos = enum_path.find('.');
                if (dot_pos != std::string::npos) {
                    std::string alias = enum_path.substr(0, dot_pos);
                    std::string rest = enum_path.substr(dot_pos + 1);
                    auto it = import_aliases_.find(alias);
                    if (it != import_aliases_.end()) {
                        enum_hint = type_system_->getType(it->second + "." + rest);
                    }
                }
            }
        }
        int64_t tag = 0;
        size_t expected_arity = 0;
        if (resolve_enum_variant_info(type_system_.get(), enum_hint, qualified_variant, tag, expected_arity) && expected_arity == 0) {
            Reg result = allocate_register();
            LIR_Inst inst(LIR_Op::MakeEnum, Type::Ptr, result, UINT32_MAX, 0, static_cast<uint32_t>(tag));
            inst.imm = static_cast<uint32_t>(tag);
            inst.func_name = expr.name;
            emit_instruction(inst);
            if (expr.inferred_type) {
                set_register_language_type(result, expr.inferred_type);
                set_register_abi_type(result, Type::Ptr);
            }
            return result;
        }
    }

    // Check if it's a module alias access (e.g. math.version or ui.animation.EASE_OUT)
    // A local binding matching the alias name shadows the module namespace.
    std::string obj_mod_path = get_expr_qualified_path(expr.object.get());
    if (!obj_mod_path.empty() && !qualified_path_is_local(obj_mod_path)) {
        auto alias_it = import_aliases_.find(obj_mod_path);
        if (alias_it != import_aliases_.end()) {
            std::string module_path = alias_it->second;
            std::string qualified_name = module_path + "." + expr.name;
            return emit_module_member_value(qualified_name, expr.inferred_type);
        }
    }

    if (expr.isSafeAccess) {
        Reg object_reg = emit_expr(*expr.object);
        Reg is_nil_reg = allocate_register();
        Reg is_error_reg = allocate_register();
        Reg is_null_or_err = allocate_register();

        Reg nil_reg = allocate_register();
        auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
        Backend::Value nil_val = VAL_NIL;
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, nil_reg, nil_val));
        set_register_type(nil_reg, nil_type);

        emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, is_nil_reg, object_reg, nil_reg));
        emit_instruction(LIR_Inst(LIR_Op::IsError, LIR::Type::Bool, is_error_reg, object_reg, 0));
        emit_instruction(LIR_Inst(LIR_Op::Or, LIR::Type::Bool, is_null_or_err, is_nil_reg, is_error_reg));

        if (cfg_context_.building_cfg) {
            LIR_BasicBlock* null_block = create_basic_block("safe_access_null");
            LIR_BasicBlock* valid_block = create_basic_block("safe_access_valid");
            LIR_BasicBlock* merge_block = create_basic_block("safe_access_merge");

            Reg result_reg = allocate_register();

            emit_instruction(LIR_Inst(LIR_Op::JumpIf, Type::Void, 0, is_null_or_err, 0, null_block->id));
            emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, valid_block->id));
            add_block_edge(get_current_block(), null_block);
            add_block_edge(get_current_block(), valid_block);

            // Valid path
            set_current_block(valid_block);
            Reg target_obj = object_reg;
            TypePtr obj_type = expr.object->inferred_type;
            if (obj_type && obj_type->tag == ::TypeTag::ErrorUnion) {
                target_obj = allocate_register();
                TypePtr success_type = type_system_->ANY_TYPE;
                if (auto* eu = std::get_if<ErrorUnionType>(&obj_type->extra)) {
                    if (eu->successType) success_type = eu->successType;
                }
                set_register_type(target_obj, success_type);
                emit_instruction(LIR_Inst(LIR_Op::Unwrap, language_type_to_abi_type(success_type), target_obj, object_reg, 0, 1));
            }

            LM::Frontend::AST::MemberExpr non_safe_expr = expr;
            non_safe_expr.isSafeAccess = false;
            Reg member_val = emit_member_access_with_obj(non_safe_expr, target_obj);

            emit_instruction(LIR_Inst(LIR_Op::ConstructOk, Type::Ptr, result_reg, member_val, 0));
            emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, merge_block->id));
            add_block_edge(valid_block, merge_block);

            // Null path
            set_current_block(null_block);
            emit_instruction(LIR_Inst(LIR_Op::ConstructError, Type::Ptr, result_reg, UINT32_MAX, 0));
            emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, merge_block->id));
            add_block_edge(null_block, merge_block);

            set_current_block(merge_block);
            TypePtr res_type = expr.inferred_type ? expr.inferred_type : std::make_shared<::Type>(::TypeTag::ErrorUnion);
            set_register_type(result_reg, res_type);
            set_register_language_type(result_reg, res_type);
            set_register_abi_type(result_reg, language_type_to_abi_type(res_type));
            return result_reg;
        }
    }

    Reg object_reg = emit_checked_dereference(*expr.object, emit_expr(*expr.object));
    return emit_member_access_with_obj(expr, object_reg);
}

Reg Generator::emit_member_access_with_obj(LM::Frontend::AST::MemberExpr& expr, Reg object_reg) {
    if (!current_function_) {
        report_error("Cannot emit member expression outside of a function context");
        return 0;
    }
    if (auto enum_obj = dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr.object.get())) {
        int64_t tag = 0;
        size_t expected_arity = 0;
        std::string qualified_variant = enum_obj->name + "." + expr.name;
        TypePtr enum_hint = expr.object->inferred_type;
        if ((!enum_hint || enum_hint->tag != TypeTag::Enum) && type_system_) {
            enum_hint = type_system_->getType(enum_obj->name);
        }

        if (resolve_enum_variant_info(type_system_.get(), enum_hint, qualified_variant, tag, expected_arity) && expected_arity == 0) {
            Reg result = allocate_register();
            LIR_Inst inst(LIR_Op::MakeEnum, Type::Ptr, result, UINT32_MAX, 0, static_cast<uint32_t>(tag));
            inst.imm = static_cast<uint32_t>(tag);
            inst.func_name = expr.name;
            emit_instruction(inst);
            if (expr.inferred_type) {
                set_register_language_type(result, expr.inferred_type);
                set_register_abi_type(result, Type::Ptr);
            }
            return result;
        }
    }

    // Check if it's a module alias access (e.g. math.version or ui.animation.EASE_OUT)
    // A local binding matching the alias name shadows the module namespace.
    std::string obj_mod_path = get_expr_qualified_path(expr.object.get());
    if (!obj_mod_path.empty() && !qualified_path_is_local(obj_mod_path)) {
        auto alias_it = import_aliases_.find(obj_mod_path);
        if (alias_it != import_aliases_.end()) {
            std::string module_path = alias_it->second;
            std::string qualified_name = module_path + "." + expr.name;
            return emit_module_member_value(qualified_name, expr.inferred_type);
        }
    }

    // Check for built-in list methods
    if (expr.name == "append") {
        // Return a special marker for append method
        Reg method_marker = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, method_marker, 
                                make_i64(1))); // Append marker
        set_register_type(method_marker, int_type);
        return method_marker;
    }
    
    if (expr.name == "len" || expr.name == "length") {
        // Return a special marker for len method
        Reg method_marker = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, method_marker, 
                                make_i64(2))); // Len marker
        set_register_type(method_marker, int_type);
        return method_marker;
    }
    
    // Check for tuple field access (key, value)
    TypePtr object_lang_type = get_register_language_type(object_reg);
    bool is_tuple = object_lang_type && object_lang_type->tag == ::TypeTag::Tuple;

    if (is_tuple && expr.name == "key") {
        // Access first element of tuple (index 0)
        Reg index_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value zero_val = make_i64(0);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
        set_register_type(index_reg, int_type);
        
        Reg result_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, result_reg, object_reg, index_reg));
        set_register_type(result_reg, std::make_shared<::Type>(::TypeTag::String));
        return result_reg;
    }
    
    if (is_tuple && expr.name == "value") {
        // Access second element of tuple (index 1)
        Reg index_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value one_val = make_i64(1);
       // std::cout << "[DEBUG] Emitting Dict value: "<< std::endl;
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, one_val));
        set_register_type(index_reg, int_type);
        
        Reg result_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::I64, result_reg, object_reg, index_reg));
        set_register_type(result_reg, int_type);
        return result_reg;
    }
    
    // Get the type of the object to find the correct frame
    TypePtr object_type = (dynamic_cast<LM::Frontend::AST::ThisExpr*>(expr.object.get()) && this_register_ != UINT32_MAX)
        ? get_register_language_type(this_register_)
        : expr.object->inferred_type;
    TypePtr resolved_object_type = resolve_underlying_type(object_type);
    if (resolved_object_type && resolved_object_type->tag == TypeTag::Frame) {
        auto frame_type_info = std::get_if<FrameType>(&resolved_object_type->extra);
        if (frame_type_info) {
            std::string resolved_name = resolve_qualified_frame_name(frame_type_info->name);
            // Short frame names (e.g. "Theme") can collide across modules. resolved_name
            // is only a hint — try every same-named frame and use the one that actually
            // declares the accessed field, mirroring resolve_frame_name_for_method.
            std::vector<std::string> candidates;
            candidates.push_back(resolved_name);
            std::string suffix = frame_type_info->name;
            size_t suffix_dot = suffix.rfind('.');
            if (suffix_dot != std::string::npos) suffix = suffix.substr(suffix_dot + 1);
            for (const auto& [frame_key, frame_info] : frame_table_) {
                if (frame_key == resolved_name || frame_key == suffix) continue;
                if (frame_key.length() > suffix.length() &&
                    frame_key.substr(frame_key.length() - suffix.length() - 1) == "." + suffix) {
                    candidates.push_back(frame_key);
                }
            }
            for (const auto& cand_name : candidates) {
            auto it = frame_table_.find(cand_name);
            if (it == frame_table_.end()) continue;
            {
                auto offset_it = it->second.field_offsets.find(expr.name);
                if (offset_it == it->second.field_offsets.end()) continue;

                // Check visibility
                auto vis_it = it->second.field_visibilities.find(expr.name);
                if (vis_it != it->second.field_visibilities.end()) {
                    if (!is_visible(vis_it->second, cand_name)) {
                        report_error("Cannot access " + LM::Frontend::AST::visibilityToString(vis_it->second) +
                                   " field '" + expr.name + "' of frame '" + cand_name + "'");
                        return 0;
                    }
                }

                {
                    // Found the field - emit FrameGetField
                    Reg dst = allocate_register();

                    TypePtr field_lang_type = it->second.fields[offset_it->second].second;
                    Type field_abi_type = language_type_to_abi_type(field_lang_type);

                    // Check if we are in a parallel block and need atomic access
                    LIR_Op get_op = LIR_Op::FrameGetField;
                    if (is_in_concurrency_context()) {
                        get_op = LIR_Op::FrameGetFieldAtomic;
                    }

                    emit_instruction(LIR_Inst(get_op, field_abi_type, dst, object_reg, static_cast<uint32_t>(offset_it->second)));

                    // Set field type
                    if (offset_it->second < it->second.fields.size()) {
                        set_register_language_type(dst, field_lang_type);
                        set_register_abi_type(dst, field_abi_type);
                        set_register_type(dst, field_lang_type);
                    }

                    return dst;
                }
            }
            }
            report_error("Unknown field or method: " + expr.name);
            return 0;
        }
    } else {
        // Fallback: search all frames
        for (const auto& [frame_name, frame_info] : frame_table_) {
            auto offset_it = frame_info.field_offsets.find(expr.name);
            if (offset_it != frame_info.field_offsets.end()) {
                // Found the field - emit FrameGetField
                Reg dst = allocate_register();
                TypePtr field_lang_type = frame_info.fields[offset_it->second].second;
                Type field_abi_type = language_type_to_abi_type(field_lang_type);
                emit_instruction(LIR_Inst(LIR_Op::FrameGetField, field_abi_type, dst, object_reg, static_cast<uint32_t>(offset_it->second)));

                // Set field type
                if (offset_it->second < frame_info.fields.size()) {
                    set_register_language_type(dst, field_lang_type);
                    set_register_abi_type(dst, field_abi_type);
                    set_register_type(dst, field_lang_type);
                }

                return dst;
            }
        }
    }
    
    // If we get here, it's either a method call or unknown field
    // Check for special channel methods
    if (expr.name == "send") {
        // For channel.send(value), we need to return a special marker that this is a method call
        // The actual call will be handled in emit_call_expr
        Reg method_marker = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, method_marker, 
                                make_i64(-1))); // Special marker
        set_register_type(method_marker, int_type);
        return method_marker;
    }
    
    // For now, we'll treat it as an error
    report_error("Unknown field or method: " + expr.name);
    return 0;
}


Reg Generator::emit_tuple_expr(LM::Frontend::AST::TupleExpr& expr) {
    // Create a new tuple using TupleCreate operation
    Reg tuple_reg = allocate_register();
    Type abi_type = language_type_to_abi_type(expr.inferred_type);
    
    // Emit TupleCreate instruction with the correct size
    emit_instruction(LIR_Inst(LIR_Op::TupleCreate, abi_type, tuple_reg, 0, 0, static_cast<uint32_t>(expr.elements.size())));
    set_register_type(tuple_reg, expr.inferred_type);
    set_register_language_type(tuple_reg, expr.inferred_type);
    
    // Use TupleSet to add elements to the tuple
    for (size_t i = 0; i < expr.elements.size(); i++) {
        Reg element_reg = emit_expr(*expr.elements[i]);
        Reg index_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value index_val = make_i64(i);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, index_val));
        set_register_type(index_reg, int_type);
        emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, tuple_reg, index_reg, element_reg));
    }
    
    return tuple_reg;
}


Reg Generator::emit_dict_expr(LM::Frontend::AST::DictExpr& expr) {
    // Create a new dictionary using DictCreate operation
    Reg dict_reg = allocate_register();
    Type abi_type = language_type_to_abi_type(expr.inferred_type);
    
    // Emit DictCreate instruction with default int hash/compare functions
    emit_instruction(LIR_Inst(LIR_Op::DictCreate, abi_type, dict_reg, 0, 0));
    set_register_type(dict_reg, expr.inferred_type);
    set_register_language_type(dict_reg, expr.inferred_type);
    
    // Add key-value pairs to the dictionary
    for (const auto& [key_expr, value_expr] : expr.entries) {
        Reg key_reg = emit_expr(*key_expr);
        Reg value_reg = emit_expr(*value_expr);
        
        // Use DictSet operation to add each pair
        emit_instruction(LIR_Inst(LIR_Op::DictSet, abi_type, dict_reg, key_reg, value_reg));
    }
    
    return dict_reg;
}


Reg Generator::emit_range_expr(LM::Frontend::AST::RangeExpr& expr) {
    Reg start_reg = emit_expr(*expr.start);
    Reg end_reg = emit_expr(*expr.end);
    Reg step_reg;
    if (expr.step) {
        step_reg = emit_expr(*expr.step);
    } else {
        step_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value one_val = make_i64(1);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, step_reg, one_val));
        set_register_type(step_reg, int_type);
    }

    Reg range_tuple = allocate_register();
    Type abi_type = language_type_to_abi_type(expr.inferred_type);
    emit_instruction(LIR_Inst(LIR_Op::TupleCreate, abi_type, range_tuple, 0, 0, 3));

    Reg idx0 = allocate_register();
    Reg idx1 = allocate_register();
    Reg idx2 = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx0, make_i64(0)));
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx1, make_i64(1)));
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx2, make_i64(2)));

    emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, range_tuple, idx0, start_reg));
    emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, range_tuple, idx1, end_reg));
    emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, range_tuple, idx2, step_reg));

    set_register_type(range_tuple, expr.inferred_type ? expr.inferred_type : std::make_shared<::Type>(::TypeTag::Range));
    return range_tuple;
}


Reg Generator::emit_lambda_expr(LM::Frontend::AST::LambdaExpr& expr) {
    // Stable lexical names prevent collisions across separately compiled modules.
    std::string lambda_name = current_function_->name + ".__lambda_" + std::to_string(lambda_counter_++);
    
    auto fn_decl = std::make_shared<LM::Frontend::AST::FunctionDeclaration>();
    fn_decl->name = lambda_name;
    fn_decl->memory_info.semantic_id = expr.memory_info.semantic_id;
    fn_decl->params = expr.params;
    fn_decl->returnType = expr.returnType;
    fn_decl->body = expr.body;
    fn_decl->inferred_type = expr.inferred_type;

    std::vector<std::string> effective_captures = expr.capturedVars;
    if (expr.body) {
        std::set<std::string> used_names;
        std::vector<std::shared_ptr<LM::Frontend::AST::Statement>> lambda_body_statements;
        lambda_body_statements.push_back(expr.body);
        find_accessed_variables_recursive(lambda_body_statements, used_names);
        for (const auto& used_name : used_names) {
            bool is_param = false;
            for (const auto& param : expr.params) {
                if (param.first == used_name) { is_param = true; break; }
            }
            // Module-level bindings are globals, not captures -- the type
            // checker already excludes them, and the scan must not re-add a
            // name that only resolves because a top-level var was bound into
            // the wrapper scope.
            bool is_available = resolve_variable(used_name) != UINT32_MAX &&
                global_variables_.count(used_name) == 0;
            if (!is_available && (used_name == "self" || used_name == "this")) {
                is_available = (this_register_ != UINT32_MAX) ||
                               (env_register_ != UINT32_MAX &&
                                (std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), "self") != current_lambda_captures_.end() ||
                                 std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), "this") != current_lambda_captures_.end()));
            }
            if (!is_param && is_available &&
                std::find(effective_captures.begin(), effective_captures.end(), used_name) == effective_captures.end()) {
                effective_captures.push_back(used_name);
            }
        }
    }
    
    // Set captures for the new function's generation
    auto prev_captures = current_lambda_captures_;
    current_lambda_captures_ = effective_captures;
    
    generate_function(*fn_decl);
    
    current_lambda_captures_ = prev_captures;

    // Create the lambda/closure object
    Reg func_reg = allocate_register();
    auto string_type = std::make_shared<::Type>(::TypeTag::String);
    Backend::Value name_val = BOX_PTR(lm_str_from_cstr(lambda_name.c_str()));
    Reg name_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, name_reg, name_val));

    if (effective_captures.empty()) {
        // Simple function pointer
        emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Ptr, func_reg, name_reg, 0));
    } else {
        // Bundle into a Tuple: (lambda_name, capture1, capture2, ...)
        Reg closure_tuple = allocate_register();
        uint32_t tuple_size = static_cast<uint32_t>(effective_captures.size() + 1);
        emit_instruction(LIR_Inst(LIR_Op::TupleCreate, Type::Ptr, closure_tuple, 0, 0, tuple_size));
        
        // Set lambda name at index 0
        Reg zero_idx = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, zero_idx, make_i64(0)));
        emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, closure_tuple, zero_idx, name_reg));

        // Set captured variables
        for (size_t i = 0; i < effective_captures.size(); ++i) {
            Reg val_reg = resolve_variable(effective_captures[i]);
            if (val_reg == UINT32_MAX && (effective_captures[i] == "self" || effective_captures[i] == "this") && this_register_ != UINT32_MAX) {
                val_reg = this_register_;
            }
            if (val_reg == UINT32_MAX) {
                // If not found in local scope, it might be in current lambda's env
                if (env_register_ != UINT32_MAX) {
                    auto it = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), effective_captures[i]);
                    if (it != current_lambda_captures_.end()) {
                        size_t inner_idx = std::distance(current_lambda_captures_.begin(), it);
                        Reg inner_idx_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, inner_idx_reg, make_i64((int64_t)(inner_idx + 1))));
                        
                        val_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, val_reg, env_register_, inner_idx_reg));
                    }
                }
            }
            
            if (val_reg == UINT32_MAX) continue;

            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64((int64_t)(i + 1))));
            emit_instruction(LIR_Inst(LIR_Op::TupleSet, Type::Void, closure_tuple, idx_reg, val_reg));
        }
        
        emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Ptr, func_reg, closure_tuple, 0));
    }

    auto func_type = std::make_shared<::Type>(::TypeTag::Function);
    set_register_language_type(func_reg, func_type);
    set_register_abi_type(func_reg, Type::Ptr);
    
    return func_reg;
}

// Statement handlers

Reg Generator::emit_error_construct_expr(LM::Frontend::AST::ErrorConstructExpr& expr) {
    Reg dst = allocate_register();

    // For the unified Type? system, err() creates a generic error
    TypePtr result_type = expr.inferred_type ? expr.inferred_type : std::make_shared<::Type>(::TypeTag::ErrorUnion);
    set_register_type(dst, result_type);
    
    // Enhanced error construction with custom type and message
    std::string errorType = expr.errorType.empty() ? "DefaultError" : expr.errorType;
    std::string errorMessage = "Operation failed";
    
    // `err(<expr>)` stores the evaluated payload verbatim; it reaches
    // ConstructError through the staged Param slot, so the instruction's
    // `a` stays UINT32_MAX and the backends pop the pushed value.
    if (expr.payload) {
        Reg payload_reg = emit_expr(*expr.payload);
        emit_instruction(LIR_Inst(LIR_Op::Param, payload_reg, 0, 0));
    } else if (!expr.arguments.empty()) {
        // Legacy `err(ErrorType(arg))` form: first argument is the payload.
        if (auto literalExpr = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr.arguments[0])) {
            if (std::holds_alternative<std::string>(literalExpr->value)) {
                errorMessage = std::get<std::string>(literalExpr->value);
            }
        }
        Reg message_reg = emit_expr(*expr.arguments[0]);
        emit_instruction(LIR_Inst(LIR_Op::Param, message_reg, 0, 0));
    }
    
    // Create the instruction with error information in the comment
    LIR_Inst error_inst(LIR_Op::ConstructError, Type::Ptr, dst, UINT32_MAX, 0);
    error_inst.comment = "ERROR_INFO:" + errorType + ":" + errorMessage;
    emit_instruction(error_inst);
    
    return dst;
}


Reg Generator::emit_ok_construct_expr(LM::Frontend::AST::OkConstructExpr& expr) {
    Reg dst = allocate_register();
    
    // First evaluate the value to be wrapped
    Reg value_reg = emit_expr(*expr.value);
    
    // Create ok value using the unified system
    TypePtr result_type = expr.inferred_type ? expr.inferred_type : std::make_shared<::Type>(::TypeTag::ErrorUnion);
    set_register_type(dst, result_type);
    
    // Generate ConstructOk instruction with the actual value
    emit_instruction(LIR_Inst(LIR_Op::ConstructOk, Type::Ptr, dst, value_reg, 0));
    return dst;
}


Reg Generator::emit_fallible_expr(LM::Frontend::AST::FallibleExpr& expr) {
    // Evaluate the expression that may return a Result (Type?)
    Reg result_reg = emit_expr(*expr.expression);
    
    // Create a register to hold the error check result
    Reg is_error_reg = allocate_register();
    auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
    set_register_type(is_error_reg, bool_type);
    
    // Check if the result contains an error
    emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_error_reg, result_reg, 0));

    // Optional (T?) unions fail on nil as well as on error payloads. There is no
    // logical-or LIR op (And/Or are bitwise and bool immediates don't survive
    // as_i64), so the two checks become two conditional jumps to the same target.
    Reg is_nil_reg = allocate_register();
    auto nil_bool_type = std::make_shared<::Type>(::TypeTag::Bool);
    set_register_type(is_nil_reg, nil_bool_type);
    Reg nil_reg = allocate_register();
    auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
    Backend::Value nil_val = VAL_NIL;
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, nil_reg, nil_val));
    set_register_type(nil_reg, nil_type);
    emit_instruction(LIR_Inst(LIR_Op::CmpEQ, Type::Bool, is_nil_reg, result_reg, nil_reg));

    if (cfg_context_.building_cfg) {
        // CFG mode: create blocks for error handling
        LIR_BasicBlock* error_block = create_basic_block("error_handling");
        LIR_BasicBlock* success_block = create_basic_block("success_unwrap");
        LIR_BasicBlock* continue_block = create_basic_block("fallible_continue");
        
        // Create a register to hold the final result (either unwrapped value or else block result)
        Reg final_result_reg = allocate_register();
        
        // If it's an error or nil, jump to error handling block
        emit_instruction(LIR_Inst(LIR_Op::JumpIf, Type::Void, 0, is_error_reg, 0, error_block->id));
        emit_instruction(LIR_Inst(LIR_Op::JumpIf, Type::Void, 0, is_nil_reg, 0, error_block->id));
        
        // Explicit jump to success block to ensure correct control flow
        emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, success_block->id));
        
        // Set up CFG edges
        add_block_edge(get_current_block(), error_block);
        add_block_edge(get_current_block(), success_block);
        
        // === Success Block: unwrap the value ===
        set_current_block(success_block);
        
        Reg unwrapped_reg = allocate_register();
        TypePtr fallible_type = get_register_type(result_reg);
        TypePtr success_type = expr.inferred_type ? expr.inferred_type : type_system_->ANY_TYPE;
        if (fallible_type && fallible_type->tag == ::TypeTag::ErrorUnion) {
            if (auto* eu = std::get_if<ErrorUnionType>(&fallible_type->extra)) {
                if (eu->successType) success_type = eu->successType;
            }
        } else if (fallible_type && fallible_type->tag == ::TypeTag::Union) {
            // Plain optionals (T?) are Union{T, nil}: the unwrapped value has
            // the non-nil member's type. Leaving it Any would tag the payload
            // as an erased word (or pointer) at use sites — e.g. `print(x?)`
            // formats the raw SMI as nil.
            if (auto* ut = std::get_if<UnionType>(&fallible_type->extra)) {
                for (auto& member : ut->types)
                    if (member && member->tag != TypeTag::Nil) { success_type = member; break; }
            }
        }
        set_register_type(unwrapped_reg, success_type);
        Type success_abi = language_type_to_abi_type(success_type);
        emit_instruction(LIR_Inst(LIR_Op::Unwrap, success_abi, unwrapped_reg, result_reg, 0));
        set_register_type(final_result_reg, success_type);
        
        // Move unwrapped value to final result register
        emit_instruction(LIR_Inst(LIR_Op::Mov, success_abi, final_result_reg, unwrapped_reg, 0));
        
        // Jump to continue block
        emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, continue_block->id));
        add_block_edge(success_block, continue_block);
        
        // === Error Block: handle error ===
        set_current_block(error_block);
        
        if (expr.elseHandler) {
            // ? else {} construct - execute the else block instead of propagating          
            // Allocate register for the else block result
            Reg default_reg = allocate_register();

            // Default to nil so a bare trailing expression (documented as
            // discarded) yields nil rather than an uninitialized register.
            Reg nil_default = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, nil_default, VAL_NIL));
            emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Ptr, default_reg, nil_default, 0));

            // Execute the else block statements
            emit_stmt(*expr.elseHandler);

            if (!m_is_terminated) {
                // Move default value to final result register, preserving ABI kind
                Type default_abi = get_register_abi_type(default_reg);
                if (default_abi == Type::Void) default_abi = Type::Ptr;
                emit_instruction(LIR_Inst(LIR_Op::Mov, default_abi, final_result_reg, default_reg, 0));

                // Jump to continue block
                emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, continue_block->id));
                add_block_edge(error_block, continue_block);
            }
            
        } else {
            // Simple ? operator - propagate error by returning.
            // Return carries the value in `a` (not `dst`), and heap frames
            // need RegionMove to promote them into the caller's region.
            emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, result_reg, 0, 0));
            LIR_Inst ret_inst(LIR_Op::Return);
            ret_inst.a = result_reg;
            emit_instruction(ret_inst);
            // No edge to continue block since we return
        }
        
        // === Continue Block: merge point for both paths ===
        set_current_block(continue_block);
        
        return final_result_reg; // Return the final result register
        
    } else {
        // Non-CFG mode: use labels and jumps
        uint32_t error_label = generate_label();
        uint32_t continue_label = generate_label();
        
        // If it's an error or nil, jump to error handling
        emit_label_jump(LIR_Op::JumpIf, is_error_reg, error_label);
        emit_label_jump(LIR_Op::JumpIf, is_nil_reg, error_label);
        
        // Success path: unwrap the value. Mirror the CFG branch: derive the
        // payload type from the fallible operand (ErrorUnion success type or
        // the non-nil union member) - hardcoding str/i64 mis-tags the result
        // and turns later `+` on it into string concatenation.
        Reg unwrapped_reg = allocate_register();
        TypePtr fallible_type = get_register_type(result_reg);
        TypePtr success_type = expr.inferred_type ? expr.inferred_type : type_system_->ANY_TYPE;
        if (fallible_type && fallible_type->tag == ::TypeTag::ErrorUnion) {
            if (auto* eu = std::get_if<ErrorUnionType>(&fallible_type->extra)) {
                if (eu->successType) success_type = eu->successType;
            }
        } else if (fallible_type && fallible_type->tag == ::TypeTag::Union) {
            if (auto* ut = std::get_if<UnionType>(&fallible_type->extra)) {
                for (auto& member : ut->types)
                    if (member && member->tag != TypeTag::Nil) { success_type = member; break; }
            }
        }
        set_register_type(unwrapped_reg, success_type);
        Type success_abi = language_type_to_abi_type(success_type);

        emit_instruction(LIR_Inst(LIR_Op::Unwrap, success_abi, unwrapped_reg, result_reg, 0));
        
        // Jump to continue execution
        emit_label_jump(LIR_Op::Jump, 0, continue_label);
        
        // Error handling block
        place_label(error_label);
        
        if (expr.elseHandler) {
            // ? else {} construct - execute the else block.
            // A `return` inside it is a real function return; only a
            // fall-through else block needs the continue-label merge.
            emit_stmt(*expr.elseHandler);
        } else {
            // Simple ? operator - propagate error by returning.
            // Return carries the value in `a` (not `dst`), and heap frames
            // need RegionMove to promote them into the caller's region.
            emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, result_reg, 0, 0));
            LIR_Inst ret_inst(LIR_Op::Return);
            ret_inst.a = result_reg;
            emit_instruction(ret_inst);
        }
        
        // Continue label
        place_label(continue_label);
        
        return unwrapped_reg;
    }
}


Reg Generator::emit_this_expr(LM::Frontend::AST::ThisExpr& expr) {
    if (env_register_ != UINT32_MAX) {
        auto it = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), "self");
        if (it == current_lambda_captures_.end()) {
            it = std::find(current_lambda_captures_.begin(), current_lambda_captures_.end(), "this");
        }
        if (it != current_lambda_captures_.end()) {
            size_t index = std::distance(current_lambda_captures_.begin(), it);
            Reg result = allocate_register();
            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(static_cast<int64_t>(index + 1))));
            emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, result, env_register_, idx_reg));
            set_register_abi_type(result, Type::Ptr);
            if (expr.inferred_type) {
                set_register_language_type(result, expr.inferred_type);
            }
            return result;
        }
    }
    if (this_register_ == UINT32_MAX) {
        report_error("'this' used outside of method context");
        return 0;
    }
    return this_register_;
}

// Smart module system implementations

Reg Generator::emit_channel_offer_expr(LM::Frontend::AST::ChannelOfferExpr& expr) {

    // Evaluate value to offer
    Reg value_reg = emit_expr(*expr.value);
    
    // Evaluate channel
    Reg channel_reg = emit_expr(*expr.channel);
    
    // Generate ChannelOffer instruction
    Reg result = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::ChannelOffer, result, channel_reg, value_reg));
    set_register_type(result, std::make_shared<::Type>(::TypeTag::Bool));
    
    return result;
}


Reg Generator::emit_channel_poll_expr(LM::Frontend::AST::ChannelPollExpr& expr) {
    // Evaluate channel
    Reg channel_reg = emit_expr(*expr.channel);
    
    // Generate ChannelPoll instruction
    Reg result = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::ChannelPoll, result, channel_reg));
    set_register_type(result, std::make_shared<::Type>(::TypeTag::Any)); // Returns Option<T>
    
    return result;
}


Reg Generator::emit_channel_send_expr(LM::Frontend::AST::ChannelSendExpr& expr) {

    // Evaluate value to send
    Reg value_reg = emit_expr(*expr.value);
    
    // Evaluate channel
    Reg channel_reg = emit_expr(*expr.channel);
    
    // Generate ChannelSend instruction (blocking)
    Reg result = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::ChannelSend, result, channel_reg, value_reg));
    set_register_type(result, std::make_shared<::Type>(::TypeTag::Nil)); // Void return
    
    return result;
}


Reg Generator::emit_channel_recv_expr(LM::Frontend::AST::ChannelRecvExpr& expr) {

    // Evaluate channel
    Reg channel_reg = emit_expr(*expr.channel);
    
    // Generate ChannelRecv instruction (blocking)
    Reg result = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::ChannelRecv, result, channel_reg));
    set_register_type(result, std::make_shared<::Type>(::TypeTag::Any)); // Returns T
    
    return result;
}
// Frame system implementations

Reg Generator::emit_cast_expr(LM::Frontend::AST::CastExpr& expr) {
    Reg source = emit_expr(*expr.expression);
    Reg dst = allocate_register();

    TypePtr source_type = get_register_language_type(source);
    TypePtr target_type = expr.inferred_type;

    // Narrowing a union/optional (`T?`, `T | nil`, `T?Err`) to a member type
    // must unwrap ok/err boxes first; raw members pass through Unwrap unchanged.
    if (source_type && (source_type->tag == TypeTag::Union || source_type->tag == TypeTag::ErrorUnion) &&
        target_type && target_type->tag != TypeTag::Union && target_type->tag != TypeTag::ErrorUnion &&
        target_type->tag != TypeTag::Nil && target_type->tag != TypeTag::Any) {
        TypePtr success_type = type_system_->ANY_TYPE;
        if (source_type->tag == TypeTag::ErrorUnion) {
            if (auto* eu = std::get_if<ErrorUnionType>(&source_type->extra))
                if (eu->successType) success_type = eu->successType;
        } else if (auto* ut = std::get_if<UnionType>(&source_type->extra)) {
            for (auto& member : ut->types)
                if (member && member->tag != TypeTag::Nil) { success_type = member; break; }
        }
        Reg unwrapped = allocate_register();
        Type abi = language_type_to_abi_type(target_type);
        // imm=1 marks a value-level unwrap (union narrowing via `as`), not
        // `?` error propagation; the CFG validator only polices the latter.
        emit_instruction(LIR_Inst(LIR_Op::Unwrap, abi, unwrapped, source, 0, 1));
        set_register_language_type(unwrapped, success_type);
        set_register_type(unwrapped, success_type);
        source = unwrapped;
        source_type = success_type;
    }

    if (is_decimal_type(source_type) || is_decimal_type(target_type)) {
        // Use DecRescale opcode for decimal rescaling
        Type abi_type = language_type_to_abi_type(target_type);
        int src_s = source_type ? source_type->getDecimalScale() : 0;
        int dst_s = target_type ? target_type->getDecimalScale() : 0;
        uint32_t imm = 0x80000000U | ((uint32_t)(src_s & 0xFF) << 8) | (uint32_t)(dst_s & 0xFF);
        emit_instruction(LIR_Inst(LIR_Op::DecRescale, abi_type, dst, source, 0, imm));
        set_register_language_type(dst, target_type);
        set_register_type(dst, target_type);
        return dst;
    }

    if (!source_type || !target_type || source_type->tag != target_type->tag) {
        Type abi_type = language_type_to_abi_type(target_type);
        emit_instruction(LIR_Inst(LIR_Op::Cast, abi_type, dst, source, 0));
        set_register_language_type(dst, target_type);
        set_register_type(dst, target_type);
        return dst;
    }

    // Default fallback to Mov for other casts (already handled by type checker)
    Type abi_type = language_type_to_abi_type(target_type);
    emit_instruction(LIR_Inst(LIR_Op::Mov, abi_type, dst, source, 0));
    set_register_language_type(dst, target_type);
    set_register_type(dst, target_type);
    return dst;
}


Reg Generator::emit_frame_instantiation_expr(LM::Frontend::AST::FrameInstantiationExpr& expr) {
    // Reuse the same logic as emit_call_expr for frame instantiation
    LM::Frontend::AST::CallExpr callExpr;
    callExpr.callee = std::make_shared<LM::Frontend::AST::VariableExpr>();
    static_cast<LM::Frontend::AST::VariableExpr*>(callExpr.callee.get())->name = expr.frameName;
    callExpr.arguments = expr.positionalArgs;
    callExpr.namedArgs = expr.namedArgs;
    callExpr.line = expr.line;
    callExpr.inferred_type = expr.inferred_type;
    
    return emit_call_expr(callExpr);
}


} // namespace LIR
} // namespace LM

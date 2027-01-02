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
#include <algorithm>
#include <functional>
#include <map>
#include <limits>

using namespace LM::LIR;

namespace LM {
namespace LIR {

namespace {

// `0` as an INT_LITERAL (integer suffixes tolerated). Used to recognise the
// canonical `iter (i in 0..xs.len())` lower bound.
bool is_zero_int_literal(LM::Frontend::AST::Expression& e) {
    auto lit = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(&e);
    if (!lit || lit->literalType != LM::Frontend::TokenType::INT_LITERAL ||
        !std::holds_alternative<std::string>(lit->value)) return false;
    std::string s = std::get<std::string>(lit->value);
    while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L'))
        s.pop_back();
    return s == "0";
}

// When `end` is exactly `xs.len()` (member call, no args), return "xs".
// Anything else — len(xs), xs.size(), computed expressions — returns "".
std::string range_end_list_len(LM::Frontend::AST::Expression* end) {
    auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(end);
    if (!call || !call->arguments.empty() || !call->namedArgs.empty()) return "";
    auto mem = dynamic_cast<LM::Frontend::AST::MemberExpr*>(call->callee.get());
    if (!mem || mem->name != "len" || mem->isSafeAccess) return "";
    auto var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(mem->object.get());
    if (!var) return "";
    return var->name;
}

// Return the name of a variable that holds a length alias or a list, given a
// bound expression that is either `xs.len()` or a variable. Returns "" when
// the expression is not a recognised bound. The caller resolves aliases via
// resolve_length_alias.
std::string bound_list_candidate(LM::Frontend::AST::Expression* e) {
    if (!e) return "";
    if (auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(e)) {
        if (!call->arguments.empty() || !call->namedArgs.empty()) return "";
        auto mem = dynamic_cast<LM::Frontend::AST::MemberExpr*>(call->callee.get());
        if (!mem || mem->name != "len" || mem->isSafeAccess) return "";
        if (auto var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(mem->object.get()))
            return var->name;
        return "";
    }
    if (auto v = dynamic_cast<LM::Frontend::AST::VariableExpr*>(e))
        return v->name;
    return "";
}

bool is_zero_literal(LM::Frontend::AST::Expression* e) {
    if (!e) return false;
    auto lit = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(e);
    if (!lit || lit->literalType != LM::Frontend::TokenType::INT_LITERAL ||
        !std::holds_alternative<std::string>(lit->value)) return false;
    std::string s = std::get<std::string>(lit->value);
    while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L'))
        s.pop_back();
    return s == "0";
}

bool is_one_literal(LM::Frontend::AST::Expression* e) {
    if (!e) return false;
    auto lit = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(e);
    if (!lit || lit->literalType != LM::Frontend::TokenType::INT_LITERAL ||
        !std::holds_alternative<std::string>(lit->value)) return false;
    std::string s = std::get<std::string>(lit->value);
    while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L'))
        s.pop_back();
    return s == "1";
}

// Integer-family language types are stored as raw unboxed words inside typed
// lists and dictionaries. An iter binding over such a container must carry
// that concrete type: stamping it `any` (abi Ptr) makes the AOT value-kind
// consumers read a small int as an object pointer, which renders 1 as
// "true", 2 as "nil", and corrupts arithmetic through the join.
// For-loop counting pattern detection.
std::string for_loop_var(LM::Frontend::AST::ForStatement& stmt) {
    if (stmt.initializer) {
        if (auto vd = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(stmt.initializer.get())) {
            if (vd->initializer && is_zero_literal(vd->initializer.get())) return vd->name;
        }
        if (auto es = dynamic_cast<LM::Frontend::AST::ExprStatement*>(stmt.initializer.get())) {
            if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(es->expression.get())) {
                if (ae->op == LM::Frontend::TokenType::EQUAL && !ae->name.empty() &&
                    ae->value && is_zero_literal(ae->value.get())) return ae->name;
            }
        }
    }
    return "";
}

bool for_incr_is_plus_one(LM::Frontend::AST::ForStatement& stmt, const std::string& ivar) {
    if (!stmt.increment) return false;
    auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(stmt.increment.get());
    if (!ae) return false;
    if (ae->name != ivar) return false;
    if (ae->op == LM::Frontend::TokenType::PLUS_EQUAL)
        return ae->value && is_one_literal(ae->value.get());
    if (ae->op == LM::Frontend::TokenType::EQUAL && ae->value) {
        auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(ae->value.get());
        if (bin && bin->op == LM::Frontend::TokenType::PLUS) {
            auto lhs = dynamic_cast<LM::Frontend::AST::VariableExpr*>(bin->left.get());
            return lhs && lhs->name == ivar && bin->right && is_one_literal(bin->right.get());
        }
    }
    return false;
}

bool for_cond_is_lt_bound(LM::Frontend::AST::ForStatement& stmt, const std::string& ivar,
                          std::string& list_candidate) {
    if (!stmt.condition) return false;
    auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(stmt.condition.get());
    if (!bin || bin->op != LM::Frontend::TokenType::LESS) return false;
    auto lhs = dynamic_cast<LM::Frontend::AST::VariableExpr*>(bin->left.get());
    if (!lhs || lhs->name != ivar) return false;
    std::string c = bound_list_candidate(bin->right.get());
    if (c.empty()) return false;
    list_candidate = c;
    return true;
}

static bool expr_references_var(LM::Frontend::AST::Expression* e, const std::string& name) {
    if (!e) return false;
    if (auto v = dynamic_cast<LM::Frontend::AST::VariableExpr*>(e)) return v->name == name;
    if (auto b = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(e))
        return expr_references_var(b->left.get(), name) || expr_references_var(b->right.get(), name);
    if (auto u = dynamic_cast<LM::Frontend::AST::UnaryExpr*>(e))
        return expr_references_var(u->right.get(), name);
    if (auto c = dynamic_cast<LM::Frontend::AST::CallExpr*>(e)) {
        if (expr_references_var(c->callee.get(), name)) return true;
        for (auto& a : c->arguments) if (expr_references_var(a.get(), name)) return true;
        return false;
    }
    if (auto idx = dynamic_cast<LM::Frontend::AST::IndexExpr*>(e))
        return expr_references_var(idx->object.get(), name) || expr_references_var(idx->index.get(), name);
    if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(e))
        return expr_references_var(ae->object.get(), name) || expr_references_var(ae->value.get(), name);
    return false;
}

static bool call_is_known_safe_list_grow(LM::Frontend::AST::CallExpr* c, const std::string& name) {
    if (!c) return false;
    // Method call: name.method(...)
    if (auto me = dynamic_cast<LM::Frontend::AST::MemberExpr*>(c->callee.get())) {
        if (auto base = dynamic_cast<LM::Frontend::AST::VariableExpr*>(me->object.get())) {
            if (base->name != name) return false;
            const std::string& m = me->name;
            return m == "append" || m == "push" || m == "reserve" || m == "ensure_capacity";
        }
    }
    // Free function: append(name, ...)
    if (auto ve = dynamic_cast<LM::Frontend::AST::VariableExpr*>(c->callee.get())) {
        if (ve->name == "append" || ve->name == "push") {
            if (!c->arguments.empty()) {
                if (auto a0 = dynamic_cast<LM::Frontend::AST::VariableExpr*>(c->arguments[0].get()))
                    return a0->name == name;
            }
        }
    }
    return false;
}

bool stmt_assigns_var(LM::Frontend::AST::Statement* s, const std::string& name) {
    if (!s) return false;
    if (auto es = dynamic_cast<LM::Frontend::AST::ExprStatement*>(s)) {
        if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(es->expression.get())) {
            if (ae->name == name) return true;
            if (ae->name.empty() && ae->object) {
                if (auto v = dynamic_cast<LM::Frontend::AST::VariableExpr*>(ae->object.get()))
                    if (v->name == name) return true;
            }
        }
        if (auto ce = dynamic_cast<LM::Frontend::AST::CallExpr*>(es->expression.get())) {
            // A call may mutate or replace the tracked list variable. Only
            // known-growing operations (append/push/...) are sound; anything
            // else that references the variable invalidates the proof.
            if (expr_references_var(ce, name) && !call_is_known_safe_list_grow(ce, name))
                return true;
        }
    }
    if (auto vd = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(s)) {
        if (vd->name == name) return true;
        if (vd->initializer) {
            // A call in the initializer may mutate the tracked list.
            std::function<bool(LM::Frontend::AST::Expression*)> check = [&](LM::Frontend::AST::Expression* e) -> bool {
                if (!e) return false;
                if (auto c = dynamic_cast<LM::Frontend::AST::CallExpr*>(e)) {
                    if (expr_references_var(c, name) && !call_is_known_safe_list_grow(c, name)) return true;
                }
                if (auto b = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(e))
                    return check(b->left.get()) || check(b->right.get());
                if (auto u = dynamic_cast<LM::Frontend::AST::UnaryExpr*>(e))
                    return check(u->right.get());
                if (auto idx = dynamic_cast<LM::Frontend::AST::IndexExpr*>(e))
                    return check(idx->object.get()) || check(idx->index.get());
                if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(e))
                    return check(ae->object.get()) || check(ae->value.get());
                return false;
            };
            if (check(vd->initializer.get())) return true;
        }
    }
    if (auto b = dynamic_cast<LM::Frontend::AST::BlockStatement*>(s)) {
        for (auto& st : b->statements) if (stmt_assigns_var(st.get(), name)) return true;
    }
    if (auto ifs = dynamic_cast<LM::Frontend::AST::IfStatement*>(s)) {
        if (stmt_assigns_var(ifs->thenBranch.get(), name)) return true;
        if (ifs->elseBranch && stmt_assigns_var(ifs->elseBranch.get(), name)) return true;
    }
    if (auto w = dynamic_cast<LM::Frontend::AST::WhileStatement*>(s)) {
        if (stmt_assigns_var(w->body.get(), name)) return true;
    }
    if (auto f = dynamic_cast<LM::Frontend::AST::ForStatement*>(s)) {
        if (f->initializer && stmt_assigns_var(f->initializer.get(), name)) return true;
        if (f->increment) {
            if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(f->increment.get()))
                if (ae->name == name) return true;
        }
        if (stmt_assigns_var(f->body.get(), name)) return true;
    }
    return false;
}

bool body_assigns_var_before_last(LM::Frontend::AST::Statement* s, const std::string& name) {
    if (!s) return false;
    auto b = dynamic_cast<LM::Frontend::AST::BlockStatement*>(s);
    if (!b || b->statements.size() <= 1) return false;
    for (size_t i = 0; i + 1 < b->statements.size(); ++i) {
        if (stmt_assigns_var(b->statements[i].get(), name)) return true;
    }
    return false;
}

bool body_has_break_or_continue(LM::Frontend::AST::Statement* s) {
    if (!s) return false;
    if (dynamic_cast<LM::Frontend::AST::BreakStatement*>(s)) return true;
    if (dynamic_cast<LM::Frontend::AST::ContinueStatement*>(s)) return true;
    if (auto b = dynamic_cast<LM::Frontend::AST::BlockStatement*>(s)) {
        for (auto& st : b->statements) if (body_has_break_or_continue(st.get())) return true;
        return false;
    }
    if (auto ifs = dynamic_cast<LM::Frontend::AST::IfStatement*>(s)) {
        if (body_has_break_or_continue(ifs->thenBranch.get())) return true;
        if (ifs->elseBranch && body_has_break_or_continue(ifs->elseBranch.get())) return true;
        return false;
    }
    if (auto w = dynamic_cast<LM::Frontend::AST::WhileStatement*>(s))
        return body_has_break_or_continue(w->body.get());
    if (auto f = dynamic_cast<LM::Frontend::AST::ForStatement*>(s))
        return body_has_break_or_continue(f->body.get());
    return false;
}

LM::Frontend::AST::Statement* last_stmt(LM::Frontend::AST::Statement* s) {
    if (!s) return nullptr;
    if (auto b = dynamic_cast<LM::Frontend::AST::BlockStatement*>(s)) {
        if (b->statements.empty()) return nullptr;
        return b->statements.back().get();
    }
    return s;
}

bool while_incr_is_plus_one_stmt(LM::Frontend::AST::Statement* s, const std::string& ivar) {
    if (!s) return false;
    if (auto es = dynamic_cast<LM::Frontend::AST::ExprStatement*>(s)) {
        if (auto ae = dynamic_cast<LM::Frontend::AST::AssignExpr*>(es->expression.get())) {
            if (ae->name != ivar) return false;
            if (ae->op == LM::Frontend::TokenType::PLUS_EQUAL)
                return ae->value && is_one_literal(ae->value.get());
            if (ae->op == LM::Frontend::TokenType::EQUAL && ae->value) {
                auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(ae->value.get());
                if (bin && bin->op == LM::Frontend::TokenType::PLUS) {
                    auto lhs = dynamic_cast<LM::Frontend::AST::VariableExpr*>(bin->left.get());
                    return lhs && lhs->name == ivar && bin->right && is_one_literal(bin->right.get());
                }
            }
        }
    }
    return false;
}

bool is_raw_int_tag(TypeTag tag) {
    switch (tag) {
        case TypeTag::Int: case TypeTag::Int8: case TypeTag::Int16:
        case TypeTag::Int32: case TypeTag::Int64:
        case TypeTag::UInt: case TypeTag::UInt8: case TypeTag::UInt16:
        case TypeTag::UInt32: case TypeTag::UInt64:
            return true;
        default:
            return false;
    }
}

// part: 0 = list element, 1 = dict key, 2 = dict value. Returns the concrete
// integer language type, or nullptr when the part is not statically a raw
// integer (callers then keep the previous `any`/Ptr behavior).
TypePtr raw_int_iter_type(const TypePtr& container, int part) {
    if (!container) return nullptr;
    if (part == 0 && container->tag == TypeTag::List) {
        if (auto* lt = std::get_if<ListType>(&container->extra);
            lt && lt->elementType && is_raw_int_tag(lt->elementType->tag))
            return lt->elementType;
    } else if (container->tag == TypeTag::Dict && part != 0) {
        if (auto* dt = std::get_if<DictType>(&container->extra); dt) {
            const TypePtr& sel = (part == 1) ? dt->keyType : dt->valueType;
            if (sel && is_raw_int_tag(sel->tag)) return sel;
        }
    }
    return nullptr;
}

bool is_variable_alias_expr(LM::Frontend::AST::Expression* expr) {
    if (!expr) return false;
    if (dynamic_cast<LM::Frontend::AST::VariableExpr*>(expr)) return true;
    if (auto grouping = dynamic_cast<LM::Frontend::AST::GroupingExpr*>(expr)) {
        return is_variable_alias_expr(grouping->expression.get());
    }
    return false;
}

bool resolve_match_variant_info(TypeSystem* type_system,
                                TypePtr match_type,
                                const std::string& pattern_type_name,
                                int64_t& out_tag,
                                size_t& out_arity) {
    TypePtr enum_type = match_type;
    std::string variant_name = pattern_type_name;

    // 1. Try to find variant directly in the provided match_type
    if (enum_type && (enum_type->tag == TypeTag::Enum || enum_type->tag == TypeTag::UserDefined || enum_type->tag == TypeTag::Frame)) {
        if (auto* enum_info = std::get_if<EnumType>(&enum_type->extra)) {
            // Try unqualified name (strip any `Alias.Enum.` prefix, keeping the trailing variant).
            std::string unqualified = variant_name;
            if (unqualified.find_last_of('.') != std::string::npos) unqualified = unqualified.substr(unqualified.find_last_of('.') + 1);
            
            auto it = std::find(enum_info->values.begin(), enum_info->values.end(), unqualified);
            if (it != enum_info->values.end()) {
                out_tag = static_cast<int64_t>(std::distance(enum_info->values.begin(), it));
                auto arity_it = enum_info->variantTypes.find(*it);
                out_arity = (arity_it != enum_info->variantTypes.end()) ? arity_it->second.size() : 0;
                return true;
            }
        }
    }

    // 2. Try to resolve via qualified name (EnumName.Variant)
    auto dot_pos = pattern_type_name.find('.');
    if (dot_pos != std::string::npos) {
        std::string enum_name = pattern_type_name.substr(0, dot_pos);
        variant_name = pattern_type_name.substr(dot_pos + 1);
        if (type_system) {
            auto found = type_system->getType(enum_name);
            if (found && (found->tag == TypeTag::Enum || found->tag == TypeTag::UserDefined || found->tag == TypeTag::Frame)) {
                if (auto* enum_info = std::get_if<EnumType>(&found->extra)) {
                    auto it = std::find(enum_info->values.begin(), enum_info->values.end(), variant_name);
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

void bind_all_vars(Generator* gen, std::shared_ptr<LM::Frontend::AST::Expression> pattern, Reg val_reg) {
    if (!pattern) return;
    if (auto facts = gen->ownership_facts()) {
        auto found = facts->nodes.find(pattern->memory_info.semantic_id);
        if (found != facts->nodes.end() && !found->second.event.empty()) {
            LIR_Inst event(LIR_Op::Nop, Type::Void, UINT32_MAX, UINT32_MAX, UINT32_MAX);
            event.ownership = found->second.event; gen->emit_instruction(event);
        }
    }
    if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(pattern)) {
        if (var->name != "_") {
            gen->bind_variable(var->name, val_reg);
            if (var->inferred_type) gen->set_register_language_type(val_reg, var->inferred_type);
        }
    } else if (auto val_p = std::dynamic_pointer_cast<LM::Frontend::AST::ValPatternExpr>(pattern)) {
        Reg payload = gen->allocate_register();
        gen->emit_instruction(LIR_Inst(LIR_Op::Unwrap, Type::Ptr, payload, val_reg, 0, 1));
        gen->tag_register_erased(payload);
        TypePtr success_type = val_p->inferred_type;
        if (!success_type) {
            TypePtr val_type = gen->get_register_type(val_reg);
            if (!val_type) val_type = gen->get_register_language_type(val_reg);
            if (val_type) {
                if (auto* eu = std::get_if<ErrorUnionType>(&val_type->extra)) {
                    success_type = eu->successType;
                }
            }
        }
        if (success_type) {
            gen->set_register_type(payload, success_type);
            gen->set_register_language_type(payload, success_type);
        }
        gen->bind_variable(val_p->variableName, payload);
    } else if (auto err_p = std::dynamic_pointer_cast<LM::Frontend::AST::ErrPatternExpr>(pattern)) {
        Reg payload = gen->allocate_register();
        gen->emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
        gen->tag_register_erased(payload);
        gen->bind_variable(err_p->variableName, payload);
    } else if (auto err_t_p = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorTypePatternExpr>(pattern)) {
         Reg payload = gen->allocate_register();
         gen->emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
         gen->tag_register_erased(payload);
         for (size_t i = 0; i < err_t_p->parameterNames.size(); ++i) {
                Reg idx_reg = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64((int64_t)i)));
                Reg elem = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, payload, idx_reg));
                gen->tag_register_erased(elem);
                gen->bind_variable(err_t_p->parameterNames[i], elem);
         }
    } else if (auto list_p = std::dynamic_pointer_cast<LM::Frontend::AST::ListPatternExpr>(pattern)) {
        for (size_t i = 0; i < list_p->elements.size(); ++i) {
            Reg idx_reg = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(i)));
            Reg elem = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, elem, val_reg, idx_reg));
            gen->tag_register_erased(elem);
            bind_all_vars(gen, list_p->elements[i], elem);
        }
        if (list_p->restElement.has_value() && list_p->restElement.value() != "_") {
            Reg rest_list = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::ListCreate, Type::Ptr, rest_list, 0, 0));
            Reg len_reg = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, val_reg));
            LIR_BasicBlock* loop_cond = gen->create_basic_block("rest_slice_cond");
            LIR_BasicBlock* loop_body = gen->create_basic_block("rest_slice_body");
            LIR_BasicBlock* loop_exit = gen->create_basic_block("rest_slice_exit");
            Reg cur_idx = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, cur_idx, make_i64(list_p->elements.size())));
            gen->emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_cond->id));
            gen->add_block_edge(gen->get_current_block(), loop_cond);
            gen->set_current_block(loop_cond);
            Reg cmp = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::CmpLT, Type::Bool, cmp, cur_idx, len_reg));
            gen->emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp, 0, loop_exit->id));
            gen->add_block_edge(loop_cond, loop_body);
            gen->add_block_edge(loop_cond, loop_exit);
            gen->set_current_block(loop_body);
            Reg elem = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, elem, val_reg, cur_idx));
            gen->tag_register_erased(elem);
            Reg dummy_res = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::ListAppend, Type::Void, dummy_res, rest_list, elem));
            Reg next_idx = gen->allocate_register();
            Reg one_reg = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
            gen->emit_instruction(LIR_Inst(LIR_Op::Add, Type::I64, next_idx, cur_idx, one_reg));
            gen->emit_instruction(LIR_Inst(LIR_Op::Mov, Type::I64, cur_idx, next_idx, 0));
            gen->emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, loop_cond->id));
            gen->add_block_edge(loop_body, loop_cond);
            gen->set_current_block(loop_exit);
            gen->bind_variable(list_p->restElement.value(), rest_list);
        }
    } else if (auto tuple_p = std::dynamic_pointer_cast<LM::Frontend::AST::TuplePatternExpr>(pattern)) {
        for (size_t i = 0; i < tuple_p->elements.size(); ++i) {
            Reg idx_reg = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(i)));
            Reg elem = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, val_reg, idx_reg));
            gen->tag_register_erased(elem);
            bind_all_vars(gen, tuple_p->elements[i], elem);
        }
    } else if (auto dict_p = std::dynamic_pointer_cast<LM::Frontend::AST::DictPatternExpr>(pattern)) {
        for (const auto& field : dict_p->fields) {
            Reg key_reg = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, key_reg, BOX_PTR(lm_str_from_cstr(field.key.c_str()))));
            Reg elem = gen->allocate_register();
            gen->emit_instruction(LIR_Inst(LIR_Op::DictGet, Type::Ptr, elem, val_reg, key_reg));
            gen->tag_register_erased(elem);
            bind_all_vars(gen, field.pattern, elem);
        }
        if (dict_p->restBinding.has_value() && dict_p->restBinding.value() != "_") {
            gen->bind_variable(dict_p->restBinding.value(), val_reg);
        }
    } else if (auto binding = std::dynamic_pointer_cast<LM::Frontend::AST::BindingPatternExpr>(pattern)) {
        if (binding->typeName == "val") {
             if (!binding->patterns.empty()) {
                Reg payload = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::Unwrap, Type::Ptr, payload, val_reg, 0, 1));
                bind_all_vars(gen, binding->patterns[0], payload);
            }
            return;
        }
        if (binding->typeName == "err") {
             if (!binding->patterns.empty()) {
                Reg payload = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
                bind_all_vars(gen, binding->patterns[0], payload);
            }
            return;
        }
        int64_t tag = 0; size_t arity = 0;
        TypePtr m_type = binding->inferred_type;
        bool resolved = resolve_match_variant_info(gen->get_type_system().get(), m_type, binding->typeName, tag, arity);
        if (!resolved && m_type && (m_type->tag == TypeTag::Enum || m_type->tag == TypeTag::UserDefined)) {
            if (auto* et = std::get_if<EnumType>(&m_type->extra)) {
                resolved = resolve_match_variant_info(gen->get_type_system().get(), m_type, et->name + "." + binding->typeName, tag, arity);
            }
        }
        if (!resolved) {
            if (binding->patterns.empty() && binding->typeName != "_") {
                gen->bind_variable(binding->typeName, val_reg);
                return;
            }
            return; // Don't try to extract payload if not resolved
        }
        if (binding->patterns.empty()) return;

        Reg payload = gen->allocate_register();
        gen->emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
        if (binding->patterns.size() == 1) {
            bind_all_vars(gen, binding->patterns[0], payload);
        } else {
            for (size_t i = 0; i < binding->patterns.size(); ++i) {
                Reg idx_reg = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(i)));
                Reg elem = gen->allocate_register();
                gen->emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, payload, idx_reg));
                bind_all_vars(gen, binding->patterns[i], elem);
            }
        }
    }
}
}

void Generator::emit_stmt(LM::Frontend::AST::Statement& stmt) {
    if (stmt.line > 0) {
        current_source_loc_.line = stmt.line;
        current_source_loc_.file = current_module_;
    }
    emit_stmt_impl(stmt);
    if (ownership_facts_ && current_function_) {
        // End a proven nonescaping block-local lease at its last source use.
        // The release must precede this statement's tail effects: a consume
        // or a new checked borrow on the same allocation conflicts with a
        // still-live borrow. Objects retain their normal region
        // ownership/destruction. Keep a nullable zero in the handle register
        // for later reassignment cleanup.
        if (!dynamic_cast<LM::Frontend::AST::ReturnStatement*>(&stmt) &&
            !dynamic_cast<LM::Frontend::AST::BreakStatement*>(&stmt) &&
            !dynamic_cast<LM::Frontend::AST::ContinueStatement*>(&stmt)) {
            auto ends = ownership_facts_->borrow_ends.find(stmt.memory_info.semantic_id);
            if (std::getenv("LYMAR_DEBUG_BORROWS")) {
                std::cerr << "[borrow_ends] stmt " << current_function_->name
                          << " id=" << stmt.memory_info.semantic_id
                          << " found=" << (ends != ownership_facts_->borrow_ends.end())
                          << " checked_refs=" << checked_references_.size() << std::endl;
                if (ends != ownership_facts_->borrow_ends.end())
                    for (auto b : ends->second)
                        std::cerr << "    end binding=" << b
                                  << " handle=" << (checked_references_.count(b) ? checked_references_[b] : UINT32_MAX) << std::endl;
            }
            if (ends != ownership_facts_->borrow_ends.end()) for (auto binding : ends->second) {
                auto handle = checked_references_.find(binding);
                if (handle == checked_references_.end()) continue;
                emit_instruction(LIR_Inst(LIR_Op::RefRelease, Type::Void, UINT32_MAX, handle->second, UINT32_MAX, Memory::ReferenceNullable));
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::U64, handle->second, make_u64(0)));
            }
        }
        auto found = ownership_facts_->nodes.find(stmt.memory_info.semantic_id);
        if (found != ownership_facts_->nodes.end()) {
            const auto& fact = found->second;
            emit_ownership_event(fact.event);
            if (auto variable = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(&stmt)) {
                auto value = resolve_variable(variable->name);
                current_function_->ownership_provenance[value] = fact;
                // Unknown nested/opaque alias provenance needs a live reference
                // capability. Proven local transfers do not allocate handles.
                const bool initially_nil = !variable->initializer || (variable->initializer->inferred_type && variable->initializer->inferred_type->tag == TypeTag::Nil);
                if ((fact.managed || initially_nil) && (fact.unknown_origin || ownership_facts_->reference_bindings.count(fact.binding)) && value != UINT32_MAX) {
                    auto handle = allocate_register();
                    auto permission = Memory::ReferenceNullable | (ownership_facts_->writable_bindings.count(fact.binding) ? Memory::ReferenceWritable : 0);
                    emit_instruction(LIR_Inst(LIR_Op::RefCreate, Type::U64, handle, value, UINT32_MAX, permission));
                    checked_references_[fact.binding] = handle;
                }
            }
        }
    }
}

void Generator::emit_stmt_impl(LM::Frontend::AST::Statement& stmt) {
   // Unified region management: emit RegionEnter based on memory_info
   emit_region_enter_from_memory_info(stmt);
    
    if (auto expr_stmt = dynamic_cast<LM::Frontend::AST::ExprStatement*>(&stmt)) {
       // std::cout << "[DEBUG] Emitting ExprStatement" << std::endl;
        emit_expr_stmt(*expr_stmt);
    } else if (auto var_stmt = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(&stmt)) {
        emit_var_stmt(*var_stmt);
    } else if (auto dest_stmt = dynamic_cast<LM::Frontend::AST::DestructuringDeclaration*>(&stmt)) { 
        emit_destructuring_var_stmt(*dest_stmt);
    } else if (auto block_stmt = dynamic_cast<LM::Frontend::AST::BlockStatement*>(&stmt)) {
        emit_block_stmt(*block_stmt);
    } else if (auto if_stmt = dynamic_cast<LM::Frontend::AST::IfStatement*>(&stmt)) {
        emit_if_stmt(*if_stmt);
    } else if (auto while_stmt = dynamic_cast<LM::Frontend::AST::WhileStatement*>(&stmt)) {
        emit_while_stmt(*while_stmt);
    } else if (auto for_stmt = dynamic_cast<LM::Frontend::AST::ForStatement*>(&stmt)) {
        emit_for_stmt(*for_stmt);
    } else if (auto iter_stmt = dynamic_cast<LM::Frontend::AST::IterStatement*>(&stmt)) {
        emit_iter_stmt(*iter_stmt);
    } else if (auto break_stmt = dynamic_cast<LM::Frontend::AST::BreakStatement*>(&stmt)) {
        emit_break_stmt(*break_stmt);
    } else if (auto continue_stmt = dynamic_cast<LM::Frontend::AST::ContinueStatement*>(&stmt)) {
        emit_continue_stmt(*continue_stmt);
    } else if (auto return_stmt = dynamic_cast<LM::Frontend::AST::ReturnStatement*>(&stmt)) {
        emit_return_stmt(*return_stmt);
    } else if (auto func_stmt = dynamic_cast<LM::Frontend::AST::FunctionDeclaration*>(&stmt)) {
        emit_func_stmt(*func_stmt);
    } else if (auto import_stmt = dynamic_cast<LM::Frontend::AST::ImportStatement*>(&stmt)) {
        emit_import_stmt(*import_stmt);
    } else if (auto match_stmt = dynamic_cast<LM::Frontend::AST::MatchStatement*>(&stmt)) {
        emit_match_stmt(*match_stmt);
    } else if (auto contract_stmt = dynamic_cast<LM::Frontend::AST::ContractStatement*>(&stmt)) {
        emit_contract_stmt(*contract_stmt);
    } else if (auto staged_stmt = dynamic_cast<LM::Frontend::AST::StagedStatement*>(&stmt)) {
        emit_staged_stmt(*staged_stmt);
    } else if (auto staged_block = dynamic_cast<LM::Frontend::AST::StagedBlockStatement*>(&stmt)) {
        emit_staged_block(*staged_block);
    } else if (auto parallel_stmt = dynamic_cast<LM::Frontend::AST::ParallelStatement*>(&stmt)) {
        emit_parallel_stmt(*parallel_stmt);
    } else if (auto concurrent_stmt = dynamic_cast<LM::Frontend::AST::ConcurrentStatement*>(&stmt)) {
       // std::cout << "[DEBUG] Emitting ConcurrentStatement" << std::endl;
        emit_concurrent_stmt(*concurrent_stmt);
    } else if (auto task_stmt = dynamic_cast<LM::Frontend::AST::TaskStatement*>(&stmt)) {
        emit_task_stmt(*task_stmt);
    } else if (auto worker_stmt = dynamic_cast<LM::Frontend::AST::WorkerStatement*>(&stmt)) {
        emit_worker_stmt(*worker_stmt);
    } else if (auto unsafe_stmt = dynamic_cast<LM::Frontend::AST::UnsafeStatement*>(&stmt)) {
        emit_unsafe_stmt(*unsafe_stmt);
    } else if (auto trait_stmt = dynamic_cast<LM::Frontend::AST::TraitDeclaration*>(&stmt)) {
        emit_trait_stmt(*trait_stmt);
    } else if (auto frame_stmt = dynamic_cast<LM::Frontend::AST::FrameDeclaration*>(&stmt)) {
        emit_frame_stmt(*frame_stmt);
    } else if (auto mixin_stmt = dynamic_cast<LM::Frontend::AST::MixinDeclaration*>(&stmt)) {
        // Mixin declarations are flattened at compile time
    } else if (auto embed_stmt = dynamic_cast<LM::Frontend::AST::EmbedStatement*>(&stmt)) {
        // Embed statements are promoted at compile time
    } else if (auto module_stmt = dynamic_cast<LM::Frontend::AST::ModuleDeclaration*>(&stmt)) {
        emit_module_stmt(*module_stmt);
    } else if (auto type_decl = dynamic_cast<LM::Frontend::AST::TypeDeclaration*>(&stmt)) {
        // Type aliases don't generate code
    } else if (auto enum_decl = dynamic_cast<LM::Frontend::AST::EnumDeclaration*>(&stmt)) {
        // Enums don't generate code yet
    } else {
        report_error("Unsupported statement type in LIR generator");
    }
    
    // Unified region management: emit RegionExit based on memory_info
    emit_region_exit_from_memory_info(stmt);
}


void Generator::emit_expr_stmt(LM::Frontend::AST::ExprStatement& stmt) {
    // Empty statements (`;`, error-recovery nodes) carry a null expression.
    if (!stmt.expression) return;
    emit_expr(*stmt.expression);
}





void Generator::emit_var_stmt(LM::Frontend::AST::VarDeclaration& stmt) {
    // Track length aliases for any scope.
    if (stmt.initializer) {
        auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(stmt.initializer.get());
        if (call && call->arguments.empty() && call->namedArgs.empty()) {
            auto mem = dynamic_cast<LM::Frontend::AST::MemberExpr*>(call->callee.get());
            if (mem && mem->name == "len" && !mem->isSafeAccess) {
                if (auto var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(mem->object.get())) {
                    record_length_alias(stmt.name, var->name);
                }
            }
        }
    }
    if (stmt.type && stmt.type.value()->typeName == "atomic") {
        Reg initial = stmt.initializer ? emit_expr(*stmt.initializer) : allocate_register();
        if (!stmt.initializer) emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, initial, make_i64(0)));
        Reg cell = allocate_register();
        LIR_Inst create(LIR_Op::NewFrame, Type::Ptr, cell, 0, 0, 1);
        create.type_name = "__atomic_scalar";
        emit_instruction(create);
        emit_instruction(LIR_Inst(LIR_Op::FrameSetFieldAtomic, Type::Void, cell, 0, initial));
        set_register_abi_type(cell, Type::Ptr);
        // Only the direct module-init / script scope is global. Declarations
        // inside nested blocks (including top-level `unsafe { ... }` blocks)
        // are lexical locals and must follow normal scope lifetimes.
        bool is_top_level = (current_function_ == nullptr) ||
                            (current_function_ && scope_stack_.size() == 1 &&
                             (current_function_->name == current_module_ + ".__init__" ||
                              current_function_->name == "__top_level_wrapper__"));
        if (is_top_level) {
            std::string qualified_name = (!current_module_.empty() && current_module_ != "root") ? (current_module_ + "." + stmt.name) : stmt.name;
            global_variables_.insert(qualified_name);
            global_variables_.insert(stmt.name);
            LIR_Inst store(LIR_Op::StoreGlobal, Type::Void, 0, cell, 0);
            store.func_name = qualified_name;
            emit_instruction(store);
        }
        bind_variable(stmt.name, cell);
        return;
    }

    // Determine the declared type first, before processing the initializer
    TypePtr declared_type = nullptr;
    if (stmt.type.has_value()) {
        auto type_annotation = *stmt.type.value();
        if (type_annotation.typeName == "u32") {
            declared_type = std::make_shared<::Type>(::TypeTag::UInt32);
        } else if (type_annotation.typeName == "u16") {
            declared_type = std::make_shared<::Type>(::TypeTag::UInt16);
        } else if (type_annotation.typeName == "u8") {
            declared_type = std::make_shared<::Type>(::TypeTag::UInt8);
        } else if (type_annotation.typeName == "u64") {
            declared_type = std::make_shared<::Type>(::TypeTag::UInt64);
        } else if (type_annotation.typeName == "u128") {
            declared_type = std::make_shared<::Type>(::TypeTag::UInt128);
        } else if (type_annotation.typeName == "int") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int64);
        } else if (type_annotation.typeName == "i64") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int64);
        } else if (type_annotation.typeName == "i32") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int32);
        } else if (type_annotation.typeName == "i16") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int16);
        } else if (type_annotation.typeName == "i8") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int8);
        } else if (type_annotation.typeName == "i128") {
            declared_type = std::make_shared<::Type>(::TypeTag::Int128);
        } else if (type_annotation.typeName == "f64") {
            declared_type = std::make_shared<::Type>(::TypeTag::Float64);
        } else if (type_annotation.typeName == "f32") {
            declared_type = std::make_shared<::Type>(::TypeTag::Float32);
        } else if (type_annotation.typeName == "bool") {
            declared_type = std::make_shared<::Type>(::TypeTag::Bool);
        } else if (type_annotation.typeName == "d2") {
            declared_type = std::make_shared<::Type>(::TypeTag::Decimal2);
        } else if (type_annotation.typeName == "d4") {
            declared_type = std::make_shared<::Type>(::TypeTag::Decimal4);
        } else if (type_annotation.typeName == "d6") {
            declared_type = std::make_shared<::Type>(::TypeTag::Decimal6);
        } else if (type_annotation.typeName == "decimal") {
            declared_type = std::make_shared<::Type>(::TypeTag::Decimal2);
        } else if (type_annotation.typeName == "string") {
            declared_type = std::make_shared<::Type>(::TypeTag::String);
        } else if (type_annotation.typeName == "any") {
            declared_type = std::make_shared<::Type>(::TypeTag::Any);
        }
    }

    // Check if this is a module-level variable (global)
    // Treat as global if: we're not inside a function (or inside __init__ function)
    bool is_top_level = (current_function_ == nullptr) ||
                        (current_function_ && scope_stack_.size() == 1 &&
                         (current_function_->name == current_module_ + ".__init__" ||
                          current_function_->name == "__top_level_wrapper__"));
    if (is_top_level) {
        std::string qualified_name = (!current_module_.empty() && current_module_ != "root") ? (current_module_ + "." + stmt.name) : stmt.name;
        global_variables_.insert(qualified_name);
        global_variables_.insert(stmt.name);
        Reg val_reg = 0;
        if (stmt.initializer) {
            // A folded staged fn call must behave exactly like its constant literal,
            // including the declared-type literal path below.
            LM::Frontend::AST::Expression* init = stmt.initializer.get();
            if (auto* call = dynamic_cast<LM::Frontend::AST::CallExpr*>(init))
                if (call->foldedConst) init = call->foldedConst.get();
            if (auto literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(init)) {
                val_reg = emit_literal_expr(*literal, declared_type);
            } else {
                val_reg = emit_expr(*stmt.initializer);
            }
        } else {
            val_reg = allocate_register();
            Backend::Value nil_val = VAL_NIL;
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, val_reg, nil_val));
        }
        // Erased-domain bindings (any/union/optional) must hold tagged LmValue
        // words. Aliasing the producer register would relabel it and store the
        // raw word unconverted; route through a fresh erased-typed Mov so the
        // backend materializes the tagged representation at the boundary.
        if (declared_type) {
            TypePtr probe = declared_type;
            if (stmt.type.has_value()) {
                auto& ta = *stmt.type.value();
                if (ta.isOptional || ta.isFallible) {
                    ::UnionType ut;
                    ut.types.push_back(declared_type);
                    ut.types.push_back(std::make_shared<::Type>(::TypeTag::Nil));
                    probe = std::make_shared<::Type>(::TypeTag::Union, ut);
                }
            }
            if (language_type_to_abi_type(probe) == Type::Ptr && stmt.initializer) {
                Reg tagged_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Mov, Type::Ptr, tagged_reg, val_reg, 0));
                val_reg = tagged_reg;
            }
        }
        // Track length aliases: `var n = xs.len()` makes n an alias for xs.len().
        if (stmt.initializer) {
            auto call = dynamic_cast<LM::Frontend::AST::CallExpr*>(stmt.initializer.get());
            if (call && call->arguments.empty() && call->namedArgs.empty()) {
                auto mem = dynamic_cast<LM::Frontend::AST::MemberExpr*>(call->callee.get());
                if (mem && mem->name == "len" && !mem->isSafeAccess) {
                                            if (auto var = dynamic_cast<LM::Frontend::AST::VariableExpr*>(mem->object.get())) {
                        record_length_alias(stmt.name, var->name);
                    }
                }
            }
        }
        bind_variable(stmt.name, val_reg);
        if (declared_type) {
            // declared_type is the bare base type; re-apply the ? / ?E modifiers
            // so union-typed registers get object-kind provenance in the backend.
            TypePtr effective_type = declared_type;
            if (stmt.type.has_value()) {
                auto& ta = *stmt.type.value();
                if (ta.isOptional) {
                    ::UnionType ut;
                    ut.types.push_back(declared_type);
                    ut.types.push_back(std::make_shared<::Type>(::TypeTag::Nil));
                    effective_type = std::make_shared<::Type>(::TypeTag::Union, ut);
                } else if (ta.isFallible) {
                    ::ErrorUnionType eut;
                    eut.successType = declared_type;
                    eut.errorTypes = ta.errorTypes;
                    eut.isGenericError = ta.errorTypes.empty();
                    effective_type = std::make_shared<::Type>(::TypeTag::ErrorUnion, eut);
                }
            }
            set_register_language_type(val_reg, effective_type);
            set_register_abi_type(val_reg, language_type_to_abi_type(effective_type));
        }
        LIR_Inst store_inst(LIR_Op::StoreGlobal, Type::Void, 0, val_reg, 0);
        store_inst.func_name = qualified_name;
        emit_instruction(store_inst);
        return;
    }

    Reg value_reg;
    
    if (stmt.initializer) {
        // Unwrap a folded staged fn call so it takes the same literal/declared-type
        // path as a plain constant initializer.
        LM::Frontend::AST::Expression* init = stmt.initializer.get();
        if (auto* call = dynamic_cast<LM::Frontend::AST::CallExpr*>(init))
            if (call->foldedConst) init = call->foldedConst.get();
        Reg value = 0;
        if (auto literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(init)) {
            value = emit_literal_expr(*literal, declared_type);
        } else {
            value = emit_expr(*stmt.initializer);
        }

        bool is_literal = (dynamic_cast<LM::Frontend::AST::LiteralExpr*>(init) != nullptr);
        bool is_immutable = stmt.isConst;
        bool is_var_alias = is_variable_alias_expr(stmt.initializer.get());

        // The initializer register's language type is the lowering source of
        // truth: dynamic boundaries (dict element access, indirect calls)
        // legitimately produce erased words that can hold nil even when the
        // expression's inferred type is scalar. Relabeling with the inferred
        // type would route those words through scalar untagging and destroy
        // the nil representation.
        TypePtr producer_type = get_register_language_type(value);
        TypePtr bind_type = producer_type ? producer_type : stmt.initializer->inferred_type;

        if (is_literal || (is_immutable && !is_var_alias)) {
            value_reg = value;
        } else {
            value_reg = allocate_register();
            Type abi_type = language_type_to_abi_type(bind_type);
            emit_instruction(LIR_Inst(LIR_Op::Mov, abi_type, value_reg, value, 0));
        }
        
        if (declared_type) {
            // declared_type is the bare base type; re-apply the ? / ?E modifiers
            // so union-typed registers get object-kind provenance in the backend.
            TypePtr effective_type = declared_type;
            if (stmt.type.has_value()) {
                auto& ta = *stmt.type.value();
                if (ta.isOptional) {
                    ::UnionType ut;
                    ut.types.push_back(declared_type);
                    ut.types.push_back(std::make_shared<::Type>(::TypeTag::Nil));
                    effective_type = std::make_shared<::Type>(::TypeTag::Union, ut);
                } else if (ta.isFallible) {
                    ::ErrorUnionType eut;
                    eut.successType = declared_type;
                    eut.errorTypes = ta.errorTypes;
                    eut.isGenericError = ta.errorTypes.empty();
                    effective_type = std::make_shared<::Type>(::TypeTag::ErrorUnion, eut);
                }
            }
            set_register_language_type(value_reg, effective_type);
        } else {
            set_register_type(value_reg, bind_type);
        }
    } else {
        // Initialize with nil
        value_reg = allocate_register();
        auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
        Backend::Value nil_val = VAL_NIL;
        Type abi_type = language_type_to_abi_type(stmt.inferred_type);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, abi_type, value_reg, nil_val));
        set_register_type(value_reg, nil_type);
    }
   // std::cout << "[DEBUG] Binding variable: " << stmt.name << " to register " << value_reg << std::endl;
    bind_variable(stmt.name, value_reg);
   // std::cout << "[DEBUG] emit_var_stmt completed for: " << stmt.name << std::endl;
}
void Generator::emit_destructuring_var_stmt(LM::Frontend::AST::DestructuringDeclaration& stmt) {
    Reg init_reg = emit_expr(*stmt.initializer);
    TypePtr init_type = stmt.initializer ? stmt.initializer->inferred_type : nullptr;
    
    if (!init_type) {
        init_type = get_register_language_type(init_reg);
    }

    if (init_type && init_type->tag == ::TypeTag::Tuple) {
        auto* tuple_type = std::get_if<TupleType>(&init_type->extra);
        if (tuple_type) {
            for (size_t i = 0; i < std::min(stmt.names.size(), tuple_type->elementTypes.size()); ++i) {
                Reg val_reg = allocate_register();
                Reg index_reg = allocate_register();
                auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                Backend::Value index_val = make_i64(i);
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, index_val));
                set_register_type(index_reg, int_type);
                
                Type abi_type = language_type_to_abi_type(tuple_type->elementTypes[i]);
                emit_instruction(LIR_Inst(LIR_Op::TupleGet, abi_type, val_reg, init_reg, index_reg));
                set_register_language_type(val_reg, tuple_type->elementTypes[i]);
                bind_variable(stmt.names[i], val_reg);
            }
        }
    } else if (init_type && (init_type->tag == ::TypeTag::List || init_type->tag == ::TypeTag::Any)) {
        TypePtr elem_type = (init_type->tag == ::TypeTag::List) ? 
            std::get<ListType>(init_type->extra).elementType : 
            std::make_shared<::Type>(::TypeTag::Any);

        for (size_t i = 0; i < stmt.names.size(); ++i) {
            Reg val_reg = allocate_register();
            Reg index_reg = allocate_register();
            auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
            Backend::Value index_val = make_i64(i);
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, index_val));
            set_register_type(index_reg, int_type);
            
            Type abi_type = language_type_to_abi_type(elem_type);
            // Use ListIndex as the generic indexer for List/Any
            emit_instruction(LIR_Inst(LIR_Op::ListIndex, abi_type, val_reg, init_reg, index_reg));
            set_register_language_type(val_reg, elem_type);
            bind_variable(stmt.names[i], val_reg);
        }
    } else {
        // Fallback: Bind to nil if type is unknown or unsupported
        for (const auto& name : stmt.names) {
            Reg val_reg = allocate_register();
            Backend::Value nil_val = VAL_NIL;
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, val_reg, nil_val));
            bind_variable(name, val_reg);
        }
    }
}


void Generator::emit_block_stmt(LM::Frontend::AST::BlockStatement& stmt) {
    enter_scope();
    for (const auto& block_stmt : stmt.statements) {
        if (m_is_terminated) break;
        emit_stmt(*block_stmt);
    }
    exit_scope();
}


void Generator::emit_if_stmt(LM::Frontend::AST::IfStatement& stmt) {
    bool prev_in_control_flow = cfg_context_.in_control_flow;
    cfg_context_.in_control_flow = true;

    // Compile-time-constant condition (e.g. osid.TARGET_OS == osid.OS_WINDOWS):
    // emit only the live branch so dead platform dispatch produces no code.
    if (stmt.const_branch == 1) {
        if (stmt.thenBranch) emit_stmt(*stmt.thenBranch);
        cfg_context_.in_control_flow = prev_in_control_flow;
        return;
    }
    if (stmt.const_branch == 0) {
        if (stmt.elseBranch) emit_stmt(*stmt.elseBranch);
        cfg_context_.in_control_flow = prev_in_control_flow;
        return;
    }

    if (cfg_context_.building_cfg) {
        // CFG mode: create basic blocks
        emit_if_stmt_cfg(stmt);
    } else {
        // Linear mode: use conditional jumps
        emit_if_stmt_linear(stmt);
    }
    
    cfg_context_.in_control_flow = prev_in_control_flow;
}


void Generator::emit_if_stmt_cfg(LM::Frontend::AST::IfStatement& stmt) {
    // CFG mode: create basic blocks
    LIR_BasicBlock* then_block = create_basic_block("if_then");
    LIR_BasicBlock* else_block = stmt.elseBranch ? create_basic_block("if_else") : nullptr;
    LIR_BasicBlock* end_block = create_basic_block("if_end");
    
    // Emit condition check in current block
    Reg condition = emit_expr(*stmt.condition);
    Reg condition_bool = condition;
    
    // Conditional jump: if false, go to else (or end if no else)
    uint32_t false_target = else_block ? else_block->id : end_block->id;
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, condition_bool, 0, false_target));
    
    // Set up edges from current block
    add_block_edge(get_current_block(), then_block);
    if (else_block) {
        add_block_edge(get_current_block(), else_block);
    } else {
        add_block_edge(get_current_block(), end_block);
    }
    
    // === Then Block ===
    set_current_block(then_block);
    
    // Emit then branch
    if (stmt.thenBranch) {
        emit_stmt(*stmt.thenBranch);
    }
    
    // Jump to end after then branch (only if no terminator already exists)
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, end_block->id));
        add_block_edge(get_current_block(), end_block);  // Add CFG edge from CURRENT block (which might have changed)
    }
    
    // === Else Block (if present) ===
    if (else_block) {
        set_current_block(else_block);
        
        // Emit else branch
        if (stmt.elseBranch) {
            emit_stmt(*stmt.elseBranch);
        }
        
        // Jump to end after else branch (only if no terminator already exists)
        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, end_block->id));
            add_block_edge(get_current_block(), end_block);  // Add CFG edge
        }
    } else {
        // No else block, add edge from condition block to end block
        // (This was missing in some cases where JumpIfFalse target was end_block)
    }
    
    // === End Block: continuation ===
    set_current_block(end_block);
    
    // Don't mark end_block as terminated - it's a continuation point for subsequent statements
    // Only mark as terminated if it has explicit terminator instructions
    if (end_block && end_block->has_terminator()) {
        end_block->terminated = true;
    }
}



void Generator::emit_if_stmt_linear(LM::Frontend::AST::IfStatement& stmt) {
    Reg condition = emit_expr(*stmt.condition);
    Reg condition_bool = condition;
    
    // Reserve space for jump instructions
    size_t false_jump_pc = current_function_->instructions.size();
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, condition_bool, 0)); // Placeholder target
    
    // Emit then branch
    emit_stmt(*stmt.thenBranch);
    bool then_terminated = m_is_terminated;
    
    if (stmt.elseBranch) {
        // Reserve space for jump to end
        size_t end_jump_pc = 0;
        if (!then_terminated) {
            end_jump_pc = current_function_->instructions.size();
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0)); // Placeholder target
        }
        
        // Update false jump to point to else branch
        size_t else_start_pc = current_function_->instructions.size();
        current_function_->instructions[false_jump_pc].imm = else_start_pc;
        
        m_is_terminated = false;

        // Emit else branch
        emit_stmt(*stmt.elseBranch);
        bool else_terminated = m_is_terminated;
        
        // Update end jump to point after else branch
        size_t end_pc = current_function_->instructions.size();
        if (!then_terminated) {
            current_function_->instructions[end_jump_pc].imm = end_pc;
        }

        m_is_terminated = then_terminated && else_terminated;
    } else {
        // No else branch - the false jump should skip the then branch
        size_t end_pc = current_function_->instructions.size();
        current_function_->instructions[false_jump_pc].imm = end_pc;

        m_is_terminated = false;
    }
}


void Generator::emit_while_stmt(LM::Frontend::AST::WhileStatement& stmt) {
    bool prev_in_control_flow = cfg_context_.in_control_flow;
    cfg_context_.in_control_flow = true;
    
    if (cfg_context_.building_cfg) {
        // CFG mode: create basic blocks
        emit_while_stmt_cfg(stmt);
    } else {
        // Linear mode: use loop instructions
        emit_while_stmt_linear(stmt);
    }
    
    cfg_context_.in_control_flow = prev_in_control_flow;
}


void Generator::emit_while_stmt_cfg(LM::Frontend::AST::WhileStatement& stmt) {
    // CFG mode: create basic blocks for while loop
    bool counting_proof_ok = false;
    std::string counting_loop_var, counting_list_var;
    if (stmt.condition && stmt.body) {
        auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(stmt.condition.get());
        if (bin && bin->op == LM::Frontend::TokenType::LESS) {
            auto lhs = dynamic_cast<LM::Frontend::AST::VariableExpr*>(bin->left.get());
            if (lhs) {
                std::string ivar = lhs->name;
                std::string cand = bound_list_candidate(bin->right.get());
                if (!cand.empty() && !body_has_break_or_continue(stmt.body.get())) {
                    auto ls = last_stmt(stmt.body.get());
                    if (ls && while_incr_is_plus_one_stmt(ls, ivar)) {
                        bool direct = dynamic_cast<LM::Frontend::AST::CallExpr*>(bin->right.get()) != nullptr;
                        std::string ln;
                        if (direct) ln = cand;
                        else ln = resolve_length_alias(cand);
                        if (!ln.empty() && !body_assigns_var_before_last(stmt.body.get(), ivar) &&
                            !stmt_assigns_var(stmt.body.get(), ln)) {
                            counting_loop_var = ivar;
                            counting_list_var = ln;
                            counting_proof_ok = true;
                        }
                    }
                }
            }
        }
    }
        if (counting_proof_ok) {
        RangeBoundProof proof;
        proof.function = current_function_.get();
        proof.loop_var = counting_loop_var;
        proof.list_var = counting_list_var;
        range_bound_proofs_.push_back(proof);
    }
    enter_scope();
    enter_loop();

    LIR_BasicBlock* header_block = create_basic_block("while_header");
    LIR_BasicBlock* body_block = create_basic_block("while_body");
    LIR_BasicBlock* end_block = create_basic_block("while_end");
    
    // Set loop labels for break/continue
    set_loop_labels(header_block->id, end_block->id, header_block->id);
    
    // Connect current block to header block
    add_block_edge(get_current_block(), header_block);
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    
    // Emit condition check in header block
    set_current_block(header_block);
    
    // Emit loop condition
    Reg condition = emit_expr(*stmt.condition);
    Reg condition_bool = condition;
    
    // Conditional jump: if false, exit loop
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, condition_bool, 0, end_block->id));
    
    // Set up edges from header block
    add_block_edge(get_current_block(), body_block);  // Continue if true
    add_block_edge(get_current_block(), end_block);   // Exit if false
    
    // === Body Block ===
    set_current_block(body_block);

    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        auto& p = range_bound_proofs_.back();
        p.function = current_function_.get();
        p.loop_var_reg = resolve_variable(p.loop_var);
        p.list_reg = resolve_variable(p.list_var);
        p.body_start = current_function_->instructions.size();
    }

    // Emit loop body
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        range_bound_proofs_.back().body_end = current_function_->instructions.size();
    }

    // Jump back to header to continue loop
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    // === End Block: continuation ===
    set_current_block(end_block);

    if (counting_proof_ok && !range_bound_proofs_.empty()) range_bound_proofs_.pop_back();
    exit_loop();
    exit_scope();
    
    // Don't mark end_block as terminated - it's a continuation point for subsequent statements
    // Only mark as terminated if it has explicit terminator instructions
    if (end_block && end_block->has_terminator()) {
        end_block->terminated = true;
    }
}


void Generator::emit_while_stmt_linear(LM::Frontend::AST::WhileStatement& stmt) {
    bool counting_proof_ok = false;
    std::string counting_loop_var, counting_list_var;
    if (stmt.condition && stmt.body) {
        auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(stmt.condition.get());
        if (bin && bin->op == LM::Frontend::TokenType::LESS) {
            auto lhs = dynamic_cast<LM::Frontend::AST::VariableExpr*>(bin->left.get());
            if (lhs) {
                std::string ivar = lhs->name;
                std::string cand = bound_list_candidate(bin->right.get());
                if (!cand.empty() && !body_has_break_or_continue(stmt.body.get())) {
                    auto ls = last_stmt(stmt.body.get());
                    if (ls && while_incr_is_plus_one_stmt(ls, ivar)) {
                        bool direct = dynamic_cast<LM::Frontend::AST::CallExpr*>(bin->right.get()) != nullptr;
                        std::string ln;
                        if (direct) ln = cand;
                        else ln = resolve_length_alias(cand);
                        if (!ln.empty() && !body_assigns_var_before_last(stmt.body.get(), ivar) &&
                            !stmt_assigns_var(stmt.body.get(), ln)) {
                            counting_loop_var = ivar;
                            counting_list_var = ln;
                            counting_proof_ok = true;
                        }
                    }
                }
            }
        }
    }
    if (counting_proof_ok) {
        RangeBoundProof proof;
        proof.function = current_function_.get();
        proof.loop_var = counting_loop_var;
        proof.list_var = counting_list_var;
        range_bound_proofs_.push_back(proof);
    }
    enter_scope();
    enter_loop();

    // The exit position is unknown while the body lowers, so break uses a
    // symbolic label resolved at function close (same scheme as
    // emit_linear_iter_loop). continue targets the condition, which is
    // already a known raw index.
    const uint32_t exit_label_id = generate_label();
    loop_stack_.back().end_label = exit_label_id;
    loop_stack_.back().symbolic_labels = true;

    Imm cond_label = (Imm)current_function_->instructions.size();
    place_label(cond_label);
    set_loop_labels(static_cast<uint32_t>(cond_label), exit_label_id, static_cast<uint32_t>(cond_label));
    Reg cond_reg = emit_expr(*stmt.condition);

    size_t jump_to_patch = current_function_->instructions.size();
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, Type::Void, 0, cond_reg, 0, 0));

    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        auto& p = range_bound_proofs_.back();
        p.function = current_function_.get();
        p.loop_var_reg = resolve_variable(p.loop_var);
        p.list_reg = resolve_variable(p.list_var);
        p.body_start = current_function_->instructions.size();
    }
    if (stmt.body) emit_stmt(*stmt.body);
    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        range_bound_proofs_.back().body_end = current_function_->instructions.size();
    }

    emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, cond_label));

    Imm end_pc = (Imm)current_function_->instructions.size();
    current_function_->instructions[jump_to_patch].imm = end_pc;
    place_label(exit_label_id);

    if (counting_proof_ok && !range_bound_proofs_.empty()) range_bound_proofs_.pop_back();
    exit_loop();
    exit_scope();
}


void Generator::emit_for_stmt(LM::Frontend::AST::ForStatement& stmt) {
    bool prev_in_control_flow = cfg_context_.in_control_flow;
    cfg_context_.in_control_flow = true;
    
    if (cfg_context_.building_cfg) {
        // CFG mode: create basic blocks
        emit_for_stmt_cfg(stmt);
    } else {
        // Linear mode: use loop instructions
        emit_for_stmt_linear(stmt);
    }
    
    cfg_context_.in_control_flow = prev_in_control_flow;
}


void Generator::emit_for_stmt_cfg(LM::Frontend::AST::ForStatement& stmt) {
    // CFG mode: create basic blocks for for loop
    bool counting_proof_ok = false;
    std::string counting_loop_var;
    std::string counting_list_var;
    {
        std::string ivar = for_loop_var(stmt);
        if (!ivar.empty() && for_incr_is_plus_one(stmt, ivar)) {
            std::string cand;
            if (for_cond_is_lt_bound(stmt, ivar, cand)) {
                // Resolve cand to an underlying list variable.
                std::string ln;
                auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(stmt.condition.get());
                bool direct = false;
                if (bin && bin->right) {
                    direct = dynamic_cast<LM::Frontend::AST::CallExpr*>(bin->right.get()) != nullptr;
                }
                if (direct) {
                    ln = cand;
                } else {
                    ln = resolve_length_alias(cand);
                }
                if (!ln.empty() && !stmt_assigns_var(stmt.body.get(), ivar) &&
                    !stmt_assigns_var(stmt.body.get(), ln)) {
                    // ensure ln refers to a list variable: if cand came from xs.len(), ln=cand list name
                    counting_loop_var = ivar;
                    counting_list_var = ln;
                    counting_proof_ok = true;
                }
            }
        }
    }
    if (counting_proof_ok) {
        RangeBoundProof proof;
        proof.function = current_function_.get();
        proof.loop_var = counting_loop_var;
        proof.list_var = counting_list_var;
        range_bound_proofs_.push_back(proof);
    }
    enter_scope();
    enter_loop();
    
    LIR_BasicBlock* init_block = create_basic_block("for_init");
    LIR_BasicBlock* header_block = create_basic_block("for_header");
    LIR_BasicBlock* body_block = create_basic_block("for_body");
    LIR_BasicBlock* increment_block = create_basic_block("for_increment");
    LIR_BasicBlock* end_block = create_basic_block("for_end");
    
    // Set loop labels for break/continue
    set_loop_labels(header_block->id, end_block->id, increment_block->id);
    
    // Connect current block to init block
    add_block_edge(get_current_block(), init_block);
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, init_block->id));
    
    // === Init Block (executed only once) ===
    set_current_block(init_block);
    
    if (stmt.initializer) {
        emit_stmt(*stmt.initializer);
    }
    
    // Jump to header after initialization
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(init_block, header_block);
    
    // === Header Block (executed each iteration) ===
    set_current_block(header_block);
    
    // Emit condition check
    Reg condition = allocate_register();
    if (stmt.condition) {
        condition = emit_expr(*stmt.condition);
    } else {
        // No condition - always true
        auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
        Backend::Value true_val = VAL_TRUE;
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, LIR::Type::Bool, condition, true_val));
        set_register_type(condition, bool_type);
    }
    
    // Conditional jump: if false, exit loop
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, condition, 0, end_block->id));
    
    // Set up edges from header block
    add_block_edge(get_current_block(), body_block);  // Continue if true
    add_block_edge(get_current_block(), end_block);   // Exit if false
    
    // === Body Block ===
    set_current_block(body_block);

    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        auto& p = range_bound_proofs_.back();
        p.function = current_function_.get();
        p.loop_var_reg = resolve_variable(p.loop_var);
        p.list_reg = resolve_variable(p.list_var);
        p.body_start = current_function_->instructions.size();
    }

    // Emit loop body
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        range_bound_proofs_.back().body_end = current_function_->instructions.size();
    }
    
    // Jump to increment block
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }
    
    // === Increment Block ===
    set_current_block(increment_block);
    
    // Emit increment - for loop increment is typically an assignment expression
    if (stmt.increment) {
        // Create an expression statement from increment expression
        LM::Frontend::AST::ExprStatement expr_stmt;
        expr_stmt.expression = stmt.increment;
        emit_stmt(expr_stmt);
    }
    
    // Jump back to header to continue loop
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(increment_block, header_block);
    }

    // === End Block: continuation ===
    set_current_block(end_block);

    if (counting_proof_ok && !range_bound_proofs_.empty()) range_bound_proofs_.pop_back();
    exit_loop();
    exit_scope();
    
    // Don't mark end_block as terminated - it's a continuation point for subsequent statements
    // Only mark as terminated if it has explicit terminator instructions
    if (end_block && end_block->has_terminator()) {
        end_block->terminated = true;
    }
}


void Generator::emit_for_stmt_linear(LM::Frontend::AST::ForStatement& stmt) {
    bool counting_proof_ok = false;
    std::string counting_loop_var, counting_list_var;
    {
        std::string ivar = for_loop_var(stmt);
        if (!ivar.empty() && for_incr_is_plus_one(stmt, ivar)) {
            std::string cand;
            if (for_cond_is_lt_bound(stmt, ivar, cand)) {
                bool direct = false;
                auto bin = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(stmt.condition.get());
                if (bin && bin->right) direct = dynamic_cast<LM::Frontend::AST::CallExpr*>(bin->right.get()) != nullptr;
                std::string ln;
                if (direct) ln = cand;
                else ln = resolve_length_alias(cand);
                if (!ln.empty() && !stmt_assigns_var(stmt.body.get(), ivar) &&
                    !stmt_assigns_var(stmt.body.get(), ln)) {
                    counting_loop_var = ivar;
                    counting_list_var = ln;
                    counting_proof_ok = true;
                }
            }
        }
    }
    if (counting_proof_ok) {
        RangeBoundProof proof;
        proof.function = current_function_.get();
        proof.loop_var = counting_loop_var;
        proof.list_var = counting_list_var;
        range_bound_proofs_.push_back(proof);
    }
    enter_scope();
    enter_loop();
    if (stmt.initializer) emit_stmt(*stmt.initializer);

    // Both the loop exit and the continue target (the increment) are unknown
    // while the body lowers, so both are symbolic labels resolved at function
    // close - same scheme as emit_linear_iter_loop/emit_while_stmt_linear.
    const uint32_t exit_label_id = generate_label();
    const uint32_t incr_label_id = generate_label();
    loop_stack_.back().end_label = exit_label_id;
    loop_stack_.back().continue_label = incr_label_id;
    loop_stack_.back().symbolic_labels = true;

    Imm cond_label = (Imm)current_function_->instructions.size();
    place_label(cond_label);
    set_loop_labels(static_cast<uint32_t>(cond_label), exit_label_id, incr_label_id);

    Reg cond_reg = 0;
    size_t jump_to_patch = 0;
    bool has_cond = false;

    if (stmt.condition) {
        cond_reg = emit_expr(*stmt.condition);
        jump_to_patch = current_function_->instructions.size();
        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, Type::Void, 0, cond_reg, 0, 0));
        has_cond = true;
    }

    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        auto& p = range_bound_proofs_.back();
        p.function = current_function_.get();
        p.loop_var_reg = resolve_variable(p.loop_var);
        p.list_reg = resolve_variable(p.list_var);
        p.body_start = current_function_->instructions.size();
    }
    if (stmt.body) emit_stmt(*stmt.body);
    if (counting_proof_ok && !range_bound_proofs_.empty()) {
        range_bound_proofs_.back().body_end = current_function_->instructions.size();
    }

    place_label(incr_label_id);
    if (stmt.increment) emit_expr(*stmt.increment);

    emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, cond_label));

    Imm end_pc = (Imm)current_function_->instructions.size();
    if (has_cond) {
        current_function_->instructions[jump_to_patch].imm = end_pc;
    }
    place_label(exit_label_id);
    if (counting_proof_ok && !range_bound_proofs_.empty()) range_bound_proofs_.pop_back();
    exit_loop();
    exit_scope();
}


void Generator::emit_return_stmt(LM::Frontend::AST::ReturnStatement& stmt) {
    // A `return` is always a function return - including inside a `? else`
    // fallback block, where it is the documented way to bail out early
    // (e.g. `r? else { return err(...); }`). Storing the value into the
    // else-block result register instead would silently continue execution
    // with the fallback value bound to the unwrapped variable.
    {
        // Normal return statement
        if (stmt.value) {
            Reg value = emit_expr(*stmt.value);
            emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, value, 0, 0));
            LIR_Inst ret_inst(LIR_Op::Return);
            ret_inst.a = value;
            emit_instruction(ret_inst);
        } else {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, UINT32_MAX, 0));
        }
        m_is_terminated = true;
    }
}


void Generator::emit_func_stmt(LM::Frontend::AST::FunctionDeclaration& stmt) {
   // std::cout << "[DEBUG] LIR Generator: Processing function declaration '" << stmt.name << "'" << std::endl;
    
    // Collect parameter registers
    std::vector<Reg> param_regs;
    for (size_t i = 0; i < stmt.params.size(); ++i) {
        param_regs.push_back(static_cast<Reg>(i));
    }
    
    // Determine return register (if function has return type)
    Reg return_reg = 0;
    if (stmt.returnType.has_value()) {
        return_reg = static_cast<Reg>(stmt.params.size()); // Return register comes after parameters
    }
    
    // Emit function definition using new format: fn r2, add(r0, r1) {
    emit_instruction(LIR_Inst(LIR_Op::FuncDef, stmt.name, param_regs, return_reg));
    
    // Generate function body (this will be handled by the separate function generation pass)
}


void Generator::emit_import_stmt(LM::Frontend::AST::ImportStatement& stmt) {
    // Smart import resolution - just update alias map, no LIR emission
    std::string alias = stmt.alias.value_or(stmt.modulePath);
    import_aliases_[alias] = stmt.modulePath;
    
    // Ensure the imported module is initialized by calling its __init__ function
    // This is needed because module globals are stored in the VM's globals_ map
    // and need to be initialized before they can be accessed
    std::string init_func_name = stmt.modulePath + ".__init__";
    if (current_function_ && (LIRFunctionManager::getInstance().hasFunction(init_func_name) || function_table_.count(init_func_name))) {
        std::vector<Reg> empty_args;
        Reg dummy_res = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::Call, dummy_res, init_func_name, empty_args));
    }
    
   // std::cout << "[DEBUG] Import registered: " << alias << " -> " << stmt.modulePath << std::endl;
}


void Generator::emit_contract_stmt(LM::Frontend::AST::ContractStatement& stmt) {
    if (!stmt.condition) return;
    if (stmt.verification_state == LM::Frontend::AST::ContractVerificationState::StaticallyProven) {
        // Statically proven contract — elide runtime check instruction entirely
        return;
    }
    long long val_int = 0;
    double val_double = 0.0;
    bool is_int = false;
    if (LM::Frontend::evaluate_const_expr(stmt.condition, val_int, val_double, is_int)) {
        bool cond_true = is_int ? (val_int != 0) : (val_double != 0.0);
        if (cond_true) {
            // Statically verified contract — no runtime check needed!
            return;
        }
    }
    Reg cond_reg = emit_expr(*stmt.condition);
    Reg msg_reg = stmt.message ? emit_expr(*stmt.message) : 0;

    LIR_Inst inst(LIR_Op::CallBuiltin, Type::Void, UINT32_MAX, 0, 0);
    inst.func_name = "assert";
    inst.call_args.push_back(cond_reg);
    if (msg_reg != 0) {
        inst.call_args.push_back(msg_reg);
    }
    emit_instruction(inst);
}


void Generator::emit_staged_stmt(LM::Frontend::AST::StagedStatement& stmt) {
    if (stmt.declaration) {
        emit_stmt(*stmt.declaration);
    } else if (stmt.block) {
        emit_stmt(*stmt.block);
    } else if (stmt.expression) {
        emit_expr(*stmt.expression);
    }
}

void Generator::emit_staged_block(LM::Frontend::AST::StagedBlockStatement& stmt) {
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
}


void Generator::emit_iter_stmt(LM::Frontend::AST::IterStatement& stmt) {
    // Frame methods (and other linear-mode bodies) lower with building_cfg off;
    // create_basic_block refuses there and used to return nullptr, which the
    // CFG-only iter paths dereferenced as header_block->id (0xC0000005). Route
    // those bodies to the label-based lowering instead.
    if (!cfg_context_.building_cfg) {
        emit_iter_stmt_linear(stmt);
        return;
    }

    auto range_expr = dynamic_cast<LM::Frontend::AST::RangeExpr*>(stmt.iterable.get());
    auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(stmt.iterable.get());
    auto list_expr = dynamic_cast<LM::Frontend::AST::ListExpr*>(stmt.iterable.get());
    auto dict_expr = dynamic_cast<LM::Frontend::AST::DictExpr*>(stmt.iterable.get());
    auto tuple_expr = dynamic_cast<LM::Frontend::AST::TupleExpr*>(stmt.iterable.get());
    
    if (range_expr) {
        // Handle range iteration (existing logic)
        if (stmt.loopVars.size() != 1) {
            report_error("iter statement currently supports only one loop variable");
            return;
        }
        const std::string& loop_var_name = stmt.loopVars[0];

        LIR_BasicBlock* header_block = create_basic_block("iter_header");
        LIR_BasicBlock* body_block = create_basic_block("iter_body");
        LIR_BasicBlock* increment_block = create_basic_block("iter_increment");
        LIR_BasicBlock* exit_block = create_basic_block("iter_exit");

        enter_scope();
        enter_loop();
        set_loop_labels(header_block->id, exit_block->id, increment_block->id);

        Reg loop_var_reg = allocate_register();
        bind_variable(loop_var_name, loop_var_reg);

        // Same canonical `iter (i in 0..xs.len())` bound proof as the linear
        // path: the header block re-evaluates xs.len() every iteration.
        std::string bound_list;
        // `..` is always exclusive in Lymar (the parser sets `inclusive`
        // unconditionally); the header's CmpLT against a fresh xs.len()
        // provides the upper bound.
        bool range_bound_ok = !range_expr->step &&
                              range_expr->start && is_zero_int_literal(*range_expr->start);
        if (range_bound_ok) {
            bound_list = range_end_list_len(range_expr->end.get());
            range_bound_ok = !bound_list.empty();
        }
        if (range_bound_ok) {
            RangeBoundProof proof;
            proof.function = current_function_.get();
            proof.loop_var = loop_var_name;
            proof.list_var = bound_list;
            range_bound_proofs_.push_back(proof);
        }

        Reg start_reg = emit_expr(*range_expr->start);
        emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, start_reg, 0));
        set_register_type(loop_var_reg, get_register_type(start_reg));

        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);

        set_current_block(header_block);
        Reg end_reg = emit_expr(*range_expr->end);
        Reg cmp_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, loop_var_reg, end_reg));
        set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
        add_block_edge(header_block, body_block);
        add_block_edge(header_block, exit_block);

        set_current_block(body_block);
        emit_iter_binding_event(stmt);
        if (!range_bound_proofs_.empty()) {
            auto& p = range_bound_proofs_.back();
            p.function = current_function_.get();
            p.loop_var_reg = resolve_variable(p.loop_var);
            p.list_reg = resolve_variable(p.list_var);
            p.body_start = current_function_->instructions.size();
        }
        if (stmt.body) {
            emit_stmt(*stmt.body);
        }
        if (!range_bound_proofs_.empty()) {
            range_bound_proofs_.back().body_end = current_function_->instructions.size();
        }
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);

        set_current_block(increment_block);
        Reg step_reg;
        if (range_expr->step) {
            step_reg = emit_expr(*range_expr->step);
        } else {
            step_reg = allocate_register();
            auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
            Backend::Value one_val = make_i64(1);
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, step_reg, one_val));
            set_register_type(step_reg, int_type);
        }
        Reg new_val_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::Add, new_val_reg, loop_var_reg, step_reg));
        emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, new_val_reg, 0));
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(increment_block, header_block);

        set_current_block(exit_block);
        exit_loop();
        exit_scope();
        if (range_bound_ok) range_bound_proofs_.pop_back();
        
    } else if (list_expr) {
        emit_list_iter_stmt(stmt, *list_expr);
        
    } else if (dict_expr) {
        emit_dict_iter_stmt(stmt, *dict_expr);
        
    } else if (tuple_expr) {
        emit_tuple_iter_stmt(stmt, *tuple_expr);
        
    } else if (var_expr) {
        // Handle variable-based iteration (could be list, dict, tuple, or channel)
        // Note: We allow multiple loop variables for dictionary iteration

        // Get the variable and check its type
        Reg iterable_reg = resolve_variable(var_expr->name);
        if (iterable_reg == UINT32_MAX) {
            report_error("Undefined variable: " + var_expr->name);
            return;
        }

        // Get the type of the iterable variable. An erased `any` register
        // type yields to the checker's concrete inferred type so iteration
        // dispatches on the real container kind.
        TypePtr iterable_type = get_register_type(iterable_reg);
        if (!iterable_type) {
            iterable_type = get_register_language_type(iterable_reg);
        }
        if ((!iterable_type || iterable_type->tag == TypeTag::Any) && var_expr->inferred_type &&
            var_expr->inferred_type->tag != TypeTag::Any) {
            iterable_type = var_expr->inferred_type;
        }
        if (!iterable_type) {
            report_error("Cannot determine type of variable: " + var_expr->name);
            return;
        }

        emit_iter_over_value(stmt, iterable_reg, iterable_type);

    } else {
        // Any other iterable expression - member access (self.items), a call
        // returning a container, an index - previously fell into the refusal
        // below and aborted LIR generation. Evaluate it once, then dispatch on
        // the resulting type exactly like the variable form.
        Reg iterable_reg = emit_expr(*stmt.iterable);
        TypePtr iterable_type = get_register_type(iterable_reg);
        if (!iterable_type) {
            iterable_type = get_register_language_type(iterable_reg);
        }
        if (!iterable_type) {
            iterable_type = stmt.iterable->inferred_type;
        }
        if (!iterable_type) {
            report_error("Cannot determine type of iter expression");
            return;
        }
        emit_iter_over_value(stmt, iterable_reg, iterable_type);
    }
}


void Generator::emit_iter_over_value(LM::Frontend::AST::IterStatement& stmt, Reg iterable_reg, TypePtr iterable_type) {
    // Dispatch on the iterable's type: list, string, dict, tuple, else channel.
    if (iterable_type->tag == TypeTag::List) {
            emit_list_var_iter_stmt(stmt, iterable_reg);
            
        } else if (iterable_type->tag == TypeTag::String) {
            emit_string_var_iter_stmt(stmt, iterable_reg);
            
        } else if (iterable_type->tag == TypeTag::Dict) {
            emit_dict_var_iter_stmt(stmt, iterable_reg);
            
        } else if (iterable_type->tag == TypeTag::Tuple) {
            // Get tuple size from type system
            auto* tuple_type_ptr = std::get_if<TupleType>(&iterable_type->extra);
            if (tuple_type_ptr) {
                int64_t tuple_len = static_cast<int64_t>(tuple_type_ptr->elementTypes.size());
                emit_tuple_var_iter_stmt(stmt, iterable_reg, tuple_len);
            } else {
                emit_tuple_var_iter_stmt(stmt, iterable_reg, 0);
            }
            
        } else {
            // Handle channel iteration - requires exactly one loop variable
            if (stmt.loopVars.size() != 1) {
                report_error("channel iteration requires exactly one loop variable");
                return;
            }
            const std::string& loop_var_name = stmt.loopVars[0];
            
            // Handle channel iteration (existing logic)
            LIR_BasicBlock* header_block = create_basic_block("channel_iter_header");
            LIR_BasicBlock* body_block = create_basic_block("channel_iter_body");
            LIR_BasicBlock* exit_block = create_basic_block("channel_iter_exit");

            enter_scope();
            enter_loop();
            set_loop_labels(header_block->id, exit_block->id, header_block->id);

            // Bind loop variable
            Reg loop_var_reg = allocate_register();
            bind_variable(loop_var_name, loop_var_reg);

            // Jump to header
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
            add_block_edge(get_current_block(), header_block);

            set_current_block(header_block);
            // Channel iteration is a blocking drain; close() supplies EOF.
            Reg poll_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::ChannelRecv, poll_reg, iterable_reg, 0));
            set_register_type(poll_reg, std::make_shared<::Type>(::TypeTag::Any));
            
            // Create nil constant for comparison
            Reg nil_reg = allocate_register();
            auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
            Backend::Value nil_val = VAL_NIL;
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, nil_reg, nil_val));
            set_register_type(nil_reg, nil_type);
            
            // Compare poll result with nil
            Reg is_nil_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::CmpEQ, is_nil_reg, poll_reg, nil_reg));
            set_register_type(is_nil_reg, std::make_shared<::Type>(::TypeTag::Bool));
            
            // Jump to exit when the channel is closed and drained.
            emit_instruction(LIR_Inst(LIR_Op::JumpIf, 0, is_nil_reg, 0, exit_block->id));
            add_block_edge(header_block, body_block);
            add_block_edge(header_block, exit_block);

            set_current_block(body_block);
            // Use the polled value
            emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, poll_reg, 0));
            set_register_type(loop_var_reg, std::make_shared<::Type>(::TypeTag::Any));
            
            // Execute loop body
            emit_iter_binding_event(stmt);
            if (stmt.body) {
                emit_stmt(*stmt.body);
            }
            
            // Jump back to header
            if (get_current_block() && !get_current_block()->has_terminator()) {
                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
                add_block_edge(get_current_block(), header_block);
            }

            set_current_block(exit_block);
            exit_loop();
            exit_scope();
        }
        
}


void Generator::emit_dict_iter_stmt(LM::Frontend::AST::IterStatement& stmt, LM::Frontend::AST::DictExpr& dict_expr) {
    // Handle dict iteration (simplified - iterate over keys)
    if (stmt.loopVars.size() != 1) {
        report_error("dict iteration currently supports only one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    LIR_BasicBlock* header_block = create_basic_block("dict_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("dict_iter_body");
    LIR_BasicBlock* increment_block = create_basic_block("dict_iter_increment");
    LIR_BasicBlock* exit_block = create_basic_block("dict_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, increment_block->id);

    // Create the dict
    Reg dict_reg = emit_dict_expr(dict_expr);
    
    // Bind loop variable
    Reg loop_var_reg = allocate_register();
    bind_variable(loop_var_name, loop_var_reg);

    // Initialize index to 0
    Reg index_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
    set_register_type(index_reg, int_type);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    set_current_block(header_block);
    
    // Get dict size using entry count from AST
    Reg size_reg = allocate_register();
    auto size_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value size_val = make_i64(dict_expr.entries.size());
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, size_reg, size_val));
    set_register_type(size_reg, size_type);
    
    // Compare index with size
    Reg cmp_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, size_reg));
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    
    // Jump to exit if index >= size
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    set_current_block(body_block);
    
    // For a more realistic implementation, we need to extract keys from the dict at runtime
    // For now, we'll use a simplified approach that creates keys based on the index
    // In a full implementation, this would involve proper dict key extraction methods
    
    // Extract key from dict at current index
    Reg key_reg = allocate_register();
    auto key_type = std::make_shared<::Type>(::TypeTag::String);
    LIR_Inst call_inst(LIR_Op::DictItems, Type::Ptr, key_reg, 0, 0);
    call_inst.call_args = {dict_reg, index_reg};
    emit_instruction(call_inst);
    set_register_type(key_reg, key_type);
    
    // Move key to loop variable
    emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, key_reg, 0));
    set_register_type(loop_var_reg, key_type);
    
    // Execute loop body
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Fall through to the increment block; `continue` jumps here directly.
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }

    // Increment index
    set_current_block(increment_block);
    Reg one_reg = allocate_register();
    Backend::Value one_val = make_i64(1);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, one_val));
    set_register_type(one_reg, int_type);
    
    Reg new_index_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::Add, new_index_reg, index_reg, one_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, new_index_reg, 0));
    
    // Jump back to header
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}


void Generator::emit_list_iter_stmt(LM::Frontend::AST::IterStatement& stmt, LM::Frontend::AST::ListExpr& list_expr) {
    // Handle list iteration
    if (stmt.loopVars.size() != 1) {
        report_error("list iteration currently supports only one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    LIR_BasicBlock* header_block = create_basic_block("list_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("list_iter_body");
    LIR_BasicBlock* increment_block = create_basic_block("list_iter_increment");
    LIR_BasicBlock* exit_block = create_basic_block("list_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, increment_block->id);

    // Create the list
    Reg list_reg = emit_list_expr(list_expr);
    
    // Bind loop variable
    Reg loop_var_reg = allocate_register();
    bind_variable(loop_var_name, loop_var_reg);

    // Initialize index to 0
    Reg index_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
    set_register_type(index_reg, int_type);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    set_current_block(header_block);
    
    // Get list length using element count from AST
    Reg len_reg = allocate_register();
    auto len_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value len_val = make_i64(list_expr.elements.size());
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, len_val));
    set_register_type(len_reg, len_type);
    
    // Compare index with length
    Reg cmp_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    
    // Jump to exit if index >= length
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    set_current_block(body_block);
    
    // Get element at current index
    Reg elem_reg = allocate_register();
    TypePtr list_type = get_register_type(list_reg);
    if (!list_type) list_type = get_register_language_type(list_reg);
    TypePtr elem_type = (list_type && list_type->tag == TypeTag::List)
        ? (std::get_if<ListType>(&list_type->extra) ? std::get_if<ListType>(&list_type->extra)->elementType : nullptr)
        : nullptr;
    TypePtr raw_elem = raw_int_iter_type(list_type, 0);
    Type elem_abi = raw_elem ? Type::I64 : (elem_type && elem_type->tag == TypeTag::String ? Type::Ptr : (elem_type ? language_type_to_abi_type(elem_type) : Type::Ptr));
    // imm & 0x1 = bound-proven: index runs 0..len-1 against a fresh literal
    // list, so the element fetch cannot go out of bounds.
    emit_instruction(LIR_Inst(LIR_Op::ListIndex, elem_abi, elem_reg, list_reg, index_reg, 1));
    set_register_type(elem_reg, elem_type ? elem_type : (raw_elem ? raw_elem : std::make_shared<::Type>(::TypeTag::Any)));
    if (elem_type) set_register_language_type(elem_reg, elem_type);
    
    // Move element to loop variable
    emit_instruction(LIR_Inst(LIR_Op::Mov, elem_abi, loop_var_reg, elem_reg));
    set_register_type(loop_var_reg, elem_type ? elem_type : (raw_elem ? raw_elem : std::make_shared<::Type>(::TypeTag::Any)));
    if (elem_type) set_register_language_type(loop_var_reg, elem_type);
    
    // Execute loop body
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Fall through to the increment block; `continue` jumps here directly.
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }

    // Increment index
    set_current_block(increment_block);
    Reg one_reg = allocate_register();
    Backend::Value one_val = make_i64(1);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, one_val));
    set_register_type(one_reg, int_type);
    
    Reg new_index_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::Add, new_index_reg, index_reg, one_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, new_index_reg, 0));
    
    // Jump back to header
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}


void Generator::emit_tuple_iter_stmt(LM::Frontend::AST::IterStatement& stmt, LM::Frontend::AST::TupleExpr& tuple_expr) {
    // Handle tuple iteration (similar to list)
    if (stmt.loopVars.size() != 1) {
        report_error("tuple iteration currently supports only one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    LIR_BasicBlock* header_block = create_basic_block("tuple_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("tuple_iter_body");
    LIR_BasicBlock* increment_block = create_basic_block("tuple_iter_increment");
    LIR_BasicBlock* exit_block = create_basic_block("tuple_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, increment_block->id);

    // Create the tuple
    Reg tuple_reg = emit_tuple_expr(tuple_expr);
    
    // Bind loop variable
    Reg loop_var_reg = allocate_register();
    bind_variable(loop_var_name, loop_var_reg);

    // Initialize index to 0
    Reg index_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
    set_register_type(index_reg, int_type);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    set_current_block(header_block);
    
    // Get tuple size from type system instead of parameter
    Reg len_reg = allocate_register();
    auto len_type = std::make_shared<::Type>(::TypeTag::Int64);
    
    // Extract tuple size from register type
    int64_t tuple_len = tuple_expr.elements.size(); // Default fallback
    
    Backend::Value len_val = make_i64(tuple_len);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, len_val));
    set_register_type(len_reg, len_type);
    
    // Compare index with length
    Reg cmp_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    
    // Jump to exit if index >= length
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    set_current_block(body_block);
    
    // Get element at current index (tuples use list_index internally)
    Reg elem_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem_reg, tuple_reg, index_reg));
    set_register_type(elem_reg, std::make_shared<::Type>(::TypeTag::Any));
    
    // Move element to loop variable
    emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem_reg, 0));
    set_register_type(loop_var_reg, std::make_shared<::Type>(::TypeTag::Any));
    
    // Execute loop body
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Fall through to the increment block; `continue` jumps here directly.
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }

    // Increment index
    set_current_block(increment_block);
    Reg one_reg = allocate_register();
    Backend::Value one_val = make_i64(1);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, one_val));
    set_register_type(one_reg, int_type);
    
    Reg new_index_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::Add, new_index_reg, index_reg, one_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, new_index_reg, 0));
    
    // Jump back to header
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}


void Generator::emit_dict_var_iter_stmt(LM::Frontend::AST::IterStatement& stmt, Reg dict_reg) {
    // Convert dict to list of (key, value) tuples using DictItems operation.
    // The runtime does the heavy lifting (walking the hash table).
    LIR::Reg items_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::DictItems, Type::Ptr, items_reg, dict_reg));

    if (stmt.loopVars.size() == 2) {
        // Destructuring form: iter (k, v in dict) { ... }
        // Iterate the items list and unpack each tuple into k and v.
        const std::string& key_var = stmt.loopVars[0];
        const std::string& val_var = stmt.loopVars[1];

        LIR_BasicBlock* header_block = create_basic_block("dict_var_iter_header");
        LIR_BasicBlock* body_block = create_basic_block("dict_var_iter_body");
        LIR_BasicBlock* increment_block = create_basic_block("dict_var_iter_increment");
        LIR_BasicBlock* exit_block = create_basic_block("dict_var_iter_exit");

        enter_scope();
        enter_loop();
        set_loop_labels(header_block->id, exit_block->id, increment_block->id);

        Reg key_reg = allocate_register();
        Reg val_reg = allocate_register();
        bind_variable(key_var, key_reg);
        bind_variable(val_var, val_reg);

        // index = 0
        Reg index_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(0)));
        set_register_type(index_reg, int_type);

        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);

        set_current_block(header_block);
        Reg len_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, items_reg));
        set_register_type(len_reg, int_type);

        Reg cmp_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
        set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));

        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
        add_block_edge(header_block, body_block);
        add_block_edge(header_block, exit_block);

        set_current_block(body_block);
        // Raw-integer dict parts keep their concrete type through the unpack
        // (see raw_int_iter_type): `any`/Ptr would misread small ints in AOT.
        // Managed parts take the dict's declared key/value types so nested
        // iteration and member access see the real element type instead of
        // `any` (which would misdispatch to the channel path and crash).
        TypePtr dict_lang_type = get_register_type(dict_reg);
        if (!dict_lang_type || dict_lang_type->tag == TypeTag::Any) dict_lang_type = get_register_language_type(dict_reg);
        if (!dict_lang_type || dict_lang_type->tag == TypeTag::Any) dict_lang_type = stmt.iterable ? stmt.iterable->inferred_type : nullptr;
        TypePtr key_type, val_type;
        if (dict_lang_type && dict_lang_type->tag == TypeTag::Dict) {
            if (auto* dt = std::get_if<DictType>(&dict_lang_type->extra)) {
                key_type = dt->keyType;
                val_type = dt->valueType;
            }
        }
        TypePtr raw_key = raw_int_iter_type(dict_lang_type, 1);
        TypePtr raw_val = raw_int_iter_type(dict_lang_type, 2);
        // Get the (k, v) tuple at index
        Reg tuple_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, tuple_reg, items_reg, index_reg));
        set_register_type(tuple_reg, std::make_shared<::Type>(::TypeTag::Any));

        // Unpack: tuple[0] = key, tuple[1] = value
        Reg idx0 = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx0, make_i64(0)));
        set_register_type(idx0, int_type);
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, raw_key ? Type::I64 : Type::Ptr, key_reg, tuple_reg, idx0));
        set_register_type(key_reg, raw_key ? raw_key : (key_type ? key_type : std::make_shared<::Type>(::TypeTag::Any)));

        Reg idx1 = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx1, make_i64(1)));
        set_register_type(idx1, int_type);
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, raw_val ? Type::I64 : Type::Ptr, val_reg, tuple_reg, idx1));
        set_register_type(val_reg, raw_val ? raw_val : (val_type ? val_type : std::make_shared<::Type>(::TypeTag::Any)));

        // Body
        emit_iter_binding_event(stmt);
        if (stmt.body) {
            emit_stmt(*stmt.body);
        }

        // Fall through to the increment block; `continue` jumps here directly.
        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
            add_block_edge(get_current_block(), increment_block);
        }

        // index++
        set_current_block(increment_block);
        Reg one_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
        set_register_type(one_reg, int_type);
        Reg next_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::Add, Type::I64, next_reg, index_reg, one_reg));
        set_register_type(next_reg, int_type);
        emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next_reg, 0));

        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
            add_block_edge(get_current_block(), header_block);
        }

        set_current_block(exit_block);
        exit_loop();
        exit_scope();
    } else if (stmt.loopVars.size() == 1) {
        // Single loop variable: bind the KEY, matching what the type checker
        // declares for this form (element_type = key_type). The previous path
        // ran emit_list_var_iter_stmt over the items list, which handed the
        // whole (key, value) tuple to the body.
        const std::string& key_var = stmt.loopVars[0];

        LIR_BasicBlock* header_block = create_basic_block("dict_key_iter_header");
        LIR_BasicBlock* body_block = create_basic_block("dict_key_iter_body");
        LIR_BasicBlock* increment_block = create_basic_block("dict_key_iter_increment");
        LIR_BasicBlock* exit_block = create_basic_block("dict_key_iter_exit");

        enter_scope();
        enter_loop();
        set_loop_labels(header_block->id, exit_block->id, increment_block->id);

        Reg key_reg = allocate_register();
        bind_variable(key_var, key_reg);

        // index = 0
        Reg index_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(0)));
        set_register_type(index_reg, int_type);

        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);

        set_current_block(header_block);
        Reg len_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, items_reg));
        set_register_type(len_reg, int_type);

        Reg cmp_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
        set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));

        emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
        add_block_edge(header_block, body_block);
        add_block_edge(header_block, exit_block);

        set_current_block(body_block);
        // Get the (k, v) tuple at index and unpack only the key.
        TypePtr dict_lang_type = get_register_type(dict_reg);
        if (!dict_lang_type || dict_lang_type->tag == TypeTag::Any) dict_lang_type = get_register_language_type(dict_reg);
        if (!dict_lang_type || dict_lang_type->tag == TypeTag::Any) dict_lang_type = stmt.iterable ? stmt.iterable->inferred_type : nullptr;
        TypePtr key_type;
        if (dict_lang_type && dict_lang_type->tag == TypeTag::Dict) {
            if (auto* dt = std::get_if<DictType>(&dict_lang_type->extra)) key_type = dt->keyType;
        }
        TypePtr raw_key = raw_int_iter_type(dict_lang_type, 1);
        Reg tuple_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, tuple_reg, items_reg, index_reg));
        set_register_type(tuple_reg, std::make_shared<::Type>(::TypeTag::Any));

        Reg idx0 = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx0, make_i64(0)));
        set_register_type(idx0, int_type);
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, raw_key ? Type::I64 : Type::Ptr, key_reg, tuple_reg, idx0));
        set_register_type(key_reg, raw_key ? raw_key : (key_type ? key_type : std::make_shared<::Type>(::TypeTag::Any)));

        // Body
        emit_iter_binding_event(stmt);
        if (stmt.body) {
            emit_stmt(*stmt.body);
        }

        // Fall through to the increment block; `continue` jumps here directly.
        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
            add_block_edge(get_current_block(), increment_block);
        }

        // index++
        set_current_block(increment_block);
        Reg one_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
        set_register_type(one_reg, int_type);
        Reg next_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::Add, Type::I64, next_reg, index_reg, one_reg));
        set_register_type(next_reg, int_type);
        emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next_reg, 0));

        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
            add_block_edge(get_current_block(), header_block);
        }

        set_current_block(exit_block);
        exit_loop();
        exit_scope();
    } else {
        report_error("dict iteration supports one or two loop variables");
    }
}


void Generator::emit_list_var_iter_stmt(LM::Frontend::AST::IterStatement& stmt, Reg list_reg) {
    // Handle list iteration for variables
    if (stmt.loopVars.size() != 1) {
        report_error("list iteration currently supports only one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    // Check if this is actually a tuple
    TypePtr iterable_type = get_register_type(list_reg);
    if (!iterable_type) iterable_type = get_register_language_type(list_reg);
    if (!iterable_type && stmt.iterable) iterable_type = stmt.iterable->inferred_type;
    bool is_tuple = iterable_type && iterable_type->tag == TypeTag::Tuple;

    LIR_BasicBlock* header_block = create_basic_block("list_var_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("list_var_iter_body");
    LIR_BasicBlock* increment_block = create_basic_block("list_var_iter_increment");
    LIR_BasicBlock* exit_block = create_basic_block("list_var_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, increment_block->id);

    // Bind loop variable
    Reg loop_var_reg = allocate_register();
    bind_variable(loop_var_name, loop_var_reg);

    // Initialize index to 0
    Reg index_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
    set_register_type(index_reg, int_type);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    set_current_block(header_block);
    
    // Get the actual list length using ListLen operation
    Reg len_reg = allocate_register();
    auto len_type = std::make_shared<::Type>(::TypeTag::Int64);
    emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, list_reg));
    set_register_type(len_reg, len_type);
    
    // Compare index with length
    Reg cmp_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    
    // Jump to exit if index >= length
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    set_current_block(body_block);
    
    // Get element at current index
    Reg elem_reg = allocate_register();
    TypePtr elem_type = (iterable_type && iterable_type->tag == TypeTag::List)
        ? (std::get_if<ListType>(&iterable_type->extra) ? std::get_if<ListType>(&iterable_type->extra)->elementType : nullptr)
        : nullptr;
    TypePtr raw_elem = is_tuple ? nullptr : raw_int_iter_type(iterable_type, 0);
    Type elem_abi = raw_elem ? Type::I64 : (elem_type && elem_type->tag == TypeTag::String ? Type::Ptr : (elem_type ? language_type_to_abi_type(elem_type) : Type::Ptr));
    if (is_tuple) {
        emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem_reg, list_reg, index_reg));
    } else {
        // imm & 0x1 = bound-proven: the header re-reads ListLen and compares
        // index < len immediately before this fetch, so bounds always hold.
        emit_instruction(LIR_Inst(LIR_Op::ListIndex, elem_abi, elem_reg, list_reg, index_reg, 1));
    }
    set_register_type(elem_reg, elem_type ? elem_type : (raw_elem ? raw_elem : std::make_shared<::Type>(::TypeTag::Any)));
    if (elem_type) set_register_language_type(elem_reg, elem_type);
    
    // Move element to loop variable
    emit_instruction(LIR_Inst(LIR_Op::Mov, elem_abi, loop_var_reg, elem_reg));
    set_register_type(loop_var_reg, elem_type ? elem_type : (raw_elem ? raw_elem : std::make_shared<::Type>(::TypeTag::Any)));
    if (elem_type) set_register_language_type(loop_var_reg, elem_type);
    
    // Execute loop body
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Fall through to the increment block; `continue` jumps here directly.
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }

    // Increment index
    set_current_block(increment_block);
    Reg one_reg = allocate_register();
    Backend::Value one_val = make_i64(1);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, one_val));
    set_register_type(one_reg, int_type);
    
    Reg new_index_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::Add, new_index_reg, index_reg, one_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, new_index_reg, 0));
    
    // Jump back to header
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}

void Generator::emit_string_var_iter_stmt(LM::Frontend::AST::IterStatement& stmt, Reg str_reg) {
    if (stmt.loopVars.size() != 1) {
        report_error("string iteration supports exactly one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    Reg offset_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, offset_reg, zero_val));
    set_register_type(offset_reg, int_type);

    Reg len_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CallBuiltin, len_reg, "_builtin_string_byte_len", {str_reg}));
    set_register_type(len_reg, int_type);

    LIR_BasicBlock* header_block = create_basic_block("string_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("string_iter_body");
    LIR_BasicBlock* exit_block = create_basic_block("string_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, header_block->id);

    Reg loop_var_reg = allocate_register();
    set_register_type(loop_var_reg, int_type);
    bind_variable(loop_var_name, loop_var_reg);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    // Header block: check offset < len
    set_current_block(header_block);
    Reg cmp_reg = allocate_register();
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, offset_reg, len_reg));

    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    // Body block: decode next codepoint
    set_current_block(body_block);
    Reg res_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CallBuiltin, res_reg, "_builtin_string_decode_next", {str_reg, offset_reg}));
    
    // cp = res >> 8
    Reg shift_const = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, shift_const, make_i64(8)));
    emit_instruction(LIR_Inst(LIR_Op::Shr, loop_var_reg, res_reg, shift_const));

    // consumed = res & 0xFF
    Reg consumed_reg = allocate_register();
    Reg mask_const = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, mask_const, make_i64(0xFF)));
    emit_instruction(LIR_Inst(LIR_Op::And, consumed_reg, res_reg, mask_const));

    // offset = offset + consumed
    Reg next_offset = allocate_register();
    set_register_type(next_offset, int_type);
    emit_instruction(LIR_Inst(LIR_Op::Add, next_offset, offset_reg, consumed_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, offset_reg, next_offset, 0));

    // Execute loop body statements
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }

    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    // Exit block
    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}


void Generator::emit_tuple_var_iter_stmt(LM::Frontend::AST::IterStatement& stmt, Reg tuple_reg, int64_t tuple_len) {
    // Handle tuple iteration for variables (similar to list)
    if (stmt.loopVars.size() != 1) {
        report_error("tuple iteration currently supports only one loop variable");
        return;
    }
    const std::string& loop_var_name = stmt.loopVars[0];

    LIR_BasicBlock* header_block = create_basic_block("tuple_var_iter_header");
    LIR_BasicBlock* body_block = create_basic_block("tuple_var_iter_body");
    LIR_BasicBlock* increment_block = create_basic_block("tuple_var_iter_increment");
    LIR_BasicBlock* exit_block = create_basic_block("tuple_var_iter_exit");

    enter_scope();
    enter_loop();
    set_loop_labels(header_block->id, exit_block->id, increment_block->id);

    // Bind loop variable
    Reg loop_var_reg = allocate_register();
    bind_variable(loop_var_name, loop_var_reg);

    // Initialize index to 0
    Reg index_reg = allocate_register();
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    Backend::Value zero_val = make_i64(0);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, zero_val));
    set_register_type(index_reg, int_type);

    // Jump to header
    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
    add_block_edge(get_current_block(), header_block);

    set_current_block(header_block);
    
    Reg len_reg = allocate_register();
    auto len_type = std::make_shared<::Type>(::TypeTag::Int64);
    if (tuple_len > 0) {
        Backend::Value len_val = make_i64(tuple_len);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, len_val));
    } else {
        // If tuple_len is 0, we can use TupleLen op if available, or assume it is known at runtime
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, make_i64(0)));
    }
    set_register_type(len_reg, len_type);
    
    // Compare index with length
    Reg cmp_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp_reg, index_reg, len_reg));
    set_register_type(cmp_reg, std::make_shared<::Type>(::TypeTag::Bool));
    
    // Jump to exit if index >= length
    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, cmp_reg, 0, exit_block->id));
    add_block_edge(header_block, body_block);
    add_block_edge(header_block, exit_block);

    set_current_block(body_block);
    
    // Get element at current index (tuples use list_index internally)
    Reg elem_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem_reg, tuple_reg, index_reg));
    set_register_type(elem_reg, std::make_shared<::Type>(::TypeTag::Any));
    
    // Move element to loop variable
    emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem_reg, 0));
    set_register_type(loop_var_reg, std::make_shared<::Type>(::TypeTag::Any));
    
    // Execute loop body
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Fall through to the increment block; `continue` jumps here directly.
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, increment_block->id));
        add_block_edge(get_current_block(), increment_block);
    }

    // Increment index
    set_current_block(increment_block);
    Reg one_reg = allocate_register();
    Backend::Value one_val = make_i64(1);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, one_val));
    set_register_type(one_reg, int_type);
    
    Reg new_index_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::Add, new_index_reg, index_reg, one_reg));
    emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, new_index_reg, 0));
    
    // Jump back to header
    if (get_current_block() && !get_current_block()->has_terminator()) {
        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, header_block->id));
        add_block_edge(get_current_block(), header_block);
    }

    set_current_block(exit_block);
    exit_loop();
    exit_scope();
}


// Linear-mode iter driver. Frame methods lower with building_cfg off (see
// lower_frame_method), so control flow uses instruction-index labels patched
// in place, exactly like emit_while_stmt_linear/emit_for_stmt_linear.
// Shape:
//   prologue
//   header_pc: advance; cond -> <exit_jump> end_pc; body_pre; <body stmts>; jump header_pc
//   end_pc:
// `continue` targets header_pc, which is why the caller's step (advance) runs
// before the condition rather than at the tail of the body - a continue must
// never skip it. `break` cannot use a raw index: end_pc is unknown while the
// body lowers, and a trampoline slot before the header would be fallen
// through into. Instead the exit is a symbolic label (resolve_linear_labels
// patches it at function close) and header_pc carries a real Label
// instruction, which also stops remove_unreachable_code from eating the loop
// body after a break's unconditional Jump.
void Generator::emit_linear_iter_loop(LM::Frontend::AST::IterStatement& stmt,
                                      const std::function<void()>& prologue,
                                      const std::function<void()>& advance,
                                      const std::function<Reg()>& cond,
                                      const std::function<void()>& body_pre,
                                      LIR_Op exit_jump) {
    enter_scope();
    enter_loop();

    const uint32_t exit_label_id = generate_label();
    loop_stack_.back().end_label = exit_label_id;
    loop_stack_.back().symbolic_labels = true;

    prologue();

    Imm header_pc = static_cast<Imm>(current_function_->instructions.size());
    place_label(header_pc);
    set_loop_labels(static_cast<uint32_t>(header_pc), exit_label_id, static_cast<uint32_t>(header_pc));

    advance();

    Reg cond_reg = cond();
    size_t patch_pc = current_function_->instructions.size();
    emit_instruction(LIR_Inst(exit_jump, Type::Void, 0, cond_reg, 0, 0));  // placeholder target

    body_pre();
    emit_iter_binding_event(stmt);
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }

    emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, header_pc));

    Imm end_pc = static_cast<Imm>(current_function_->instructions.size());
    current_function_->instructions[patch_pc].imm = end_pc;

    // The loop exit is reachable even when the body ends in a return.
    m_is_terminated = false;

    // Materialise the break target here: place_label records the position and
    // emits the Label; resolve_linear_labels rewrites every break's Jump imm.
    place_label(exit_label_id);
    exit_loop();
    exit_scope();
}


void Generator::emit_iter_stmt_linear(LM::Frontend::AST::IterStatement& stmt) {
    auto range_expr = dynamic_cast<LM::Frontend::AST::RangeExpr*>(stmt.iterable.get());
    auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(stmt.iterable.get());
    auto list_expr = dynamic_cast<LM::Frontend::AST::ListExpr*>(stmt.iterable.get());
    auto dict_expr = dynamic_cast<LM::Frontend::AST::DictExpr*>(stmt.iterable.get());
    auto tuple_expr = dynamic_cast<LM::Frontend::AST::TupleExpr*>(stmt.iterable.get());

    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
    auto any_type = std::make_shared<::Type>(::TypeTag::Any);
    auto str_type = std::make_shared<::Type>(::TypeTag::String);

    if (range_expr) {
        if (stmt.loopVars.size() != 1) {
            report_error("iter statement currently supports only one loop variable");
            return;
        }
        Reg loop_var_reg = 0;
        Reg step_reg = 0;
        // Canonical `iter (i in 0..xs.len())`: start literal 0, exclusive end,
        // no step, end re-read as xs.len() every iteration. Combined with the
        // write scan in range_index_bound_proven this proves `xs[i]` fetches
        // in-bounds (builtin lists can only grow via append).
        std::string bound_list;
        // `..` is always exclusive in Lymar (the parser sets `inclusive`
        // unconditionally); the header's CmpLT against a fresh xs.len()
        // provides the upper bound.
        bool range_bound_ok = !range_expr->step &&
                              range_expr->start && is_zero_int_literal(*range_expr->start);
        if (range_bound_ok) {
            bound_list = range_end_list_len(range_expr->end.get());
            range_bound_ok = !bound_list.empty();
        }
        if (range_bound_ok) {
            RangeBoundProof proof;
            proof.function = current_function_.get();
            proof.loop_var = stmt.loopVars[0];
            proof.list_var = bound_list;
            range_bound_proofs_.push_back(proof);
        }
        emit_linear_iter_loop(
            stmt,
            [&]() {
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                Reg start_reg = emit_expr(*range_expr->start);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, start_reg, 0));
                set_register_type(loop_var_reg, get_register_type(start_reg));
                if (range_expr->step) {
                    step_reg = emit_expr(*range_expr->step);
                } else {
                    step_reg = allocate_register();
                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, step_reg, make_i64(1)));
                    set_register_type(step_reg, int_type);
                }
                // Pre-subtract one step: the header advances before the first test,
                // so the first iteration sees exactly `start`.
                Reg pre = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Sub, pre, loop_var_reg, step_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, pre, 0));
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, loop_var_reg, step_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, next, 0));
            },
            [&]() -> Reg {
                // The CFG header re-evaluates `end` per iteration; mirror that.
                Reg end_reg = emit_expr(*range_expr->end);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, loop_var_reg, end_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                // Snapshot the bindings the proof compares against: everything
                // emitted from here on runs between the header's xs.len() check
                // and any `xs[i]` fetch inside the body.
                if (!range_bound_proofs_.empty()) {
                    auto& p = range_bound_proofs_.back();
                    p.function = current_function_.get();
                    p.loop_var_reg = resolve_variable(p.loop_var);
                    p.list_reg = resolve_variable(p.list_var);
                    p.body_start = current_function_->instructions.size();
                }
            });
        if (range_bound_ok) range_bound_proofs_.pop_back();
        return;
    }

    if (list_expr) {
        if (stmt.loopVars.size() != 1) {
            report_error("list iteration currently supports only one loop variable");
            return;
        }
        Reg list_reg = 0, loop_var_reg = 0, index_reg = 0, one_reg = 0;
        int64_t len = static_cast<int64_t>(list_expr->elements.size());
        emit_linear_iter_loop(
            stmt,
            [&]() {
                list_reg = emit_list_expr(*list_expr);
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, make_i64(len)));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                Reg elem = allocate_register();
                TypePtr raw_elem = raw_int_iter_type(get_register_type(list_reg), 0);
                emit_instruction(LIR_Inst(LIR_Op::ListIndex, raw_elem ? Type::I64 : Type::Ptr, elem, list_reg, index_reg, 1));
                set_register_type(elem, raw_elem ? raw_elem : any_type);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem, 0));
                set_register_type(loop_var_reg, raw_elem ? raw_elem : any_type);
            });
        return;
    }

    if (dict_expr) {
        if (stmt.loopVars.size() != 1) {
            report_error("dict iteration currently supports only one loop variable");
            return;
        }
        Reg dict_reg = 0, loop_var_reg = 0, index_reg = 0, one_reg = 0;
        int64_t len = static_cast<int64_t>(dict_expr->entries.size());
        emit_linear_iter_loop(
            stmt,
            [&]() {
                dict_reg = emit_dict_expr(*dict_expr);
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, make_i64(len)));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                // Same simplified key-per-index form as emit_dict_iter_stmt.
                Reg key_reg = allocate_register();
                LIR_Inst items_inst(LIR_Op::DictItems, Type::Ptr, key_reg, 0, 0);
                items_inst.call_args = {dict_reg, index_reg};
                emit_instruction(items_inst);
                set_register_type(key_reg, str_type);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, key_reg, 0));
                set_register_type(loop_var_reg, str_type);
            });
        return;
    }

    if (tuple_expr) {
        if (stmt.loopVars.size() != 1) {
            report_error("tuple iteration currently supports only one loop variable");
            return;
        }
        Reg tuple_reg = 0, loop_var_reg = 0, index_reg = 0, one_reg = 0;
        int64_t len = static_cast<int64_t>(tuple_expr->elements.size());
        emit_linear_iter_loop(
            stmt,
            [&]() {
                tuple_reg = emit_tuple_expr(*tuple_expr);
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, make_i64(len)));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                Reg elem = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, tuple_reg, index_reg));
                set_register_type(elem, any_type);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem, 0));
                set_register_type(loop_var_reg, any_type);
            });
        return;
    }

    // Variable or general-expression iterable: resolve the register once, then
    // dispatch on its type like emit_iter_over_value does in CFG mode.
    Reg iterable_reg = UINT32_MAX;
    TypePtr iterable_type = nullptr;
    if (var_expr) {
        iterable_reg = resolve_variable(var_expr->name);
        if (iterable_reg == UINT32_MAX) {
            report_error("Undefined variable: " + var_expr->name);
            return;
        }
        iterable_type = get_register_type(iterable_reg);
        if (!iterable_type) {
            iterable_type = get_register_language_type(iterable_reg);
        }
        if (!iterable_type) {
            iterable_type = var_expr->inferred_type;
        }
    } else {
        iterable_reg = emit_expr(*stmt.iterable);
        iterable_type = get_register_type(iterable_reg);
        if (!iterable_type) {
            iterable_type = get_register_language_type(iterable_reg);
        }
        if (!iterable_type) {
            iterable_type = stmt.iterable->inferred_type;
        }
    }
    if (!iterable_type) {
        report_error("Cannot determine type of iter expression");
        return;
    }

    if (iterable_type->tag == TypeTag::List) {
        if (stmt.loopVars.size() != 1) {
            report_error("list iteration currently supports only one loop variable");
            return;
        }
        // Mirror the tuple fallback in emit_list_var_iter_stmt.
        TypePtr reg_type = get_register_type(iterable_reg);
        bool use_tuple_get = reg_type && reg_type->tag == TypeTag::Tuple;
        Reg loop_var_reg = 0, index_reg = 0, one_reg = 0;
        emit_linear_iter_loop(
            stmt,
            [&]() {
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                // Header: ListLen re-read per iteration, like the CFG version.
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, iterable_reg));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                Reg elem = allocate_register();
                TypePtr raw_elem = use_tuple_get ? nullptr : raw_int_iter_type(iterable_type, 0);
                if (use_tuple_get) {
                    emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, iterable_reg, index_reg));
                } else {
                    // imm & 0x1 = bound-proven: the loop header re-reads
                    // ListLen and compares index < len immediately before
                    // this fetch, so 0 <= index < len always holds. The Fyra
                    // backend uses it to skip the per-element safety CFG.
                    emit_instruction(LIR_Inst(LIR_Op::ListIndex, raw_elem ? Type::I64 : Type::Ptr, elem, iterable_reg, index_reg, 1));
                }
                set_register_type(elem, raw_elem ? raw_elem : any_type);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem, 0));
                set_register_type(loop_var_reg, raw_elem ? raw_elem : any_type);
            });
        return;
    }

    if (iterable_type->tag == TypeTag::String) {
        if (stmt.loopVars.size() != 1) {
            report_error("string iteration supports exactly one loop variable");
            return;
        }
        Reg offset_reg = 0, len_reg = 0, loop_var_reg = 0;
        emit_linear_iter_loop(
            stmt,
            [&]() {
                offset_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, offset_reg, make_i64(0)));
                set_register_type(offset_reg, int_type);
                len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CallBuiltin, len_reg, "_builtin_string_byte_len", {iterable_reg}));
                set_register_type(len_reg, int_type);
                loop_var_reg = allocate_register();
                set_register_type(loop_var_reg, int_type);
                bind_variable(stmt.loopVars[0], loop_var_reg);
            },
            []() {},
            [&]() -> Reg {
                Reg cmp = allocate_register();
                set_register_type(cmp, bool_type);
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, offset_reg, len_reg));
                return cmp;
            },
            [&]() {
                // Decode the next codepoint and advance the offset, as in
                // emit_string_var_iter_stmt. The advance happens before the body
                // statements, so `continue` (header = re-test offset < len) is safe.
                Reg res_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CallBuiltin, res_reg, "_builtin_string_decode_next", {iterable_reg, offset_reg}));

                Reg shift_const = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, shift_const, make_i64(8)));
                emit_instruction(LIR_Inst(LIR_Op::Shr, loop_var_reg, res_reg, shift_const));

                Reg consumed_reg = allocate_register();
                Reg mask_const = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, mask_const, make_i64(0xFF)));
                emit_instruction(LIR_Inst(LIR_Op::And, consumed_reg, res_reg, mask_const));

                Reg next_offset = allocate_register();
                set_register_type(next_offset, int_type);
                emit_instruction(LIR_Inst(LIR_Op::Add, next_offset, offset_reg, consumed_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, offset_reg, next_offset, 0));
            });
        return;
    }

    if (iterable_type->tag == TypeTag::Dict) {
        if (stmt.loopVars.size() != 1 && stmt.loopVars.size() != 2) {
            report_error("dict iteration supports one or two loop variables");
            return;
        }
        Reg items_reg = 0, index_reg = 0, one_reg = 0, key_reg = 0, val_reg = 0;
        bool two_vars = stmt.loopVars.size() == 2;
        emit_linear_iter_loop(
            stmt,
            [&]() {
                // Same DictItems materialization as emit_dict_var_iter_stmt.
                items_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::DictItems, Type::Ptr, items_reg, iterable_reg));

                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);

                key_reg = allocate_register();
                bind_variable(stmt.loopVars[0], key_reg);
                if (two_vars) {
                    val_reg = allocate_register();
                    bind_variable(stmt.loopVars[1], val_reg);
                }
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, items_reg));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                // Raw-integer dict parts keep their concrete type (see
                // raw_int_iter_type): `any`/Ptr misreads small ints in AOT.
                TypePtr raw_key = raw_int_iter_type(iterable_type, 1);
                TypePtr raw_val = raw_int_iter_type(iterable_type, 2);
                Reg tuple_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, tuple_reg, items_reg, index_reg));
                set_register_type(tuple_reg, any_type);

                Reg idx0 = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx0, make_i64(0)));
                set_register_type(idx0, int_type);
                emit_instruction(LIR_Inst(LIR_Op::TupleGet, raw_key ? Type::I64 : Type::Ptr, key_reg, tuple_reg, idx0));
                set_register_type(key_reg, raw_key ? raw_key : any_type);

                if (two_vars) {
                    Reg idx1 = allocate_register();
                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx1, make_i64(1)));
                    set_register_type(idx1, int_type);
                    emit_instruction(LIR_Inst(LIR_Op::TupleGet, raw_val ? Type::I64 : Type::Ptr, val_reg, tuple_reg, idx1));
                    set_register_type(val_reg, raw_val ? raw_val : any_type);
                }
            });
        return;
    }

    if (iterable_type->tag == TypeTag::Tuple) {
        if (stmt.loopVars.size() != 1) {
            report_error("tuple iteration currently supports only one loop variable");
            return;
        }
        int64_t tuple_len = 0;
        auto* tuple_type_ptr = std::get_if<TupleType>(&iterable_type->extra);
        if (tuple_type_ptr) {
            tuple_len = static_cast<int64_t>(tuple_type_ptr->elementTypes.size());
        }
        Reg loop_var_reg = 0, index_reg = 0, one_reg = 0;
        emit_linear_iter_loop(
            stmt,
            [&]() {
                loop_var_reg = allocate_register();
                bind_variable(stmt.loopVars[0], loop_var_reg);
                index_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, index_reg, make_i64(-1)));
                set_register_type(index_reg, int_type);
                one_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, one_reg, make_i64(1)));
                set_register_type(one_reg, int_type);
            },
            [&]() {
                Reg next = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Add, next, index_reg, one_reg));
                emit_instruction(LIR_Inst(LIR_Op::Mov, index_reg, next, 0));
            },
            [&]() -> Reg {
                Reg len_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, len_reg, make_i64(tuple_len)));
                set_register_type(len_reg, int_type);
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpLT, cmp, index_reg, len_reg));
                set_register_type(cmp, bool_type);
                return cmp;
            },
            [&]() {
                Reg elem = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, iterable_reg, index_reg));
                set_register_type(elem, any_type);
                emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, elem, 0));
                set_register_type(loop_var_reg, any_type);
            });
        return;
    }

    // Channel iteration blocks until an item arrives or the closed channel drains.
    if (stmt.loopVars.size() != 1) {
        report_error("channel iteration requires exactly one loop variable");
        return;
    }
    Reg loop_var_reg = 0, poll_reg = 0;
    auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
    emit_linear_iter_loop(
        stmt,
        [&]() {
            loop_var_reg = allocate_register();
            bind_variable(stmt.loopVars[0], loop_var_reg);
        },
        []() {},
        [&]() -> Reg {
            poll_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::ChannelRecv, poll_reg, iterable_reg, 0));
            set_register_type(poll_reg, any_type);

            Reg nil_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Void, nil_reg, VAL_NIL));
            set_register_type(nil_reg, nil_type);

            Reg is_nil_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::CmpEQ, is_nil_reg, poll_reg, nil_reg));
            set_register_type(is_nil_reg, bool_type);
            return is_nil_reg;
        },
        [&]() {
            emit_instruction(LIR_Inst(LIR_Op::Mov, loop_var_reg, poll_reg, 0));
            set_register_type(loop_var_reg, any_type);
        },
        LIR_Op::JumpIf);
}


void Generator::emit_break_stmt(LM::Frontend::AST::BreakStatement& stmt) {
    uint32_t break_label = get_break_label();
    if (break_label != INVALID_LOOP_LABEL) {
        if (!loop_stack_.empty()) {
            const auto& loop_ctx = loop_stack_.back();
            size_t entry_region_size = loop_ctx.entry_region_size;
            uint32_t parent = entry_region_size ? generator_region_stack_[entry_region_size - 1] : 0;
            for (size_t i = 0; i < entry_region_size && i < scope_stack_.size(); ++i)
                for (const auto& [name, reg] : scope_stack_[i].vars)
                    emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, reg, 0, parent));
            for (size_t i = generator_region_stack_.size(); i > entry_region_size; --i)
                emit_instruction(LIR_Inst(LIR_Op::RegionExit, Type::Void, 0, 0, 0, generator_region_stack_[i - 1]));
        }
        if (!loop_stack_.empty() && loop_stack_.back().symbolic_labels) {
            // Linear iter loop: end_label is a symbolic id resolved at function
            // close, not an instruction index.
            emit_label_jump(LIR_Op::Jump, 0, break_label);
        } else {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, break_label));
            // Add edge to break target block
            LIR_BasicBlock* break_target = current_function_->cfg->get_block(break_label);
            if (break_target) {
                add_block_edge(get_current_block(), break_target);
            }
        }
        // Mark current block as terminated to prevent further instruction generation
        if (get_current_block()) {
            get_current_block()->terminated = true;
        }
    }
}


void Generator::emit_continue_stmt(LM::Frontend::AST::ContinueStatement& stmt) {
    uint32_t continue_label = get_continue_label();
    if (continue_label != INVALID_LOOP_LABEL) {
        if (!loop_stack_.empty()) {
            const auto& loop_ctx = loop_stack_.back();
            size_t entry_region_size = loop_ctx.entry_region_size;
            uint32_t parent = entry_region_size ? generator_region_stack_[entry_region_size - 1] : 0;
            for (size_t i = 0; i < entry_region_size && i < scope_stack_.size(); ++i)
                for (const auto& [name, reg] : scope_stack_[i].vars)
                    emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, reg, 0, parent));
            for (size_t i = generator_region_stack_.size(); i > entry_region_size; --i)
                emit_instruction(LIR_Inst(LIR_Op::RegionExit, Type::Void, 0, 0, 0, generator_region_stack_[i - 1]));
        }
        if (!loop_stack_.empty() && loop_stack_.back().symbolic_labels) {
            // Linear loop: continue_label is a symbolic id resolved at
            // function close, not an instruction index.
            emit_label_jump(LIR_Op::Jump, 0, continue_label);
        } else {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, continue_label));
            // Add edge to continue target block (raw block ids exist in CFG mode only).
            if (cfg_context_.building_cfg) {
                LIR_BasicBlock* continue_target = current_function_->cfg->get_block(continue_label);
                if (continue_target) {
                    add_block_edge(get_current_block(), continue_target);
                }
            }
        }
        // Mark current block as terminated to prevent further instruction generation
        if (get_current_block()) {
            get_current_block()->terminated = true;
        }
    }
}


void Generator::emit_unsafe_stmt(LM::Frontend::AST::UnsafeStatement& stmt) {
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
}



void Generator::emit_match_stmt(LM::Frontend::AST::MatchStatement& stmt) {
    if (!stmt.value) return;
    
    bool prev_in_control_flow = cfg_context_.in_control_flow;
    cfg_context_.in_control_flow = true;
    
    Reg value_reg = emit_expr(*stmt.value);
    
    if (cfg_context_.building_cfg) {
        LIR_BasicBlock* match_exit = create_basic_block("match_exit");
        
        // Create blocks in execution order: pattern0, body0, pattern1, body1, ...
        std::vector<LIR_BasicBlock*> pattern_blocks;
        std::vector<LIR_BasicBlock*> body_blocks;
        
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            pattern_blocks.push_back(create_basic_block("match_pattern_" + std::to_string(i)));
            body_blocks.push_back(create_basic_block("match_body_" + std::to_string(i)));
        }

        // Jump to first pattern block
        if (get_current_block() && !get_current_block()->has_terminator()) {
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, pattern_blocks[0]->id));
            add_block_edge(get_current_block(), pattern_blocks[0]);
        }

        // Generate pattern matching and body for each case
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            const auto& match_case = stmt.cases[i];
            LIR_BasicBlock* pattern_block = pattern_blocks[i];
            LIR_BasicBlock* body_block = body_blocks[i];
            LIR_BasicBlock* next_pattern = (i + 1 < stmt.cases.size()) ? pattern_blocks[i + 1] : match_exit;

            auto* failed = create_basic_block("match_failed_" + std::to_string(i));
            set_current_block(pattern_block);
            enter_scope();
            uint32_t case_region = generator_region_stack_.back();

            // 1. Pattern Matching Logic
            emit_pattern_match(match_case.pattern, value_reg, failed, 0);

            // 2. Guard Logic
            if (match_case.guard) {
                if (get_current_block() && !get_current_block()->has_terminator()) {
                    Reg guard_res = emit_expr(*match_case.guard);
                    emit_instruction(LIR_Inst(LIR_Op::JumpIfFalse, 0, guard_res, 0, failed->id));
                    add_block_edge(get_current_block(), body_block);  // Fall-through if guard true (add first)
                    add_block_edge(get_current_block(), failed);  // Jump if false (add second)
                }
            } else {
                if (get_current_block() && !get_current_block()->has_terminator()) {
                    emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, body_block->id));
                    add_block_edge(get_current_block(), body_block);
                }
            }

            // 3. Body Logic
            set_current_block(body_block);
            bind_all_vars(this, match_case.pattern, value_reg);
            if (match_case.body) {
                emit_stmt(*match_case.body);
            }
            
            exit_scope();
            if (get_current_block() && !get_current_block()->has_terminator()) {
                emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, match_exit->id));
                add_block_edge(get_current_block(), match_exit);
            }
            
            set_current_block(failed);
            uint32_t parent = generator_region_stack_.empty() ? 0 : generator_region_stack_.back();
            for (const auto& scope : scope_stack_)
                for (const auto& [name, reg] : scope.vars)
                    emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, reg, 0, parent));
            emit_instruction(LIR_Inst(LIR_Op::RegionExit, Type::Void, 0, 0, 0, case_region));
            emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, next_pattern->id));
            add_block_edge(get_current_block(), next_pattern);
        }

        set_current_block(match_exit);
    } else {
        // Non-CFG (linear) mode: use labels
        uint32_t exit_label = generate_label();
        
        std::vector<uint32_t> pattern_labels;
        std::vector<uint32_t> body_labels;
        
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            pattern_labels.push_back(generate_label());
            body_labels.push_back(generate_label());
        }
        
        // Jump to first pattern label
        emit_label_jump(LIR_Op::Jump, 0, pattern_labels[0]);
        
        for (size_t i = 0; i < stmt.cases.size(); ++i) {
            const auto& match_case = stmt.cases[i];
            uint32_t pattern_label = pattern_labels[i];
            uint32_t body_label = body_labels[i];
            uint32_t next_pattern_label = (i + 1 < stmt.cases.size()) ? pattern_labels[i + 1] : exit_label;
            
            uint32_t failed_label = generate_label();
            place_label(pattern_label);
            enter_scope();
            uint32_t case_region = generator_region_stack_.back();
            
            // 1. Pattern Matching Logic
            emit_pattern_match(match_case.pattern, value_reg, nullptr, failed_label);
            
            // 2. Guard Logic
            if (match_case.guard) {
                Reg guard_res = emit_expr(*match_case.guard);
                emit_label_jump(LIR_Op::JumpIfFalse, guard_res, failed_label);
            }
            
            // Fall-through (or jump) to body
            emit_label_jump(LIR_Op::Jump, 0, body_label);
            
            // 3. Body Logic
            place_label(body_label);
            bind_all_vars(this, match_case.pattern, value_reg);
            if (match_case.body) {
                emit_stmt(*match_case.body);
            }
            
            exit_scope();
            emit_label_jump(LIR_Op::Jump, 0, exit_label);
            place_label(failed_label);
            uint32_t parent = generator_region_stack_.empty() ? 0 : generator_region_stack_.back();
            for (const auto& scope : scope_stack_)
                for (const auto& [name, reg] : scope.vars)
                    emit_instruction(LIR_Inst(LIR_Op::RegionMove, Type::Void, 0, reg, 0, parent));
            emit_instruction(LIR_Inst(LIR_Op::RegionExit, Type::Void, 0, 0, 0, case_region));
            emit_label_jump(LIR_Op::Jump, 0, next_pattern_label);
        }
        
        place_label(exit_label);
    }
    
    cfg_context_.in_control_flow = prev_in_control_flow;
}

void Generator::emit_pattern_match_jump(LIR_Op op, Reg cond_reg, LIR_BasicBlock* failure_target, uint32_t failure_label) {
    if (cfg_context_.building_cfg) {
        emit_instruction(LIR_Inst(op, 0, cond_reg, 0, failure_target->id));
        add_block_edge(get_current_block(), failure_target);
    } else {
        emit_label_jump(op, cond_reg, failure_label);
    }
}

void Generator::emit_match_kind_guard(Reg val_reg, int64_t expected_kind, LIR_BasicBlock* failure_target, uint32_t failure_label) {
    Reg kind_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::ProbeKind, Type::I64, kind_reg, val_reg));
    Reg expected_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, expected_reg, make_i64(expected_kind)));
    Reg cmp = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, kind_reg, expected_reg));
    set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));
    emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);
}

void Generator::emit_pattern_match(std::shared_ptr<LM::Frontend::AST::Expression> pattern, Reg val_reg, LIR_BasicBlock* failure_target, uint32_t failure_label) {
    auto i64_type = std::make_shared<::Type>(::TypeTag::Int64);

    // Optional (T?) / fallible (T?E) scrutinees can hold VAL_NIL or an
    // error-union frame in addition to a plain value. `val x` must reject
    // both (it binds the unwrapped success payload), and a `nil` literal
    // pattern matches the failure side rather than acting as a wildcard.
    // When the scrutinee type is unknown, assume nullable: the extra nil
    // check is cheap and always correct for non-nil values.
    TypePtr ps_type = get_register_language_type(val_reg);
    if (!ps_type) ps_type = get_register_type(val_reg);
    auto type_may_be_nil = [](const TypePtr& t) -> bool {
        if (!t) return true;
        if (t->tag == TypeTag::Nil || t->tag == TypeTag::Any || t->tag == TypeTag::ErrorUnion) return true;
        if (t->tag == TypeTag::Union) {
            if (auto* ut = std::get_if<UnionType>(&t->extra)) {
                for (auto& m : ut->types)
                    if (m && m->tag == TypeTag::Nil) return true;
            }
        }
        return false;
    };
    bool ps_nullable = type_may_be_nil(ps_type);
    auto emit_nil_check = [&](Reg v) {
        Reg nil_reg = allocate_register();
        auto nil_type = std::make_shared<::Type>(::TypeTag::Nil);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, nil_reg, VAL_NIL));
        set_register_type(nil_reg, nil_type);
        Reg is_nil = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, is_nil, v, nil_reg));
        set_register_type(is_nil, std::make_shared<::Type>(::TypeTag::Bool));
        return is_nil;
    };

    if (auto literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(pattern.get())) {
        if (std::holds_alternative<std::nullptr_t>(literal->value)) {
            TypePtr lt = ps_type ? ps_type : pattern->inferred_type;
            if (type_may_be_nil(lt)) {
                // `nil` on a nullable scrutinee matches the failure side:
                // VAL_NIL or an error-union frame. (Or of two 0/1 bools is
                // a logical or here, same idiom as safe-access lowering.)
                Reg is_err = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
                Reg is_nil = emit_nil_check(val_reg);
                Reg either = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::Or, LIR::Type::Bool, either, is_err, is_nil));
                set_register_type(either, std::make_shared<::Type>(::TypeTag::Bool));
                emit_pattern_match_jump(LIR_Op::JumpIfFalse, either, failure_target, failure_label);
            }
            // Non-nullable scrutinee: nil pattern remains a wildcard.
        } else {
            Reg literal_reg = emit_expr(*literal);
            Reg cmp = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, val_reg, literal_reg));
            set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));
            emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);
        }
    } else if (auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(pattern.get())) {
        if (var_expr->name != "_") {
            bind_variable(var_expr->name, val_reg);
        }
    } else if (auto val_p = dynamic_cast<LM::Frontend::AST::ValPatternExpr*>(pattern.get())) {
         Reg is_err = allocate_register();
         emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
         emit_pattern_match_jump(LIR_Op::JumpIf, is_err, failure_target, failure_label);
         if (ps_nullable) {
             Reg is_nil = emit_nil_check(val_reg);
             emit_pattern_match_jump(LIR_Op::JumpIf, is_nil, failure_target, failure_label);
         }
    } else if (auto err_p = dynamic_cast<LM::Frontend::AST::ErrPatternExpr*>(pattern.get())) {
         Reg is_err = allocate_register();
         emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
         emit_pattern_match_jump(LIR_Op::JumpIfFalse, is_err, failure_target, failure_label);
    } else if (auto err_t_p = dynamic_cast<LM::Frontend::AST::ErrorTypePatternExpr*>(pattern.get())) {
         Reg is_err = allocate_register();
         emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
         emit_pattern_match_jump(LIR_Op::JumpIfFalse, is_err, failure_target, failure_label);
    } else if (auto binding = dynamic_cast<LM::Frontend::AST::BindingPatternExpr*>(pattern.get())) {
        if (binding->typeName == "val") {
             Reg is_err = allocate_register();
             emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
             emit_pattern_match_jump(LIR_Op::JumpIf, is_err, failure_target, failure_label);
             if (ps_nullable) {
                 Reg is_nil = emit_nil_check(val_reg);
                 emit_pattern_match_jump(LIR_Op::JumpIf, is_nil, failure_target, failure_label);
             }
             if (!binding->patterns.empty()) {
                 Reg payload = allocate_register();
                 emit_instruction(LIR_Inst(LIR_Op::Unwrap, Type::Ptr, payload, val_reg, 0, 1));
                 tag_register_erased(payload);
                 emit_pattern_match(binding->patterns[0], payload, failure_target, failure_label);
             }
        } else if (binding->typeName == "err") {
             Reg is_err = allocate_register();
             emit_instruction(LIR_Inst(LIR_Op::IsError, Type::Bool, is_err, val_reg));
             emit_pattern_match_jump(LIR_Op::JumpIfFalse, is_err, failure_target, failure_label);
             if (!binding->patterns.empty()) {
                 Reg payload = allocate_register();
                 emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
                 tag_register_erased(payload);
                 emit_pattern_match(binding->patterns[0], payload, failure_target, failure_label);
             }
        } else {
            int64_t tag = 0; size_t arity = 0;
            TypePtr m_type = pattern->inferred_type;
            
            bool resolved = resolve_match_variant_info(type_system_.get(), m_type, binding->typeName, tag, arity);
            if (!resolved && m_type && (m_type->tag == TypeTag::Enum || m_type->tag == TypeTag::UserDefined)) {
                if (auto* et = std::get_if<EnumType>(&m_type->extra)) {
                    resolved = resolve_match_variant_info(type_system_.get(), m_type, et->name + "." + binding->typeName, tag, arity);
                }
            }

            if (resolved) {
                Reg tag_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::GetTag, Type::I64, tag_reg, val_reg));
                Reg expected = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, expected, make_i64(tag)));
                Reg cmp = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, tag_reg, expected));
                set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));

                emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);
                
                if (!binding->patterns.empty()) {
                    Reg payload = allocate_register();
                    emit_instruction(LIR_Inst(LIR_Op::GetPayload, Type::Ptr, payload, val_reg));
                    tag_register_erased(payload);
                    // For single-element variants, payload is the value directly (optimization)
                    // For multi-element variants, payload is a tuple
                    if (binding->patterns.size() == 1) {
                        emit_pattern_match(binding->patterns[0], payload, failure_target, failure_label);
                    } else {
                        for (size_t v_idx = 0; v_idx < binding->patterns.size(); ++v_idx) {
                            Reg idx_reg = allocate_register();
                            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(v_idx)));
                            Reg elem = allocate_register();
                            emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, payload, idx_reg));
                            tag_register_erased(elem);
                            emit_pattern_match(binding->patterns[v_idx], elem, failure_target, failure_label);
                        }
                    }
                }
            } else {
                // If it is qualified, it MUST be a resolved variant to match.
                // If it is not qualified and has no patterns, it could be a variable binding.
                if (binding->typeName.find('.') == std::string::npos && binding->patterns.empty() && binding->typeName != "_") {
                    bind_variable(binding->typeName, val_reg);
                } else {
                    if (cfg_context_.building_cfg) {
                        emit_instruction(LIR_Inst(LIR_Op::Jump, 0, 0, 0, failure_target->id));
                        if (get_current_block()) add_block_edge(get_current_block(), failure_target);
                    } else {
                        emit_instruction(LIR_Inst(LIR_Op::Jump, Type::Void, 0, 0, 0, failure_label));
                    }
                }
            }
        }
    } else if (auto list_p = dynamic_cast<LM::Frontend::AST::ListPatternExpr*>(pattern.get())) {
        emit_match_kind_guard(val_reg, 1, failure_target, failure_label);
        Reg len_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::ListLen, Type::I64, len_reg, val_reg));
        Reg expected_len = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, expected_len, make_i64(list_p->elements.size())));
        
        Reg cmp = allocate_register();
        if (list_p->restElement.has_value()) {
            emit_instruction(LIR_Inst(LIR_Op::CmpGE, LIR::Type::Bool, cmp, len_reg, expected_len));
        } else {
            emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, len_reg, expected_len));
        }
        set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));
        emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);

        for (size_t i = 0; i < list_p->elements.size(); ++i) {
            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(i)));
            Reg elem = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::ListIndex, Type::Ptr, elem, val_reg, idx_reg));
            tag_register_erased(elem);
            emit_pattern_match(list_p->elements[i], elem, failure_target, failure_label);
        }
    } else if (auto tuple_p = dynamic_cast<LM::Frontend::AST::TuplePatternExpr*>(pattern.get())) {
        emit_match_kind_guard(val_reg, 3, failure_target, failure_label);
        Reg len_reg = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::TupleLen, Type::I64, len_reg, val_reg));
        Reg expected_len = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, expected_len, make_i64(tuple_p->elements.size())));
        
        Reg cmp = allocate_register();
        emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, len_reg, expected_len));
        set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));
        emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);

        for (size_t i = 0; i < tuple_p->elements.size(); ++i) {
            Reg idx_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, idx_reg, make_i64(i)));
            Reg elem = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::TupleGet, Type::Ptr, elem, val_reg, idx_reg));
            tag_register_erased(elem);
            emit_pattern_match(tuple_p->elements[i], elem, failure_target, failure_label);
        }
    } else if (auto dict_p = dynamic_cast<LM::Frontend::AST::DictPatternExpr*>(pattern.get())) {
        emit_match_kind_guard(val_reg, 2, failure_target, failure_label);
        if (!dict_p->restBinding.has_value()) {
            Reg len_reg = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::DictLen, Type::I64, len_reg, val_reg));
            Reg expected_len = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, expected_len, make_i64(dict_p->fields.size())));
            
            Reg cmp = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::CmpEQ, LIR::Type::Bool, cmp, len_reg, expected_len));
            set_register_type(cmp, std::make_shared<::Type>(::TypeTag::Bool));
            emit_pattern_match_jump(LIR_Op::JumpIfFalse, cmp, failure_target, failure_label);
        }

        for (const auto& field : dict_p->fields) {
            Reg key_reg = allocate_register();
            auto str_type = std::make_shared<::Type>(::TypeTag::String);
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, key_reg, BOX_PTR(lm_str_from_cstr(field.key.c_str()))));
            
            Reg exists = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::DictHas, LIR::Type::Bool, exists, val_reg, key_reg));
            emit_pattern_match_jump(LIR_Op::JumpIfFalse, exists, failure_target, failure_label);

            Reg elem = allocate_register();
            emit_instruction(LIR_Inst(LIR_Op::DictGet, Type::Ptr, elem, val_reg, key_reg));
            tag_register_erased(elem);
            emit_pattern_match(field.pattern, elem, failure_target, failure_label);
        }
    }
}


} // namespace LIR
} // namespace LM

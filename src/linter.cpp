#include "linter.hh"
#include <functional>
#include "dap/dap_types.hh"
#include "config_parser.hh"
#include "lyra_api.hh"
#include "lymar.hh"
#include "frontend/scanner.hh"
#include "frontend/parser.hh"
#ifdef _WIN32
#include <windows.h>
#ifdef DELETE
#undef DELETE
#endif
#endif
#include "frontend/ast.hh"
#include "frontend/type_checker.hh"
#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <set>
#include <map>
#include <thread>
#include <chrono>

#ifdef _WIN32

#endif

namespace fs = std::filesystem;

namespace LM {

namespace {

void enable_ansi_colors() {
#ifdef _WIN32
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE) {
        DWORD dwMode = 0;
        if (GetConsoleMode(hOut, &dwMode)) {
            dwMode |= 0x0004; // ENABLE_VIRTUAL_TERMINAL_PROCESSING
            SetConsoleMode(hOut, dwMode);
        }
    }
#endif
}

std::string format_type(const std::shared_ptr<Frontend::AST::TypeAnnotation>& type) {
    if (!type) return "";
    if (!type->typeName.empty()) {
        std::string res = type->typeName;
        if (type->isOptional) res += "?";
        return res;
    }
    if (type->isList && type->elementType) {
        return "[" + format_type(type->elementType) + "]";
    }
    if (type->isDict && type->keyType && type->valueType) {
        return "{" + format_type(type->keyType) + ": " + format_type(type->valueType) + "}";
    }
    if (type->isTuple) {
        std::string s = "(";
        for (size_t i = 0; i < type->tupleTypes.size(); ++i) {
            s += format_type(type->tupleTypes[i]);
            if (i + 1 < type->tupleTypes.size()) s += ", ";
        }
        return s + ")";
    }
    if (type->isUnion) {
        std::string s;
        for (size_t i = 0; i < type->unionTypes.size(); ++i) {
            s += format_type(type->unionTypes[i]);
            if (i + 1 < type->unionTypes.size()) s += " | ";
        }
        return s;
    }
    return "";
}

bool is_reserved_keyword(const std::string& s) {
    static const std::unordered_set<std::string> keywords = {
        "iter", "any", "fn", "if", "while", "for", "return", "var", "val", "const",
        "frame", "trait", "import", "match", "in", "type", "enum", "err", "ok",
        "and", "or", "not", "as", "where", "self", "super", "true", "false",
        "nil", "break", "continue", "parallel", "concurrent", "task", "worker",
        "contract", "staged", "unsafe", "module", "mixin", "show", "hide", "from",
        "elif", "else", "static", "pub", "prot", "this"
    };
    return keywords.find(s) != keywords.end();
}

std::string to_pascal_case(const std::string& s) {
    std::string res;
    bool cap = true;
    for (char c : s) {
        if (c == '_') {
            cap = true;
        } else if (cap) {
            res += static_cast<char>(std::toupper(c));
            cap = false;
        } else {
            res += c;
        }
    }
    return res;
}

std::string to_snake_case(const std::string& s) {
    std::string res;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (std::isupper(static_cast<unsigned char>(c))) {
            if (i > 0 && s[i - 1] != '_') {
                bool prev_lower = std::islower(static_cast<unsigned char>(s[i - 1])) || std::isdigit(static_cast<unsigned char>(s[i - 1]));
                bool next_lower = (i + 1 < s.size() && std::islower(static_cast<unsigned char>(s[i + 1])));
                if (prev_lower || next_lower) {
                    res += '_';
                }
            }
            res += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            res += c;
        }
    }
    return res;
}

bool is_all_caps(const std::string& s) {
    bool has_alpha = false;
    for (char c : s) {
        if (std::isalpha(c)) {
            has_alpha = true;
            if (!std::isupper(c)) return false;
        }
    }
    return has_alpha;
}

bool is_pascal_case(const std::string& s) {
    if (s.empty() || !std::isupper(s[0])) return false;
    if (s.find('_') != std::string::npos) return false;
    return true;
}

bool is_snake_case(const std::string& s) {
    for (char c : s) {
        if (std::isupper(c)) return false;
    }
    return true;
}

void collect_referenced_type(const std::shared_ptr<Frontend::AST::TypeAnnotation>& type, std::unordered_set<std::string>& used) {
    if (!type) return;
    if (!type->typeName.empty()) {
        auto dot = type->typeName.find('.');
        if (dot != std::string::npos) {
            used.insert(type->typeName.substr(0, dot));
            used.insert(type->typeName.substr(dot + 1));
        } else {
            used.insert(type->typeName);
        }
    }
    if (type->elementType) collect_referenced_type(type->elementType, used);
    if (type->keyType) collect_referenced_type(type->keyType, used);
    if (type->valueType) collect_referenced_type(type->valueType, used);
    if (type->returnType) collect_referenced_type(type->returnType, used);
    for (const auto& t : type->unionTypes) collect_referenced_type(t, used);
    for (const auto& t : type->tupleTypes) collect_referenced_type(t, used);
    for (const auto& t : type->functionParams) collect_referenced_type(t, used);
    for (const auto& p : type->functionParameters) collect_referenced_type(p.type, used);
    for (const auto& f : type->structuralFields) collect_referenced_type(f.type, used);
    for (const auto& a : type->associatedTypes) collect_referenced_type(a, used);
    for (const auto& a : type->stagedCallArgs) collect_referenced_type(a, used);
    for (const auto& err : type->errorTypes) {
        auto dot = err.find('.');
        if (dot != std::string::npos) {
            used.insert(err.substr(0, dot));
            used.insert(err.substr(dot + 1));
        } else {
            used.insert(err);
        }
    }
}

void collect_referenced_vars(const std::shared_ptr<Frontend::AST::Node>& node, std::unordered_set<std::string>& used, std::unordered_set<std::string>* assigned = nullptr);

void collect_referenced_vars(const std::shared_ptr<Frontend::AST::Node>& node, std::unordered_set<std::string>& used, std::unordered_set<std::string>* assigned) {
    if (!node) return;

    if (auto var_expr = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(node)) {
        used.insert(var_expr->name);
        return;
    }

    if (auto bin_expr = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(node)) {
        collect_referenced_vars(bin_expr->left, used, assigned);
        collect_referenced_vars(bin_expr->right, used, assigned);
        return;
    }

    if (auto un_expr = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(node)) {
        collect_referenced_vars(un_expr->right, used, assigned);
        return;
    }

    if (auto call_expr = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(node)) {
        collect_referenced_vars(call_expr->callee, used, assigned);
        for (const auto& arg : call_expr->arguments) collect_referenced_vars(arg, used, assigned);
        for (const auto& [k, v] : call_expr->namedArgs) collect_referenced_vars(v, used, assigned);
        return;
    }

    if (auto member_expr = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(node)) {
        collect_referenced_vars(member_expr->object, used, assigned);
        used.insert(member_expr->name);
        return;
    }

    if (auto index_expr = std::dynamic_pointer_cast<Frontend::AST::IndexExpr>(node)) {
        collect_referenced_vars(index_expr->object, used, assigned);
        collect_referenced_vars(index_expr->index, used, assigned);
        return;
    }

    if (auto assign_expr = std::dynamic_pointer_cast<Frontend::AST::AssignExpr>(node)) {
        if (assigned && !assign_expr->name.empty()) {
            assigned->insert(assign_expr->name);
        }
        collect_referenced_vars(assign_expr->object, used, assigned);
        collect_referenced_vars(assign_expr->index, used, assigned);
        collect_referenced_vars(assign_expr->value, used, assigned);
        return;
    }

    if (auto list_expr = std::dynamic_pointer_cast<Frontend::AST::ListExpr>(node)) {
        for (const auto& el : list_expr->elements) collect_referenced_vars(el, used, assigned);
        return;
    }

    if (auto tuple_expr = std::dynamic_pointer_cast<Frontend::AST::TupleExpr>(node)) {
        for (const auto& el : tuple_expr->elements) collect_referenced_vars(el, used, assigned);
        return;
    }

    if (auto dict_expr = std::dynamic_pointer_cast<Frontend::AST::DictExpr>(node)) {
        for (const auto& el : dict_expr->entries) {
            collect_referenced_vars(el.first, used, assigned);
            collect_referenced_vars(el.second, used, assigned);
        }
        return;
    }

    if (auto interp = std::dynamic_pointer_cast<Frontend::AST::InterpolatedStringExpr>(node)) {
        for (const auto& part : interp->parts) {
            if (std::holds_alternative<std::shared_ptr<Frontend::AST::Expression>>(part)) {
                collect_referenced_vars(std::get<std::shared_ptr<Frontend::AST::Expression>>(part), used, assigned);
            }
        }
        return;
    }

    if (auto cast_expr = std::dynamic_pointer_cast<Frontend::AST::CastExpr>(node)) {
        collect_referenced_vars(cast_expr->expression, used, assigned);
        collect_referenced_type(cast_expr->targetType, used);
        return;
    }

    if (auto grouping = std::dynamic_pointer_cast<Frontend::AST::GroupingExpr>(node)) {
        collect_referenced_vars(grouping->expression, used, assigned);
        return;
    }

    if (auto range = std::dynamic_pointer_cast<Frontend::AST::RangeExpr>(node)) {
        collect_referenced_vars(range->start, used, assigned);
        collect_referenced_vars(range->end, used, assigned);
        collect_referenced_vars(range->step, used, assigned);
        return;
    }

    if (auto lambda = std::dynamic_pointer_cast<Frontend::AST::LambdaExpr>(node)) {
        for (const auto& p : lambda->params) collect_referenced_type(p.second, used);
        if (lambda->returnType.has_value() && lambda->returnType.value()) {
            collect_referenced_type(lambda->returnType.value(), used);
        }
        collect_referenced_vars(lambda->body, used, assigned);
        return;
    }

    if (auto obj_lit = std::dynamic_pointer_cast<Frontend::AST::ObjectLiteralExpr>(node)) {
        auto dot = obj_lit->constructorName.find('.');
        if (dot != std::string::npos) {
            used.insert(obj_lit->constructorName.substr(0, dot));
            used.insert(obj_lit->constructorName.substr(dot + 1));
        } else if (!obj_lit->constructorName.empty()) {
            used.insert(obj_lit->constructorName);
        }
        for (const auto& [k, v] : obj_lit->properties) {
            collect_referenced_vars(v, used, assigned);
        }
        return;
    }

    if (auto fi = std::dynamic_pointer_cast<Frontend::AST::FrameInstantiationExpr>(node)) {
        auto dot = fi->frameName.find('.');
        if (dot != std::string::npos) {
            used.insert(fi->frameName.substr(0, dot));
            used.insert(fi->frameName.substr(dot + 1));
        } else if (!fi->frameName.empty()) {
            used.insert(fi->frameName);
        }
        for (const auto& a : fi->positionalArgs) collect_referenced_vars(a, used, assigned);
        for (const auto& [k, v] : fi->namedArgs) collect_referenced_vars(v, used, assigned);
        return;
    }

    if (auto tp = std::dynamic_pointer_cast<Frontend::AST::TypePatternExpr>(node)) {
        collect_referenced_type(tp->type, used);
        return;
    }

    if (auto bp = std::dynamic_pointer_cast<Frontend::AST::BindingPatternExpr>(node)) {
        auto dot = bp->typeName.find('.');
        if (dot != std::string::npos) {
            used.insert(bp->typeName.substr(0, dot));
            used.insert(bp->typeName.substr(dot + 1));
        } else if (!bp->typeName.empty()) {
            used.insert(bp->typeName);
        }
        for (const auto& p : bp->patterns) collect_referenced_vars(p, used, assigned);
        return;
    }

    if (auto op = std::dynamic_pointer_cast<Frontend::AST::OrPatternExpr>(node)) {
        for (const auto& p : op->patterns) collect_referenced_vars(p, used, assigned);
        return;
    }

    if (auto fallible = std::dynamic_pointer_cast<Frontend::AST::FallibleExpr>(node)) {
        collect_referenced_vars(fallible->expression, used, assigned);
        collect_referenced_vars(fallible->elseHandler, used, assigned);
        return;
    }

    if (auto ok_expr = std::dynamic_pointer_cast<Frontend::AST::OkConstructExpr>(node)) {
        collect_referenced_vars(ok_expr->value, used, assigned);
        return;
    }

    if (auto err_expr = std::dynamic_pointer_cast<Frontend::AST::ErrorConstructExpr>(node)) {
        if (!err_expr->errorType.empty()) {
            auto dot = err_expr->errorType.find('.');
            if (dot != std::string::npos) {
                used.insert(err_expr->errorType.substr(0, dot));
                used.insert(err_expr->errorType.substr(dot + 1));
            } else {
                used.insert(err_expr->errorType);
            }
        }
        for (const auto& arg : err_expr->arguments) collect_referenced_vars(arg, used, assigned);
        if (err_expr->payload) collect_referenced_vars(err_expr->payload, used, assigned);
        return;
    }

    if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(node)) {
        for (const auto& s : block->statements) collect_referenced_vars(s, used, assigned);
        return;
    }

    if (auto if_stmt = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(node)) {
        collect_referenced_vars(if_stmt->condition, used, assigned);
        collect_referenced_vars(if_stmt->thenBranch, used, assigned);
        collect_referenced_vars(if_stmt->elseBranch, used, assigned);
        return;
    }

    if (auto while_stmt = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(node)) {
        collect_referenced_vars(while_stmt->condition, used, assigned);
        collect_referenced_vars(while_stmt->body, used, assigned);
        return;
    }

    if (auto for_stmt = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(node)) {
        collect_referenced_vars(for_stmt->initializer, used, assigned);
        collect_referenced_vars(for_stmt->condition, used, assigned);
        collect_referenced_vars(for_stmt->increment, used, assigned);
        collect_referenced_vars(for_stmt->body, used, assigned);
        return;
    }

    if (auto iter_stmt = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(node)) {
        collect_referenced_vars(iter_stmt->iterable, used, assigned);
        collect_referenced_vars(iter_stmt->body, used, assigned);
        return;
    }

    if (auto ret_stmt = std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(node)) {
        collect_referenced_vars(ret_stmt->value, used, assigned);
        return;
    }

    if (auto expr_stmt = std::dynamic_pointer_cast<Frontend::AST::ExprStatement>(node)) {
        collect_referenced_vars(expr_stmt->expression, used, assigned);
        return;
    }

    if (auto var_decl = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(node)) {
        if (var_decl->type.has_value() && var_decl->type.value()) {
            collect_referenced_type(var_decl->type.value(), used);
        }
        collect_referenced_vars(var_decl->initializer, used, assigned);
        return;
    }

    if (auto destr = std::dynamic_pointer_cast<Frontend::AST::DestructuringDeclaration>(node)) {
        collect_referenced_vars(destr->initializer, used, assigned);
        return;
    }

    if (auto func_decl = std::dynamic_pointer_cast<Frontend::AST::FunctionDeclaration>(node)) {
        if (func_decl->returnType.has_value() && func_decl->returnType.value()) {
            collect_referenced_type(func_decl->returnType.value(), used);
        }
        for (const auto& p : func_decl->params) {
            collect_referenced_type(p.second, used);
        }
        for (const auto& p : func_decl->optionalParams) {
            collect_referenced_type(p.second.first, used);
            collect_referenced_vars(p.second.second, used, assigned);
        }
        collect_referenced_vars(func_decl->body, used, assigned);
        return;
    }

    if (auto frame_decl = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(node)) {
        for (const auto& impl : frame_decl->implements) {
            auto dot = impl.find('.');
            if (dot != std::string::npos) {
                used.insert(impl.substr(0, dot));
                used.insert(impl.substr(dot + 1));
            } else {
                used.insert(impl);
            }
        }
        for (const auto& field : frame_decl->fields) {
            if (field) {
                collect_referenced_type(field->type, used);
                collect_referenced_vars(field->defaultValue, used, assigned);
            }
        }
        for (const auto& method : frame_decl->methods) {
            if (method) {
                collect_referenced_type(method->returnType, used);
                for (const auto& p : method->parameters) collect_referenced_type(p.second, used);
                for (const auto& p : method->optionalParams) {
                    collect_referenced_type(p.second.first, used);
                    collect_referenced_vars(p.second.second, used, assigned);
                }
                collect_referenced_vars(method->body, used, assigned);
            }
        }
        if (frame_decl->init) {
            for (const auto& p : frame_decl->init->parameters) collect_referenced_type(p.second, used);
            for (const auto& p : frame_decl->init->optionalParams) {
                collect_referenced_type(p.second.first, used);
                collect_referenced_vars(p.second.second, used, assigned);
            }
            collect_referenced_vars(frame_decl->init->body, used, assigned);
        }
        if (frame_decl->deinit) {
            collect_referenced_vars(frame_decl->deinit->body, used, assigned);
        }
        for (const auto& emb : frame_decl->embeds) {
            if (emb) {
                auto dot = emb->typeName.find('.');
                if (dot != std::string::npos) {
                    used.insert(emb->typeName.substr(0, dot));
                    used.insert(emb->typeName.substr(dot + 1));
                } else {
                    used.insert(emb->typeName);
                }
            }
        }
        return;
    }

    if (auto trait_decl = std::dynamic_pointer_cast<Frontend::AST::TraitDeclaration>(node)) {
        for (const auto& ext : trait_decl->extends) {
            auto dot = ext.find('.');
            if (dot != std::string::npos) {
                used.insert(ext.substr(0, dot));
                used.insert(ext.substr(dot + 1));
            } else {
                used.insert(ext);
            }
        }
        for (const auto& m : trait_decl->methods) {
            collect_referenced_vars(m, used, assigned);
        }
        return;
    }

    if (auto mixin_decl = std::dynamic_pointer_cast<Frontend::AST::MixinDeclaration>(node)) {
        for (const auto& f : mixin_decl->fields) {
            if (f) {
                collect_referenced_type(f->type, used);
                collect_referenced_vars(f->defaultValue, used, assigned);
            }
        }
        for (const auto& m : mixin_decl->methods) {
            if (m) {
                collect_referenced_type(m->returnType, used);
                for (const auto& p : m->parameters) collect_referenced_type(p.second, used);
                for (const auto& p : m->optionalParams) {
                    collect_referenced_type(p.second.first, used);
                    collect_referenced_vars(p.second.second, used, assigned);
                }
                collect_referenced_vars(m->body, used, assigned);
            }
        }
        return;
    }

    if (auto type_decl = std::dynamic_pointer_cast<Frontend::AST::TypeDeclaration>(node)) {
        collect_referenced_type(type_decl->type, used);
        return;
    }

    if (auto enum_decl = std::dynamic_pointer_cast<Frontend::AST::EnumDeclaration>(node)) {
        for (const auto& v : enum_decl->variants) {
            for (const auto& t : v.second) collect_referenced_type(t, used);
        }
        return;
    }

    if (auto mod_decl = std::dynamic_pointer_cast<Frontend::AST::ModuleDeclaration>(node)) {
        for (const auto& s : mod_decl->publicMembers) collect_referenced_vars(s, used, assigned);
        for (const auto& s : mod_decl->protectedMembers) collect_referenced_vars(s, used, assigned);
        for (const auto& s : mod_decl->privateMembers) collect_referenced_vars(s, used, assigned);
        return;
    }

    if (auto par = std::dynamic_pointer_cast<Frontend::AST::ParallelStatement>(node)) {
        collect_referenced_vars(par->body, used, assigned);
        return;
    }

    if (auto conc = std::dynamic_pointer_cast<Frontend::AST::ConcurrentStatement>(node)) {
        collect_referenced_vars(conc->body, used, assigned);
        return;
    }

    if (auto task = std::dynamic_pointer_cast<Frontend::AST::TaskStatement>(node)) {
        collect_referenced_vars(task->iterable, used, assigned);
        collect_referenced_vars(task->body, used, assigned);
        return;
    }

    if (auto worker = std::dynamic_pointer_cast<Frontend::AST::WorkerStatement>(node)) {
        collect_referenced_vars(worker->iterable, used, assigned);
        collect_referenced_vars(worker->body, used, assigned);
        return;
    }

    if (auto unsafe = std::dynamic_pointer_cast<Frontend::AST::UnsafeStatement>(node)) {
        collect_referenced_vars(unsafe->body, used, assigned);
        return;
    }

    if (auto staged = std::dynamic_pointer_cast<Frontend::AST::StagedBlockStatement>(node)) {
        collect_referenced_vars(staged->body, used, assigned);
        return;
    }

    if (auto staged_expr = std::dynamic_pointer_cast<Frontend::AST::StagedExpr>(node)) {
        collect_referenced_vars(staged_expr->expression, used, assigned);
        collect_referenced_vars(staged_expr->block, used, assigned);
        return;
    }

    if (auto contract_stmt = std::dynamic_pointer_cast<Frontend::AST::ContractStatement>(node)) {
        collect_referenced_vars(contract_stmt->condition, used, assigned);
        collect_referenced_vars(contract_stmt->message, used, assigned);
        return;
    }

    if (auto match_stmt = std::dynamic_pointer_cast<Frontend::AST::MatchStatement>(node)) {
        collect_referenced_vars(match_stmt->value, used, assigned);
        for (const auto& c : match_stmt->cases) {
            collect_referenced_vars(c.pattern, used, assigned);
            collect_referenced_vars(c.guard, used, assigned);
            collect_referenced_vars(c.body, used, assigned);
        }
        return;
    }
}

void collect_return_statements(const std::shared_ptr<Frontend::AST::Statement>& stmt,
                               std::vector<std::shared_ptr<Frontend::AST::ReturnStatement>>& returns) {
    if (!stmt) return;
    if (auto ret = std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(stmt)) {
        returns.push_back(ret);
        return;
    }
    if (std::dynamic_pointer_cast<Frontend::AST::FunctionDeclaration>(stmt)) {
        return;
    }
    if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(stmt)) {
        for (const auto& s : block->statements) {
            collect_return_statements(s, returns);
        }
        return;
    }
    if (auto if_stmt = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(stmt)) {
        collect_return_statements(if_stmt->thenBranch, returns);
        collect_return_statements(if_stmt->elseBranch, returns);
        return;
    }
    if (auto while_stmt = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(stmt)) {
        collect_return_statements(while_stmt->body, returns);
        return;
    }
    if (auto for_stmt = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(stmt)) {
        collect_return_statements(for_stmt->body, returns);
        return;
    }
    if (auto iter_stmt = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(stmt)) {
        collect_return_statements(iter_stmt->body, returns);
        return;
    }
    if (auto unsafe_stmt = std::dynamic_pointer_cast<Frontend::AST::UnsafeStatement>(stmt)) {
        collect_return_statements(unsafe_stmt->body, returns);
        return;
    }
}

std::string infer_expression_type(const std::shared_ptr<Frontend::AST::Expression>& expr,
                                  const std::unordered_map<std::string, std::string>& var_types) {
    if (!expr) return "";

    if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(expr)) {
        if (std::holds_alternative<bool>(lit->value)) return "bool";
        if (std::holds_alternative<std::nullptr_t>(lit->value)) return "nil";
        if (lit->literalType == Frontend::TokenType::INT_LITERAL || lit->literalType == Frontend::TokenType::HEX_LITERAL) return "int";
        if (lit->literalType == Frontend::TokenType::FLOAT_LITERAL || lit->literalType == Frontend::TokenType::SCIENTIFIC_LITERAL) return "float";
        if (lit->literalType == Frontend::TokenType::STRING) return "str";
        if (lit->literalType == Frontend::TokenType::NIL) return "nil";
        if (std::holds_alternative<std::string>(lit->value)) return "str";
    }

    if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(expr)) {
        auto it = var_types.find(var->name);
        if (it != var_types.end()) return it->second;
    }

    if (auto interp = std::dynamic_pointer_cast<Frontend::AST::InterpolatedStringExpr>(expr)) {
        return "str";
    }

    if (auto cast_expr = std::dynamic_pointer_cast<Frontend::AST::CastExpr>(expr)) {
        if (cast_expr->targetType) {
            return format_type(cast_expr->targetType);
        }
    }

    if (auto list_expr = std::dynamic_pointer_cast<Frontend::AST::ListExpr>(expr)) {
        if (!list_expr->elements.empty()) {
            std::string elem_type = infer_expression_type(list_expr->elements[0], var_types);
            if (!elem_type.empty()) {
                return "[" + elem_type + "]";
            }
        }
        return "[any]";
    }

    if (auto dict_expr = std::dynamic_pointer_cast<Frontend::AST::DictExpr>(expr)) {
        if (!dict_expr->entries.empty()) {
            std::string k_type = infer_expression_type(dict_expr->entries[0].first, var_types);
            std::string v_type = infer_expression_type(dict_expr->entries[0].second, var_types);
            if (!k_type.empty() && !v_type.empty()) {
                return "{" + k_type + ": " + v_type + "}";
            }
        }
    }

    if (auto idx = std::dynamic_pointer_cast<Frontend::AST::IndexExpr>(expr)) {
        std::string coll = infer_expression_type(idx->object, var_types);
        if (coll.size() > 2 && coll.front() == '[' && coll.back() == ']') {
            return coll.substr(1, coll.size() - 2);
        }
    }

    if (auto bin = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(expr)) {
        switch (bin->op) {
            case Frontend::TokenType::EQUAL_EQUAL:
            case Frontend::TokenType::BANG_EQUAL:
            case Frontend::TokenType::LESS:
            case Frontend::TokenType::GREATER:
            case Frontend::TokenType::LESS_EQUAL:
            case Frontend::TokenType::GREATER_EQUAL:
            case Frontend::TokenType::AND:
            case Frontend::TokenType::OR:
                return "bool";
            case Frontend::TokenType::MODULUS:
            case Frontend::TokenType::AMPERSAND:
            case Frontend::TokenType::PIPE:
            case Frontend::TokenType::CARET:
            case Frontend::TokenType::LESS_LESS:
            case Frontend::TokenType::GREATER_GREATER:
                return "int";
            case Frontend::TokenType::PLUS: {
                std::string l = infer_expression_type(bin->left, var_types);
                std::string r = infer_expression_type(bin->right, var_types);
                if (l == "str" || r == "str") return "str";
                if (l == "float" || r == "float") return "float";
                if (l == "int" && r == "int") return "int";
                return l.empty() ? r : l;
            }
            case Frontend::TokenType::MINUS:
            case Frontend::TokenType::STAR:
            case Frontend::TokenType::SLASH:
            case Frontend::TokenType::POWER: {
                std::string l = infer_expression_type(bin->left, var_types);
                std::string r = infer_expression_type(bin->right, var_types);
                if (l == "float" || r == "float") return "float";
                if (l == "int" && r == "int") return "int";
                return l.empty() ? r : l;
            }
            default:
                break;
        }
    }

    if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
        if (un->op == Frontend::TokenType::BANG || un->op == Frontend::TokenType::NOT) return "bool";
        if (un->op == Frontend::TokenType::MINUS || un->op == Frontend::TokenType::TILDE) {
            return infer_expression_type(un->right, var_types);
        }
    }

    if (auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr)) {
        if (auto callee_var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(call->callee)) {
            if (callee_var->name == "len" || callee_var->name == "str_len") return "int";
            if (callee_var->name == "parse_int" || callee_var->name == "to_int") return "int";
            if (callee_var->name == "to_string" || callee_var->name == "to_str") return "str";
            if (callee_var->name == "parse_bool") return "bool";
            if (callee_var->name == "parse_float") return "float";
        }
        if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(call->callee)) {
            if (member->name == "length" || member->name == "len" || member->name == "count") return "int";
            if (member->name == "to_string") return "str";
            if (member->name == "is_valid" || member->name == "is_empty" ||
                member->name == "starts_with" || member->name == "ends_with" ||
                member->name == "contains" || member->name == "equals") return "bool";
        }
    }

    return "";
}

void find_param_uses(const std::string& param,
                     const std::shared_ptr<Frontend::AST::Expression>& expr,
                     std::string& inferred) {
    if (!expr || !inferred.empty()) return;

    if (auto cast_expr = std::dynamic_pointer_cast<Frontend::AST::CastExpr>(expr)) {
        if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(cast_expr->expression)) {
            if (var->name == param && cast_expr->targetType) {
                inferred = format_type(cast_expr->targetType);
                return;
            }
        }
    }

    if (auto bin = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(expr)) {
        if (bin->op == Frontend::TokenType::MODULUS ||
            bin->op == Frontend::TokenType::AMPERSAND ||
            bin->op == Frontend::TokenType::PIPE ||
            bin->op == Frontend::TokenType::CARET ||
            bin->op == Frontend::TokenType::LESS_LESS ||
            bin->op == Frontend::TokenType::GREATER_GREATER) {
            if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->left)) {
                if (var->name == param) { inferred = "int"; return; }
            }
            if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->right)) {
                if (var->name == param) { inferred = "int"; return; }
            }
        }
        if (bin->op == Frontend::TokenType::STAR || bin->op == Frontend::TokenType::SLASH ||
            bin->op == Frontend::TokenType::MINUS) {
            auto is_int_lit = [](const std::shared_ptr<Frontend::AST::Expression>& e) {
                if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(e)) {
                    return lit->literalType == Frontend::TokenType::INT_LITERAL || lit->literalType == Frontend::TokenType::HEX_LITERAL;
                }
                return false;
            };
            if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->left)) {
                if (var->name == param && is_int_lit(bin->right)) { inferred = "int"; return; }
            }
            if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->right)) {
                if (var->name == param && is_int_lit(bin->left)) { inferred = "int"; return; }
            }
        }
        find_param_uses(param, bin->left, inferred);
        find_param_uses(param, bin->right, inferred);
        return;
    }

    if (auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr)) {
        find_param_uses(param, call->callee, inferred);
        for (const auto& arg : call->arguments) {
            find_param_uses(param, arg, inferred);
        }
        return;
    }

    if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
        if (un->op == Frontend::TokenType::TILDE) {
            if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(un->right)) {
                if (var->name == param) { inferred = "int"; return; }
            }
        }
        find_param_uses(param, un->right, inferred);
        return;
    }

    if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(expr)) {
        if (auto var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(member->object)) {
            if (var->name == param) {
                if (member->name == "length" || member->name == "starts_with" ||
                    member->name == "ends_with" || member->name == "contains") {
                    inferred = "str";
                    return;
                }
            }
        }
        find_param_uses(param, member->object, inferred);
        return;
    }
}

void find_param_uses_in_stmt(const std::string& param,
                             const std::shared_ptr<Frontend::AST::Statement>& stmt,
                             std::string& inferred) {
    if (!stmt || !inferred.empty()) return;
    if (auto expr_stmt = std::dynamic_pointer_cast<Frontend::AST::ExprStatement>(stmt)) {
        find_param_uses(param, expr_stmt->expression, inferred);
        return;
    }
    if (auto ret_stmt = std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(stmt)) {
        find_param_uses(param, ret_stmt->value, inferred);
        return;
    }
    if (auto var_decl = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(stmt)) {
        find_param_uses(param, var_decl->initializer, inferred);
        return;
    }
    if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(stmt)) {
        for (const auto& s : block->statements) {
            find_param_uses_in_stmt(param, s, inferred);
            if (!inferred.empty()) return;
        }
        return;
    }
    if (auto if_stmt = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(stmt)) {
        find_param_uses(param, if_stmt->condition, inferred);
        find_param_uses_in_stmt(param, if_stmt->thenBranch, inferred);
        find_param_uses_in_stmt(param, if_stmt->elseBranch, inferred);
        return;
    }
    if (auto while_stmt = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(stmt)) {
        find_param_uses(param, while_stmt->condition, inferred);
        find_param_uses_in_stmt(param, while_stmt->body, inferred);
        return;
    }
    if (auto for_stmt = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(stmt)) {
        find_param_uses_in_stmt(param, for_stmt->initializer, inferred);
        find_param_uses(param, for_stmt->condition, inferred);
        find_param_uses(param, for_stmt->increment, inferred);
        find_param_uses_in_stmt(param, for_stmt->body, inferred);
        return;
    }
    if (auto iter_stmt = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(stmt)) {
        find_param_uses(param, iter_stmt->iterable, inferred);
        find_param_uses_in_stmt(param, iter_stmt->body, inferred);
        return;
    }
    if (auto unsafe_stmt = std::dynamic_pointer_cast<Frontend::AST::UnsafeStatement>(stmt)) {
        find_param_uses_in_stmt(param, unsafe_stmt->body, inferred);
        return;
    }
}


void collect_declarations(const std::shared_ptr<Frontend::AST::Statement>& stmt, AstDeclarations& decls) {
    if (!stmt) return;
    if (auto vd = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(stmt)) {
        decls.vars_by_line[vd->line].push_back(vd);
        return;
    }
    if (auto fd = std::dynamic_pointer_cast<Frontend::AST::FunctionDeclaration>(stmt)) {
        decls.funcs_by_line[fd->line].push_back(fd);
        if (fd->body) {
            for (const auto& s : fd->body->statements) {
                collect_declarations(s, decls);
            }
        }
        return;
    }
    if (auto frame = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(stmt)) {
        if (frame->init) {
            decls.methods_by_line[frame->init->line].push_back(frame->init);
            if (frame->init->body) {
                for (const auto& s : frame->init->body->statements) {
                    collect_declarations(s, decls);
                }
            }
        }
        if (frame->deinit) {
            decls.methods_by_line[frame->deinit->line].push_back(frame->deinit);
            if (frame->deinit->body) {
                for (const auto& s : frame->deinit->body->statements) {
                    collect_declarations(s, decls);
                }
            }
        }
        for (const auto& m : frame->methods) {
            if (m) {
                decls.methods_by_line[m->line].push_back(m);
                if (m->body) {
                    for (const auto& s : m->body->statements) {
                        collect_declarations(s, decls);
                    }
                }
            }
        }
        return;
    }
    if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(stmt)) {
        for (const auto& s : block->statements) {
            collect_declarations(s, decls);
        }
        return;
    }
    if (auto if_stmt = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(stmt)) {
        collect_declarations(if_stmt->thenBranch, decls);
        collect_declarations(if_stmt->elseBranch, decls);
        return;
    }
    if (auto while_stmt = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(stmt)) {
        collect_declarations(while_stmt->body, decls);
        return;
    }
    if (auto for_stmt = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(stmt)) {
        collect_declarations(for_stmt->initializer, decls);
        collect_declarations(for_stmt->body, decls);
        return;
    }
    if (auto iter_stmt = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(stmt)) {
        collect_declarations(iter_stmt->body, decls);
        return;
    }
    if (auto unsafe_stmt = std::dynamic_pointer_cast<Frontend::AST::UnsafeStatement>(stmt)) {
        collect_declarations(unsafe_stmt->body, decls);
        return;
    }
}

bool replace_var_annotation(std::string& line, const std::string& var_name, const std::string& old_type, const std::string& new_type) {
    bool in_str = false;
    char quote = 0;
    int interp_depth = 0;
    size_t i = 0;
    while (i < line.length()) {
        if (in_str) {
            if (line[i] == '\\' && i + 1 < line.length()) { i += 2; continue; }
            if (line[i] == quote && interp_depth == 0) { in_str = false; i++; continue; }
            if (line[i] == '{') { interp_depth++; i++; continue; }
            if (line[i] == '}' && interp_depth > 0) { interp_depth--; i++; continue; }
            i++;
            continue;
        } else {
            if (line[i] == '"' || line[i] == '\'') { in_str = true; quote = line[i]; interp_depth = 0; i++; continue; }
            if (line[i] == '/' && i + 1 < line.length() && line[i + 1] == '/') break;
        }

        if (line.compare(i, var_name.length(), var_name) == 0) {
            bool left_boundary = (i == 0 || (!isalnum(static_cast<unsigned char>(line[i - 1])) && line[i - 1] != '_'));
            bool right_boundary = (i + var_name.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + var_name.length()])) && line[i + var_name.length()] != '_'));
            if (left_boundary && right_boundary) {
                size_t p = i + var_name.length();
                while (p < line.length() && (line[p] == ' ' || line[p] == '\t')) p++;
                if (p < line.length() && line[p] == ':') {
                    p++;
                    while (p < line.length() && (line[p] == ' ' || line[p] == '\t')) p++;
                    if (p < line.length() && line.compare(p, old_type.length(), old_type) == 0) {
                        bool r_bound = (p + old_type.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[p + old_type.length()])) && line[p + old_type.length()] != '_'));
                        if (r_bound) {
                            line.replace(p, old_type.length(), new_type);
                            return true;
                        }
                    }
                }
            }
        }
        i++;
    }
    return false;
}

bool replace_return_type_annotation(std::string& line, const std::string& func_name, const std::string& old_type, const std::string& new_type) {
    bool in_str = false;
    char quote = 0;
    int interp_depth = 0;
    size_t i = 0;
    while (i < line.length()) {
        if (in_str) {
            if (line[i] == '\\' && i + 1 < line.length()) { i += 2; continue; }
            if (line[i] == quote && interp_depth == 0) { in_str = false; i++; continue; }
            if (line[i] == '{') { interp_depth++; i++; continue; }
            if (line[i] == '}' && interp_depth > 0) { interp_depth--; i++; continue; }
            i++;
            continue;
        } else {
            if (line[i] == '"' || line[i] == '\'') { in_str = true; quote = line[i]; interp_depth = 0; i++; continue; }
            if (line[i] == '/' && i + 1 < line.length() && line[i + 1] == '/') break;
        }

        if (line.compare(i, func_name.length(), func_name) == 0) {
            bool left_boundary = (i == 0 || (!isalnum(static_cast<unsigned char>(line[i - 1])) && line[i - 1] != '_'));
            bool right_boundary = (i + func_name.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + func_name.length()])) && line[i + func_name.length()] != '_'));
            if (left_boundary && right_boundary) {
                size_t p = line.find('(', i + func_name.length());
                if (p != std::string::npos) {
                    int depth = 0;
                    size_t close_paren = std::string::npos;
                    for (size_t k = p; k < line.length(); ++k) {
                        if (line[k] == '(') depth++;
                        else if (line[k] == ')') {
                            depth--;
                            if (depth == 0) { close_paren = k; break; }
                        }
                    }
                    if (close_paren != std::string::npos) {
                        size_t colon = close_paren + 1;
                        while (colon < line.length() && (line[colon] == ' ' || line[colon] == '\t')) colon++;
                        if (colon < line.length() && line[colon] == ':') {
                            size_t t_pos = colon + 1;
                            while (t_pos < line.length() && (line[t_pos] == ' ' || line[t_pos] == '\t')) t_pos++;
                            if (t_pos < line.length() && line.compare(t_pos, old_type.length(), old_type) == 0) {
                                bool r_bound = (t_pos + old_type.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[t_pos + old_type.length()])) && line[t_pos + old_type.length()] != '_'));
                                if (r_bound) {
                                    line.replace(t_pos, old_type.length(), new_type);
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
        i++;
    }
    return false;
}

bool insert_return_type_annotation(std::string& line, const std::string& func_name, const std::string& new_type) {
    bool in_str = false;
    char quote = 0;
    int interp_depth = 0;
    size_t i = 0;
    while (i < line.length()) {
        if (in_str) {
            if (line[i] == '\\' && i + 1 < line.length()) { i += 2; continue; }
            if (line[i] == quote && interp_depth == 0) { in_str = false; i++; continue; }
            if (line[i] == '{') { interp_depth++; i++; continue; }
            if (line[i] == '}' && interp_depth > 0) { interp_depth--; i++; continue; }
            i++;
            continue;
        } else {
            if (line[i] == '"' || line[i] == '\'') { in_str = true; quote = line[i]; interp_depth = 0; i++; continue; }
            if (line[i] == '/' && i + 1 < line.length() && line[i + 1] == '/') break;
        }

        if (line.compare(i, func_name.length(), func_name) == 0) {
            bool left_boundary = (i == 0 || (!isalnum(static_cast<unsigned char>(line[i - 1])) && line[i - 1] != '_'));
            bool right_boundary = (i + func_name.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + func_name.length()])) && line[i + func_name.length()] != '_'));
            if (left_boundary && right_boundary) {
                size_t p = line.find('(', i + func_name.length());
                if (p != std::string::npos) {
                    int depth = 0;
                    size_t close_paren = std::string::npos;
                    for (size_t k = p; k < line.length(); ++k) {
                        if (line[k] == '(') depth++;
                        else if (line[k] == ')') {
                            depth--;
                            if (depth == 0) { close_paren = k; break; }
                        }
                    }
                    if (close_paren != std::string::npos) {
                        size_t after_paren = close_paren + 1;
                        while (after_paren < line.length() && (line[after_paren] == ' ' || line[after_paren] == '\t')) after_paren++;
                        if (after_paren < line.length() && line[after_paren] != ':') {
                            line.insert(close_paren + 1, ": " + new_type);
                            return true;
                        }
                    }
                }
            }
        }
        i++;
    }
    return false;
}

struct VarMeta {
    int line = 0;
    bool is_list = false;
    bool is_fallible = false;
};

// AGENTS.md style/convention rules are opt-in warnings enabled with --style.
bool is_agents_style_rule(const std::string& rule) {
    static const std::unordered_set<std::string> rules = {
        "reserved-identifier",
        "this-forbidden",
        "prefer-val",
        "any-overuse",
        "module-stutter",
        "pub-var-constant",
        "var-export-alias",
        "magic-int-enums",
        "prefer-native-iter",
        "prefer-fallible-return",
        "untyped-domain-dict",
        "transitive-reexport-pollution",
        "stdlib-collection-type"
    };
    return rules.find(rule) != rules.end();
}

std::string normalize_module_token(const std::string& value) {
    std::string out;
    for (char c : value) {
        if (c == '_' || c == '-') continue;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

bool is_foundational_domain_type(const std::string& name) {
    static const std::unordered_set<std::string> names = {
        "Color", "Vec2", "Vec3", "Vec4", "Rect", "Duration", "Instant"
    };
    return names.find(name) != names.end();
}

bool is_len_expression(const std::shared_ptr<Frontend::AST::Expression>& expr) {
    auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr);
    if (!call || call->arguments.empty()) return false;
    if (auto callee = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(call->callee)) {
        return callee->name == "len" || callee->name == "str_len";
    }
    if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(call->callee)) {
        return member->name == "len" || member->name == "length";
    }
    return false;
}

bool match_len_condition(const std::shared_ptr<Frontend::AST::Expression>& cond, std::string& index_var) {
    auto bin = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(cond);
    if (!bin) return false;
    auto left_var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->left);
    auto right_var = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->right);
    bool left_less = (bin->op == Frontend::TokenType::LESS || bin->op == Frontend::TokenType::LESS_EQUAL);
    bool left_greater = (bin->op == Frontend::TokenType::GREATER || bin->op == Frontend::TokenType::GREATER_EQUAL);
    if (left_less && left_var && is_len_expression(bin->right)) {
        index_var = left_var->name;
        return true;
    }
    if (left_greater && right_var && is_len_expression(bin->left)) {
        index_var = right_var->name;
        return true;
    }
    return false;
}

bool expr_contains_index_of(const std::shared_ptr<Frontend::AST::Expression>& expr, const std::string& var);
bool stmt_contains_index_of(const std::shared_ptr<Frontend::AST::Statement>& stmt, const std::string& var);

bool expr_contains_index_of(const std::shared_ptr<Frontend::AST::Expression>& expr, const std::string& var) {
    if (!expr) return false;
    if (auto idx = std::dynamic_pointer_cast<Frontend::AST::IndexExpr>(expr)) {
        if (auto iv = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(idx->index)) {
            if (iv->name == var) return true;
        }
        return expr_contains_index_of(idx->object, var) || expr_contains_index_of(idx->index, var);
    }
    if (auto bin = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(expr)) {
        return expr_contains_index_of(bin->left, var) || expr_contains_index_of(bin->right, var);
    }
    if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
        return expr_contains_index_of(un->right, var);
    }
    if (auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr)) {
        if (expr_contains_index_of(call->callee, var)) return true;
        for (const auto& a : call->arguments) if (expr_contains_index_of(a, var)) return true;
        for (const auto& kv : call->namedArgs) if (expr_contains_index_of(kv.second, var)) return true;
        return false;
    }
    if (auto assign = std::dynamic_pointer_cast<Frontend::AST::AssignExpr>(expr)) {
        return expr_contains_index_of(assign->object, var) || expr_contains_index_of(assign->index, var) || expr_contains_index_of(assign->value, var);
    }
    if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(expr)) {
        return expr_contains_index_of(member->object, var);
    }
    if (auto grouping = std::dynamic_pointer_cast<Frontend::AST::GroupingExpr>(expr)) {
        return expr_contains_index_of(grouping->expression, var);
    }
    if (auto cast = std::dynamic_pointer_cast<Frontend::AST::CastExpr>(expr)) {
        return expr_contains_index_of(cast->expression, var);
    }
    if (auto list = std::dynamic_pointer_cast<Frontend::AST::ListExpr>(expr)) {
        for (const auto& e : list->elements) if (expr_contains_index_of(e, var)) return true;
        return false;
    }
    if (auto tuple = std::dynamic_pointer_cast<Frontend::AST::TupleExpr>(expr)) {
        for (const auto& e : tuple->elements) if (expr_contains_index_of(e, var)) return true;
        return false;
    }
    if (auto fallible = std::dynamic_pointer_cast<Frontend::AST::FallibleExpr>(expr)) {
        if (expr_contains_index_of(fallible->expression, var)) return true;
        return stmt_contains_index_of(fallible->elseHandler, var);
    }
    return false;
}

bool stmt_contains_index_of(const std::shared_ptr<Frontend::AST::Statement>& stmt, const std::string& var) {
    if (!stmt) return false;
    if (auto vd = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(stmt)) {
        return expr_contains_index_of(vd->initializer, var);
    }
    if (auto es = std::dynamic_pointer_cast<Frontend::AST::ExprStatement>(stmt)) {
        return expr_contains_index_of(es->expression, var);
    }
    if (auto ret = std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(stmt)) {
        return expr_contains_index_of(ret->value, var);
    }
    if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(stmt)) {
        for (const auto& s : block->statements) if (stmt_contains_index_of(s, var)) return true;
        return false;
    }
    if (auto ifs = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(stmt)) {
        return expr_contains_index_of(ifs->condition, var) || stmt_contains_index_of(ifs->thenBranch, var) || stmt_contains_index_of(ifs->elseBranch, var);
    }
    if (auto wh = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(stmt)) {
        return expr_contains_index_of(wh->condition, var) || stmt_contains_index_of(wh->body, var);
    }
    if (auto fs = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(stmt)) {
        return stmt_contains_index_of(fs->initializer, var) || expr_contains_index_of(fs->condition, var) ||
               expr_contains_index_of(fs->increment, var) || stmt_contains_index_of(fs->body, var);
    }
    if (auto it = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(stmt)) {
        return expr_contains_index_of(it->iterable, var) || stmt_contains_index_of(it->body, var);
    }
    if (auto unsafe = std::dynamic_pointer_cast<Frontend::AST::UnsafeStatement>(stmt)) {
        return stmt_contains_index_of(unsafe->body, var);
    }
    if (auto destr = std::dynamic_pointer_cast<Frontend::AST::DestructuringDeclaration>(stmt)) {
        return expr_contains_index_of(destr->initializer, var);
    }
    return false;
}

bool is_int_literal_expr(const std::shared_ptr<Frontend::AST::Expression>& expr) {
    if (!expr) return false;
    if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(expr)) {
        return lit->literalType == Frontend::TokenType::INT_LITERAL ||
               lit->literalType == Frontend::TokenType::HEX_LITERAL;
    }
    if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
        if (un->op == Frontend::TokenType::MINUS || un->op == Frontend::TokenType::PLUS) {
            return is_int_literal_expr(un->right);
        }
    }
    return false;
}

bool is_negative_one_literal(const std::shared_ptr<Frontend::AST::Expression>& expr) {
    if (!expr) return false;
    if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(expr)) {
        if (auto s = std::get_if<std::string>(&lit->value)) {
            return *s == "-1";
        }
        return false;
    }
    if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
        if (un->op == Frontend::TokenType::MINUS) {
            if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(un->right)) {
                if (auto s = std::get_if<std::string>(&lit->value)) {
                    return *s == "1";
                }
            }
        }
    }
    return false;
}

class LintVisitor {
public:
    std::string filename;
    std::vector<LintDiagnostic> diagnostics;

    // Scope stack for variables and shadowing detection
    std::vector<std::unordered_map<std::string, VarMeta>> scope_stack;

    // Known fallible functions
    std::unordered_set<std::string> fallible_functions;

    bool in_trait = false;
    bool is_runtime_bridge = false;
    bool style_rules = false;
    std::vector<std::string> module_prefixes;

    // Assigned variable names for the current function/module scope (for prefer-val)
    std::unordered_set<std::string> module_assigned;
    std::vector<std::unordered_set<std::string>> assigned_stack;

    void push_scope() {
        scope_stack.emplace_back();
    }

    void pop_scope() {
        if (!scope_stack.empty()) {
            scope_stack.pop_back();
        }
    }

    int find_in_outer_scopes(const std::string& name) const {
        if (scope_stack.size() <= 1) return 0;
        for (int i = static_cast<int>(scope_stack.size()) - 2; i >= 0; --i) {
            auto it = scope_stack[i].find(name);
            if (it != scope_stack[i].end()) {
                return it->second.line;
            }
        }
        return 0;
    }

    bool is_known_list_var(const std::string& name) const {
        for (int i = static_cast<int>(scope_stack.size()) - 1; i >= 0; --i) {
            auto it = scope_stack[i].find(name);
            if (it != scope_stack[i].end()) {
                return it->second.is_list;
            }
        }
        return false;
    }

    void add_diag(int line, int col, const std::string& rule, const std::string& message, const std::string& help = "", const std::string& severity = "warning") {
        std::string final_severity = severity;
        if (is_agents_style_rule(rule)) {
            if (!style_rules) return;
            final_severity = "warning"; // AGENTS.md style checks are optional warnings
        }
        diagnostics.push_back({filename, line, col, final_severity, rule, message, help});
    }

    void init_module_prefixes() {
        module_prefixes.clear();
        auto add_prefix = [&](const std::string& raw) {
            std::string norm = normalize_module_token(raw);
            if (norm.size() < 3) return;
            static const std::unordered_set<std::string> generic = {
                "std", "src", "source", "tests", "test", "tmp", "temp", "main", "index", "lib",
                "users", "appdata", "local", "project", "projects", "limitless", "bin", "build"
            };
            if (generic.find(norm) != generic.end()) return;
            if (std::find(module_prefixes.begin(), module_prefixes.end(), norm) == module_prefixes.end()) {
                module_prefixes.push_back(norm);
            }
        };
        try {
            fs::path p(filename);
            std::string stem = p.stem().string();
            add_prefix(stem);
            std::string parent = p.parent_path().filename().string();
            bool parent_is_lower = !parent.empty();
            for (char c : parent) {
                if (!(c == '_' || c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))) {
                    parent_is_lower = false;
                    break;
                }
            }
            if (parent_is_lower) add_prefix(parent);
        } catch (...) {}
    }

    void check_module_stutter(const std::string& name, int line, const std::string& kind) {
        if (!style_rules || name.empty()) return;
        std::string lower = normalize_module_token(name);
        for (const auto& prefix : module_prefixes) {
            if (lower.size() <= prefix.size()) continue;
            if (lower.compare(0, prefix.size(), prefix) != 0) continue;
            size_t idx = prefix.size();
            if (idx < name.size()) {
                char next = name[idx];
                if ((next >= 'A' && next <= 'Z') || next == '_') {
                    add_diag(line, 1, "module-stutter",
                             kind + " '" + name + "' repeats the module name '" + prefix + "'",
                             "drop the module prefix and use a clean name; consumers already qualify imports (AGENTS.md)");
                    return;
                }
            }
        }
    }

    void check_untyped_dict_type(const std::shared_ptr<Frontend::AST::TypeAnnotation>& type, int line, const std::string& subject) {
        if (!style_rules || !type || !type->isDict) return;
        if (format_type(type->keyType) == "str" && format_type(type->valueType) == "any") {
            add_diag(line, 1, "untyped-domain-dict",
                     subject + " uses untyped dictionary type '{str: any}'",
                     "define a frame or named record for structured data instead of '{str: any}' (AGENTS.md)");
        }
    }

    void visit_program(const std::shared_ptr<Frontend::AST::Program>& program) {
        if (!program) return;

        is_runtime_bridge = (filename.find("internal") != std::string::npos ||
                             filename.find("resource") != std::string::npos ||
                             filename.find("gg") != std::string::npos);

        if (style_rules) init_module_prefixes();

        push_scope();

        // 1. First pass: record imports and declarations
        struct ImportInfo {
            std::string symbol_name;
            int line = 0;
        };
        std::vector<ImportInfo> imports;
        std::unordered_set<std::string> imported_aliases;

        for (const auto& stmt : program->statements) {
            if (auto imp = std::dynamic_pointer_cast<Frontend::AST::ImportStatement>(stmt)) {
                if (imp->visibility == Frontend::AST::VisibilityLevel::Public) {
                    if (style_rules && imp->filter.has_value() &&
                        imp->filter.value().type == Frontend::AST::ImportFilterType::Show) {
                        for (const auto& id : imp->filter.value().identifiers) {
                            if (is_foundational_domain_type(id)) {
                                add_diag(imp->line, 1, "transitive-reexport-pollution",
                                         "Public import re-exports foundational type '" + id + "'",
                                         "do not re-export std.color/std.math/std.time types from client modules; let consumers import the defining module (AGENTS.md)");
                            }
                        }
                        for (const auto& rename_pair : imp->filter.value().renames) {
                            if (is_foundational_domain_type(rename_pair.second)) {
                                add_diag(imp->line, 1, "transitive-reexport-pollution",
                                         "Public import re-exports foundational type '" + rename_pair.second + "'",
                                         "do not re-export std.color/std.math/std.time types from client modules; let consumers import the defining module (AGENTS.md)");
                            }
                        }
                    }
                    continue; // Re-exported symbols via pub import are exported for consumers
                }
                if (imp->alias.has_value() && !imp->alias.value().empty()) {
                    imports.push_back({imp->alias.value(), imp->line});
                    imported_aliases.insert(imp->alias.value());
                } else if (imp->filter.has_value() && !imp->filter.value().identifiers.empty()) {
                    for (const auto& id : imp->filter.value().identifiers) {
                        imports.push_back({id, imp->line});
                    }
                } else {
                    std::string mod = imp->modulePath;
                    size_t dot = mod.rfind('.');
                    std::string sym = (dot != std::string::npos) ? mod.substr(dot + 1) : mod;
                    imports.push_back({sym, imp->line});
                    imported_aliases.insert(sym);
                }
            } else if (auto func = std::dynamic_pointer_cast<Frontend::AST::FunctionDeclaration>(stmt)) {
                if (func->canFail) {
                    fallible_functions.insert(func->name);
                }
            } else if (auto frame = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(stmt)) {
                for (const auto& m : frame->methods) {
                    if (m && m->returnType && m->returnType->isFallible) {
                        fallible_functions.insert(frame->name + "." + m->name);
                        fallible_functions.insert(m->name);
                    }
                }
            }
        }

        // Collect all referenced symbols across whole program for unused-import check
        std::unordered_set<std::string> all_referenced;
        bool has_frame_embeds = false;
        for (const auto& stmt : program->statements) {
            collect_referenced_vars(stmt, all_referenced, &module_assigned);
            if (auto frame = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(stmt)) {
                if (!frame->embeds.empty()) {
                    has_frame_embeds = true;
                }
            }
        }

        if (style_rules) {
            std::vector<std::pair<std::string, int>> int_constants;
            for (const auto& stmt : program->statements) {
                if (auto frame = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(stmt)) {
                    if (!frame->isGenerated) check_module_stutter(frame->name, frame->line, "Frame");
                } else if (auto en = std::dynamic_pointer_cast<Frontend::AST::EnumDeclaration>(stmt)) {
                    check_module_stutter(en->name, en->line, "Enum");
                } else if (auto tr = std::dynamic_pointer_cast<Frontend::AST::TraitDeclaration>(stmt)) {
                    if (!tr->isGenerated) check_module_stutter(tr->name, tr->line, "Trait");
                } else if (auto td = std::dynamic_pointer_cast<Frontend::AST::TypeDeclaration>(stmt)) {
                    check_module_stutter(td->name, td->line, "Type");
                    if (td->name == "List" || td->name == "Dict" || td->name == "Array") {
                        add_diag(td->line, 1, "stdlib-collection-type",
                                 "Type alias '" + td->name + "' shadows a built-in compiler collection type",
                                 "do not define replacement types for List/Dict/Array; use the built-in collection types (AGENTS.md)");
                    }
                } else if (auto mx = std::dynamic_pointer_cast<Frontend::AST::MixinDeclaration>(stmt)) {
                    check_module_stutter(mx->name, mx->line, "Mixin");
                } else if (auto vd = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(stmt)) {
                    if (!vd->isConst && vd->name.size() > 1 && is_all_caps(vd->name)) {
                        add_diag(vd->line, 1, "pub-var-constant",
                                 "Module constant '" + vd->name + "' is declared with mutable 'var'",
                                 "use 'const' (or 'pub const' when exported) for immutable module constants (AGENTS.md)");
                    }
                    if (vd->visibility == Frontend::AST::VisibilityLevel::Public && vd->initializer) {
                        if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(vd->initializer)) {
                            if (auto obj = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(member->object)) {
                                if (imported_aliases.find(obj->name) != imported_aliases.end()) {
                                    add_diag(vd->line, 1, "var-export-alias",
                                             "Public 'var' re-exports '" + member->name + "' from module '" + obj->name + "'",
                                             "import the symbol in consumers instead of re-exporting it with a var alias; aliases break type resolution (AGENTS.md)");
                                }
                            }
                        }
                    }
                    if (vd->isConst && vd->initializer && is_int_literal_expr(vd->initializer)) {
                        int_constants.emplace_back(vd->name, vd->line);
                    }
                }
            }
            if (int_constants.size() >= 2) {
                bool any_used = false;
                for (const auto& c : int_constants) {
                    if (all_referenced.find(c.first) != all_referenced.end()) {
                        any_used = true;
                        break;
                    }
                }
                if (any_used) {
                    for (const auto& c : int_constants) {
                        add_diag(c.second, 1, "magic-int-enums",
                                 "Integer constant '" + c.first + "' is part of a constant group used as state values",
                                 "represent states, modes, tags, or roles with an 'enum' and exhaustive 'match' (AGENTS.md)");
                    }
                }
            }
        }

        for (const auto& imp : imports) {
            if (has_frame_embeds && (imp.symbol_name == "math" || imp.symbol_name == "color" || imp.symbol_name == "transform")) {
                continue; // Promoted methods from embedded frames (e.g. Vec2, Rect, Node) require modules in enclosing scope
            }
            if (all_referenced.find(imp.symbol_name) == all_referenced.end()) {
                add_diag(imp.line, 1, "unused-import",
                         "Imported module/symbol '" + imp.symbol_name + "' is never referenced",
                         "remove this unused import to keep the namespace clean and improve build times");
            }
        }

        // 2. Second pass: visit all statements with full checking
        for (const auto& stmt : program->statements) {
            visit_statement(stmt);
        }

        pop_scope();
    }

    void visit_block(const std::shared_ptr<Frontend::AST::BlockStatement>& block) {
        if (!block) return;

        push_scope();

        bool terminated = false;
        int term_line = 0;

        for (size_t i = 0; i < block->statements.size(); ++i) {
            const auto& stmt = block->statements[i];
            if (terminated) {
                add_diag(stmt->line, 1, "dead-code",
                         "Unreachable code detected after statement on line " + std::to_string(term_line),
                         "this statement will never execute; remove it or adjust control flow logic");
                break;
            }

            visit_statement(stmt);

            if (std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(stmt) ||
                std::dynamic_pointer_cast<Frontend::AST::BreakStatement>(stmt) ||
                std::dynamic_pointer_cast<Frontend::AST::ContinueStatement>(stmt)) {
                terminated = true;
                term_line = stmt->line;
            }
        }

        pop_scope();
    }

    void visit_statement(const std::shared_ptr<Frontend::AST::Statement>& stmt) {
        if (!stmt) return;

        if (auto func = std::dynamic_pointer_cast<Frontend::AST::FunctionDeclaration>(stmt)) {
            if (is_reserved_keyword(func->name)) {
                add_diag(func->line, 1, "reserved-identifier",
                         "'" + func->name + "' is a reserved language keyword and cannot be used as a function name",
                         "choose an alternative function name that does not conflict with language keywords (AGENTS.md)");
            }

            if (!is_snake_case(func->name) && !is_pascal_case(func->name) && func->name != "init" && func->name != "deinit") {
                add_diag(func->line, 1, "naming-convention",
                         "Function '" + func->name + "' should be snake_case or PascalCase (e.g. '" + to_snake_case(func->name) + "')",
                         "rename function to follow standard Lymar naming conventions");
            }

            push_scope();

            for (const auto& [param, type] : func->params) {
                if (is_reserved_keyword(param)) {
                    add_diag(func->line, 1, "reserved-identifier",
                             "Parameter '" + param + "' is a reserved language keyword",
                             "rename parameter to avoid shadowing language keyword (AGENTS.md)");
                }
                if (!param.empty() && param[0] != '_' && !is_snake_case(param)) {
                    add_diag(func->line, 1, "naming-convention",
                             "Parameter '" + param + "' should be snake_case",
                             "rename parameter to follow snake_case (e.g. '" + to_snake_case(param) + "')");
                }
                if (!in_trait && !is_runtime_bridge && type && format_type(type) == "any") {
                    add_diag(func->line, 1, "any-overuse",
                             "Parameter '" + param + "' uses dynamic 'any' type",
                             "prefer a concrete type (e.g. 'int', 'str') or trait contract to enable static safety");
                }
                check_untyped_dict_type(type, func->line, "Parameter '" + param + "'");
                VarMeta meta;
                meta.line = func->line;
                meta.is_list = (type && type->isList);
                scope_stack.back()[param] = meta;
            }

            if (!in_trait && !is_runtime_bridge && func->returnType.has_value() && func->returnType.value() && format_type(func->returnType.value()) == "any") {
                add_diag(func->line, 1, "any-overuse",
                         "Function '" + func->name + "' has return type 'any'",
                         "prefer concrete return type or trait for static verification");
            }
            if (func->returnType.has_value()) {
                check_untyped_dict_type(func->returnType.value(), func->line, "Return type of '" + func->name + "'");
            }
            if (style_rules && func->body && func->returnType.has_value() && func->returnType.value() &&
                !func->canFail && format_type(func->returnType.value()) == "int") {
                std::vector<std::shared_ptr<Frontend::AST::ReturnStatement>> returns;
                collect_return_statements(func->body, returns);
                for (const auto& ret : returns) {
                    if (is_negative_one_literal(ret->value)) {
                        add_diag(ret->line, 1, "prefer-fallible-return",
                                 "Function '" + func->name + "' returns -1 to signal failure",
                                 "use a fallible return type (int?) or option type instead of a sentinel value (AGENTS.md)");
                    }
                }
            }

            std::unordered_set<std::string> func_assigned;
            if (func->body) {
                std::unordered_set<std::string> used_names;
                collect_referenced_vars(func->body, used_names, &func_assigned);

                for (const auto& s : func->body->statements) {
                    if (auto vd = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(s)) {
                        if (!vd->name.empty() && vd->name[0] != '_' && used_names.find(vd->name) == used_names.end()) {
                            add_diag(vd->line, 1, "unused-var",
                                     "Variable '" + vd->name + "' is declared but never read",
                                     "if this variable is intentionally unused, prefix its name with '_' (e.g. '_" + vd->name + "')");
                        }
                    }
                }
            }

            assigned_stack.push_back(std::move(func_assigned));
            visit_block(func->body);
            assigned_stack.pop_back();
            pop_scope();
            return;
        }

        if (auto frame = std::dynamic_pointer_cast<Frontend::AST::FrameDeclaration>(stmt)) {
            if (is_reserved_keyword(frame->name)) {
                add_diag(frame->line, 1, "reserved-identifier",
                         "'" + frame->name + "' is a reserved language keyword and cannot be used as a frame name",
                         "rename frame to an identifier that does not conflict with reserved keywords");
            }

            if (!is_pascal_case(frame->name)) {
                add_diag(frame->line, 1, "naming-convention",
                         "Frame '" + frame->name + "' should be PascalCase (e.g. '" + to_pascal_case(frame->name) + "')",
                         "rename frame to follow PascalCase convention");
            }

            for (const auto& field : frame->fields) {
                if (field && !field->name.empty()) {
                    if (is_reserved_keyword(field->name)) {
                        add_diag(field->line, 1, "reserved-identifier",
                                 "Frame field '" + field->name + "' is a reserved keyword",
                                 "rename field to avoid reserved keyword collision (AGENTS.md)");
                    }
                    if (!is_snake_case(field->name) && !is_all_caps(field->name)) {
                        add_diag(field->line, 1, "naming-convention",
                                 "Frame field '" + field->name + "' should be snake_case",
                                 "rename field to follow snake_case convention");
                    }
                    check_untyped_dict_type(field->type, field->line, "Frame field '" + field->name + "'");
                }
            }

            if (frame->init) visit_method(frame->init);
            if (frame->deinit) visit_method(frame->deinit);
            for (const auto& m : frame->methods) visit_method(m);
            return;
        }

        if (auto trait = std::dynamic_pointer_cast<Frontend::AST::TraitDeclaration>(stmt)) {
            if (is_reserved_keyword(trait->name)) {
                add_diag(trait->line, 1, "reserved-identifier",
                         "'" + trait->name + "' is a reserved keyword and cannot be used as a trait name",
                         "rename trait to avoid keyword collision");
            }

            if (!is_pascal_case(trait->name)) {
                add_diag(trait->line, 1, "naming-convention",
                         "Trait '" + trait->name + "' should be PascalCase (e.g. '" + to_pascal_case(trait->name) + "')",
                         "rename trait to follow PascalCase convention");
            }

            bool prev_in_trait = in_trait;
            in_trait = true;
            for (const auto& m : trait->methods) {
                visit_statement(m);
            }
            in_trait = prev_in_trait;
            return;
        }

        if (auto var_decl = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(stmt)) {
            if (is_reserved_keyword(var_decl->name)) {
                add_diag(var_decl->line, 1, "reserved-identifier",
                         "Variable '" + var_decl->name + "' is a reserved language keyword",
                         "rename variable to avoid keyword collision (AGENTS.md)");
            }

            if (var_decl->name == "this") {
                add_diag(var_decl->line, 1, "this-forbidden",
                         "Use of 'this' is forbidden in Lymar",
                         "in Lymar, 'self' is the canonical instance reference; replace 'this' with 'self' (AGENTS.md)");
            }

            // prefer-val: warn when a 'var' binding is never reassigned
            if (!var_decl->isConst && !var_decl->gpuShared && !var_decl->name.empty() && var_decl->name[0] != '_') {
                const std::unordered_set<std::string>& assigned_set =
                    assigned_stack.empty() ? module_assigned : assigned_stack.back();
                if (assigned_set.find(var_decl->name) == assigned_set.end()) {
                    add_diag(var_decl->line, 1, "prefer-val",
                             "Variable '" + var_decl->name + "' is declared with 'var' but never reassigned",
                             "use 'val' instead of 'var' for immutable locals (AGENTS.md)",
                             "error");
                }
            }

            if (!var_decl->name.empty() && !is_snake_case(var_decl->name) && !is_all_caps(var_decl->name)) {
                add_diag(var_decl->line, 1, "naming-convention",
                         "Variable '" + var_decl->name + "' should be snake_case",
                         "rename variable to follow snake_case convention");
            }

            int outer_line = find_in_outer_scopes(var_decl->name);
            if (outer_line > 0) {
                add_diag(var_decl->line, 1, "variable-shadowing",
                         "Variable '" + var_decl->name + "' shadows variable declared on line " + std::to_string(outer_line),
                         "consider renaming the inner variable to avoid unintended shadowing and confusion");
            }

            if (!is_runtime_bridge && var_decl->type.has_value() && var_decl->type.value() && format_type(var_decl->type.value()) == "any") {
                add_diag(var_decl->line, 1, "any-overuse",
                         "Explicit 'any' dynamic type annotation on variable '" + var_decl->name + "'",
                         "prefer concrete type or trait contract to enable compiler optimizations and checks");
            }
            if (var_decl->type.has_value()) {
                check_untyped_dict_type(var_decl->type.value(), var_decl->line, "Variable '" + var_decl->name + "'");
            }

            VarMeta meta;
            meta.line = var_decl->line;
            meta.is_list = (var_decl->type.has_value() && var_decl->type.value() && var_decl->type.value()->isList);
            if (std::dynamic_pointer_cast<Frontend::AST::ListExpr>(var_decl->initializer)) {
                meta.is_list = true;
            }

            if (!scope_stack.empty()) {
                scope_stack.back()[var_decl->name] = meta;
            }

            visit_expression(var_decl->initializer);
            return;
        }

        if (auto if_stmt = std::dynamic_pointer_cast<Frontend::AST::IfStatement>(stmt)) {
            if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(if_stmt->condition)) {
                if (std::holds_alternative<bool>(lit->value)) {
                    bool val = std::get<bool>(lit->value);
                    add_diag(if_stmt->line, 1, "constant-condition",
                             std::string("Condition is always ") + (val ? "true" : "false") + "; branch outcome is fixed at compile time",
                             val ? "if-condition is redundant; remove check or simplify" : "if-branch is dead code; remove it");
                }
            }

            visit_expression(if_stmt->condition);

            if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(if_stmt->thenBranch)) {
                if (block->statements.empty()) {
                    add_diag(if_stmt->line, 1, "empty-block",
                             "Empty 'if' branch contains no statements",
                             "remove the empty branch or add implementation logic");
                }
            }
            visit_statement(if_stmt->thenBranch);
            visit_statement(if_stmt->elseBranch);
            return;
        }

                if (auto while_stmt = std::dynamic_pointer_cast<Frontend::AST::WhileStatement>(stmt)) {
            if (style_rules) {
                std::string index_var;
                if (match_len_condition(while_stmt->condition, index_var) &&
                    stmt_contains_index_of(while_stmt->body, index_var)) {
                    add_diag(while_stmt->line, 1, "prefer-native-iter",
                             "Manual index loop over a collection; use native 'iter' instead of while + index",
                             "iterate the collection directly with 'iter (item in collection)' (AGENTS.md)");
                }
            }

            if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(while_stmt->condition)) {
                if (std::holds_alternative<bool>(lit->value)) {
                    bool val = std::get<bool>(lit->value);
                    if (!val) {
                        add_diag(while_stmt->line, 1, "constant-condition",
                                 "'while (false)' loop body will never execute",
                                 "remove loop or adjust condition");
                    }
                }
            }

            visit_expression(while_stmt->condition);
            if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(while_stmt->body)) {
                if (block->statements.empty()) {
                    add_diag(while_stmt->line, 1, "empty-block",
                             "Empty 'while' loop body",
                             "remove loop or add implementation body");
                }
            }
            visit_statement(while_stmt->body);
            return;
        }

        if (auto for_stmt = std::dynamic_pointer_cast<Frontend::AST::ForStatement>(stmt)) {
            if (style_rules) {
                std::string index_var;
                if (match_len_condition(for_stmt->condition, index_var) &&
                    stmt_contains_index_of(for_stmt->body, index_var)) {
                    add_diag(for_stmt->line, 1, "prefer-native-iter",
                             "Manual index loop over a collection; use native 'iter' instead of for + index",
                             "iterate the collection directly with 'iter (item in collection)' (AGENTS.md)");
                }
            }
            push_scope();
            visit_statement(for_stmt->initializer);
            visit_expression(for_stmt->condition);
            visit_expression(for_stmt->increment);
            if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(for_stmt->body)) {
                if (block->statements.empty()) {
                    add_diag(for_stmt->line, 1, "empty-block",
                             "Empty 'for' loop body",
                             "remove loop or add loop body statements");
                }
            }
            visit_statement(for_stmt->body);
            pop_scope();
            return;
        }

        if (auto iter_stmt = std::dynamic_pointer_cast<Frontend::AST::IterStatement>(stmt)) {
            push_scope();
            for (const auto& v : iter_stmt->loopVars) {
                if (is_reserved_keyword(v)) {
                    add_diag(iter_stmt->line, 1, "reserved-identifier",
                             "Loop variable '" + v + "' is a reserved language keyword",
                             "rename loop variable to avoid keyword collision (AGENTS.md)");
                }
                int outer_line = find_in_outer_scopes(v);
                if (outer_line > 0) {
                    add_diag(iter_stmt->line, 1, "variable-shadowing",
                             "Iteration variable '" + v + "' shadows variable declared on line " + std::to_string(outer_line),
                             "rename iteration variable to avoid shadowing");
                }
                VarMeta meta;
                meta.line = iter_stmt->line;
                scope_stack.back()[v] = meta;
            }

            visit_expression(iter_stmt->iterable);
            if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(iter_stmt->body)) {
                if (block->statements.empty()) {
                    add_diag(iter_stmt->line, 1, "empty-block",
                             "Empty 'iter' loop body",
                             "remove loop or add loop body statements");
                }
            }
            visit_statement(iter_stmt->body);
            pop_scope();
            return;
        }

        if (auto block = std::dynamic_pointer_cast<Frontend::AST::BlockStatement>(stmt)) {
            visit_block(block);
            return;
        }

        if (auto ret = std::dynamic_pointer_cast<Frontend::AST::ReturnStatement>(stmt)) {
            visit_expression(ret->value);
            return;
        }

        if (auto expr_stmt = std::dynamic_pointer_cast<Frontend::AST::ExprStatement>(stmt)) {
            if (auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr_stmt->expression)) {
                if (auto var_callee = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(call->callee)) {
                    if (fallible_functions.find(var_callee->name) != fallible_functions.end()) {
                        add_diag(expr_stmt->line, 1, "unhandled-fallible",
                                 "Fallible call to '" + var_callee->name + "' result is discarded without handling",
                                 "handle the fallible result using '?' to propagate or '? else { ... }' for fallback");
                    }
                }
            }
            visit_expression(expr_stmt->expression);
            return;
        }
    }

    void visit_method(const std::shared_ptr<Frontend::AST::FrameMethod>& m) {
        if (!m) return;
        if (is_reserved_keyword(m->name)) {
            add_diag(m->line, 1, "reserved-identifier",
                     "Method name '" + m->name + "' is a reserved language keyword",
                     "rename method to an identifier that does not conflict with keywords");
        }
        if (!is_snake_case(m->name) && m->name != "init" && m->name != "deinit") {
            add_diag(m->line, 1, "naming-convention",
                     "Method '" + m->name + "' should be snake_case (e.g. '" + to_snake_case(m->name) + "')",
                     "rename method to follow snake_case convention");
        }
        push_scope();
        for (const auto& [param, type] : m->parameters) {
            if (is_reserved_keyword(param)) {
                add_diag(m->line, 1, "reserved-identifier",
                         "Parameter '" + param + "' is a reserved keyword",
                         "rename parameter to avoid keyword collision (AGENTS.md)");
            }
            VarMeta meta;
            meta.line = m->line;
            meta.is_list = (type && type->isList);
            scope_stack.back()[param] = meta;
        }
        std::unordered_set<std::string> method_assigned;
        std::unordered_set<std::string> dummy;
        if (m->body) collect_referenced_vars(m->body, dummy, &method_assigned);
        assigned_stack.push_back(std::move(method_assigned));
        visit_block(m->body);
        assigned_stack.pop_back();
        pop_scope();
    }

    void visit_expression(const std::shared_ptr<Frontend::AST::Expression>& expr) {
        if (!expr) return;

        if (auto var_expr = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(expr)) {
            if (var_expr->name == "this") {
                add_diag(var_expr->line, 1, "this-forbidden",
                         "Use of 'this' is forbidden in Lymar",
                         "in Lymar, 'self' is the canonical instance reference; replace 'this' with 'self' (AGENTS.md)");
            }
            return;
        }

        if (auto bin = std::dynamic_pointer_cast<Frontend::AST::BinaryExpr>(expr)) {
            // Self-comparison check (e.g., x == x, y != y)
            if (bin->op == Frontend::TokenType::EQUAL_EQUAL || bin->op == Frontend::TokenType::BANG_EQUAL ||
                bin->op == Frontend::TokenType::LESS || bin->op == Frontend::TokenType::GREATER ||
                bin->op == Frontend::TokenType::LESS_EQUAL || bin->op == Frontend::TokenType::GREATER_EQUAL) {
                auto l = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->left);
                auto r = std::dynamic_pointer_cast<Frontend::AST::VariableExpr>(bin->right);
                if (l && r && !l->name.empty() && l->name == r->name) {
                    add_diag(bin->line, 1, "self-comparison",
                             "Self-comparison detected: '" + l->name + "' compared to itself",
                             "comparing a variable to itself always evaluates to a constant; remove or fix comparison operand");
                }
            }

            // Redundant boolean comparison check (e.g., x == true)
            if (bin->op == Frontend::TokenType::EQUAL_EQUAL || bin->op == Frontend::TokenType::BANG_EQUAL) {
                auto check_bool = [&](const std::shared_ptr<Frontend::AST::Expression>& e) -> bool {
                    if (auto lit = std::dynamic_pointer_cast<Frontend::AST::LiteralExpr>(e)) {
                        return std::holds_alternative<bool>(lit->value);
                    }
                    return false;
                };

                if (check_bool(bin->left) || check_bool(bin->right)) {
                    add_diag(bin->line, 1, "redundant-bool",
                             "Redundant comparison with boolean literal",
                             "simplify expression by using the condition directly (e.g. 'if (cond)' instead of 'if (cond == true)')");
                }
            }

            visit_expression(bin->left);
            visit_expression(bin->right);
            return;
        }

        if (auto un = std::dynamic_pointer_cast<Frontend::AST::UnaryExpr>(expr)) {
            visit_expression(un->right);
            return;
        }

        if (auto call = std::dynamic_pointer_cast<Frontend::AST::CallExpr>(expr)) {
            visit_expression(call->callee);
            for (const auto& a : call->arguments) visit_expression(a);
            for (const auto& [k, v] : call->namedArgs) visit_expression(v);
            return;
        }

        if (auto assign = std::dynamic_pointer_cast<Frontend::AST::AssignExpr>(expr)) {
            visit_expression(assign->object);
            visit_expression(assign->index);
            visit_expression(assign->value);
            return;
        }

        if (auto member = std::dynamic_pointer_cast<Frontend::AST::MemberExpr>(expr)) {
            visit_expression(member->object);
            return;
        }

        if (auto idx = std::dynamic_pointer_cast<Frontend::AST::IndexExpr>(expr)) {
            visit_expression(idx->object);
            visit_expression(idx->index);
            return;
        }

        if (auto fallible = std::dynamic_pointer_cast<Frontend::AST::FallibleExpr>(expr)) {
            visit_expression(fallible->expression);
            visit_statement(fallible->elseHandler);
            return;
        }

        if (auto list_expr = std::dynamic_pointer_cast<Frontend::AST::ListExpr>(expr)) {
            for (const auto& el : list_expr->elements) visit_expression(el);
            return;
        }

        if (auto tuple_expr = std::dynamic_pointer_cast<Frontend::AST::TupleExpr>(expr)) {
            for (const auto& el : tuple_expr->elements) visit_expression(el);
            return;
        }

        if (auto dict_expr = std::dynamic_pointer_cast<Frontend::AST::DictExpr>(expr)) {
            for (const auto& el : dict_expr->entries) {
                visit_expression(el.first);
                visit_expression(el.second);
            }
            return;
        }

        if (auto cast_expr = std::dynamic_pointer_cast<Frontend::AST::CastExpr>(expr)) {
            visit_expression(cast_expr->expression);
            return;
        }
    }
};

void print_friendly_diagnostic(const LintDiagnostic& d, const std::vector<std::string>& file_lines, bool use_color) {
    std::string reset = use_color ? "\033[0m" : "";
    std::string bold = use_color ? "\033[1m" : "";
    std::string red = use_color ? "\033[1;31m" : "";
    std::string yellow = use_color ? "\033[1;33m" : "";
    std::string cyan = use_color ? "\033[1;36m" : "";
    std::string green = use_color ? "\033[1;32m" : "";
    std::string line_blue = use_color ? "\033[34m" : "";

    std::string sev_color = (d.severity == "error") ? red : yellow;

    std::cout << sev_color << d.severity << "[" << d.rule << "]" << reset
              << bold << ": " << d.message << reset << "\n";

    std::cout << cyan << "  --> " << reset << d.file << ":" << d.line << ":" << d.column << "\n";

    if (d.line > 0 && d.line <= static_cast<int>(file_lines.size())) {
        std::string line_str = std::to_string(d.line);
        std::string pad(line_str.size(), ' ');

        std::cout << line_blue << "   " << pad << "|\n" << reset;

        std::string code = file_lines[d.line - 1];
        while (!code.empty() && (code.back() == '\r' || code.back() == '\n')) {
            code.pop_back();
        }

        std::cout << line_blue << " " << line_str << " | " << reset << code << "\n";

        std::cout << line_blue << "   " << pad << "| " << reset << sev_color;
        int indent = 0;
        while (indent < static_cast<int>(code.size()) && (code[indent] == ' ' || code[indent] == '\t')) {
            indent++;
        }
        for (int i = 0; i < indent; ++i) std::cout << ' ';
        int caret_len = std::max(1, static_cast<int>(code.size()) - indent);
        for (int i = 0; i < caret_len; ++i) std::cout << '^';
        std::cout << reset << "\n";
    }

    if (!d.help.empty()) {
        std::string line_str = (d.line > 0) ? std::to_string(d.line) : "";
        std::string pad(line_str.size(), ' ');
        std::cout << green << "   " << pad << "= help: " << reset << d.help << "\n";
    }

    std::cout << "\n";
}

} // namespace

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    static const char* hex = "0123456789abcdef";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0xF]);
                    out.push_back(hex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::vector<LintDiagnostic> Linter::lintSource(const std::string& filename, const std::string& source, const Options& opts) {
    try {
        Frontend::Scanner scanner(source, filename);
        scanner.scanTokens();
        Frontend::Parser parser(scanner);
        auto program = parser.parse();
        if (!program) return {};

        LintVisitor visitor;
        visitor.filename = filename;
        visitor.style_rules = opts.style_rules;
        visitor.visit_program(program);
        return visitor.diagnostics;
    } catch (const std::exception& e) {
        if (filename.find("/errors/") != std::string::npos || filename.find("\\errors\\") != std::string::npos) {
            return {};
        }
        return {{filename, 1, 1, "error", "syntax-error", e.what(), "fix syntax errors before linting"}};
    }
}

std::vector<LintDiagnostic> Linter::lintFile(const std::string& filepath, const Options& opts) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
        return {{filepath, 0, 0, "error", "io", "Could not open file for linting", "ensure the file exists and is readable"}};
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return lintSource(filepath, buffer.str(), opts);
}

int Linter::run(int argc, char** argv) {
    enable_ansi_colors();

    Options opts;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--fix") {
            return runFix(argc, argv);
        } else if (arg == "--deny-warnings" || arg == "-Werror") {
            opts.deny_warnings = true;
        } else if (arg == "--json") {
            opts.json_output = true;
        } else if (arg == "--no-color") {
            opts.no_color = true;
        } else if (arg == "-v" || arg == "--verbose") {
            opts.verbose = true;
        } else if (arg == "--style" || arg == "--agents" || arg == "--agents-style" ||
                   arg == "--style-rules" || arg == "--conventions") {
            opts.style_rules = true;
        } else if (arg[0] != '-') {
            opts.target_paths.push_back(arg);
        }
    }

    if (opts.target_paths.empty()) {
        if (fs::exists("std")) opts.target_paths.push_back("std");
        if (fs::exists("tests")) opts.target_paths.push_back("tests");
    }

    std::vector<std::string> files_to_lint;
    for (const auto& path_str : opts.target_paths) {
        if (fs::is_regular_file(path_str)) {
            files_to_lint.push_back(path_str);
        } else if (fs::is_directory(path_str)) {
            for (const auto& entry : fs::recursive_directory_iterator(path_str)) {
                if (entry.is_regular_file() && entry.path().extension() == ".lm") {
                    std::string gen_path = entry.path().generic_string();
                    if (gen_path.find("tests/errors/") != std::string::npos || gen_path.find("tests/negative/") != std::string::npos) continue;
                    files_to_lint.push_back(gen_path);
                }
            }
        }
    }

    std::sort(files_to_lint.begin(), files_to_lint.end());

    size_t warning_count = 0;
    size_t error_count = 0;

    for (const auto& file : files_to_lint) {
        std::ifstream f(file);
        std::vector<std::string> lines;
        std::string l;
        while (std::getline(f, l)) {
            lines.push_back(l);
        }

        auto diags = lintFile(file, opts);

        // Collect declarations for machine-patch generation
        AstDeclarations decls;
        std::string initial_content;
        for (const auto& line_str : lines) initial_content += line_str + "\n";
        try {
            Frontend::Scanner scanner(initial_content, file);
            scanner.scanTokens();
            Frontend::Parser parser(scanner);
            auto file_ast = parser.parse();
            if (file_ast) {
                for (const auto& s : file_ast->statements) collect_declarations(s, decls);
            }
        } catch (...) {}

        // Populate edits (dry-run) when JSON output is requested
        if (opts.json_output) {
            std::vector<std::string> lines_copy = lines;
            Linter::FixOptions fix_opts;
            Linter::applyFixes(lines_copy, diags, decls, fix_opts, true, nullptr);
        }

        for (const auto& d : diags) {
            if (d.severity == "error") error_count++;
            else warning_count++;

            if (opts.json_output) {
                std::cout << "{\"file\":\"" << json_escape(d.file) << "\",\"line\":" << d.line
                          << ",\"column\":" << d.column
                          << ",\"rule\":\"" << json_escape(d.rule) << "\",\"severity\":\"" << json_escape(d.severity)
                          << "\",\"message\":\"" << json_escape(d.message) << "\",\"help\":\"" << json_escape(d.help) << "\",\"edits\":[";
                for (size_t ei = 0; ei < d.edits.size(); ++ei) {
                    const auto& e = d.edits[ei];
                    if (ei) std::cout << ",";
                    std::cout << "{\"file\":\"" << json_escape(e.file) << "\",\"startLine\":" << e.startLine
                              << ",\"startColumn\":" << e.startColumn
                              << ",\"endLine\":" << e.endLine
                              << ",\"endColumn\":" << e.endColumn
                              << ",\"replacement\":\"" << json_escape(e.replacement) << "\"}";
                }
                std::cout << "]}\n";
            } else {
                print_friendly_diagnostic(d, lines, !opts.no_color);
            }
        }
    }

    if (!opts.json_output) {
        std::string bold = !opts.no_color ? "\033[1m" : "";
        std::string green = !opts.no_color ? "\033[1;32m" : "";
        std::string yellow = !opts.no_color ? "\033[1;33m" : "";
        std::string red = !opts.no_color ? "\033[1;31m" : "";
        std::string reset = !opts.no_color ? "\033[0m" : "";

        if (error_count == 0 && warning_count == 0) {
            std::cout << green << "✨ All checks passed! No lint issues found across "
                      << files_to_lint.size() << " files." << reset << "\n";
        } else {
            std::cout << (error_count > 0 ? red : yellow) << bold
                      << (error_count > 0 ? "✖ " : "⚠ ")
                      << "Linter finished: " << warning_count << " warning" << (warning_count == 1 ? "" : "s")
                      << ", " << error_count << " error" << (error_count == 1 ? "" : "s")
                      << " across " << files_to_lint.size() << " file" << (files_to_lint.size() == 1 ? "" : "s")
                      << "." << reset << "\n";
            if (warning_count > 0 && !opts.deny_warnings) {
                std::cout << "  (tip: run with " << bold << "--deny-warnings" << reset << " or " << bold << "-Werror" << reset << " to treat warnings as build-breaking errors)\n";
            }
        }
    }

    if (error_count > 0 || (opts.deny_warnings && warning_count > 0)) {
        return 1;
    }
    return 0;
}

namespace {
struct FixPassResult {
    size_t total_fixes = 0;
    size_t files_modified = 0;
};

FixPassResult applyLintFixPass(const std::vector<std::string>& files,
                              Linter::FixOptions& opts,
                              const Linter::Options& lint_opts,
                              bool dry_run) {
    FixPassResult result;
    std::string green = !opts.no_color ? "\033[1;32m" : "";
    std::string yellow = !opts.no_color ? "\033[1;33m" : "";
    std::string reset = !opts.no_color ? "\033[0m" : "";

    for (const auto& file : files) {
        std::ifstream in(file);
        if (!in.is_open()) continue;
        std::vector<std::string> lines;
        std::string l;
        while (std::getline(in, l)) lines.push_back(l);
        in.close();

        bool trailing_newline = false;
        {
            std::ifstream probe(file, std::ios::binary | std::ios::ate);
            if (probe.is_open()) {
                std::streamoff sz = probe.tellg();
                if (sz > 0) {
                    probe.seekg(-1, std::ios::end);
                    char last = 0;
                    if (probe.get(last) && last == '\n') trailing_newline = true;
                }
            }
        }

        auto diags = Linter::lintFile(file, lint_opts);
        if (diags.empty()) continue;

        AstDeclarations decls;
        std::string initial_content;
        for (const auto& line_str : lines) initial_content += line_str + "\n";
        try {
            Frontend::Scanner scanner(initial_content, file);
            scanner.scanTokens();
            Frontend::Parser parser(scanner);
            auto file_ast = parser.parse();
            if (file_ast) {
                for (const auto& s : file_ast->statements) collect_declarations(s, decls);
            }
        } catch (...) {}

        int file_fixes = Linter::applyFixes(lines, diags, decls, opts, dry_run, nullptr);
        if (file_fixes <= 0) continue;

        result.total_fixes += static_cast<size_t>(file_fixes);
        result.files_modified++;

        std::vector<std::string> final_lines;
        for (const auto& line_str : lines) {
            if (line_str == "__LYMAR_REMOVED_LINE__") continue;
            final_lines.push_back(line_str);
        }
        std::string new_content;
        for (size_t li = 0; li < final_lines.size(); ++li) {
            new_content += final_lines[li];
            if (li + 1 < final_lines.size() || trailing_newline) new_content += "\n";
        }

        if (!dry_run) {
            std::ofstream out(file);
            if (out.is_open()) out << new_content;
            std::cout << green << "Fixed " << file_fixes << " issue" << (file_fixes == 1 ? "" : "s")
                      << " in " << file << reset << "\n";
        } else {
            std::cout << yellow << "[dry-run] Would fix " << file_fixes << " issue" << (file_fixes == 1 ? "" : "s")
                      << " in " << file << reset << "\n";
        }
    }
    return result;
}
} // namespace

int Linter::runFix(int argc, char** argv) {
    enable_ansi_colors();

    FixOptions opts;
    bool style_rules = false;
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--style" || arg == "--agents" || arg == "--agents-style" ||
            arg == "--style-rules" || arg == "--conventions") {
            style_rules = true;
        } else if (arg == "--dry-run") {
            opts.dry_run = true;
        } else if (arg == "-v" || arg == "--verbose") {
            opts.verbose = true;
        } else if (arg == "--no-color") {
            opts.no_color = true;
        } else if (arg == "--fix") {
            // ignore if passed to fix command
        } else if (arg[0] != '-') {
            opts.target_paths.push_back(arg);
        }
    }

    if (opts.target_paths.empty()) {
        if (fs::exists("std")) opts.target_paths.push_back("std");
        if (fs::exists("tests")) opts.target_paths.push_back("tests");
        if (fs::exists("src")) opts.target_paths.push_back("src");
    }

    std::vector<std::string> files_to_fix;
    for (const auto& path_str : opts.target_paths) {
        if (fs::is_regular_file(path_str)) {
            files_to_fix.push_back(path_str);
        } else if (fs::is_directory(path_str)) {
            for (const auto& entry : fs::recursive_directory_iterator(path_str)) {
                if (entry.is_regular_file() && entry.path().extension() == ".lm") {
                    std::string gen_path = entry.path().generic_string();
                    if (gen_path.find("tests/errors/") != std::string::npos || gen_path.find("tests/negative/") != std::string::npos) continue;
                    files_to_fix.push_back(gen_path);
                }
            }
        }
    }

    std::sort(files_to_fix.begin(), files_to_fix.end());

    std::string bold = !opts.no_color ? "\033[1m" : "";
    std::string green = !opts.no_color ? "\033[1;32m" : "";
    std::string yellow = !opts.no_color ? "\033[1;33m" : "";
    std::string reset = !opts.no_color ? "\033[0m" : "";

    Options lint_opts;
    lint_opts.style_rules = style_rules;

    auto pass_result = applyLintFixPass(files_to_fix, opts, lint_opts, opts.dry_run);
    size_t total_fixes = pass_result.total_fixes;
    size_t files_modified = pass_result.files_modified;

    if (total_fixes == 0) {
        std::cout << green << "✨ No fixable lint issues found." << reset << "\n";
    } else {
        std::cout << (opts.dry_run ? yellow : green) << bold
                  << (opts.dry_run ? "ℹ " : "✨ ")
                  << (opts.dry_run ? "Would fix " : "Fixed ") << total_fixes << " issue" << (total_fixes == 1 ? "" : "s")
                  << " across " << files_modified << " file" << (files_modified == 1 ? "" : "s")
                  << (opts.dry_run ? ". Run 'lymar fix' to apply." : ".") << reset << "\n";
    }

    return 0;
}

int Linter::runBrute(int argc, char** argv) {
    enable_ansi_colors();

    FixOptions opts;
    bool style_rules = false;
    std::string entry_file;
    int max_iterations = 8;
    bool dry_run = false;
    bool verbose = false;
    bool no_color = false;
    bool no_run = false;
    std::vector<std::string> package_features;
    std::vector<std::string> brute_include_dirs;
    std::vector<std::string> brute_native_sources;
    std::vector<std::string> brute_native_include_dirs;
    std::vector<std::string> brute_native_cflags;
    std::vector<std::string> brute_native_link_libs;
    std::vector<std::string> brute_bind_headers;
    std::vector<std::string> brute_bind_lib_paths;
    std::vector<std::string> brute_bind_namespaces;
    bool json_mode = false;
    bool watch_mode = false;
    bool idempotent_check = false;
    bool changed_only = false;
    bool ai_repair = false;
    bool ai_apply = false;
    bool ai_dry_run = false;
    bool ai_verify = true;
    bool ai_backup = true;
    bool ai_attempted = false;
    std::string ai_command;
    std::string ai_privacy = "snippets";
    double ai_budget = 0.0;
    size_t ai_max_tokens = 4000;
    double ai_cost_per_1k = 0.002;
    int ai_rounds = 1;
    size_t ai_max_edits = 100;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--style" || arg == "--agents" || arg == "--agents-style" ||
            arg == "--style-rules" || arg == "--conventions") {
            style_rules = true;
        } else if (arg == "--dry-run") {
            dry_run = true;
        } else if (arg == "-v" || arg == "--verbose") {
            verbose = true;
        } else if (arg == "--no-color") {
            no_color = true;
        } else if (arg == "--no-run") {
            no_run = true;
        } else if (arg == "--json") {
            json_mode = true;
        } else if (arg == "--watch") {
            watch_mode = true;
        } else if (arg == "--idempotent-check") {
            idempotent_check = true;
        } else if (arg == "--changed") {
            changed_only = true;
        } else if (arg == "--ai-repair") {
            ai_repair = true;
            ai_apply = true;
        } else if (arg == "--ai-command" && i + 1 < argc) {
            ai_command = argv[++i];
            ai_repair = true;
        } else if (arg == "--ai-privacy" && i + 1 < argc) {
            ai_privacy = argv[++i];
            ai_repair = true;
        } else if (arg == "--ai-budget" && i + 1 < argc) {
            ai_budget = std::stod(argv[++i]);
            ai_repair = true;
        } else if (arg == "--ai-max-tokens" && i + 1 < argc) {
            ai_max_tokens = std::stoull(argv[++i]);
        } else if (arg == "--ai-cost-per-1k" && i + 1 < argc) {
            ai_cost_per_1k = std::stod(argv[++i]);
        } else if (arg == "--ai-dry-run") {
            ai_dry_run = true;
            ai_apply = false;
        } else if (arg == "--ai-no-verify") {
            ai_verify = false;
        } else if (arg == "--ai-no-backup") {
            ai_backup = false;
        } else if (arg == "--ai-rounds" && i + 1 < argc) {
            ai_rounds = std::stoi(argv[++i]);
        } else if (arg == "--ai-max-edits" && i + 1 < argc) {
            ai_max_edits = std::stoull(argv[++i]);
        } else if (arg == "--features" && i + 1 < argc) {
            std::stringstream input(argv[++i]);
            std::string feature;
            while (std::getline(input, feature, ',')) package_features.push_back(feature);
        } else if (arg == "-I" && i + 1 < argc) {
            brute_include_dirs.push_back(argv[++i]);
        } else if ((arg == "--entry" || arg == "--build") && i + 1 < argc) {
            entry_file = argv[++i];
        } else if (arg.rfind("--entry=", 0) == 0) {
            entry_file = arg.substr(8);
        } else if (arg == "--max-iterations" && i + 1 < argc) {
            try { max_iterations = std::stoi(argv[++i]); } catch (...) { max_iterations = 8; }
        } else if (arg[0] != '-') {
            opts.target_paths.push_back(arg);
        }
    }
    opts.dry_run = dry_run;
    opts.verbose = verbose;
    opts.no_color = no_color;

    if (max_iterations < 1) max_iterations = 1;

    if (changed_only) {
        // Limit scope to git changed .lm files.
        auto collect = [&](const char* cmd) {
            std::vector<std::string> out;
            FILE* f = popen(cmd, "r");
            if (!f) return out;
            char buf[4096];
            while (fgets(buf, sizeof(buf), f)) {
                std::string line = buf;
                // strip newline
                while (!line.empty() && (line.back() == (char)10 || line.back() == (char)13)) line.pop_back();
                if (line.empty()) continue;
                std::string path = line;
                // git status --porcelain: first 3 chars status
                if (path.size() > 3 && (path[0] == ' ' || path[0] == '?' || path[0] == 'M' || path[0] == 'A' || path[0] == 'D' || path[0] == 'R')) {
                    // handle rename arrow
                    size_t arrow = path.find(" -> ");
                    if (arrow != std::string::npos) path = path.substr(arrow + 4);
                    else path = path.substr(3);
                }
                // trim
                while (!path.empty() && path.front() == ' ') path.erase(path.begin());
                while (!path.empty() && path.back() == ' ') path.pop_back();
                if (path.size() >= 3 && path.rfind(".lm") == path.size() - 3) {
                    out.push_back(path);
                }
            }
            pclose(f);
            return out;
        };
        auto changed = collect("git status --porcelain");
        for (const auto& f : changed) opts.target_paths.push_back(f);
    }
    if (opts.target_paths.empty()) {
        if (fs::exists("std")) opts.target_paths.push_back("std");
        if (fs::exists("tests")) opts.target_paths.push_back("tests");
        if (fs::exists("src")) opts.target_paths.push_back("src");
    }

    std::vector<std::string> files_to_fix;
    for (const auto& path_str : opts.target_paths) {
        if (fs::is_regular_file(path_str)) {
            files_to_fix.push_back(path_str);
        } else if (fs::is_directory(path_str)) {
            for (const auto& entry : fs::recursive_directory_iterator(path_str)) {
                if (entry.is_regular_file() && entry.path().extension() == ".lm") {
                    std::string gen_path = entry.path().generic_string();
                    if (gen_path.find("tests/errors/") != std::string::npos ||
                        gen_path.find("tests/negative/") != std::string::npos) continue;
                    files_to_fix.push_back(gen_path);
                }
            }
        }
    }
    std::sort(files_to_fix.begin(), files_to_fix.end());

    std::function<int()> attempt_ai_repair;
    auto run_once = [&]() -> int {
        Options lint_opts;
        lint_opts.style_rules = style_rules;
        std::string bold = !no_color ? "\033[1m" : "";
        std::string green = !no_color ? "\033[1;32m" : "";
        std::string yellow = !no_color ? "\033[1;33m" : "";
        std::string red = !no_color ? "\033[1;31m" : "";
        std::string reset = !no_color ? "\033[0m" : "";

        if (!entry_file.empty()) {
            if (!fs::exists(entry_file)) {
            std::cerr << "Entry file does not exist: " << entry_file << "\n";
            return 2;
        }

        // Resolve manifest native sources and Lyra package include dirs, like build/run.
        if (fs::exists("lymar.nol")) {
            auto native_meta = ConfigParser::parse("lymar.nol");
            brute_native_sources.insert(brute_native_sources.end(),
                native_meta.native_sources.begin(), native_meta.native_sources.end());
            brute_native_include_dirs.insert(brute_native_include_dirs.end(),
                native_meta.native_include_dirs.begin(), native_meta.native_include_dirs.end());
            brute_native_cflags.insert(brute_native_cflags.end(),
                native_meta.native_cflags.begin(), native_meta.native_cflags.end());
            brute_native_link_libs.insert(brute_native_link_libs.end(),
                native_meta.native_link_libs.begin(), native_meta.native_link_libs.end());
            brute_bind_headers.insert(brute_bind_headers.end(),
                native_meta.bind_headers.begin(), native_meta.bind_headers.end());
            brute_bind_lib_paths.insert(brute_bind_lib_paths.end(),
                native_meta.bind_lib_paths.begin(), native_meta.bind_lib_paths.end());
        }
        try {
            auto pkg_dirs = Lyra::resolve_package_include_dirs(".", package_features);
            brute_include_dirs.insert(brute_include_dirs.end(), pkg_dirs.begin(), pkg_dirs.end());
        } catch (const std::exception& error) {
            std::cerr << "Package resolution failed: " << error.what() << "\n";
            return 1;
        }

        std::cout << "[brute] compiler check: " << entry_file << std::endl;
        LM::CompileOptions options;
        options.use_aot = true;
        options.artifact_type = LM::ArtifactType::Object;
        options.output_file = (fs::temp_directory_path() / "lymar_brute_check.obj").string();
        options.include_dirs = brute_include_dirs;
        options.native_sources = brute_native_sources;
        options.native_include_dirs = brute_native_include_dirs;
        options.native_cflags = brute_native_cflags;
        options.native_link_libs = brute_native_link_libs;
        options.bind_headers = brute_bind_headers;
        options.bind_lib_paths = brute_bind_lib_paths;
        options.bind_namespaces = brute_bind_namespaces;

#include "ai_repair.inc"
        auto compiler_phase = [&](bool syntax_only, size_t &prev_count, bool &prev_applied) -> int {
            for (int round = 1; round <= max_iterations; ++round) {
                int build_rc = LM::Compiler::executeFile(entry_file, options);
                if (build_rc == 0) {
                    std::cout << green << "Build clean" << reset << std::endl;
                    return 0;
                }
                auto msgs = LM::Compiler::getLastDiagnostics();
                if (prev_applied &&
                    msgs.size() >= prev_count) {
                    std::cerr << red << "No progress: diagnostics did not decrease after edits." << reset << std::endl;
                    return 1;
                }
                std::vector<LM::Error::Message> phase_msgs;
                for (const auto &m : msgs) {
                    bool is_syntax = (m.stage == ::InterpretationStage::PARSING);
                    if (syntax_only ? is_syntax : !is_syntax) phase_msgs.push_back(m);
                }
                std::vector<LintDiagnostic> compiler_diags;
                for (const auto &m : phase_msgs) {
                    if (m.edits.empty()) continue;
                    LintDiagnostic d;
                    d.file = m.filePath.empty() ? entry_file : m.filePath;
                    d.line = m.line > 0 ? m.line : 1;
                    d.column = m.column > 0 ? m.column : 1;
                    d.severity = "error";
                    d.rule = m.errorCode;
                    d.message = m.description;
                    d.help = m.suggestion.empty() ? m.hint : m.suggestion;
                    d.edits = m.edits;
                    for (auto &e : d.edits) if (e.file.empty()) e.file = d.file;
                    compiler_diags.push_back(d);
                }
                if (compiler_diags.empty()) {
                    if (syntax_only) return 0;
                    for (const auto &m : msgs) {
                        std::cerr << m.description << std::endl;
                    }
                    return 1;
                }
                std::set<std::string> files;
                for (const auto &d : compiler_diags) files.insert(d.file);
                size_t total = 0;
                for (const auto &file : files) {
                    std::vector<LintDiagnostic> file_diags;
                    for (const auto &d : compiler_diags) if (d.file == file) file_diags.push_back(d);
                    std::ifstream in(file);
                    if (!in.is_open()) continue;
                    std::vector<std::string> lines;
                    std::string l;
                    while (std::getline(in, l)) lines.push_back(l);
                    in.close();
                    bool trailing_newline = false;
                    {
                        std::ifstream probe(file, std::ios::binary | std::ios::ate);
                        if (probe.is_open()) {
                            std::streamoff sz = probe.tellg();
                            if (sz > 0) {
                                probe.seekg(-1, std::ios::end);
                                char last = 0;
                                if (probe.get(last) && last == (char)10) trailing_newline = true;
                            }
                        }
                    }
                    std::vector<LM::Error::Edit> file_edits;
                    for (const auto &d : file_diags) for (const auto &e : d.edits) file_edits.push_back(e);
                    auto original_copy = lines;
                    std::string edit_error;
                    int fixes = Linter::applyEdits(lines, file_edits, &edit_error);
                    if (fixes < 0) {
                        std::cerr << "Failed to apply compiler edits: " << edit_error << std::endl;
                        continue;
                    }
                    if (fixes <= 0) continue;
                    bool changed = (original_copy != lines);
                    if (!changed) continue;
                    total += (size_t)fixes;
                    std::vector<std::string> final_lines;
                    for (const auto &line_str : lines) {
                        if (line_str == "__LYMAR_REMOVED_LINE__") continue;
                        final_lines.push_back(line_str);
                    }
                    std::string new_content;
                    for (size_t li = 0; li < final_lines.size(); ++li) {
                        new_content += final_lines[li];
                        if (li + 1 < final_lines.size() || trailing_newline) new_content += (char)10;
                    }
                    if (!opts.dry_run) {
                        std::ofstream out(file);
                        if (out.is_open()) out << new_content;
                        std::cout << green << "Fixed " << fixes << " compiler issue"
                                  << (fixes == 1 ? "" : "s")
                                  << " in " << file << reset << std::endl;
                    }
                }
                if (total == 0) {
                    if (syntax_only) return 0;
                    std::cout << red << "No compiler fixes applied." << reset << std::endl;
                    return 1;
                }
                std::cout << bold << "[brute] compiler round " << round << "/" << max_iterations
                          << ": applied " << total << " fix(es)." << reset << std::endl;
                if (syntax_only) {
                    std::cout << "[brute] syntax phase" << std::endl;
                } else {
                    std::cout << "[brute] semantic phase" << std::endl;
                }
                prev_count = msgs.size();
                prev_applied = true;
                if (opts.dry_run) return 0;
            }
            return 0;
        };
                size_t prev_syntax_count = 0;
        bool prev_syntax_applied = false;
        int _phase_rc = compiler_phase(true, prev_syntax_count, prev_syntax_applied);
        if (_phase_rc != 0) return _phase_rc;
        size_t prev_semantic_count = 0;
        bool prev_semantic_applied = false;
        _phase_rc = compiler_phase(false, prev_semantic_count, prev_semantic_applied);
                if (_phase_rc != 0) return _phase_rc;
        }
        for (int round = 1; round <= max_iterations; ++round) {
            auto pass_result = applyLintFixPass(files_to_fix, opts, lint_opts, dry_run);
            size_t round_fixes = pass_result.total_fixes;
            size_t files_modified = pass_result.files_modified;

            if (round_fixes == 0) {
                std::cout << green << "No more automatic lint fixes.\n";
                break;
            }
            std::cout << bold << "[brute] round " << round << "/" << max_iterations
                      << ": applied " << round_fixes << " fix(es) across " << files_modified << " file(s)."
                      << reset << "\n";
            if (dry_run) break;
        }

        size_t remaining_errors = 0;
        size_t remaining_warnings = 0;
        for (const auto& file : files_to_fix) {
            auto diags = lintFile(file, lint_opts);
            for (const auto& d : diags) {
                if (d.severity == "error") remaining_errors++;
                else remaining_warnings++;
            }
        }

        if (remaining_errors == 0 && remaining_warnings == 0) {
            std::cout << green << bold << "Lint clean after brute-force fixes.\n" << reset;
        } else {
            std::cout << (remaining_errors > 0 ? red : yellow) << bold
                      << "Lint not clean: " << remaining_warnings << " warning(s), "
                      << remaining_errors << " error(s) remain." << reset << "\n";
        }

        if (dry_run) {
            std::cout << yellow << "[dry-run] complete" << reset << "\n";
            return 0;
        }

        if (entry_file.empty()) {
            return (remaining_errors > 0 || remaining_warnings > 0) ? 1 : 0;
        }

        if (!no_run) {
            std::cout << "[brute] run check: " << entry_file << std::endl;
            LM::CompileOptions run_options;
            run_options.include_dirs = brute_include_dirs;
            run_options.native_sources = brute_native_sources;
            run_options.native_include_dirs = brute_native_include_dirs;
            run_options.native_cflags = brute_native_cflags;
            run_options.native_link_libs = brute_native_link_libs;
            run_options.bind_headers = brute_bind_headers;
            run_options.bind_lib_paths = brute_bind_lib_paths;
            run_options.bind_namespaces = brute_bind_namespaces;
            int run_rc = LM::Compiler::executeFile(entry_file, run_options);
            if (run_rc != 0) {
                std::cout << red << "Run failed" << reset << std::endl;
                return 1;
            }
            std::cout << green << "Run clean" << reset << std::endl;
        }
        return (remaining_errors > 0 || remaining_warnings > 0) ? 1 : 0;
    };
    std::streambuf* _old_cout = nullptr;
    if (json_mode) {
        _old_cout = std::cout.rdbuf(std::cerr.rdbuf());
    }
    auto _snapshot = [&]() {
        std::map<std::string,std::string> m;
        for (const auto& f : files_to_fix) {
            std::ifstream in(f);
            std::ostringstream ss;
            ss << in.rdbuf();
            m[f] = ss.str();
        }
        return m;
    };
    int _rc = 0;
    if (!watch_mode) {
        _rc = run_once();
        if (_rc != 0 && ai_repair && !ai_attempted) {
            ai_attempted = true;
            int _air = attempt_ai_repair();
            if (_air == 0) _rc = run_once();
        }
        if (idempotent_check) {
            if (_rc != 0) {
                std::cerr << "Idempotency check skipped: first run was not clean." << std::endl;
            } else {
                auto before = _snapshot();
                int rc2 = run_once();
                auto after = _snapshot();
                if (rc2 != 0 || before != after) {
                    std::cerr << "Idempotency check failed: second run changed files or was not clean." << std::endl;
                    _rc = 1;
                } else {
                    std::cerr << "Idempotency check passed." << std::endl;
                }
            }
        }
        if (json_mode) {
            if (_old_cout) std::cout.rdbuf(_old_cout);
            std::cout << "{\"exitCode\":" << _rc << "}" << std::endl;
        }
        return _rc;
    }
    // watch mode
    const std::vector<std::string> watched_files = files_to_fix;
    auto snapshot_all = [&watched_files]() {
        std::map<std::string, std::string> m;
        for (const auto& f : watched_files) {
            std::ifstream in(f);
            std::ostringstream ss;
            ss << in.rdbuf();
            m[f] = ss.str();
        }
        return m;
    };

    int no_progress_rounds = 0;
    const int max_no_progress_rounds = 3;
    bool first_run = true;
    std::vector<std::string> changed_files = watched_files;
    while (true) {
        auto before = snapshot_all();
        auto saved_files = files_to_fix;
        files_to_fix = changed_files.empty() ? watched_files : changed_files;
        _rc = run_once();
        if (_rc != 0 && ai_repair && !ai_attempted) {
            ai_attempted = true;
            int _air = attempt_ai_repair();
            if (_air == 0) _rc = run_once();
        }
        files_to_fix = saved_files;
        if (json_mode) {
            if (_old_cout) { std::cout.rdbuf(_old_cout); }
            std::cout << "{\"exitCode\":" << _rc << "}" << std::endl;
            if (_old_cout) { _old_cout = std::cout.rdbuf(std::cerr.rdbuf()); }
        }
        auto after = snapshot_all();
        if (before == after) {
            no_progress_rounds++;
        } else {
            no_progress_rounds = 0;
        }
        if (no_progress_rounds >= max_no_progress_rounds) {
            std::cerr << "Watch mode stopped after " << max_no_progress_rounds
                      << " round(s) with no progress." << std::endl;
            break;
        }

        // Wait for a file to change, with a short debounce window.
        auto last = snapshot_all();
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            auto cur = snapshot_all();
            if (cur != last) {
                auto stable = cur;
                for (int debounce = 0; debounce < 2; ++debounce) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    auto next = snapshot_all();
                    if (next != stable) {
                        stable = next;
                        debounce = -1;
                    }
                }
                changed_files.clear();
                for (const auto& pair : stable) {
                    auto it = last.find(pair.first);
                    if (it == last.end() || it->second != pair.second) {
                        changed_files.push_back(pair.first);
                    }
                }
                if (changed_files.empty()) changed_files = watched_files;
                last = stable;
                break;
            }
        }
        first_run = false;
        (void)first_run;
    }
    return 0;
}

int Linter::applyFixes(std::vector<std::string>& lines, std::vector<LintDiagnostic>& diags,
                      struct AstDeclarations& decls, const FixOptions& opts,
                      bool dry_run, std::vector<Edit>* edits_out) {
    (void)dry_run; // fixes are always applied to the in-memory lines; callers decide whether to write them
    const std::vector<std::string> original_lines = lines;
    const size_t edits_out_base = edits_out ? edits_out->size() : 0;
    int count = 0;
    std::string cyan = !opts.no_color ? "\033[1;36m" : "";
    std::string reset = !opts.no_color ? "\033[0m" : "";

    auto push_edit = [&](LintDiagnostic& d, int line_no, int start_col, int end_col, const std::string& replacement) {
        Edit e;
        e.file = d.file;
        e.startLine = line_no;
        e.endLine = line_no;
        e.startColumn = start_col;
        e.endColumn = end_col;
        e.replacement = replacement;
        d.edits.push_back(e);
        if (edits_out) edits_out->push_back(e);
    };
    auto line_removed = [&](int line_no) {
        return line_no > 0 && static_cast<size_t>(line_no) <= lines.size() &&
               lines[static_cast<size_t>(line_no) - 1] == "__LYMAR_REMOVED_LINE__";
    };
    auto rename_identifiers_in_line = [&](std::string& line, const std::string& sym, const std::string& target) -> bool {
        bool line_modified = false;
        bool in_str = false;
        char quote = 0;
        int interp_depth = 0;

        size_t i = 0;
        while (i < line.length()) {
            if (in_str) {
                if (line[i] == '\\' && i + 1 < line.length()) {
                    i += 2;
                    continue;
                }
                if (line[i] == quote && interp_depth == 0) {
                    in_str = false;
                    i++;
                    continue;
                }
                if (line[i] == '{') {
                    interp_depth++;
                    i++;
                    continue;
                }
                if (line[i] == '}' && interp_depth > 0) {
                    interp_depth--;
                    i++;
                    continue;
                }
                if (interp_depth == 0) {
                    i++;
                    continue;
                }
            } else {
                if (line[i] == '"' || line[i] == '\'') {
                    in_str = true;
                    quote = line[i];
                    interp_depth = 0;
                    i++;
                    continue;
                }
                if (line[i] == '/' && i + 1 < line.length() && line[i + 1] == '/') {
                    break;
                }
            }

            if (line.compare(i, sym.length(), sym) == 0) {
                bool left_boundary = (i == 0 || (!isalnum(static_cast<unsigned char>(line[i - 1])) && line[i - 1] != '_'));
                bool right_boundary = (i + sym.length() >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + sym.length()])) && line[i + sym.length()] != '_'));
                if (left_boundary && right_boundary) {
                    line.replace(i, sym.length(), target);
                    i += target.length();
                    line_modified = true;
                    continue;
                }
            }
            i++;
        }
        return line_modified;
    };
    auto verify_program_clean = [&](const std::string& file, const std::vector<std::string>& test_lines) -> bool {
        std::string test_source;
        for (const auto& tl : test_lines) {
            if (tl == "__LYMAR_REMOVED_LINE__") continue;
            test_source += tl + "\n";
        }
        try {
            // Silence stderr/stdout during speculative verification check
            std::stringstream sink;
            auto* old_cerr = std::cerr.rdbuf(sink.rdbuf());
            auto* old_cout = std::cout.rdbuf(sink.rdbuf());

            Frontend::Scanner scanner(test_source, file);
            scanner.scanTokens();
            Frontend::Parser parser(scanner);
            auto prog = parser.parse();
            bool clean = false;
            if (prog) {
                auto result = Frontend::TypeCheckerFactory::check_program(prog, test_source, file);
                clean = result.success;
            }

            std::cerr.rdbuf(old_cerr);
            std::cout.rdbuf(old_cout);
            return clean;
        } catch (...) {
            return false;
        }
    };

    // Handle prefer-val: var -> val
    for (auto& d : diags) {
        if (d.rule != "prefer-val") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        std::string& line = lines[d.line - 1];
        // extract var name from message
        std::string var_name;
        auto q1 = d.message.find('\'');
        if (q1 != std::string::npos) {
            auto q2 = d.message.find('\'', q1 + 1);
            if (q2 != std::string::npos) var_name = d.message.substr(q1 + 1, q2 - q1 - 1);
        }
        if (var_name.empty()) continue;
        std::string target = "var " + var_name;
        auto pos = line.find(target);
        if (pos == std::string::npos) continue;
        Edit e;
        e.file = d.file;
        e.startLine = d.line;
        e.endLine = d.line;
        e.startColumn = static_cast<int>(pos) + 1;
        e.endColumn = static_cast<int>(pos + 3) + 1; // 'var' length 3
        e.replacement = "val";
        line.replace(pos, 3, "val");
        d.edits.push_back(e);
        if (edits_out) edits_out->push_back(e);
        count++;
        if (opts.verbose) {
            std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": changed 'var " << var_name << "' to 'val " << var_name << "'\n";
        }
    }

    // this-forbidden: this -> self
    for (auto& d : diags) {
        if (d.rule != "this-forbidden") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        std::string& line = lines[d.line - 1];
        std::string orig = line;
        bool changed = false;
        size_t pos = 0;
        while ((pos = line.find("this.", pos)) != std::string::npos) {
            line.replace(pos, 5, "self.");
            pos += 5;
            changed = true;
        }
        // standalone 'this'
        pos = 0;
        while (pos < line.size()) {
            auto f = line.find("this", pos);
            if (f == std::string::npos) break;
            bool lb = (f == 0 || (!isalnum(static_cast<unsigned char>(line[f-1])) && line[f-1] != '_'));
            bool rb = (f + 4 >= line.size() || (!isalnum(static_cast<unsigned char>(line[f+4])) && line[f+4] != '_'));
            if (lb && rb && line.compare(f, 4, "this") == 0 && (f == 0 || line[f-1] != '.')) {
                // avoid replacing inside 'this.' already handled? handle standalone
                if (f + 4 < line.size() && line[f+4] == '.') {
                    pos = f + 4; continue;
                }
                line.replace(f, 4, "self");
                pos = f + 4;
                changed = true;
            } else {
                pos = f + 4;
            }
        }
        if (!changed) continue;
        Edit e;
        e.file = d.file;
        e.startLine = d.line; e.endLine = d.line;
        e.startColumn = 1;
        e.endColumn = static_cast<int>(orig.size()) + 1;
        e.replacement = line;
        d.edits.push_back(e);
        if (edits_out) edits_out->push_back(e);
        count++;
        if (opts.verbose) {
            std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": replaced forbidden 'this' with 'self'\n";
        }
    }

    // unused-var: prefix with '_'
    for (auto& d : diags) {
        if (d.rule != "unused-var") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        std::string& line = lines[d.line - 1];
        std::string orig = line;
        std::string var_name;
        auto q1 = d.message.find('\'');
        if (q1 != std::string::npos) {
            auto q2 = d.message.find('\'', q1 + 1);
            if (q2 != std::string::npos) var_name = d.message.substr(q1 + 1, q2 - q1 - 1);
        }
        if (var_name.empty()) continue;
        bool changed = false;
        std::string target = "var " + var_name;
        auto pos = line.find(target);
        if (pos != std::string::npos) { line.replace(pos, target.length(), "var _" + var_name); changed = true; }
        else {
            std::string target2 = "val " + var_name;
            pos = line.find(target2);
            if (pos != std::string::npos) { line.replace(pos, target2.length(), "val _" + var_name); changed = true; }
        }
        if (!changed) continue;
        Edit e;
        e.file = d.file;
        e.startLine = d.line; e.endLine = d.line;
        e.startColumn = 1;
        e.endColumn = static_cast<int>(orig.size()) + 1;
        e.replacement = line;
        d.edits.push_back(e);
        if (edits_out) edits_out->push_back(e);
        count++;
        if (opts.verbose) {
            std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": prefixed unused variable '" << var_name << "' with '_'\n";
        }
    }

    // unused-import: remove symbol from show list or drop the line
    for (auto& d : diags) {
        if (d.rule != "unused-import") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        if (line_removed(d.line)) continue;
        std::string& line = lines[d.line - 1];
        std::string orig = line;
        std::string sym;
        auto q1 = d.message.find('\'');
        if (q1 != std::string::npos) {
            auto q2 = d.message.find('\'', q1 + 1);
            if (q2 != std::string::npos) {
                sym = d.message.substr(q1 + 1, q2 - q1 - 1);
            }
        }

        bool fixed = false;
        if (!sym.empty()) {
            auto show_pos = line.find("show");
            if (show_pos != std::string::npos) {
                auto sym_pos = line.find(sym, show_pos);
                if (sym_pos != std::string::npos) {
                    size_t comma_before = line.rfind(',', sym_pos);
                    if (comma_before != std::string::npos && comma_before >= show_pos) {
                        line.erase(comma_before, (sym_pos + sym.length()) - comma_before);
                        fixed = true;
                    } else {
                        size_t comma_after = line.find(',', sym_pos + sym.length());
                        if (comma_after != std::string::npos) {
                            size_t next_char = line.find_first_not_of(" \t", comma_after + 1);
                            if (next_char != std::string::npos) {
                                line.erase(sym_pos, next_char - sym_pos);
                            } else {
                                line.erase(sym_pos, (comma_after + 1) - sym_pos);
                            }
                            fixed = true;
                        } else {
                            line = "__LYMAR_REMOVED_LINE__";
                            fixed = true;
                        }
                    }
                }
            } else {
                line = "__LYMAR_REMOVED_LINE__";
                fixed = true;
            }
        } else {
            line = "__LYMAR_REMOVED_LINE__";
            fixed = true;
        }

        if (fixed) {
            std::string replacement = line == "__LYMAR_REMOVED_LINE__" ? "" : line;
            push_edit(d, d.line, 1, static_cast<int>(orig.size()) + 1, replacement);
            count++;
            if (opts.verbose) {
                std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": removed unused import '" << sym << "'\n";
            }
        }
    }

    // redundant-bool: simplify == true / != false and negate == false / != true
    {
        std::unordered_set<int> fixed_redundant_bool_lines;
        for (auto& d : diags) {
            if (d.rule != "redundant-bool") continue;
            if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
            if (line_removed(d.line)) continue;
            if (fixed_redundant_bool_lines.count(d.line)) continue;
            fixed_redundant_bool_lines.insert(d.line);

            std::string& line = lines[d.line - 1];
            std::string orig = line;

            enum class BoolFixKind { Remove, Negate };
            struct BoolMatch {
                size_t op_pos;
                size_t op_len;
                BoolFixKind kind;
            };

            std::vector<BoolMatch> matches;
            bool in_str = false;
            char quote_char = 0;
            for (size_t i = 0; i < line.length(); ++i) {
                if (in_str) {
                    if (line[i] == '\\' && i + 1 < line.length()) {
                        i++;
                    } else if (line[i] == quote_char) {
                        in_str = false;
                    }
                } else {
                    if (line[i] == '"' || line[i] == '\'') {
                        in_str = true;
                        quote_char = line[i];
                    } else if (line[i] == '/' && i + 1 < line.length() && line[i + 1] == '/') {
                        break;
                    } else {
                        if (line.compare(i, 8, "== false") == 0) {
                            if (i + 8 >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + 8])) && line[i + 8] != '_')) {
                                matches.push_back({i, 8, BoolFixKind::Negate});
                                i += 7;
                                continue;
                            }
                        } else if (line.compare(i, 7, "!= true") == 0) {
                            if (i + 7 >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + 7])) && line[i + 7] != '_')) {
                                matches.push_back({i, 7, BoolFixKind::Negate});
                                i += 6;
                                continue;
                            }
                        } else if (line.compare(i, 7, "== true") == 0) {
                            if (i + 7 >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + 7])) && line[i + 7] != '_')) {
                                matches.push_back({i, 7, BoolFixKind::Remove});
                                i += 6;
                                continue;
                            }
                        } else if (line.compare(i, 8, "!= false") == 0) {
                            if (i + 8 >= line.length() || (!isalnum(static_cast<unsigned char>(line[i + 8])) && line[i + 8] != '_')) {
                                matches.push_back({i, 8, BoolFixKind::Remove});
                                i += 7;
                                continue;
                            }
                        }
                    }
                }
            }

            // Sort descending by position so rightmost replacements don't invalidate leftmost offsets
            std::sort(matches.begin(), matches.end(), [](const BoolMatch& a, const BoolMatch& b) {
                return a.op_pos > b.op_pos;
            });

            bool fixed = false;
            for (const auto& m : matches) {
                size_t op_pos = m.op_pos;
                size_t op_len = m.op_len;
                size_t left_end = op_pos;
                while (left_end > 0 && (line[left_end - 1] == ' ' || line[left_end - 1] == '\t')) {
                    left_end--;
                }
                if (left_end == 0) continue;

                if (m.kind == BoolFixKind::Remove) {
                    line.erase(left_end, (op_pos + op_len) - left_end);
                    fixed = true;
                } else if (m.kind == BoolFixKind::Negate) {
                    size_t p = left_end;
                    if (line[p - 1] == ')') {
                        int depth = 0;
                        size_t cur = p - 1;
                        bool found = false;
                        while (true) {
                            if (line[cur] == ')') depth++;
                            else if (line[cur] == '(') {
                                depth--;
                                if (depth == 0) {
                                    p = cur;
                                    found = true;
                                    break;
                                }
                            }
                            if (cur == 0) break;
                            cur--;
                        }
                        if (!found) continue;

                        // Trace backwards over any chained calls, indexing, or member accesses
                        while (p > 0) {
                            if (line[p - 1] == ']') {
                                int bdepth = 0;
                                size_t bcur = p - 1;
                                bool bfound = false;
                                while (true) {
                                    if (line[bcur] == ']') bdepth++;
                                    else if (line[bcur] == '[') {
                                        bdepth--;
                                        if (bdepth == 0) {
                                            p = bcur;
                                            bfound = true;
                                            break;
                                        }
                                    }
                                    if (bcur == 0) break;
                                    bcur--;
                                }
                                if (!bfound) break;
                            } else if (line[p - 1] == ')') {
                                int cdepth = 0;
                                size_t ccur = p - 1;
                                bool cfound = false;
                                while (true) {
                                    if (line[ccur] == ')') cdepth++;
                                    else if (line[ccur] == '(') {
                                        cdepth--;
                                        if (cdepth == 0) {
                                            p = ccur;
                                            cfound = true;
                                            break;
                                        }
                                    }
                                    if (ccur == 0) break;
                                    ccur--;
                                }
                                if (!cfound) break;
                            } else if (isalnum(static_cast<unsigned char>(line[p - 1])) || line[p - 1] == '_' || line[p - 1] == '.') {
                                p--;
                            } else {
                                break;
                            }
                        }
                    } else if (line[p - 1] == ']') {
                        int bdepth = 0;
                        size_t bcur = p - 1;
                        bool bfound = false;
                        while (true) {
                            if (line[bcur] == ']') bdepth++;
                            else if (line[bcur] == '[') {
                                bdepth--;
                                if (bdepth == 0) {
                                    p = bcur;
                                    bfound = true;
                                    break;
                                }
                            }
                            if (bcur == 0) break;
                            bcur--;
                        }
                        if (bfound) {
                            while (p > 0 && (isalnum(static_cast<unsigned char>(line[p - 1])) || line[p - 1] == '_' || line[p - 1] == '.')) {
                                p--;
                            }
                        }
                    } else {
                        while (p > 0 && (isalnum(static_cast<unsigned char>(line[p - 1])) || line[p - 1] == '_' || line[p - 1] == '.')) {
                            p--;
                        }
                    }

                    if (p < left_end) {
                        line.erase(left_end, (op_pos + op_len) - left_end);
                        if (p >= 4 && line.substr(p - 4, 4) == "not ") {
                            line.erase(p - 4, 4);
                        } else if (p >= 1 && line[p - 1] == '!') {
                            line.erase(p - 1, 1);
                        } else {
                            line.insert(p, "not ");
                        }
                        fixed = true;
                    }
                }
            }

            if (fixed) {
                push_edit(d, d.line, 1, static_cast<int>(orig.size()) + 1, line);
                count++;
                if (opts.verbose) {
                    std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": simplified redundant boolean comparison\n";
                }
            }
        }
    }

    // any-overuse: replace explicit 'any' annotations with an inferred type when verification succeeds
    for (auto& d : diags) {
        if (d.rule != "any-overuse") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        if (line_removed(d.line)) continue;
        std::string& line = lines[d.line - 1];
        std::string orig_line = line;
        bool fix_attempted = false;
        std::string fix_desc = "";

        if (d.message.find("Explicit 'any' dynamic type annotation on variable '") != std::string::npos) {
            std::string var_name;
            auto var_pos = d.message.find("variable '");
            if (var_pos != std::string::npos) {
                auto q1 = var_pos + 10;
                auto q2 = d.message.find('\'', q1);
                if (q2 != std::string::npos) var_name = d.message.substr(q1, q2 - q1);
            }
            if (!var_name.empty() && decls.vars_by_line.count(d.line)) {
                for (const auto& vd : decls.vars_by_line[d.line]) {
                    if (vd->name == var_name && vd->initializer) {
                        std::unordered_map<std::string, std::string> vtypes;
                        std::string inferred = infer_expression_type(vd->initializer, vtypes);
                        if (!inferred.empty() && inferred != "any") {
                            if (replace_var_annotation(line, var_name, "any", inferred)) {
                                fix_attempted = true;
                                fix_desc = "inferred variable '" + var_name + "' type as '" + inferred + "'";
                                break;
                            }
                        }
                    }
                }
            }
        } else if (d.message.find("has return type 'any'") != std::string::npos) {
            std::string func_name;
            auto q1 = d.message.find('\'');
            if (q1 != std::string::npos) {
                auto q2 = d.message.find('\'', q1 + 1);
                if (q2 != std::string::npos) func_name = d.message.substr(q1 + 1, q2 - q1 - 1);
            }
            if (!func_name.empty()) {
                std::shared_ptr<Frontend::AST::Statement> body = nullptr;
                std::unordered_map<std::string, std::string> local_vars;
                if (decls.funcs_by_line.count(d.line)) {
                    for (const auto& fd : decls.funcs_by_line[d.line]) {
                        if (fd->name == func_name) {
                            body = fd->body;
                            for (const auto& [pname, ptype] : fd->params) {
                                if (ptype && format_type(ptype) != "any") local_vars[pname] = format_type(ptype);
                                else {
                                    std::string p_inf;
                                    find_param_uses_in_stmt(pname, fd->body, p_inf);
                                    if (!p_inf.empty()) local_vars[pname] = p_inf;
                                }
                            }
                            if (fd->body) {
                                for (const auto& s : fd->body->statements) {
                                    if (auto vd = std::dynamic_pointer_cast<Frontend::AST::VarDeclaration>(s)) {
                                        if (vd->initializer) {
                                            std::string t = infer_expression_type(vd->initializer, local_vars);
                                            if (!t.empty()) local_vars[vd->name] = t;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
                if (body) {
                    std::vector<std::shared_ptr<Frontend::AST::ReturnStatement>> returns;
                    collect_return_statements(body, returns);
                    std::string inferred;
                    if (returns.empty()) {
                        inferred = "nil";
                    } else {
                        bool all_same = true;
                        for (const auto& ret : returns) {
                            std::string t = infer_expression_type(ret->value, local_vars);
                            if (t.empty()) { all_same = false; break; }
                            if (inferred.empty()) inferred = t;
                            else if (inferred != t) { all_same = false; break; }
                        }
                        if (!all_same) inferred = "";
                    }
                    if (!inferred.empty() && inferred != "any") {
                        if (replace_return_type_annotation(line, func_name, "any", inferred)) {
                            fix_attempted = true;
                            fix_desc = "inferred function '" + func_name + "' return type as '" + inferred + "'";
                        }
                    }
                }
            }
        } else if (d.message.find("uses dynamic 'any' type") != std::string::npos) {
            std::string param_name;
            auto q1 = d.message.find('\'');
            if (q1 != std::string::npos) {
                auto q2 = d.message.find('\'', q1 + 1);
                if (q2 != std::string::npos) param_name = d.message.substr(q1 + 1, q2 - q1 - 1);
            }
            if (!param_name.empty()) {
                std::shared_ptr<Frontend::AST::Statement> body = nullptr;
                if (decls.funcs_by_line.count(d.line)) {
                    for (const auto& fd : decls.funcs_by_line[d.line]) {
                        for (const auto& [pname, ptype] : fd->params) {
                            if (pname == param_name) {
                                body = fd->body;
                                break;
                            }
                        }
                        if (body) break;
                    }
                }
                if (body) {
                    std::string inferred;
                    find_param_uses_in_stmt(param_name, body, inferred);
                    if (!inferred.empty() && inferred != "any") {
                        if (replace_var_annotation(line, param_name, "any", inferred)) {
                            fix_attempted = true;
                            fix_desc = "inferred parameter '" + param_name + "' type as '" + inferred + "'";
                        }
                    }
                }
            }
        }

        if (fix_attempted) {
            if (verify_program_clean(d.file, lines)) {
                push_edit(d, d.line, 1, static_cast<int>(orig_line.size()) + 1, line);
                count++;
                if (opts.verbose) {
                    std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": " << fix_desc << "\n";
                }
            } else {
                line = orig_line;
            }
        }
    }

    // missing-return-type: insert inferred return type annotation when verification succeeds
    for (auto& d : diags) {
        if (d.rule != "missing-return-type") continue;
        if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
        if (line_removed(d.line)) continue;
        std::string& line = lines[d.line - 1];
        std::string orig_line = line;
        bool fix_attempted = false;
        std::string fix_desc = "";
        std::string func_name;
        auto q1 = d.message.find('\'');
        if (q1 != std::string::npos) {
            auto q2 = d.message.find('\'', q1 + 1);
            if (q2 != std::string::npos) func_name = d.message.substr(q1 + 1, q2 - q1 - 1);
        }
        if (!func_name.empty() && decls.funcs_by_line.count(d.line)) {
            for (const auto& fd : decls.funcs_by_line[d.line]) {
                if (fd->name == func_name && fd->body) {
                    std::unordered_map<std::string, std::string> local_vars;
                    for (const auto& [pname, ptype] : fd->params) {
                        if (ptype) local_vars[pname] = format_type(ptype);
                    }
                    std::vector<std::shared_ptr<Frontend::AST::ReturnStatement>> returns;
                    collect_return_statements(fd->body, returns);
                    std::string inferred;
                    if (returns.empty()) {
                        inferred = "nil";
                    } else {
                        bool all_same = true;
                        for (const auto& ret : returns) {
                            std::string t = infer_expression_type(ret->value, local_vars);
                            if (t.empty()) { all_same = false; break; }
                            if (inferred.empty()) inferred = t;
                            else if (inferred != t) { all_same = false; break; }
                        }
                        if (!all_same) inferred = "";
                    }
                    if (!inferred.empty() && inferred != "any") {
                        if (insert_return_type_annotation(line, func_name, inferred)) {
                            fix_attempted = true;
                            fix_desc = "added inferred return type ':" + inferred + "' to function '" + func_name + "'";
                        }
                    }
                    break;
                }
            }
        }
        if (fix_attempted) {
            if (verify_program_clean(d.file, lines)) {
                push_edit(d, d.line, 1, static_cast<int>(orig_line.size()) + 1, line);
                count++;
                if (opts.verbose) {
                    std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": " << fix_desc << "\n";
                }
            } else {
                line = orig_line;
            }
        }
    }

    // naming-convention: rename identifiers across the file
    {
        std::unordered_set<std::string> fixed_naming_symbols;
        for (auto& d : diags) {
            if (d.rule != "naming-convention") continue;
            if (d.line <= 0 || static_cast<size_t>(d.line) > lines.size()) continue;
            if (line_removed(d.line)) continue;
            std::string sym;
            auto q1 = d.message.find('\'');
            if (q1 != std::string::npos) {
                auto q2 = d.message.find('\'', q1 + 1);
                if (q2 != std::string::npos) {
                    sym = d.message.substr(q1 + 1, q2 - q1 - 1);
                }
            }
            if (!sym.empty() && fixed_naming_symbols.find(sym) == fixed_naming_symbols.end()) {
                fixed_naming_symbols.insert(sym);

                std::string target;
                if (d.message.find("Frame '") != std::string::npos || d.message.find("Trait '") != std::string::npos) {
                    target = to_pascal_case(sym);
                } else {
                    target = to_snake_case(sym);
                }

                if (!target.empty() && target != sym) {
                    std::vector<std::string> before = lines;
                    bool any_renamed = false;
                    for (auto& file_line : lines) {
                        if (rename_identifiers_in_line(file_line, sym, target)) {
                            any_renamed = true;
                        }
                    }
                    if (any_renamed) {
                        for (size_t li = 0; li < lines.size(); ++li) {
                            if (lines[li] != before[li]) {
                                push_edit(d, static_cast<int>(li) + 1, 1,
                                          static_cast<int>(before[li].size()) + 1, lines[li]);
                            }
                        }
                        count++;
                        if (opts.verbose) {
                            std::cout << cyan << "  [fix] " << reset << d.file << ":" << d.line << ": renamed '" << sym << "' to '" << target << "'\n";
                        }
                    }
                }
            }
        }
    }

    // Rebuild canonical, non-overlapping machine-applicable edits from the
    // original lines to the final fixed lines. Provisional edits recorded by
    // individual rules can overlap when several fixes touch one line.
    std::vector<std::vector<int>> touched_lines(diags.size());
    for (size_t di = 0; di < diags.size(); ++di) {
        for (const auto& e : diags[di].edits) {
            int a = std::max(1, e.startLine);
            int b = std::max(a, e.endLine);
            for (int l = a; l <= b; ++l) touched_lines[di].push_back(l);
        }
        diags[di].edits.clear();
    }

    std::vector<std::string> final_lines;
    final_lines.reserve(lines.size());
    for (const auto& ln : lines) {
        if (ln != "__LYMAR_REMOVED_LINE__") final_lines.push_back(ln);
    }

    struct RawEdit {
        int sl = 1, sc = 1, el = 1, ec = 1;
        std::string replacement;
    };
    std::vector<RawEdit> raw_edits;

    auto add_line_replacement = [&](size_t oi, size_t fi) {
        const std::string& a = original_lines[oi];
        const std::string& b = final_lines[fi];
        if (a == b) return;
        size_t prefix = 0;
        while (prefix < a.size() && prefix < b.size() && a[prefix] == b[prefix]) prefix++;
        size_t suffix = 0;
        while (suffix < a.size() - prefix && suffix < b.size() - prefix &&
               a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) suffix++;
        RawEdit re;
        re.sl = static_cast<int>(oi) + 1;
        re.sc = static_cast<int>(prefix) + 1;
        re.el = static_cast<int>(oi) + 1;
        re.ec = static_cast<int>(a.size() - suffix) + 1;
        re.replacement = b.substr(prefix, b.size() - prefix - suffix);
        raw_edits.push_back(std::move(re));
    };
    auto add_deletion = [&](size_t d0, size_t d1) {
        RawEdit re;
        re.sl = static_cast<int>(d0) + 1;
        re.sc = 1;
        // Span through the next line start so the line break is deleted too.
        // For a final line without a trailing newline, patch appliers clamp
        // the end position to end-of-file.
        re.el = static_cast<int>(d1) + 2;
        re.ec = 1;
        re.replacement = "";
        raw_edits.push_back(std::move(re));
    };
    auto add_insertion = [&](size_t before_orig, size_t f0, size_t f1) {
        std::string ins;
        for (size_t k = f0; k < f1; ++k) {
            ins += final_lines[k];
            ins += "\n";
        }
        RawEdit re;
        if (before_orig < original_lines.size()) {
            re.sl = static_cast<int>(before_orig) + 1;
            re.sc = 1;
            re.el = re.sl;
            re.ec = 1;
        } else if (!original_lines.empty()) {
            re.sl = static_cast<int>(original_lines.size());
            re.sc = static_cast<int>(original_lines.back().size()) + 1;
            re.el = re.sl;
            re.ec = re.sc;
        } else {
            re.sl = re.sc = re.el = re.ec = 1;
        }
        re.replacement = ins;
        raw_edits.push_back(std::move(re));
    };

    size_t n = original_lines.size();
    size_t m = final_lines.size();
    size_t pref = 0;
    while (pref < n && pref < m && original_lines[pref] == final_lines[pref]) pref++;
    size_t suf = 0;
    while (suf < n - pref && suf < m - pref &&
           original_lines[n - 1 - suf] == final_lines[m - 1 - suf]) suf++;
    size_t a_start = pref, a_end = n - suf;
    size_t b_start = pref, b_end = m - suf;
    size_t ac = a_end - a_start, bc = b_end - b_start;
    if (ac > 0 || bc > 0) {
        bool used_lcs = false;
        std::vector<std::pair<size_t, size_t>> matches;
        if (ac > 0 && bc > 0 && ac * bc <= 4000000ULL) {
            size_t cols = bc + 1;
            std::vector<uint32_t> dp((ac + 1) * (bc + 1), 0);
            for (size_t i = ac; i-- > 0;) {
                for (size_t j = bc; j-- > 0;) {
                    if (original_lines[a_start + i] == final_lines[b_start + j]) {
                        dp[i * cols + j] = dp[(i + 1) * cols + j + 1] + 1;
                    } else {
                        dp[i * cols + j] = std::max(dp[(i + 1) * cols + j], dp[i * cols + j + 1]);
                    }
                }
            }
            size_t i = 0, j = 0;
            while (i < ac && j < bc) {
                if (original_lines[a_start + i] == final_lines[b_start + j]) {
                    matches.emplace_back(i, j);
                    i++; j++;
                } else if (dp[(i + 1) * cols + j] >= dp[i * cols + j + 1]) {
                    i++;
                } else {
                    j++;
                }
            }
            used_lcs = true;
        }
        auto flush_segment = [&](size_t oi, size_t fj, size_t oi_end, size_t fj_end) {
            size_t oc = oi_end - oi;
            size_t fc = fj_end - fj;
            size_t pairs = std::min(oc, fc);
            for (size_t k = 0; k < pairs; ++k) add_line_replacement(a_start + oi + k, b_start + fj + k);
            if (oc > fc) add_deletion(a_start + oi + fc, a_start + oi_end - 1);
            else if (fc > oc) add_insertion(a_start + oi_end, b_start + fj + oc, b_start + fj_end);
        };
        if (used_lcs) {
            size_t oi = 0, fj = 0;
            for (const auto& mm : matches) {
                flush_segment(oi, fj, mm.first, mm.second);
                oi = mm.first + 1;
                fj = mm.second + 1;
            }
            flush_segment(oi, fj, ac, bc);
        } else {
            flush_segment(0, 0, ac, bc);
        }
    }

    if (edits_out) edits_out->resize(edits_out_base);
    for (const auto& re : raw_edits) {
        int chosen = -1;
        // Prefer a diagnostic that produced a provisional edit starting on this line.
        for (size_t di = 0; di < diags.size() && chosen < 0; ++di) {
            for (const auto& pe : touched_lines[di]) {
                if (pe == re.sl) { chosen = static_cast<int>(di); break; }
            }
        }
        for (size_t di = 0; di < diags.size() && chosen < 0; ++di) {
            for (int l : touched_lines[di]) {
                if (l >= re.sl && l <= re.el) { chosen = static_cast<int>(di); break; }
            }
        }
        for (size_t di = 0; di < diags.size() && chosen < 0; ++di) {
            if (diags[di].line == re.sl) chosen = static_cast<int>(di);
        }
        if (chosen >= 0) {
            Edit e;
            e.file = diags[chosen].file;
            e.startLine = re.sl;
            e.startColumn = re.sc;
            e.endLine = re.el;
            e.endColumn = re.ec;
            e.replacement = re.replacement;
            diags[chosen].edits.push_back(e);
            if (edits_out) edits_out->push_back(e);
        }
    }

    return count;
}

int Linter::applyEdits(std::vector<std::string>& lines,
                       const std::vector<LM::Error::Edit>& edits_in,
                       std::string* error_out) {
    // Safety policy: only machine-applicable edits marked safe are auto-applied.
    std::vector<LM::Error::Edit> safe_edits;
    for (const auto& ed : edits_in) {
        if (ed.safe) safe_edits.push_back(ed);
    }
    if (safe_edits.empty()) return 0;
    if (edits_in.empty()) return 0;
    if (lines.empty()) {
        if (error_out) *error_out = "no lines to edit";
        return -1;
    }

    // Validate every edit before changing anything.
    struct NormalizedEdit {
        LM::Error::Edit edit;
        int startLine;
        int startColumn;
        int endLine;
        int endColumn;
    };
    std::vector<NormalizedEdit> normalized;
    normalized.reserve(safe_edits.size());
    for (const auto& ed : safe_edits) {
        int sl = ed.startLine - 1;
        int el = ed.endLine - 1;
        if (sl < 0) sl = 0;
        if (el < sl) el = sl;
        if (sl >= (int)lines.size()) {
            if (error_out) *error_out = "start line out of range";
            return -1;
        }
        if (el >= (int)lines.size()) el = (int)lines.size() - 1;
        int sc = ed.startColumn - 1;
        int ec = ed.endColumn - 1;
        if (sc < 0) sc = 0;
        if (ec < sc) ec = sc;
        if (sc > (int)lines[sl].size()) sc = (int)lines[sl].size();
        if (ec > (int)lines[el].size()) ec = (int)lines[el].size();
        if (sl == el && sc > ec) {
            if (error_out) *error_out = "invalid edit range";
            return -1;
        }
        if (sl > el) {
            if (error_out) *error_out = "invalid edit range";
            return -1;
        }
        NormalizedEdit ne;
        ne.edit = ed;
        ne.startLine = sl;
        ne.startColumn = sc;
        ne.endLine = el;
        ne.endColumn = ec;
        normalized.push_back(ne);
    }

    // Detect overlapping edits in the original text.
    auto posLess = [](int lineA, int colA, int lineB, int colB) {
        if (lineA != lineB) return lineA < lineB;
        return colA < colB;
    };
    std::vector<NormalizedEdit> ascending = normalized;
    std::sort(ascending.begin(), ascending.end(), [](const NormalizedEdit& a, const NormalizedEdit& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        if (a.startColumn != b.startColumn) return a.startColumn < b.startColumn;
        if (a.endLine != b.endLine) return a.endLine < b.endLine;
        return a.endColumn < b.endColumn;
    });
    for (size_t i = 1; i < ascending.size(); ++i) {
        const NormalizedEdit& prev = ascending[i - 1];
        const NormalizedEdit& curr = ascending[i];
        bool sameStart = (prev.startLine == curr.startLine && prev.startColumn == curr.startColumn);
        bool overlaps = sameStart ||
            (posLess(curr.startLine, curr.startColumn, prev.endLine, prev.endColumn) &&
             posLess(prev.startLine, prev.startColumn, curr.endLine, curr.endColumn));
        if (overlaps) {
            if (error_out) *error_out = "overlapping edits";
            return -1;
        }
    }

    // Apply edits to a copy, from bottom to top, so earlier positions stay valid.
    std::vector<LM::Error::Edit> edits = safe_edits;
    std::sort(edits.begin(), edits.end(), [](const LM::Error::Edit& a, const LM::Error::Edit& b) {
        if (a.startLine != b.startLine) return a.startLine > b.startLine;
        return a.startColumn > b.startColumn;
    });
    // Keep normalized ranges aligned with the sorted edits.
    std::vector<NormalizedEdit> sortedNormalized = normalized;
    std::sort(sortedNormalized.begin(), sortedNormalized.end(), [](const NormalizedEdit& a, const NormalizedEdit& b) {
        if (a.startLine != b.startLine) return a.startLine > b.startLine;
        return a.startColumn > b.startColumn;
    });

    std::vector<std::string> working = lines;
    int applied = 0;
    for (size_t idx = 0; idx < sortedNormalized.size(); ++idx) {
        const NormalizedEdit& ne = sortedNormalized[idx];
        int sl = ne.startLine;
        int el = ne.endLine;
        int sc = ne.startColumn;
        int ec = ne.endColumn;
        if (working.empty()) {
            if (error_out) *error_out = "no lines to edit";
            return -1;
        }
        if (sl >= (int)working.size() || el >= (int)working.size()) {
            if (error_out) *error_out = "edit range out of range";
            return -1;
        }
        if (sc > (int)working[sl].size() || ec > (int)working[el].size()) {
            if (error_out) *error_out = "edit column out of range";
            return -1;
        }
        std::string before = working[sl].substr(0, sc);
        std::string after = working[el].substr(ec);
        std::vector<std::string> repl;
        std::string cur;
        for (char c : ne.edit.replacement) {
            if (c == (char)10) { repl.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        repl.push_back(cur);
        std::vector<std::string> seg;
        if (repl.size() == 1) {
            seg.push_back(before + repl[0] + after);
        } else {
            seg.push_back(before + repl[0]);
            for (size_t k = 1; k + 1 < repl.size(); ++k) seg.push_back(repl[k]);
            seg.push_back(repl.back() + after);
        }
        working.erase(working.begin() + sl, working.begin() + el + 1);
        working.insert(working.begin() + sl, seg.begin(), seg.end());
        applied++;
    }
    lines.swap(working);
    return applied;
}

} // namespace LM

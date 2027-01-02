#include "../type_checker.hh"
#include "../module_manager.hh"
#include <typeinfo>

using namespace LM::Frontend;

namespace LM {
namespace Frontend {

static std::vector<LM::Error::Edit> make_assignment_type_edit(const std::string& file,
                                                          const std::string& full_source,
                                                          size_t valueStart,
                                                          size_t valueEnd,
                                                          int line,
                                                          const std::string& line_source,
                                                          const std::string& type_name) {
    std::vector<LM::Error::Edit> out;
    size_t s = valueStart;
    size_t e = valueEnd;
    if (s == 0 || e == 0 || s >= e || e > full_source.size()) {
        // Fall back to the source line.
        const std::string& source = line_source;
        size_t eq = source.find('=');
        if (eq == std::string::npos) return out;
        s = eq + 1;
        while (s < source.size() && std::isspace((unsigned char)source[s])) s++;
        e = source.size();
        while (e > s && std::isspace((unsigned char)source[e - 1])) e--;
        if (e > s && source[e - 1] == ';') e--;
        while (e > s && std::isspace((unsigned char)source[e - 1])) e--;
        if (s >= e) return out;
        std::string val = source.substr(s, e - s);
        LM::Error::Edit ed;
        ed.file = file;
        ed.startLine = line;
        ed.startColumn = static_cast<int>(s) + 1;
        ed.endLine = line;
        ed.endColumn = static_cast<int>(e) + 1;
        ed.replacement = val + " as " + type_name;
        ed.safe = false;
        ed.confidence = 50;
        out.push_back(ed);
        return out;
    }
    std::string val = full_source.substr(s, e - s);
    LM::Error::Edit ed;
    ed.file = file;
    ed.startLine = line;
    // Column is 1-based within the line; convert offset to line column by finding line start.
    size_t line_start = full_source.rfind('\n', s == 0 ? 0 : s - 1);
    line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
    ed.startColumn = static_cast<int>(s - line_start) + 1;
    size_t end_line_start = full_source.rfind('\n', e == 0 ? 0 : e - 1);
    end_line_start = (end_line_start == std::string::npos) ? 0 : end_line_start + 1;
    ed.endLine = line;
    ed.endColumn = static_cast<int>(e - end_line_start) + 1;
    ed.replacement = val + " as " + type_name;
    ed.safe = false;
    ed.confidence = 50;
    out.push_back(ed);
    return out;
}

static std::vector<LM::Error::Edit> make_call_arg_type_edit(const std::string& file,
                                                           const std::string& full_source,
                                                           const std::vector<std::pair<size_t, size_t>>& spans,
                                                           size_t arg_index,
                                                           int line,
                                                           const std::string& line_source,
                                                           const std::string& type_name) {
    std::vector<LM::Error::Edit> out;
    if (arg_index < spans.size()) {
        size_t s = spans[arg_index].first;
        size_t e = spans[arg_index].second;
        if (s != 0 && e != 0 && s < e && e <= full_source.size()) {
            std::string arg_text = full_source.substr(s, e - s);
            LM::Error::Edit ed;
            ed.file = file;
            ed.startLine = line;
            size_t line_start = full_source.rfind('\n', s == 0 ? 0 : s - 1);
            line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
            ed.startColumn = static_cast<int>(s - line_start) + 1;
            size_t end_line_start = full_source.rfind('\n', e == 0 ? 0 : e - 1);
            end_line_start = (end_line_start == std::string::npos) ? 0 : end_line_start + 1;
            ed.endLine = line;
            ed.endColumn = static_cast<int>(e - end_line_start) + 1;
            ed.replacement = arg_text + " as " + type_name;
            ed.safe = false;
            ed.confidence = 50;
            out.push_back(ed);
            return out;
        }
    }
    // Fall back to the source line.
    const std::string& source = line_source;
    size_t open = source.find('(');
    size_t close = source.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close <= open) return out;
    std::vector<std::pair<size_t, size_t>> segs;
    size_t depth = 0;
    size_t seg_start = open + 1;
    for (size_t i = open + 1; i <= close; ++i) {
        char c = (i < close) ? source[i] : ',';
        if (i < close && (c == '(' || c == '[' || c == '{')) depth++;
        else if (i < close && (c == ')' || c == ']' || c == '}')) { if (depth > 0) depth--; }
        if (depth == 0 && (i == close || c == ',')) {
            size_t s = seg_start;
            size_t e = i;
            while (s < e && std::isspace((unsigned char)source[s])) s++;
            while (e > s && std::isspace((unsigned char)source[e - 1])) e--;
            if (s < e) segs.push_back({s, e});
            seg_start = i + 1;
        }
    }
    if (arg_index >= segs.size()) return out;
    size_t s = segs[arg_index].first;
    size_t e = segs[arg_index].second;
    std::string arg_text = source.substr(s, e - s);
    LM::Error::Edit ed;
    ed.file = file;
    ed.startLine = line;
    ed.startColumn = static_cast<int>(s) + 1;
    ed.endLine = line;
    ed.endColumn = static_cast<int>(e) + 1;
    ed.replacement = arg_text + " as " + type_name;
    ed.safe = false;
    ed.confidence = 50;
    out.push_back(ed);
    return out;
}

TypePtr TypeChecker::check_expression(std::shared_ptr<LM::Frontend::AST::Expression> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    TypePtr type = nullptr;
    
    if (auto literal = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr)) {
        type = check_literal_expr(literal, expected_type);
    } else if (auto typelit = std::dynamic_pointer_cast<LM::Frontend::AST::TypeLiteralExpr>(expr)) {
        // `type { ... }` is a stage-0 construct: the fold executor consumes it inside a
        // staged fn returning `type`. Anywhere else it has no runtime meaning.
        if (typelit->resolvedType) {
            expr->inferred_type = type_system.ANY_TYPE;
            return type_system.ANY_TYPE;
        }
        add_error("type constructor expression is only valid inside a staged fn returning type", expr->line);
        expr->inferred_type = type_system.ANY_TYPE;
        return type_system.ANY_TYPE;
    } else if (auto call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(expr)) {
        type = check_call_expr(call, expected_type);
    } else if (auto variable = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr)) {
        type = check_variable_expr(variable, expected_type);
    } else if (auto this_expr = std::dynamic_pointer_cast<LM::Frontend::AST::ThisExpr>(expr)) {
        // Handle 'this' reference in frame methods
        if (current_frame) {
            const FrameInfo* sfi = lookup_frame_info(current_frame->name);
            type = type_system.createFrameType(sfi ? sfi->name : current_frame->name);
            for (auto& captures : lambda_captures_stack) {
                if (std::find(captures.begin(), captures.end(), "self") == captures.end()) {
                    captures.push_back("self");
                }
            }
        } else {
            add_error("'this' can only be used inside frame methods", expr->line);
            type = type_system.ANY_TYPE;
        }
    } else if (auto binary = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr)) {
        type = check_binary_expr(binary, expected_type);
    } else if (auto unary = std::dynamic_pointer_cast<LM::Frontend::AST::UnaryExpr>(expr)) {
        type = check_unary_expr(unary, expected_type);
    } else if (auto assign = std::dynamic_pointer_cast<LM::Frontend::AST::AssignExpr>(expr)) {
        type = check_assign_expr(assign);
    } else if (auto grouping = std::dynamic_pointer_cast<LM::Frontend::AST::GroupingExpr>(expr)) {
        type = check_grouping_expr(grouping, expected_type);
    } else if (auto member = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr)) {
        type = check_member_expr(member);
    } else if (auto index = std::dynamic_pointer_cast<LM::Frontend::AST::IndexExpr>(expr)) {
        type = check_index_expr(index);
    } else if (auto list = std::dynamic_pointer_cast<LM::Frontend::AST::ListExpr>(expr)) {
        type = check_list_expr(list, expected_type);
    } else if (auto tuple = std::dynamic_pointer_cast<LM::Frontend::AST::TupleExpr>(expr)) {
        type = check_tuple_expr(tuple);
    } else if (auto dict = std::dynamic_pointer_cast<LM::Frontend::AST::DictExpr>(expr)) {
        type = check_dict_expr(dict);
    } else if (auto range = std::dynamic_pointer_cast<LM::Frontend::AST::RangeExpr>(expr)) {
        type = check_range_expr(range);
    } else if (auto interpolated = std::dynamic_pointer_cast<LM::Frontend::AST::InterpolatedStringExpr>(expr)) {
        type = check_interpolated_string_expr(interpolated);
    } else if (auto lambda = std::dynamic_pointer_cast<LM::Frontend::AST::LambdaExpr>(expr)) {
        type = check_lambda_expr(lambda);
    } else if (auto error_construct = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorConstructExpr>(expr)) {
        type = check_error_construct_expr(error_construct);
    } else if (auto ok_construct = std::dynamic_pointer_cast<LM::Frontend::AST::OkConstructExpr>(expr)) {
        type = check_ok_construct_expr(ok_construct);
    } else if (auto fallible = std::dynamic_pointer_cast<LM::Frontend::AST::FallibleExpr>(expr)) {
        type = check_fallible_expr(fallible);
    } else if (auto cast = std::dynamic_pointer_cast<LM::Frontend::AST::CastExpr>(expr)) {
        type = check_cast_expr(cast);
    } else if (auto frame_inst = std::dynamic_pointer_cast<LM::Frontend::AST::FrameInstantiationExpr>(expr)) {
        type = check_frame_instantiation_expr(frame_inst);
    } else if (auto staged_expr = std::dynamic_pointer_cast<LM::Frontend::AST::StagedExpr>(expr)) {
        type = check_staged_expr(staged_expr);
    } else if (auto hole = std::dynamic_pointer_cast<LM::Frontend::AST::TypedHoleExpr>(expr)) {
        hole->expected_type = expected_type ? expected_type : type_system.ANY_TYPE;
        hole->lexical_bindings.clear();
        for (const auto& var_name : get_visible_variables()) {
            TypePtr t = lookup_variable(var_name);
            if (t) hole->lexical_bindings.push_back({var_name, t});
        }
        type = hole->expected_type;
    } else if (auto error_expr = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorExpr>(expr)) {
        if (error_expr->column > 0) {
        add_error(error_expr->message.empty() ? std::string("Invalid expression.") : error_expr->message,
                  error_expr->line, error_expr->column, "", error_expr->lexeme, "");
    } else {
        add_error(error_expr->message.empty() ? std::string("Invalid expression.") : error_expr->message, error_expr->line);
    }
        type = type_system.ANY_TYPE;
    } else {
        add_error(std::string("Unknown expression type [diag] ") + typeid(*expr).name(), expr->line);
        type = type_system.NIL_TYPE; // Default fallback
    }
    
    // Set the inferred type on the expression node
    expr->inferred_type = type;
    
    return type;
}

TypePtr TypeChecker::check_expression_with_expected_type(std::shared_ptr<LM::Frontend::AST::Expression> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    TypePtr type = nullptr;
    
    if (auto literal = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr)) {
        type = check_literal_expr_with_expected_type(literal, expected_type);
    } else if (auto call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(expr)) {
        type = check_call_expr(call, expected_type);
    } else if (auto variable = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr)) {
        type = check_variable_expr(variable, expected_type);
    } else if (auto binary = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr)) {
        type = check_binary_expr(binary, expected_type);
    } else if (auto unary = std::dynamic_pointer_cast<LM::Frontend::AST::UnaryExpr>(expr)) {
        type = check_unary_expr(unary, expected_type);
    } else if (auto assign = std::dynamic_pointer_cast<LM::Frontend::AST::AssignExpr>(expr)) {
        type = check_assign_expr(assign);
    } else if (auto grouping = std::dynamic_pointer_cast<LM::Frontend::AST::GroupingExpr>(expr)) {
        type = check_grouping_expr(grouping, expected_type);
    } else if (auto member = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr)) {
        type = check_member_expr(member);
    } else if (auto index = std::dynamic_pointer_cast<LM::Frontend::AST::IndexExpr>(expr)) {
        type = check_index_expr(index);
    } else if (auto list = std::dynamic_pointer_cast<LM::Frontend::AST::ListExpr>(expr)) {
        type = check_list_expr(list, expected_type);
    } else if (auto tuple = std::dynamic_pointer_cast<LM::Frontend::AST::TupleExpr>(expr)) {
        type = check_tuple_expr(tuple);
    } else if (auto dict = std::dynamic_pointer_cast<LM::Frontend::AST::DictExpr>(expr)) {
        type = check_dict_expr(dict);
    } else if (auto range = std::dynamic_pointer_cast<LM::Frontend::AST::RangeExpr>(expr)) {
        type = check_range_expr(range);
    } else if (auto interpolated = std::dynamic_pointer_cast<LM::Frontend::AST::InterpolatedStringExpr>(expr)) {
        type = check_interpolated_string_expr(interpolated);
    } else if (auto lambda = std::dynamic_pointer_cast<LM::Frontend::AST::LambdaExpr>(expr)) {
        type = check_lambda_expr(lambda);
    } else if (auto error_construct = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorConstructExpr>(expr)) {
        type = check_error_construct_expr(error_construct);
    } else if (auto ok_construct = std::dynamic_pointer_cast<LM::Frontend::AST::OkConstructExpr>(expr)) {
        type = check_ok_construct_expr(ok_construct);
    } else if (auto fallible = std::dynamic_pointer_cast<LM::Frontend::AST::FallibleExpr>(expr)) {
        type = check_fallible_expr(fallible);
    } else if (auto cast = std::dynamic_pointer_cast<LM::Frontend::AST::CastExpr>(expr)) {
        type = check_cast_expr(cast);
    } else if (auto frame_inst = std::dynamic_pointer_cast<LM::Frontend::AST::FrameInstantiationExpr>(expr)) {
        type = check_frame_instantiation_expr(frame_inst);
    } else if (auto staged_expr = std::dynamic_pointer_cast<LM::Frontend::AST::StagedExpr>(expr)) {
        type = check_staged_expr(staged_expr);
    } else if (auto hole = std::dynamic_pointer_cast<LM::Frontend::AST::TypedHoleExpr>(expr)) {
        hole->expected_type = expected_type ? expected_type : type_system.ANY_TYPE;
        hole->lexical_bindings.clear();
        for (const auto& var_name : get_visible_variables()) {
            TypePtr t = lookup_variable(var_name);
            if (t) hole->lexical_bindings.push_back({var_name, t});
        }
        type = hole->expected_type;
    } else if (auto error_expr = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorExpr>(expr)) {
        if (error_expr->column > 0) {
        add_error(error_expr->message.empty() ? std::string("Invalid expression.") : error_expr->message,
                  error_expr->line, error_expr->column, "", error_expr->lexeme, "");
    } else {
        add_error(error_expr->message.empty() ? std::string("Invalid expression.") : error_expr->message, error_expr->line);
    }
        type = type_system.ANY_TYPE;
    } else {
        add_error(std::string("Unknown expression type [diag] ") + typeid(*expr).name(), expr->line);
        type = type_system.NIL_TYPE; // Default fallback
    }
    
    // Set the inferred type on the expression node
    expr->inferred_type = type;
    
    return type;
}

TypePtr TypeChecker::check_literal_expr(std::shared_ptr<LM::Frontend::AST::LiteralExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    // Set type based on the literal value and token type
    if (std::holds_alternative<std::string>(expr->value)) {
        const std::string& str = std::get<std::string>(expr->value);
        
        // Use the token type to determine the correct type
        switch (expr->literalType) {
            case TokenType::INT_LITERAL:
            case TokenType::HEX_LITERAL:
                if (expected_type && is_decimal_type(expected_type)) {
                    expr->inferred_type = expected_type;
                    return expected_type;
                }
                expr->inferred_type = type_system.INT64_TYPE;
                return type_system.INT64_TYPE;
                
            case TokenType::FLOAT_LITERAL:
            case TokenType::SCIENTIFIC_LITERAL:
                if (expected_type && is_decimal_type(expected_type)) {
                    expr->inferred_type = expected_type;
                    return expected_type;
                }
                expr->inferred_type = type_system.FLOAT64_TYPE;
                return type_system.FLOAT64_TYPE;
                
            default:
                // Non-numeric string literal
                expr->inferred_type = type_system.STRING_TYPE;
                return type_system.STRING_TYPE;
        }
    } else if (std::holds_alternative<bool>(expr->value)) {
        expr->inferred_type = type_system.BOOL_TYPE;
        return type_system.BOOL_TYPE;
    } else if (std::holds_alternative<std::nullptr_t>(expr->value)) {
        expr->inferred_type = type_system.NIL_TYPE;
        return type_system.NIL_TYPE;
    }
    
    expr->inferred_type = type_system.NIL_TYPE;
    return type_system.NIL_TYPE;
}

TypePtr TypeChecker::check_literal_expr_with_expected_type(std::shared_ptr<LM::Frontend::AST::LiteralExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    // Set type based on the literal value and token type, considering expected type
    if (std::holds_alternative<std::string>(expr->value)) {
        const std::string& str = std::get<std::string>(expr->value);
        
        // Use the token type to determine the correct type
        switch (expr->literalType) {
            case TokenType::INT_LITERAL:
            case TokenType::HEX_LITERAL: {
                // If we have an expected type and it's an integer type or decimal type, use it
                if (expected_type && (is_integer_type(expected_type) || is_decimal_type(expected_type))) {
                    expr->inferred_type = expected_type;
                    return expected_type;
                }
                // Otherwise, default to INT64_TYPE
                expr->inferred_type = type_system.INT64_TYPE;
                return type_system.INT64_TYPE;
            }
                
            case TokenType::FLOAT_LITERAL:
            case TokenType::SCIENTIFIC_LITERAL: {
                // If we have an expected type and it's a float type or decimal type, use it
                if (expected_type && (is_float_type(expected_type) || is_decimal_type(expected_type))) {
                    expr->inferred_type = expected_type;
                    return expected_type;
                }
                // Otherwise, default to FLOAT64_TYPE
                expr->inferred_type = type_system.FLOAT64_TYPE;
                return type_system.FLOAT64_TYPE;
            }
                
            default:
                // Non-numeric string literal
                expr->inferred_type = type_system.STRING_TYPE;
                return type_system.STRING_TYPE;
        }
    } else if (std::holds_alternative<bool>(expr->value)) {
        expr->inferred_type = type_system.BOOL_TYPE;
        return type_system.BOOL_TYPE;
    } else if (std::holds_alternative<std::nullptr_t>(expr->value)) {
        expr->inferred_type = type_system.NIL_TYPE;
        return type_system.NIL_TYPE;
    }
    
    expr->inferred_type = type_system.NIL_TYPE;
    return type_system.NIL_TYPE;
}

TypePtr TypeChecker::check_variable_expr(std::shared_ptr<LM::Frontend::AST::VariableExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;

    // Check for module alias access (e.g., math in math.add), but allow local variables to shadow it
    bool is_local_shadow = false;
    for (Scope* s = current_scope.get(); s && s->parent; s = s->parent.get()) {
        if (s->variables.count(expr->name)) {
            is_local_shadow = true;
            break;
        }
    }

    if (import_aliases.count(expr->name) && !is_local_shadow) {
        TypePtr type = type_system.createFrameType(expr->name);
        expr->inferred_type = type;
        return type;
    }

    // Check if it's an imported frame or function name (without prefix), but allow local variables to shadow it
    auto it = current_program_->imported_symbols.find(expr->name);
    if (it != current_program_->imported_symbols.end() && !is_local_shadow) {
        if (auto frame = std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(it->second)) {
            TypePtr type = type_system.createFrameType(canonical_symbol_name(expr->name, it->second));
            expr->inferred_type = type;
            return type;
        }
    }
    
    // Check if this is a reference
    // Check if variable is defined in an outer function scope
    Scope* outer_scope = current_scope.get();
    while (outer_scope) {
        auto it_var = outer_scope->variables.find(expr->name);
        if (it_var != outer_scope->variables.end()) {
            if (outer_scope->function != current_function && outer_scope->function != nullptr && current_function != nullptr) {
                if (lambda_captures_stack.empty()) {
                    add_error("closure_capture: Nested function cannot capture variable '" + expr->name + "' from outer scope. Use lambdas instead", expr->line);
                    return nullptr;
                }
            }
            break;
        }
        outer_scope = outer_scope->parent.get();
    }
    
    
    TypePtr type = nullptr;
    // 1. Context-based disambiguation for Enum variants
    TypePtr context_type = expected_type ? expected_type : current_return_type;
    if (context_type && context_type->tag == TypeTag::Enum) {
        if (auto* et = std::get_if<EnumType>(&context_type->extra)) {
            std::string qualified = et->name + "." + expr->name;
            type = lookup_variable(qualified);
        }
    }

    if (!type) type = lookup_variable(expr->name);
    
    // Resolve enum variants
    if (!type) {
        // 1. Try to resolve via expected type context
        if (expected_type && expected_type->tag == TypeTag::Enum) {
            auto enumInfoPtr = std::get_if<EnumType>(&expected_type->extra);
            if (enumInfoPtr) {
                for (const auto& v : enumInfoPtr->values) {
                    if (v == expr->name) {
                        type = expected_type;
                        // But wait! If it's a constructor (has types), we need the constructor type
                        if (!enumInfoPtr->variantTypes.at(v).empty()) {
                            type = variable_types[enumInfoPtr->name + "." + v];
                        }
                        break;
                    }
                }
            }
        }
    }
    
    if (!type) {
        // 2. Try to resolve via variant_owners tracking
        auto it = variant_owners.find(expr->name);
        if (it != variant_owners.end()) {
            if (it->second.size() == 1) {
                // Unambiguous variant from a single enum
                TypePtr owner = it->second[0];
                auto enumInfoPtr = std::get_if<EnumType>(&owner->extra);
                if (!enumInfoPtr->variantTypes.at(expr->name).empty()) {
                    type = variable_types[enumInfoPtr->name + "." + expr->name];
                } else type = owner;
            } else if (it->second.size() > 1) {
                add_error("Ambiguous variant reference: '" + expr->name + "' is defined in multiple enums.", expr->line);
                return nullptr;
            }
        }
    }

    if (!type) {
        // Check if it's a type name or a qualified name
        type = type_system.getType(expr->name);
        if (type && (type->tag == TypeTag::Nil)) type = nullptr;
        // A bare frame name resolves to its canonical module-qualified identity
        // so the type cannot be confused with same-named frames elsewhere.
        if (type && type->tag == TypeTag::Frame) {
            if (const FrameInfo* fi = lookup_frame_info(expr->name)) {
                if (fi->name != expr->name) {
                    type = type_system.createFrameType(fi->name);
                }
            }
        }
    }

    // Fallback to global variable lookup (which includes qualified names like Status.Pending)
    if (!type) {
        auto it = variable_types.find(expr->name);
        if (it != variable_types.end()) {
            type = it->second;
        }
    }

    // Bare user-defined type names used as values (e.g. `Money { cents: 1 }` object
    // constructors, or a staged type constructor's frame argument). Frame lookups only
    // run at check time, so the fold executor cannot see them; mirror it here.
    if (!type) {
        auto ct = constant_types_.find(expr->name);
        if (ct != constant_types_.end()) {
            expr->inferred_type = ct->second;
            return ct->second;
        }
        if (const FrameInfo* fi = lookup_frame_info(expr->name)) {
            type = type_system.createFrameType(fi->name);
            expr->inferred_type = type;
            return type;
        }
    }

    if (!type) {
        undefined_symbols.insert(expr->name);
        std::vector<std::string> candidates = get_visible_variables();
        std::string suggestion = find_similar_name(expr->name, candidates);

        std::string msg = "cannot find variable `" + expr->name + "`";
        msg += "\n\n= reason: variable is not declared in this scope";
        if (!suggestion.empty()) {
            msg += "\n= help: did you mean `" + suggestion + "`?";
        } else {
            msg += "\n= help: make sure `" + expr->name + "` is declared before it is used";
        }
        std::vector<LM::Error::Edit> _edits;
        if (!suggestion.empty() && checking_call_callee_) {
            std::string _ctx = get_code_context(expr->line);
            size_t _pos = _ctx.find(expr->name);
            if (_pos == std::string::npos) _pos = 0;
            LM::Error::Edit _e;
            _e.file = current_file_path;
            _e.startLine = expr->line;
            _e.startColumn = static_cast<int>(_pos) + 1;
            _e.endLine = expr->line;
            _e.endColumn = _e.startColumn + static_cast<int>(expr->name.size());
            _e.replacement = suggestion;
            _e.safe = true;
            _e.confidence = 90;
            _edits.push_back(_e);
        }
        add_error(msg, expr->line, 0, get_code_context(expr->line), expr->name, "", _edits);
        return nullptr;
    }
    
    // Check memory safety before using the variable

    // Track captures for lambda lowering: only variables resolved from outer scopes
    if (!lambda_captures_stack.empty() && should_capture_variable(expr->name)) {
        auto& captures = lambda_captures_stack.back();
        if (std::find(captures.begin(), captures.end(), expr->name) == captures.end()) {
            captures.push_back(expr->name);
        }
    }
    
    expr->inferred_type = type;
    return type;
}

// Resolves a compile-time enum value. Stage 0 needs this because an enum variant is neither a
// literal nor a numeric constant: without it `if (CURRENT_PLATFORM == TargetPlatform.Linux)` can
// never fold, and the branch survives to the runtime it was supposed to be stripped for.
bool TypeChecker::try_stage0_enum_value(const std::shared_ptr<LM::Frontend::AST::Expression>& e,
                                        long long& out_tag, std::string& out_enum_name) {
    if (!e) return false;
    if (auto member = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(e)) {
        auto owner = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(member->object);
        if (!owner) return false;
        TypePtr enum_type = type_system.getType(owner->name);
        if (!enum_type || enum_type->tag != ::TypeTag::Enum) return false;
        auto* info = std::get_if<EnumType>(&enum_type->extra);
        if (!info) return false;
        // A variant with associated values is a constructor call, not a compile-time value.
        auto arity = info->variantTypes.find(member->name);
        if (arity != info->variantTypes.end() && !arity->second.empty()) return false;
        for (size_t i = 0; i < info->values.size(); ++i) {
            if (info->values[i] == member->name) {
                out_tag = static_cast<long long>(i);
                out_enum_name = info->name;
                return true;
            }
        }
        return false;
    }
    if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(e)) {
        auto it = constant_enums_.find(var->name);
        if (it == constant_enums_.end()) return false;
        out_tag = it->second.second;
        out_enum_name = it->second.first;
        return true;
    }
    return false;
}

bool evaluate_const_expr(std::shared_ptr<LM::Frontend::AST::Expression> expr, long long& out_int, double& out_double, bool& is_int, TypeChecker* checker) {
    if (!expr) return false;

    // Use a compile-time-folded constant if the type checker produced one (e.g. a
    // call to a pure/staged function that was folded during type checking).
    if (auto call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(expr)) {
        if (call->foldedConst) expr = call->foldedConst;
    }

    if (auto grouping = std::dynamic_pointer_cast<LM::Frontend::AST::GroupingExpr>(expr)) {
        return evaluate_const_expr(grouping->expression, out_int, out_double, is_int, checker);
    }

    if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr)) {
        if (checker) {
            auto it_int = checker->constant_ints.find(var->name);
            if (it_int != checker->constant_ints.end()) {
                out_int = it_int->second;
                is_int = true;
                return true;
            }
            auto it_double = checker->constant_doubles.find(var->name);
            if (it_double != checker->constant_doubles.end()) {
                out_double = it_double->second;
                is_int = false;
                return true;
            }
        }
    } else if (auto member = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr)) {
        // Module-constant access (`alias.CONST`): the alias resolves to a
        // module path; constants are looked up in the cross-module registry
        // recorded by ModuleManager (each module has its own TypeChecker, so
        // the checker's local constant_ints only covers same-module consts).
        // Re-exports are followed via the module's reexport_sources map.
        if (checker) {
            if (auto obj = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(member->object)) {
                auto alias_it = checker->get_import_aliases().find(obj->name);
                if (alias_it != checker->get_import_aliases().end()) {
                    auto& mm = ModuleManager::getInstance();
                    std::string mod_path = alias_it->second;
                    if (auto mod = mm.get_module(mod_path)) {
                        auto rs = mod->reexport_sources.find(member->name);
                        if (rs != mod->reexport_sources.end()) mod_path = rs->second;
                    }
                    if (auto ints = mm.module_int_constants(mod_path)) {
                        auto it_int = ints->find(member->name);
                        if (it_int != ints->end()) {
                            out_int = it_int->second;
                            is_int = true;
                            return true;
                        }
                    }
                    if (auto dbls = mm.module_double_constants(mod_path)) {
                        auto it_double = dbls->find(member->name);
                        if (it_double != dbls->end()) {
                            out_double = it_double->second;
                            is_int = false;
                            return true;
                        }
                    }
                }
            }
        }
    } else if (auto literal = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr)) {
        if (std::holds_alternative<bool>(literal->value)) {
            out_int = std::get<bool>(literal->value) ? 1 : 0;
            is_int = true;
            return true;
        } else if (literal->literalType == TokenType::INT_LITERAL || literal->literalType == TokenType::HEX_LITERAL) {
            try {
                if (std::holds_alternative<std::string>(literal->value)) {
                    std::string s_val = std::get<std::string>(literal->value);
                    if (s_val.rfind("0x", 0) == 0 || s_val.rfind("0X", 0) == 0) {
                        out_int = std::stoll(s_val, nullptr, 16);
                    } else {
                        out_int = std::stoll(s_val);
                    }
                    is_int = true;
                    return true;
                }
            } catch (...) {
                return false;
            }
        } else if (literal->literalType == TokenType::FLOAT_LITERAL || literal->literalType == TokenType::SCIENTIFIC_LITERAL) {
            try {
                if (std::holds_alternative<std::string>(literal->value)) {
                    std::string s_val = std::get<std::string>(literal->value);
                    out_double = std::stod(s_val);
                    is_int = false;
                    return true;
                }
            } catch (...) {
                return false;
            }
        }
    } else if (auto unary = std::dynamic_pointer_cast<LM::Frontend::AST::UnaryExpr>(expr)) {
        long long right_int = 0;
        double right_double = 0.0;
        bool right_is_int = false;
        if (evaluate_const_expr(unary->right, right_int, right_double, right_is_int, checker)) {
            if (unary->op == TokenType::MINUS) {
                if (right_is_int) {
                    out_int = -right_int;
                    is_int = true;
                } else {
                    out_double = -right_double;
                    is_int = false;
                }
                return true;
            } else if (unary->op == TokenType::TILDE) {
                if (right_is_int) {
                    out_int = ~right_int;
                    is_int = true;
                    return true;
                }
            } else if (unary->op == TokenType::BANG || unary->op == TokenType::NOT) {
                bool val_truthy = right_is_int ? (right_int != 0) : (right_double != 0.0);
                out_int = val_truthy ? 0 : 1;
                is_int = true;
                return true;
            }
        }
    } else if (auto binary = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr)) {
        // Enum equality folds on enum identity -- same enum, same variant -- which mirrors the
        // structural lowering the LIR generator emits for `==`/`!=` on enum operands. Deliberately
        // narrow: mixed enum/int equality is not folded, because the runtime answers those by value
        // kind and stage 0 must not invent a cheaper answer.
        if (checker && (binary->op == TokenType::EQUAL_EQUAL || binary->op == TokenType::BANG_EQUAL)) {
            long long left_tag = 0, right_tag = 0;
            std::string left_enum, right_enum;
            if (checker->try_stage0_enum_value(binary->left, left_tag, left_enum) &&
                checker->try_stage0_enum_value(binary->right, right_tag, right_enum)) {
                const bool same_variant = (left_tag == right_tag) && (left_enum == right_enum);
                const bool want_eq = (binary->op == TokenType::EQUAL_EQUAL);
                out_int = (want_eq == same_variant) ? 1 : 0;
                is_int = true;
                return true;
            }
        }

        // Short-circuit const propagation for `and`/`or`: the runtime skips
        // the right operand when the left decides the result, so a constant
        // left operand determines the fold without evaluating the right.
        if (binary->op == TokenType::AND || binary->op == TokenType::OR) {
            long long li = 0; double ld = 0.0; bool li_is_int = false;
            if (evaluate_const_expr(binary->left, li, ld, li_is_int, checker)) {
                bool ltruth = li_is_int ? (li != 0) : (ld != 0.0);
                bool is_and = (binary->op == TokenType::AND);
                if ((is_and && !ltruth) || (!is_and && ltruth)) {
                    out_int = ltruth ? 1 : 0;
                    is_int = true;
                    return true;
                }
                long long ri = 0; double rd = 0.0; bool ri_is_int = false;
                if (evaluate_const_expr(binary->right, ri, rd, ri_is_int, checker)) {
                    bool rtruth = ri_is_int ? (ri != 0) : (rd != 0.0);
                    out_int = rtruth ? 1 : 0;
                    is_int = true;
                    return true;
                }
            }
            return false;
        }

        long long left_int = 0, right_int = 0;

        double left_double = 0.0, right_double = 0.0;

        bool left_is_int = false, right_is_int = false;



        if (evaluate_const_expr(binary->left, left_int, left_double, left_is_int, checker) &&

            evaluate_const_expr(binary->right, right_int, right_double, right_is_int, checker)) {

            bool both_int = left_is_int && right_is_int;
            // Logical and Comparison operators
            switch (binary->op) {
                case TokenType::AND: {
                    bool l = left_is_int ? (left_int != 0) : (left_double != 0.0);
                    bool r = right_is_int ? (right_int != 0) : (right_double != 0.0);
                    out_int = (l && r) ? 1 : 0;
                    is_int = true;
                    return true;
                }
                case TokenType::OR: {
                    bool l = left_is_int ? (left_int != 0) : (left_double != 0.0);
                    bool r = right_is_int ? (right_int != 0) : (right_double != 0.0);
                    out_int = (l || r) ? 1 : 0;
                    is_int = true;
                    return true;
                }
                case TokenType::EQUAL_EQUAL: {
                    if (both_int) {
                        out_int = (left_int == right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (std::abs(l - r) < 1e-9) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                case TokenType::BANG_EQUAL: {
                    if (both_int) {
                        out_int = (left_int != right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (std::abs(l - r) >= 1e-9) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                case TokenType::LESS: {
                    if (both_int) {
                        out_int = (left_int < right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (l < r) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                case TokenType::LESS_EQUAL: {
                    if (both_int) {
                        out_int = (left_int <= right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (l <= r) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                case TokenType::GREATER: {
                    if (both_int) {
                        out_int = (left_int > right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (l > r) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                case TokenType::GREATER_EQUAL: {
                    if (both_int) {
                        out_int = (left_int >= right_int) ? 1 : 0;
                    } else {
                        double l = left_is_int ? (double)left_int : left_double;
                        double r = right_is_int ? (double)right_int : right_double;
                        out_int = (l >= r) ? 1 : 0;
                    }
                    is_int = true;
                    return true;
                }
                default: break;
            }

            if (!both_int) {
                double l = left_is_int ? (double)left_int : left_double;
                double r = right_is_int ? (double)right_int : right_double;
                is_int = false;
                switch (binary->op) {
                    case TokenType::PLUS: out_double = l + r; return true;
                    case TokenType::MINUS: out_double = l - r; return true;
                    case TokenType::STAR: out_double = l * r; return true;
                    case TokenType::SLASH:
                        if (r == 0.0) return false;
                        out_double = l / r; return true;
                    default: return false;
                }
            } else {
                is_int = true;
                switch (binary->op) {
                    case TokenType::PLUS: out_int = left_int + right_int; return true;
                    case TokenType::MINUS: out_int = left_int - right_int; return true;
                    case TokenType::STAR: out_int = left_int * right_int; return true;
                    case TokenType::SLASH:
                        if (right_int == 0) return false;
                        out_int = left_int / right_int; return true;
                    case TokenType::MODULUS:
                        if (right_int == 0) return false;
                        out_int = left_int % right_int; return true;
                    case TokenType::LESS_LESS:
                        out_int = left_int << right_int; return true;
                    case TokenType::GREATER_GREATER:
                        out_int = left_int >> right_int; return true;
                    case TokenType::AMPERSAND:
                        out_int = left_int & right_int; return true;
                    case TokenType::PIPE:
                        out_int = left_int | right_int; return true;
                    case TokenType::CARET:
                        out_int = left_int ^ right_int; return true;
                    default: return false;
                }
            }
        }
    }
    return false;
}

TypePtr TypeChecker::check_binary_expr(std::shared_ptr<LM::Frontend::AST::BinaryExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;

    TypePtr left_expected = nullptr;
    switch (expr->op) {
        case TokenType::PLUS:
        case TokenType::MINUS:
        case TokenType::STAR:
        case TokenType::SLASH:
        case TokenType::MODULUS:
            left_expected = expected_type;
            break;
        case TokenType::AND:
        case TokenType::OR:
            left_expected = type_system.BOOL_TYPE;
            break;
        default:
            break;
    }

    TypePtr left_type = check_expression(expr->left, left_expected);

    // Verify compile-time constant evaluation for safety constraints (Phase 3.D)
    long long left_int = 0, right_int = 0;
    double left_double = 0.0, right_double = 0.0;
    bool left_is_int = false, right_is_int = false;

    bool has_left_const = evaluate_const_expr(expr->left, left_int, left_double, left_is_int, this);
    // `and`/`or` short-circuit at runtime: do not evaluate or diagnose the right
    // operand when the constant left operand already decides the result.
    bool short_circuits = false;
    if (has_left_const && (expr->op == TokenType::AND || expr->op == TokenType::OR)) {
        bool ltruth = left_is_int ? (left_int != 0) : (left_double != 0.0);
        short_circuits = (expr->op == TokenType::AND) ? !ltruth : ltruth;
    }

    TypePtr right_expected = left_type;
    if (expr->op == TokenType::AND || expr->op == TokenType::OR) {
        right_expected = type_system.BOOL_TYPE;
    }

    if (short_circuits) ++short_circuit_rhs_;
    TypePtr right_type = check_expression(expr->right, right_expected);
    if (short_circuits) --short_circuit_rhs_;

    // Failed operand checks already emitted a diagnostic; do not inspect a
    // missing type while recovering from that error.
    if (!left_type || !right_type) return nullptr;

    // Mandate 7: Automatically unwrap refined types for operations
    TypePtr left_base = type_system.unwrapRefined(left_type);
    TypePtr right_base = type_system.unwrapRefined(right_type);

    // If unwrapped, update the inferred type of operands for the backend
    if (left_type && left_type->tag == TypeTag::Refined) expr->left->inferred_type = left_base;
    if (right_type && right_type->tag == TypeTag::Refined) expr->right->inferred_type = right_base;

    bool has_right_const = !short_circuits &&
        evaluate_const_expr(expr->right, right_int, right_double, right_is_int, this);

    if (has_right_const && short_circuit_rhs_ == 0) {
        if (expr->op == TokenType::SLASH || expr->op == TokenType::MODULUS) {
            if (right_is_int && right_int == 0) {
                add_error("Division or modulo by zero", expr->line, expr->op == TokenType::MODULUS ? "%" : "/");
            } else if (!right_is_int && right_double == 0.0) {
                add_error("Division or modulo by zero", expr->line, expr->op == TokenType::MODULUS ? "%" : "/");
            }
        }
        if (expr->op == TokenType::LESS_LESS || expr->op == TokenType::GREATER_GREATER) {
            int bit_width = 64;
            if (left_base) {
                std::string type_name = left_base->toString();
                if (type_name == "i8" || type_name == "u8" || type_name == "Int8" || type_name == "UInt8") bit_width = 8;
                else if (type_name == "i16" || type_name == "u16" || type_name == "Int16" || type_name == "UInt16") bit_width = 16;
                else if (type_name == "i32" || type_name == "u32" || type_name == "Int32" || type_name == "UInt32") bit_width = 32;
                else if (type_name == "i64" || type_name == "u64" || type_name == "int" || type_name == "uint" || type_name == "Int64" || type_name == "UInt64") bit_width = 64;
                else if (type_name == "i128" || type_name == "u128" || type_name == "Int128" || type_name == "UInt128") bit_width = 128;
            }

            if (right_int < 0) {
                add_error("Negative shift amount", expr->line);
            } else if (right_int >= bit_width) {
                add_error("Shift amount exceeds bit width", expr->line);
            }
        }
    }

    if (has_left_const && has_right_const) {
        bool both_int = left_is_int && right_is_int;
        if (both_int) {
            long long result = 0;
            bool check_overflow = false;
            if (expr->op == TokenType::PLUS) {
                result = left_int + right_int;
                check_overflow = true;
            } else if (expr->op == TokenType::MINUS) {
                result = left_int - right_int;
                check_overflow = true;
            } else if (expr->op == TokenType::STAR) {
                result = left_int * right_int;
                check_overflow = true;
            } else if (expr->op == TokenType::POWER) {
                result = std::pow(left_int, right_int);
                check_overflow = true;
            }

            if (check_overflow) {
                TypePtr target_type = expected_type;
                if (!target_type && left_base) {
                    target_type = left_base;
                }
                std::string type_name = target_type ? target_type->toString() : "int";
                long long max_val = std::numeric_limits<long long>::max();
                long long min_val = std::numeric_limits<long long>::min();

                if (type_name == "i8" || type_name == "Int8") { max_val = 127; min_val = -128; }
                else if (type_name == "u8" || type_name == "UInt8") { max_val = 255; min_val = 0; }
                else if (type_name == "i16" || type_name == "Int16") { max_val = 32767; min_val = -32768; }
                else if (type_name == "u16" || type_name == "UInt16") { max_val = 65535; min_val = 0; }
                else if (type_name == "i32" || type_name == "Int32") { max_val = 2147483647; min_val = -2147483648LL; }
                else if (type_name == "u32" || type_name == "UInt32") { max_val = 4294967295LL; min_val = 0; }

                if (result > max_val || result < min_val) {
                    add_error("Arithmetic overflow / underflow detected", expr->line);
                }
            }
        }
    }

    switch (expr->op) {
        case TokenType::PLUS:
        case TokenType::MINUS:
        case TokenType::STAR:
        case TokenType::SLASH:
            // Arithmetic operations - Mandate 10: promotion rules
            if (left_base->tag == TypeTag::Any || right_base->tag == TypeTag::Any) {
                return type_system.ANY_TYPE;
            }

            if (is_decimal_type(left_base) && is_decimal_type(right_base)) {
                // If both are decimals, promote to largest scale
                int left_scale = get_decimal_scale(left_base);
                int right_scale = get_decimal_scale(right_base);
                if (left_scale >= right_scale) return left_base;
                return right_base;
            }

            if (is_numeric_type(left_base) && is_numeric_type(right_base)) {
                // Mixed decimal/non-decimal arithmetic is disallowed
                if (is_decimal_type(left_base) || is_decimal_type(right_base)) {
                    add_error("Mixed decimal and non-decimal arithmetic is not allowed", expr->line);
                    return type_system.D4_TYPE;
                }
                return promote_numeric_types(left_base, right_base);
            } else if (expr->op == TokenType::PLUS && 
                      is_string_type(left_base) && is_string_type(right_base)) {
                // String concatenation requires both operands to be strings
                return type_system.STRING_TYPE;
            } else if (expr->op == TokenType::PLUS && 
                      (left_base->tag == TypeTag::List && right_base->tag == TypeTag::List)) {
                return type_system.getCommonType(left_base, right_base);
            } else if (expr->op == TokenType::PLUS && 
                      (is_string_type(left_base) || is_string_type(right_base))) {
                // Disallow string + non-string concatenation for type safety
                add_error("Cannot concatenate string with non-string type", expr->line);
                return type_system.STRING_TYPE;
            }
            add_error("Invalid operand types for arithmetic operation", expr->line);
            return type_system.INT_TYPE;
            
        case TokenType::EQUAL_EQUAL:
        case TokenType::BANG_EQUAL:
        case TokenType::LESS:
        case TokenType::LESS_EQUAL:
        case TokenType::GREATER:
        case TokenType::GREATER_EQUAL:
            // Comparison operations
            if (is_decimal_type(left_base) || is_decimal_type(right_base)) {
                if (left_base->tag != right_base->tag) {
                    add_error("Decimal comparisons require EXACT scale match. Got " +
                             left_base->toString() + " and " + right_base->toString(), expr->line);
                }
            }
            return type_system.BOOL_TYPE;

        case TokenType::IN:
            if (right_base->tag == TypeTag::Dict || right_base->tag == TypeTag::List ||
                right_base->tag == TypeTag::Any) {
                return type_system.BOOL_TYPE;
            }
            add_error("'in' operator requires a dict or list on the right-hand side", expr->line);
            return type_system.BOOL_TYPE;
            
        case TokenType::AND:
        case TokenType::OR:
            // Logical operations
            if (is_boolean_type(left_type) && is_boolean_type(right_type)) {
                return type_system.BOOL_TYPE;
            }
            add_error("Logical operations require boolean operands", expr->line);
            return type_system.BOOL_TYPE;
            
        case TokenType::AMPERSAND:
        case TokenType::PIPE:
        case TokenType::CARET:
        case TokenType::LESS_LESS:
        case TokenType::GREATER_GREATER:
            if (left_base->tag == TypeTag::Any || right_base->tag == TypeTag::Any) {
                return type_system.ANY_TYPE;
            }
            if (is_integer_type(left_base) && is_integer_type(right_base)) {
                return promote_numeric_types(left_base, right_base);
            }
            add_error("Bitwise operations require integer operands", expr->line);
            return type_system.INT_TYPE;

        case TokenType::MODULUS:
        case TokenType::POWER:
            if (left_base->tag == TypeTag::Any || right_base->tag == TypeTag::Any) {
                return type_system.ANY_TYPE;
            }

            if (expr->op == TokenType::MODULUS && (is_decimal_type(left_base) || is_decimal_type(right_base))) {
                if (left_base->tag != right_base->tag) {
                    add_error("Decimal modulo requires EXACT scale match. Got " +
                             left_base->toString() + " and " + right_base->toString(), expr->line);
                }
                return left_base;
            }

            if (is_numeric_type(left_base) && is_numeric_type(right_base)) {
                if (is_decimal_type(left_base) || is_decimal_type(right_base)) {
                    add_error("Mixed decimal and non-decimal arithmetic is not allowed", expr->line);
                    return type_system.D4_TYPE;
                }
                return promote_numeric_types(left_base, right_base);
            }
            add_error("Invalid operand types for arithmetic operation", expr->line);
            return type_system.INT_TYPE;
        default:
            add_error("Unsupported binary operator", expr->line);
            return type_system.NIL_TYPE;
    }
}

TypePtr TypeChecker::check_unary_expr(std::shared_ptr<LM::Frontend::AST::UnaryExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    TypePtr right_type = check_expression(expr->right, expected_type);
    if (!right_type) return type_system.ANY_TYPE;
    TypePtr right_base = type_system.unwrapRefined(right_type);

    switch (expr->op) {
        case TokenType::BANG:
        case TokenType::NOT:
            // Logical NOT
            if (right_type->tag != TypeTag::Any && !is_boolean_type(right_type)) {
                add_type_error("bool", right_type->toString(), expr->line);
            }
            return type_system.BOOL_TYPE;
            
        case TokenType::TILDE:
            if (right_base->tag != TypeTag::Any && !is_integer_type(right_base)) {
                add_type_error("integer", right_base->toString(), expr->line);
            }
            expr->inferred_type = right_base;
            return right_base;

        case TokenType::MINUS:
        case TokenType::PLUS:
            // Numeric negation/affirmation
            if (right_base->tag != TypeTag::Any && !is_numeric_type(right_base)) {
                add_type_error("numeric", right_base->toString(), expr->line);
            }
            
            // Special case: Handle large integers that were parsed as float due to overflow
            // but should be integers when negated (e.g., -9223372036854775808 = INT64_MIN)
            if (expr->op == TokenType::MINUS && right_base->tag == TypeTag::Float64) {
                if (auto literal = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr->right)) {
                    if (std::holds_alternative<std::string>(literal->value)) {
                        const std::string& str = std::get<std::string>(literal->value);
                        
                        // Only apply this fix to pure integers (no decimal point or scientific notation)
                        bool hasDecimal = str.find('.') != std::string::npos;
                        bool hasScientific = str.find('e') != std::string::npos || str.find('E') != std::string::npos;
                        
                        if (!hasDecimal && !hasScientific) {
                            // Try to parse as unsigned long long to check the range
                            try {
                                unsigned long long value = std::stoull(str);
                                
                                // Check if this value, when negated, fits in int64 range
                                // INT64_MAX = 9223372036854775807
                                // INT64_MIN = -9223372036854775808 (which is INT64_MAX + 1)
                                const unsigned long long INT64_MAX_PLUS_1 = 9223372036854775808ULL;
                                
                                if (value <= INT64_MAX_PLUS_1) {
                                    // This negative value fits in int64
                                    // Update both the type and mark this as an integer literal
                                    literal->inferred_type = type_system.INT64_TYPE;
                                    expr->inferred_type = type_system.INT64_TYPE;
                                    
                                    // Also update the literal's value to ensure it's treated as integer
                                    // Store the negative value as a string to preserve the integer nature
                                    literal->value = "-" + str;
                                    
                                    return type_system.INT64_TYPE;
                                }
                                
                                // Check if it fits in int128 range (for very large numbers)
                                // For now, we'll be conservative and only handle int64 range
                                // Future: could extend to int128 if needed
                                
                            } catch (const std::exception&) {
                                // If parsing fails, keep as float
                            }
                        }
                    }
                }
            }
            if (is_decimal_type(right_base)) {
                expr->inferred_type = right_base;
                return right_base;
            }
            expr->inferred_type = right_base;
            return right_base;
            
        default:
            add_error("Unsupported unary operator", expr->line);
            return right_type;
    }
}

std::shared_ptr<LM::Frontend::AST::TypeAnnotation> TypeChecker::expr_to_type_annotation(const std::shared_ptr<LM::Frontend::AST::Expression>& e) const {
    if (!e) return nullptr;
    if (auto tl = std::dynamic_pointer_cast<LM::Frontend::AST::TypeLiteralExpr>(e)) {
        return tl->annotation;
    }
    if (auto v = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(e)) {
        auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
        ann->typeName = v->name;
        ann->isUserDefined = true;
        ann->line = v->line;
        return ann;
    }
    if (auto m = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(e)) {
        std::string p;
        std::function<std::string(const std::shared_ptr<LM::Frontend::AST::Expression>&)> path_of =
            [&](const std::shared_ptr<LM::Frontend::AST::Expression>& sub) -> std::string {
            if (auto sv = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(sub)) return sv->name;
            if (auto sm = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(sub)) {
                auto base = path_of(sm->object);
                return base.empty() ? "" : (base + "." + sm->name);
            }
            return "";
        };
        std::string base = path_of(m->object);
        if (!base.empty()) {
            if (auto alias_it = import_aliases.find(base); alias_it != import_aliases.end()) {
                base = alias_it->second;
            }
            auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            ann->typeName = base + "." + m->name;
            ann->isUserDefined = true;
            ann->line = m->line;
            return ann;
        }
    }
    if (auto c = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(e)) {
        std::string cname;
        if (auto cv = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(c->callee)) {
            cname = cv->name;
        } else if (auto cm = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(c->callee)) {
            auto base_ann = expr_to_type_annotation(cm->object);
            if (base_ann) {
                std::string mod = base_ann->typeName;
                if (auto alias_it = import_aliases.find(mod); alias_it != import_aliases.end()) mod = alias_it->second;
                cname = mod + "." + cm->name;
            }
        }
        if (!cname.empty()) {
            auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            ann->isStagedCall = true;
            ann->stagedCallName = cname;
            ann->typeName = cname;
            ann->line = c->line;
            for (const auto& a : c->arguments) {
                auto sub = expr_to_type_annotation(a);
                if (!sub) return nullptr;
                ann->stagedCallArgs.push_back(sub);
            }
            return ann;
        }
    }
    if (auto l = std::dynamic_pointer_cast<LM::Frontend::AST::ListExpr>(e)) {
        if (l->elements.size() == 1) {
            auto elem = expr_to_type_annotation(l->elements[0]);
            if (elem) {
                auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
                ann->isList = true;
                ann->elementType = elem;
                ann->line = l->line;
                return ann;
            }
        }
    }
    auto holder = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
    holder->stagedCallValueArg = e;
    holder->line = e->line;
    return holder;
}

TypePtr TypeChecker::check_call_expr(std::shared_ptr<LM::Frontend::AST::CallExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    bool inferred_construction = false;

    if (auto callee = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee);
        callee && callee->name == "channel") {
        if (!expr->namedArgs.empty()) {
            add_error("channel constructors do not accept named arguments", expr->line);
            expr->inferred_type = type_system.CHANNEL_TYPE;
            return type_system.CHANNEL_TYPE;
        }
        if (expr->arguments.empty()) {
            expr->inferred_type = type_system.CHANNEL_TYPE;
            return type_system.CHANNEL_TYPE;
        }

        auto unbounded = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(
            expr->arguments[0]);
        if (unbounded && unbounded->name == "Unbounded") {
            if (expr->arguments.size() != 1) {
                add_error("channel(Unbounded) takes exactly one argument", expr->line);
            }
            expr->inferred_type = type_system.CHANNEL_TYPE;
            return type_system.CHANNEL_TYPE;
        }

        auto bounded = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(
            expr->arguments[0]);
        auto bounded_name = bounded
            ? std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(bounded->callee)
            : nullptr;
        if (!bounded || !bounded_name || bounded_name->name != "Bounded" ||
            bounded->arguments.size() != 1 || expr->arguments.size() != 2) {
            add_error("channel requires Unbounded or Bounded(n) with an explicit full policy",
                      expr->line);
            expr->inferred_type = type_system.CHANNEL_TYPE;
            return type_system.CHANNEL_TYPE;
        }

        TypePtr capacity_type = check_expression(bounded->arguments.front());
        long long capacity = 0;
        double float_capacity = 0.0;
        bool capacity_is_integer = false;
        if (!capacity_type ||
            (capacity_type->tag != TypeTag::Int && capacity_type->tag != TypeTag::Int64) ||
            !evaluate_const_expr(bounded->arguments.front(), capacity,
                                 float_capacity, capacity_is_integer, this) ||
            !capacity_is_integer || capacity <= 0) {
            add_error("bounded channel capacity must be a positive compile-time integer",
                      bounded->line);
        }
        auto policy = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(
            expr->arguments[1]);
        if (!policy || (policy->name != "Block" && policy->name != "Reject" &&
                        policy->name != "DropOldest")) {
            add_error("bounded channel policy must be Block, Reject, or DropOldest",
                      expr->line);
        }
        expr->inferred_type = type_system.CHANNEL_TYPE;
        return type_system.CHANNEL_TYPE;
    }

    // Direct staged frame constructor: `Option(int)(true, 42)` or `core.Option(int)(true, 42)`
    if (auto inner_call = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(expr->callee)) {
        std::string tmpl_name;
        if (auto iv = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(inner_call->callee)) {
            tmpl_name = iv->name;
        } else if (auto im = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(inner_call->callee)) {
            if (auto mv = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(im->object)) {
                std::string mod = mv->name;
                if (auto ait = import_aliases.find(mod); ait != import_aliases.end()) mod = ait->second;
                tmpl_name = mod + "." + im->name;
            }
        }
        if (!tmpl_name.empty() && find_staged_frame_template(tmpl_name)) {
            auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            ann->isStagedCall = true;
            ann->stagedCallName = tmpl_name;
            ann->typeName = tmpl_name;
            ann->line = expr->line;
            for (const auto& a : inner_call->arguments) {
                auto sub = expr_to_type_annotation(a);
                if (!sub) {
                    add_error("invalid type argument in staged frame constructor '" + tmpl_name + "'", expr->line);
                    expr->inferred_type = type_system.ANY_TYPE;
                    return type_system.ANY_TYPE;
                }
                ann->stagedCallArgs.push_back(sub);
            }
            TypePtr inst = instantiate_staged_frame(ann, tmpl_name, expr->line);
            if (inst && inst->tag == TypeTag::Frame) {
                if (const auto* fd = std::get_if<FrameType>(&inst->extra)) {
                    auto rewritten = std::make_shared<LM::Frontend::AST::VariableExpr>();
                    rewritten->name = fd->name;
                    rewritten->line = expr->line;
                    expr->callee = rewritten;
                }
            }
        }
    }

    std::string target_name = "";
    if (auto var_expr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
        target_name = var_expr->name;
        // Staged frames (roadmap 1b): a construction written with the template name,
        // `var b: Box(int) = Box(42);`, is steered to the instantiation the annotation
        // already produced. The callee is rewritten in place so the checker and the
        // generator both see an ordinary frame constructor for the generated frame.
        if (!frame_declarations.count(target_name) && find_staged_frame_template(target_name)) {
            const std::string tmpl_name = target_name;
            bool steered = false;
            // Prefer the call's expected type; when a construction sits in a `return`
            // (which checks its value without an expected type) fall back to the
            // enclosing method/function's declared return type. Both name the frame the
            // template is being asked to instantiate.
            TypePtr steer_hint = expected_type ? expected_type : current_return_type;
            if (steer_hint && steer_hint->tag == TypeTag::Frame) {
                if (const auto* fd = std::get_if<FrameType>(&steer_hint->extra)) {
                    auto gen_it = frame_declarations.find(fd->name);
                    if (gen_it != frame_declarations.end() && gen_it->second.declaration &&
                        gen_it->second.declaration->isGenerated) {
                        var_expr->name = fd->name;
                        target_name = fd->name;
                        steered = true;
                    }
                }
            }
            if (!steered) {
                // Inference at construction: if the template has N type params and at
                // least N value arguments, infer the first N type params from the
                // argument types and instantiate.
                auto tmpl_ptr = find_staged_frame_template(tmpl_name);
                if (tmpl_ptr && !tmpl_ptr->templateParams.empty() &&
                    expr->arguments.size() >= tmpl_ptr->templateParams.size()) {
                    std::vector<TypePtr> arg_types;
                    bool ok = true;
                    for (size_t i = 0; i < expr->arguments.size(); ++i) {
                        TypePtr t = check_expression(expr->arguments[i], nullptr);
                        arg_types.push_back(t);
                        if (!t) ok = false;
                    }
                    if (ok) {
                        auto ann = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
                        ann->isStagedCall = true;
                        ann->stagedCallName = tmpl_name;
                        ann->typeName = tmpl_name;
                        ann->line = expr->line;
                        for (size_t i = 0; i < tmpl_ptr->templateParams.size(); ++i) {
                            auto sub = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
                            sub->typeName = source_type_name(arg_types[i]);
                            sub->line = expr->line;
                            ann->stagedCallArgs.push_back(sub);
                        }
                        TypePtr inst = instantiate_staged_frame(ann, tmpl_name, expr->line);
                        if (inst && inst->tag == TypeTag::Frame) {
                            if (const auto* fd = std::get_if<FrameType>(&inst->extra)) {
                                var_expr->name = fd->name;
                                target_name = fd->name;
                                steered = true;
                                inferred_construction = true;
                            }
                        }
                    }
                }
                if (!steered) {
                    add_error("frame template '" + tmpl_name + "' is not constructible; request an instantiation in a type position, e.g. '" + tmpl_name + "(int)'", expr->line);
                    expr->inferred_type = type_system.ANY_TYPE;
                    return type_system.ANY_TYPE;
                }
            }
        }
        // Construction through a `type` alias of a staged-frame instantiation:
        // `type StrRule = ValidationRule(str); ... StrRule(...)`. check_type_declaration
        // propagates the generated frame's FrameInfo under the alias name, so the
        // frame lookup below succeeds — but function_signatures and the LIR generator
        // only know the generated frame's real (mangled) name, and the emitted call
        // resolves to nothing, producing a malformed object. Rewrite the callee to
        // the generated frame's real name, the same rewrite the template-name
        // steering above performs.
        if (find_staged_frame_template(target_name) == nullptr) {
            if (TypePtr aliased = type_system.resolveTypeAlias(target_name)) {
                if (aliased->tag == TypeTag::Frame) {
                    if (const auto* afd = std::get_if<FrameType>(&aliased->extra)) {
                        auto gen_it = frame_declarations.find(afd->name);
                        if (afd->name != target_name && gen_it != frame_declarations.end() &&
                            gen_it->second.declaration && gen_it->second.declaration->isGenerated) {
                            var_expr->name = afd->name;
                            target_name = afd->name;
                        }
                    }
                }
            }
        }
        // Bare frame names must prefer this module's own declaration: dependency
        // merges can leave a same-named frame from another module under the bare
        // key, and resolving to it truncates positional args to that frame's
        // init signature. lookup_frame_info applies the module-first rule.
        const FrameInfo* ctor_frame = lookup_frame_info(target_name);
        if (ctor_frame) {
            target_name = (ctor_frame->name.empty() ? target_name : ctor_frame->name) + ".init";
        } else {
            auto frame_it = frame_declarations.find(target_name);
            if (frame_it != frame_declarations.end()) {
                target_name = target_name + ".init";
            } else {
                auto import_it = current_program_->imported_symbols.find(target_name);
                if (import_it != current_program_->imported_symbols.end()) {
                    if (std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(import_it->second)) {
                        target_name = target_name + ".init";
                    }
                }
            }
        }
    } else if (auto member_expr = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr->callee)) {
        std::function<std::string(const std::shared_ptr<LM::Frontend::AST::Expression>&)> get_callee_obj_path =
            [&](const std::shared_ptr<LM::Frontend::AST::Expression>& e) -> std::string {
            if (!e) return "";
            if (auto v = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(e)) return v->name;
            if (auto m = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(e)) {
                std::string p = get_callee_obj_path(m->object);
                return p.empty() ? "" : (p + "." + m->name);
            }
            return "";
        };
        std::string obj_path = get_callee_obj_path(member_expr->object);
        bool is_local_shadow = false;
        if (!obj_path.empty()) {
            for (Scope* s = current_scope.get(); s && s->parent; s = s->parent.get()) {
                if (s->variables.count(obj_path)) {
                    is_local_shadow = true;
                    break;
                }
            }
        }
        if (!obj_path.empty() && !is_local_shadow) {
            // Inside a module-owned staged body the alias lives in that module's import
            // table, not the importing program's.
            std::string resolved_mod;
            if (auto alias_it = import_aliases.find(obj_path); alias_it != import_aliases.end()) {
                resolved_mod = alias_it->second;
            } else if (!stage0_scope_module_.empty()) {
                auto mod_aliases = module_alias_map(stage0_scope_module_);
                if (auto alias_it = mod_aliases.find(obj_path); alias_it != mod_aliases.end()) {
                    resolved_mod = alias_it->second;
                } else if (ModuleManager::getInstance().get_module(obj_path)) {
                    resolved_mod = obj_path;
                }
            }
            if (!resolved_mod.empty()) {
                std::string qualified = resolved_mod + "." + member_expr->name;
                auto frame_it = frame_declarations.find(qualified);
                if (frame_it != frame_declarations.end() &&
                    (frame_it->second.declaration != nullptr ||
                     (!generic_fn_templates_.count(qualified) && !function_signatures.count(qualified)))) {
                    target_name = qualified + ".init";
                } else if (find_staged_frame_template(qualified)) {
                    // Qualified construction from a staged frame template, e.g.
                    // `var x: core.Option(int) = core.Option(true, 4);`. Same steering as the
                    // bare-name path: the annotation already requested the instantiation, so
                    // swap the callee for the generated frame's real (mangled) name and let
                    // the ordinary frame-constructor machinery take over.
                    const std::string tmpl_name = qualified;
                    bool steered = false;
                    TypePtr steer_hint = expected_type ? expected_type : current_return_type;
                    if (steer_hint && steer_hint->tag == TypeTag::Frame) {
                        if (const auto* fd = std::get_if<FrameType>(&steer_hint->extra)) {
                            auto gen_it = frame_declarations.find(fd->name);
                            if (gen_it != frame_declarations.end() && gen_it->second.declaration &&
                                gen_it->second.declaration->isGenerated) {
                                auto rewritten = std::make_shared<LM::Frontend::AST::VariableExpr>();
                                rewritten->name = fd->name;
                                rewritten->line = expr->line;
                                expr->callee = rewritten;
                                target_name = fd->name + ".init";
                                steered = true;
                            }
                        }
                    }
                    if (!steered) {
                        add_error("frame template '" + tmpl_name + "' is not constructible; request an instantiation in a type position, e.g. '" + tmpl_name + "(int)'", expr->line);
                        expr->inferred_type = type_system.ANY_TYPE;
                        return type_system.ANY_TYPE;
                    }
                } else {
                    if (variable_types.count(qualified)) {
                        TypePtr var_type = variable_types[qualified];
                        if (var_type && var_type->tag == TypeTag::Frame) {
                            auto* fData = std::get_if<FrameType>(&var_type->extra);
                            if (fData) {
                                target_name = fData->name + ".init";
                            }
                        } else {
                            target_name = qualified;
                        }
                    } else {
                        target_name = qualified;
                    }
                }
            }
        }
    }

    if (!target_name.empty()) {
        auto gfit = generic_fn_templates_.find(target_name);
        if (gfit != generic_fn_templates_.end()) {
            std::string mangled = instantiate_generic_fn(target_name, gfit->second, expr->arguments, expr->line);
            auto rewritten = std::make_shared<LM::Frontend::AST::VariableExpr>();
            rewritten->name = mangled;
            rewritten->line = expr->line;
            expr->callee = rewritten;
            target_name = mangled;
        }
    }

    if (!target_name.empty()) {
        // Staged calls keep their raw argument list so the staged diagnostic path below can
        // report arity mismatches itself; resolve_call_arguments would silently truncate
        // extra positional arguments.
        auto pre_staged = find_staged_decl(target_name, stage0_scope_module_, true);
        if (!pre_staged || !pre_staged->isStaged) {
            resolve_call_arguments(expr, target_name);
        }
    }

    // --- staged fn: fold the call to a compile-time constant ---
    if (!target_name.empty()) {
        auto staged_decl = find_staged_decl(target_name, stage0_scope_module_, true);
        const bool pure_speculative = staged_decl && !staged_decl->isStaged;
        // Pure (non-staged) functions are folded only as an optimization: all
        // arguments must be constants, and a failed fold falls back to a normal
        // runtime call with no diagnostic. Staged functions keep strict errors.
        if (pure_speculative) {
            bool eligible = expr->namedArgs.empty() && staged_decl->optionalParams.empty() &&
                            expr->arguments.size() == staged_decl->params.size();
            if (eligible) {
                for (auto& a : expr->arguments) {
                    long long vi = 0; double vd = 0.0; bool is_int = false;
                    if (!evaluate_const_expr(a, vi, vd, is_int, this)) { eligible = false; break; }
                }
            }
            if (!eligible) staged_decl = nullptr;
        }
        // A staged call inside a body compiled for the stage-0 VM is a real call, not a fold:
        // the arguments are values that only exist while the body runs, so there is nothing to
        // fold, and a staged fn has no runtime symbol to call. Instead the callee is lowered and
        // kept registered in the LIR FunctionRegistry by stage0_prepare_fn(), so the Call the
        // generator emits resolves into it. That covers both self-recursion and nested staged
        // calls, which is what lets a loop-shaped body use the same helpers as a foldable one.
        if (checking_staged_body_ && staged_decl) {
            if (is_staged_type_fn(staged_decl)) {
                add_error("stage 0 VM: staged fn '" + target_name + "' returns type and cannot be "
                          "called from a body compiled for the VM", expr->line);
                expr->inferred_type = type_system.ANY_TYPE;
                return type_system.ANY_TYPE;
            }
            // A bare call to a module-owned staged fn lowers to Call func_name "mod.fn" so it
            // matches the qualified key stage0_prepare_fn registers under; member-expression
            // callees already carry their qualified spelling.
            if (auto ve = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
                if (auto smit = staged_fn_modules_.find(staged_decl.get());
                    smit != staged_fn_modules_.end() && ve->name == staged_decl->name) {
                    ve->name = smit->second + "." + staged_decl->name;
                }
            }
            TypePtr staged_callee_return = type_system.ANY_TYPE;
            auto sig_it = function_signatures.find(target_name);
            if (sig_it == function_signatures.end() && target_name.find('.') == std::string::npos &&
                !stage0_scope_module_.empty()) {
                sig_it = function_signatures.find(stage0_scope_module_ + "." + target_name);
            }
            if (sig_it != function_signatures.end()) {
                staged_callee_return = sig_it->second.return_type;
                const size_t want = sig_it->second.param_types.size();
                if (expr->namedArgs.empty() && want != expr->arguments.size()) {
                    add_error(staged_arity_message("staged fn '" + target_name + "'", staged_decl->params,
                                                   expr->arguments.size(), target_name),
                              expr->line);
                }
            }
            expr->inferred_type = staged_callee_return;
            return staged_callee_return;
        }
        if (staged_decl) {
            auto fn = staged_decl;
            if (is_staged_type_fn(fn)) {
                // Type constructors are callable only from type positions (annotations);
                // there is no runtime value to produce here.
                add_error("staged fn '" + target_name + "' returns type and can only be used in a type position", expr->line);
                expr->inferred_type = type_system.ANY_TYPE;
                return type_system.ANY_TYPE;
            }
            TypePtr rt = type_system.ANY_TYPE;
            auto sig_it = function_signatures.find(target_name);
            if (sig_it == function_signatures.end() && target_name.find('.') == std::string::npos &&
                !stage0_scope_module_.empty()) {
                sig_it = function_signatures.find(stage0_scope_module_ + "." + target_name);
            }
            if (sig_it != function_signatures.end()) rt = sig_it->second.return_type;

            bool folded_ok = false;
            const bool skip_erased_fold = pure_speculative && rt && rt->tag == TypeTag::Any;
            if (skip_erased_fold) staged_decl = nullptr;
            if (pure_speculative && !skip_erased_fold) {
                auto saved_args = expr->arguments;
                auto saved_ints = constant_ints;
                auto saved_doubles = constant_doubles;
                auto saved_types = constant_types_;
                auto saved_enums = constant_enums_;
                const size_t saved_steps = staged_steps_;
                const size_t saved_bytes = staged_bytes_;
                const bool saved_budget_exhausted = staged_budget_exhausted_;
                struct SuppressGuard {
                    int& counter;
                    ~SuppressGuard() { --counter; }
                } suppress{++suppress_errors_};
                bool bind_ok = true;
                for (size_t i = 0; i < fn->params.size(); ++i) {
                    auto fa = fold_stage0_expr(expr->arguments[i], 0);
                    expr->arguments[i] = fa;
                    const std::string& pname = fn->params[i].first;
                    long long etag = 0; std::string ename;
                    if (try_stage0_enum_value(fa, etag, ename)) {
                        constant_ints.erase(pname);
                        constant_doubles.erase(pname);
                        constant_enums_[pname] = {ename, etag};
                        continue;
                    }
                    long long vi = 0; double vd = 0.0; bool is_int = false;
                    if (!evaluate_const_expr(fa, vi, vd, is_int, this)) { bind_ok = false; break; }
                    constant_ints.erase(pname);
                    constant_doubles.erase(pname);
                    constant_enums_.erase(pname);
                    if (is_int) constant_ints[pname] = vi; else constant_doubles[pname] = vd;
                }
                long long oi = 0; double od = 0.0; bool oisint = false;
                TypePtr dummy;
                bool folded = bind_ok && fold_staged_body(fn, oi, od, oisint, dummy, false);
                constant_ints = saved_ints;
                constant_doubles = saved_doubles;
                constant_types_ = saved_types;
                constant_enums_ = saved_enums;
                staged_steps_ = saved_steps;
                staged_bytes_ = saved_bytes;
                staged_budget_exhausted_ = saved_budget_exhausted;
                if (folded) {
                    auto lit = std::make_shared<LM::Frontend::AST::LiteralExpr>();
                    lit->line = expr->line;
                    if (rt && rt->tag == TypeTag::Bool) {
                        bool b = (oi != 0);
                        lit->value = b;
                        lit->literalType = b ? TokenType::TRUE : TokenType::FALSE;
                        lit->inferred_type = type_system.BOOL_TYPE;
                    } else if (oisint) {
                        lit->value = std::to_string(oi);
                        lit->literalType = TokenType::INT_LITERAL;
                        lit->inferred_type = type_system.INT64_TYPE;
                    } else {
                        lit->value = std::to_string(od);
                        lit->literalType = TokenType::FLOAT_LITERAL;
                        lit->inferred_type = type_system.FLOAT64_TYPE;
                    }
                    if (rt && (rt->tag == ::TypeTag::Decimal2 || rt->tag == ::TypeTag::Decimal4 ||
                              rt->tag == ::TypeTag::Decimal6)) {
                        lit->inferred_type = rt;
                    }
                    expr->foldedConst = lit;
                    expr->inferred_type = rt;
                    folded_ok = true;
                } else {
                    expr->arguments = std::move(saved_args);
                    expr->foldedConst.reset();
                }
                if (folded_ok) return rt;
                // Fall through to ordinary runtime call checking.
                staged_decl = nullptr;
            }
            if (!staged_decl) {
                // Pure fold failed; continue below as a normal call.
            } else if (!expr->namedArgs.empty()) {
                add_error("staged fn '" + target_name + "' must be called with positional arguments" + "\n\n= reason: staged functions are evaluated at compile time and do not accept named arguments" + "\n= help: pass the arguments in parameter order: `" + target_name + "(...)`", expr->line);
            } else if (expr->arguments.size() != fn->params.size()) {
                add_error(staged_arity_message("staged fn '" + target_name + "'", fn->params,
                                               expr->arguments.size(), target_name), expr->line);
            } else {
                bool bind_ok = true;
                auto saved_ints = constant_ints;
                auto saved_doubles = constant_doubles;
                auto saved_types = constant_types_;
                auto saved_enums = constant_enums_;
                for (size_t i = 0; i < fn->params.size(); ++i) {
                    auto fa = fold_stage0_expr(expr->arguments[i], 0);
                    expr->arguments[i] = fa;
                    const std::string& pname = fn->params[i].first;
                    // Enum arguments live in the enum environment, never as integers.
                    long long etag = 0; std::string ename;
                    if (try_stage0_enum_value(fa, etag, ename)) {
                        constant_ints.erase(pname);
                        constant_doubles.erase(pname);
                        constant_enums_[pname] = {ename, etag};
                        continue;
                    }
                    long long vi = 0; double vd = 0.0; bool is_int = false;
                    if (!evaluate_const_expr(fa, vi, vd, is_int, this)) {
                        add_error(staged_constant_message(
                            "staged fn '" + target_name + "' argument " + std::to_string(i + 1) +
                            " ('" + pname + "') must be a compile-time constant"), expr->line);
                        bind_ok = false;
                        break;
                    }
                    constant_ints.erase(pname);
                    constant_doubles.erase(pname);
                    constant_enums_.erase(pname);
                    if (is_int) constant_ints[pname] = vi; else constant_doubles[pname] = vd;
                }
                if (bind_ok) {
                    long long oi = 0; double od = 0.0; bool oisint = false;
                    TypePtr dummy;
                    bool folded = fold_staged_body(fn, oi, od, oisint, dummy, false);
                    constant_ints = saved_ints;
                    constant_doubles = saved_doubles;
                    constant_types_ = saved_types;
                    constant_enums_ = saved_enums;
                    if (folded) {
                        auto lit = std::make_shared<LM::Frontend::AST::LiteralExpr>();
                        lit->line = expr->line;
                        if (rt && rt->tag == TypeTag::Bool) {
                            bool b = (oi != 0);
                            lit->value = b;
                            lit->literalType = b ? TokenType::TRUE : TokenType::FALSE;
                            lit->inferred_type = type_system.BOOL_TYPE;
                        } else if (oisint) {
                            lit->value = std::to_string(oi);
                            lit->literalType = TokenType::INT_LITERAL;
                            lit->inferred_type = type_system.INT64_TYPE;
                        } else {
                            lit->value = std::to_string(od);
                            lit->literalType = TokenType::FLOAT_LITERAL;
                            lit->inferred_type = type_system.FLOAT64_TYPE;
                        }
                        // Preserve a declared decimal return type (d2/d4/d6) on the folded
                        // constant so every downstream consumer boxes it exactly like a
                        // literal initializer of that type (fixed-point scale, not float bits).
                        if (rt && (rt->tag == ::TypeTag::Decimal2 || rt->tag == ::TypeTag::Decimal4 ||
                                  rt->tag == ::TypeTag::Decimal6)) {
                            lit->inferred_type = rt;
                        }
                        expr->foldedConst = lit;
                        expr->inferred_type = rt;
                        return rt;
                    }
                } else {
                    constant_ints = saved_ints;
                    constant_doubles = saved_doubles;
                    constant_types_ = saved_types;
                    constant_enums_ = saved_enums;
                }
            }
            if (staged_decl) {
                // Recorded an error above; still return the declared type to avoid cascades.
                expr->inferred_type = rt;
                return rt;
            }
        }
    }

    // Frame constructors lower to "<frame>.init"; they are object creation, not
    // raw FFI calls, even when the frame lives under std.ffi.
    const bool is_frame_ctor = target_name.size() >= 5 &&
        target_name.compare(target_name.size() - 5, 5, ".init") == 0;
    if (!in_unsafe_block && !target_name.empty() && !is_frame_ctor) {
        if (target_name == "ffi_alloc" || target_name == "ffi_free" || target_name == "ffi_realloc" ||
            target_name == "ffi_memset" || target_name == "ffi_memcpy" ||
            target_name == "resource_create" || target_name == "resource_destroy" || target_name == "resource_call" ||
            target_name == "buffer_alloc" || target_name == "buffer_free" ||
            target_name.find("ffi_store_") == 0 || target_name.find("ffi_load_") == 0 ||
            target_name.find("std.ffi.") != std::string::npos || target_name.find("ffi_") == 0) {
            add_error("raw memory / FFI operation '" + target_name + "' requires an 'unsafe' block context", expr->line);
        }
    }
    
    // Handle built-in functions with special or variadic signatures
    if (auto var_callee = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
        if (var_callee->name == "print") {
            for (auto& arg : expr->arguments) {
                check_expression(arg);
            }
            expr->inferred_type = type_system.NIL_TYPE;
            return type_system.NIL_TYPE;
        }
        if (var_callee->name == "assert") {
            if (!expr->arguments.empty()) {
                check_expression(expr->arguments[0], type_system.BOOL_TYPE);
            }
            if (expr->arguments.size() > 1) {
                check_expression(expr->arguments[1], type_system.STRING_TYPE);
            }
            expr->inferred_type = type_system.NIL_TYPE;
            return type_system.NIL_TYPE;
        }
        if (var_callee->name == "error" && expr->arguments.size() == 1) {
             check_expression(expr->arguments[0], type_system.STRING_TYPE);
             expr->inferred_type = type_system.NIL_TYPE;
             return type_system.NIL_TYPE;
        }
        if (var_callee->name == "_builtin_len") {
            check_expression(expr->arguments[0]);
            expr->inferred_type = type_system.INT64_TYPE;
            return type_system.INT64_TYPE;
        }
        if (var_callee->name == "_builtin_substring" ||
            var_callee->name == "_builtin_string_from_bytes" ||
            var_callee->name == "_builtin_string_from_cstr" ||
            var_callee->name == "_builtin_string_replace" ||
            var_callee->name == "_builtin_string_trim" ||
            var_callee->name == "_builtin_string_to_lower" ||
            var_callee->name == "_builtin_string_to_upper") {
            for (auto& arg : expr->arguments) check_expression(arg, type_system.ANY_TYPE);
            expr->inferred_type = type_system.STRING_TYPE;
            return type_system.STRING_TYPE;
        }
        if (var_callee->name == "_builtin_string_byte_at" ||
            var_callee->name == "_builtin_string_to_cstr" ||
            var_callee->name == "_builtin_string_index_of") {
            for (auto& arg : expr->arguments) check_expression(arg, type_system.ANY_TYPE);
            expr->inferred_type = type_system.INT64_TYPE;
            return type_system.INT64_TYPE;
        }
        if (var_callee->name == "_builtin_string_contains" ||
            var_callee->name == "_builtin_string_starts_with" ||
            var_callee->name == "_builtin_string_ends_with") {
            for (auto& arg : expr->arguments) check_expression(arg, type_system.ANY_TYPE);
            expr->inferred_type = type_system.BOOL_TYPE;
            return type_system.BOOL_TYPE;
        }
        if (var_callee->name == "resource_call" || var_callee->name == "resource_create" || var_callee->name == "resource_destroy") {
            for (auto& arg : expr->arguments) {
                check_expression(arg);
            }
            TypePtr res_type = (var_callee->name == "resource_create") ? type_system.INT64_TYPE : type_system.ANY_TYPE;
            if (var_callee->name == "resource_destroy") res_type = type_system.NIL_TYPE;
            expr->inferred_type = res_type;
            return res_type;
        }
    }

    // Check positional arguments first
    std::vector<TypePtr> arg_types;
    if (!inferred_construction) {
    for (size_t i = 0; i < expr->arguments.size(); ++i) {
        TypePtr arg_expected = nullptr;
        if (auto var_expr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
            auto it = function_signatures.find(var_expr->name);
            if (it != function_signatures.end() && i < it->second.param_types.size()) {
                arg_expected = it->second.param_types[i];
            }
        }
        if (std::dynamic_pointer_cast<LM::Frontend::AST::TypeLiteralExpr>(expr->arguments[i])) {
            arg_types.push_back(type_system.ANY_TYPE);
            continue;
        }
        TypePtr arg_type = check_expression(expr->arguments[i], arg_expected);
        arg_types.push_back(arg_type);
        
    }
    } else {
        for (size_t i = 0; i < expr->arguments.size(); ++i) arg_types.push_back(expr->arguments[i]->inferred_type ? expr->arguments[i]->inferred_type : type_system.ANY_TYPE);
    }

    
    // Check if callee is a variable (could be function or frame name)
    if (auto var_expr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
        // Check if it's a frame instantiation. Resolve through lookup_frame_info
        // so a bare name inside a module binds that module's own frame rather
        // than a same-named frame merged in from a dependency.
        const FrameInfo* resolved_frame = lookup_frame_info(var_expr->name);
        auto frame_it = frame_declarations.end();
        if (resolved_frame) {
            auto fit = frame_declarations.find(resolved_frame->name);
            if (fit != frame_declarations.end()) frame_it = fit;
        }
        if (frame_it == frame_declarations.end()) {
            frame_it = frame_declarations.find(var_expr->name);
        }
        if (frame_it == frame_declarations.end()) {
            // Try lookup in imported symbols
            auto it = current_program_->imported_symbols.find(var_expr->name);
            if (it != current_program_->imported_symbols.end()) {
                 if (std::dynamic_pointer_cast<LM::Frontend::AST::FrameDeclaration>(it->second)) {
                     frame_it = frame_declarations.find(var_expr->name);
                 }
            }
        }

        if (frame_it != frame_declarations.end() && (frame_it->second.declaration != nullptr || function_signatures.find(var_expr->name) == function_signatures.end())) {
            const FrameInfo& frame_info = frame_it->second;
            std::string init_name = (frame_info.name.empty() ? var_expr->name : frame_info.name) + ".init";
            auto sig_it = function_signatures.find(init_name);
            if (sig_it == function_signatures.end() && init_name != var_expr->name + ".init") {
                sig_it = function_signatures.find(var_expr->name + ".init");
            }

            // Validate named arguments against both init parameters AND fields
            for (const auto& [arg_name, value] : expr->namedArgs) {
                bool matched = false;
                TypePtr target_type = nullptr;

                // 1. Check init parameters
                if (frame_info.declaration && frame_info.declaration->init) {
                    const auto& init = frame_info.declaration->init;
                    for (const auto& p : init->parameters) {
                        if (p.first == arg_name) { target_type = resolve_type_annotation(p.second); matched = true; break; }
                    }
                    if (!matched) {
                        for (const auto& op : init->optionalParams) {
                            if (op.first == arg_name) { target_type = resolve_type_annotation(op.second.first); matched = true; break; }
                        }
                    }
                }

                // 2. Check fields if not matched in init
                if (!matched) {
                    for (const auto& field : frame_info.fields) {
                        if (field.first == arg_name) { target_type = field.second; matched = true; break; }
                    }
                }

                if (matched) {
                    TypePtr val_type = check_expression(value);
                    if (!is_type_compatible(target_type, val_type)) add_type_error(target_type->toString(), val_type->toString(), expr->line);
                } else {
                    add_error("Frame '" + var_expr->name + "' has no field or init parameter named '" + arg_name + "'", expr->line);
                }
            }

            // Validate positional arguments (passing to init)
            if (!expr->arguments.empty() || sig_it != function_signatures.end()) {
                if (sig_it == function_signatures.end()) {
                    if (!expr->arguments.empty()) add_error("Frame '" + var_expr->name + "' has no init() method to accept positional arguments", expr->line);
                } else {
                    std::vector<TypePtr> expected_params = sig_it->second.param_types;
                    if (!expected_params.empty()) expected_params.erase(expected_params.begin()); // skip 'this'

                    // Count how many required parameters are satisfied by named arguments
                    size_t satisfied_by_named = 0;
                    size_t required_count = 0;
                    if (frame_info.declaration && frame_info.declaration->init) {
                        const auto& init = frame_info.declaration->init;
                        required_count = init->parameters.size();
                        for (size_t i = 0; i < required_count; ++i) {
                            if (expr->namedArgs.count(init->parameters[i].first)) satisfied_by_named++;
                        }
                    } else {
                        required_count = expected_params.size(); // Fallback
                    }

                    if (expr->arguments.size() + satisfied_by_named < required_count) {
                         // Only error if we actually HAVE positional arguments,
                         // otherwise let's assume it's direct field initialization if it matches.
                         if (!expr->arguments.empty()) {
                             add_error("Frame '" + var_expr->name + "' init method requires " + std::to_string(required_count) + " arguments, but only " +
                                      std::to_string(expr->arguments.size() + satisfied_by_named) + " were provided", expr->line);
                         }
                    }
                }
            }

            TypePtr frame_type = type_system.createFrameType(frame_info.name.empty() ? var_expr->name : frame_info.name);
            expr->inferred_type = frame_type;
            return frame_type;
        }

        // Check if it's a function call or enum variant constructor
        TypePtr result_type = nullptr;
        std::string target_name = var_expr->name;
        
        // 1. Try context-aware resolution for enum constructors
        TypePtr context_type = expected_type ? expected_type : current_return_type;
        bool resolved = false;
        if (context_type && context_type->tag == TypeTag::Enum) {
            if (auto* et = std::get_if<EnumType>(&context_type->extra)) {
                std::string qualified = et->name + "." + var_expr->name;
                if (function_signatures.count(qualified)) {
                    target_name = qualified;
                    resolved = true;
                }
            }
        }
        
        // 2. Try unambiguous resolution via variant_owners
        if (!resolved) {
            auto it = variant_owners.find(var_expr->name);
            if (it != variant_owners.end()) {
                if (it->second.size() == 1) {
                    TypePtr owner = it->second[0];
                    auto enumInfoPtr = std::get_if<EnumType>(&owner->extra);
                    target_name = enumInfoPtr->name + "." + var_expr->name;
                } else if (it->second.size() > 1) {
                    add_error("Ambiguous variant constructor: '" + var_expr->name + "' is defined in multiple enums.", expr->line);
                    return nullptr;
                }
            }
        }

        if (function_signatures.find(target_name) == function_signatures.end() &&
            !current_module_name.empty() && current_module_name != "root") {
            std::string mod_qualified = current_module_name + "." + target_name;
            if (function_signatures.count(mod_qualified)) {
                target_name = mod_qualified;
                var_expr->name = mod_qualified;
            }
        }

        if (check_function_call(target_name, arg_types, result_type, expr->line)) {
            expr->inferred_type = result_type;
            return result_type;
        } else {
            return type_system.NIL_TYPE;
        }
    }
    
    // Check if callee is a member expression (method call or module function call)
    if (auto member_expr = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr->callee)) {
        // Check if this is a module member access (e.g., math.add or ui.animation.Transition)
        std::function<std::string(const std::shared_ptr<LM::Frontend::AST::Expression>&)> get_callee_obj_path =
            [&](const std::shared_ptr<LM::Frontend::AST::Expression>& e) -> std::string {
            if (!e) return "";
            if (auto v = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(e)) return v->name;
            if (auto m = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(e)) {
                std::string p = get_callee_obj_path(m->object);
                return p.empty() ? "" : (p + "." + m->name);
            }
            return "";
        };
        std::string obj_path = get_callee_obj_path(member_expr->object);
        bool is_local_shadow = false;
        if (!obj_path.empty()) {
            for (Scope* s = current_scope.get(); s && s->parent; s = s->parent.get()) {
                if (s->variables.count(obj_path)) {
                    is_local_shadow = true;
                    break;
                }
            }
        }
        auto alias_it = (obj_path.empty() || is_local_shadow) ? import_aliases.end() : import_aliases.find(obj_path);
        if (alias_it != import_aliases.end()) {
            // Resolve alias to full module path
            std::string module_path = alias_it->second;
            std::string qualified_name = module_path + "." + member_expr->name;

                // 1. Check if it's a frame instantiation (e.g., test.Counter())
                auto frame_it = frame_declarations.find(qualified_name);
                if (frame_it != frame_declarations.end() &&
                    (frame_it->second.declaration != nullptr ||
                     (!generic_fn_templates_.count(qualified_name) && function_signatures.find(qualified_name) == function_signatures.end()))) {
                    const FrameInfo& frame_info = frame_it->second;
                    std::string init_name = qualified_name + ".init";
                    auto sig_it = function_signatures.find(init_name);

                    // Validate named arguments against both init parameters AND fields
                    for (const auto& [arg_name, value] : expr->namedArgs) {
                        bool matched = false;
                        TypePtr target_type = nullptr;

                        if (frame_info.declaration && frame_info.declaration->init) {
                            const auto& init = frame_info.declaration->init;
                            for (const auto& p : init->parameters) {
                                if (p.first == arg_name) { target_type = resolve_type_annotation(p.second); matched = true; break; }
                            }
                            if (!matched) {
                                for (const auto& op : init->optionalParams) {
                                    if (op.first == arg_name) { target_type = resolve_type_annotation(op.second.first); matched = true; break; }
                                }
                            }
                        }

                        if (!matched) {
                            for (const auto& field : frame_info.fields) {
                                if (field.first == arg_name) { target_type = field.second; matched = true; break; }
                            }
                        }

                        if (matched) {
                            TypePtr val_type = check_expression(value);
                            if (!is_type_compatible(target_type, val_type)) add_type_error(target_type->toString(), val_type->toString(), expr->line);
                        } else {
                            add_error("Frame '" + qualified_name + "' has no field or init parameter named '" + arg_name + "'", expr->line);
                        }
                    }

                    // Validate positional arguments (passing to init)
                    if (!expr->arguments.empty() || sig_it != function_signatures.end()) {
                        if (sig_it == function_signatures.end()) {
                            if (!expr->arguments.empty()) add_error("Frame '" + qualified_name + "' has no init() method to accept positional arguments", expr->line);
                        } else {
                            std::vector<TypePtr> expected_params = sig_it->second.param_types;
                            if (!expected_params.empty()) expected_params.erase(expected_params.begin()); // skip 'this'

                            size_t satisfied_by_named = 0;
                            size_t required_count = 0;
                            if (frame_info.declaration && frame_info.declaration->init) {
                                const auto& init = frame_info.declaration->init;
                                required_count = init->parameters.size();
                                for (size_t i = 0; i < required_count; ++i) {
                                    if (expr->namedArgs.count(init->parameters[i].first)) satisfied_by_named++;
                                }
                            } else {
                                required_count = expected_params.size();
                            }

                            if (expr->arguments.size() + satisfied_by_named < required_count) {
                                 if (!expr->arguments.empty()) {
                                     add_error("Frame '" + qualified_name + "' init method requires " + std::to_string(required_count) + " arguments, but only " +
                                              std::to_string(expr->arguments.size() + satisfied_by_named) + " were provided", expr->line);
                                 }
                            }
                        }
                    }

                    TypePtr frame_type = type_system.createFrameType(qualified_name);
                    expr->inferred_type = frame_type;
                    return frame_type;
                }

                // 2. Check if it's a module function
                auto sig_it = function_signatures.find(qualified_name);
                if (sig_it != function_signatures.end()) {
                    validate_argument_types(sig_it->second.param_types, arg_types, qualified_name);
                    expr->inferred_type = sig_it->second.return_type;
                    return sig_it->second.return_type;
                }

                // 3. Check if it's a module variable (such as a frame reference/alias or callable/function pointer)
                if (variable_types.count(qualified_name)) {
                    TypePtr var_type = variable_types[qualified_name];
                    if (var_type && var_type->tag == TypeTag::Frame) {
                        auto* fData = std::get_if<FrameType>(&var_type->extra);
                        if (fData) {
                            std::string frame_name = fData->name;
                            auto frame_it = frame_declarations.find(frame_name);
                            if (frame_it != frame_declarations.end()) {
                                const FrameInfo& frame_info = frame_it->second;
                                std::string init_name = frame_name + ".init";
                                auto sig_it_init = function_signatures.find(init_name);

                                for (const auto& [arg_name, value] : expr->namedArgs) {
                                    bool matched = false;
                                    TypePtr target_type = nullptr;

                                    if (frame_info.declaration && frame_info.declaration->init) {
                                        const auto& init = frame_info.declaration->init;
                                        for (const auto& p : init->parameters) {
                                            if (p.first == arg_name) { target_type = resolve_type_annotation(p.second); matched = true; break; }
                                        }
                                        if (!matched) {
                                            for (const auto& op : init->optionalParams) {
                                                if (op.first == arg_name) { target_type = resolve_type_annotation(op.second.first); matched = true; break; }
                                            }
                                        }
                                    }

                                    if (!matched) {
                                        for (const auto& field : frame_info.fields) {
                                            if (field.first == arg_name) { target_type = field.second; matched = true; break; }
                                        }
                                    }

                                    if (matched) {
                                        TypePtr val_type = check_expression(value);
                                        if (!is_type_compatible(target_type, val_type)) add_type_error(target_type->toString(), val_type->toString(), expr->line);
                                    } else {
                                        add_error("Frame '" + frame_name + "' has no field or init parameter named '" + arg_name + "'", expr->line);
                                    }
                                }

                                if (!expr->arguments.empty() || sig_it_init != function_signatures.end()) {
                                    if (sig_it_init == function_signatures.end()) {
                                        if (!expr->arguments.empty()) add_error("Frame '" + frame_name + "' has no init() method to accept positional arguments", expr->line);
                                    } else {
                                        std::vector<TypePtr> expected_params = sig_it_init->second.param_types;
                                        if (!expected_params.empty()) expected_params.erase(expected_params.begin()); // skip 'this'

                                        size_t satisfied_by_named = 0;
                                        size_t required_count = 0;
                                        if (frame_info.declaration && frame_info.declaration->init) {
                                            const auto& init = frame_info.declaration->init;
                                            required_count = init->parameters.size();
                                            for (size_t i = 0; i < required_count; ++i) {
                                                if (expr->namedArgs.count(init->parameters[i].first)) satisfied_by_named++;
                                            }
                                        } else {
                                            required_count = expected_params.size();
                                        }

                                        if (expr->arguments.size() + satisfied_by_named < required_count) {
                                             if (!expr->arguments.empty()) {
                                                 add_error("Frame '" + frame_name + "' init method requires " + std::to_string(required_count) + " arguments, but only " +
                                                          std::to_string(expr->arguments.size() + satisfied_by_named) + " were provided", expr->line);
                                             }
                                        }
                                    }
                                }

                                expr->inferred_type = var_type;
                                return var_type;
                            }
                        }
                    } else if (var_type && var_type->tag == TypeTag::Function) {
                        auto* fnType = std::get_if<FunctionType>(&var_type->extra);
                        if (fnType) {
                            validate_argument_types(fnType->paramTypes, arg_types, qualified_name);
                            expr->inferred_type = fnType->returnType;
                            return fnType->returnType;
                        }
                    }

                    expr->inferred_type = var_type;
                    return var_type;
                }

                // No frame or function found in module
                add_error("Module '" + module_path + "' has no member '" + member_expr->name + "'", expr->line);
                return type_system.ANY_TYPE;
            }
        
        // Get the object type
        TypePtr object_type = check_expression(member_expr->object);
        
        // Handle frame method calls
        if (object_type && object_type->tag == TypeTag::Frame) {
            // Get the frame name from the FrameType
            auto frameTypeData = std::get_if<FrameType>(&object_type->extra);
            if (!frameTypeData) {
                add_error("Invalid frame type", expr->line);
                return type_system.ANY_TYPE;
            }
            
            std::string frame_name = frameTypeData->name;
            std::string method_name = member_expr->name;
            
            // Look up the frame declaration
            const FrameInfo* p_frame_info = lookup_frame_info(frame_name);
            if (!p_frame_info) {
                add_error("Unknown frame type: " + frame_name, expr->line, frame_name);
                return type_system.ANY_TYPE;
            }
            
            const FrameInfo& frame_info = *p_frame_info;
            
            // Find the method in the frame
            std::shared_ptr<LM::Frontend::AST::FrameMethod> method = nullptr;
            if (frame_info.declaration) {
                for (const auto& m : frame_info.declaration->methods) {
                    if (m->name == method_name) {
                        method = m;
                        break;
                    }
                }
            }
            
            // Check init and deinit methods
            if (!method && method_name == "init" && frame_info.declaration) {
                method = frame_info.declaration->init;
            }
            if (!method && method_name == "deinit" && frame_info.declaration) {
                method = frame_info.declaration->deinit;
            }

            // Check promoted methods from embedded components (frames and mixins)
            if (!method && frame_info.declaration) {
                for (const auto& embed_stmt : frame_info.declaration->embeds) {
                    const FrameInfo* p_embedded_info = lookup_frame_info(embed_stmt->typeName);
                    if (p_embedded_info && p_embedded_info->declaration) {
                        for (const auto& em : p_embedded_info->declaration->methods) {
                            if (em->name == method_name) {
                                method = em;
                                break;
                            }
                        }
                    } else {
                        auto mixin_it = mixin_declarations.find(embed_stmt->typeName);
                        if (mixin_it != mixin_declarations.end()) {
                            for (const auto& mm : mixin_it->second->methods) {
                                if (mm->name == method_name) {
                                    method = mm;
                                    break;
                                }
                            }
                        }
                    }
                    if (method) break;
                }
            }
            
            if (!method) {
                // Not found in frame, check implemented traits recursively
                std::vector<std::string> trait_worklist = frame_info.declaration->implements;
                std::unordered_set<std::string> visited_traits;

                while (!trait_worklist.empty()) {
                    std::string current_trait = trait_worklist.back();
                    trait_worklist.pop_back();

                    if (visited_traits.count(current_trait)) continue;
                    visited_traits.insert(current_trait);

                    auto trait_it = trait_declarations.find(current_trait);
                    if (trait_it != trait_declarations.end()) {
                        for (const auto& tm : trait_it->second.declaration->methods) {
                            if (tm->name == method_name) {
                                // Found in trait hierarchy (static dispatch)
                                TypePtr trait_return_type = tm->returnType ? resolve_type_annotation(tm->returnType.value()) : type_system.NIL_TYPE;
                                expr->inferred_type = trait_return_type;
                                return trait_return_type;
                            }
                        }
                        // Add parent traits to worklist
                        for (const auto& parent : trait_it->second.extends) {
                            trait_worklist.push_back(parent);
                        }
                    }
                }

                // Check if it's a callable field (field with function type)
                for (const auto& [field_name, field_type] : frame_info.fields) {
                    if (field_name == method_name && field_type && field_type->tag == TypeTag::Function) {
                        // This is a callable field - validate arguments and return function type
                        if (auto* func_type = std::get_if<FunctionType>(&field_type->extra)) {
                            // Validate arguments against function type
                            if (arg_types.size() != func_type->paramTypes.size()) {
                                add_error("Function field expects " + std::to_string(func_type->paramTypes.size()) +
                                         " arguments, but " + std::to_string(arg_types.size()) + " were provided", expr->line);
                            } else {
                                for (size_t i = 0; i < arg_types.size(); ++i) {
                                    if (!is_type_compatible(func_type->paramTypes[i], arg_types[i])) {
                                        std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit(current_file_path, current_source, expr->argumentSpans, i, expr->line, get_code_context(expr->line), TypeChecker::source_type_name(func_type->paramTypes[i]));
                                        add_type_error(func_type->paramTypes[i]->toString(), arg_types[i]->toString(), expr->line, _arg_edits);
                                    }
                                }
                            }
                            expr->inferred_type = func_type->returnType;
                            return func_type->returnType;
                        }
                    }
                }

                if (is_failed_type(frame_name)) {
                    expr->inferred_type = type_system.ANY_TYPE;
                    return type_system.ANY_TYPE;
                }

                std::vector<std::string> method_candidates;
                for (const auto& m : frame_info.declaration->methods) {
                    method_candidates.push_back(m->name);
                }
                std::string suggestion = find_similar_name(method_name, method_candidates);

                std::string msg = "frame `" + frame_name + "` has no method named `" + method_name + "`";
                msg += "\n\n= reason: method not found on frame `" + frame_name + "`";
                if (!suggestion.empty()) {
                    msg += "\n= help: did you mean `" + suggestion + "`?";
                } else {
                    msg += "\n= help: check the frame definition or spelling";
                }
                add_error(msg, expr->line);
                return type_system.ANY_TYPE;
            }
            
            if (method && method->isGenericTemplate) {
                method = instantiate_generic_method(frame_name, frame_info, method, expr->arguments, expr->line);
                method_name = method->name;
                member_expr->name = method_name;
                arg_types.clear();
                for (size_t i = 0; i < expr->arguments.size(); ++i) {
                    TypePtr expected_p = nullptr;
                    if (i < method->parameters.size()) {
                        expected_p = resolve_type_annotation(method->parameters[i].second);
                    } else if (i - method->parameters.size() < method->optionalParams.size()) {
                        expected_p = resolve_type_annotation(method->optionalParams[i - method->parameters.size()].second.first);
                    }
                    arg_types.push_back(check_expression(expr->arguments[i], expected_p));
                }
            }

            std::string qualified_method_name = frame_name + "." + method_name;
            size_t old_arg_count = expr->arguments.size();
            resolve_call_arguments(expr, qualified_method_name);
            if (expr->arguments.size() != old_arg_count || !expr->namedArgs.empty()) {
                arg_types.clear();
                for (size_t i = 0; i < expr->arguments.size(); ++i) {
                    TypePtr expected_p = nullptr;
                    if (i < method->parameters.size()) {
                        expected_p = resolve_type_annotation(method->parameters[i].second);
                    } else if (i - method->parameters.size() < method->optionalParams.size()) {
                        expected_p = resolve_type_annotation(method->optionalParams[i - method->parameters.size()].second.first);
                    }
                    arg_types.push_back(check_expression(expr->arguments[i], expected_p));
                }
            }
            
            // Check visibility
            if (!is_visible(frame_name, method->visibility, expr->line)) {
                add_error("Cannot access " + LM::Frontend::AST::visibilityToString(method->visibility) +
                         " method '" + method_name + "' of frame '" + frame_name + "'", expr->line);
            }
            
            // Check parameter count and types
            size_t required_params = method->parameters.size();
            size_t optional_params = method->optionalParams.size();
            size_t total_params = required_params + optional_params;
            size_t provided_args = arg_types.size();
            
            if (provided_args < required_params) {
                add_error("Method '" + method_name + "' requires " + std::to_string(required_params) + 
                         " arguments, but " + std::to_string(provided_args) + " were provided", expr->line);
            } else if (provided_args > total_params) {
                add_error("Method '" + method_name + "' accepts at most " + std::to_string(total_params) + 
                         " arguments, but " + std::to_string(provided_args) + " were provided", expr->line);
            }
            
            // Check parameter types
            for (size_t i = 0; i < std::min(provided_args, total_params); ++i) {
                TypePtr expected_type = nullptr;
                if (i < required_params) {
                    expected_type = resolve_type_annotation(method->parameters[i].second);
                } else {
                    expected_type = resolve_type_annotation(method->optionalParams[i - required_params].second.first);
                }
                
                if (!is_type_compatible(expected_type, arg_types[i])) {
                    std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit(current_file_path, current_source, expr->argumentSpans, i, expr->line, get_code_context(expr->line), TypeChecker::source_type_name(expected_type));
                    add_type_error(expected_type->toString(), arg_types[i]->toString(), expr->line, _arg_edits);
                }
            }
            
            // Return the method's return type
            if (method->returnType) {
                TypePtr return_type = resolve_type_annotation(method->returnType);
                expr->inferred_type = return_type;
                return return_type;
            } else {
                expr->inferred_type = type_system.NIL_TYPE;
                return type_system.NIL_TYPE;
            }
        } else if (object_type && object_type->tag == TypeTag::Trait) {
            auto traitTypeData = std::get_if<TraitType>(&object_type->extra);
            if (!traitTypeData) {
                add_error("Invalid trait type", expr->line);
                return type_system.ANY_TYPE;
            }

            std::string trait_name = traitTypeData->name;
            std::string method_name = member_expr->name;

            // Resolve method through trait hierarchy
            std::vector<std::string> trait_worklist = {trait_name};
            std::unordered_set<std::string> visited_traits;

            while (!trait_worklist.empty()) {
                std::string current_trait = trait_worklist.back();
                trait_worklist.pop_back();

                if (visited_traits.count(current_trait)) continue;
                visited_traits.insert(current_trait);

                auto trait_it = trait_declarations.find(current_trait);
                if (trait_it != trait_declarations.end()) {
                    for (const auto& tm : trait_it->second.declaration->methods) {
                        if (tm->name == method_name) {
                            // Found in trait - validate arguments
                            std::vector<TypePtr> expected_params;
                            expected_params.reserve(tm->params.size());
                            for (const auto& p : tm->params) expected_params.push_back(resolve_type_annotation(p.second));

                            if (arg_types.size() < expected_params.size()) {
                                add_error("Trait method '" + method_name + "' requires " + std::to_string(expected_params.size()) +
                                         " arguments, but " + std::to_string(arg_types.size()) + " were provided", expr->line);
                            } else {
                                for (size_t i = 0; i < expected_params.size(); ++i) {
                                    if (!is_type_compatible(expected_params[i], arg_types[i])) {
                                        std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit(current_file_path, current_source, expr->argumentSpans, i, expr->line, get_code_context(expr->line), TypeChecker::source_type_name(expected_params[i]));
                                        add_type_error(expected_params[i]->toString(), arg_types[i]->toString(), expr->line, _arg_edits);
                                    }
                                }
                            }

                            TypePtr trait_return_type = tm->returnType ? resolve_type_annotation(tm->returnType.value()) : type_system.NIL_TYPE;
                            expr->inferred_type = trait_return_type;
                            return trait_return_type;
                        }
                    }
                    // Add parent traits
                    for (const auto& parent : trait_it->second.extends) {
                        trait_worklist.push_back(parent);
                    }
                }
            }

            std::vector<std::string> trait_method_candidates;
            auto trait_it_cand = trait_declarations.find(trait_name);
            if (trait_it_cand != trait_declarations.end()) {
                for (const auto& tm : trait_it_cand->second.declaration->methods) {
                    trait_method_candidates.push_back(tm->name);
                }
            }
            std::string suggestion = find_similar_name(method_name, trait_method_candidates);

            std::string msg = "trait `" + trait_name + "` has no method named `" + method_name + "`";
            msg += "\n\n= reason: method not found on trait `" + trait_name + "`";
            if (!suggestion.empty()) {
                msg += "\n= help: did you mean `" + suggestion + "`?";
            } else {
                msg += "\n= help: check the trait definition or spelling";
            }
            add_error(msg, expr->line);
            return type_system.ANY_TYPE;
        } else if (object_type && object_type->tag == TypeTag::Any) {
            // Dynamic call on 'any' - allowed, returns any
            expr->inferred_type = type_system.ANY_TYPE;
            return type_system.ANY_TYPE;
        }
        
        // For other types (like Enum variants or module functions), 
        // we'll fall through to the generic function call handling below
        // which will check the callee expression and then validate the call.
    }
    
    // If not a known function name, check the callee as an expression
    // But first check if it's already marked as undefined to avoid cascading errors
    if (auto var_expr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
        if (undefined_symbols.find(var_expr->name) != undefined_symbols.end()) {
            // Already reported as undefined, don't cascade
            return type_system.NIL_TYPE;
        }
    }
    
    checking_call_callee_ = true;
    TypePtr callee_type = check_expression(expr->callee);
    checking_call_callee_ = false;
    if (!callee_type) return type_system.NIL_TYPE;

    if (callee_type->tag == TypeTag::Function) {
        if (auto* func_type = std::get_if<FunctionType>(&callee_type->extra)) {
            if (concurrent_scope_depth_ > 0) {
                if (auto member = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr->callee);
                    member && member->name == "drain_batch" && member->object &&
                    member->object->inferred_type &&
                    member->object->inferred_type->tag == TypeTag::Channel) {
                    add_error("channel drain_batch is only allowed after the concurrent block joins",
                              expr->line);
                }
            }
            // Validate argument count considering optional parameters
            size_t min_args = 0;
            size_t max_args = func_type->paramTypes.size();
            
            for (bool hasDefault : func_type->hasDefaultValues) {
                if (!hasDefault) min_args++;
            }
            // If hasDefaultValues is smaller than paramTypes, assume remaining are required
            if (func_type->hasDefaultValues.size() < max_args) {
                min_args += (max_args - func_type->hasDefaultValues.size());
            }

            if (arg_types.size() < min_args || arg_types.size() > max_args) {
                add_error("Function expects " + std::to_string(min_args) + (min_args == max_args ? "" : "-" + std::to_string(max_args)) +
                         " arguments, but " + std::to_string(arg_types.size()) + " were provided", expr->line);
            } else {
                for (size_t i = 0; i < arg_types.size(); ++i) {
                    if (!is_type_compatible(func_type->paramTypes[i], arg_types[i])) {
                        std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit(current_file_path, current_source, expr->argumentSpans, i, expr->line, get_code_context(expr->line), TypeChecker::source_type_name(func_type->paramTypes[i]));
                        add_type_error(func_type->paramTypes[i]->toString(), arg_types[i]->toString(), expr->line, _arg_edits);
                    }
                }
            }
            expr->inferred_type = func_type->returnType;
            return func_type->returnType;
        }
    }

    if (callee_type->tag == TypeTag::Any) {
        // Dynamic call on 'any' - allowed, returns any
        expr->inferred_type = type_system.ANY_TYPE;
        return type_system.ANY_TYPE;
    }

    // Only report error if the callee is not an undefined symbol
    // (to avoid cascading errors)
    if (auto var_expr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr->callee)) {
        if (undefined_symbols.find(var_expr->name) == undefined_symbols.end()) {
            add_error("Cannot call non-function value: " + callee_type->toString(), expr->line);
        }
    } else {
        add_error("Cannot call non-function value: " + callee_type->toString(), expr->line);
    }
    
    return type_system.NIL_TYPE;
}

TypePtr TypeChecker::check_assign_expr(std::shared_ptr<LM::Frontend::AST::AssignExpr> expr) {
    if (!expr) return nullptr;
    
    // Determine expected type before checking value expression
    TypePtr expected_type = nullptr;
    
    // Handle member assignment (e.g., obj.field = value)
    if (expr->object && expr->member) {
        TypePtr object_type = check_expression(expr->object);
        
        // Module variable assignment (e.g., `state.counter = 41` where `state`
        // is an import alias): the object resolves to a Frame-typed alias but
        // the member is a module-level variable, not a frame field.
        if (object_type && object_type->tag == TypeTag::Frame) {
            auto* fData = std::get_if<FrameType>(&object_type->extra);
            if (fData && import_aliases.count(fData->name)) {
                std::string alias = fData->name;
                std::string target_mod = import_aliases[alias];
                std::string member_name = *expr->member;
                auto find_member = [&](const std::string& qname) -> TypePtr {
                    TypePtr found = lookup_variable(qname);
                    if (found) return found;
                    if (variable_types.count(qname)) return variable_types[qname];
                    std::string q_low = qname;
                    for (char& c : q_low) c = std::tolower(c);
                    for (const auto& kv : variable_types) {
                        std::string k_low = kv.first;
                        for (char& c : k_low) c = std::tolower(c);
                        if (k_low == q_low) return kv.second;
                    }
                    return nullptr;
                };
                TypePtr member_type = find_member(alias + "." + member_name);
                if (!member_type && !target_mod.empty()) member_type = find_member(target_mod + "." + member_name);
                if (!member_type) member_type = find_member(member_name);
                if (!member_type && !target_mod.empty()) {
                    for (const auto& kv : variable_types) {
                        if (kv.first.starts_with(target_mod + ".") && kv.first.ends_with("." + member_name)) {
                            member_type = kv.second;
                            break;
                        }
                    }
                }
                if (member_type) {
                    expected_type = member_type;
                    TypePtr value_type = check_expression(expr->value, expected_type);
                    if (!is_type_compatible(member_type, value_type)) {
                        add_type_error(member_type->toString(), value_type->toString(), expr->line);
                    }
                    return value_type;
                }
            }
        }
        
        // Handle frame field assignment
        if (object_type && object_type->tag == TypeTag::Frame) {
            // Get the frame name from the FrameType
            auto frameTypeData = std::get_if<FrameType>(&object_type->extra);
            if (!frameTypeData) {
                add_error("Invalid frame type", expr->line);
                TypePtr value_type = check_expression(expr->value);
                return value_type;
            }
            
            std::string frame_name = frameTypeData->name;
            std::string field_name = *expr->member;
            
            // Look up the frame declaration
            const FrameInfo* p_frame_info = lookup_frame_info(frame_name);
            if (!p_frame_info) {
                add_error("Unknown frame type: " + frame_name, expr->line, frame_name);
                TypePtr value_type = check_expression(expr->value);
                return value_type;
            }
            
            const FrameInfo& frame_info = *p_frame_info;
            
            // Find the field and get its type as expected type
            TypePtr field_type = nullptr;
            for (const auto& [fname, ftype] : frame_info.fields) {
                if (fname == field_name) {
                    field_type = ftype;
                    expected_type = ftype; // Use field type as expected type
                    break;
                }
            }
            
            if (!field_type) {
                add_error("Frame '" + frame_name + "' has no field '" + field_name + "'", expr->line);
                TypePtr value_type = check_expression(expr->value);
                return value_type;
            }
            
            // Check visibility
            if (frame_info.declaration) {
                for (const auto& field : frame_info.declaration->fields) {
                    if (field->name == field_name) {
                        if (!is_visible(frame_name, field->visibility, expr->line)) {
                            add_error("Cannot assign to " + LM::Frontend::AST::visibilityToString(field->visibility) +
                                     " field '" + field_name + "' of frame '" + frame_name + "'", expr->line);
                        }
                        break;
                    }
                }
            }
            
            // Now check value expression with expected type
            TypePtr value_type = check_expression(expr->value, expected_type);
            if (!is_type_compatible(field_type, value_type)) {
                add_type_error(field_type->toString(), value_type->toString(), expr->line);
            }
            
            return value_type;
        }
        
        // For other types, check value without expected type
        TypePtr value_type = check_expression(expr->value);
        return value_type;
    }
    
    // Handle index assignment (e.g., arr[0] = value)
    if (expr->object && expr->index) {
        TypePtr object_type = check_expression(expr->object);
        check_expression(expr->index);
        TypePtr value_type = check_expression(expr->value, expected_type);
        
        // Check type compatibility for list/dict index assignment
        if (object_type && object_type->tag == TypeTag::List) {
            if (auto lt = std::get_if<ListType>(&object_type->extra)) {
                if (!is_type_compatible(lt->elementType, value_type)) {
                    add_error("Cannot assign value of type '" + value_type->toString() + 
                             "' to list element of type '" + lt->elementType->toString() + "'", expr->line);
                }
            }
        } else if (object_type && object_type->tag == TypeTag::Dict) {
            if (auto dt = std::get_if<DictType>(&object_type->extra)) {
                if (!is_type_compatible(dt->valueType, value_type)) {
                    add_error("Cannot assign value of type '" + value_type->toString() + 
                             "' to dictionary value of type '" + dt->valueType->toString() + "'", expr->line);
                }
            }
        }
        
        return value_type;
    }
    
    // For simple variable assignment
    if (!expr->object && !expr->member && !expr->index) {
        TypePtr var_type = lookup_variable(expr->name);
        if (var_type) {
            if (current_scope && current_scope->is_immutable(expr->name)) {
                add_error("Cannot reassign to immutable variable '" + expr->name + "' declared with 'val' or 'const'", expr->line);
            }

            // Mutation of captured variables inside closures is fully supported.

            // Use variable's type as expected type
            expected_type = var_type;
            TypePtr value_type = check_expression(expr->value, expected_type);
            if (!is_type_compatible(var_type, value_type) && 
                !(is_string_type(var_type) && is_string_type(value_type))) {
                std::vector<LM::Error::Edit> _assign_edits = make_assignment_type_edit(
                    current_file_path, current_source, expr->valueStart, expr->valueEnd,
                    expr->line, get_code_context(expr->line), TypeChecker::source_type_name(var_type));
                add_type_error(var_type->toString(), value_type->toString(), expr->line, _assign_edits);
            }
            
            // Assigned variable is mutable, so it cannot be a compile-time constant. Erase it.
            constant_ints.erase(expr->name);
            constant_doubles.erase(expr->name);

            return value_type;
        } else {
            // Implicit variable declaration - check value without expected type
            TypePtr value_type = check_expression(expr->value);
            declare_variable(expr->name, value_type);
            
            // Implicitly declared variable is mutable, so do not store as compile-time constant.
            constant_ints.erase(expr->name);
            constant_doubles.erase(expr->name);

            return value_type;
        }
    }
    
    // Fallback: check value without expected type
    TypePtr value_type = check_expression(expr->value);
    return value_type;
}

TypePtr TypeChecker::check_grouping_expr(std::shared_ptr<LM::Frontend::AST::GroupingExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    return check_expression(expr->expression, expected_type);
}

TypePtr TypeChecker::check_member_expr(std::shared_ptr<LM::Frontend::AST::MemberExpr> expr) {
    if (!expr) return nullptr;
    TypePtr object_type = check_expression(expr->object);
    if (!object_type) return type_system.ANY_TYPE;

    if (expr->isSafeAccess && object_type && object_type->tag == TypeTag::ErrorUnion) {
        auto* eu = std::get_if<ErrorUnionType>(&object_type->extra);
        if (eu && eu->successType) object_type = eu->successType;
    }

    auto wrap_result = [&](TypePtr res) -> TypePtr {
        if (!res) return nullptr;
        if (expr->isSafeAccess && res->tag != TypeTag::ErrorUnion && res->tag != TypeTag::Any) {
            res = type_system.createErrorUnionType(res, {}, true);
        }
        expr->inferred_type = res;
        return res;
    };

    std::string member_name = expr->name;
    
    if (object_type && (object_type->tag == TypeTag::List || object_type->tag == TypeTag::Range || object_type->tag == TypeTag::String || object_type->tag == TypeTag::Dict)) {
        if (member_name == "len" || member_name == "length") {
            return wrap_result(type_system.createFunctionType({}, type_system.INT64_TYPE));
        }
        if (object_type->tag == TypeTag::List && member_name == "append") {
            return wrap_result(type_system.createFunctionType({type_system.ANY_TYPE}, type_system.NIL_TYPE));
        }
        if (object_type->tag == TypeTag::List && member_name == "reserve") {
            return wrap_result(type_system.createFunctionType({type_system.INT_TYPE}, type_system.NIL_TYPE));
        }
        if (object_type->tag == TypeTag::List && member_name == "pop") {
            TypePtr elem_type = type_system.ANY_TYPE;
            if (auto* lt = std::get_if<ListType>(&object_type->extra); lt && lt->elementType) {
                elem_type = lt->elementType;
            }
            return wrap_result(type_system.createFunctionType({}, elem_type));
        }
        if ((object_type->tag == TypeTag::List || object_type->tag == TypeTag::Range || object_type->tag == TypeTag::Dict) &&
            (member_name == "iter" || member_name == "items")) {
            return wrap_result(type_system.createFunctionType({}, type_system.ANY_TYPE));
        }
    }
    
    // Check for module alias access
    if (object_type && object_type->tag == TypeTag::Frame) {
        auto* fData = std::get_if<FrameType>(&object_type->extra);
        if (fData && import_aliases.count(fData->name)) {
            std::string alias = fData->name;
            std::string target_mod = import_aliases[alias];
            auto find_member = [&](const std::string& qname) -> TypePtr {
                TypePtr found = lookup_variable(qname);
                if (found) return found;
                if (variable_types.count(qname)) return variable_types[qname];
                std::string q_low = qname; for(char& c : q_low) c = std::tolower(c);
                for (const auto& kv : variable_types) {
                    std::string k_low = kv.first; for(char& c : k_low) c = std::tolower(c);
                    if (k_low == q_low) return kv.second;
                }
                return nullptr;
            };
            TypePtr res = find_member(alias + "." + member_name);
            if (!res && !target_mod.empty()) res = find_member(target_mod + "." + member_name);
            if (!res) res = find_member(member_name);
            if (!res && !target_mod.empty()) {
                for (const auto& kv : variable_types) {
                    if (kv.first.starts_with(target_mod + ".") && kv.first.ends_with("." + member_name)) {
                        res = kv.second;
                        break;
                    }
                }
            }
            if (res) return wrap_result(res);
        }
    }
    if (object_type && object_type->tag == TypeTag::Channel) {
        std::string method_name = expr->name;
        
        if (method_name == "offer") {
            return type_system.createFunctionType({type_system.ANY_TYPE}, type_system.BOOL_TYPE);
        } else if (method_name == "drain_batch") {
            return type_system.createFunctionType(
                {type_system.INT_TYPE},
                type_system.createTypedListType(type_system.ANY_TYPE));
        } else if (method_name == "rejected_count" || method_name == "dropped_count") {
            return type_system.createFunctionType({}, type_system.INT64_TYPE);
        } else if (method_name == "poll") {
            return type_system.createFunctionType({}, type_system.ANY_TYPE);
        } else if (method_name == "send") {
            return type_system.createFunctionType({type_system.ANY_TYPE}, type_system.NIL_TYPE);
        } else if (method_name == "recv") {
            return type_system.createFunctionType({}, type_system.ANY_TYPE);
        } else if (method_name == "close") {
            return type_system.createFunctionType({}, type_system.NIL_TYPE);
        } else {
            add_error("Unknown channel method: " + method_name, expr->line);
            return type_system.ANY_TYPE;
        }
    }
    
    // Handle enum variant access: Color.Red or alias.Enum.Variant
    if (object_type && object_type->tag == TypeTag::Enum) {
        auto* enumData = std::get_if<EnumType>(&object_type->extra);
        std::string enum_name = enumData ? enumData->name : "";
        std::string qualified = enum_name + "." + expr->name;
        if (variable_types.count(qualified)) {
            return wrap_result(variable_types[qualified]);
        }
        if (variable_types.count(expr->name)) {
            return wrap_result(variable_types[expr->name]);
        }
        size_t last_dot = enum_name.rfind('.');
        if (last_dot != std::string::npos) {
            std::string bare_enum = enum_name.substr(last_dot + 1);
            std::string bare_qual = bare_enum + "." + expr->name;
            if (variable_types.count(bare_qual)) {
                return wrap_result(variable_types[bare_qual]);
            }
        }
    }

    // Handle trait member access
    if (object_type && object_type->tag == TypeTag::Trait) {
        auto traitTypeData = std::get_if<TraitType>(&object_type->extra);
        if (traitTypeData) {
            std::string trait_name = traitTypeData->name;
            auto trait_it = trait_declarations.find(trait_name);
            if (trait_it != trait_declarations.end()) {
                for (const auto& method : trait_it->second.declaration->methods) {
                    if (method->name == member_name) {
                        if (method->returnType.has_value()) return wrap_result(resolve_type_annotation(method->returnType.value()));
                        return wrap_result(type_system.NIL_TYPE);
                    }
                }
            }
        }
        return type_system.ANY_TYPE;
    }

    // Handle frame member access
    if (object_type && object_type->tag == TypeTag::Frame) {
        // Get the frame name from the FrameType
        auto frameTypeData = std::get_if<FrameType>(&object_type->extra);
        if (!frameTypeData) {
            add_error("Invalid frame type", expr->line);
            return type_system.ANY_TYPE;
        }
        
        std::string frame_name = frameTypeData->name;
        
        // Look up the frame declaration
        const FrameInfo* p_frame_info = lookup_frame_info(frame_name);
        if (!p_frame_info && !import_aliases.count(frame_name)) {
            add_error("Unknown frame type: " + frame_name, expr->line);
            return type_system.ANY_TYPE;
        }
        
        FrameInfo dummy_info;
        const FrameInfo& frame_info = p_frame_info ? *p_frame_info : dummy_info;
        
        // Check if this is a module alias access
        if (import_aliases.count(frame_name)) {
            std::string qualified_name = frame_name + "." + member_name;
            TypePtr member_type = lookup_variable(qualified_name);
            std::string target_mod = import_aliases[frame_name];
            if ((!member_type || member_type->tag == TypeTag::Nil) && !target_mod.empty()) {
                member_type = lookup_variable(target_mod + "." + member_name);
            }
            if (member_type && member_type->tag != TypeTag::Nil) {
                return wrap_result(member_type);
            }
            // Check for functions
            if (function_signatures.count(qualified_name)) {
                const auto& sig = function_signatures[qualified_name];
                TypePtr func_type = type_system.createFunctionType(sig.param_types, sig.return_type);
                return wrap_result(func_type);
            }
            if (!target_mod.empty() && function_signatures.count(target_mod + "." + member_name)) {
                const auto& sig = function_signatures[target_mod + "." + member_name];
                TypePtr func_type = type_system.createFunctionType(sig.param_types, sig.return_type);
                return wrap_result(func_type);
            }
            // Check for frames
            if (!target_mod.empty() && frame_declarations.count(target_mod + "." + member_name)) {
                TypePtr ft = type_system.createFrameType(target_mod + "." + member_name);
                return wrap_result(ft);
            }
            // Check for enums
            std::string enum_full = target_mod.empty() ? qualified_name : (target_mod + "." + member_name);
            TypePtr et = type_system.getType(enum_full);
            if (!et || et->tag == TypeTag::Nil) et = type_system.getType(qualified_name);
            if (!et || et->tag == TypeTag::Nil) et = type_system.getType(member_name);
            if (et && et->tag == TypeTag::Enum) {
                return wrap_result(et);
            }
        }

        if (!frame_info.declaration) {
            // If it's a module alias, we shouldn't fail if we just haven't found the member yet
            // but we should have found it if it exists.
            if (import_aliases.count(frame_name)) {
                std::vector<std::string> module_candidates;
                std::string prefix = frame_name + ".";
                for (const auto& pair : variable_types) {
                    if (pair.first.rfind(prefix, 0) == 0) {
                        module_candidates.push_back(pair.first.substr(prefix.length()));
                    }
                }
                for (const auto& pair : function_signatures) {
                    if (pair.first.rfind(prefix, 0) == 0) {
                        module_candidates.push_back(pair.first.substr(prefix.length()));
                    }
                }
                std::string suggestion = find_similar_name(member_name, module_candidates);

                std::string msg = "module `" + frame_name + "` has no member named `" + member_name + "`";
                msg += "\n\n= reason: member not found in module `" + frame_name + "`";
                if (!suggestion.empty()) {
                    msg += "\n= help: did you mean `" + suggestion + "`?";
                } else {
                    msg += "\n= help: check the module export list or spelling";
                }
                add_error(msg, expr->line);
            } else {
                add_error("Invalid frame declaration for " + frame_name, expr->line);
            }
            return type_system.ANY_TYPE;
        }

        // Check if member is a field
        for (const auto& [field_name, field_type] : frame_info.fields) {
            if (field_name == member_name) {
                if (frame_info.declaration) {
                    for (const auto& field : frame_info.declaration->fields) {
                        if (field->name == member_name) {
                            if (!is_visible(frame_name, field->visibility, expr->line)) {
                                add_error("Cannot access " + LM::Frontend::AST::visibilityToString(field->visibility) +
                                         " field '" + member_name + "' of frame '" + frame_name + "'", expr->line);
                            }
                            break;
                        }
                    }
                }
                return wrap_result(field_type);
            }
        }

        // Check if member is a field with function type (for callable fields)
        for (const auto& [field_name, field_type] : frame_info.fields) {
            if (field_name == member_name && field_type && field_type->tag == TypeTag::Function) {
                // This is a callable field - return the function type
                // The caller will handle the function invocation
                return wrap_result(field_type);
            }
        }
        
        // Check if member is a method
        for (const auto& method : frame_info.declaration->methods) {
            if (method->name == member_name) {
                // Check visibility
                if (!is_visible(frame_name, method->visibility, expr->line)) {
                    add_error("Cannot access " + LM::Frontend::AST::visibilityToString(method->visibility) +
                             " method '" + member_name + "' of frame '" + frame_name + "'", expr->line);
                }
                
                // Return the method as a function type
                std::vector<TypePtr> param_types;
                for (const auto& p : method->parameters) param_types.push_back(resolve_type_annotation(p.second));
                TypePtr return_type = method->returnType ? resolve_type_annotation(method->returnType) : type_system.NIL_TYPE;
                TypePtr func_type = type_system.createFunctionType(param_types, return_type);
                return wrap_result(func_type);
            }
        }

        // Check promoted methods from embedded components (frames and mixins)
        if (frame_info.declaration) {
            for (const auto& embed_stmt : frame_info.declaration->embeds) {
                const FrameInfo* p_embedded_info = lookup_frame_info(embed_stmt->typeName);
                if (p_embedded_info && p_embedded_info->declaration) {
                    for (const auto& method : p_embedded_info->declaration->methods) {
                        if (method->name == member_name) {
                            std::vector<TypePtr> param_types;
                            for (const auto& p : method->parameters) param_types.push_back(resolve_type_annotation(p.second));
                            TypePtr return_type = method->returnType ? resolve_type_annotation(method->returnType) : type_system.NIL_TYPE;
                            TypePtr func_type = type_system.createFunctionType(param_types, return_type);
                            return wrap_result(func_type);
                        }
                    }
                } else {
                    auto mixin_it = mixin_declarations.find(embed_stmt->typeName);
                    if (mixin_it != mixin_declarations.end()) {
                        for (const auto& method : mixin_it->second->methods) {
                            if (method->name == member_name) {
                                std::vector<TypePtr> param_types;
                                for (const auto& p : method->parameters) param_types.push_back(resolve_type_annotation(p.second));
                                TypePtr return_type = method->returnType ? resolve_type_annotation(method->returnType) : type_system.NIL_TYPE;
                                TypePtr func_type = type_system.createFunctionType(param_types, return_type);
                                return wrap_result(func_type);
                            }
                        }
                    }
                }
            }
        }
        
        // Check init and deinit methods
        if (member_name == "init" && frame_info.declaration->init) {
            if (frame_info.declaration->init->returnType) {
                TypePtr return_type = resolve_type_annotation(frame_info.declaration->init->returnType);
                expr->inferred_type = return_type;
                return return_type;
            } else {
                expr->inferred_type = type_system.NIL_TYPE;
                return type_system.NIL_TYPE;
            }
        }
        
        if (member_name == "deinit" && frame_info.declaration->deinit) {
            expr->inferred_type = type_system.NIL_TYPE;
            return type_system.NIL_TYPE;
        }
        
        // Member not found
        if (is_failed_type(frame_name)) {
            expr->inferred_type = type_system.ANY_TYPE;
            return type_system.ANY_TYPE;
        }

        std::vector<std::string> member_candidates;
        for (const auto& [field_name, field_type] : frame_info.fields) {
            member_candidates.push_back(field_name);
        }
        if (frame_info.declaration) {
            for (const auto& method : frame_info.declaration->methods) {
                member_candidates.push_back(method->name);
            }
        }
        std::string suggestion = find_similar_name(member_name, member_candidates);

        std::string msg = "frame `" + frame_name + "` has no member named `" + member_name + "`";
        msg += "\n\n= reason: member not found on frame `" + frame_name + "`";
        if (!suggestion.empty()) {
            msg += "\n= help: did you mean `" + suggestion + "`?";
        } else {
            msg += "\n= help: check the frame definition or spelling";
        }
        add_error(msg, expr->line);
        return type_system.ANY_TYPE;
    }
    
    // Handle structural type member access
    if (object_type->tag == TypeTag::Structural) {
        auto* structType = std::get_if<StructuralType>(&object_type->extra);
        if (structType) {
            for (const auto& field : structType->fields) {
                if (field.first == member_name) {
                    expr->inferred_type = field.second;
                    return field.second;
                }
            }
        }
        add_error("Structural type has no member " + member_name, expr->line);
        return type_system.ANY_TYPE;
    }
    // Handle other types of member access (e.g. built-in types like String, List)
    if (object_type->tag == TypeTag::String) {
        if (member_name == "len") return type_system.INT_TYPE;
        if (member_name == "upper" || member_name == "lower") return type_system.FUNCTION_TYPE;
    } else if (object_type->tag == TypeTag::List) {
        if (member_name == "len" || member_name == "length") return type_system.INT_TYPE;
        if (member_name == "append" || member_name == "pop" || member_name == "reserve") {
            if (member_name == "reserve") {
                return type_system.createFunctionType({type_system.INT_TYPE}, type_system.NIL_TYPE);
            }
            // Create a specific function type for list methods if possible
            if (member_name == "append") {
                if (auto* lt = std::get_if<ListType>(&object_type->extra)) {
                    return type_system.createFunctionType({lt->elementType}, type_system.NIL_TYPE);
                }
            }
            if (member_name == "pop") {
                if (auto* lt = std::get_if<ListType>(&object_type->extra)) {
                    return type_system.createFunctionType({}, lt->elementType);
                }
            }
            return type_system.FUNCTION_TYPE;
        }
    } else if (object_type->tag == TypeTag::Dict) {
        if (member_name == "len" || member_name == "length") return type_system.INT_TYPE;
        if (member_name == "keys" || member_name == "values" || member_name == "items" || member_name == "iter") return type_system.FUNCTION_TYPE;
    }

    std::string type_str = object_type->toString();
    if (type_str.find("Frame<") == 0) {
        std::string frame_name = type_str.substr(6, type_str.length() - 7);
        if (is_failed_type(frame_name)) {
            return type_system.ANY_TYPE;
        }
    }

    add_error("Type '" + object_type->toString() + "' has no member '" + member_name + "'", expr->line);
    return type_system.ANY_TYPE;
}

TypePtr TypeChecker::check_index_expr(std::shared_ptr<LM::Frontend::AST::IndexExpr> expr) {
    if (!expr) return nullptr;
    
    TypePtr object_type = check_expression(expr->object);
    TypePtr index_type = check_expression(expr->index);
    
    if (!object_type || !index_type) return type_system.ANY_TYPE;

    if (object_type->tag == TypeTag::Any) {
        return type_system.ANY_TYPE;
    }

    if (object_type->tag == TypeTag::List) {
        if (index_type->tag != TypeTag::Int && index_type->tag != TypeTag::Int64) {
             add_error("List index must be an integer, got " + index_type->toString(), expr->line);
        }
        if (auto lt = std::get_if<ListType>(&object_type->extra)) {
            return lt->elementType;
        }
    } else if (object_type->tag == TypeTag::Dict) {
        if (auto dt = std::get_if<DictType>(&object_type->extra)) {
            if (dt->keyType && dt->keyType->tag != TypeTag::Nil && dt->keyType->tag != TypeTag::Any &&
                !is_type_compatible(dt->keyType, index_type)) {
                add_error("Dictionary key type mismatch: expected " + dt->keyType->toString() +
                         ", got " + index_type->toString(), expr->line);
            }
            return dt->valueType ? dt->valueType : type_system.ANY_TYPE;
        }
    } else if (object_type->tag == TypeTag::String) {
        if (index_type->tag != TypeTag::Int && index_type->tag != TypeTag::Int64) {
             add_error("String index must be an integer, got " + index_type->toString(), expr->line);
        }
        return type_system.INT64_TYPE;
    } else if (object_type->tag == TypeTag::Tuple) {
        bool is_valid_index = (index_type->tag == TypeTag::Int || index_type->tag == TypeTag::Int64);
        if (!is_valid_index) {
            if (auto lit = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr->index)) {
                if (std::holds_alternative<std::string>(lit->value)) {
                    const auto& str_val = std::get<std::string>(lit->value);
                    if (!str_val.empty() && std::all_of(str_val.begin(), str_val.end(), ::isdigit)) {
                        is_valid_index = true;
                    }
                }
            }
        }
        if (!is_valid_index) {
             add_error("Tuple index must be an integer, got " + index_type->toString(), expr->line);
        }
        if (auto tt = std::get_if<TupleType>(&object_type->extra)) {
            // Check if index is constant and within bounds
            if (auto lit = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr->index)) {
                if (std::holds_alternative<std::string>(lit->value)) {
                    try {
                        int64_t idx = std::stoll(std::get<std::string>(lit->value));
                        if (idx < 0 || idx >= (int64_t)tt->elementTypes.size()) {
                            add_error("Tuple index out of bounds: index " + std::to_string(idx) + 
                                     " is outside valid range [0, " + std::to_string(tt->elementTypes.size() - 1) + "]",
                                     expr->line);
                        }
                        if (idx >= 0 && idx < (int64_t)tt->elementTypes.size()) {
                            return tt->elementTypes[idx];
                        }
                    } catch (...) {
                        // Invalid integer literal
                    }
                }
            }
            return type_system.ANY_TYPE;
        }
    }

    add_error("Cannot index type '" + object_type->toString() + "'", expr->line);
    return type_system.ANY_TYPE;
}

TypePtr TypeChecker::check_list_expr(std::shared_ptr<LM::Frontend::AST::ListExpr> expr, TypePtr expected_type) {
    if (!expr) return nullptr;
    
    if (expr->elements.empty()) {
        // Empty list - use expected type if available and it's a list type
        if (expected_type && expected_type->tag == TypeTag::List) {
            expr->inferred_type = expected_type;
            return expected_type;
        }
        // Otherwise return generic list type
        TypePtr genericList = type_system.createTypedListType(type_system.ANY_TYPE);
        expr->inferred_type = genericList;
        return genericList;
    }
    
    // Check all elements and infer common element type
    std::vector<TypePtr> elementTypes;
    for (const auto& elem : expr->elements) {
        TypePtr elemType = check_expression(elem);
        elementTypes.push_back(elemType);
    }
    
    // Enforce strict homogeneous element typing with no implicit widening.
    TypePtr commonElementType = elementTypes[0];
    bool consistent = true;
    for (size_t i = 1; i < elementTypes.size(); ++i) {
        if (!commonElementType || !elementTypes[i] ||
            commonElementType->toString() != elementTypes[i]->toString()) {
            consistent = false;
            break;
        }
    }
    
    if (!consistent) {
        commonElementType = type_system.ANY_TYPE;
    }
    
    TypePtr listType = type_system.createTypedListType(commonElementType);
    expr->inferred_type = listType;
    return listType;
}

TypePtr TypeChecker::check_tuple_expr(std::shared_ptr<LM::Frontend::AST::TupleExpr> expr) {
    if (!expr) return nullptr;
    
    // Check all elements and collect their types
    std::vector<TypePtr> elementTypes;
    for (const auto& elem : expr->elements) {
        TypePtr elemType = check_expression(elem);
        elementTypes.push_back(elemType);
    }
    
    // Create tuple type with the element types
    TypePtr tupleType = type_system.createTupleType(elementTypes);
    expr->inferred_type = tupleType;
    return tupleType;
}

TypePtr TypeChecker::check_dict_expr(std::shared_ptr<LM::Frontend::AST::DictExpr> expr) {
    if (!expr) return nullptr;
    
    if (expr->entries.empty()) {
        // Empty dictionary - return generic dict type
        TypePtr genericDict = type_system.createTypedDictType(type_system.ANY_TYPE, type_system.ANY_TYPE);
        expr->inferred_type = genericDict;
        return genericDict;
    }
    
    // Check all entries and infer common key and value types
    std::vector<TypePtr> keyTypes;
    std::vector<TypePtr> valueTypes;
    
    for (const auto& [keyExpr, valueExpr] : expr->entries) {
        TypePtr keyType = check_expression(keyExpr);
        TypePtr valueType = check_expression(valueExpr);
        keyTypes.push_back(keyType);
        valueTypes.push_back(valueType);
    }
    
    // Enforce strict homogeneous key/value typing with no implicit widening.
    TypePtr commonKeyType = keyTypes[0];
    TypePtr commonValueType = valueTypes[0];
    
    for (size_t i = 1; i < keyTypes.size(); ++i) {
        if (!commonKeyType || !keyTypes[i] ||
            commonKeyType->toString() != keyTypes[i]->toString()) {
            add_error("Inconsistent key types in dictionary literal: expected all keys to be '" +
                    (commonKeyType ? commonKeyType->toString() : "unknown") +
                    "', found '" + (keyTypes[i] ? keyTypes[i]->toString() : "unknown") + "'", expr->line);
            return type_system.createTypedDictType(type_system.NIL_TYPE, type_system.ANY_TYPE);
        }
    }
    
    bool valuesConsistent = true;
    for (size_t i = 1; i < valueTypes.size(); ++i) {
        if (!commonValueType || !valueTypes[i] ||
            commonValueType->toString() != valueTypes[i]->toString()) {
            valuesConsistent = false;
            break;
        }
    }
    
    if (!valuesConsistent) {
        commonValueType = type_system.ANY_TYPE;
    }
    
    TypePtr dictType = type_system.createTypedDictType(commonKeyType, commonValueType);
    expr->inferred_type = dictType;
    return dictType;
}

TypePtr TypeChecker::check_interpolated_string_expr(std::shared_ptr<LM::Frontend::AST::InterpolatedStringExpr> expr) {
    if (!expr) return nullptr;
    
    for (const auto& part : expr->parts) {
        if (std::holds_alternative<std::shared_ptr<LM::Frontend::AST::Expression>>(part)) {
            check_expression(std::get<std::shared_ptr<LM::Frontend::AST::Expression>>(part));
        }
    }
    
    return type_system.STRING_TYPE;
}

TypePtr TypeChecker::check_lambda_expr(std::shared_ptr<LM::Frontend::AST::LambdaExpr> expr) {
    if (!expr) return nullptr;
    
    // Create new scope for lambda parameters
    enter_scope();
    lambda_captures_stack.emplace_back();
    lambda_scope_markers.push_back(current_scope.get());
    
    // Process parameters and add them to scope
    std::vector<TypePtr> paramTypes;
    for (const auto& param : expr->params) {
        TypePtr paramType = type_system.ANY_TYPE;
        if (param.second) {
            paramType = resolve_type_annotation(param.second);
        }
        paramTypes.push_back(paramType);
        declare_variable(param.first, paramType);
    }
    
    // Determine return type
    TypePtr returnType = type_system.ANY_TYPE;
    if (expr->returnType.has_value()) {
        returnType = resolve_type_annotation(expr->returnType.value());
    } else {
        // Enhanced return type inference from lambda body
        returnType = infer_lambda_return_type(expr->body);
    }
    
    // Set up function context for lambda
    auto prevFunction = current_function;
    auto prevReturnType = current_return_type;
    
    // Create a temporary function signature for the lambda
    FunctionSignature lambdaSignature;
    lambdaSignature.name = "<lambda>";
    lambdaSignature.param_types = paramTypes;
    lambdaSignature.return_type = returnType;
    lambdaSignature.can_fail = false;
    lambdaSignature.error_types = {};
    
    current_function = nullptr; // Lambdas don't have function declarations
    current_return_type = returnType;
    
    // Check lambda body
    TypePtr bodyType = check_statement(expr->body);
    
    // Restore previous context
    current_function = prevFunction;
    current_return_type = prevReturnType;

    // Materialize deterministic capture list for backend closure lowering
    expr->capturedVars = lambda_captures_stack.back();
    lambda_captures_stack.pop_back();
    lambda_scope_markers.pop_back();
    
    exit_scope(); // Exit lambda scope
    
    // Create and return function type
    std::vector<std::string> param_names;
    for (const auto& p : expr->params) param_names.push_back(p.first);
    TypePtr functionType = type_system.createFunctionType(param_names, paramTypes, returnType);
    expr->inferred_type = functionType;
    return functionType;
}

bool TypeChecker::should_capture_variable(const std::string& name) const {
    if (lambda_captures_stack.empty() || lambda_scope_markers.empty() || !current_scope) {
        return false;
    }

    // Find the nearest scope that defines this symbol.
    const Scope* defining_scope = nullptr;
    const Scope* scope = current_scope.get();
    while (scope) {
        if (scope->variables.find(name) != scope->variables.end()) {
            defining_scope = scope;
            break;
        }
        scope = scope->parent.get();
    }

    // If it's not in lexical scopes, it's global/module/builtin lookup and should not be captured.
    if (!defining_scope) {
        return false;
    }

    // Module-level bindings live in the root scope (no parent). They are
    // globals, not captures: capturing them snapshots the value at closure
    // creation, so reads inside the closure see a stale copy and writes are
    // lost. Let them resolve through the normal global path instead.
    if (defining_scope->parent == nullptr) {
        return false;
    }

    // A capture is a symbol defined outside the current lambda lexical boundary.
    const Scope* lambda_scope = lambda_scope_markers.back();
    scope = current_scope.get();
    while (scope) {
        if (scope == defining_scope) {
            return false; // Defined in lambda scope or nested blocks within it.
        }
        if (scope == lambda_scope) {
            break;
        }
        scope = scope->parent.get();
    }

    return true;
}

TypePtr TypeChecker::check_error_construct_expr(std::shared_ptr<LM::Frontend::AST::ErrorConstructExpr> expr) {
    if (!expr) return nullptr;

    // Type-check the payload expression so its inferred type is available for
    // error-type inference (e.g. `err(e)` needs the static type of `e`).
    if (expr->payload) {
        check_expression(expr->payload);
    }
    
    // For err() constructs, we need to infer the Type? from the function's return type context
    // If we're in a function that returns Type?, then err() should return that same Type?
    
    TypePtr error_union_type = nullptr;
    
    if (current_return_type && current_return_type->tag == TypeTag::ErrorUnion) {
        // We're in a function that returns a fallible type, use that type
        error_union_type = current_return_type;
    } else if (current_return_type && type_system.isFallibleType(current_return_type)) {
        // We're in a function that returns a fallible type, use that type
        error_union_type = current_return_type;
    } else {
        // Fallback: create a generic error union type
        // This should ideally be inferred from context in a full implementation
        error_union_type = type_system.createFallibleType(type_system.NIL_TYPE);
    }
    
    expr->inferred_type = error_union_type;
    return error_union_type;
}

TypePtr TypeChecker::check_ok_construct_expr(std::shared_ptr<LM::Frontend::AST::OkConstructExpr> expr) {
    if (!expr) return nullptr;
    
    // Check the value expression first
    TypePtr value_type = check_expression(expr->value);
    if (!value_type) {
        add_error("Failed to determine type of ok() value", expr->line);
        return nullptr;
    }
    
    // Create a fallible type (Type?) with the value type as the success type
    // If we're in a function context, try to match the return type
    TypePtr ok_type = nullptr;
    
    if (current_return_type && current_return_type->tag == TypeTag::ErrorUnion) {
        // We're in a function that returns a fallible type
        // Check if the value type is compatible with the expected success type
        TypePtr expected_success_type = type_system.getFallibleSuccessType(current_return_type);
        if (expected_success_type && is_type_compatible(expected_success_type, value_type)) {
            ok_type = current_return_type;
        } else {
            add_error("ok() value type doesn't match function return type", expr->line);
            ok_type = type_system.createFallibleType(value_type);
        }
    } else {
        // Create a new fallible type with the value type
        ok_type = type_system.createFallibleType(value_type);
    }
    
    expr->inferred_type = ok_type;
    return ok_type;
}

// True when every path through the statement produces a value via `return`
// (used to decide whether a `? else` fallback can leave the result nil).
static bool stmt_always_returns(const LM::Frontend::AST::Statement* stmt) {
    if (!stmt) return false;
    if (dynamic_cast<const LM::Frontend::AST::ReturnStatement*>(stmt)) return true;
    if (auto* block = dynamic_cast<const LM::Frontend::AST::BlockStatement*>(stmt))
        return !block->statements.empty() && stmt_always_returns(block->statements.back().get());
    if (auto* ifs = dynamic_cast<const LM::Frontend::AST::IfStatement*>(stmt))
        return stmt_always_returns(ifs->thenBranch.get()) && stmt_always_returns(ifs->elseBranch.get());
    return false;
}

TypePtr TypeChecker::check_fallible_expr(std::shared_ptr<LM::Frontend::AST::FallibleExpr> expr) {
    if (!expr) return nullptr;
    
    // Check the expression that might be fallible
    TypePtr expr_type = check_expression(expr->expression);
    if (!expr_type) {
        add_error("Failed to determine type of fallible expression", expr->line);
        return nullptr;
    }
    
    // The expression should be a fallible type (T?) or the pure optional
    // `T | nil` (a union with a Nil member).
    bool is_optional_union = false;
    if (expr_type->tag == TypeTag::Union) {
        if (const auto* u = std::get_if<UnionType>(&expr_type->extra)) {
            for (const auto& v : u->types) {
                if (v && v->tag == TypeTag::Nil) { is_optional_union = true; break; }
            }
        }
    }
    if (!type_system.isFallibleType(expr_type) && !is_optional_union) {
        add_error("? operator can only be used on fallible types (T?) or optionals (T | nil)", expr->line);
        return nullptr;
    }

    // The ? operator unwraps to the success/payload type
    TypePtr success_type = nullptr;
    if (type_system.isFallibleType(expr_type)) {
        success_type = type_system.getFallibleSuccessType(expr_type);
    } else {
        // Pure optional: the payload is the union minus Nil.
        if (const auto* u = std::get_if<UnionType>(&expr_type->extra)) {
            std::vector<TypePtr> members;
            for (const auto& v : u->types) {
                if (v && v->tag != TypeTag::Nil) members.push_back(v);
            }
            if (members.size() == 1) success_type = members[0];
            else if (!members.empty()) success_type = type_system.createUnionType(members);
        }
    }
    if (!success_type) {
        add_error("Failed to extract payload type", expr->line);
        return type_system.NIL_TYPE;
    }

    // Type-check the `? else { ... }` fallback body so its expressions get
    // inferred types for LIR lowering (self method calls, list.append, etc.).
    if (expr->elseHandler) {
        check_statement(expr->elseHandler);
    }

    // Bare `?` propagation of an optional returns nil, so the enclosing
    // function's return type must admit nil. Fallible returns (T?/T?Err)
    // reject nil — use `? else { return err(...); }` to bridge explicitly.
    if (is_optional_union && !expr->elseHandler && current_return_type) {
        bool admits_nil = false;
        if (current_return_type->tag == TypeTag::Nil || current_return_type->tag == TypeTag::Any) {
            admits_nil = true;
        } else if (current_return_type->tag == TypeTag::Union) {
            if (const auto* u = std::get_if<UnionType>(&current_return_type->extra)) {
                for (const auto& v : u->types) {
                    if (v && v->tag == TypeTag::Nil) { admits_nil = true; break; }
                }
            }
        }
        if (!admits_nil) {
            add_error("? cannot propagate nil through return type '" + current_return_type->toString() +
                      "': handle absence with `? else { ... }` or match", expr->line);
            return nullptr;
        }
    }

    // A `? else` block that can complete without producing a value leaves the
    // result potentially nil (bare trailing expressions are discarded). Widen
    // the type to a union so consumers keep erased-word semantics — otherwise
    // an `int` binding silently holds the nil word and prints/compares as `2`.
    if (expr->elseHandler && !stmt_always_returns(expr->elseHandler.get())) {
        expr->inferred_type = type_system.createUnionType({success_type, type_system.NIL_TYPE});
        return expr->inferred_type;
    }

    expr->inferred_type = success_type;
    return success_type;
}

TypePtr TypeChecker::check_cast_expr(std::shared_ptr<LM::Frontend::AST::CastExpr> expr) {
    if (!expr) return nullptr;

    TypePtr source_type = check_expression(expr->expression);
    TypePtr target_type = resolve_type_annotation(expr->targetType);

    // Strict rules for decimals
    if (is_decimal_type(source_type) || is_decimal_type(target_type)) {
        // Only allow decimal to decimal or other numeric to decimal (with caution)
        if (!is_numeric_type(source_type)) {
            add_error("Cannot cast non-numeric type " + source_type->toString() + " to decimal", expr->line);
        }
    }

    expr->inferred_type = target_type;
    return target_type;
}

void TypeChecker::resolve_call_arguments(std::shared_ptr<LM::Frontend::AST::CallExpr> expr, const std::string& qualified_name) {
    if (!expr) return;

    auto sig_it = function_signatures.find(qualified_name);
    if (sig_it == function_signatures.end()) return;

    std::vector<std::pair<std::string, std::shared_ptr<LM::Frontend::AST::TypeAnnotation>>> params;
    std::vector<std::pair<std::string, std::pair<std::shared_ptr<LM::Frontend::AST::TypeAnnotation>, std::shared_ptr<LM::Frontend::AST::Expression>>>> optional_params;

    if (auto func_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionDeclaration>(sig_it->second.declaration)) {
        params = func_decl->params;
        optional_params = func_decl->optionalParams;
    } else if (auto method_decl = std::dynamic_pointer_cast<LM::Frontend::AST::FrameMethod>(sig_it->second.declaration)) {
        params = method_decl->parameters;
        optional_params = method_decl->optionalParams;
    } else {
        return;
    }

    std::vector<std::string> param_names;
    for (const auto& p : params) {
        param_names.push_back(p.first);
    }
    for (const auto& op : optional_params) {
        param_names.push_back(op.first);
    }

    std::vector<std::shared_ptr<LM::Frontend::AST::Expression>> mapped_args;
    size_t num_positional = expr->arguments.size();
    bool has_errors = false;
    std::unordered_set<std::string> consumed_named;

    for (size_t i = 0; i < param_names.size(); ++i) {
        const std::string& param_name = param_names[i];
        if (i < num_positional) {
            if (expr->namedArgs.count(param_name)) {
                add_error("Parameter '" + param_name + "' passed both positionally and as named argument in call to '" + qualified_name + "'", expr->line);
                has_errors = true;
            }
            mapped_args.push_back(expr->arguments[i]);
        } else {
            auto it = expr->namedArgs.find(param_name);
            if (it != expr->namedArgs.end()) {
                mapped_args.push_back(it->second);
                consumed_named.insert(param_name);
            } else {
                if (i < params.size()) {
                    add_error("Missing argument for required parameter '" + param_name + "' in call to '" + qualified_name + "'", expr->line);
                    has_errors = true;
                } else {
                    size_t opt_idx = i - params.size();
                    if (opt_idx < optional_params.size() && optional_params[opt_idx].second.second) {
                        mapped_args.push_back(optional_params[opt_idx].second.second);
                    } else if (opt_idx < optional_params.size() && optional_params[opt_idx].second.first && optional_params[opt_idx].second.first->isOptional) {
                        // Optional type (str?) without explicit default - use nil
                        auto nil_expr = std::make_shared<LM::Frontend::AST::LiteralExpr>();
                        nil_expr->value = nullptr;
                        nil_expr->literalType = LM::Frontend::TokenType::NIL;
                        nil_expr->inferred_type = type_system.NIL_TYPE;
                        mapped_args.push_back(nil_expr);
                    } else {
                        add_error("Missing argument for optional parameter '" + param_name + "' with no default value in call to '" + qualified_name + "'", expr->line);
                        has_errors = true;
                    }
                }
            }
        }
    }

    for (const auto& [name, val] : expr->namedArgs) {
        if (!consumed_named.count(name)) {
            if (qualified_name.find(".init") == std::string::npos) {
                add_error("Function '" + qualified_name + "' has no parameter named '" + name + "'", expr->line);
                has_errors = true;
            }
        }
    }

    if (!has_errors) {
        expr->arguments = mapped_args;
        expr->namedArgs.clear();
    }
}

TypePtr TypeChecker::check_staged_expr(std::shared_ptr<LM::Frontend::AST::StagedExpr> staged_expr) {
    if (!staged_expr) return type_system.NIL_TYPE;
    if (staged_expr->expression) {
        auto evaluated = evaluate_staged_expression(staged_expr->expression, 0);
        if (evaluated) {
            staged_expr->expression = evaluated;
            TypePtr res = check_expression(evaluated);
            staged_expr->inferred_type = res;
            return res;
        }
    } else if (staged_expr->block) {
        auto eval_node = evaluate_staged_statement_node(staged_expr->block, 0);
        if (auto blk = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(eval_node)) {
            staged_expr->block = blk;
            TypePtr res = check_block_statement(blk);
            if (blk->statements.size() == 1) {
                if (auto expr_stmt = std::dynamic_pointer_cast<LM::Frontend::AST::ExprStatement>(blk->statements[0])) {
                    if (expr_stmt->expression) {
                        staged_expr->expression = expr_stmt->expression;
                    }
                }
            }
            staged_expr->inferred_type = res;
            return res;
        }
    }
    staged_expr->inferred_type = type_system.NIL_TYPE;
    return type_system.NIL_TYPE;
}

std::shared_ptr<LM::Frontend::AST::Expression> TypeChecker::evaluate_staged_expression(std::shared_ptr<LM::Frontend::AST::Expression> expr, size_t depth) {
    if (!expr) return nullptr;
    if (!stage0_charge(expr->line)) return expr;
    if (depth >= STAGE0_MAX_DEPTH) {
        add_error("staged evaluation error: maximum recursion depth exceeded (1000 nested nodes)", expr->line);
        staged_budget_exhausted_ = true;
        return expr;
    }

    if (auto lit = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(expr)) {
        return lit;
    }
    if (auto var = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr)) {
        auto it_int = constant_ints.find(var->name);
        if (it_int != constant_ints.end()) {
            auto lit = std::make_shared<LM::Frontend::AST::LiteralExpr>();
            lit->line = var->line;
            lit->value = std::to_string(it_int->second);
            lit->literalType = TokenType::INT_LITERAL;
            lit->inferred_type = type_system.INT64_TYPE;
            stage0_charge(var->line, 0, sizeof(LM::Frontend::AST::LiteralExpr));
            return lit;
        }
        auto it_dbl = constant_doubles.find(var->name);
        if (it_dbl != constant_doubles.end()) {
            auto lit = std::make_shared<LM::Frontend::AST::LiteralExpr>();
            lit->line = var->line;
            lit->value = std::to_string(it_dbl->second);
            lit->literalType = TokenType::FLOAT_LITERAL;
            lit->inferred_type = type_system.FLOAT64_TYPE;
            stage0_charge(var->line, 0, sizeof(LM::Frontend::AST::LiteralExpr));
            return lit;
        }
        return var;
    }
    if (auto bin = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr)) {
        auto left_eval = evaluate_staged_expression(bin->left, depth + 1);
        auto right_eval = evaluate_staged_expression(bin->right, depth + 1);
        long long val_int = 0;
        double val_double = 0.0;
        bool is_int = false;
        if (evaluate_const_expr(bin, val_int, val_double, is_int, this)) {
            auto lit = std::make_shared<LM::Frontend::AST::LiteralExpr>();
            lit->line = bin->line;
            if (is_int) {
                lit->value = std::to_string(val_int);
                lit->literalType = TokenType::INT_LITERAL;
                lit->inferred_type = type_system.INT64_TYPE;
            } else {
                lit->value = std::to_string(val_double);
                lit->literalType = TokenType::FLOAT_LITERAL;
                lit->inferred_type = type_system.FLOAT64_TYPE;
            }
            stage0_charge(bin->line, 0, sizeof(LM::Frontend::AST::LiteralExpr));
            return lit;
        }
        bin->left = left_eval;
        bin->right = right_eval;
        return bin;
    }
    return expr;
}

} // namespace Frontend
} // namespace LM


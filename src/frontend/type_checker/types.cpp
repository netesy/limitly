#include "../type_checker.hh"

using namespace LM::Frontend;

namespace LM {
namespace Frontend {

bool TypeChecker::is_stage0_meta_name(const std::string& name) {
    return name == "type" || name == "enum" || name == "frame";
}

TypePtr TypeChecker::resolve_type_annotation(std::shared_ptr<LM::Frontend::AST::TypeAnnotation> annotation) {
    if (!annotation) return nullptr;

    TypePtr base_type = nullptr;

    // Stage-0 type constructor call in a type position, e.g. `var v: nullable(int) = ...`.
    if (annotation->isStagedCall) {
        base_type = resolve_staged_call_annotation(annotation);
        if (!base_type || base_type->tag == TypeTag::Nil) return base_type;
    }
    // Handle structural types
    else if (annotation->isStructural && !annotation->structuralFields.empty()) {
        std::vector<std::pair<std::string, TypePtr>> fields;
        for (const auto& field : annotation->structuralFields) {
            fields.push_back({field.name, resolve_type_annotation(field.type)});
        }
        base_type = type_system.createStructuralType(fields, annotation->hasRest);
    }
    // Handle union types
    else if (annotation->isUnion && !annotation->unionTypes.empty()) {
        std::vector<TypePtr> union_member_types;
        
        // Resolve each type in the union
        for (const auto& union_member : annotation->unionTypes) {
            TypePtr member_type = resolve_type_annotation(union_member);
            if (member_type) {
                union_member_types.push_back(member_type);
            }
        }
        
        if (!union_member_types.empty()) {
            // Create a union type using the type system
            base_type = type_system.createUnionType(union_member_types);
        }
    }
    
    // Handle List types (e.g., [int])
    else if (annotation->isList) {
        TypePtr elemType = type_system.ANY_TYPE;
        if (annotation->elementType) {
            elemType = resolve_type_annotation(annotation->elementType);
        } else if (!annotation->functionParams.empty()) {
            elemType = resolve_type_annotation(annotation->functionParams[0]);
        }
        base_type = type_system.createTypedListType(elemType);
    }

    // Handle Dict types (e.g., {str: int})
    else if (annotation->isDict) {
        TypePtr keyType = type_system.ANY_TYPE;
        TypePtr valType = type_system.ANY_TYPE;
        if (annotation->keyType && annotation->valueType) {
            keyType = resolve_type_annotation(annotation->keyType);
            valType = resolve_type_annotation(annotation->valueType);
        } else if (annotation->functionParams.size() >= 2) {
            keyType = resolve_type_annotation(annotation->functionParams[0]);
            valType = resolve_type_annotation(annotation->functionParams[1]);
        }
        base_type = type_system.createTypedDictType(keyType, valType);
    }

    // Handle Tuple types (e.g., (int, str))
    else if (annotation->isTuple) {
        std::vector<TypePtr> elementTypes;
        for (const auto& t : annotation->tupleTypes) {
            elementTypes.push_back(resolve_type_annotation(t));
        }
        base_type = type_system.createTupleType(elementTypes);
    }

    // Handle Function types (e.g., fn(int, int): int)
    else if (annotation->isFunction) {
        std::vector<TypePtr> paramTypes;
        std::vector<std::string> paramNames;
        
        // Handle both FunctionTypeAnnotation and generic TypeAnnotation with isFunction=true
        if (auto func_annot = std::dynamic_pointer_cast<LM::Frontend::AST::FunctionTypeAnnotation>(annotation)) {
            for (const auto& p : func_annot->parameters) {
                paramTypes.push_back(resolve_type_annotation(p.type));
                paramNames.push_back(p.name);
            }
            TypePtr returnType = func_annot->returnType ? resolve_type_annotation(func_annot->returnType) : type_system.NIL_TYPE;
            base_type = type_system.createFunctionType(paramNames, paramTypes, returnType);
        } else if (!annotation->functionParameters.empty()) {
            for (const auto& p : annotation->functionParameters) {
                paramTypes.push_back(resolve_type_annotation(p.type));
                paramNames.push_back(p.name);
            }
            TypePtr returnType = annotation->returnType ? resolve_type_annotation(annotation->returnType) : type_system.NIL_TYPE;
            base_type = type_system.createFunctionType(paramNames, paramTypes, returnType);
        } else {
            // Fallback for legacy functionParams
            for (const auto& p : annotation->functionParams) {
                paramTypes.push_back(resolve_type_annotation(p));
                paramNames.push_back("");
            }
            TypePtr returnType = annotation->returnType ? resolve_type_annotation(annotation->returnType) : type_system.NIL_TYPE;
            base_type = type_system.createFunctionType(paramNames, paramTypes, returnType);
        }
    }
    else {
        std::string type_name = annotation->typeName;
        size_t last_dot = type_name.rfind('.');
        if (last_dot != std::string::npos) {
            std::string alias = type_name.substr(0, last_dot);
            std::string member = type_name.substr(last_dot + 1);
            if (import_aliases.count(alias)) {
                type_name = import_aliases[alias] + "." + member;
            } else {
                size_t dot_pos = type_name.find('.');
                std::string first_alias = type_name.substr(0, dot_pos);
                std::string rest = type_name.substr(dot_pos + 1);
                if (import_aliases.count(first_alias)) {
                    type_name = import_aliases[first_alias] + "." + rest;
                }
            }
        }

        // A name bound to a type value inside a staged fold (generic-style parameter)
        // resolves directly to that type. Mirrors how frame fields of type `T` flatten.
        if (auto ct = constant_types_.find(type_name); ct != constant_types_.end()) {
            return ct->second;
        }
        if (auto ct2 = constant_types_.find(annotation->typeName); ct2 != constant_types_.end()) {
            return ct2->second;
        }

        // Stage-0 meta types: `type` (any type) plus the kind bounds `enum` and `frame`. They
        // are only meaningful as parameters of a staged fn returning `type` — the fold
        // executor consumes those annotations and enforces the bound — so the ordinary
        // signature pass maps them to `any` instead of failing to find such a type.
        if (is_stage0_meta_name(type_name) || is_stage0_meta_name(annotation->typeName)) {
            return type_system.ANY_TYPE;
        }

        // A bare name inside a module resolves to that module's own declaration
        // first, so same-named types in other modules cannot shadow it.
        if (type_name.find('.') == std::string::npos && !current_module_name.empty() &&
            current_module_name != "root") {
            base_type = type_system.getType(current_module_name + "." + type_name);
        }

        // First try to get the base type from the type system (handles built-in types and aliases)
        if (!base_type || base_type->tag == TypeTag::Nil) {
            base_type = type_system.getType(type_name);
        }

        // If not found with the expanded name, try the original name
        if (!base_type || base_type->tag == TypeTag::Nil) {
            base_type = type_system.getType(annotation->typeName);
        }
        // Check if getType returned NIL_TYPE (which means type not found)
        if (base_type && base_type->tag == TypeTag::Nil) {
            // Type not found, try type alias
            try {
                base_type = type_system.getTypeAlias(type_name);
            } catch (...) {
                base_type = nullptr;
            }
        }

        if (!base_type || base_type->tag == TypeTag::Nil) {
            // Handle special cases that might not be in the type system yet
            if (annotation->typeName == "atomic") {
                // atomic is an alias for i64
                base_type = type_system.INT64_TYPE;
            } else if (annotation->typeName == "any") {
                // any is the top type
                base_type = type_system.ANY_TYPE;
            } else if (annotation->typeName == "channel") {
                base_type = type_system.CHANNEL_TYPE;
            } else if (annotation->typeName == "nil") {
                base_type = type_system.NIL_TYPE;
            } else {
                // If it's not a built-in type, it might be a user-defined type alias or enum
                TypePtr custom_type = type_system.getType(annotation->typeName);
                if (custom_type && custom_type->tag != TypeTag::Nil) {
                    base_type = custom_type;
                } else if (const FrameInfo* fi = lookup_frame_info(type_name)) {
                    base_type = type_system.createFrameType(fi->name);
                    type_system.addUserDefinedType(annotation->typeName, base_type);
                } else if (const FrameInfo* fi2 = lookup_frame_info(annotation->typeName)) {
                    base_type = type_system.createFrameType(fi2->name);
                    type_system.addUserDefinedType(annotation->typeName, base_type);
                } else if (auto sf = find_staged_decl(type_name, stage0_scope_module_); sf && is_staged_type_fn(sf)) {
                    // Bare reference to a staged type constructor; the call form supplies
                    // the type arguments.
                    add_error("'" + type_name + "' is a staged type constructor and must be called with type arguments");
                    return type_system.NIL_TYPE;
                } else {
                    std::vector<std::string> candidates = get_visible_types();
                    std::string suggestion = find_similar_name(annotation->typeName, candidates);
                    std::string msg = "cannot find type `" + annotation->typeName + "`";
                    msg += "\n\n= reason: type is not defined in this scope";
                    if (!suggestion.empty()) {
                        msg += "\n= help: did you mean `" + suggestion + "`?";
                    } else {
                        msg += "\n= help: check that the type is declared and spelled correctly";
                    }
                    add_error(msg);
                    return type_system.NIL_TYPE;
                }
            }
        }
    }
    
    // Handle refinement types (e.g., int where value > 0)
    if (annotation->isRefined && annotation->refinementCondition) {
        // Create new scope to avoid polluting outer scope with 'value'
        enter_scope();
        // Bind 'value' to the base type for condition checking
        declare_variable("value", base_type);

        // Check the refinement condition
        TypePtr conditionType = check_expression(annotation->refinementCondition);
        if (!is_boolean_type(conditionType)) {
            add_error("Refinement condition must be boolean, got " + conditionType->toString(), annotation->refinementCondition->line);
        }

        exit_scope();

        RefinedType refined;
        refined.baseType = base_type;
        refined.condition = annotation->refinementCondition;
        base_type = std::make_shared<::Type>(TypeTag::Refined, refined);
    }

    // Handle optional types (e.g., str?, int?) - unified Type? system
    if (annotation->isOptional) {
        // Create a fallible type (Type?) using the unified error system
        // Type? is syntactic sugar for Result<Type, DefaultError>
        return type_system.createFallibleType(base_type);
    }
    
    // Handle specific fallible/error union types (e.g., int?DivisionByZero)
    if (annotation->isFallible) {
        return type_system.createErrorUnionType(base_type, annotation->errorTypes, false);
    }

    return base_type;
}

bool TypeChecker::is_type_compatible(TypePtr expected, TypePtr actual) {
    if (!expected || !actual) return false;
    if (expected->tag == TypeTag::Any || actual->tag == TypeTag::Any) return true;
    // Allow nil to be compatible with function types (for optional function parameters)
    if (actual->tag == TypeTag::Nil && expected->tag == TypeTag::Function) return true;
    // T? / T?Err are pure fallible types (T | Error): nil is not a member.
    // The pure optional is the explicit union `T | nil`.
    if (actual->tag == TypeTag::Nil && type_system.isFallibleType(expected)) return false;
    if (is_numeric_type(expected) && is_numeric_type(actual)) {
        if (is_decimal_type(expected) || is_decimal_type(actual)) {
            if (is_decimal_type(expected) && is_numeric_type(actual)) {
                return true;
            }
            return expected->tag == actual->tag;
        }
        return true;
    }

    auto get_base = [](const std::string& s) {
        size_t dot = s.find_last_of(".");
        return (dot != std::string::npos) ? s.substr(dot+1) : s;
    };

    if (actual->tag == TypeTag::Frame && expected->tag == TypeTag::Trait) {
        auto* fData = std::get_if<FrameType>(&actual->extra);
        auto* tData = std::get_if<TraitType>(&expected->extra);
        if (fData && tData) {
            auto check_methods = [&](const std::string& target_frame, const std::string& target_trait) {
                auto fit = frame_declarations.find(target_frame);
                if (fit == frame_declarations.end()) {
                    for(auto const& [k,v] : frame_declarations) if(get_base(k) == get_base(target_frame)){fit=frame_declarations.find(k); break;}
                }
                auto tit = trait_declarations.find(target_trait);
                if (tit == trait_declarations.end()) {
                    for(auto const& [k,v] : trait_declarations) if(get_base(k) == get_base(target_trait)){tit=trait_declarations.find(k); break;}
                }
                if (fit != frame_declarations.end() && tit != trait_declarations.end()) {
                    for (const auto& imp : fit->second.declaration->implements) if (get_base(imp) == get_base(target_trait)) return true;
                    for (const auto& tm : tit->second.declaration->methods) {
                        // Trait methods with a body are default implementations;
                        // a frame does not need to provide them itself.
                        if (tm->body) continue;
                        bool found = false;
                        for (const auto& fm : fit->second.declaration->methods) if (fm->name == tm->name) { found = true; break; }
                        if (!found) return false;
                    }
                    return true;
                }
                return false;
            };
            if (check_methods(fData->name, tData->name)) return true;
        }
    }
    if (actual->tag == TypeTag::Trait && expected->tag == TypeTag::Trait) {
        auto* aData = std::get_if<TraitType>(&actual->extra);
        auto* eData = std::get_if<TraitType>(&expected->extra);
        if (aData && eData && get_base(aData->name) == get_base(eData->name)) return true;
    }
    if (actual->tag == TypeTag::Frame && expected->tag == TypeTag::Frame) {
        auto* aData = std::get_if<FrameType>(&actual->extra);
        auto* eData = std::get_if<FrameType>(&expected->extra);
        if (aData && eData) {
            if (aData->name == eData->name) return true;
            if (get_base(aData->name) == get_base(eData->name)) return true;
        }
    }
    if (expected->tag == TypeTag::Refined) {
        if (const auto* refined = std::get_if<RefinedType>(&expected->extra)) return is_type_compatible(refined->baseType, actual);
    }
    if (actual->tag == TypeTag::Refined) {
        if (const auto* refined = std::get_if<RefinedType>(&actual->extra)) return is_type_compatible(expected, refined->baseType);
    }
    if (actual->tag == TypeTag::Dict && expected->tag == TypeTag::Dict) {
        auto* actualDict = std::get_if<DictType>(&actual->extra);
        auto* expectedDict = std::get_if<DictType>(&expected->extra);
        if (actualDict && expectedDict) {
            if ((actualDict->keyType->tag == TypeTag::Nil || actualDict->keyType->tag == TypeTag::Any) &&
                (actualDict->valueType->tag == TypeTag::Any || actualDict->valueType->tag == TypeTag::Nil)) {
                return true;
            }
        }
    }
    return type_system.isCompatible(actual, expected);
}

TypePtr TypeChecker::get_common_type(TypePtr left, TypePtr right) {
    return type_system.getCommonType(left, right);
}

bool TypeChecker::can_implicitly_convert(TypePtr from, TypePtr to) {
    // Simple conversion check - can be expanded later
    if (!from || !to) return false;
    if (from == to) return true;
    if (to->tag == TypeTag::Any) return true;
    
    // Numeric conversions using helper
    bool from_is_numeric = is_numeric_type(from);
    bool to_is_numeric = is_numeric_type(to);
    
    return from_is_numeric && to_is_numeric;
}

bool TypeChecker::check_function_call(const std::string& func_name, 
                                     const std::vector<TypePtr>& arg_types,
                                     TypePtr& result_type,
                                     int line) {
    // Check if it's a local variable in scope
    TypePtr callee_type = lookup_variable(func_name);
    if (callee_type) {
        if (callee_type->tag == TypeTag::Function) {
            if (auto* func_type = std::get_if<FunctionType>(&callee_type->extra)) {
                if (validate_argument_types(func_type->paramTypes, arg_types, func_name, line)) {
                    result_type = func_type->returnType;
                    return true;
                } else {
                    return false;
                }
            }
        }
        // A call on an any-typed value is a dynamic dispatch: its result is erased
        // to `any` rather than `nil`.
        if (callee_type->tag == TypeTag::Any) {
            result_type = type_system.ANY_TYPE;
            return true;
        }
        // It's a local variable (but not a statically known function type),
        // return false without adding an error; check_call_expr reports the failure.
        return false;
    }

    auto it = function_signatures.find(func_name);
    if (it == function_signatures.end()) {
        // Track this as an undefined symbol to suppress cascading errors
        undefined_symbols.insert(func_name);

        std::vector<std::string> candidates;
        for (const auto& pair : function_signatures) {
            candidates.push_back(pair.first);
            size_t dot_pos = pair.first.find_last_of('.');
            if (dot_pos != std::string::npos) {
                candidates.push_back(pair.first.substr(dot_pos + 1));
            }
        }
        std::string suggestion = find_similar_name(func_name, candidates);

        std::string msg = "cannot find function `" + func_name + "`";
        msg += "\n\n= reason: function is not declared in this scope";
        if (!suggestion.empty()) {
            msg += "\n= help: did you mean `" + suggestion + "`?";
        } else {
            msg += "\n= help: check that the function is declared and spelled correctly";
        }
        std::vector<LM::Error::Edit> _fn_edits;
        if (!suggestion.empty()) {
            std::string _ctx = get_code_context(line);
            size_t _pos = _ctx.find(func_name);
            if (_pos != std::string::npos) {
                LM::Error::Edit _e;
                _e.file = current_file_path;
                _e.startLine = line;
                _e.startColumn = static_cast<int>(_pos) + 1;
                _e.endLine = line;
                _e.endColumn = _e.startColumn + static_cast<int>(func_name.size());
                _e.replacement = suggestion;
                _e.safe = true;
                _e.confidence = 90;
                _fn_edits.push_back(_e);
            }
        }
        add_error(msg, line, "", _fn_edits);
        return false;
    }
    
    const FunctionSignature& sig = it->second;
    
    if (!validate_argument_types(sig.param_types, arg_types, func_name, line)) {
        return false;
    }
    
    result_type = sig.return_type;
    return true;
}

static std::vector<LM::Error::Edit> make_call_arg_type_edit_tc(const std::string& file, int line,
                                                              const std::string& source,
                                                              size_t arg_index,
                                                              const std::string& type_name) {
    std::vector<LM::Error::Edit> out;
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

static std::vector<LM::Error::Edit> make_remove_extra_args_edit(const std::string& file,
                                                          int line,
                                                          const std::string& line_source,
                                                          size_t keep_count) {
    std::vector<LM::Error::Edit> out;
    size_t open = line_source.find('(');
    size_t close = line_source.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close <= open) return out;
    std::vector<std::pair<size_t, size_t>> segs;
    size_t depth = 0;
    size_t seg_start = open + 1;
    for (size_t i = open + 1; i <= close; ++i) {
        char c = (i < close) ? line_source[i] : ',';
        if (i < close && (c == '(' || c == '[' || c == '{')) depth++;
        else if (i < close && (c == ')' || c == ']' || c == '}')) { if (depth > 0) depth--; }
        if (depth == 0 && (i == close || c == ',')) {
            size_t s = seg_start;
            size_t e = i;
            while (s < e && std::isspace((unsigned char)line_source[s])) s++;
            while (e > s && std::isspace((unsigned char)line_source[e - 1])) e--;
            if (s < e) segs.push_back({s, e});
            seg_start = i + 1;
        }
    }
    if (keep_count >= segs.size()) return out;
    size_t remove_start = segs[keep_count].first;
    size_t comma_pos = line_source.rfind(',', remove_start);
    if (comma_pos != std::string::npos && comma_pos > open) remove_start = comma_pos;
    size_t remove_end = segs.back().second;
    LM::Error::Edit ed;
    ed.file = file;
    ed.startLine = line;
    ed.startColumn = static_cast<int>(remove_start) + 1;
    ed.endLine = line;
    ed.endColumn = static_cast<int>(remove_end) + 1;
    ed.replacement = "";
    ed.safe = false;
    ed.confidence = 60;
    out.push_back(ed);
    return out;
}

bool TypeChecker::validate_argument_types(const std::vector<TypePtr>& expected,
                                         const std::vector<TypePtr>& actual,
                                         const std::string& func_name,
                                         int line) {
    // Check if we have enough arguments
    if (actual.size() > expected.size()) {
        std::string msg = "wrong number of arguments for `" + func_name + "`";
        msg += "\n\n= reason: expected at most " + std::to_string(expected.size()) + " arguments, but found " + std::to_string(actual.size()) + " arguments";
        msg += "\n= help: remove extra arguments from the call";
        std::vector<LM::Error::Edit> _extra_edits = make_remove_extra_args_edit(current_file_path, line, get_code_context(line), expected.size());
        add_error(msg, line, "", _extra_edits);
        return false;
    }

    // Get function signature to check optional parameters
    auto func_it = function_signatures.find(func_name);
    if (func_it == function_signatures.end()) {
        // Might be a constructor/enum variant, check strictly
        if (actual.size() != expected.size()) {
            std::string msg = "wrong number of arguments for `" + func_name + "`";
            msg += "\n\n= reason: expected exactly " + std::to_string(expected.size()) + " arguments, but found " + std::to_string(actual.size()) + " arguments";
            msg += "\n= help: check the function arguments and call signature";
            std::vector<LM::Error::Edit> _extra_edits = make_remove_extra_args_edit(current_file_path, line, get_code_context(line), expected.size());
            add_error(msg, line, "", _extra_edits);
            return false;
        }
        for (size_t i = 0; i < actual.size(); ++i) {
            if (!is_type_compatible(expected[i], actual[i])) {
                std::string msg = "type mismatch for argument " + std::to_string(i + 1) + " of function `" + func_name + "`";
                msg += "\n\n= reason: expected `" + expected[i]->toString() + "`, but found `" + actual[i]->toString() + "`";
                msg += "\n= help: check argument type compatibility";
                std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit_tc(current_file_path, line, get_code_context(line), i, TypeChecker::source_type_name(expected[i]));
                add_error(msg, line, "", _arg_edits);
                return false;
            }
        }
        return true;
    }
    
    const FunctionSignature& sig = func_it->second;
    auto func_decl = sig.declaration;
    
    if (!func_decl) {
        // Fallback to strict checking if we don't have declaration
        if (expected.size() != actual.size()) {
            std::string msg = "wrong number of arguments for `" + func_name + "`";
            msg += "\n\n= reason: expected " + std::to_string(expected.size()) + " arguments, but found " + std::to_string(actual.size()) + " arguments";
            msg += "\n= help: check the function arguments and call signature";
            std::vector<LM::Error::Edit> _extra_edits = make_remove_extra_args_edit(current_file_path, line, get_code_context(line), expected.size());
            add_error(msg, line, "", _extra_edits);
            return false;
        }
    } else {
        // Check argument count considering optional parameters
        size_t min_args = 0; // Count required parameters
        size_t max_args = expected.size(); // All parameters
        
        // Count required vs optional parameters
        for (size_t i = 0; i < sig.optional_params.size() && i < expected.size(); ++i) {
            if (!sig.optional_params[i]) {
                min_args++; // This is a required parameter
            }
        }
        
        if (actual.size() < min_args || actual.size() > max_args) {
            std::string exp_str = (min_args == max_args) ? std::to_string(min_args) : std::to_string(min_args) + "-" + std::to_string(max_args);
            std::string msg = "wrong number of arguments for `" + func_name + "`";
            msg += "\n\n= reason: expected " + exp_str + " arguments, but found " + std::to_string(actual.size()) + " arguments";
            if (actual.size() > max_args) {
                msg += "\n= help: remove extra arguments from the call";
            } else {
                msg += "\n= help: check the function arguments and call signature";
            }
            std::vector<LM::Error::Edit> _extra_edits = make_remove_extra_args_edit(current_file_path, line, get_code_context(line), max_args);
            add_error(msg, line, "", _extra_edits);
            return false;
        }
    }
    
    // Check type compatibility for provided arguments
    for (size_t i = 0; i < actual.size() && i < expected.size(); ++i) {
        if (!is_type_compatible(expected[i], actual[i])) {
            std::string msg = "type mismatch for argument " + std::to_string(i + 1) + " of function `" + func_name + "`";
            msg += "\n\n= reason: expected `" + expected[i]->toString() + "`, but found `" + actual[i]->toString() + "`";
            msg += "\n= help: check argument type compatibility";
            std::vector<LM::Error::Edit> _arg_edits = make_call_arg_type_edit_tc(current_file_path, line, get_code_context(line), i, TypeChecker::source_type_name(expected[i]));
            add_error(msg, line, "", _arg_edits);
            return false;
        }
    }
    
    return true;
}

bool TypeChecker::is_numeric_type(TypePtr type) {
    return type && (type->tag == TypeTag::Int || type->tag == TypeTag::Int8 || 
                   type->tag == TypeTag::Int16 || type->tag == TypeTag::Int32 || 
                   type->tag == TypeTag::Int64 || type->tag == TypeTag::Int128 ||
                   type->tag == TypeTag::UInt || type->tag == TypeTag::UInt8 || 
                   type->tag == TypeTag::UInt16 || type->tag == TypeTag::UInt32 || 
                   type->tag == TypeTag::UInt64 || type->tag == TypeTag::UInt128 ||
                   type->tag == TypeTag::Float32 || type->tag == TypeTag::Float64 ||
                   type->tag == TypeTag::Decimal2 || type->tag == TypeTag::Decimal4 || type->tag == TypeTag::Decimal6);
}

bool TypeChecker::is_integer_type(TypePtr type) {
    return type && (type->tag == TypeTag::Int || type->tag == TypeTag::Int8 || 
                   type->tag == TypeTag::Int16 || type->tag == TypeTag::Int32 || 
                   type->tag == TypeTag::Int64 || type->tag == TypeTag::Int128 ||
                   type->tag == TypeTag::UInt || type->tag == TypeTag::UInt8 || 
                   type->tag == TypeTag::UInt16 || type->tag == TypeTag::UInt32 || 
                   type->tag == TypeTag::UInt64 || type->tag == TypeTag::UInt128);
}

bool TypeChecker::is_float_type(TypePtr type) {
    return type && (type->tag == TypeTag::Float32 || type->tag == TypeTag::Float64);
}

bool TypeChecker::is_decimal_type(TypePtr type) {
    return type && (type->tag == TypeTag::Decimal2 || type->tag == TypeTag::Decimal4 || type->tag == TypeTag::Decimal6);
}

int TypeChecker::get_decimal_scale(TypePtr type) {
    if (!type) return 0;
    switch (type->tag) {
        case TypeTag::Decimal2: return 2;
        case TypeTag::Decimal4: return 4;
        case TypeTag::Decimal6: return 6;
        default: return 0;
    }
}

bool TypeChecker::is_boolean_type(TypePtr type) {
    if (!type) return false;
    
    // Direct boolean type
    if (type->tag == TypeTag::Bool) {
        return true;
    }
    
    // Union types (including optional types) can be used in boolean contexts
    if (type->tag == TypeTag::Union) {
        return true; // Optional types like str? can be used in if conditions
    }
    
    // ErrorUnion types (fallible types like str?) can be used in boolean contexts
    if (type->tag == TypeTag::ErrorUnion) {
        return true; // Fallible types like str? can be used in if conditions
    }
    
    return false;
}

bool TypeChecker::is_string_type(TypePtr type) {
    return type && type->tag == TypeTag::String;
}

bool TypeChecker::is_optional_type(TypePtr type) {
    if (!type || type->tag != TypeTag::ErrorUnion) {
        return false;
    }
    
    // Both optional types (str?) and fallible types (int?DivisionByZero) 
    // should be allowed in if conditions for null/error checking
    auto* errorUnionPtr = std::get_if<ErrorUnionType>(&type->extra);
    if (!errorUnionPtr) {
        throw std::runtime_error("Missing ErrorUnionType data in ErrorUnion type");
    }
    auto& errorUnion = *errorUnionPtr;
    
    // Optional types: empty error types and marked as generic (str?)
    bool isOptional = errorUnion.errorTypes.empty() && errorUnion.isGenericError;
    
    // Fallible types: have specific error types (int?DivisionByZero)
    bool isFallible = !errorUnion.errorTypes.empty();
    
    return isOptional || isFallible;
}

bool TypeChecker::is_error_union_type(TypePtr type) {
    return type && type->tag == TypeTag::ErrorUnion;
}

bool TypeChecker::is_union_type(TypePtr type) {
    return type && type->tag == TypeTag::Union;
}

bool TypeChecker::requires_error_handling(TypePtr type) {
    return is_error_union_type(type);
}

TypePtr TypeChecker::promote_numeric_types(TypePtr left, TypePtr right) {
    return get_common_type(left, right);
}

// =============================================================================
// ADVANCED ERROR HANDLING METHODS
// =============================================================================

void TypeChecker::validate_function_error_types(const std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>& stmt) {
    // Validate consistency between return type and declared error types
    if (stmt->returnType && *stmt->returnType) {
        auto returnType = resolve_type_annotation(*stmt->returnType);
        
        if (is_error_union_type(returnType)) {
            auto* errorUnionPtr = std::get_if<ErrorUnionType>(&returnType->extra);
            if (!errorUnionPtr) {
                throw std::runtime_error("Missing ErrorUnionType data in ErrorUnion type");
            }
            auto& errorUnion = *errorUnionPtr;
            
            // If function declares specific error types, they should match return type
            if (stmt->canFail && !stmt->declaredErrorTypes.empty()) {
                // Check that declared error types match return type error types
                if (!errorUnion.isGenericError) {
                    for (const auto& declaredError : stmt->declaredErrorTypes) {
                        if (std::find(errorUnion.errorTypes.begin(), errorUnion.errorTypes.end(), declaredError) == errorUnion.errorTypes.end()) {
                            add_error("Function '" + stmt->name + "' declares error type '" + declaredError + 
                                    "' but return type does not include this error type", stmt->line);
                        }
                    }
                    
                    for (const auto& returnError : errorUnion.errorTypes) {
                        if (std::find(stmt->declaredErrorTypes.begin(), stmt->declaredErrorTypes.end(), returnError) == stmt->declaredErrorTypes.end()) {
                            add_error("Function '" + stmt->name + "' return type includes error type '" + returnError + 
                                    "' but it is not declared in function signature", stmt->line);
                        }
                    }
                }
            }
        } else if (stmt->canFail) {
            // Function declares it can fail but return type is not an error union
            add_error("Function '" + stmt->name + "' declares 'throws' but return type is not an error union type", stmt->line);
        }
    } else if (stmt->canFail) {
        // Function declares it can fail but has no return type annotation
        add_error("Function '" + stmt->name + "' declares 'throws' but has no return type annotation. " +
                "Use 'Type?' for generic errors or 'Type?ErrorType1,ErrorType2' for specific error types", stmt->line);
    }
}

void TypeChecker::validate_function_body_error_types(const std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>& stmt) {
    if (!stmt->canFail) {
        return; // No error type validation needed for non-fallible functions
    }
    
    // Infer error types that function body can actually produce
    std::vector<std::string> inferredErrorTypes = infer_function_error_types(stmt->body);
    
    // If function declares specific error types, validate they can be produced
    if (!stmt->declaredErrorTypes.empty()) {
        for (const auto& declaredError : stmt->declaredErrorTypes) {
            bool can_produce = false;
            TypePtr resolved = type_system.getType(declaredError);
            if (!resolved || resolved->tag == TypeTag::Nil) {
                try {
                    resolved = type_system.getTypeAlias(declaredError);
                } catch (...) {
                    resolved = nullptr;
                }
            }
            if (resolved && resolved->tag == TypeTag::Union) {
                if (const auto* unionPtr = std::get_if<UnionType>(&resolved->extra)) {
                    for (const auto& variantName : unionPtr->variantNames) {
                        std::string cleanName = variantName;
                        if (cleanName.rfind("Frame<", 0) == 0 && cleanName.back() == '>') {
                            cleanName = cleanName.substr(6, cleanName.size() - 7);
                        }
                        // Variant names carry module-qualified frame identities;
                        // error-type matching uses the source-level spelling.
                        size_t vdot = cleanName.find_last_of('.');
                        if (vdot != std::string::npos) cleanName = cleanName.substr(vdot + 1);
                        if (can_function_produce_error_type(stmt->body, cleanName)) {
                            can_produce = true;
                            break;
                        }
                    }
                }
            } else {
                can_produce = can_function_produce_error_type(stmt->body, declaredError);
            }

            if (!can_produce) {
                add_error("Function '" + stmt->name + "' declares error type '" + declaredError + 
                        "' but function body cannot produce this error type", stmt->line);
            }
        }
        
        // Check for undeclared error types that body might produce
        for (const auto& inferredError : inferredErrorTypes) {
            bool declared = false;
            for (const auto& declaredError : stmt->declaredErrorTypes) {
                if (declaredError == inferredError) {
                    declared = true;
                    break;
                }
                TypePtr resolved = type_system.getType(declaredError);
                if (!resolved || resolved->tag == TypeTag::Nil) {
                    try {
                        resolved = type_system.getTypeAlias(declaredError);
                    } catch (...) {
                        resolved = nullptr;
                    }
                }
                if (resolved && resolved->tag == TypeTag::Union) {
                    if (const auto* unionPtr = std::get_if<UnionType>(&resolved->extra)) {
                        bool found_in_union = false;
                        for (const auto& variantName : unionPtr->variantNames) {
                            std::string cleanName = variantName;
                            if (cleanName.rfind("Frame<", 0) == 0 && cleanName.back() == '>') {
                                cleanName = cleanName.substr(6, cleanName.size() - 7);
                            }
                            size_t vdot = cleanName.find_last_of('.');
                            if (vdot != std::string::npos) cleanName = cleanName.substr(vdot + 1);
                            if (cleanName == inferredError) {
                                found_in_union = true;
                                break;
                            }
                        }
                        if (found_in_union) {
                            declared = true;
                            break;
                        }
                    }
                }
            }
            if (!declared) {
                add_error("Function '" + stmt->name + "' body can produce error type '" + inferredError + 
                        "' but it is not declared in function signature", stmt->line);
            }
        }
    }
}

std::vector<std::string> TypeChecker::infer_function_error_types(const std::shared_ptr<LM::Frontend::AST::Statement>& body) {
    std::vector<std::string> errorTypes;
    
    if (auto blockStmt = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(body)) {
        for (const auto& stmt : blockStmt->statements) {
            auto stmtErrors = infer_function_error_types(stmt);
            errorTypes.insert(errorTypes.end(), stmtErrors.begin(), stmtErrors.end());
        }
    } else if (auto returnStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ReturnStatement>(body)) {
        if (returnStmt->value) {
            auto returnErrors = infer_expression_error_types(returnStmt->value);
            errorTypes.insert(errorTypes.end(), returnErrors.begin(), returnErrors.end());
        }
    } else if (auto ifStmt = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(body)) {
        auto thenErrors = infer_function_error_types(ifStmt->thenBranch);
        errorTypes.insert(errorTypes.end(), thenErrors.begin(), thenErrors.end());
        
        if (ifStmt->elseBranch) {
            auto elseErrors = infer_function_error_types(ifStmt->elseBranch);
            errorTypes.insert(errorTypes.end(), elseErrors.begin(), elseErrors.end());
        }
    } else if (auto exprStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ExprStatement>(body)) {
        // Check for fallible expressions that might propagate errors
        auto exprErrors = infer_expression_error_types(exprStmt->expression);
        errorTypes.insert(errorTypes.end(), exprErrors.begin(), exprErrors.end());
    } else if (auto matchStmt = std::dynamic_pointer_cast<LM::Frontend::AST::MatchStatement>(body)) {
        for (const auto& matchCase : matchStmt->cases) {
            auto caseErrors = infer_function_error_types(matchCase.body);
            errorTypes.insert(errorTypes.end(), caseErrors.begin(), caseErrors.end());
        }
    } else if (auto forStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(body)) {
        auto forErrors = infer_function_error_types(forStmt->body);
        errorTypes.insert(errorTypes.end(), forErrors.begin(), forErrors.end());
    } else if (auto whileStmt = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(body)) {
        auto whileErrors = infer_function_error_types(whileStmt->body);
        errorTypes.insert(errorTypes.end(), whileErrors.begin(), whileErrors.end());
    } else if (auto iterStmt = std::dynamic_pointer_cast<LM::Frontend::AST::IterStatement>(body)) {
        auto iterErrors = infer_function_error_types(iterStmt->body);
        errorTypes.insert(errorTypes.end(), iterErrors.begin(), iterErrors.end());
    }
    
    // Remove duplicates
    std::sort(errorTypes.begin(), errorTypes.end());
    errorTypes.erase(std::unique(errorTypes.begin(), errorTypes.end()), errorTypes.end());
    
    return errorTypes;
}

static std::string error_type_name_from_frame_type(const TypePtr& type) {
    if (!type || type->tag != TypeTag::Frame) return "";
    if (const auto* frameType = std::get_if<FrameType>(&type->extra)) {
        std::string name = frameType->name;
        size_t dot = name.find_last_of('.');
        if (dot != std::string::npos) name = name.substr(dot + 1);
        return name;
    }
    return "";
}

std::vector<std::string> TypeChecker::infer_expression_error_types(const std::shared_ptr<LM::Frontend::AST::Expression>& expr) {
    std::vector<std::string> errorTypes;
    
    if (auto errorConstruct = std::dynamic_pointer_cast<LM::Frontend::AST::ErrorConstructExpr>(expr)) {
        // Direct error construction: `err(Type(...))` stores the constructor
        // call in payload, so recover the error frame name from it.
        if (!errorConstruct->errorType.empty()) {
            errorTypes.push_back(errorConstruct->errorType);
        } else if (errorConstruct->payload) {
            const auto& payload = errorConstruct->payload;
            bool resolved_constructor = false;
            // A frame constructor call names the error frame directly.
            if (auto callExpr = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(payload)) {
                if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(callExpr->callee)) {
                    errorTypes.push_back(varExpr->name);
                    resolved_constructor = true;
                } else if (auto memberExpr = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(callExpr->callee)) {
                    errorTypes.push_back(memberExpr->name);
                    resolved_constructor = true;
                }
            }
            if (!resolved_constructor) {
                // Variable/member payload like `err(e)`: use the payload's
                // static type, not the variable name.
                TypePtr payload_type = payload->inferred_type;
                if (!payload_type) {
                    if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(payload)) {
                        payload_type = lookup_variable(varExpr->name);
                    }
                }
                if (payload_type && payload_type->tag == TypeTag::ErrorUnion) {
                    if (const auto* eu = std::get_if<ErrorUnionType>(&payload_type->extra)) {
                        for (const auto& errorName : eu->errorTypes) {
                            if (!errorName.empty()) errorTypes.push_back(errorName);
                        }
                    }
                } else if (payload_type) {
                    std::string errorName = error_type_name_from_frame_type(payload_type);
                    if (!errorName.empty()) errorTypes.push_back(errorName);
                }
            }
        }
        
    } else if (auto fallibleExpr = std::dynamic_pointer_cast<LM::Frontend::AST::FallibleExpr>(expr)) {
        // Fallible expression with ? operator - propagates errors from inner expression
        auto innerErrors = infer_expression_error_types(fallibleExpr->expression);
        errorTypes.insert(errorTypes.end(), innerErrors.begin(), innerErrors.end());
        
    } else if (auto callExpr = std::dynamic_pointer_cast<LM::Frontend::AST::CallExpr>(expr)) {
        // Function call - check if called function can produce errors
        if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(callExpr->callee)) {
            auto it = function_signatures.find(varExpr->name);
            if (it != function_signatures.end() && it->second.can_fail) {
                errorTypes.insert(errorTypes.end(), it->second.error_types.begin(), it->second.error_types.end());
            }
        }
        
    } else if (auto binaryExpr = std::dynamic_pointer_cast<LM::Frontend::AST::BinaryExpr>(expr)) {
        // Binary expressions might produce built-in errors (e.g., division by zero)
        if (binaryExpr->op == TokenType::SLASH) {
            errorTypes.push_back("DivisionByZero");
        }
        
        // Also check operands for error propagation
        auto leftErrors = infer_expression_error_types(binaryExpr->left);
        auto rightErrors = infer_expression_error_types(binaryExpr->right);
        errorTypes.insert(errorTypes.end(), leftErrors.begin(), leftErrors.end());
        errorTypes.insert(errorTypes.end(), rightErrors.begin(), rightErrors.end());
        
    } else if (auto indexExpr = std::dynamic_pointer_cast<LM::Frontend::AST::IndexExpr>(expr)) {
        // Array/dict indexing can produce IndexOutOfBounds errors
        errorTypes.push_back("IndexOutOfBounds");
        
        // Also check object and index expressions
        auto objectErrors = infer_expression_error_types(indexExpr->object);
        auto indexErrors = infer_expression_error_types(indexExpr->index);
        errorTypes.insert(errorTypes.end(), objectErrors.begin(), objectErrors.end());
        errorTypes.insert(errorTypes.end(), indexErrors.begin(), indexErrors.end());
    }
    
    // Remove duplicates
    std::sort(errorTypes.begin(), errorTypes.end());
    errorTypes.erase(std::unique(errorTypes.begin(), errorTypes.end()), errorTypes.end());
    
    return errorTypes;
}

bool TypeChecker::can_function_produce_error_type(const std::shared_ptr<LM::Frontend::AST::Statement>& body, 
                                             const std::string& errorType) {
    // Check if function body can produce specified error type
    
    if (auto blockStmt = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(body)) {
        for (const auto& stmt : blockStmt->statements) {
            if (can_function_produce_error_type(stmt, errorType)) {
                return true;
            }
        }
    } else if (auto returnStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ReturnStatement>(body)) {
        if (returnStmt->value) {
            // Check if return expression can produce error type
            auto returnErrors = infer_expression_error_types(returnStmt->value);
            return std::find(returnErrors.begin(), returnErrors.end(), errorType) != returnErrors.end();
        }
    } else if (auto ifStmt = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(body)) {
        return can_function_produce_error_type(ifStmt->thenBranch, errorType) ||
               (ifStmt->elseBranch && can_function_produce_error_type(ifStmt->elseBranch, errorType));
    } else if (auto exprStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ExprStatement>(body)) {
        // Check for fallible expressions that might propagate errors
        auto exprErrors = infer_expression_error_types(exprStmt->expression);
        return std::find(exprErrors.begin(), exprErrors.end(), errorType) != exprErrors.end();
    } else if (auto matchStmt = std::dynamic_pointer_cast<LM::Frontend::AST::MatchStatement>(body)) {
        for (const auto& matchCase : matchStmt->cases) {
            if (can_function_produce_error_type(matchCase.body, errorType)) {
                return true;
            }
        }
    } else if (auto forStmt = std::dynamic_pointer_cast<LM::Frontend::AST::ForStatement>(body)) {
        return can_function_produce_error_type(forStmt->body, errorType);
    } else if (auto whileStmt = std::dynamic_pointer_cast<LM::Frontend::AST::WhileStatement>(body)) {
        return can_function_produce_error_type(whileStmt->body, errorType);
    } else if (auto iterStmt = std::dynamic_pointer_cast<LM::Frontend::AST::IterStatement>(body)) {
        return can_function_produce_error_type(iterStmt->body, errorType);
    }
    
    return false;
}

bool TypeChecker::can_propagate_error(const std::vector<std::string>& source_errors, 
                                  const std::vector<std::string>& target_errors) {
    // If target allows generic errors, any source is compatible
    if (target_errors.empty()) {
        return true;
    }
    
    // Check that all source errors are in target errors
    for (const auto& sourceError : source_errors) {
        bool found = std::find(target_errors.begin(), target_errors.end(), sourceError) != target_errors.end();
        if (!found) {
            return false;
        }
    }
    
    return true;
}

bool TypeChecker::is_error_union_compatible(TypePtr from, TypePtr to) {
    if (!is_error_union_type(from) || !is_error_union_type(to)) {
        return false;
    }
    
    auto* fromErrorUnionPtr = std::get_if<ErrorUnionType>(&from->extra);
    auto* toErrorUnionPtr = std::get_if<ErrorUnionType>(&to->extra);
    if (!fromErrorUnionPtr || !toErrorUnionPtr) {
        return false;
    }
    auto& fromErrorUnion = *fromErrorUnionPtr;
    auto& toErrorUnion = *toErrorUnionPtr;
    
    // Success types must be compatible
    if (!is_type_compatible(fromErrorUnion.successType, toErrorUnion.successType)) {
        return false;
    }
    
    // Check error type compatibility
    return can_propagate_error(fromErrorUnion.errorTypes, toErrorUnion.errorTypes);
}

std::string TypeChecker::join_error_types(const std::vector<std::string>& errorTypes) {
    if (errorTypes.empty()) {
        return "any error";
    }
    
    std::string result;
    for (size_t i = 0; i < errorTypes.size(); ++i) {
        if (i > 0) result += ", ";
        result += errorTypes[i];
    }
    return result;
}

// =============================================================================
// PATTERN MATCHING METHODS
// =============================================================================

bool TypeChecker::is_exhaustive_error_match(const std::vector<std::shared_ptr<LM::Frontend::AST::MatchCase>>& cases, TypePtr type) {
    if (!is_error_union_type(type)) {
        return true; // Non-error types don't need exhaustive error matching
    }
    
    auto* errorUnionPtr = std::get_if<ErrorUnionType>(&type->extra);
    if (!errorUnionPtr) {
        return false;
    }
    auto& errorUnion = *errorUnionPtr;
    
    bool hasSuccessCase = false;
    bool hasGenericErrorCase = false;
    std::unordered_set<std::string> coveredErrors;
    
    for (const auto& matchCase : cases) {
        // Enhanced pattern analysis for error matching
        if (auto valPattern = std::dynamic_pointer_cast<LM::Frontend::AST::ValPatternExpr>(matchCase->pattern)) {
            hasSuccessCase = true;
        } else if (auto errPattern = std::dynamic_pointer_cast<LM::Frontend::AST::ErrPatternExpr>(matchCase->pattern)) {
            if (errPattern->errorType.has_value()) {
                // Specific error type in err pattern
                coveredErrors.insert(errPattern->errorType.value());
            } else {
                // Generic error pattern
                hasGenericErrorCase = true;
            }
        } else if (auto bindingPattern = std::dynamic_pointer_cast<LM::Frontend::AST::BindingPatternExpr>(matchCase->pattern)) {
            if (bindingPattern->typeName == "val") {
                hasSuccessCase = true;
            } else if (bindingPattern->typeName == "err") {
                hasGenericErrorCase = true;
            } else {
                // Specific error type pattern
                coveredErrors.insert(bindingPattern->typeName);
            }
        } else {
            // Wildcard or other patterns - assume they cover everything
            hasSuccessCase = true;
            hasGenericErrorCase = true;
        }
    }
    
    // For generic error unions, we need at least success and error cases
    if (errorUnion.isGenericError) {
        return hasSuccessCase && hasGenericErrorCase;
    }
    
    // For specific error unions, all error types must be covered plus success case
    bool allErrorsCovered = hasGenericErrorCase || 
                           (coveredErrors.size() >= errorUnion.errorTypes.size() &&
                            std::all_of(errorUnion.errorTypes.begin(), errorUnion.errorTypes.end(),
                                       [&coveredErrors](const std::string& errorType) {
                                           return coveredErrors.find(errorType) != coveredErrors.end();
                                       }));
    
    return hasSuccessCase && allErrorsCovered;
}

bool TypeChecker::is_exhaustive_union_match(TypePtr union_type, const std::vector<std::shared_ptr<LM::Frontend::AST::MatchCase>>& cases) {
    if (!is_union_type(union_type)) {
        return true; // Non-union types don't need union exhaustiveness checking
    }
    
    const auto* unionTypeInfo = std::get_if<UnionType>(&union_type->extra);
    if (!unionTypeInfo) {
        return true;
    }
    
    std::set<std::string> coveredVariantNames;
    bool hasWildcard = false;
    
    for (const auto& matchCase : cases) {
        if (auto bindingPattern = std::dynamic_pointer_cast<LM::Frontend::AST::BindingPatternExpr>(matchCase->pattern)) {
            coveredVariantNames.insert(bindingPattern->typeName);
        } else if (auto literalExpr = std::dynamic_pointer_cast<LM::Frontend::AST::LiteralExpr>(matchCase->pattern)) {
            if (std::holds_alternative<std::string>(literalExpr->value)) {
                coveredVariantNames.insert(std::get<std::string>(literalExpr->value));
            } else if (std::holds_alternative<std::nullptr_t>(literalExpr->value)) {
                hasWildcard = true;
            }
        } else if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(matchCase->pattern)) {
            if (varExpr->name == "_") {
                hasWildcard = true;
            } else {
                coveredVariantNames.insert(varExpr->name);
            }
        }
    }
    
    if (hasWildcard) return true;
    
    // Check if all variant names are covered
    for (const auto& name : unionTypeInfo->variantNames) {
        if (coveredVariantNames.find(name) == coveredVariantNames.end()) {
            return false;
        }
    }
    
    return true;
}

bool TypeChecker::is_exhaustive_option_match(const std::vector<std::shared_ptr<LM::Frontend::AST::MatchCase>>& cases) {
    bool hasSomeCase = false;
    bool hasNoneCase = false;
    bool hasWildcard = false;
    
    for (const auto& matchCase : cases) {
        if (auto bindingPattern = std::dynamic_pointer_cast<LM::Frontend::AST::BindingPatternExpr>(matchCase->pattern)) {
            if (bindingPattern->typeName == "Some" || bindingPattern->typeName == "some") {
                hasSomeCase = true;
            } else if (bindingPattern->typeName == "None" || bindingPattern->typeName == "none") {
                hasNoneCase = true;
            } else if (bindingPattern->typeName == "_" || bindingPattern->typeName == "any") {
                hasWildcard = true;
            }
        } else if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(matchCase->pattern)) {
            if (varExpr->name == "_" || varExpr->name == "any") {
                hasWildcard = true;
            }
        }
    }
    
    // If we have a wildcard, it's exhaustive
    if (hasWildcard) {
        return true;
    }
    
    // Otherwise, need both Some and None cases
    return hasSomeCase && hasNoneCase;
}

std::string TypeChecker::get_missing_union_variants(TypePtr union_type, const std::vector<std::shared_ptr<LM::Frontend::AST::MatchCase>>& cases) {
    if (!is_union_type(union_type)) {
        return "";
    }
    
    const auto* unionTypeInfo = std::get_if<UnionType>(&union_type->extra);
    if (!unionTypeInfo) {
        return "";
    }
    
    std::set<std::string> coveredVariantNames;
    bool hasWildcard = false;
    
    for (const auto& matchCase : cases) {
        if (auto bindingPattern = std::dynamic_pointer_cast<LM::Frontend::AST::BindingPatternExpr>(matchCase->pattern)) {
            coveredVariantNames.insert(bindingPattern->typeName);
        } else if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(matchCase->pattern)) {
            if (varExpr->name == "_") {
                hasWildcard = true;
            } else {
                coveredVariantNames.insert(varExpr->name);
            }
        }
    }
    
    if (hasWildcard) return "";
    
    std::vector<std::string> missing;
    for (const auto& name : unionTypeInfo->variantNames) {
        if (coveredVariantNames.find(name) == coveredVariantNames.end()) {
            missing.push_back(name);
        }
    }
    
    if (missing.empty()) return "";
    
    std::string result = "Missing patterns for: ";
    for (size_t i = 0; i < missing.size(); ++i) {
        if (i > 0) result += ", ";
        result += missing[i];
    }
    return result;
}

} // namespace Frontend
} // namespace LM


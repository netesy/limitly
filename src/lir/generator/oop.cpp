#include "../generator.hh"
#include "../functions.hh"
#include "../../frontend/module_manager.hh"
#include "../function_registry.hh"
#include "../builtin_functions.hh"
#include "../../frontend/ast.hh"
#include "../../frontend/scanner.hh"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <limits>

using namespace LM::LIR;

namespace LM {
namespace LIR {

void Generator::lower_trait_declaration(LM::Frontend::AST::TraitDeclaration& trait_decl) {
    for (const auto& method : trait_decl.methods) {
        lower_trait_method(trait_decl.name, *method);
    }
}


void Generator::lower_trait_method(const std::string& trait_name, LM::Frontend::AST::FunctionDeclaration& method) {
    std::string full_method_name = trait_name + "." + method.name;
    
    // If method has no body, it's abstract, nothing to lower
    if (!method.body || method.body->statements.empty()) {
        return;
    }

    auto& func_manager = LIRFunctionManager::getInstance();
    
    // Create function with parameters (including 'this' as first parameter)
    size_t total_params = method.params.size() + 1; // +1 for 'this'
    checked_references_.clear();
    m_is_terminated = false;
    current_function_ = std::make_unique<LIR_Function>(full_method_name, total_params);
    current_function_->return_language_type = method.returnType.has_value() ? convert_ast_type_to_lir_type(method.returnType.value()) : nullptr;
    next_register_ = total_params;
    next_label_ = 0;
    scope_stack_.clear();
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    loop_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    enter_scope();
    
    cfg_context_.building_cfg = false;
    cfg_context_.current_block = nullptr;
    
    // Register 'this' and 'self' parameter as first parameter (register 0).
    // Type it as the trait itself so `self.otherMethod()` inside a default
    // body resolves to a TraitCallMethod on the concrete receiver.
    this_register_ = 0;
    bind_variable("this", 0);
    bind_variable("self", 0);
    TraitType self_trait;
    self_trait.name = trait_name;
    auto self_type = std::make_shared<::Type>(::TypeTag::Trait, self_trait);
    set_register_language_type(0, self_type);
    set_register_abi_type(0, Type::Ptr);
    
    // Register method parameters
    for (size_t i = 0; i < method.params.size(); ++i) {
        size_t reg_index = i + 1; // +1 for 'this'
        bind_variable(method.params[i].first, static_cast<Reg>(reg_index));
        TypePtr p_type = method.params[i].second ? convert_ast_type_to_lir_type(method.params[i].second) : nullptr;
        set_register_language_type(static_cast<Reg>(reg_index), p_type);
        set_register_abi_type(static_cast<Reg>(reg_index), language_type_to_abi_type(p_type));
        set_register_type(static_cast<Reg>(reg_index), p_type);
    }
    
    // Emit method body
    if (method.body) {
        emit_stmt(*method.body);
    }
    
    // Add implicit return
    if (!m_is_terminated) {
        if (!current_function_->instructions.empty() && !current_function_->instructions.back().isReturn()) {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, 0, 0));
        } else if (current_function_->instructions.empty()) {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, 0, 0));
        }
    }

    exit_scope();
    this_register_ = UINT32_MAX;
    
    resolve_linear_labels(current_function_.get());
    auto result = std::move(current_function_);
    current_function_ = nullptr;
    
    std::vector<LIRParameter> params;
    LIRParameter this_param;
    this_param.name = "this";
    this_param.type = Type::Ptr;
    params.push_back(this_param);
    
    for (const auto& param : method.params) {
        LIRParameter lir_param;
        lir_param.name = param.first;
        TypePtr p_type = param.second ? convert_ast_type_to_lir_type(param.second) : nullptr;
        lir_param.type = language_type_to_abi_type(p_type);
        params.push_back(lir_param);
    }
    
    Type return_abi_type = Type::I64;
    if (method.returnType.has_value()) {
        auto lang_type = convert_ast_type_to_lir_type(method.returnType.value());
        return_abi_type = language_type_to_abi_type(lang_type);
    }
    
    auto lir_func = std::make_shared<LIRFunction>(full_method_name, params, return_abi_type, nullptr);
    lir_func->memory_effects_ = result->memory_effects;
    lir_func->inferred_effects_ = result->inferred_effects;
    lir_func->ownership_parameters_ = result->ownership_parameters;
    lir_func->ownership_captures_ = result->ownership_captures;
    lir_func->ownership_provenance_ = result->ownership_provenance;
    lir_func->register_count_ = result->register_count;
    lir_func->return_language_type = result->return_language_type;
    lir_func->setInstructions(result->instructions);
    lir_func->setRegisterLanguageTypes(result->register_language_types);
    lir_func->setRegisterTypes(result->register_types);
    func_manager.registerFunction(lir_func);
}


void Generator::lower_frame_methods(LM::Frontend::AST::FrameDeclaration& frame_decl) {
    // Lower all frame methods into separate LIR functions
    
    // Lower regular methods
    for (const auto& method : frame_decl.methods) {
        lower_frame_method(frame_decl.name, *method);
    }
    
    // Lower init method if present
    if (frame_decl.init) {
        lower_frame_init_method(frame_decl.name, *frame_decl.init);
    }
    
    // Lower deinit method if present
    if (frame_decl.deinit) {
        lower_frame_deinit_method(frame_decl.name, *frame_decl.deinit);
    }
}


void Generator::lower_frame_method(const std::string& frame_name, LM::Frontend::AST::FrameMethod& method) {
    // Create a function with the frame method name (frame_name.method_name)
    std::string full_method_name = frame_name + "." + method.name;
    LM::Frontend::ModuleManager::getInstance().record_frame_method(full_method_name);
    
    auto& func_manager = LIRFunctionManager::getInstance();
    
    // Register function signature early for recursive calls
    if (!func_manager.hasFunction(full_method_name)) {
        std::vector<LIRParameter> empty_params;
        auto func = func_manager.createFunction(full_method_name, empty_params, Type::I64, nullptr);
    }
    
    // Create function with parameters (including 'this' as first parameter)
    size_t total_params = method.parameters.size() + method.optionalParams.size() + 1; // +1 for 'this'
    checked_references_.clear();
    m_is_terminated = false;
    current_function_ = std::make_unique<LIR_Function>(full_method_name, total_params);
    current_function_->return_language_type = method.returnType ? convert_ast_type_to_lir_type(method.returnType) : nullptr;
    next_register_ = total_params;
    next_label_ = 0;
    scope_stack_.clear();
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    loop_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    enter_scope();
    
    // Use CFG mode for proper JIT compatibility (disabled for now)
    cfg_context_.building_cfg = false;  // DISABLED: CFG linearization has bugs with elif
    cfg_context_.current_block = nullptr;
    
    // Register 'this' parameter as first parameter (register 0)
    this_register_ = 0;  // Set this_register_ for 'this' context
    bind_variable("this", 0);
    auto frame_type = std::make_shared<::Type>(::TypeTag::Frame);
    FrameType ft;
    ft.name = frame_name;
    frame_type->extra = ft;
    set_register_language_type(0, frame_type);
    set_register_abi_type(0, Type::Ptr);
    
    // Register method parameters
    for (size_t i = 0; i < method.parameters.size(); ++i) {
        size_t reg_index = i + 1; // +1 for 'this'
        bind_variable(method.parameters[i].first, static_cast<Reg>(reg_index));
        TypePtr p_type = method.parameters[i].second ? convert_ast_type_to_lir_type(method.parameters[i].second) : nullptr;
        set_register_language_type(static_cast<Reg>(reg_index), p_type);
        set_register_abi_type(static_cast<Reg>(reg_index), language_type_to_abi_type(p_type));
        set_register_type(static_cast<Reg>(reg_index), p_type);
    }
    bind_variable("self", 0);
    
    // Register optional parameters
    for (size_t i = 0; i < method.optionalParams.size(); ++i) {
        size_t reg_index = method.parameters.size() + i + 1; // +1 for 'this'
        bind_variable(method.optionalParams[i].first, static_cast<Reg>(reg_index));
        TypePtr p_type = method.optionalParams[i].second.first ? convert_ast_type_to_lir_type(method.optionalParams[i].second.first) : nullptr;
        set_register_language_type(static_cast<Reg>(reg_index), p_type);
        set_register_abi_type(static_cast<Reg>(reg_index), language_type_to_abi_type(p_type));
        set_register_type(static_cast<Reg>(reg_index), p_type);
    }
    
    // Emit method body
    if (method.body) {
        emit_stmt(*method.body);
    }
    
    // Add implicit return if none exists
    if (!m_is_terminated && !cfg_context_.building_cfg) {
        // Linear mode - add implicit return if function doesn't end with return
        if (current_function_->instructions.empty() || 
            !current_function_->instructions.back().isReturn()) {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, 0, 0));
        }
    }
    
    // Finish CFG building (only if CFG was used)
    if (cfg_context_.building_cfg) {
        if (!validate_cfg()) {
            report_error("CFG validation failed for frame method: " + full_method_name);
        }
        finish_cfg_build();
    }

    exit_scope();
    this_register_ = UINT32_MAX;  // Clear this_register_
    
    resolve_linear_labels(current_function_.get());
    if (ownership_facts_) {
        const auto id = method.memory_info.semantic_id;
        current_function_->inferred_effects = ownership_facts_->functions[id];
        current_function_->ownership_parameters = ownership_facts_->parameters[id];
        for (auto capture : current_function_->inferred_effects.captures_read) current_function_->ownership_captures.push_back(capture);
        for (auto capture : current_function_->inferred_effects.captures_mutated)
            if (std::find(current_function_->ownership_captures.begin(), current_function_->ownership_captures.end(), capture) == current_function_->ownership_captures.end()) current_function_->ownership_captures.push_back(capture);
    }
    // Convert LIR_Function to LIRFunction and update the registration
    auto result = std::move(current_function_);
    current_function_ = nullptr;
    
    // Create proper LIRFunction from our LIR_Function
    std::vector<LIRParameter> params;
    
    // Add 'this' parameter
    LIRParameter this_param;
    this_param.name = "this";
    this_param.type = Type::Ptr;
    params.push_back(this_param);
    
    // Add method parameters
    for (const auto& param : method.parameters) {
        LIRParameter lir_param;
        lir_param.name = param.first;
        TypePtr p_type = param.second ? convert_ast_type_to_lir_type(param.second) : nullptr;
        lir_param.type = language_type_to_abi_type(p_type);
        params.push_back(lir_param);
    }
    for (const auto& optional_param : method.optionalParams) {
        LIRParameter lir_param;
        lir_param.name = optional_param.first;
        TypePtr p_type = optional_param.second.first ? convert_ast_type_to_lir_type(optional_param.second.first) : nullptr;
        lir_param.type = language_type_to_abi_type(p_type);
        params.push_back(lir_param);
    }
    
    Type return_abi_type = Type::I64;
    if (method.returnType) {
        auto lang_type = convert_ast_type_to_lir_type(method.returnType);
        return_abi_type = language_type_to_abi_type(lang_type);
    }
    
    auto lir_func = std::make_shared<LIRFunction>(full_method_name, params, return_abi_type, nullptr);
    lir_func->memory_effects_ = result->memory_effects;
    lir_func->inferred_effects_ = result->inferred_effects;
    lir_func->ownership_parameters_ = result->ownership_parameters;
    lir_func->ownership_captures_ = result->ownership_captures;
    lir_func->ownership_provenance_ = result->ownership_provenance;
    lir_func->register_count_ = result->register_count;
    lir_func->return_language_type = result->return_language_type;
    lir_func->setInstructions(result->instructions);
    lir_func->setRegisterLanguageTypes(result->register_language_types);
    lir_func->setRegisterTypes(result->register_types);
    func_manager.registerFunction(lir_func);

    // Update function table
    auto& func_info = function_table_[full_method_name];
    func_info.lir_function = nullptr; // Not needed since FunctionRegistry manages it
}


void Generator::lower_frame_init_method(const std::string& frame_name, LM::Frontend::AST::FrameMethod& init_method) {
    // Create a function with the frame init method name (frame_name.init)
    std::string full_method_name = frame_name + ".init";
    LM::Frontend::ModuleManager::getInstance().record_frame_method(full_method_name);
    
    auto& func_manager = LIRFunctionManager::getInstance();
    
    // Register function signature early for recursive calls
    if (!func_manager.hasFunction(full_method_name)) {
        std::vector<LIRParameter> empty_params;
        auto func = func_manager.createFunction(full_method_name, empty_params, Type::I64, nullptr);
    }
    
    // Create function with parameters (including 'this' as first parameter)
    size_t total_params = init_method.parameters.size() + init_method.optionalParams.size() + 1; // +1 for 'this'
    checked_references_.clear();
    m_is_terminated = false;
    current_function_ = std::make_unique<LIR_Function>(full_method_name, total_params);
    next_register_ = total_params;
    next_label_ = 0;
    scope_stack_.clear();
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    loop_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    enter_scope();
    
    // Use CFG mode for proper JIT compatibility (disabled for now)
    cfg_context_.building_cfg = false;  // DISABLED: CFG linearization has bugs with elif
    cfg_context_.current_block = nullptr;
    
    // Register 'this' parameter as first parameter (register 0)
    this_register_ = 0;  // Set this_register_ for 'this' context
    bind_variable("this", 0);
    auto frame_type = std::make_shared<::Type>(::TypeTag::Frame);
    FrameType ft;
    ft.name = frame_name;
    frame_type->extra = ft;
    set_register_language_type(0, frame_type);
    set_register_abi_type(0, Type::Ptr);
    
    // Register init parameters
    for (size_t i = 0; i < init_method.parameters.size(); ++i) {
        size_t reg_index = i + 1; // +1 for 'this'
        bind_variable(init_method.parameters[i].first, static_cast<Reg>(reg_index));
        TypePtr p_type = init_method.parameters[i].second ? convert_ast_type_to_lir_type(init_method.parameters[i].second) : nullptr;
        set_register_language_type(static_cast<Reg>(reg_index), p_type);
        set_register_abi_type(static_cast<Reg>(reg_index), language_type_to_abi_type(p_type));
        set_register_type(static_cast<Reg>(reg_index), p_type);
    }
    bind_variable("self", 0);
    
    // Register optional init parameters
    for (size_t i = 0; i < init_method.optionalParams.size(); ++i) {
        size_t reg_index = init_method.parameters.size() + i + 1; // +1 for 'this'
        bind_variable(init_method.optionalParams[i].first, static_cast<Reg>(reg_index));
        TypePtr p_type = init_method.optionalParams[i].second.first ? convert_ast_type_to_lir_type(init_method.optionalParams[i].second.first) : nullptr;
        set_register_language_type(static_cast<Reg>(reg_index), p_type);
        set_register_abi_type(static_cast<Reg>(reg_index), language_type_to_abi_type(p_type));
        set_register_type(static_cast<Reg>(reg_index), p_type);
    }
    
    // Emit init method body
    if (init_method.body) {
        emit_stmt(*init_method.body);
    }
    
    // Add implicit return if none exists
    if (!m_is_terminated && !cfg_context_.building_cfg) {
        // Linear mode - add implicit return if function doesn't end with return
        if (current_function_->instructions.empty() || 
            !current_function_->instructions.back().isReturn()) {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, 0, 0));
        }
    }
    
    // Finish CFG building (only if CFG was used)
    if (cfg_context_.building_cfg) {
        if (!validate_cfg()) {
            report_error("CFG validation failed for frame init method: " + full_method_name);
        }
        finish_cfg_build();
    }

    exit_scope();
    this_register_ = UINT32_MAX;  // Clear this_register_
    
    resolve_linear_labels(current_function_.get());
    if (ownership_facts_) {
        const auto id = init_method.memory_info.semantic_id;
        current_function_->inferred_effects = ownership_facts_->functions[id];
        current_function_->ownership_parameters = ownership_facts_->parameters[id];
        for (auto capture : current_function_->inferred_effects.captures_read) current_function_->ownership_captures.push_back(capture);
        for (auto capture : current_function_->inferred_effects.captures_mutated)
            if (std::find(current_function_->ownership_captures.begin(), current_function_->ownership_captures.end(), capture) == current_function_->ownership_captures.end()) current_function_->ownership_captures.push_back(capture);
    }
    // Convert LIR_Function to LIRFunction and update the registration
    auto result = std::move(current_function_);
    current_function_ = nullptr;
    
    // Create proper LIRFunction from our LIR_Function
    std::vector<LIRParameter> params;
    
    // Add 'this' parameter
    LIRParameter this_param;
    this_param.name = "this";
    this_param.type = Type::Ptr;
    params.push_back(this_param);
    
    // Add init parameters
    for (const auto& param : init_method.parameters) {
        LIRParameter lir_param;
        lir_param.name = param.first;
        TypePtr p_type = param.second ? convert_ast_type_to_lir_type(param.second) : nullptr;
        lir_param.type = language_type_to_abi_type(p_type);
        params.push_back(lir_param);
    }
    for (const auto& optional_param : init_method.optionalParams) {
        LIRParameter lir_param;
        lir_param.name = optional_param.first;
        TypePtr p_type = optional_param.second.first ? convert_ast_type_to_lir_type(optional_param.second.first) : nullptr;
        lir_param.type = language_type_to_abi_type(p_type);
        params.push_back(lir_param);
    }
    
    auto lir_func = std::make_shared<LIRFunction>(full_method_name, params, Type::Void, nullptr);
    lir_func->memory_effects_ = result->memory_effects;
    lir_func->inferred_effects_ = result->inferred_effects;
    lir_func->ownership_parameters_ = result->ownership_parameters;
    lir_func->ownership_captures_ = result->ownership_captures;
    lir_func->ownership_provenance_ = result->ownership_provenance;
    lir_func->register_count_ = result->register_count;
    lir_func->return_language_type = result->return_language_type;
    lir_func->setInstructions(result->instructions);
    lir_func->setRegisterLanguageTypes(result->register_language_types);
    lir_func->setRegisterTypes(result->register_types);
    func_manager.registerFunction(lir_func);

    // Update function table
    auto& func_info = function_table_[full_method_name];
    func_info.lir_function = nullptr; // Not needed since FunctionRegistry manages it
}


void Generator::lower_frame_deinit_method(const std::string& frame_name, LM::Frontend::AST::FrameMethod& deinit_method) {
    // Create a function with the frame deinit method name (frame_name.deinit)
    std::string full_method_name = frame_name + ".deinit";
    LM::Frontend::ModuleManager::getInstance().record_frame_method(full_method_name);
    
    auto& func_manager = LIRFunctionManager::getInstance();
    
    // Register function signature early for recursive calls
    if (!func_manager.hasFunction(full_method_name)) {
        std::vector<LIRParameter> empty_params;
        auto func = func_manager.createFunction(full_method_name, empty_params, Type::I64, nullptr);
    }
    
    // Create function with only 'this' parameter (deinit takes no other parameters)
    size_t total_params = 1; // Only 'this'
    checked_references_.clear();
    m_is_terminated = false;
    current_function_ = std::make_unique<LIR_Function>(full_method_name, total_params);
    next_register_ = total_params;
    next_label_ = 0;
    scope_stack_.clear();
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    loop_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    enter_scope();
    
    // Use CFG mode for proper JIT compatibility (disabled for now)
    cfg_context_.building_cfg = false;  // DISABLED: CFG linearization has bugs with elif
    cfg_context_.current_block = nullptr;
    
    // Register 'this' parameter as first parameter (register 0)
    this_register_ = 0;  // Set this_register_ for 'this' context
    bind_variable("this", 0);
    auto frame_type = std::make_shared<::Type>(::TypeTag::Frame);
    FrameType ft;
    ft.name = frame_name;
    frame_type->extra = ft;
    set_register_language_type(0, frame_type);
    set_register_abi_type(0, Type::Ptr);
    
    bind_variable("self", 0);
    // 1. Recursive cleanup: Call deinit on all frame-typed fields
    auto frame_it = frame_table_.find(frame_name);
    if (frame_it != frame_table_.end()) {
        for (size_t i = 0; i < frame_it->second.fields.size(); ++i) {
            if (frame_it->second.fields[i].second->tag == TypeTag::Frame) {
                Reg field_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::FrameGetField, Type::Ptr, field_reg, 0, static_cast<uint32_t>(i)));
                emit_instruction(LIR_Inst(LIR_Op::FrameCallDeinit, Type::Void, UINT32_MAX, field_reg, 0));
            }
        }
    }

    // Emit deinit method body
    if (deinit_method.body) {
        emit_stmt(*deinit_method.body);
    }
    
    // Add implicit return if none exists
    if (!m_is_terminated && !cfg_context_.building_cfg) {
        // Linear mode - add implicit return if function doesn't end with return
        if (current_function_->instructions.empty() || 
            !current_function_->instructions.back().isReturn()) {
            emit_instruction(LIR_Inst(LIR_Op::Return, Type::Void, 0, UINT32_MAX, 0));
        }
    }
    
    // Finish CFG building (only if CFG was used)
    if (cfg_context_.building_cfg) {
        if (!validate_cfg()) {
            report_error("CFG validation failed for frame deinit method: " + full_method_name);
        }
        finish_cfg_build();
    }

    exit_scope();
    this_register_ = UINT32_MAX;  // Clear this_register_
    
    resolve_linear_labels(current_function_.get());
    if (ownership_facts_) {
        const auto id = deinit_method.memory_info.semantic_id;
        current_function_->inferred_effects = ownership_facts_->functions[id];
        current_function_->ownership_parameters = ownership_facts_->parameters[id];
        for (auto capture : current_function_->inferred_effects.captures_read) current_function_->ownership_captures.push_back(capture);
        for (auto capture : current_function_->inferred_effects.captures_mutated)
            if (std::find(current_function_->ownership_captures.begin(), current_function_->ownership_captures.end(), capture) == current_function_->ownership_captures.end()) current_function_->ownership_captures.push_back(capture);
    }
    // Convert LIR_Function to LIRFunction and update the registration
    auto result = std::move(current_function_);
    current_function_ = nullptr;
    
    // Create proper LIRFunction from our LIR_Function
    std::vector<LIRParameter> params;
    
    // Add 'this' parameter
    LIRParameter this_param;
    this_param.name = "this";
    this_param.type = Type::Ptr;
    params.push_back(this_param);
    
    // Create function with I64 return type for now
    auto lir_func = func_manager.createFunction(full_method_name, params, Type::I64, nullptr);
    
    // Copy the instructions from our LIR_Function
    lir_func->memory_effects_ = result->memory_effects;
    lir_func->inferred_effects_ = result->inferred_effects;
    lir_func->ownership_parameters_ = result->ownership_parameters;
    lir_func->ownership_captures_ = result->ownership_captures;
    lir_func->ownership_provenance_ = result->ownership_provenance;
    lir_func->register_count_ = result->register_count;
    lir_func->return_language_type = result->return_language_type;
    lir_func->setInstructions(result->instructions);
    func_manager.registerFunction(lir_func);

    // Update function table
    auto& func_info = function_table_[full_method_name];
    func_info.lir_function = nullptr; // Not needed since FunctionRegistry manages it
}


void Generator::emit_trait_stmt(LM::Frontend::AST::TraitDeclaration& stmt) {
    // Trait declarations are handled in Pass 0 and Pass 1
}


void Generator::emit_frame_stmt(LM::Frontend::AST::FrameDeclaration& stmt) {
    // Frame declarations are handled in Pass 0 (signature collection)
    // This function is called during Pass 2 but doesn't need to emit anything
    // since the frame layout and methods are already registered
}


std::string Generator::resolve_qualified_frame_name(const std::string& name) {
    auto canonical_if_known = [&](const std::string& n) {
        std::string c = LM::Frontend::ModuleManager::getInstance().canonical_symbol(n);
        return (c != n && frame_table_.count(c)) ? c : n;
    };
    std::string resolved = name;
    if (name.find('.') != std::string::npos) {
        size_t last_dot = name.rfind('.');
        std::string mod_prefix = name.substr(0, last_dot);
        std::string frame_part = name.substr(last_dot + 1);
        auto it = import_aliases_.find(mod_prefix);
        if (it != import_aliases_.end()) {
            resolved = it->second + "." + frame_part;
        } else {
            size_t dot_pos = name.find('.');
            std::string mod_alias = name.substr(0, dot_pos);
            std::string frame_rest = name.substr(dot_pos + 1);
            it = import_aliases_.find(mod_alias);
            if (it != import_aliases_.end()) {
                resolved = it->second + "." + frame_rest;
            }
        }
    } else {
        if (!current_module_.empty() && current_module_ != "root") {
            std::string qname = current_module_ + "." + name;
            if (frame_table_.count(qname)) {
                return canonical_if_known(qname);
            }
        }
        for (const auto& [alias, mod_path] : import_aliases_) {
            std::string qname = mod_path + "." + name;
            if (frame_table_.count(qname)) {
                return canonical_if_known(qname);
            }
        }
    }

    resolved = LM::Frontend::ModuleManager::getInstance().canonical_symbol(resolved);
    if (frame_table_.count(resolved)) {
        return resolved;
    }

    // Fallback: search by suffix (e.g. ".PriorityQueue" or "PriorityQueue")
    std::string suffix = name;
    size_t last_dot = name.rfind('.');
    if (last_dot != std::string::npos) {
        suffix = name.substr(last_dot + 1);
    }

    for (const auto& [frame_key, frame_info] : frame_table_) {
        if (frame_key == suffix || (frame_key.length() > suffix.length() && 
            frame_key.substr(frame_key.length() - suffix.length() - 1) == "." + suffix)) {
            return frame_key;
        }
    }

    return resolved;
}


std::string Generator::resolve_frame_name_for_method(const std::string& name, const std::string& method_name) {
    // The receiver type only carries the frame's short name (e.g. "Rect"), which can
    // collide across modules (std.game.types.Rect vs std.graphics.rect.Rect).
    // resolve_qualified_frame_name's suffix fallback is unordered and may bind the
    // wrong module. Prefer whichever candidate actually declares the requested
    // method, mirroring the type checker's method-based resolution.
    std::string primary = resolve_qualified_frame_name(name);
    if (!find_frame_or_trait_method(primary, method_name).empty()) {
        return primary;
    }

    std::string short_name = name;
    size_t dot = short_name.rfind('.');
    if (dot != std::string::npos) short_name = short_name.substr(dot + 1);

    for (const auto& [frame_key, frame_info] : frame_table_) {
        std::string key_short = frame_key;
        size_t key_dot = key_short.rfind('.');
        if (key_dot != std::string::npos) key_short = key_short.substr(key_dot + 1);
        if (key_short != short_name) continue;
        if (frame_key == primary) continue;
        if (!find_frame_or_trait_method(frame_key, method_name).empty()) {
            return frame_key;
        }
    }

    return primary;
}


TypePtr Generator::resolve_underlying_type(TypePtr type) {
    if (!type) return nullptr;
    if (type->tag == ::TypeTag::UserDefined) {
        auto udt = std::get_if<::UserDefinedType>(&type->extra);
        if (udt && type_system_) {
            auto resolved = type_system_->getType(udt->name);
            if (resolved && resolved != type) {
                return resolve_underlying_type(resolved);
            }
        }
    }
    if (type->tag == ::TypeTag::ErrorUnion) {
        auto eut = std::get_if<::ErrorUnionType>(&type->extra);
        if (eut) {
            return resolve_underlying_type(eut->successType);
        }
    }
    if (type->tag == ::TypeTag::Union) {
        auto ut = std::get_if<::UnionType>(&type->extra);
        if (ut) {
            // Find first non-Nil variant that is Frame/Trait/TraitObject/UserDefined
            for (const auto& variant : ut->types) {
                if (variant && variant->tag != ::TypeTag::Nil) {
                    auto resolved = resolve_underlying_type(variant);
                    if (resolved && (resolved->tag == ::TypeTag::Frame || 
                                     resolved->tag == ::TypeTag::Trait || 
                                     resolved->tag == ::TypeTag::TraitObject)) {
                        return resolved;
                    }
                }
            }
            // Fallback: just return the first non-Nil variant's underlying type
            for (const auto& variant : ut->types) {
                if (variant && variant->tag != ::TypeTag::Nil) {
                    return resolve_underlying_type(variant);
                }
            }
        }
    }
    return type;
}


std::string Generator::resolve_canonical_trait_name(const std::string& trait_name) {
    if (trait_name.empty()) return trait_name;

    auto& manager = LM::Frontend::ModuleManager::getInstance();

    // Already module-qualified spellings are canonical and must not be
    // re-qualified (doing so would double the module path). A spelling is
    // module-qualified when it begins with a known module path followed by a
    // dot, not merely when its first path segment names a module.
    for (const auto& [path, module] : manager.get_all_modules()) {
        if (path.empty()) continue;
        if (trait_name.compare(0, path.size() + 1, path + ".") == 0) return trait_name;
    }

    // Find the trait declaration behind any spelling (bare name, alias, or
    // module-qualified name), then recover the module-qualified identifier that
    // matches the lowered trait default function name (<module>.<Trait>).
    std::shared_ptr<LM::Frontend::AST::TraitDeclaration> decl;
    auto tit = trait_table_.find(trait_name);
    if (tit != trait_table_.end()) decl = tit->second.declaration;
    if (!decl) {
        size_t caller_dot = trait_name.rfind('.');
        std::string short_name = caller_dot == std::string::npos
            ? trait_name : trait_name.substr(caller_dot + 1);
        for (const auto& [key, info] : trait_table_) {
            if (!info.declaration) continue;
            size_t dot = key.rfind('.');
            std::string key_short = dot == std::string::npos ? key : key.substr(dot + 1);
            if (key_short == short_name) {
                decl = info.declaration;
                break;
            }
        }
    }
    if (!decl) return trait_name;

    for (const auto& [path, module] : manager.get_all_modules()) {
        if (path == "root" || !module || !module->ast) continue;
        for (const auto& stmt : module->ast->statements) {
            if (auto td = std::dynamic_pointer_cast<LM::Frontend::AST::TraitDeclaration>(stmt);
                td && td.get() == decl.get()) {
                return path + "." + td->name;
            }
        }
    }
    return trait_name;
}


std::string Generator::find_frame_or_trait_method(const std::string& frame_name, const std::string& method_name) {
    // 1. Check if method is defined directly on the frame
    auto frame_it = frame_table_.find(frame_name);
    if (frame_it != frame_table_.end()) {
        for (const auto& name : frame_it->second.method_names) {
            if (name == method_name) {
                return frame_name + "." + method_name;
            }
        }
        
        // 2. Recursively search implemented traits and their parents
        std::vector<std::string> traits_to_search = frame_it->second.implements;
        std::set<std::string> searched;
        
        while (!traits_to_search.empty()) {
            std::string trait_name = traits_to_search.back();
            traits_to_search.pop_back();
            
            if (searched.count(trait_name)) continue;
            searched.insert(trait_name);

            std::string trait_key = resolve_canonical_trait_name(trait_name);
            auto trait_it = trait_table_.find(trait_name);
            if (trait_it == trait_table_.end()) trait_it = trait_table_.find(trait_key);
            if (trait_it != trait_table_.end()) {
                // Check if this trait has a default implementation
                std::string default_method_name = trait_key + "." + method_name;
                if (function_table_.count(default_method_name)) {
                    return default_method_name;
                }
                
                // Add parents to search
                for (const auto& parent : trait_it->second.extends) {
                    traits_to_search.push_back(parent);
                }
            }
        }
    }
    return "";
}


} // namespace LIR
} // namespace LM

#include "../generator.hh"
#include "../functions.hh"
#include "../../backend/vm/constant_utils.hh"
#include "../../frontend/module_manager.hh"
#include "../function_registry.hh"
#include "../builtin_functions.hh"
#include "../../frontend/ast.hh"
#include "../../frontend/scanner.hh"
#include <algorithm>
#include <map>
#include <limits>
#include <thread>
#include <cctype>

using namespace LM::LIR;

namespace LM {
namespace LIR {

static std::string normalized_option(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

static uint64_t parse_duration_ms(const std::string& text) {
    if (text.empty()) return 0;
    std::string value = normalized_option(text);
    double multiplier = 1000.0; // bare durations retain the documented seconds convention
    size_t suffix = value.size();
    if (value.ends_with("ms")) { multiplier = 1.0; suffix -= 2; }
    else if (value.ends_with("us")) { multiplier = 0.001; suffix -= 2; }
    else if (value.ends_with("ns")) { multiplier = 0.000001; suffix -= 2; }
    else if (value.ends_with("s")) { multiplier = 1000.0; suffix -= 1; }
    const double amount = std::stod(value.substr(0, suffix));
    if (amount < 0.0) throw std::invalid_argument("negative duration");
    if (amount == 0.0) return 0;
    return std::max<uint64_t>(1, static_cast<uint64_t>(amount * multiplier));
}

static Metadata::ErrorPolicy parse_error_policy(const std::string& value) {
    const std::string normalized = normalized_option(value);
    if (normalized == "continue") return Metadata::ErrorPolicy::Continue;
    if (normalized == "partial") return Metadata::ErrorPolicy::Partial;
    return Metadata::ErrorPolicy::Stop;
}

void Generator::emit_parallel_stmt(LM::Frontend::AST::ParallelStatement& stmt) {
   // std::cout << "[DEBUG] Emitting ParallelStatement" << std::endl;
    
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    
    // Parse cores parameter
    int num_cores = static_cast<int>(std::thread::hardware_concurrency());
    if (num_cores <= 0) num_cores = 1;
    if (!stmt.cores.empty() && normalized_option(stmt.cores) != "auto") {
        try {
            num_cores = std::stoi(stmt.cores);
        } catch (...) {
            report_error("Invalid parallel core count '" + stmt.cores + "'.");
            return;
        }
        if (num_cores <= 0 || num_cores > 256) {
            report_error("Parallel core count must be between 1 and 256.");
            return;
        }
    }
    
    uint64_t timeout_ms = 0;
    uint64_t grace_ms = 0;
    try {
        timeout_ms = parse_timeout(stmt.timeout);
        grace_ms = parse_grace_period(stmt.grace);
    } catch (const std::exception&) {
        report_error("Invalid parallel timeout or grace duration.");
        return;
    }

    const std::string error_strategy = normalized_option(stmt.on_error);
    if (error_strategy != "stop" && error_strategy != "continue" &&
        error_strategy != "partial") {
        report_error("parallel on_error must be Stop, Continue, or Partial.");
        return;
    }
    
  
    // Linear slice capabilities are proven by the memory checker and attached
    // to this node.  Do not box arbitrary captured values in integer-only
    // scalar atomic cells: doing that loses collection/channel identity and
    // corrupt pointers.  Disjoint collections remain zero-copy values.
    std::set<std::string> capability_collections;
    std::vector<Reg> capability_tokens;
    for (const auto& capability : stmt.slice_capabilities) {
        if (!capability.mutable_access || capability.begin < 0 ||
            capability.end <= capability.begin ||
            !capability_collections.insert(capability.collection).second) {
            report_error("Invalid or overlapping parallel slice capability for '" +
                         capability.collection + "'.");
            return;
        }
        if (resolve_variable(capability.collection) == UINT32_MAX) {
            report_error("Parallel slice capability refers to undefined collection '" +
                         capability.collection + "'.");
            return;
        }
        Reg token = allocate_register();
        emit_instruction(LIR_Inst(
            LIR_Op::CapabilityAcquire, Type::I64, token,
            resolve_variable(capability.collection),
            static_cast<Reg>(capability.begin), static_cast<Imm>(capability.end)));
        capability_tokens.push_back(token);
    }
    
    // 3. Initialize parallel execution system (using available operations)
    Reg parallel_context_reg = allocate_register();
    emit_instruction(LIR_Inst(
        LIR_Op::ParallelInit, parallel_context_reg, static_cast<Reg>(num_cores),
        static_cast<Reg>(std::min<uint64_t>(timeout_ms, UINT32_MAX)),
        Metadata::make_concurrency_imm(
            static_cast<uint32_t>(std::min<uint64_t>(grace_ms, 0x00FFFFFFu)),
            parse_error_policy(error_strategy))));
    
   // std::cout << "[DEBUG] Initialized parallel execution for " << num_cores << " cores" << std::endl;
    
    // 4. Enter the structured parallel context.
    enter_concurrency_context();
    
    // 5. Lower every iter statement into one worker function per range item.
    // The VM scheduler maps those items onto real OS threads, then joins at
    // ParallelSync. Slice capabilities remain acquired once in this frame.
    if (auto block_stmt = dynamic_cast<LM::Frontend::AST::BlockStatement*>(stmt.body.get())) {
        for (auto& body_stmt : block_stmt->statements) {
            if (auto task_stmt = dynamic_cast<LM::Frontend::AST::TaskStatement*>(body_stmt.get())) {
                report_error("Task statements are not allowed in parallel blocks. Use concurrent blocks for task-based parallelism.");
                exit_concurrency_context();
                return;
            }
            auto iter_stmt = dynamic_cast<LM::Frontend::AST::IterStatement*>(body_stmt.get());
            if (!iter_stmt) {
                report_error("Parallel blocks contain only iter statements.");
                exit_concurrency_context();
                return;
            }
            if (iter_stmt->loopVars.size() != 1) {
                report_error("Parallel iter statements support only one loop variable.");
                exit_concurrency_context();
                return;
            }
            auto range_expr = dynamic_cast<LM::Frontend::AST::RangeExpr*>(iter_stmt->iterable.get());
            if (!range_expr || range_expr->step) {
                report_error("Parallel iter requires a statically bounded range.");
                exit_concurrency_context();
                return;
            }
            auto start_val = evaluate_constant_expression(range_expr->start);
            auto end_val = evaluate_constant_expression(range_expr->end);
            if (!start_val || !end_val) {
                report_error("Parallel iter range bounds must be compile-time integers.");
                exit_concurrency_context();
                return;
            }
            auto iter_body = std::dynamic_pointer_cast<LM::Frontend::AST::BlockStatement>(iter_stmt->body);
            if (!iter_body) {
                report_error("Parallel iter body must be a block.");
                exit_concurrency_context();
                return;
            }
            const int64_t start = std::stoll((*start_val)->data);
            const int64_t end = std::stoll((*end_val)->data);
            for (int64_t i = start; i < end; ++i) {
                std::string work_name = "parallel_" + std::to_string(task_counter_++);
                LM::Frontend::AST::TaskStatement work_stmt;
                work_stmt.loopVar = iter_stmt->loopVars[0];
                work_stmt.body = iter_body;
                create_and_register_task_function(work_name, &work_stmt, i);

                Reg task_context_reg = allocate_register();
                Reg context_id_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::TaskContextAlloc, task_context_reg, 1, 0));
                emit_instruction(LIR_Inst(LIR_Op::Mov, context_id_reg, task_context_reg, 0));

                auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                Reg id_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, id_reg, make_i64(i)));
                set_register_type(id_reg, int_type);
                emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, id_reg, 0));

                Reg item_reg = allocate_register();
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, item_reg, make_i64(i)));
                set_register_type(item_reg, int_type);
                emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, item_reg, 1));

                Reg name_reg = allocate_register();
                auto string_type = std::make_shared<::Type>(::TypeTag::String);
                Backend::Value name_val = BOX_PTR(lm_box_string(work_name.c_str()));
                emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, name_reg, name_val));
                set_register_type(name_reg, string_type);
                emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, name_reg, 4));
                emit_instruction(LIR_Inst(LIR_Op::SchedulerAddTask, Type::Void, UINT32_MAX, parallel_context_reg, task_context_reg, 0));
            }
        }
    }
    emit_instruction(LIR_Inst(LIR_Op::SchedulerRun, UINT32_MAX, parallel_context_reg, UINT32_MAX));
    
    // 6. Synchronize and complete parallel execution (using available operations)
    emit_instruction(LIR_Inst(LIR_Op::ParallelSync, parallel_context_reg, 0, 0));
    for (auto it = capability_tokens.rbegin(); it != capability_tokens.rend(); ++it) {
        emit_instruction(LIR_Inst(LIR_Op::CapabilityRelease, Type::Void, 0, *it, 0));
    }
    
    // Restore the surrounding concurrency context. Collection ownership is
    // rejoined structurally at ParallelSync; no copy-back is necessary.
    exit_concurrency_context();
}

// Helper functions for parsing timeout and grace period strings

uint64_t Generator::parse_timeout(const std::string& timeout_str) {
    return parse_duration_ms(timeout_str);
}


uint64_t Generator::parse_grace_period(const std::string& grace_str) {
    return parse_duration_ms(grace_str);
}

std::optional<ValuePtr> Generator::evaluate_constant_expression(std::shared_ptr<LM::Frontend::AST::Expression> expr) {
    if (!expr) return std::nullopt;
    
    // Handle literal expressions
    if (auto literal = dynamic_cast<LM::Frontend::AST::LiteralExpr*>(expr.get())) {
        if (std::holds_alternative<std::string>(literal->value)) {
            // Try to parse string as integer
            std::string str_val = std::get<std::string>(literal->value);
            try {
                int64_t int_val = std::stoll(str_val);
                auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                return std::make_shared<Value>(int_type, int_val);
            } catch (...) {
                return std::nullopt;
            }
        } else if (std::holds_alternative<bool>(literal->value)) {
            auto bool_type = std::make_shared<::Type>(::TypeTag::Bool);
            return std::make_shared<Value>(bool_type, std::get<bool>(literal->value));
        }
    }
    
    // Handle variable expressions (for now, just return nullopt)
    // In a full implementation, this would look up constant variables
    
    return std::nullopt;
}


void Generator::emit_concurrent_stmt(LM::Frontend::AST::ConcurrentStatement& stmt) {
   // std::cout << "[DEBUG] Processing concurrent statement" << std::endl;
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    scheduler_initialized_ = true;
    int num_cores = static_cast<int>(std::thread::hardware_concurrency());
    if (num_cores <= 0) num_cores = 1;
    if (!stmt.cores.empty() && normalized_option(stmt.cores) != "auto") {
        try { num_cores = std::stoi(stmt.cores); }
        catch (...) {
            report_error("Invalid concurrent core count '" + stmt.cores + "'.");
            return;
        }
        if (num_cores <= 0 || num_cores > 256) {
            report_error("Concurrent core count must be between 1 and 256.");
            return;
        }
    }
    const std::string mode = normalized_option(stmt.mode);
    const std::string on_error = normalized_option(stmt.onError);
    const std::string on_timeout = normalized_option(stmt.onTimeout);
    if (mode != "batch" && mode != "stream" && mode != "async") {
        report_error("concurrent mode must be Batch, Stream, or Async.");
        return;
    }
    if (on_error != "stop" && on_error != "continue" && on_error != "partial") {
        report_error("concurrent on_error must be Stop, Continue, or Partial.");
        return;
    }
    if (on_timeout != "stop" && on_timeout != "continue" && on_timeout != "partial") {
        report_error("concurrent on_timeout must be Stop, Continue, or Partial.");
        return;
    }
    uint64_t timeout_ms = 0;
    uint64_t grace_ms = 0;
    try {
        timeout_ms = parse_timeout(stmt.timeout);
        grace_ms = parse_grace_period(stmt.grace);
    } catch (const std::exception&) {
        report_error("Invalid concurrent timeout or grace duration.");
        return;
    }
   // std::cout << "[DEBUG] About to handle channel parameter assignment" << std::endl;
    // Handle channel parameter assignment (e.g., "ch=counts")
   // std::cout << "[DEBUG] Handling channel parameter assignment" << std::endl;
   // std::cout << "[DEBUG] Channel param: '" << stmt.channelParam << "'" << std::endl;
   // std::cout << "[DEBUG] Channel name: '" << stmt.channel << "'" << std::endl;
    Reg channel_reg;
    if (!stmt.channelParam.empty()) {
       // std::cout << "[DEBUG] Channel param is not empty: " << stmt.channelParam << std::endl;
        // We have a parameter assignment: param_name = channel_name
        std::string param_name = stmt.channelParam;
        std::string channel_name = stmt.channel;
        
       // std::cout << "[DEBUG] Resolving existing channel variable: " << channel_name << std::endl;
        // Resolve to existing channel variable
        channel_reg = resolve_variable(channel_name);
        if (channel_reg == UINT32_MAX) {
           // std::cout << "[DEBUG] Channel variable not found: " << channel_name << std::endl;
            report_error("Undefined channel variable: " + channel_name);
            return;
        }
        
       // std::cout << "[DEBUG] Binding parameter name to channel: " << param_name << std::endl;
        // Bind the parameter name to the existing channel
        bind_variable(param_name, channel_reg);
        set_register_type(channel_reg, int_type);
    } else {
       // std::cout << "[DEBUG] No channel param, allocating new channel" << std::endl;
        // Original behavior: allocate new channel
        channel_reg = allocate_register();
        LIR_Inst ch_inst(LIR_Op::ResourceCreate, Type::Ptr, channel_reg, UINT32_MAX, UINT32_MAX, (uint32_t)ResourceType::CHANNEL);
        emit_instruction(ch_inst);
        bind_variable(stmt.channel, channel_reg);
        set_register_type(channel_reg, int_type);
    }
    // Set current concurrent block ID for this statement
    enter_concurrency_context();
    current_concurrent_block_id_ = std::to_string(reinterpret_cast<uintptr_t>(&stmt));
    
    // Initialize scheduler for concurrent execution
   // std::cout << "[DEBUG] Initializing scheduler for concurrent block: " << current_concurrent_block_id_ << std::endl;
    Reg scheduler_reg = allocate_register();
    emit_instruction(LIR_Inst(
        LIR_Op::SchedulerInit, scheduler_reg, static_cast<Reg>(num_cores),
        static_cast<Reg>(std::min<uint64_t>(timeout_ms, UINT32_MAX)),
        Metadata::make_concurrency_imm(
            static_cast<uint32_t>(std::min<uint64_t>(grace_ms, 0x00FFFFFFu)),
            parse_error_policy(on_error), parse_error_policy(on_timeout))));
    scheduler_initialized_ = true;
    if (stmt.body) {
        // Look for TaskStatement in the body
        if (auto block_stmt = dynamic_cast<LM::Frontend::AST::BlockStatement*>(stmt.body.get())) {
            for (auto& body_stmt : block_stmt->statements) {
                if (auto task_stmt = dynamic_cast<LM::Frontend::AST::TaskStatement*>(body_stmt.get())) {
                    // Set the channel parameter for this task to use main channel
                    task_stmt->channel_param = stmt.channel;
                    
                    // Handle range iteration: task(i in 1..4)
                    if (task_stmt->iterable) {
                        if (auto range_expr = dynamic_cast<LM::Frontend::AST::RangeExpr*>(task_stmt->iterable.get())) {
                            // Evaluate range bounds
                            auto start_val = evaluate_constant_expression(range_expr->start);
                            auto end_val = evaluate_constant_expression(range_expr->end);
                            
                            if (start_val && end_val) {
                                int64_t start = std::stoll((*start_val)->data);
                                int64_t end = std::stoll((*end_val)->data);
                                
                                // Create task for each value in range
                                for (int64_t i = start; i <= end; ++i) {
                                    std::string task_name = "task_" + std::to_string(task_counter_++);
                                    
                                    // Create task function
                                    create_and_register_task_function(task_name, task_stmt, i);
                                    
                                    // Add task to scheduler
                                    Reg task_context_reg = allocate_register();
                                    Reg context_id_reg = allocate_register();
                                    emit_instruction(LIR_Inst(LIR_Op::TaskContextAlloc, task_context_reg, 1, 0));
                                    
                                    // Store context_id for later use in TaskSetField calls
                                    emit_instruction(LIR_Inst(LIR_Op::Mov, context_id_reg, task_context_reg, 0));
                                    
                                    // Set task ID in field 0
                                    Reg task_id_reg = allocate_register();
                                    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                                    Backend::Value task_id_val = make_i64(i);
                                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, task_id_reg, task_id_val));
                                    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, task_id_reg, 0));
                                    
                                    // Set loop variable value in field 1
                                    Reg loop_var_reg = allocate_register();
                                    Backend::Value loop_var_val = make_i64(i);
                                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, loop_var_reg, loop_var_val));
                                    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, loop_var_reg, 1));
                                    
                                    // Set channel register (use a fresh register to avoid overwriting channel_reg)
                                    Reg channel_copy_reg = allocate_register();
                                    emit_instruction(LIR_Inst(LIR_Op::Mov, channel_copy_reg, channel_reg, 0));
                                    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, channel_copy_reg, 2));
                                    
                                    // Set task function name in field 4
                                    Reg task_name_reg = allocate_register();
                                    auto string_type = std::make_shared<::Type>(::TypeTag::String);
                                    Backend::Value task_name_val = BOX_PTR(lm_box_string(task_name.c_str()));
                                    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, task_name_reg, task_name_val));
                                    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, task_name_reg, 4));
                                    
                                    // Add task to scheduler
                                    emit_instruction(LIR_Inst(LIR_Op::SchedulerAddTask, Type::Void, UINT32_MAX, scheduler_reg, task_context_reg, 0));
                                }
                            }
                        }
                    }
                } else if (auto worker_stmt = dynamic_cast<LM::Frontend::AST::WorkerStatement*>(body_stmt.get())) {
                    // Handle worker statement: worker(item from jobs) or worker(item in jobs)
                   // std::cout << "[DEBUG] Processing worker statement with param '" << worker_stmt->paramName << "'" << std::endl;
                    
                    // Set channel parameter for this worker to use main channel
                    worker_stmt->channel_param = stmt.channel;
                   // std::cout << "[DEBUG] Set worker channel_param to: " << worker_stmt->channel_param << std::endl;
                    
                    // Handle worker iteration
                    if (worker_stmt->iterable) {
                       // std::cout << "[DEBUG] Worker has iterable, processing..." << std::endl;
                       // std::cout << "[DEBUG] About to evaluate iterable expression" << std::endl;
                        
                        // For now, create a single worker task that will handle iteration
                        // In a full implementation, this would create multiple workers based on cores
                        std::string worker_name = "worker_" + std::to_string(worker_counter_++);
                       // std::cout << "[DEBUG] Generated worker name: " << worker_name << std::endl;
                        
                        // Create worker function
                       // std::cout << "[DEBUG] About to create worker function" << std::endl;
                        create_and_register_worker_function(worker_name, worker_stmt);
                       // std::cout << "[DEBUG] Worker function created and registered" << std::endl;
                        
                        // Add worker to scheduler
                       // std::cout << "[DEBUG] About to add worker to scheduler" << std::endl;
                        Reg worker_context_reg = allocate_register();
                        Reg context_id_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::TaskContextAlloc, worker_context_reg, 1, 0));
                       // std::cout << "[DEBUG] Task context allocated" << std::endl;
                        
                        // Store context_id for later use in TaskSetField calls
                        emit_instruction(LIR_Inst(LIR_Op::Mov, context_id_reg, worker_context_reg, 0));
                        
                        // Set worker ID in field 0
                        Reg worker_id_reg = allocate_register();
                        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                        Backend::Value worker_id_val = make_i64(0);
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, worker_id_reg, worker_id_val));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, worker_id_reg, 0));
                       // std::cout << "[DEBUG] Worker ID set" << std::endl;
                        
                        // Set iterable (channel/array) in field 1 - evaluate iterable expression
                       // std::cout << "[DEBUG] About to evaluate iterable expression" << std::endl;
                        Reg iterable_reg = emit_expr(*worker_stmt->iterable);
                       // std::cout << "[DEBUG] Iterable expression evaluated to register: " << iterable_reg << std::endl;
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, iterable_reg, 1));
                       // std::cout << "[DEBUG] Iterable field set" << std::endl;
                        
                        // Set channel register (use a fresh register to avoid overwriting channel_reg)
                        Reg channel_copy_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::Mov, channel_copy_reg, channel_reg, 0));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, channel_copy_reg, 2));
                       // std::cout << "[DEBUG] Channel field set" << std::endl;
                        
                        Reg mode_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, mode_reg, make_i64(1)));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, mode_reg, 3));

                        // Set worker function name in field 4
                        Reg worker_name_reg = allocate_register();
                        auto string_type = std::make_shared<::Type>(::TypeTag::String);
                        Backend::Value worker_name_val = BOX_PTR(lm_box_string(worker_name.c_str()));
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, worker_name_reg, worker_name_val));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, worker_name_reg, 4));
                       // std::cout << "[DEBUG] Worker function name field set" << std::endl;
                        
                        // Add worker to scheduler
                        emit_instruction(LIR_Inst(LIR_Op::SchedulerAddTask, Type::Void, UINT32_MAX, scheduler_reg, worker_context_reg, 0));
                       // std::cout << "[DEBUG] Worker added to scheduler" << std::endl;
                    } else {
                       // std::cout << "[DEBUG] Worker has no iterable, creating single worker" << std::endl;
                        // Handle worker without iterable (single execution)
                        std::string worker_name = "worker_" + std::to_string(worker_counter_++);
                        create_and_register_worker_function(worker_name, worker_stmt);
                        
                        // Add to scheduler similar to above but without iterable
                        Reg worker_context_reg = allocate_register();
                        Reg context_id_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::TaskContextAlloc, worker_context_reg, 0, 0));
                        emit_instruction(LIR_Inst(LIR_Op::Mov, context_id_reg, worker_context_reg, 0));
                        
                        Reg worker_id_reg = allocate_register();
                        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
                        Backend::Value worker_id_val = make_i64(0);
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, worker_id_reg, worker_id_val));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, worker_id_reg, 0));
                        
                        Reg channel_copy_reg = allocate_register();
                        emit_instruction(LIR_Inst(LIR_Op::Mov, channel_copy_reg, channel_reg, 0));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, channel_copy_reg, 2));
                        
                        Reg worker_name_reg = allocate_register();
                        auto string_type = std::make_shared<::Type>(::TypeTag::String);
                        Backend::Value worker_name_val = BOX_PTR(lm_box_string(worker_name.c_str()));
                        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, worker_name_reg, worker_name_val));
                        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, context_id_reg, worker_name_reg, 4));
                        
                        emit_instruction(LIR_Inst(LIR_Op::SchedulerAddTask, Type::Void, UINT32_MAX, scheduler_reg, worker_context_reg, 0));
                       // std::cout << "[DEBUG] Single worker added to scheduler" << std::endl;
                    }
                   // std::cout << "[DEBUG] Worker processing completed" << std::endl;
                } else {
                    // For non-task statements, emit directly
                    emit_stmt(*body_stmt);
                }
            }
        }
    }
    
    // Run scheduler to execute all tasks
   // std::cout << "[DEBUG] Running scheduler for concurrent block: " << current_concurrent_block_id_ << std::endl;
    emit_instruction(LIR_Inst(LIR_Op::SchedulerRun, UINT32_MAX, scheduler_reg, UINT32_MAX));
    
    exit_concurrency_context();
    current_concurrent_block_id_.clear();
   // std::cout << "[DEBUG] Concurrent statement processing completed" << std::endl;
}


void Generator::create_parallel_work_item(const std::string& work_item_name, std::shared_ptr<LM::Frontend::AST::Statement> stmt) {
   // std::cout << "[DEBUG] Creating parallel work item: " << work_item_name << std::endl;
    
    // Save current context
    auto saved_function = std::move(current_function_);
    auto saved_regions = std::move(generator_region_stack_);
    auto saved_dirty_regions = std::move(generator_dirty_regs_);
    uint32_t saved_region_counter = generator_region_counter_;
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    auto saved_cfg_context = cfg_context_;
    auto saved_current_block = cfg_context_.current_block;
    
    // Create new work item function
    current_function_ = std::make_unique<LIR_Function>(work_item_name, 0);
    cfg_context_.building_cfg = false;
    cfg_context_.current_block = nullptr;
    
    // Initialize work item function
    enter_scope();
    
    // Emit the statement directly (no task wrapper)
    emit_stmt(*stmt);
    
    // Add return to work item function
    emit_instruction(LIR_Inst(LIR_Op::Ret, Type::Void, 0, UINT32_MAX, 0));
    
    // Restore context
    exit_scope();
    
    // Register work item function
    resolve_linear_labels(current_function_.get());
    auto& func_registry = LIR::FunctionRegistry::getInstance();
    func_registry.registerFunction(work_item_name, std::move(current_function_));
    
    // Restore previous context
    current_function_ = std::move(saved_function);
    generator_region_stack_ = std::move(saved_regions);
    generator_dirty_regs_ = std::move(saved_dirty_regions);
    generator_region_counter_ = saved_region_counter;
    cfg_context_ = saved_cfg_context;
    cfg_context_.current_block = saved_current_block;
    
   // std::cout << "[DEBUG] Work item function " << work_item_name << " registered" << std::endl;
}


void Generator::collect_variables_from_statement(LM::Frontend::AST::Statement& stmt, std::set<std::string>& variables) {
    if (auto block_stmt = dynamic_cast<LM::Frontend::AST::BlockStatement*>(&stmt)) {
        for (const auto& body_stmt : block_stmt->statements) {
            collect_variables_from_statement(*body_stmt, variables);
        }
    } else if (auto expr_stmt = dynamic_cast<LM::Frontend::AST::ExprStatement*>(&stmt)) {
        if (expr_stmt->expression) {
            collect_variables_from_expression(*expr_stmt->expression, variables);
        }
    }
    // Add other statement types as needed
}


void Generator::collect_variables_from_expression(LM::Frontend::AST::Expression& expr, std::set<std::string>& variables) {
    if (auto var_expr = dynamic_cast<LM::Frontend::AST::VariableExpr*>(&expr)) {
        variables.insert(var_expr->name);
    } else if (auto binary_expr = dynamic_cast<LM::Frontend::AST::BinaryExpr*>(&expr)) {
        collect_variables_from_expression(*binary_expr->left, variables);
        collect_variables_from_expression(*binary_expr->right, variables);
    } else if (auto unary_expr = dynamic_cast<LM::Frontend::AST::UnaryExpr*>(&expr)) {
        collect_variables_from_expression(*unary_expr->right, variables);
    }
    // Add other expression types as needed
}


void Generator::create_and_register_task_function(const std::string& task_name, LM::Frontend::AST::TaskStatement* task_stmt, int64_t loop_value) {
   // std::cout << "[DEBUG] Creating task function: " << task_name << " with loop value " << loop_value << std::endl;
    
    // Save current context
    auto saved_function = std::move(current_function_);
    auto saved_regions = std::move(generator_region_stack_);
    auto saved_dirty_regions = std::move(generator_dirty_regs_);
    uint32_t saved_region_counter = generator_region_counter_;
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    auto saved_cfg_context = cfg_context_;
    auto saved_current_block = cfg_context_.current_block;
    auto saved_scopes = scope_stack_;
    auto saved_references = checked_references_;
    auto saved_this = this_register_, saved_env = env_register_;
    auto saved_next_register = next_register_;
    
    // Create new task function
    current_function_ = std::make_unique<LIR_Function>(task_name, 0);
    // Tasks inherit the enclosing register frame in the VM. Make that existing
    // callable contract explicit for independent backends and serialization.
    // Registers 1/2 are scheduler inputs; all other prefix slots are captures.
    current_function_->param_count = 3;
    for (const auto& scope : scope_stack_)
        for (const auto& [name, reg] : scope.vars)
            current_function_->param_count = std::max(current_function_->param_count, reg + 1);
    for (const auto& [binding, handle] : checked_references_)
        current_function_->param_count = std::max(current_function_->param_count, handle + 1);
    current_function_->memory_effects.parameters.assign(current_function_->param_count, Memory::Ownership::Unspecified);
    next_register_ = current_function_->param_count;
    for (Reg reg = 0; reg < current_function_->param_count; ++reg) {
        current_function_->register_types[reg] = Type::Ptr; // Actual kinds travel with the invocation.
        if (saved_function) {
            if (auto origin = saved_function->ownership_provenance.find(reg); origin != saved_function->ownership_provenance.end()) {
                current_function_->ownership_provenance[reg] = origin->second;
                if (origin->second.binding) current_function_->ownership_captures.push_back(origin->second.binding);
            }
        }
    }

    cfg_context_.building_cfg = false;
    cfg_context_.current_block = nullptr;
    remap_task_captures();
    
    // Initialize task function
    enter_scope();
    
    // Bind loop variable if specified
    if (!task_stmt->loopVar.empty()) {
        // For concurrent tasks, the loop variable should come from register 1 (task context field 1)
        // not from a hardcoded constant. Register 1 will be set up by the scheduler.
        Reg loop_var_reg = 1;  // Use register 1 directly
        bind_variable(task_stmt->loopVar, loop_var_reg);
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        set_register_type(loop_var_reg, int_type);
    }
    
    // Bind channel variable if specified
    if (!task_stmt->channel_param.empty()) {
        // For concurrent tasks, the channel should come from register 2 (task context field 2)
        // Register 2 will be set up by the scheduler.
        Reg channel_reg = 2;  // Use register 2 directly
        bind_variable(task_stmt->channel_param, channel_reg);
        auto channel_type = std::make_shared<::Type>(::TypeTag::Channel);
        set_register_type(channel_reg, channel_type);
       // std::cout << "[DEBUG] Bound channel variable '" << task_stmt->channel_param << "' to register " << channel_reg << std::endl;
    }
    
    // Emit task body
    if (task_stmt->body) {
        emit_stmt(*task_stmt->body);
    }
    
    // Add return to task function
    emit_instruction(LIR_Inst(LIR_Op::Ret, Type::Void, 0, UINT32_MAX, 0));
    
    // Restore context
    exit_scope();
    
    // Register task function
    resolve_linear_labels(current_function_.get());
    declare_external_ownership_captures();
    auto& func_registry = LIR::FunctionRegistry::getInstance();
    func_registry.registerFunction(task_name, std::move(current_function_));
    
    // Restore previous context
    next_register_ = saved_next_register;
    current_function_ = std::move(saved_function);
    scope_stack_ = std::move(saved_scopes);
    checked_references_ = std::move(saved_references);
    this_register_ = saved_this; env_register_ = saved_env;
    generator_region_stack_ = std::move(saved_regions);
    generator_dirty_regs_ = std::move(saved_dirty_regions);
    generator_region_counter_ = saved_region_counter;
    cfg_context_ = saved_cfg_context;
    cfg_context_.current_block = saved_current_block;
    
   // std::cout << "[DEBUG] Task function " << task_name << " registered" << std::endl;
}


void Generator::create_and_register_worker_function(const std::string& worker_name, LM::Frontend::AST::WorkerStatement* worker_stmt) {
   // std::cout << "[DEBUG] Creating worker function: " << worker_name << std::endl;
   // std::cout << "[DEBUG] Worker param name: '" << worker_stmt->paramName << "'" << std::endl;
   // std::cout << "[DEBUG] Worker has iterable: " << (worker_stmt->iterable ? "YES" : "NO") << std::endl;
   // std::cout << "[DEBUG] Worker channel_param: '" << worker_stmt->channel_param << "'" << std::endl;
    
    // Save current context
    auto saved_function = std::move(current_function_);
    auto saved_regions = std::move(generator_region_stack_);
    auto saved_dirty_regions = std::move(generator_dirty_regs_);
    uint32_t saved_region_counter = generator_region_counter_;
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    auto saved_cfg_context = cfg_context_;
    auto saved_current_block = cfg_context_.current_block;
    auto saved_scopes = scope_stack_;
    auto saved_references = checked_references_;
    auto saved_this = this_register_, saved_env = env_register_;
    auto saved_next_register = next_register_;
    
    // Create new worker function
    current_function_ = std::make_unique<LIR_Function>(worker_name, 0);
    current_function_->param_count = 3;
    for (const auto& scope : scope_stack_)
        for (const auto& [name, reg] : scope.vars)
            current_function_->param_count = std::max(current_function_->param_count, reg + 1);
    for (const auto& [binding, handle] : checked_references_)
        current_function_->param_count = std::max(current_function_->param_count, handle + 1);
    current_function_->memory_effects.parameters.assign(current_function_->param_count, Memory::Ownership::Unspecified);
    next_register_ = current_function_->param_count;
    for (Reg reg = 0; reg < current_function_->param_count; ++reg) {
        current_function_->register_types[reg] = Type::Ptr;
        if (saved_function) {
            if (auto origin = saved_function->ownership_provenance.find(reg); origin != saved_function->ownership_provenance.end()) {
                current_function_->ownership_provenance[reg] = origin->second;
                if (origin->second.binding) current_function_->ownership_captures.push_back(origin->second.binding);
            }
        }
    }

    cfg_context_.building_cfg = false;
    cfg_context_.current_block = nullptr;
    remap_task_captures();
    
    // Initialize worker function
    enter_scope();
    
    // Bind worker parameter name if specified
    if (!worker_stmt->paramName.empty()) {
        // For concurrent workers, parameter should come from register 1 (task context field 1)
        // which will contain the current item from iteration
        Reg param_reg = 1;  // Use register 1 directly
        bind_variable(worker_stmt->paramName, param_reg);
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        set_register_type(param_reg, int_type);
       // std::cout << "[DEBUG] Bound worker parameter '" << worker_stmt->paramName << "' to register " << param_reg << std::endl;
    }
    
    // Bind channel variable if specified
    if (!worker_stmt->channel_param.empty()) {
        // For concurrent workers, channel should come from register 2 (task context field 2)
        Reg channel_reg = 2;  // Use register 2 directly
        bind_variable(worker_stmt->channel_param, channel_reg);
        auto channel_type = std::make_shared<::Type>(::TypeTag::Channel);
        set_register_type(channel_reg, channel_type);
       // std::cout << "[DEBUG] Bound channel variable '" << worker_stmt->channel_param << "' to register " << channel_reg << std::endl;
    }
    
    // Bind iterable if available (for worker iteration logic)
    if (worker_stmt->iterable) {
        // Iterable should be available in register 1 (same as parameter for iteration)
        // This allows the worker to access the source iterable for iteration
        Reg iterable_reg = 1;  // Use register 1 for iterable access
        auto iterable_type = std::make_shared<::Type>(::TypeTag::Channel); // Default to channel type
        set_register_type(iterable_reg, iterable_type);
       // std::cout << "[DEBUG] Bound iterable to register " << iterable_reg << std::endl;
    }
    
    // Emit worker body directly (worker will be called in a loop by scheduler)
    if (worker_stmt->body) {
       // std::cout << "[DEBUG] About to emit worker body with " << worker_stmt->body->statements.size() << " statements" << std::endl;
        emit_stmt(*worker_stmt->body);
       // std::cout << "[DEBUG] Worker body emitted successfully" << std::endl;
    }
    
    // Add return to worker function
    emit_instruction(LIR_Inst(LIR_Op::Ret, Type::Void, 0, UINT32_MAX, 0));
    
    // Restore context
    exit_scope();
    
    // Register worker function
    resolve_linear_labels(current_function_.get());
    declare_external_ownership_captures();
    auto& func_registry = LIR::FunctionRegistry::getInstance();
    func_registry.registerFunction(worker_name, std::move(current_function_));
    
    // Restore previous context
    next_register_ = saved_next_register;
    current_function_ = std::move(saved_function);
    scope_stack_ = std::move(saved_scopes);
    checked_references_ = std::move(saved_references);
    this_register_ = saved_this; env_register_ = saved_env;
    generator_region_stack_ = std::move(saved_regions);
    generator_dirty_regs_ = std::move(saved_dirty_regions);
    generator_region_counter_ = saved_region_counter;
    cfg_context_ = saved_cfg_context;
    cfg_context_.current_block = saved_current_block;
    
   // std::cout << "[DEBUG] Worker function " << worker_name << " registered" << std::endl;
}

void Generator::declare_external_ownership_captures() {
    if (!current_function_) return;
    std::set<Memory::Identity> local;
    for (const auto& inst : current_function_->instructions) {
        for (auto id : inst.ownership.defines) local.insert(id);
        for (auto id : inst.ownership.initializes) local.insert(id);
    }
    auto declare = [&](Memory::Identity id) {
        if (!id || local.count(id)) return;
        auto& captures = current_function_->ownership_captures;
        if (std::find(captures.begin(), captures.end(), id) == captures.end()) captures.push_back(id);
    };
    for (const auto& inst : current_function_->instructions) {
        for (auto id : inst.ownership.reads) declare(id);
        for (auto id : inst.ownership.consumes) declare(id);
        for (auto [alias, origin] : inst.ownership.aliases) declare(origin);
    }
}

void Generator::remap_task_captures() {
    std::map<Reg, Reg> copies;
    auto copy = [&](Reg reg, bool capability = false) {
        if (reg >= 3) return reg;
        if (copies.count(reg)) return copies.at(reg);
        Reg destination = allocate_register();
        auto type = capability ? std::make_shared<::Type>(::TypeTag::UInt64) : get_register_type(reg);
        emit_instruction(LIR_Inst(LIR_Op::TaskGetField, capability ? Type::U64 : type ? language_type_to_abi_type(type) : Type::Ptr,
                                 destination, 0, UINT32_MAX, 5 + reg));
        copies[reg] = destination;
        if (type) set_register_type(destination, type);
        if (current_function_->ownership_provenance.count(reg))
            current_function_->ownership_provenance[destination] = current_function_->ownership_provenance.at(reg);
        return destination;
    };
    for (auto& scope : scope_stack_)
        for (auto& [name, reg] : scope.vars) reg = copy(reg);
    for (auto& [binding, handle] : checked_references_) handle = copy(handle, true);
    this_register_ = copy(this_register_); env_register_ = copy(env_register_);
    // Scheduler slots no longer denote the source bindings copied above.
    for (Reg reg = 0; reg < 3; ++reg) current_function_->ownership_provenance.erase(reg);
}


void Generator::emit_task_stmt(LM::Frontend::AST::TaskStatement& stmt) {
   // std::cout << "[DEBUG] Processing TaskStatement" << std::endl;
    
    // Check if we're in a concurrent block - if so, convert to iter for direct execution
    if (!current_concurrent_block_id_.empty()) {
       // std::cout << "[DEBUG] Converting task to iter in concurrent block" << std::endl;
        
        // Create a temporary IterStatement to reuse existing iter logic
        auto temp_iter_stmt = std::make_unique<LM::Frontend::AST::IterStatement>();
        temp_iter_stmt->loopVars = {stmt.loopVar};
        temp_iter_stmt->iterable = stmt.iterable;
        temp_iter_stmt->body = stmt.body;
        
        // Emit as iter statement (direct execution)
        emit_iter_stmt(*temp_iter_stmt);
        return;
    }

    // Standalone task emission is only used by the concurrent lowering path.
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
}


void Generator::emit_task_init_and_step(LM::Frontend::AST::TaskStatement& task, size_t task_id, Reg contexts_reg, Reg channel_reg, Reg counter_reg, int64_t loop_var_value) {
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    
    // Load task_id as the context register value
    Reg task_context_reg = allocate_register();
    Backend::Value task_id_val = make_i64(task_id);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, task_context_reg, task_id_val));
    set_register_type(task_context_reg, int_type);
    
    // Initialize task context
    emit_instruction(LIR_Inst(LIR_Op::TaskContextInit, UINT32_MAX, task_context_reg, UINT32_MAX));
    
    // Set task ID in context (field 0)
    Reg task_id_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, task_id_reg, task_id_val));
    set_register_type(task_id_reg, int_type);
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, task_context_reg, task_id_reg, 0));
    
    // Set loop variable value in context (field 1)
    Backend::Value loop_var_val = make_i64(loop_var_value);
    Reg loop_var_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, loop_var_reg, loop_var_val));
    set_register_type(loop_var_reg, int_type);
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, task_context_reg, loop_var_reg, 1));
    
    // Bind the loop variable in the current scope
    if (!task.loopVar.empty()) {
        bind_variable(task.loopVar, loop_var_reg);
    }
    
    // Set channel index in context (field 2)
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, task_context_reg, channel_reg, 2));
    
    // Load current shared counter value and set it in context (field 3)
    Reg current_counter_reg = allocate_register();
    // Load current shared counter from global storage
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, current_counter_reg, 
                              make_i64(0)));
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, task_context_reg, current_counter_reg, 3));
    
    // Instead of copying task function instructions, store the task function name
    // The scheduler will call the task function directly from the FunctionRegistry
    if (!task.task_function_name.empty()) {
        auto& func_registry = LIR::FunctionRegistry::getInstance();
        if (func_registry.hasFunction(task.task_function_name)) {
            
            // Store the task function name in the task context for the scheduler to call
            Reg func_name_reg = allocate_register();
            auto string_type = std::make_shared<::Type>(::TypeTag::String);
            Backend::Value func_name_val = BOX_PTR(lm_box_string(task.task_function_name.c_str()));
            emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::Ptr, func_name_reg, func_name_val));
            set_register_type(func_name_reg, string_type);
            
            // Store the function name in task context field 4 (after task_id, loop_var, channel, shared_counter)
            emit_instruction(LIR_Inst(LIR_Op::TaskSetField, UINT32_MAX, task_context_reg, func_name_reg, 4));
            
        } else {
           // std::cout << "[ERROR] Task function '" << task.task_function_name << "' not found in FunctionRegistry" << std::endl;
        }
    } else {
       // std::cout << "[ERROR] No task function name for task " << task_id << std::endl;
    }
}


void Generator::emit_worker_stmt(LM::Frontend::AST::WorkerStatement& stmt) {
    // Workers are handled during the lowering phase, similar to tasks
    // This function should not be called during normal statement emission
   // std::cout << "[DEBUG] Worker statement encountered during emission - should be handled in lowering phase" << std::endl;
}


void Generator::lower_task_body(LM::Frontend::AST::TaskStatement& stmt) {
    // Create separate LIR function for this task body
    std::string task_func_name = "_task_" + std::to_string(reinterpret_cast<uintptr_t>(&stmt));
    
    // Task functions use the canonical task_id, loop_var, channel layout.
    uint32_t param_count = 3;
    
    auto func = std::make_unique<LIR_Function>(task_func_name, param_count);
    
    // Save current context
    auto saved_function = std::move(current_function_);
    auto saved_regions = std::move(generator_region_stack_);
    auto saved_dirty_regions = std::move(generator_dirty_regs_);
    uint32_t saved_region_counter = generator_region_counter_;
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    auto saved_next_register = next_register_;
    auto saved_scope_stack = std::move(scope_stack_);
    auto saved_register_types = std::move(register_types_);
    auto saved_cfg_context = cfg_context_;
    auto saved_next_label = next_label_;
    auto saved_loop_stack = std::move(loop_stack_);
    
    // Set up function context
    current_function_ = std::move(func);
    next_register_ = param_count;  // Start after all parameters
    next_label_ = 0;
    loop_stack_.clear();
    cfg_context_ = CFGContext();
    scope_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    
    // Enter function scope
    enter_scope();
    
    // Bind task parameters to registers
    bind_variable("_task_id", static_cast<Reg>(0));
    bind_variable("_loop_var", static_cast<Reg>(1));
    bind_variable("_channel", static_cast<Reg>(2));
    
    // Bind loop variable name if specified
    if (!stmt.loopVar.empty()) {
        bind_variable(stmt.loopVar, static_cast<Reg>(1));
    }
    
    // Bind channel variable if specified
    if (!stmt.channel_param.empty()) {
        Reg channel_reg = 2;
        bind_variable(stmt.channel_param, channel_reg);
        auto channel_type = std::make_shared<::Type>(::TypeTag::Channel);
        set_register_type(channel_reg, channel_type);
    }
    
    // Emit task body from AST
    if (stmt.body) {
        emit_stmt(*stmt.body);
    }
    
    // Ensure function has a return instruction
    if (current_function_->instructions.empty() || 
        !current_function_->instructions.back().isReturn()) {
        // Implicit return of 0 if no explicit return
        Reg return_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value zero_val = make_i64(0);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, return_reg, make_i64(0)));
        emit_instruction(LIR_Inst(LIR_Op::Ret, return_reg, 0, 0));
    }
    
    exit_scope();
    
    // Register the task function with the FunctionRegistry instead of storing locally
    resolve_linear_labels(current_function_.get());
    declare_external_ownership_captures();
    auto& func_registry = LIR::FunctionRegistry::getInstance();
    func_registry.registerFunction(task_func_name, std::move(current_function_));
    
    // Store the task function name for later reference
    stmt.task_function_name = task_func_name;

    // Restore context
    current_function_ = std::move(saved_function);
    generator_region_stack_ = std::move(saved_regions);
    generator_dirty_regs_ = std::move(saved_dirty_regions);
    generator_region_counter_ = saved_region_counter;
    next_register_ = saved_next_register;
    scope_stack_ = std::move(saved_scope_stack);
    register_types_ = std::move(saved_register_types);
    cfg_context_ = saved_cfg_context;
    next_label_ = saved_next_label;
    loop_stack_ = std::move(saved_loop_stack);
}


void Generator::lower_worker_body(LM::Frontend::AST::WorkerStatement& stmt) {
    // Create separate LIR function for this worker body
    std::string worker_func_name = "_worker_" + std::to_string(reinterpret_cast<uintptr_t>(&stmt));
    auto func = std::make_unique<LIR_Function>(worker_func_name, 4); // task_id, loop_var, channel, shared_counter
    
    // Save current context
    auto saved_function = std::move(current_function_);
    auto saved_regions = std::move(generator_region_stack_);
    auto saved_dirty_regions = std::move(generator_dirty_regs_);
    uint32_t saved_region_counter = generator_region_counter_;
    generator_region_stack_.clear();
    generator_dirty_regs_.clear();
    generator_region_counter_ = 0;
    auto saved_next_register = next_register_;
    auto saved_scope_stack = std::move(scope_stack_);
    auto saved_register_types = std::move(register_types_);
    auto saved_cfg_context = cfg_context_;
    auto saved_next_label = next_label_;
    auto saved_loop_stack = std::move(loop_stack_);
    
    // Set up function context
    current_function_ = std::move(func);
    next_register_ = 4;  // Start after parameters
    next_label_ = 0;
    loop_stack_.clear();
    cfg_context_ = CFGContext();
    scope_stack_.clear();
    register_types_.clear();
    register_abi_types_.clear();
    register_language_types_.clear();
    
    // Enter function scope
    enter_scope();
    
    // Bind worker parameters to registers
    bind_variable("_task_id", static_cast<Reg>(0));
    bind_variable("_loop_var", static_cast<Reg>(1));
    bind_variable("_channel", static_cast<Reg>(2));
    bind_variable("_shared_counter", static_cast<Reg>(3));
    
   
    // Bind worker parameter name if specified
    if (!stmt.paramName.empty()) {
        bind_variable(stmt.paramName, static_cast<Reg>(1)); // Use loop_var register for worker parameter
    }
    
    // Bind channel variable if specified
    if (!stmt.channel_param.empty()) {
        Reg channel_reg = 2;
        bind_variable(stmt.channel_param, channel_reg);
        auto channel_type = std::make_shared<::Type>(::TypeTag::Channel);
        set_register_type(channel_reg, channel_type);
    }
    
    // Bind iterable if available for iteration
    if (stmt.iterable) {

        // For now, bind the iterable to a special variable that the worker can access
        // In a full implementation, this would involve proper iteration setup
        bind_variable("_iterable", static_cast<Reg>(1));
    }
    
    // Emit worker body from AST
    if (stmt.body) {
       // std::cout << "[DEBUG] Emitting worker body with " << stmt.body->statements.size() << " statements" << std::endl;
        emit_stmt(*stmt.body);
       // std::cout << "[DEBUG] Worker body emitted, function has " << current_function_->instructions.size() << " instructions" << std::endl;
    }
    
    // Ensure function has a return instruction
    if (current_function_->instructions.empty() || 
        !current_function_->instructions.back().isReturn()) {
        // Implicit return of 0 if no explicit return
        Reg return_reg = allocate_register();
        auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
        Backend::Value zero_val = make_i64(0);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, return_reg, make_i64(0)));
        emit_instruction(LIR_Inst(LIR_Op::Ret, return_reg, 0, 0));
    }
    
    exit_scope();
    
    // Register the worker function with the FunctionRegistry
    resolve_linear_labels(current_function_.get());
    declare_external_ownership_captures();
    auto& func_registry = LIR::FunctionRegistry::getInstance();
    func_registry.registerFunction(worker_func_name, std::move(current_function_));
    
    // Store the worker function name for later reference
    stmt.worker_function_name = worker_func_name;
    
   // std::cout << "[DEBUG] Worker function '" << worker_func_name << "' registered with FunctionRegistry" << std::endl;
    
    // Restore context
    current_function_ = std::move(saved_function);
    generator_region_stack_ = std::move(saved_regions);
    generator_dirty_regs_ = std::move(saved_dirty_regions);
    generator_region_counter_ = saved_region_counter;
    next_register_ = saved_next_register;
    scope_stack_ = std::move(saved_scope_stack);
    register_types_ = std::move(saved_register_types);
    cfg_context_ = saved_cfg_context;
    next_label_ = saved_next_label;
    loop_stack_ = std::move(saved_loop_stack);
}

// Error and Result type expression handlers - Unified Type? system

void Generator::find_accessed_variables_in_concurrent(LM::Frontend::AST::ConcurrentStatement& stmt, std::set<std::string>& accessed_variables) {
   // std::cout << "[DEBUG] find_accessed_variables_in_concurrent started" << std::endl;
    if (stmt.body) {
       // std::cout << "[DEBUG] Statement has body with " << stmt.body->statements.size() << " statements" << std::endl;
        find_accessed_variables_recursive(stmt.body->statements, accessed_variables);
       // std::cout << "[DEBUG] find_accessed_variables_recursive completed" << std::endl;
    }
   // std::cout << "[DEBUG] find_accessed_variables_in_concurrent completed" << std::endl;
}


void Generator::find_accessed_variables_recursive(const std::vector<std::shared_ptr<LM::Frontend::AST::Statement>>& statements, std::set<std::string>& accessed_variables) {
    static int recursion_depth = 0;
    recursion_depth++;
   // std::cout << "[DEBUG] find_accessed_variables_recursive started with " << statements.size() << " statements, depth: " << recursion_depth << std::endl;
    
    if (recursion_depth > 10) {
       // std::cout << "[DEBUG] RECURSION DEPTH TOO HIGH, ABORTING" << std::endl;
        recursion_depth--;
        return;
    }
    
    for (const auto& stmt : statements) {
       // std::cout << "[DEBUG] Processing statement type: " << typeid(*stmt.get()).name() << std::endl;
        if (auto task_stmt = dynamic_cast<LM::Frontend::AST::TaskStatement*>(stmt.get())) {
           // std::cout << "[DEBUG] Found TaskStatement" << std::endl;
            if (task_stmt->body) {
                find_accessed_variables_recursive(task_stmt->body->statements, accessed_variables);
            }
        } else if (auto expr_stmt = dynamic_cast<LM::Frontend::AST::ExprStatement*>(stmt.get())) {
           // std::cout << "[DEBUG] Found ExprStatement" << std::endl;
            if (expr_stmt->expression) {
                find_accessed_variables_in_expr(*expr_stmt->expression, accessed_variables);
            }
        } else if (auto block_stmt = dynamic_cast<LM::Frontend::AST::BlockStatement*>(stmt.get())) {
           // std::cout << "[DEBUG] Found BlockStatement" << std::endl;
            find_accessed_variables_recursive(block_stmt->statements, accessed_variables);
        } else if (auto return_stmt = dynamic_cast<LM::Frontend::AST::ReturnStatement*>(stmt.get())) {
            if (return_stmt->value) {
                find_accessed_variables_in_expr(*return_stmt->value, accessed_variables);
            }
        } else if (auto if_stmt = dynamic_cast<LM::Frontend::AST::IfStatement*>(stmt.get())) {
            if (if_stmt->condition) find_accessed_variables_in_expr(*if_stmt->condition, accessed_variables);
            if (if_stmt->thenBranch) {
                if (auto then_block = dynamic_cast<LM::Frontend::AST::BlockStatement*>(if_stmt->thenBranch.get())) {
                    find_accessed_variables_recursive(then_block->statements, accessed_variables);
                }
            }
            if (if_stmt->elseBranch) {
                if (auto else_block = dynamic_cast<LM::Frontend::AST::BlockStatement*>(if_stmt->elseBranch.get())) {
                    find_accessed_variables_recursive(else_block->statements, accessed_variables);
                }
            }
        } else if (auto while_stmt = dynamic_cast<LM::Frontend::AST::WhileStatement*>(stmt.get())) {
            if (while_stmt->condition) find_accessed_variables_in_expr(*while_stmt->condition, accessed_variables);
            if (while_stmt->body) {
                if (auto block = dynamic_cast<LM::Frontend::AST::BlockStatement*>(while_stmt->body.get())) {
                    find_accessed_variables_recursive(block->statements, accessed_variables);
                }
            }
        } else if (auto for_stmt = dynamic_cast<LM::Frontend::AST::ForStatement*>(stmt.get())) {
            if (for_stmt->condition) find_accessed_variables_in_expr(*for_stmt->condition, accessed_variables);
            if (for_stmt->increment) find_accessed_variables_in_expr(*for_stmt->increment, accessed_variables);
            if (for_stmt->body) {
                if (auto block = dynamic_cast<LM::Frontend::AST::BlockStatement*>(for_stmt->body.get())) {
                    find_accessed_variables_recursive(block->statements, accessed_variables);
                }
            }
        } else if (auto iter_stmt = dynamic_cast<LM::Frontend::AST::IterStatement*>(stmt.get())) {
            if (iter_stmt->iterable) find_accessed_variables_in_expr(*iter_stmt->iterable, accessed_variables);
            if (iter_stmt->body) {
                if (auto block = dynamic_cast<LM::Frontend::AST::BlockStatement*>(iter_stmt->body.get())) {
                    find_accessed_variables_recursive(block->statements, accessed_variables);
                }
            }
        } else if (auto var_stmt = dynamic_cast<LM::Frontend::AST::VarDeclaration*>(stmt.get())) {
            if (var_stmt->initializer) find_accessed_variables_in_expr(*var_stmt->initializer, accessed_variables);
        } else {
           // std::cout << "[DEBUG] Statement type not handled: " << typeid(*stmt.get()).name() << std::endl;
        }
        // Add other statement types as needed
    }
    
   // std::cout << "[DEBUG] find_accessed_variables_recursive completed, depth: " << recursion_depth << std::endl;
    recursion_depth--;
}


void Generator::find_accessed_variables_in_expr(const LM::Frontend::AST::Expression& expr, std::set<std::string>& accessed_variables) {
    if (auto var_expr = dynamic_cast<const LM::Frontend::AST::VariableExpr*>(&expr)) {
        // Check if this variable is defined in the current scope or outer scope
        // For now, we'll capture all variable expressions
        accessed_variables.insert(var_expr->name);
    } else if (dynamic_cast<const LM::Frontend::AST::ThisExpr*>(&expr)) {
        accessed_variables.insert("self");
        accessed_variables.insert("this");
    } else if (auto member_expr = dynamic_cast<const LM::Frontend::AST::MemberExpr*>(&expr)) {
        if (member_expr->object) find_accessed_variables_in_expr(*member_expr->object, accessed_variables);
    } else if (auto index_expr = dynamic_cast<const LM::Frontend::AST::IndexExpr*>(&expr)) {
        if (index_expr->object) find_accessed_variables_in_expr(*index_expr->object, accessed_variables);
        if (index_expr->index) find_accessed_variables_in_expr(*index_expr->index, accessed_variables);
    } else if (auto unary_expr = dynamic_cast<const LM::Frontend::AST::UnaryExpr*>(&expr)) {
        if (unary_expr->right) find_accessed_variables_in_expr(*unary_expr->right, accessed_variables);
    } else if (auto cast_expr = dynamic_cast<const LM::Frontend::AST::CastExpr*>(&expr)) {
        if (cast_expr->expression) find_accessed_variables_in_expr(*cast_expr->expression, accessed_variables);
    } else if (auto list_expr = dynamic_cast<const LM::Frontend::AST::ListExpr*>(&expr)) {
        for (const auto& elem : list_expr->elements) if (elem) find_accessed_variables_in_expr(*elem, accessed_variables);
    } else if (auto tuple_expr = dynamic_cast<const LM::Frontend::AST::TupleExpr*>(&expr)) {
        for (const auto& elem : tuple_expr->elements) if (elem) find_accessed_variables_in_expr(*elem, accessed_variables);
    } else if (auto dict_expr = dynamic_cast<const LM::Frontend::AST::DictExpr*>(&expr)) {
        for (const auto& [k, v] : dict_expr->entries) {
            if (k) find_accessed_variables_in_expr(*k, accessed_variables);
            if (v) find_accessed_variables_in_expr(*v, accessed_variables);
        }
    } else if (auto assign_expr = dynamic_cast<const LM::Frontend::AST::AssignExpr*>(&expr)) {
        // Capture both the target variable and the right-hand side expression
        if (!assign_expr->name.empty()) accessed_variables.insert(assign_expr->name);
        if (assign_expr->object) find_accessed_variables_in_expr(*assign_expr->object, accessed_variables);
        if (assign_expr->value) {
            find_accessed_variables_in_expr(*assign_expr->value, accessed_variables);
        }
    } else if (auto binary_expr = dynamic_cast<const LM::Frontend::AST::BinaryExpr*>(&expr)) {
        if (binary_expr->left) {
            find_accessed_variables_in_expr(*binary_expr->left, accessed_variables);
        }
        if (binary_expr->right) {
            find_accessed_variables_in_expr(*binary_expr->right, accessed_variables);
        }
    } else if (auto call_expr = dynamic_cast<const LM::Frontend::AST::CallExpr*>(&expr)) {
        if (call_expr->callee) {
            find_accessed_variables_in_expr(*call_expr->callee, accessed_variables);
        }
        for (const auto& arg : call_expr->arguments) {
            if (arg) {
                find_accessed_variables_in_expr(*arg, accessed_variables);
            }
        }
    } else if (auto closure_call = dynamic_cast<const LM::Frontend::AST::CallClosureExpr*>(&expr)) {
        if (closure_call->closure) find_accessed_variables_in_expr(*closure_call->closure, accessed_variables);
        for (const auto& arg : closure_call->arguments) if (arg) find_accessed_variables_in_expr(*arg, accessed_variables);
    } else if (auto grouping_expr = dynamic_cast<const LM::Frontend::AST::GroupingExpr*>(&expr)) {
        if (grouping_expr->expression) find_accessed_variables_in_expr(*grouping_expr->expression, accessed_variables);
    } else if (auto interp_expr = dynamic_cast<const LM::Frontend::AST::InterpolatedStringExpr*>(&expr)) {
        for (const auto& part : interp_expr->parts) {
            if (std::holds_alternative<std::shared_ptr<LM::Frontend::AST::Expression>>(part)) {
                auto expr_part = std::get<std::shared_ptr<LM::Frontend::AST::Expression>>(part);
                if (expr_part) {
                    find_accessed_variables_in_expr(*expr_part, accessed_variables);
                }
            }
        }
    }
}


void Generator::emit_concurrent_worker_init(LM::Frontend::AST::WorkerStatement& worker, size_t worker_id, Reg scheduler_reg, Reg channel_reg) {
    auto int_type = std::make_shared<::Type>(::TypeTag::Int64);
    
    // Create worker context for scheduler
    Reg worker_context_reg = allocate_register();
    emit_instruction(LIR_Inst(LIR_Op::TaskContextAlloc, worker_context_reg, 0, 0));
    
    // Set worker ID
    Reg worker_id_reg = allocate_register();
    Backend::Value worker_id_val = make_i64(worker_id);
    emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, worker_id_reg, worker_id_val));
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, worker_context_reg, worker_id_reg, 0));
    
    // Set parameter name if specified
    if (!worker.paramName.empty()) {
        Reg param_reg = allocate_register();
        Backend::Value param_val = make_i64(0);
        emit_instruction(LIR_Inst(LIR_Op::LoadConst, Type::I64, param_reg, param_val));
        emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, worker_context_reg, param_reg, 1));
    }
    
    // Set channel register
    emit_instruction(LIR_Inst(LIR_Op::TaskSetField, Type::Void, UINT32_MAX, worker_context_reg, channel_reg, 2));
    
    // Add worker to scheduler
    emit_instruction(LIR_Inst(LIR_Op::SchedulerAddTask, Type::Void, UINT32_MAX, scheduler_reg, worker_context_reg, 0));
    
}

// Frame system visibility helper

} // namespace LIR
} // namespace LM

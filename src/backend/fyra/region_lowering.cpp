#include "region_lowering.hh"
#include "memory/aot_value_kind.hh"
#include "ir/Module.h"
#include "ir/Instruction.h"
#include "ir/Use.h"
#include "ir/Constant.h"
#include "ir/PhiNode.h"
#include "transforms/CFGBuilder.h"
#include <algorithm>
#include <cstdlib>
#include <unordered_set>
#include <iostream>
#include <unordered_map>
#include <map>
#include <vector>
#include <functional>

namespace LM::Backend::Fyra {
// CFG edges come from the FIRST terminator in a block (matching CFGBuilder).
// Some passes temporarily append instructions past the terminator, so the
// last instruction is not a reliable terminator.
static ir::Instruction* first_terminator(ir::BasicBlock* block) {
    if (!block) return nullptr;
    for (auto& inst : block->getInstructions()) {
        if (!inst) continue;
        const auto op = inst->getOpcode();
        if (op == ir::Instruction::Jmp || op == ir::Instruction::Br ||
            op == ir::Instruction::Jnz || op == ir::Instruction::Jz ||
            op == ir::Instruction::Hlt || op == ir::Instruction::Ret)
            return inst.get();
    }
    return nullptr;
}
void lower_region_ownership(ir::Module& module, const std::unordered_map<std::string, uint64_t>& candidates) {
    auto region_free = candidates;
    // Telemetry accumulators (reported when LYMAR_REPORT_ELISION=1).
    std::unordered_set<std::string> region_safe_functions;
    std::unordered_set<std::string> frame_root_safe_functions;
    size_t region_elided_enter = 0, region_elided_exit = 0;
    size_t frame_root_elided_begin = 0, frame_root_elided_add = 0, frame_root_elided_end = 0;
    std::unordered_map<std::string, std::string> region_blocker;
    std::unordered_map<std::string, std::string> frame_root_blocker;
    // Indirect callers may reach any address-taken definition. Keep their
    // callable boundary even when the callee itself allocates nothing.
    for (auto& function : module.getFunctions()) {
        for (auto& block : function->getBasicBlocks()) {
            for (auto& instruction : block->getInstructions()) {
                size_t index = 0;
                for (auto& operand : instruction->getOperands()) {
                    auto* target = dynamic_cast<ir::Function*>(operand->get());
                    if (target && (instruction->getOpcode() != ir::Instruction::Call || index != 0))
                        region_free.erase(target->getName());
                    ++index;
                }
            }
        }
    }
    auto ctx = module.getContextShared();
    auto i64 = ctx->getIntegerType(64);
    auto void_type = ctx->getVoidType();
    auto zero = ctx->getConstantInt(i64, 0);
    std::unordered_map<std::string, ir::Function*> helpers;
    auto declare = [&](const std::string& name, size_t argc, ir::Type* result, ir::Type* argument_type = nullptr) {
        auto* fn = module.getFunction(name);
        if (!fn) {
            auto created = std::make_unique<ir::Function>(result, name, &module);
            fn = created.get();
            for (size_t i = 0; i < argc; ++i)
                fn->addParameter(std::make_unique<ir::Parameter>(argument_type ? argument_type : i64, "a" + std::to_string(i)));
            module.addFunction(std::move(created));
        }
        helpers[name] = fn;
    };
    declare("lymar_aot_library_open",1,i64);
    declare("lymar_aot_library_symbol",2,i64);
    declare("lymar_aot_library_close",1,void_type);
    declare("lymar_aot_foreign_call",5,i64);
    declare("lymar_aot_foreign_call_list",5,i64);
    declare("lymar_aot_callback_create",3,i64);
    declare("lymar_aot_callback_pointer",1,i64);
    declare("lymar_aot_callback_destroy",1,void_type);
    declare("lymar_aot_ffi_register",5,void_type);
    declare("lymar_aot_gpu_register",11,void_type);
    declare("lymar_aot_gpu_thread_id",0,i64);
    declare("lymar_aot_gpu_local_id",0,i64);
    declare("lymar_aot_gpu_group_id",0,i64);
    declare("lymar_aot_gpu_num_groups",0,i64);
    declare("lymar_aot_gpu_sync",1,i64);
    declare("lymar_aot_gpu_set_mesh_counts",2,i64);
    declare("lymar_aot_gpu_dispatch",5,i64);
    declare("lymar_aot_ffi_list_size",1,i64);
    declare("lymar_aot_ffi_list_integer",1,i64);
    declare("lymar_aot_ffi_list_item",2,i64);
    declare("lymar_aot_ffi_infer_type",1,i64);
    declare("lymar_aot_frame_field_address", 2, i64);
    declare("lymar_aot_frame_get_field", 2, i64);
    declare("lymar_aot_frame_set_field", 3, void_type);
    declare("lymar_aot_frame_matches", 3, i64);
    declare("lymar_aot_atomic_load", 2, i64);
    declare("lymar_aot_atomic_store", 3, void_type);
    declare("lymar_aot_atomic_update", 4, void_type);
    declare("lymar_aot_builtin_arity_error", 0, void_type);
    declare("lymar_aot_ref_create", 2, i64);
    declare("lymar_aot_ref_create_checked", 2, i64);
    declare("lymar_aot_nil", 0, i64);
    declare("lymar_aot_peak_rss_kb", 0, i64);
    declare("lymar_aot_clock_ns", 0, i64);
    declare("lymar_aot_live_allocations", 0, i64);
    declare("lymar_aot_print_float", 1, void_type, ctx->getDoubleType());
    declare("lymar_aot_scalar_to_string", 1, i64);
    declare("lymar_aot_bool_to_string", 1, i64);
    declare("lymar_aot_format_argument", 1, i64);
    declare("lymar_aot_print_value", 1, void_type);
    declare("lymar_aot_mark_dictionary", 1, i64);
    declare("lymar_aot_float_to_string", 1, i64, ctx->getDoubleType());
    declare("lymar_aot_float_bits_to_string", 1, i64);
    declare("lymar_aot_tuple_length", 1, i64);
    declare("lymar_aot_probe_kind", 1, i64);
    declare("lymar_aot_string_hash", 1, i64);
    declare("lymar_aot_list_slice", 3, i64);
    declare("lymar_aot_substring", 3, i64);
    declare("lymar_aot_str_clear_exclusive", 1, void_type);
    declare("lymar_aot_string_case", 2, i64);
    declare("lymar_aot_string_trim", 1, i64);
    declare("lymar_aot_input", 1, i64);
    declare("lymar_aot_box_float", 1, i64, ctx->getDoubleType());
    declare("lymar_aot_to_float", 1, ctx->getDoubleType());
    declare("lymar_aot_to_integer", 1, i64);
    declare("lymar_aot_float_to_integer", 1, i64, ctx->getDoubleType());
    declare("lymar_aot_to_boolean", 1, i64);
    declare("lymar_aot_value_equal", 2, i64);
    declare("lymar_aot_str_eq_hdr", 2, i64);
    declare("lymar_aot_numeric_compare", 2, i64);
    declare("lymar_aot_length", 1, i64);
    declare("lymar_aot_numeric_binary", 3, i64);
    declare("lymar_aot_bitwise", 3, i64);
    declare("lymar_aot_is_print_object", 1, i64);
    declare("lymar_aot_is_nil", 1, i64);
    declare("lymar_aot_is_object", 1, i64);
    declare("lymar_aot_string_receiver", 1, i64);
    declare("lymar_aot_callable_receiver", 1, i64);
    declare("lymar_aot_string_name_eq", 3, i64);
    declare("lymar_aot_string_index", 1, i64);
    declare("lymar_aot_print_integer", 1, void_type);
    declare("lymar_aot_dbg_lidx", 2, void_type);
    declare("lymar_aot_copy_constant", 2, i64);
    declare("lymar_aot_share_constant", 2, i64);
    declare("lymar_aot_ref_resolve", 2, i64);
    declare("lymar_aot_ref_move", 3, i64);
    declare("lymar_aot_ref_release", 1, void_type);
    declare("lymar_aot_ref_release_nullable", 1, void_type);
    declare("lymar_aot_consume", 1, void_type);
    declare("lymar_aot_call_enter", 0, i64);
    declare("lymar_aot_call_leave", 0, void_type);
    declare("lymar_aot_param_push", 1, void_type);
    declare("lymar_aot_param_pop", 1, i64);
    declare("lymar_aot_edge", 2, void_type);
    declare("lymar_aot_pin", 2, void_type);
    declare("lymar_aot_frame_root_begin", 0, void_type);
    declare("lymar_aot_frame_root_add", 1, void_type);
    declare("lymar_aot_frame_root_end", 0, void_type);
    declare("lymar_aot_frame_slot_clear", 1, void_type);
    declare("lymar_aot_global_edge", 2, void_type);
    declare("lymar_aot_list_append", 2, void_type);
    declare("lymar_aot_list_append_tagged", 2, void_type);
    declare("lymar_aot_list_pop", 1, i64);
    declare("lymar_aot_list_raw_ptr", 1, i64);
    declare("lymar_aot_list_raw_len", 1, i64);
    declare("lymar_aot_list_bulk_fill_i64", 3, void_type);
    {
        // Mixed signature (i64 list, f64 element): declare() only supports a
        // uniform argument type, so this one is spelled out.
        auto* fn = module.getFunction("lymar_aot_list_append_f64");
        if (!fn) {
            auto created = std::make_unique<ir::Function>(void_type, "lymar_aot_list_append_f64", &module);
            fn = created.get();
            fn->addParameter(std::make_unique<ir::Parameter>(i64, "a0"));
            fn->addParameter(std::make_unique<ir::Parameter>(ctx->getDoubleType(), "a1"));
            module.addFunction(std::move(created));
        }
        helpers["lymar_aot_list_append_f64"] = fn;
    }
    declare("lymar_aot_list_elem_decode", 2, i64);
    declare("lymar_aot_list_elem_encode", 2, i64);
    declare("lymar_aot_list_elem_store", 3, void_type);
    declare("lymar_aot_list_set_element_kind", 2, void_type);
    declare("lymar_aot_dict_grow", 1, void_type);
    declare("lymar_aot_alloc", 1, i64);
    declare("lymar_aot_free", 1, void_type);
    declare("lymar_aot_memory_load", 2, i64);
    declare("lymar_aot_memory_store", 3, void_type);
    declare("lymar_aot_raw_alloc", 1, i64);
    declare("lymar_aot_raw_free", 1, void_type);
    declare("lymar_aot_raw_resize", 2, i64);
    declare("lymar_aot_raw_copy_checked", 3, void_type);
    declare("lymar_aot_raw_fill_checked", 3, void_type);
    declare("lymar_aot_raw_compare_checked", 3, i64);
    declare("lymar_aot_channel_length", 1, i64);
    declare("lymar_aot_assert",2,void_type);
    declare("lymar_aot_channel_new",0,i64);
    declare("lymar_aot_channel_init",3,i64);
    declare("lymar_aot_channel_drain",3,i64);
    declare("lymar_aot_channel_count",2,i64);
    declare("lymar_aot_channel_push",2,void_type);
    declare("lymar_aot_channel_offer",2,i64);
    declare("lymar_aot_channel_pop",1,i64);
    declare("lymar_aot_channel_recv",1,i64);
    declare("lymar_aot_channel_has_data",1,i64);
    declare("lymar_aot_channel_close",1,void_type);
    declare("lymar_aot_strip_acquire",3,i64);
    declare("lymar_aot_strip_release",2,void_type);
    declare("lymar_aot_lease_close",2,void_type);
    declare("lymar_aot_scheduler_new",3,i64);
    declare("lymar_aot_scheduler_order",4,void_type);
    declare("lymar_aot_scheduler_run",1,void_type);
    declare("lymar_aot_resize", 2, i64);
    declare("lymar_aot_copy", 3, void_type);
    declare("lymar_aot_raw_copy", 3, void_type);
    declare("lymar_aot_raw_fill", 3, void_type);
    declare("lymar_aot_raw_compare", 3, i64);
    declare("lymar_aot_region_current", 0, i64);
    declare("lymar_aot_region_enter", 1, void_type);
    declare("lymar_aot_region_exit", 1, void_type);
    declare("lymar_aot_region_move", 3, void_type);
    declare("lymar_aot_region_mark", 0, i64);
    declare("lymar_aot_region_rewind", 1, void_type);
    declare("lymar_aot_region_exit_scratch", 1, void_type);
    declare("lymar_aot_finalize", 1, void_type);
    declare("lymar_aot_set_finalizer", 2, void_type);
    declare("lymar_aot_exit", 1, void_type);
    declare("lymar_aot_union_is_error", 1, i64);
    declare("lymar_aot_union_unwrap", 1, i64);
    declare("lymar_aot_resource_create", 2, i64);
    declare("lymar_aot_resource_call", 4, i64);
    declare("lymar_aot_resource_str_arg", 3, i64);
    declare("lymar_aot_env_get_result", 2, i64);
    declare("lymar_aot_make_env_list", 1, i64);
    declare("lymar_aot_resource_destroy", 1, void_type);
    declare("lymar_aot_tag_int", 1, i64);
    declare("lymar_aot_untag_int", 1, i64);
    declare("lymar_aot_untag_at", 1, i64);
    declare("lymar_aot_box_i64", 1, i64);
    declare("lymar_aot_tag_bool", 1, i64);
    declare("lymar_aot_untag_bool", 1, i64);
    declare("lymar_aot_tag_pointer", 1, i64);
    declare("lymar_aot_untag_ptr", 1, i64);
    const std::unordered_map<std::string, std::string> memory_helpers{
        {"memory.alloc", "lymar_aot_alloc"}, {"memory.free", "lymar_aot_free"},
        {"memory.resize", "lymar_aot_resize"}, {"memory.copy", "lymar_aot_copy"},
        {"memory.fill", "lymar_aot_raw_fill"}, {"memory.compare", "lymar_aot_raw_compare"},
        {"process.exit", "lymar_aot_exit"}};

    // Functions reachable from task entries get worker-failure checks that
    // call lymar_aot_call_abort, which pops the innermost invocation frame —
    // they must keep call_enter/call_leave even when they stage no params.
    std::unordered_set<ir::Function*> task_reachable;
    {
        std::vector<ir::Function*> pending;
        auto root = [&](ir::Function* function) {
            if (function && !function->getBasicBlocks().empty() && task_reachable.insert(function).second)
                pending.push_back(function);
        };
        for (auto& owner : module.getFunctions())
            if (owner->getName().starts_with("__lymar_task_entry_")) root(owner.get());
        for (size_t index = 0; index < pending.size(); ++index)
            for (auto& block : pending[index]->getBasicBlocks())
                for (auto& instruction : block->getInstructions())
                    for (auto& operand : instruction->getOperands())
                        if (auto* target = dynamic_cast<ir::Function*>(operand->get()); target && !target->getBasicBlocks().empty() && task_reachable.insert(target).second)
                            pending.push_back(target);
    }

    for (auto& fn : module.getFunctions()) {
        if (fn->getBasicBlocks().empty()) continue;
        if (fn->getName() == "fyrA_service_dispatch" || fn->getName() == "fyrA_fs_dispatch" || fn->getName() == "fyra_mkdir_p") {
            // Synthetic runtime capability trampolines do not participate in
            // region memory tracking; lowering only replaces extern calls with
            // direct helper calls.
            for (auto& owner : fn->getBasicBlocks()) {
                auto* block = owner.get();
                for (auto it = block->getInstructions().begin(); it != block->getInstructions().end(); ++it) {
                    auto* inst = it->get();
                    auto* external = dynamic_cast<ir::ExternCallInstruction*>(inst);
                    if (!external) continue;
                    auto target = memory_helpers.find(external->getCapability());
                    auto name = target != memory_helpers.end() ? target->second : external->getCapability();
                    if (name.starts_with("lymar.aot."))
                        for (auto& c : name) if (c == '.') c = '_';
                    if (target != memory_helpers.end() || name.starts_with("lymar_aot_")) {
                        std::vector<ir::Value*> args{helpers.at(name)};
                        for (auto& operand : external->getOperands()) args.push_back(operand->get());
                        auto call = std::make_unique<ir::Instruction>(helpers.at(name)->getReturnType(), ir::Instruction::Call, args, block);
                        call->setName(external->getName());
                        external->replaceAllUsesWith(call.get());
                        *it = std::move(call);
                    }
                }
            }
            continue;
        }
        if (region_free.count(fn->getName())) {
            // External capability normalization is executable lowering, not
            // memory bookkeeping.
            for (auto& owner : fn->getBasicBlocks()) {
                auto* block = owner.get();
                for (auto it = block->getInstructions().begin(); it != block->getInstructions().end();) {
                    auto* inst = it->get();
                    auto* external = dynamic_cast<ir::ExternCallInstruction*>(inst);
                    if (!external) { ++it; continue; }
                    auto name = external->getCapability();
                    if (name.starts_with("lymar.aot."))
                        for (auto& c : name) if (c == '.') c = '_';
                    auto helper = helpers.find(name);
                    if (helper == helpers.end()) throw std::runtime_error("Unlowered scalar capability: " + name);
                    std::vector<ir::Value*> args{helper->second};
                    for (auto& operand : inst->getOperands()) args.push_back(operand->get());
                    auto call = std::make_unique<ir::Instruction>(inst->getType(), ir::Instruction::Call, args, block);
                    call->setName(inst->getName());
                    inst->replaceAllUsesWith(call.get());
                    *it = std::move(call);
                    ++it;
                }
            }
            continue;
        }
        size_t meta_counter = 0;
        auto emit = [&](ir::BasicBlock* block, ir::BasicBlock::instr_iterator where,
                        const std::string& name, const std::vector<ir::Value*>& args) {
            std::vector<ir::Value*> operands{helpers.at(name)};
            operands.insert(operands.end(), args.begin(), args.end());
            auto call = std::make_unique<ir::Instruction>(helpers.at(name)->getReturnType(), ir::Instruction::Call, operands, block);
            auto* result = call.get();
            result->setName("region_meta_" + std::to_string(meta_counter++) + "_" + std::to_string(block->getInstructions().size()));
            block->getInstructions().insert(where, std::move(call));
            return result;
        };
        // lymar_aot_frame_slot_clear only writes zero to an i64 frame slot.
        // Emit the store directly to avoid a runtime call and its guard.
        auto emit_slot_clear = [&](ir::BasicBlock* block, ir::BasicBlock::instr_iterator where,
                                   ir::Value* slot) {
            std::vector<ir::Value*> operands{zero, slot};
            auto store = std::make_unique<ir::Instruction>(void_type, ir::Instruction::Store, operands, block);
            store->setName("slot_clear_" + std::to_string(meta_counter++) + "_" + std::to_string(block->getInstructions().size()));
            block->getInstructions().insert(where, std::move(store));
        };
        // Invocation frames exist solely for staged Param/ConstructError
        // payloads (and task-abort unwinding). A function that stages nothing
        // and is not task-reachable can skip call_enter/call_leave entirely.
        bool needs_invocation = task_reachable.count(fn.get()) != 0;
        if (!needs_invocation) {
            for (auto& owner : fn->getBasicBlocks()) {
                for (auto& instruction : owner->getInstructions()) {
                    if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                        // ExternCallInstruction normalizes '_' to '.', so the
                        // capability arrives dotted; restore underscores before
                        // comparing (same normalization the lowering below uses).
                        std::string cap = external->getCapability();
                        if (cap.starts_with("lymar.aot."))
                            for (auto& c : cap) if (c == '.') c = '_';
                        if (cap == "lymar_aot_param_push" || cap == "lymar_aot_param_pop") { needs_invocation = true; break; }
                    }
                    if (instruction->getOpcode() == ir::Instruction::Call && !instruction->getOperands().empty()) {
                        if (auto* target = dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get())) {
                            const auto& tn = target->getName();
                            if (tn == "lymar_aot_param_push" || tn == "lymar_aot_param_pop") { needs_invocation = true; break; }
                        }
                    }
                }
                if (needs_invocation) break;
            }
        }
        auto* entry = fn->getBasicBlocks().front().get();
        auto beginning = entry->getInstructions().begin();
        if (needs_invocation) emit(entry, beginning, "lymar_aot_call_enter", {});
        for (auto& block_owner : fn->getBasicBlocks()) {
            auto* block = block_owner.get();
            for (auto it = block->getInstructions().begin(); it != block->getInstructions().end(); ++it) {

                auto* inst = it->get();
                auto after = std::next(it);
                auto& operands = inst->getOperands();
                if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(inst)) {
                    auto target = memory_helpers.find(external->getCapability());
                    auto name = target != memory_helpers.end() ? target->second : external->getCapability();
                    // Fyra capability constructors normalize underscores to dots.
                    // Private runtime symbols must be restored before direct calls.
                    if (name.starts_with("lymar.aot."))
                        for (auto& c : name) if (c == '.') c = '_';
                    if (target != memory_helpers.end() || name.starts_with("lymar_aot_")) {
                        std::vector<ir::Value*> args{helpers.at(name)};
                        for (auto& operand : operands) args.push_back(operand->get());
                        auto call = std::make_unique<ir::Instruction>(inst->getType(), ir::Instruction::Call, args, block);
                        call->setName(inst->getName());
                        inst->replaceAllUsesWith(call.get());
                        inst = call.get();
                        *it = std::move(call);
                    }
                }
                auto& current_operands = inst->getOperands();
                if (inst->getOpcode() == ir::Instruction::Call && !current_operands.empty()) {
                    auto* callee = dynamic_cast<ir::Function*>(current_operands[0]->get());
                    if (callee && current_operands.size() > 1 &&
                        (callee->getName() == "_builtin_string_byte_at" ||
                         callee->getName() == "_builtin_substring" || callee->getName() == "substring")) {
                        auto* receiver = current_operands[1]->get();
                        auto* checked = emit(block, it, "lymar_aot_string_receiver", {receiver});
                        current_operands[1]->set(checked);
                        for (size_t index = 2; index < current_operands.size(); ++index) {
                            auto* argument = current_operands[index]->get();
                            // Native floats are boxed before integer conversion;
                            // pointer/nil/boolean kinds must not become raw indices.
                            if (argument->getType()->isFloatingPoint()) {
                                argument = emit(block, it, "lymar_aot_box_float", {argument});
                            }
                            auto* converted = emit(block, it, "lymar_aot_string_index", {argument});
                            current_operands[index]->set(converted);
                        }
                    }
                    // Normalize erased arguments at the call boundary, using the
                    // declared IR signature, before the words reach the callee.
                    if (callee) {
                        size_t index = 1;
                        for (auto& parameter : callee->getParameters()) {
                            if (index >= current_operands.size()) break;
                            auto* argument = current_operands[index]->get();
                            if (argument->getType()->isFloatingPoint() && !parameter->getType()->isFloatingPoint()) {
                                auto* boxed = emit(block, it, "lymar_aot_box_float", {argument});
                                current_operands[index]->set(boxed);
                            } else if (!argument->getType()->isFloatingPoint() && parameter->getType()->isFloatingPoint()) {
                                auto* number = emit(block, it, "lymar_aot_to_float", {argument});
                                current_operands[index]->set(number);
                            }
                            ++index;
                        }
                    }
                    if (callee && callee->getName() == "lymar_aot_ref_create") {
                        std::vector<ir::Value*> args{helpers.at("lymar_aot_ref_create_checked"), current_operands[1]->get(),
                            current_operands[2]->get()};
                        auto checked = std::make_unique<ir::Instruction>(inst->getType(), ir::Instruction::Call, args, block);
                        checked->setName(inst->getName());
                        inst->replaceAllUsesWith(checked.get());
                        *it = std::move(checked);
                    }
                } else if (inst->getOpcode() == ir::Instruction::Store || inst->getOpcode() == ir::Instruction::Stored) {
                    // Edge/barrier emission moved to the post-pass below: only stores
                    // that escape the frame/region, publish to shared state, or cross
                    // a proven ownership boundary receive lymar_aot_edge. Local
                    // stack/payload writes are elided here.
                } else if (inst->getOpcode() == ir::Instruction::Ret) {
                    if (!current_operands.empty()) {
                        auto* value = current_operands[0]->get();
                        if (value->getType()->isFloatingPoint() && !fn->getReturnType()->isFloatingPoint()) {
                            auto* boxed = emit(block, it, "lymar_aot_box_float", {value});
                            current_operands[0]->set(boxed);
                        } else if (!value->getType()->isFloatingPoint() && fn->getReturnType()->isFloatingPoint()) {
                            auto* number = emit(block, it, "lymar_aot_to_float", {value});
                            current_operands[0]->set(number);
                        }
                    }
                    if (needs_invocation) emit(block, it, "lymar_aot_call_leave", {});
                }
                // Skip helper calls inserted after this original instruction.
                if (after != block->getInstructions().end()) it = std::prev(after);
                else break;
            }
        }

        // Post-pass: emit lymar_aot_edge only for stores that escape the
        // frame/region, publish to shared state, or cross a proven ownership
        // boundary. Local stack/payload writes (scalar slots, provably-scalar
        // values) are elided. Deferred out of initial store lowering.
        {
            // Begin a frame-root scope at function entry.
            if (!fn->getBasicBlocks().empty()) {
                auto& first_block = *fn->getBasicBlocks().front();
                emit(&first_block, first_block.getInstructions().begin(), "lymar_aot_frame_root_begin", {});
            }
            // Detect loop-body basic blocks so loop-carried slot values are not
            // promoted to the parent region on per-iteration region exit. Such
            // values stay in the scratch region and are freed on rewind/exit.
            std::unordered_set<ir::BasicBlock*> loop_body_blocks;
            {
                // CFG is not materialized yet; build successor/predecessor
                // maps from terminator instructions.
                std::unordered_map<ir::BasicBlock*, std::vector<ir::BasicBlock*>> succ_map, pred_map;
                for (auto& bo : fn->getBasicBlocks()) {
                    std::vector<ir::BasicBlock*> ss;
                    if (auto* term = first_terminator(bo.get())) {
                        if (term->getOpcode() == ir::Instruction::Jmp ||
                            term->getOpcode() == ir::Instruction::Jz ||
                            term->getOpcode() == ir::Instruction::Jnz ||
                            term->getOpcode() == ir::Instruction::Br) {
                            for (auto& op : term->getOperands())
                                if (auto* bb = dynamic_cast<ir::BasicBlock*>(op->get())) ss.push_back(bb);
                        }
                    }
                    succ_map[bo.get()] = ss;
                }
                for (auto& bo : fn->getBasicBlocks())
                    for (auto* s : succ_map[bo.get()]) pred_map[s].push_back(bo.get());
                std::unordered_map<ir::BasicBlock*, int> disc;
                std::unordered_set<ir::BasicBlock*> on_stack;
                int timer = 0;
                std::function<void(ir::BasicBlock*)> dfs = [&](ir::BasicBlock* b) {
                    disc[b] = ++timer;
                    on_stack.insert(b);
                    // Build successors from terminator instruction (CFG not yet materialized).
                    std::vector<ir::BasicBlock*> succs;
                    if (auto* term = first_terminator(b)) {
                        if (term->getOpcode() == ir::Instruction::Jmp ||
                            term->getOpcode() == ir::Instruction::Jz ||
                            term->getOpcode() == ir::Instruction::Jnz ||
                            term->getOpcode() == ir::Instruction::Br) {
                            for (auto& op : term->getOperands()) {
                                if (auto* bb = dynamic_cast<ir::BasicBlock*>(op->get())) succs.push_back(bb);
                            }
                        }
                    }
                    for (ir::BasicBlock* s : succs) {
                        if (disc.find(s) == disc.end()) {
                            dfs(s);
                        } else if (on_stack.count(s)) {
                            // back edge b -> s: natural loop body = blocks
                            // reachable from s AND able to reach b.
                            std::unordered_set<ir::BasicBlock*> fwd;
                            std::vector<ir::BasicBlock*> w; w.push_back(s); fwd.insert(s);
                            while (!w.empty()) { auto* x = w.back(); w.pop_back(); auto it=succ_map.find(x); if (it==succ_map.end()) continue; for (auto* y : it->second) if (!fwd.count(y)) { fwd.insert(y); w.push_back(y); } }
                            std::unordered_set<ir::BasicBlock*> bwd;
                            w.push_back(b); bwd.insert(b);
                            while (!w.empty()) { auto* x = w.back(); w.pop_back(); auto it=pred_map.find(x); if (it==pred_map.end()) continue; for (auto* p : it->second) if (!bwd.count(p)) { bwd.insert(p); w.push_back(p); } }
                            for (auto* blk : fwd) if (bwd.count(blk)) loop_body_blocks.insert(blk);
                        }
                    }
                    on_stack.erase(b);
                };
                if (!fn->getBasicBlocks().empty())
                    dfs(fn->getBasicBlocks().front().get());
            }
            // provably_scalar: returns true only for values that are statically
            // known to never carry a managed reference. Used both for edge
            // elision and for frame-root registration elision below.
            auto provably_scalar = [&](ir::Value* v) -> bool {
                if (dynamic_cast<ir::Function*>(v) || dynamic_cast<ir::GlobalVariable*>(v)) return true;
                if (auto* c = dynamic_cast<ir::ConstantInt*>(v)) {
                    return c->getValue() <= 4096 || (c->getValue() & 7) != 0;
                }
                auto* producer = dynamic_cast<ir::Instruction*>(v);
                if (!producer) return false;
                const auto pop = producer->getOpcode();
                if (pop == ir::Instruction::Ceq || pop == ir::Instruction::Cne ||
                    pop == ir::Instruction::Cslt || pop == ir::Instruction::Csle ||
                    pop == ir::Instruction::Csgt || pop == ir::Instruction::Csge ||
                    pop == ir::Instruction::Cult || pop == ir::Instruction::Cule ||
                    pop == ir::Instruction::Cugt || pop == ir::Instruction::Cuge) {
                    return true;
                }
                if (pop == ir::Instruction::Call && !producer->getOperands().empty()) {
                    if (auto* f = dynamic_cast<ir::Function*>(producer->getOperands()[0]->get())) {
                        const auto& nm = f->getName();
                        if (nm == "lymar_aot_tag_int" || nm == "lymar_aot_tag_bool" ||
                            nm == "lymar_aot_nil" || nm == "lymar_aot_is_nil" ||
                            nm == "lymar_aot_is_object") {
                            return true;
                        }
                    }
                }
                if (pop == ir::Instruction::Load ||
                    pop == ir::Instruction::Loadl ||
                    pop == ir::Instruction::Loadd ||
                    pop == ir::Instruction::Loads) {
                    if (!producer->getOperands().empty()) {
                        auto* home = dynamic_cast<ir::Instruction*>(producer->getOperands()[0]->get());
                        if (home && home->getName().starts_with("scalar_slot_")) return true;
                    }
                }
                return false;
            };
            auto is_helper_call_local = [](ir::Instruction* in, const std::string& name) {
                if (in->getOpcode() != ir::Instruction::Call) return false;
                if (in->getOperands().empty()) return false;
                auto* f = dynamic_cast<ir::Function*>(in->getOperands()[0]->get());
                return f && f->getName() == name;
            };
            // Register managed slot addresses with the frame-root table so
            // their (possibly re-assigned) handles stay rooted across region
            // teardown without a per-store call. Loop-carried slots must be
            // included: the runtime moves their values to the enclosing region
            // instead of freeing them while the slot still points at them.
            // A slot is skipped when it is provably never managed-capable:
            // not address-taken and every store to it has a provably-scalar
            // value (or no stores at all). Address-taken slots are kept
            // because their memory may be written indirectly.
            for (auto& block_owner : fn->getBasicBlocks()) {
                for (auto it = block_owner->getInstructions().begin();
                     it != block_owner->getInstructions().end(); ++it) {
                    auto* inst = it->get();
                    if (inst->getOpcode() != ir::Instruction::Alloc) continue;
                    if (!inst->getName().starts_with("slot_")) continue;
                    // address-taken check
                    bool addr_taken = false;
                    for (auto& bo2 : fn->getBasicBlocks()) {
                        for (auto& ins_up2 : bo2->getInstructions()) {
                            auto* in2 = ins_up2.get();
                            if (is_helper_call_local(in2, "lymar_aot_frame_root_add") ||
                                is_helper_call_local(in2, "lymar_aot_frame_slot_clear")) continue;
                            const bool is_store2 = in2->getOpcode() == ir::Instruction::Store ||
                                in2->getOpcode() == ir::Instruction::Stored ||
                                in2->getOpcode() == ir::Instruction::Storel ||
                                in2->getOpcode() == ir::Instruction::Storeh ||
                                in2->getOpcode() == ir::Instruction::Storeb;
                            const bool is_load2 = in2->getOpcode() == ir::Instruction::Load ||
                                in2->getOpcode() == ir::Instruction::Loadl ||
                                in2->getOpcode() == ir::Instruction::Loads ||
                                in2->getOpcode() == ir::Instruction::Loadd;
                            const size_t nops2 = in2->getOperands().size();
                            for (size_t oi2 = 0; oi2 < nops2; ++oi2) {
                                auto* v2 = dynamic_cast<ir::Instruction*>(in2->getOperands()[oi2]->get());
                                if (v2 != inst) continue;
                                if (is_store2 && oi2 + 1 == nops2) continue; // store destination
                                if (is_load2 && oi2 == 0) continue; // load source
                                addr_taken = true;
                                break;
                            }
                            if (addr_taken) break;
                        }
                        if (addr_taken) break;
                    }
                    if (addr_taken) {
                        auto after = std::next(it);
                        emit(block_owner.get(), after, "lymar_aot_frame_root_add", {inst});
                        continue;
                    }
                    // check stores: any non-provably-scalar?
                    bool has_non_scalar_store = false;
                    for (auto& bo2 : fn->getBasicBlocks()) {
                        for (auto& ins_up2 : bo2->getInstructions()) {
                            auto* in2 = ins_up2.get();
                            const bool is_store2 = in2->getOpcode() == ir::Instruction::Store ||
                                in2->getOpcode() == ir::Instruction::Stored ||
                                in2->getOpcode() == ir::Instruction::Storel ||
                                in2->getOpcode() == ir::Instruction::Storeh ||
                                in2->getOpcode() == ir::Instruction::Storeb;
                            if (!is_store2) continue;
                            const size_t nops2 = in2->getOperands().size();
                            if (nops2 < 2) continue;
                            auto* addr2 = dynamic_cast<ir::Instruction*>(in2->getOperands()[nops2 - 1]->get());
                            if (addr2 != inst) continue;
                            auto* value2 = in2->getOperands()[0]->get();
                            if (!provably_scalar(value2)) { has_non_scalar_store = true; break; }
                        }
                        if (has_non_scalar_store) break;
                    }
                    if (has_non_scalar_store) {
                        auto after = std::next(it);
                        emit(block_owner.get(), after, "lymar_aot_frame_root_add", {inst});
                    }
                    // else skip registration
                }
            }

            // Null frame-root slots after their last use so dead slot values
            // are not promoted at region exits. "Last use" must be computed on
            // the CFG, not in basic-block order: a slot stored in a join block
            // can be loaded by a block that merely appears earlier in the
            // function's block list (e.g. lidx_done reading the phi result
            // stored in ld_join). Clearing there zeroes the slot before its
            // real last read and surfaces as nil/wrong values.
            //
            // A use is cleared in place only when no other use of the same
            // slot is reachable after it: same-block uses with a higher
            // instruction index, or uses in any block reachable through the
            // CFG. Uses inside cyclic blocks can execute again, so they are
            // never cleared in place; slots with any non-final use also get a
            // clear before every Ret, which is always safe because no use can
            // execute after the function returns.
            {
                auto is_helper_call = [](ir::Instruction* in, const std::string& name) {
                    if (in->getOpcode() != ir::Instruction::Call) return false;
                    if (in->getOperands().empty()) return false;
                    auto* f = dynamic_cast<ir::Function*>(in->getOperands()[0]->get());
                    return f && f->getName() == name;
                };
                // CFG successor map from terminator operands (CFG is not
                // materialized yet at this stage).
                std::unordered_map<ir::BasicBlock*, std::vector<ir::BasicBlock*>> slot_succ;
                for (auto& bo : fn->getBasicBlocks()) {
                    std::vector<ir::BasicBlock*> ss;
                    if (auto* term = first_terminator(bo.get())) {
                        if (term->getOpcode() == ir::Instruction::Jmp ||
                            term->getOpcode() == ir::Instruction::Jz ||
                            term->getOpcode() == ir::Instruction::Jnz ||
                            term->getOpcode() == ir::Instruction::Br) {
                            for (auto& op : term->getOperands())
                                if (auto* bb = dynamic_cast<ir::BasicBlock*>(op->get())) ss.push_back(bb);
                        }
                    }
                    slot_succ[bo.get()] = ss;
                }
                // reach[b] = blocks reachable from b via >= 1 CFG edge.
                std::map<ir::BasicBlock*, std::unordered_set<ir::BasicBlock*>> reach;
                auto reachable_from = [&](ir::BasicBlock* b) -> const std::unordered_set<ir::BasicBlock*>& {
                    auto it = reach.find(b);
                    if (it != reach.end()) return it->second;
                    std::unordered_set<ir::BasicBlock*> out;
                    std::vector<ir::BasicBlock*> work(slot_succ[b].begin(), slot_succ[b].end());
                    while (!work.empty()) {
                        ir::BasicBlock* x = work.back(); work.pop_back();
                        if (!out.insert(x).second) continue;
                        auto sx = slot_succ.find(x);
                        if (sx != slot_succ.end())
                            for (ir::BasicBlock* y : sx->second)
                                if (!out.count(y)) work.push_back(y);
                    }
                    return reach.emplace(b, std::move(out)).first->second;
                };
                auto cyclic = [&](ir::BasicBlock* b) { return reachable_from(b).count(b) != 0; };

                struct SlotUse { ir::BasicBlock* block; ir::Instruction* inst; size_t index; };
                std::unordered_map<ir::Instruction*, std::vector<SlotUse>> slot_uses;
                for (auto& bo : fn->getBasicBlocks()) {
                    size_t index = 0;
                    for (auto& ins_up : bo->getInstructions()) {
                        auto* in = ins_up.get();
                        ++index;
                        if (is_helper_call(in, "lymar_aot_frame_root_add")) continue;
                        if (is_helper_call(in, "lymar_aot_frame_slot_clear")) continue;
                        // A store's destination operand is a write, not a
                        // read: counting it as a use would let the pass drop
                        // a clear immediately after the store, zeroing the
                        // value just written (e.g. the materialized self
                        // frame pointer stored at function entry).
                        const bool is_store = in->getOpcode() == ir::Instruction::Store ||
                            in->getOpcode() == ir::Instruction::Storel ||
                            in->getOpcode() == ir::Instruction::Storeh ||
                            in->getOpcode() == ir::Instruction::Storeb;
                        const size_t nops = in->getOperands().size();
                        for (size_t oi = 0; oi < nops; ++oi) {
                            if (is_store && oi + 1 == nops) continue;
                            auto* v = dynamic_cast<ir::Instruction*>(in->getOperands()[oi]->get());
                            if (!v || !v->getName().starts_with("slot_")) continue;
                            slot_uses[v].push_back({bo.get(), in, index});
                        }
                    }
                }

                // Compute every clear site first; emission happens only after
                // the scan so inserted calls cannot invalidate the iterators
                // used to find the Alloc instructions and use anchors.
                struct ClearSite { ir::BasicBlock* block; ir::Instruction* after; };
                struct SlotPlan { ir::Instruction* slot; std::vector<ClearSite> sites; bool at_ret = false; };
                std::vector<SlotPlan> plans;
                for (auto& bo : fn->getBasicBlocks()) {
                    for (auto& ins_up : bo->getInstructions()) {
                        auto* inst = ins_up.get();
                        if (inst->getOpcode() != ir::Instruction::Alloc) continue;
                        if (!inst->getName().starts_with("slot_")) continue;
                        if (loop_body_blocks.count(bo.get())) continue;
                        SlotPlan plan{inst, {}, false};
                        auto uses_it = slot_uses.find(inst);
                        if (uses_it == slot_uses.end() || uses_it->second.empty()) {
                            plan.sites.push_back({bo.get(), inst});
                            plans.push_back(std::move(plan));
                            continue;
                        }
                        const auto& uses = uses_it->second;
                        for (const auto& u : uses) {
                            // A use inside a cyclic block can execute again;
                            // it can never be cleared in place.
                            if (cyclic(u.block)) { plan.at_ret = true; continue; }
                            const auto& r = reachable_from(u.block);
                            bool blocked = false;
                            for (const auto& v : uses) {
                                if (v.inst == u.inst) continue;
                                if (v.block == u.block) {
                                    if (v.index > u.index) { blocked = true; break; }
                                } else if (r.count(v.block)) { blocked = true; break; }
                            }
                            if (blocked) { plan.at_ret = true; continue; }
                            // Use is the block terminator: nothing can be
                            // emitted after it, so fall back to the Ret clear.
                            auto lit = std::find_if(u.block->getInstructions().begin(),
                                u.block->getInstructions().end(),
                                [u](const std::unique_ptr<ir::Instruction>& x) { return x.get() == u.inst; });
                            if (lit == u.block->getInstructions().end() ||
                                std::next(lit) == u.block->getInstructions().end()) {
                                plan.at_ret = true;
                                continue;
                            }
                            plan.sites.push_back({u.block, u.inst});
                        }
                        plans.push_back(std::move(plan));
                    }
                }
                for (auto& plan : plans) {
                    for (auto& site : plan.sites) {
                        auto lit = std::find_if(site.block->getInstructions().begin(),
                            site.block->getInstructions().end(),
                            [site](const std::unique_ptr<ir::Instruction>& x) { return x.get() == site.after; });
                        if (lit == site.block->getInstructions().end()) continue;
                        emit_slot_clear(site.block, std::next(lit), plan.slot);
                    }
                    if (plan.at_ret) {
                        for (auto& rbo : fn->getBasicBlocks()) {
                            for (auto rit = rbo->getInstructions().begin();
                                 rit != rbo->getInstructions().end(); ++rit) {
                                if (rit->get()->getOpcode() == ir::Instruction::Ret) {
                                    emit_slot_clear(rbo.get(), rit, plan.slot);
                                }
                            }
                        }
                    }
                }

                // Clear non-loop-carried slots that are dead at a loop-body
                // region exit/rewind so promote_frame_roots does not promote
                // per-iteration temporaries into the outer loop region.
                // A slot is eligible only if it is never address-taken (only
                // Load*/Store* touch it), has a store in a cyclic block, and
                // no read is reachable from the region exit/rewind without
                // first passing through a store to that slot.
                std::unordered_set<ir::Instruction*> cyclic_stored_slots;
                std::unordered_set<ir::Instruction*> addr_taken_slots;
                std::unordered_map<ir::BasicBlock*, std::unordered_set<ir::Instruction*>> block_reads_before_store;
                std::unordered_map<ir::BasicBlock*, std::unordered_set<ir::Instruction*>> block_has_store;
                for (auto& bo : fn->getBasicBlocks()) {
                    auto& rbs = block_reads_before_store[bo.get()];
                    auto& bhs = block_has_store[bo.get()];
                    const bool is_cyc = cyclic(bo.get());
                    for (auto& ins_up : bo->getInstructions()) {
                        auto* in = ins_up.get();
                        if (is_helper_call(in, "lymar_aot_frame_root_add") ||
                            is_helper_call(in, "lymar_aot_frame_slot_clear")) continue;
                        const auto op = in->getOpcode();
                        const bool is_store = op == ir::Instruction::Store ||
                            op == ir::Instruction::Storel ||
                            op == ir::Instruction::Storeh ||
                            op == ir::Instruction::Storeb;
                        const bool is_load = op == ir::Instruction::Load ||
                            op == ir::Instruction::Loadl ||
                            op == ir::Instruction::Loads ||
                            op == ir::Instruction::Loadd;
                        const size_t nops = in->getOperands().size();
                        for (size_t oi = 0; oi < nops; ++oi) {
                            auto* v = dynamic_cast<ir::Instruction*>(in->getOperands()[oi]->get());
                            if (!v || !v->getName().starts_with("slot_")) continue;
                            if (is_store && oi + 1 == nops) {
                                bhs.insert(v);
                                if (is_cyc) cyclic_stored_slots.insert(v);
                            } else if (is_load && oi == 0) {
                                if (!bhs.count(v)) rbs.insert(v);
                            } else {
                                addr_taken_slots.insert(v);
                            }
                        }
                    }
                }
                for (auto* v : addr_taken_slots) cyclic_stored_slots.erase(v);
                if (!cyclic_stored_slots.empty()) {
                    struct ExitClear { ir::BasicBlock* block; ir::Instruction* before; std::vector<ir::Instruction*> slots; };
                    std::vector<ExitClear> exit_clears;
                    for (auto& bo : fn->getBasicBlocks()) {
                        if (!cyclic(bo.get())) continue;
                        auto& insns = bo->getInstructions();
                        for (auto it = insns.begin(); it != insns.end(); ++it) {
                            auto* in = it->get();
                            if (!is_helper_call(in, "lymar_aot_region_exit") &&
                                !is_helper_call(in, "lymar_aot_region_rewind")) continue;
                            std::vector<ir::Instruction*> dead_here;
                            for (ir::Instruction* slot : cyclic_stored_slots) {
                                // Check remainder of current block after `in`.
                                bool killed_in_block = false;
                                bool read_before_kill = false;
                                for (auto kit = std::next(it); kit != insns.end(); ++kit) {
                                    auto* kin = kit->get();
                                    if (is_helper_call(kin, "lymar_aot_frame_root_add") ||
                                        is_helper_call(kin, "lymar_aot_frame_slot_clear")) continue;
                                    const auto kop = kin->getOpcode();
                                    const bool kstore = kop == ir::Instruction::Store ||
                                        kop == ir::Instruction::Storel ||
                                        kop == ir::Instruction::Storeh ||
                                        kop == ir::Instruction::Storeb;
                                    const bool kload = kop == ir::Instruction::Load ||
                                        kop == ir::Instruction::Loadl ||
                                        kop == ir::Instruction::Loads ||
                                        kop == ir::Instruction::Loadd;
                                    const size_t knops = kin->getOperands().size();
                                    if (kload && knops > 0 && kin->getOperands()[0]->get() == slot) {
                                        read_before_kill = true;
                                        break;
                                    }
                                    if (kstore && knops > 0 && kin->getOperands()[knops - 1]->get() == slot) {
                                        killed_in_block = true;
                                        break;
                                    }
                                }
                                if (read_before_kill) continue;
                                if (!killed_in_block) {
                                    // BFS successors until a block stores to `slot` or reads it before storing.
                                    std::unordered_set<ir::BasicBlock*> visited;
                                    std::vector<ir::BasicBlock*> work(slot_succ[bo.get()].begin(), slot_succ[bo.get()].end());
                                    bool live_out = false;
                                    while (!work.empty()) {
                                        ir::BasicBlock* b = work.back();
                                        work.pop_back();
                                        if (!visited.insert(b).second) continue;
                                        if (block_reads_before_store[b].count(slot)) {
                                            live_out = true;
                                            break;
                                        }
                                        if (block_has_store[b].count(slot)) continue;
                                        for (ir::BasicBlock* s : slot_succ[b]) {
                                            if (!visited.count(s)) work.push_back(s);
                                        }
                                    }
                                    if (live_out) continue;
                                }
                                dead_here.push_back(slot);
                            }
                            if (!dead_here.empty()) {
                                ExitClear ec;
                                ec.block = bo.get();
                                ec.before = in;
                                ec.slots = std::move(dead_here);
                                exit_clears.push_back(std::move(ec));
                            }
                        }
                    }
                    for (auto& ec : exit_clears) {
                        auto it = std::find_if(ec.block->getInstructions().begin(),
                            ec.block->getInstructions().end(),
                            [&](const std::unique_ptr<ir::Instruction>& u) { return u.get() == ec.before; });
                        if (it == ec.block->getInstructions().end()) continue;
                        for (ir::Instruction* slot : ec.slots) {
                            emit_slot_clear(ec.block, it, slot);
                        }
                    }
                }
            }

                        struct EscapingStore { ir::BasicBlock* block; ir::Instruction* inst; };
            std::vector<EscapingStore> escaping;

            for (auto& block_owner : fn->getBasicBlocks()) {
                for (auto& inst_up : block_owner->getInstructions()) {
                    auto* inst = inst_up.get();
                    if (inst->getOpcode() != ir::Instruction::Store &&
                        inst->getOpcode() != ir::Instruction::Stored) continue;
                    auto& operands = inst->getOperands();
                    if (operands.size() < 2) continue;
                    auto* value = operands[0]->get();
                    auto* address = operands[1]->get();
                    auto* addr_inst = dynamic_cast<ir::Instruction*>(address);
                    bool is_scalar_dest = (addr_inst && (addr_inst->getName().starts_with("scalar_slot_") ||
                                                         addr_inst->getName().starts_with("scalar_elem_") ||
                                                         addr_inst->getName().starts_with("scalar_"))) ||
                                          inst->getName().starts_with("scalar_store_") ||
                                          inst->getName().starts_with("scalar_");
                    if (is_scalar_dest) continue;
                    bool is_managed_slot = addr_inst && addr_inst->getName().starts_with("slot_");
                    auto is_stack_alloc = [&](ir::Value* a) -> bool {
                        auto* ai = dynamic_cast<ir::Instruction*>(a);
                        if (!ai) return false;
                        if (ai->getOpcode() == ir::Instruction::Alloc) return true;
                        if (ai->getOpcode() == ir::Instruction::Add && !ai->getOperands().empty()) {
                            auto* base = dynamic_cast<ir::Instruction*>(ai->getOperands()[0]->get());
                            if (base && base->getOpcode() == ir::Instruction::Alloc) return true;
                        }
                        return false;
                    };
                    if (is_stack_alloc(address)) {
                        // Stack alloca slots are never heap allocations;
                        // lymar_aot_edge(stack_addr, ...) is always a no-op.
                        continue;
                    }
                    if (is_managed_slot) {
                        // Frame-root table keeps managed slot handles alive across
                        // region teardown. No per-store call; the slot address is
                        // registered once (see below) and scanned by the runtime.
                        continue;
                    }
                    if (value->getType()->isFloatingPoint()) {
                        escaping.push_back(EscapingStore{block_owner.get(), inst});
                    } else if (provably_scalar(value)) {
                        // no-op
                    } else {
                        escaping.push_back(EscapingStore{block_owner.get(), inst});
                    }
                }
            }
            for (auto& es : escaping) {
                auto* block = es.block;
                auto* inst = es.inst;
                auto& operands = inst->getOperands();
                auto* value = operands[0]->get();
                auto* address = operands[1]->get();
                auto it = std::find_if(block->getInstructions().begin(), block->getInstructions().end(),
                    [inst](const std::unique_ptr<ir::Instruction>& u){ return u.get() == inst; });
                if (it == block->getInstructions().end()) continue;
                auto after = std::next(it);
                bool is_float = value->getType()->isFloatingPoint();
                ir::Value* edge_value = is_float ? static_cast<ir::Value*>(zero) : value;
                const std::string helper_name = dynamic_cast<ir::GlobalVariable*>(address)
                    ? std::string("lymar_aot_global_edge") : std::string("lymar_aot_edge");
                emit(block, after, helper_name, {address, edge_value});
            }
            // End the frame-root scope on every return path.
            for (auto& block_owner : fn->getBasicBlocks()) {
                for (auto it = block_owner->getInstructions().begin();
                     it != block_owner->getInstructions().end(); ++it) {
                    if (it->get()->getOpcode() == ir::Instruction::Ret) {
                        emit(block_owner.get(), it, "lymar_aot_frame_root_end", {});
                    }
                }
            }
        }
    }

    // Soundness-gated region elision. A function can skip its
    // lymar_aot_region_enter/lymar_aot_region_exit calls only when its body
    // cannot allocate region memory and cannot publish escaping references,
    // and every callee is itself proven safe. Module-defined callees are
    // checked by a greatest fixed point over direct calls, so self recursion
    // and mutual recursion are allowed only when the whole cycle is clean.
    // Unknown external helpers, indirect calls, region move/scratch helpers,
    // allocation/edge helpers, and stores to globals keep the region calls.
    // Frame-root calls are left in place (measured separately).
    {
        auto normalize_capability = [](std::string name) {
            if (name.starts_with("lymar.aot."))
                for (auto& c : name) if (c == '.') c = '_';
            return name;
        };
        // Only helpers already proven to have no allocation, no escape and no
        // region-stack side effects. lymar_aot_frame_root_* only manages the
        // thread-local frame-root list; it does not allocate region memory.
        static const std::unordered_set<std::string> safe_helpers{
            "lymar_aot_nil",
            "lymar_aot_region_enter",
            "lymar_aot_region_exit",
            "lymar_aot_frame_root_begin",
            "lymar_aot_frame_root_add",
            "lymar_aot_frame_slot_clear",
            "lymar_aot_frame_root_end",
        };
        std::unordered_map<std::string, ir::Function*> defined;
        for (auto& function : module.getFunctions())
            if (!function->getBasicBlocks().empty())
                defined[function->getName()] = function.get();
        std::unordered_set<std::string> safe;
        for (auto& entry : defined) safe.insert(entry.first);
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto& entry : defined) {
                if (!safe.count(entry.first)) continue;
                bool ok = true;
                for (auto& block : entry.second->getBasicBlocks()) {
                    for (auto& instruction : block->getInstructions()) {
                        if (!ok) break;
                        if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                            if (!safe_helpers.count(normalize_capability(external->getCapability()))) ok = false;
                            continue;
                        }
                        if (instruction->getOpcode() == ir::Instruction::Store ||
                            instruction->getOpcode() == ir::Instruction::Stored) {
                            auto& operands = instruction->getOperands();
                            if (operands.size() >= 2 && dynamic_cast<ir::GlobalVariable*>(operands[1]->get())) ok = false;
                            continue;
                        }
                        if (instruction->getOpcode() != ir::Instruction::Call) continue;
                        auto& operands = instruction->getOperands();
                        if (operands.empty()) { ok = false; continue; }
                        auto* target = dynamic_cast<ir::Function*>(operands[0]->get());
                        if (!target) { ok = false; continue; }
                        const auto& name = target->getName();
                        if (safe_helpers.count(name)) continue;
                        if (!defined.count(name) || !safe.count(name)) ok = false;
                    }
                    if (!ok) break;
                }
                if (!ok) {
                    safe.erase(entry.first);
                    changed = true;
                }
            }
        }
        region_safe_functions = safe;
        // Count calls that will be elided.
        for (auto& entry : defined) {
            if (!safe.count(entry.first)) continue;
            for (auto& block : entry.second->getBasicBlocks())
                for (auto& instruction : block->getInstructions()) {
                    if (auto* ext = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                        auto nm = normalize_capability(ext->getCapability());
                        if (nm == "lymar_aot_region_enter") region_elided_enter++;
                        else if (nm == "lymar_aot_region_exit") region_elided_exit++;
                        continue;
                    }
                    if (instruction->getOpcode() == ir::Instruction::Call && !instruction->getOperands().empty()) {
                        if (auto* t = dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get())) {
                            if (t->getName() == "lymar_aot_region_enter") region_elided_enter++;
                            else if (t->getName() == "lymar_aot_region_exit") region_elided_exit++;
                        }
                    }
                }
        }
        // Classify non-safe functions.
        for (auto& entry : defined) {
            if (safe.count(entry.first)) continue;
            bool is_c = false, is_b = false;
            for (auto& block : entry.second->getBasicBlocks()) {
                for (auto& instruction : block->getInstructions()) {
                    if (auto* ext = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                        auto nm = normalize_capability(ext->getCapability());
                        if (nm == "lymar_aot_region_enter" || nm == "lymar_aot_region_exit" || nm == "lymar_aot_frame_root_begin" || nm == "lymar_aot_frame_root_add" || nm == "lymar_aot_frame_root_end" || nm == "lymar_aot_nil") { is_b = true; continue; }
                        if (nm == "lymar_aot_region_mark" || nm == "lymar_aot_region_exit_scratch" || nm == "lymar_aot_region_move" || nm == "lymar_aot_region_current" || nm == "lymar_aot_region_rewind" || nm == "lymar_aot_alloc" || nm.find("tag_") == 0 || nm.find("untag") == 0 || nm.find("bounds") != std::string::npos) { is_b = true; continue; }
                        if (nm == "lymar_aot_edge" || nm == "lymar_aot_pin" || nm == "lymar_aot_global_edge") { is_c = true; continue; }
                        is_c = true; continue;
                    }
                    if (instruction->getOpcode() == ir::Instruction::Store || instruction->getOpcode() == ir::Instruction::Stored) {
                        auto& ops = instruction->getOperands();
                        if (ops.size() >= 2 && dynamic_cast<ir::GlobalVariable*>(ops[1]->get())) is_c = true;
                        continue;
                    }
                    if (instruction->getOpcode() != ir::Instruction::Call) continue;
                    auto& ops = instruction->getOperands();
                    if (ops.empty()) { is_c = true; continue; }
                    auto* t = dynamic_cast<ir::Function*>(ops[0]->get());
                    if (!t) { is_c = true; continue; }
                    const auto& tn = t->getName();
                    if (safe_helpers.count(tn)) { is_b = true; continue; }
                    if (tn == "lymar_aot_region_mark" || tn == "lymar_aot_region_exit_scratch" || tn == "lymar_aot_region_move" || tn == "lymar_aot_region_current" || tn == "lymar_aot_region_rewind" || tn == "lymar_aot_alloc" || tn.find("tag_") == 0 || tn.find("untag") == 0 || tn.find("bounds") != std::string::npos) { is_b = true; continue; }
                    if (tn == "lymar_aot_edge" || tn == "lymar_aot_pin" || tn == "lymar_aot_global_edge") { is_c = true; continue; }
                    if (defined.count(tn) && safe.count(tn)) continue;
                    if (defined.count(tn) && !safe.count(tn)) continue; // propagate below
                    is_c = true;
                }
            }
            // Propagate c from callees.
            for (auto& block : entry.second->getBasicBlocks()) {
                for (auto& instruction : block->getInstructions()) {
                    if (instruction->getOpcode() != ir::Instruction::Call) continue;
                    auto& ops = instruction->getOperands();
                    if (ops.empty()) continue;
                    auto* t = dynamic_cast<ir::Function*>(ops[0]->get());
                    if (!t || !defined.count(t->getName())) continue;
                    if (region_blocker.count(t->getName()) && region_blocker[t->getName()] == "ffi/escape") is_c = true;
                }
            }
            region_blocker[entry.first] = is_c ? "ffi/escape" : "modelable";
        }
        const bool debug = std::getenv("LYMAR_DEBUG_REGION_ELISION") != nullptr;
        for (auto& entry : defined) {
            if (!safe.count(entry.first)) continue;
            bool removed = false;
            for (auto& block : entry.second->getBasicBlocks()) {
                auto& instructions = block->getInstructions();
                for (auto it = instructions.begin(); it != instructions.end();) {
                    auto* instruction = it->get();
                    bool is_region_boundary = false;
                    if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(instruction)) {
                        const auto name = normalize_capability(external->getCapability());
                        is_region_boundary = name == "lymar_aot_region_enter" || name == "lymar_aot_region_exit";
                    } else if (instruction->getOpcode() == ir::Instruction::Call && !instruction->getOperands().empty()) {
                        if (auto* target = dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get())) {
                            const auto& name = target->getName();
                            is_region_boundary = name == "lymar_aot_region_enter" || name == "lymar_aot_region_exit";
                        }
                    }
                    if (is_region_boundary) {
                        it = instructions.erase(it);
                        removed = true;
                    } else {
                        ++it;
                    }
                }
            }
            if (removed && debug)
                std::cerr << "[REGION ELISION] " << entry.first << "\n";
        }
    }

    // Soundness-gated frame-root elision. A function can skip its
    // lymar_aot_frame_root_begin/add/end calls only when execution inside it
    // cannot allocate, publish escaping references, or reach a collection /
    // promotion safepoint. Region enter/exit, region move/rewind/scratch,
    // edge, pin, tag/box, allocator helpers and every other non-trivial
    // helper are rejected here, so remaining region or collector safepoints
    // keep the frame roots intact. Direct callees must themselves be proven
    // root-safe by a greatest fixed point, so self/mutual recursion is
    // allowed only when the whole cycle is clean.
    {
        auto normalize_capability = [](std::string name) {
            if (name.starts_with("lymar.aot."))
                for (auto& c : name) if (c == '.') c = '_';
            return name;
        };
        static const std::unordered_set<std::string> frame_root_helpers{
            "lymar_aot_frame_root_begin",
            "lymar_aot_frame_root_add",
            "lymar_aot_frame_slot_clear",
            "lymar_aot_frame_root_end",
        };
        static const std::unordered_set<std::string> root_safe_helpers{
            "lymar_aot_nil",
            "lymar_aot_frame_root_begin",
            "lymar_aot_frame_root_add",
            "lymar_aot_frame_slot_clear",
            "lymar_aot_frame_root_end",
        };
        std::unordered_map<std::string, ir::Function*> defined;
        for (auto& function : module.getFunctions())
            if (!function->getBasicBlocks().empty())
                defined[function->getName()] = function.get();
        std::unordered_set<std::string> root_safe;
        for (auto& entry : defined) root_safe.insert(entry.first);
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto& entry : defined) {
                if (!root_safe.count(entry.first)) continue;
                bool ok = true;
                for (auto& block : entry.second->getBasicBlocks()) {
                    for (auto& instruction : block->getInstructions()) {
                        if (!ok) break;
                        if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                            if (!root_safe_helpers.count(normalize_capability(external->getCapability()))) ok = false;
                            continue;
                        }
                        if (instruction->getOpcode() == ir::Instruction::Store ||
                            instruction->getOpcode() == ir::Instruction::Stored) {
                            auto& operands = instruction->getOperands();
                            if (operands.size() >= 2 && dynamic_cast<ir::GlobalVariable*>(operands[1]->get())) ok = false;
                            continue;
                        }
                        if (instruction->getOpcode() != ir::Instruction::Call) continue;
                        auto& operands = instruction->getOperands();
                        if (operands.empty()) { ok = false; continue; }
                        auto* target = dynamic_cast<ir::Function*>(operands[0]->get());
                        if (!target) { ok = false; continue; }
                        const auto& name = target->getName();
                        if (root_safe_helpers.count(name)) continue;
                        if (!defined.count(name) || !root_safe.count(name)) ok = false;
                    }
                    if (!ok) break;
                }
                if (!ok) {
                    root_safe.erase(entry.first);
                    changed = true;
                }
            }
        }
        frame_root_safe_functions = root_safe;
        // Count frame-root calls that will be elided.
        for (auto& entry : defined) {
            if (!root_safe.count(entry.first)) continue;
            for (auto& block : entry.second->getBasicBlocks())
                for (auto& instruction : block->getInstructions()) {
                    if (auto* ext = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                        auto nm = normalize_capability(ext->getCapability());
                        if (nm == "lymar_aot_frame_root_begin") frame_root_elided_begin++;
                        else if (nm == "lymar_aot_frame_root_add") frame_root_elided_add++;
                        else if (nm == "lymar_aot_frame_root_end") frame_root_elided_end++;
                        continue;
                    }
                    if (instruction->getOpcode() == ir::Instruction::Call && !instruction->getOperands().empty()) {
                        if (auto* t = dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get())) {
                            if (t->getName() == "lymar_aot_frame_root_begin") frame_root_elided_begin++;
                            else if (t->getName() == "lymar_aot_frame_root_add") frame_root_elided_add++;
                            else if (t->getName() == "lymar_aot_frame_root_end") frame_root_elided_end++;
                        }
                    }
                }
        }
        // Classify non-root-safe functions.
        for (auto& entry : defined) {
            if (root_safe.count(entry.first)) continue;
            bool is_c = false;
            for (auto& block : entry.second->getBasicBlocks()) {
                for (auto& instruction : block->getInstructions()) {
                    if (auto* ext = dynamic_cast<ir::ExternCallInstruction*>(instruction.get())) {
                        auto nm = normalize_capability(ext->getCapability());
                        if (nm == "lymar_aot_nil" || nm == "lymar_aot_frame_root_begin" || nm == "lymar_aot_frame_root_add" || nm == "lymar_aot_frame_root_end") continue;
                        is_c = true; continue;
                    }
                    if (instruction->getOpcode() == ir::Instruction::Store || instruction->getOpcode() == ir::Instruction::Stored) {
                        auto& ops = instruction->getOperands();
                        if (ops.size() >= 2 && dynamic_cast<ir::GlobalVariable*>(ops[1]->get())) is_c = true;
                        continue;
                    }
                    if (instruction->getOpcode() != ir::Instruction::Call) continue;
                    auto& ops = instruction->getOperands();
                    if (ops.empty()) { is_c = true; continue; }
                    auto* t = dynamic_cast<ir::Function*>(ops[0]->get());
                    if (!t) { is_c = true; continue; }
                    const auto& tn = t->getName();
                    if (root_safe_helpers.count(tn)) continue;
                    // modelable blockers for frame-root: region helpers, alloc, tag/untag, edge, pin, etc. are all (c)-ish (keep roots)
                    if (tn == "lymar_aot_region_enter" || tn == "lymar_aot_region_exit" || tn == "lymar_aot_region_mark" || tn == "lymar_aot_region_exit_scratch" || tn == "lymar_aot_region_move" || tn == "lymar_aot_region_current" || tn == "lymar_aot_region_rewind" || tn == "lymar_aot_alloc" || tn.find("tag_") == 0 || tn.find("untag") == 0 || tn == "lymar_aot_edge" || tn == "lymar_aot_pin" || tn == "lymar_aot_global_edge" || tn.find("alloc") != std::string::npos) { is_c = true; continue; }
                    if (defined.count(tn) && root_safe.count(tn)) continue;
                    if (defined.count(tn) && !root_safe.count(tn)) continue; // callee classified separately
                    is_c = true;
                }
            }
            // propagate c from callees
            for (auto& block : entry.second->getBasicBlocks()) {
                for (auto& instruction : block->getInstructions()) {
                    if (instruction->getOpcode() != ir::Instruction::Call) continue;
                    auto& ops = instruction->getOperands();
                    if (ops.empty()) continue;
                    auto* t = dynamic_cast<ir::Function*>(ops[0]->get());
                    if (!t || !defined.count(t->getName())) continue;
                    if (frame_root_blocker.count(t->getName()) && frame_root_blocker[t->getName()] == "ffi/escape") is_c = true;
                }
            }
            frame_root_blocker[entry.first] = is_c ? "ffi/escape" : "modelable";
        }
        const bool debug = std::getenv("LYMAR_DEBUG_FRAME_ROOT_ELISION") != nullptr;
        for (auto& entry : defined) {
            if (!root_safe.count(entry.first)) continue;
            bool removed = false;
            for (auto& block : entry.second->getBasicBlocks()) {
                auto& instructions = block->getInstructions();
                for (auto it = instructions.begin(); it != instructions.end();) {
                    auto* instruction = it->get();
                    bool is_frame_root = false;
                    if (auto* external = dynamic_cast<ir::ExternCallInstruction*>(instruction)) {
                        is_frame_root = frame_root_helpers.count(normalize_capability(external->getCapability())) != 0;
                    } else if (instruction->getOpcode() == ir::Instruction::Call && !instruction->getOperands().empty()) {
                        if (auto* target = dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get())) {
                            is_frame_root = frame_root_helpers.count(target->getName()) != 0;
                        }
                    }
                    if (is_frame_root) {
                        it = instructions.erase(it);
                        removed = true;
                    } else {
                        ++it;
                    }
                }
            }
            if (removed && debug)
                std::cerr << "[FRAME ROOT ELISION] " << entry.first << "\n";
        }
    }
    // Telemetry report (LYMAR_REPORT_ELISION=1).
    if (std::getenv("LYMAR_REPORT_ELISION") != nullptr) {
        auto normalize = [](std::string name) { if (name.starts_with("lymar.aot.")) for (auto& c : name) if (c == '.') c = '_'; return name; };
        // Count helper call sites in final module.
        std::unordered_map<std::string, size_t> counts;
        auto bump = [&](const std::string& name) { counts[name]++; };
        for (auto& fn : module.getFunctions()) {
            if (fn->getBasicBlocks().empty()) continue;
            for (auto& block : fn->getBasicBlocks())
                for (auto& inst : block->getInstructions()) {
                    if (auto* ext = dynamic_cast<ir::ExternCallInstruction*>(inst.get())) {
                        auto nm = normalize(ext->getCapability());
                        if (nm == "lymar_aot_region_enter" || nm == "lymar_aot_region_exit" || nm == "lymar_aot_region_mark" || nm == "lymar_aot_region_exit_scratch" || nm == "lymar_aot_region_move" || nm == "lymar_aot_region_current" || nm == "lymar_aot_region_rewind" || nm == "lymar_aot_frame_root_begin" || nm == "lymar_aot_frame_root_add" || nm == "lymar_aot_frame_root_end" || nm == "lymar_aot_edge" || nm == "lymar_aot_global_edge" || nm == "lymar_aot_pin" || nm == "lymar_aot_alloc" || nm.find("tag_")==0 || nm.find("untag")!=std::string::npos) bump(nm);
                        continue;
                    }
                    if (inst->getOpcode() == ir::Instruction::Call && !inst->getOperands().empty()) {
                        if (auto* t = dynamic_cast<ir::Function*>(inst->getOperands()[0]->get())) {
                            const auto& tn = t->getName();
                            if (tn == "lymar_aot_region_enter" || tn == "lymar_aot_region_exit" || tn == "lymar_aot_region_mark" || tn == "lymar_aot_region_exit_scratch" || tn == "lymar_aot_region_move" || tn == "lymar_aot_region_current" || tn == "lymar_aot_region_rewind" || tn == "lymar_aot_frame_root_begin" || tn == "lymar_aot_frame_root_add" || tn == "lymar_aot_frame_root_end" || tn == "lymar_aot_edge" || tn == "lymar_aot_global_edge" || tn == "lymar_aot_pin" || tn == "lymar_aot_alloc" || tn.find("tag_")==0 || tn.find("untag")!=std::string::npos) bump(tn);
                        }
                    }
                }
        }
        std::cerr << "[LYMAR REPORT ELISION] helper counts (post-elision):\n";
        for (auto& kv : counts) std::cerr << "   " << kv.first << "=" << kv.second << "\n";

        std::cerr << "[LYMAR REPORT ELISION] region_safe=" << region_safe_functions.size()
                  << " frame_root_safe=" << frame_root_safe_functions.size()
                  << " region_elided_enter=" << region_elided_enter
                  << " region_elided_exit=" << region_elided_exit
                  << " frame_root_elided_begin=" << frame_root_elided_begin
                  << " frame_root_elided_add=" << frame_root_elided_add
                  << " frame_root_elided_end=" << frame_root_elided_end << "\n";
        // bucket counts
        size_t a=0,b=0,c=0;
        for (auto& entry : region_blocker) { if (entry.second=="modelable") b++; else c++; }
        // region-safe functions are (a)
        a = region_safe_functions.size();
        std::cerr << "[LYMAR REPORT ELISION] region buckets: (a)elided=" << a
                  << " (b)modelable-blocked=" << b << " (c)ffi/escape-blocked=" << c << "\n";
        size_t fa=0,fb=0,fc=0;
        fa = frame_root_safe_functions.size();
        for (auto& entry : frame_root_blocker) { if (entry.second=="modelable") fb++; else fc++; }
        // frame-root: modelable not a separate bucket concept; treat non-safe as (c) mostly
        std::cerr << "[LYMAR REPORT ELISION] frame_root buckets: (a)elided=" << fa
                  << " (b)modelable-blocked=" << fb << " (c)ffi/escape-blocked=" << fc << "\n";
        // list blocked functions
        for (auto& entry : region_blocker)
            std::cerr << "  [REGION] " << entry.first << " -> " << entry.second << "\n";
        for (auto& entry : frame_root_blocker)
            std::cerr << "  [FRAMEROOT] " << entry.first << " -> " << entry.second << "\n";
    }
}

// AOT workers propagate failures explicitly: no C++ unwinding across machine
// code generated without portable exception-unwind metadata is required.
void lower_worker_failures(ir::Module& module) {
    auto ctx=module.getContextShared();auto* word=ctx->getIntegerType(64);
    auto declare=[&](const char* name,ir::Type* type) {
        auto* function=module.getFunction(name);
        if(!function) {auto value=std::make_unique<ir::Function>(type,name,&module);function=value.get();module.addFunction(std::move(value));}
        return function;
    };
    auto* failed=declare("lymar_aot_worker_failed",word);
    auto* abort=declare("lymar_aot_call_abort",ctx->getVoidType());
    std::unordered_set<ir::Function*> reachable;
    std::vector<ir::Function*> pending;
    auto root = [&](ir::Function* function) {
        if (function && !function->getBasicBlocks().empty() && reachable.insert(function).second)
            pending.push_back(function);
    };
    // Worker-failure checks are only meaningful while a concurrent block is
    // active (lymar_aot_worker_failed early-outs otherwise). Seed reachability
    // solely from task entries and follow every function-valued operand —
    // direct callees and address-taken targets alike — so closures and
    // finalizer callbacks reachable from worker code stay checked, while
    // ordinary single-threaded code pays no per-branch check calls.
    for (auto& owner : module.getFunctions()) {
        if (owner->getName().starts_with("__lymar_task_entry_")) root(owner.get());
    }
    for(size_t index=0;index<pending.size();++index)
        for(auto& block:pending[index]->getBasicBlocks()) for(auto& instruction:block->getInstructions())
            for(auto& operand:instruction->getOperands())
                if(auto* target=dynamic_cast<ir::Function*>(operand->get());target && !target->getBasicBlocks().empty() && reachable.insert(target).second) pending.push_back(target);
    for(auto& owner:module.getFunctions()) {
        auto& function=*owner;
        if(!reachable.count(&function)) continue;
        bool invocation=false;
        std::vector<ir::Instruction*> checks;
        for(auto& block:function.getBasicBlocks()) for(auto& instruction:block->getInstructions()) {
            auto op=instruction->getOpcode();
            if(op==ir::Instruction::Call) {
                auto* target=dynamic_cast<ir::Function*>(instruction->getOperands()[0]->get());
                const auto name=target?target->getName():"";
                if(name=="lymar_aot_call_enter") invocation=true;
                if(name=="lymar_aot_call_enter" || name=="lymar_aot_call_leave" || name=="lymar_aot_worker_failed" || name=="lymar_aot_call_abort") continue;
                // Value-kind reads and constant markers cannot report a modeled
                // worker failure. Do not split CFG after pure metadata queries.
                if (name=="lymar_aot_untag_at" || name=="lymar_aot_nil" || name=="lymar_aot_region_current" || name=="lymar_aot_frame_root_begin" || name=="lymar_aot_frame_root_add" || name=="lymar_aot_frame_root_end") continue;
                                if ((name=="lymar_aot_edge" || name=="lymar_aot_pin" || name=="lymar_aot_frame_root_begin" || name=="lymar_aot_frame_root_add" || name=="lymar_aot_frame_root_end") && instruction->getOperands().size()>1) {
                    auto* address=dynamic_cast<ir::Instruction*>(instruction->getOperands()[1]->get());
                    if (address && address->getOpcode()==ir::Instruction::Alloc) continue; // Compiler stack slots carry no region edge.
                }


                checks.push_back(instruction.get());
            } else if(op==ir::Instruction::ExternCall || op==ir::Instruction::Jmp || op==ir::Instruction::Jnz || op==ir::Instruction::Jz) checks.push_back(instruction.get());
        }
        if(checks.empty()) continue;
        auto exit=std::make_unique<ir::BasicBlock>(&function,"worker_failure");auto* failure=exit.get();
        if(invocation) failure->addInstruction(std::make_unique<ir::Instruction>(ctx->getVoidType(),ir::Instruction::Call,std::vector<ir::Value*>{abort},failure));
        std::vector<ir::Value*> returned;
        if(!function.getReturnType()->isVoidTy()) returned.push_back(function.getReturnType()->isFloatingPoint()?static_cast<ir::Value*>(ctx->getConstantFP(ctx->getDoubleType(),0.0)):static_cast<ir::Value*>(ctx->getConstantInt(word,0)));
        failure->addInstruction(std::make_unique<ir::Instruction>(ctx->getVoidType(),ir::Instruction::Ret,returned,failure));
        function.addBasicBlock(std::move(exit));
        unsigned sequence=0;
        for(auto* instruction:checks) {
            auto* block=instruction->getParent();auto& list=block->getInstructions();
            auto where=std::find_if(list.begin(),list.end(),[&](auto& item){return item.get()==instruction;});
            const auto op=instruction->getOpcode();
            if(op==ir::Instruction::Call || op==ir::Instruction::ExternCall) ++where;
            auto continuation=std::make_unique<ir::BasicBlock>(&function,"worker_continue_"+std::to_string(sequence++));
            auto* next=continuation.get();
            next->getInstructions().splice(next->getInstructions().end(),list,where,list.end());
            for(auto& moved:next->getInstructions()) moved->setParent(next);
            // The transferred terminator now contributes incoming Phi values
            // from the continuation rather than its original predecessor.
            if (!next->getInstructions().empty()) {
                auto* terminator = next->getInstructions().back().get();
                std::unordered_set<ir::BasicBlock*> successors;
                for (auto& operand : terminator->getOperands())
                    if (auto* successor = dynamic_cast<ir::BasicBlock*>(operand->get())) successors.insert(successor);
                for (auto* successor : successors) for (auto& phi : successor->getInstructions()) {
                    if (!dynamic_cast<ir::PhiNode*>(phi.get())) continue;
                    for (auto& operand : phi->getOperands()) if (operand->get() == block) operand->set(next);
                }
            }
            auto call=std::make_unique<ir::Instruction>(word,ir::Instruction::Call,std::vector<ir::Value*>{failed},block);
            auto* condition=call.get();list.push_back(std::move(call));
            list.push_back(std::make_unique<ir::Instruction>(ctx->getVoidType(),ir::Instruction::Jnz,std::vector<ir::Value*>{condition,failure,next},block));
            function.addBasicBlock(std::move(continuation));
        }
        transforms::CFGBuilder::run(function);
    }
}

}

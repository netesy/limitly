#include "../register.hh"
#include "../vm_runtime.hh"
#include "../vm_list.hh"
#include "../vm_value.hh"
#include "../../channel.hh"
#include "../../../lir/function_registry.hh"
#include "../../../memory/structured_concurrency.hh"
#include "../resource_manager.hh"
#include <string>
#include <string_view>
#include <iostream>
#include <vector>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <exception>
#include <limits>

namespace LM {
namespace Backend {
namespace VM {
namespace Register {

static std::mutex g_capability_mutex;

namespace {
uint64_t structured_handle(RegisterValue value) {
    if (IS_PTR(value)) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(UNBOX_PTR(value)));
    if (IS_INT(value)) {
        const auto handle = as_i64(value);
        if (handle > 0) return static_cast<uint64_t>(handle);
    }
    throw std::runtime_error("structured concurrency handle must be a nonzero pointer or integer");
}

template <typename Effects>
void discard_task_effects(Effects& effects) {
    for (auto& action : effects.channel_actions) {
        if (action.channel && action.reservation != 0)
            action.channel->cancel_reservation(action.reservation);
    }
    effects.channel_actions.clear();
}

template <typename Effects>
void commit_task_effects(Effects& effects) {
    size_t committed = 0;
    try {
        for (; committed < effects.channel_actions.size(); ++committed) {
            auto& action = effects.channel_actions[committed];
            if (!action.channel) continue;
            if (action.close) {
                action.channel->close();
            } else {
                action.channel->commit_reserved(action.reservation, action.value, true);
                action.reservation = 0;
            }
        }
    } catch (...) {
        for (size_t i = committed; i < effects.channel_actions.size(); ++i) {
            auto& action = effects.channel_actions[i];
            if (action.channel && action.reservation != 0)
                action.channel->cancel_reservation(action.reservation);
        }
        effects.channel_actions.clear();
        throw;
    }
    effects.channel_actions.clear();
}
}

void RegisterVM::execute_concurrency(const LIR::LIR_Inst* pc) {
    auto& rm = ResourceManager::getInstance();
    switch (pc->op) {
        case LIR::LIR_Op::ChanInit: {
            const bool bounded = (pc->imm & 1u) != 0;
            const auto policy_value = pc->imm >> 1;
            if (policy_value > static_cast<uint32_t>(LM::Backend::Channel::FullPolicy::DropOldest)) {
                throw std::runtime_error("invalid channel overflow policy");
            }
            const int64_t requested_capacity = bounded ? to_int(registers[pc->a]) : 0;
            if (bounded && requested_capacity <= 0) {
                throw std::runtime_error("bounded channel capacity must be positive");
            }
            if (bounded && static_cast<uint64_t>(requested_capacity) >
                    std::numeric_limits<size_t>::max()) {
                throw std::runtime_error("bounded channel capacity exceeds runtime limits");
            }
            const size_t capacity = bounded ? static_cast<size_t>(requested_capacity) : 0;
            auto policy = static_cast<LM::Backend::Channel::FullPolicy>(policy_value);
            channels.push_back(std::make_unique<LM::Backend::Channel>(capacity, policy, bounded));
            registers[pc->dst] = BOX_PTR(channels.back().get());
            opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(channels.back().get()));
            break;
        }
        case LIR::LIR_Op::ChanDrain: {
            auto* channel = IS_PTR(registers[pc->a])
                ? reinterpret_cast<LM::Backend::Channel*>(UNBOX_PTR(registers[pc->a]))
                : nullptr;
            if (!channel) throw std::runtime_error("channel drain requires a channel");
            const auto mode = static_cast<LIR::Metadata::ChannelDrainMode>(pc->imm);
            if (mode != LIR::Metadata::ChannelDrainMode::BatchNonBlock &&
                mode != LIR::Metadata::ChannelDrainMode::BlockingUntilClose)
                throw std::runtime_error("invalid channel drain mode");
            const auto max_items = pc->b == UINT32_MAX ? 0 : to_int(registers[pc->b]);
            if (max_items < 0) throw std::runtime_error("channel drain limit must not be negative");
            LmList* items = lm_list_new_with_capacity(static_cast<uint64_t>(max_items));
            RegisterValue item = VAL_NIL;
            if (mode == LIR::Metadata::ChannelDrainMode::BlockingUntilClose) {
                while ((max_items == 0 ||
                        static_cast<int64_t>(lm_list_len(items)) < max_items)) {
                    item = channel->recv(get_current_fiber());
                    if (IS_NIL(item)) break;
                    lm_list_append(items, item);
                }
            } else {
                while (static_cast<int64_t>(lm_list_len(items)) < max_items &&
                       channel->poll(item)) {
                    lm_list_append(items, item);
                }
            }
            registers[pc->dst] = BOX_PTR(items);
            break;
        }
        case LIR::LIR_Op::ChanCount: {
            auto* channel = IS_PTR(registers[pc->a])
                ? reinterpret_cast<LM::Backend::Channel*>(UNBOX_PTR(registers[pc->a]))
                : nullptr;
            const auto count = channel
                ? (pc->imm == 0 ? channel->rejected_count() : channel->dropped_count())
                : 0;
            registers[pc->dst] = BOX_INT(static_cast<int64_t>(count));
            break;
        }
        case LIR::LIR_Op::ChannelAlloc: {
            size_t capacity = pc->a == 0 ? 1024 : static_cast<size_t>(pc->a);
            auto channel = std::make_unique<LM::Backend::Channel>(capacity);
            channels.push_back(std::move(channel));
            registers[pc->dst] = BOX_PTR(channels.back().get());
            opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(channels.back().get()));
            break;
        }
        case LIR::LIR_Op::ResourceCreate: {
            if (pc->imm == static_cast<uint32_t>(ResourceType::CHANNEL) && pc->a == UINT32_MAX && pc->b == UINT32_MAX) {
                channels.push_back(std::make_unique<LM::Backend::Channel>(1024));
                registers[pc->dst] = BOX_PTR(channels.back().get());
                opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(channels.back().get()));
                break;
            }
            ResourceType type = static_cast<ResourceType>(to_int(registers[pc->a]));
            std::vector<RegisterValue> create_args;
            if (pc->b != UINT32_MAX) {
                RegisterValue list_val = registers[pc->b];
                if (auto* list = reinterpret_cast<LmList*>(header_if_type(list_val, TYPE_LIST))) {
                    size_t len = lm_list_len(list);
                    for (size_t i = 0; i < len; ++i) {
                        create_args.push_back(lm_list_get(list, i));
                    }
                } else {
                    create_args.push_back(list_val);
                }
            }
            int64_t id = rm.create(type, create_args);
            track_resource(id);
            registers[pc->dst] = (id != -1) ? BOX_INT(id) : VAL_NIL;
            break;
        }
        case LIR::LIR_Op::ResourceCall: {
            int64_t id = to_int(registers[pc->a]);
            ResourceOperation op;
            if (pc->b != UINT32_MAX) {
                op = static_cast<ResourceOperation>(to_int(registers[pc->b]));
            } else {
                op = static_cast<ResourceOperation>(pc->imm);
            }
            
            std::vector<RegisterValue> args;
            args.reserve(8);
            // Unpack arguments from call_args registers
            for (size_t i = 2; i < pc->call_args.size(); ++i) {
                size_t reg_idx = pc->call_args[i];
                if (reg_idx < registers.size()) {
                    RegisterValue val = registers[reg_idx];
                    if (auto* list = reinterpret_cast<LmList*>(header_if_type(val, TYPE_LIST))) {
                        size_t len = lm_list_len(list);
                        for (size_t k = 0; k < len; ++k) {
                            args.push_back(lm_list_get(list, k));
                        }
                    } else if (val != VAL_NIL) {
                        args.push_back(val);
                    }
                }
            }

            if (op == ResourceOperation::SEND || op == ResourceOperation::PUSH)
                for (auto value : args) export_graph(value);
            registers[pc->dst] = rm.call(id, op, args, get_current_fiber());
            break;
        }
        case LIR::LIR_Op::ResourceDestroy: {
            int64_t id = to_int(registers[pc->a]);
            rm.destroy(id);
            untrack_resource(id);
            break;
        }
        case LIR::LIR_Op::ChannelSend: {
            RegisterValue value = (pc->b != UINT32_MAX) ? registers[pc->b] : VAL_NIL;
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                // Cross-thread handoff duplicates the pointer: drop exclusivity.
                share_value(value);
                export_graph(value);
                if (task_effects_) {
                    auto reservation = channel->full_policy ==
                            LM::Backend::Channel::FullPolicy::Block
                        ? channel->reserve_send(true, true)
                        : channel->reserve_deferred_send();
                    if (reservation)
                        task_effects_->channel_actions.push_back(
                            {channel, *reservation, value, false});
                } else {
                    channel->send(value, get_current_fiber());
                }
            }
            break;
        }
        case LIR::LIR_Op::ChannelPush: {
            RegisterValue value = (pc->b != UINT32_MAX) ? registers[pc->b] : VAL_NIL;
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                share_value(value);
                export_graph(value);
                if (task_effects_) {
                    auto reservation = channel->full_policy ==
                            LM::Backend::Channel::FullPolicy::Block
                        ? channel->reserve_send(true, true)
                        : channel->reserve_deferred_send();
                    if (reservation)
                        task_effects_->channel_actions.push_back(
                            {channel, *reservation, value, false});
                } else {
                    channel->send(value, get_current_fiber());
                }
            }
            break;
        }
        case LIR::LIR_Op::ChannelOffer: {
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                RegisterValue value = (pc->b != UINT32_MAX) ? registers[pc->b] : VAL_NIL;
                share_value(value);
                export_graph(value);
                registers[pc->dst] = channel->offer(value) ? VAL_TRUE : VAL_FALSE;
            } else {
                registers[pc->dst] = VAL_FALSE;
            }
            break;
        }
        case LIR::LIR_Op::ChannelRecv:
        case LIR::LIR_Op::ChannelPop: {
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                if (sequential_scheduler_) {
                    // A sequential scheduler cannot satisfy a blocking wait:
                    // degrade to a poll so recv never deadlocks the thread.
                    RegisterValue out = VAL_NIL;
                    registers[pc->dst] = channel->poll(out) ? out : VAL_NIL;
                } else if (task_cancellation_ || task_deadline_ !=
                           std::chrono::steady_clock::time_point::max()) {
                    RegisterValue out = VAL_NIL;
                    const auto status = channel->recv_until(out, task_deadline_,
                        task_cancellation_);
                    if (status == LM::Backend::Channel::ReceiveStatus::Timeout)
                        throw std::runtime_error("concurrent task exceeded its timeout");
                    if (status == LM::Backend::Channel::ReceiveStatus::Cancelled)
                        throw std::runtime_error("concurrent task was cancelled");
                    registers[pc->dst] = status ==
                            LM::Backend::Channel::ReceiveStatus::Item
                        ? out : VAL_NIL;
                } else {
                    registers[pc->dst] = channel->recv(get_current_fiber());
                }
            } else {
                registers[pc->dst] = VAL_NIL;
            }
            break;
        }
        case LIR::LIR_Op::ChannelPoll: {
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                RegisterValue out = VAL_NIL;
                registers[pc->dst] = channel->poll(out) ? out : VAL_NIL;
            } else {
                registers[pc->dst] = VAL_NIL;
            }
            break;
        }
        case LIR::LIR_Op::ChannelClose: {
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                if (task_effects_)
                    task_effects_->channel_actions.push_back({channel, 0, VAL_NIL, true});
                else
                    channel->close();
            }
            registers[pc->dst] = VAL_NIL;
            break;
        }
        case LIR::LIR_Op::StripAcquire: {
            const auto arena = structured_handle(registers[pc->a]);
            const auto length = to_int(registers[pc->b]);
            if (length <= 0) throw std::runtime_error("strip length must be positive");
            const auto deadline = pc->call_args.empty()
                ? static_cast<int64_t>(pc->imm)
                : to_int(registers[pc->call_args[0]]);
            if (deadline < 0)
                throw std::runtime_error("strip acquisition deadline must not be negative");
            const auto token = Memory::structured_concurrency_state().acquire(
                arena, static_cast<uint64_t>(length), static_cast<uint64_t>(deadline),
                active_region_id);
            registers[pc->dst] = make_u64(token);
            break;
        }
        case LIR::LIR_Op::StripRelease: {
            const auto arena = structured_handle(registers[pc->a]);
            const auto token = structured_handle(registers[pc->b]);
            Memory::structured_concurrency_state().release(arena, token);
            break;
        }
        case LIR::LIR_Op::LeaseClose: {
            const auto lease = structured_handle(registers[pc->a]);
            const auto grace = pc->b == UINT32_MAX
                ? static_cast<int64_t>(pc->imm)
                : to_int(registers[pc->b]);
            if (grace < 0) throw std::runtime_error("lease close grace must not be negative");
            Memory::structured_concurrency_state().register_lease(
                lease, static_cast<uint64_t>(grace), active_region_id,
                [lease] {
                    ResourceManager::getInstance().destroy(static_cast<int64_t>(lease));
                });
            break;
        }
        case LIR::LIR_Op::OrderBarrier: {
            const auto mode = LIR::Metadata::order_mode(pc->imm);
            const auto policy = LIR::Metadata::order_error_policy(pc->imm);
            if (static_cast<uint32_t>(mode) >
                    static_cast<uint32_t>(LIR::Metadata::OrderMode::Unordered) ||
                static_cast<uint32_t>(policy) >
                    static_cast<uint32_t>(LIR::Metadata::ErrorPolicy::Partial)) {
                throw std::runtime_error("invalid concurrent order barrier");
            }
            const uint64_t window = mode == LIR::Metadata::OrderMode::Window
                ? static_cast<uint64_t>(to_int(registers[pc->b])) : 1;
            if (mode == LIR::Metadata::OrderMode::Window && window == 0) {
                throw std::runtime_error("concurrent order window must be positive");
            }
            if (policy != scheduler_config.error_policy) {
                throw std::runtime_error("concurrent order policy does not match scheduler policy");
            }
            scheduler_config.order_mode = mode;
            scheduler_config.order_window = window;
            break;
        }
        case LIR::LIR_Op::ChannelHasData: {
            if (IS_PTR(registers[pc->a])) {
                auto* channel = (LM::Backend::Channel*)UNBOX_PTR(registers[pc->a]);
                registers[pc->dst] = channel->has_data() ? VAL_TRUE : VAL_FALSE;
            } else {
                registers[pc->dst] = VAL_FALSE;
            }
            break;
        }
        case LIR::LIR_Op::CapabilityAcquire: {
            const RegisterValue collection = registers[pc->a];
            const uint32_t begin = pc->b;
            const uint32_t end = pc->imm;
            if (end <= begin) throw std::runtime_error("invalid parallel slice capability");
            std::lock_guard<std::mutex> lock(g_capability_mutex);
            for (const auto& capability : slice_capabilities) {
                if (capability.active && capability.collection == collection &&
                    begin < capability.end && capability.begin < end) {
                    throw std::runtime_error("overlapping parallel slice capabilities");
                }
            }
            slice_capabilities.push_back({collection, begin, end, true});
            registers[pc->dst] = make_i64(static_cast<int64_t>(slice_capabilities.size()));
            break;
        }
        case LIR::LIR_Op::CapabilityRelease: {
            std::lock_guard<std::mutex> lock(g_capability_mutex);
            const int64_t token = as_i64(registers[pc->a]);
            if (token <= 0 || static_cast<size_t>(token) > slice_capabilities.size() ||
                !slice_capabilities[static_cast<size_t>(token - 1)].active) {
                throw std::runtime_error("invalid or reused parallel capability token");
            }
            slice_capabilities[static_cast<size_t>(token - 1)].active = false;
            break;
        }
        case LIR::LIR_Op::ParallelInit:
            parallel_config.cores = std::max<uint32_t>(1, pc->a);
            parallel_config.timeout_ms = pc->b;
            parallel_config.grace_ms = LIR::Metadata::concurrency_grace_ms(pc->imm);
            parallel_config.error_policy = LIR::Metadata::concurrency_error_policy(pc->imm);
            parallel_config.timeout_policy = LIR::Metadata::concurrency_timeout_policy(pc->imm);
            parallel_config.started = std::chrono::steady_clock::now();
            scheduler_config = parallel_config;
            task_contexts.clear();
            parallel_execution_ = true;
            registers[pc->dst] = make_i64(1);
            break;
        case LIR::LIR_Op::ParallelSync: {
            for (const auto& context : task_contexts) {
                if (context && context->state == TaskState::RUNNING)
                    throw std::runtime_error("ParallelSync reached before all tasks joined");
            }
            if (parallel_config.timeout_ms != 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - parallel_config.started).count();
                if (static_cast<uint64_t>(elapsed) > parallel_config.timeout_ms &&
                    parallel_config.timeout_policy == LIR::Metadata::ErrorPolicy::Stop) {
                    throw std::runtime_error("parallel block exceeded its timeout");
                }
            }
            break;
        }
        case LIR::LIR_Op::TaskContextAlloc: {
            auto context = std::make_unique<TaskContext>();
            auto* raw = context.get();
            task_contexts.push_back(std::move(context));
            registers[pc->dst] = BOX_PTR(raw);
            opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(raw));
            break;
        }
        case LIR::LIR_Op::TaskContextInit:
            if (IS_PTR(registers[pc->a])) ((TaskContext*)UNBOX_PTR(registers[pc->a]))->state = TaskState::RUNNING;
            break;
        case LIR::LIR_Op::TaskSetField: {
            if (IS_PTR(registers[pc->a])) {
                RegisterValue value;
                if (pc->b != UINT32_MAX) {
                    value = registers[pc->b];
                } else if (pc->dst != UINT32_MAX) {
                    value = registers[pc->dst];
                } else {
                    value = VAL_NIL;
                }
                share_value(value);
                ((TaskContext*)UNBOX_PTR(registers[pc->a]))
                    ->fields[static_cast<int>(pc->imm)] = value;
            }
            break;
        }
        case LIR::LIR_Op::TaskGetField:
            if (IS_PTR(registers[pc->a])) {
                auto* context = (TaskContext*)UNBOX_PTR(registers[pc->a]);
                auto it = context->fields.find(static_cast<int>(pc->imm));
                registers[pc->dst] = it == context->fields.end() ? VAL_NIL : it->second;
            } else {
                registers[pc->dst] = VAL_NIL;
            }
            break;
        case LIR::LIR_Op::TaskGetState: {
            if (IS_PTR(registers[pc->a])) {
                auto* context = (TaskContext*)UNBOX_PTR(registers[pc->a]);
                int64_t s = 0;
                switch (context->state) {
                    case TaskState::INIT:      s = 0; break;
                    case TaskState::RUNNING:   s = 1; break;
                    case TaskState::SLEEPING:  s = 2; break;
                    case TaskState::COMPLETED: s = 3; break;
                }
                registers[pc->dst] = make_i64(s);
            } else {
                registers[pc->dst] = make_i64(0);
            }
            break;
        }
        case LIR::LIR_Op::TaskSetState: {
            if (IS_PTR(registers[pc->a])) {
                auto* context = (TaskContext*)UNBOX_PTR(registers[pc->a]);
                int64_t s = (pc->b != UINT32_MAX) ? as_i64(registers[pc->b])
                                                   : static_cast<int64_t>(pc->imm);
                TaskState new_state;
                switch (s) {
                    case 0:  new_state = TaskState::INIT; break;
                    case 1:  new_state = TaskState::RUNNING; break;
                    case 2:  new_state = TaskState::SLEEPING; break;
                    case 3:  new_state = TaskState::COMPLETED; break;
                    default: new_state = TaskState::INIT; break;
                }
                context->state = new_state;
            }
            break;
        }
        case LIR::LIR_Op::SchedulerInit:
            current_time = 0;
            scheduler_config.cores = std::max<uint32_t>(1, pc->a);
            scheduler_config.timeout_ms = pc->b;
            scheduler_config.grace_ms = LIR::Metadata::concurrency_grace_ms(pc->imm);
            scheduler_config.error_policy = LIR::Metadata::concurrency_error_policy(pc->imm);
            scheduler_config.timeout_policy = LIR::Metadata::concurrency_timeout_policy(pc->imm);
            scheduler_config.order_mode = LIR::Metadata::OrderMode::Strict;
            scheduler_config.order_window = 1;
            scheduler_config.started = std::chrono::steady_clock::now();
            task_contexts.clear();
            parallel_execution_ = false;
            registers[pc->dst] = make_i64(1);
            break;
        case LIR::LIR_Op::SchedulerAddTask:
            break;
        case LIR::LIR_Op::SchedulerTick:
            current_time++;
            break;
        case LIR::LIR_Op::GetTickCount:
            registers[pc->dst] = make_i64(static_cast<int64_t>(current_time));
            break;
        case LIR::LIR_Op::DelayUntil: {
            int64_t target = (pc->a != UINT32_MAX) ? as_i64(registers[pc->a])
                                                   : static_cast<int64_t>(pc->imm);
            if ((int64_t)current_time < target) {
                current_time = static_cast<uint64_t>(target);
            }
            break;
        }
        case LIR::LIR_Op::SchedulerRun: {
            std::vector<RegisterValue> saved_registers(registers.begin(), registers.end());
            const LIR::LIR_Function* saved_func = current_function_;
            const bool parallel_mode = parallel_execution_;
            parallel_execution_ = false;
            auto& registry = LIR::FunctionRegistry::getInstance();

            bool has_worker_context = false;
            for (const auto& context_ptr : task_contexts) {
                if (!context_ptr) continue;
                auto name_it = context_ptr->fields.find(4);
                if (name_it == context_ptr->fields.end() || !IS_PTR(name_it->second)) continue;
                auto* header = reinterpret_cast<ObjHeader*>(UNBOX_PTR(name_it->second));
                if (header->type_id != TYPE_BOX ||
                    reinterpret_cast<LmBox*>(header)->type != LM_BOX_STRING) continue;
                const auto* name = reinterpret_cast<const char*>(
                    reinterpret_cast<LmBox*>(header)->value.as_ptr);
                if (name && std::string_view(name).rfind("worker_", 0) == 0) {
                    has_worker_context = true;
                    break;
                }
            }
            uint32_t num_cores = std::max<uint32_t>(1, scheduler_config.cores);
            if (!parallel_mode && !has_worker_context &&
                scheduler_config.order_mode == LIR::Metadata::OrderMode::Strict) {
                num_cores = 1;
            } else if (!parallel_mode && !has_worker_context &&
                       scheduler_config.order_mode == LIR::Metadata::OrderMode::Window) {
                num_cores = std::min<uint32_t>(num_cores,
                    static_cast<uint32_t>(std::min<uint64_t>(
                        scheduler_config.order_window, UINT32_MAX)));
            }
            std::vector<LM::Backend::Channel*> worker_channels;
            if (has_worker_context) {
                for (const auto& context : task_contexts) {
                    if (!context) continue;
                    auto name_it = context->fields.find(4);
                    auto data_it = context->fields.find(1);
                    if (name_it == context->fields.end() ||
                        data_it == context->fields.end() || !IS_PTR(name_it->second) ||
                        !IS_PTR(data_it->second)) continue;
                    auto* name_header = reinterpret_cast<ObjHeader*>(
                        UNBOX_PTR(name_it->second));
                    if (name_header->type_id != TYPE_BOX ||
                        reinterpret_cast<LmBox*>(name_header)->type != LM_BOX_STRING)
                        continue;
                    const auto* name = reinterpret_cast<const char*>(
                        reinterpret_cast<LmBox*>(name_header)->value.as_ptr);
                    if (name && std::string_view(name).rfind("worker_", 0) == 0)
                        worker_channels.push_back(
                            reinterpret_cast<LM::Backend::Channel*>(
                                UNBOX_PTR(data_it->second)));
                }
            }
            auto wake_worker_channels = [&] {
                for (auto* channel : worker_channels)
                    if (channel) channel->notify_waiters();
                for (const auto& channel : channels)
                    if (channel) channel->notify_waiters();
            };
            const auto task_deadline = scheduler_config.timeout_ms == 0
                ? std::chrono::steady_clock::time_point::max()
                : scheduler_config.started +
                    std::chrono::milliseconds(scheduler_config.timeout_ms);
            if (!parallel_mode && !has_worker_context &&
                scheduler_config.order_mode != LIR::Metadata::OrderMode::Unordered) {
                const size_t window = scheduler_config.order_mode ==
                        LIR::Metadata::OrderMode::Window
                    ? static_cast<size_t>(std::min<uint64_t>(
                        scheduler_config.order_window, task_contexts.size()))
                    : 1;
                std::exception_ptr first_failure;
                bool stop_after_failure = false;

                auto execute_ordered_task = [&](RegisterVM& vm, size_t task_index,
                                            ConcurrentTaskEffects& effects,
                                            std::atomic<bool>* cancellation) {
                    TaskContext* context = task_contexts[task_index].get();
                    if (!context || context->state == TaskState::COMPLETED ||
                        context->cancelled.load()) return;

                    auto name_it = context->fields.find(4);
                    if (name_it == context->fields.end() || !IS_PTR(name_it->second)) {
                        effects.failure = std::make_exception_ptr(
                            std::runtime_error("concurrent task has no callable body"));
                        return;
                    }
                    auto* name_header = reinterpret_cast<ObjHeader*>(UNBOX_PTR(name_it->second));
                    if (name_header->type_id != TYPE_BOX ||
                        reinterpret_cast<LmBox*>(name_header)->type != LM_BOX_STRING) {
                        effects.failure = std::make_exception_ptr(
                            std::runtime_error("concurrent task body name is invalid"));
                        return;
                    }
                    const auto* name = reinterpret_cast<const char*>(
                        reinterpret_cast<LmBox*>(name_header)->value.as_ptr);
                    auto* func = registry.getFunction(name ? name : "");
                    if (!func) {
                        effects.failure = std::make_exception_ptr(
                            std::runtime_error("concurrent task body was not found"));
                        return;
                    }

                    if (vm.registers.size() < saved_registers.size())
                        vm.registers.resize(saved_registers.size(), VAL_NIL);
                    for (size_t i = 0; i < saved_registers.size() &&
                         i < vm.registers.size(); ++i)
                        vm.registers[i] = saved_registers[i];
                    for (const auto& [field, value] : context->fields) {
                        if (field >= 11 &&
                            static_cast<size_t>(field - 8) < vm.registers.size())
                            vm.registers[field - 8] = value;
                    }
                    auto data_it = context->fields.find(1);
                    vm.registers[1] = data_it == context->fields.end()
                        ? VAL_NIL : data_it->second;
                    vm.registers[0] = BOX_PTR(context);
                    auto channel_it = context->fields.find(2);
                    if (channel_it != context->fields.end())
                        vm.registers[2] = channel_it->second;

                    auto* previous_function = vm.current_function_;
                    auto* previous_effects = vm.task_effects_;
                    auto* previous_cancellation = vm.task_cancellation_;
                    const auto previous_deadline = vm.task_deadline_;
                    const bool previous_sequential = vm.sequential_scheduler_;
                    vm.current_function_ = func;
                    vm.task_effects_ = &effects;
                    vm.task_cancellation_ = cancellation;
                    vm.task_deadline_ = task_deadline;
                    vm.sequential_scheduler_ = &vm == this;
                    try {
                        vm.execute_function(*func);
                    } catch (...) {
                        effects.failure = std::current_exception();
                        context->cancelled.store(true);
                        if (cancellation) cancellation->store(true);
                        wake_worker_channels();
                    }
                    vm.current_function_ = previous_function;
                    vm.task_effects_ = previous_effects;
                    vm.task_cancellation_ = previous_cancellation;
                    vm.task_deadline_ = previous_deadline;
                    vm.sequential_scheduler_ = previous_sequential;
                    context->state = TaskState::COMPLETED;
                    if (&vm == this) {
                        for (size_t r = 0; r < 3 && r < vm.registers.size() &&
                             r < saved_registers.size(); ++r)
                            vm.registers[r] = saved_registers[r];
                    }
                };

                const size_t batch_width = std::max<size_t>(1, window);
                for (size_t batch_begin = 0;
                     batch_begin < task_contexts.size() && !stop_after_failure;
                     batch_begin += batch_width) {
                    std::atomic<bool> batch_cancelled{false};
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - scheduler_config.started).count();
                    if (scheduler_config.timeout_ms != 0 &&
                        static_cast<uint64_t>(elapsed) > scheduler_config.timeout_ms) {
                        if (scheduler_config.timeout_policy == LIR::Metadata::ErrorPolicy::Stop) {
                            first_failure = std::make_exception_ptr(
                                std::runtime_error("concurrent block exceeded its timeout"));
                        }
                        break;
                    }
                    const size_t batch_end = std::min(task_contexts.size(),
                        batch_begin + batch_width);
                    std::vector<ConcurrentTaskEffects> effects(batch_end - batch_begin);
                    if (num_cores <= 1 || batch_end - batch_begin <= 1) {
                        for (size_t i = batch_begin; i < batch_end; ++i)
                            execute_ordered_task(*this, i, effects[i - batch_begin],
                                &batch_cancelled);
                    } else {
                        std::atomic<size_t> next_task{batch_begin};
                        const auto worker_count = std::min<size_t>(
                            num_cores, batch_end - batch_begin);
                        std::vector<std::thread> workers;
                        workers.reserve(worker_count);
                        for (size_t worker_index = 0; worker_index < worker_count;
                             ++worker_index) {
                            workers.emplace_back([&, worker_index] {
                                (void)worker_index;
                                RegisterVM worker_vm;
                                worker_vm.heap_parent_ = this;
                                worker_vm.opaque_runtime_pointers = opaque_runtime_pointers;
                                worker_vm.task_cancellation_ = &batch_cancelled;
                                worker_vm.task_deadline_ = task_deadline;
                                {
                                    std::lock_guard<std::recursive_mutex> lock(heap_mutex_);
                                    worker_vm.globals_ = globals_;
                                    worker_vm.initialized_modules_ = initialized_modules_;
                                    for (const auto& entry : vm_allocations)
                                        worker_vm.borrowed_constants.insert(entry.first);
                                }
                                while (true) {
                                    const size_t task_index = next_task.fetch_add(1);
                                    if (task_index >= batch_end) break;
                                    execute_ordered_task(worker_vm, task_index,
                                        effects[task_index - batch_begin],
                                        &batch_cancelled);
                                }
                            });
                        }
                        for (auto& worker : workers)
                            if (worker.joinable()) worker.join();
                    }

                    for (size_t i = batch_begin; i < batch_end; ++i) {
                        auto& task_effects = effects[i - batch_begin];
                        if (task_effects.failure) {
                            try {
                                commit_task_effects(task_effects);
                            } catch (...) {
                                discard_task_effects(task_effects);
                                if (!first_failure)
                                    first_failure = std::current_exception();
                            }
                            if (!first_failure) first_failure = task_effects.failure;
                            if (scheduler_config.error_policy !=
                                LIR::Metadata::ErrorPolicy::Continue) {
                                stop_after_failure = true;
                                break;
                            }
                            continue;
                        }
                        try {
                            commit_task_effects(task_effects);
                        } catch (...) {
                            discard_task_effects(task_effects);
                            if (!first_failure) first_failure = std::current_exception();
                            if (scheduler_config.error_policy !=
                                LIR::Metadata::ErrorPolicy::Continue) {
                                stop_after_failure = true;
                                break;
                            }
                        }
                    }
                    if (stop_after_failure) {
                        for (auto& pending_effects : effects)
                            discard_task_effects(pending_effects);
                    }
                }
                for (auto& task : task_contexts) {
                    if (task && task->state != TaskState::COMPLETED) {
                        task->cancelled.store(true);
                        task->state = TaskState::COMPLETED;
                    }
                }
                current_function_ = saved_func;
                if (first_failure && scheduler_config.error_policy !=
                        LIR::Metadata::ErrorPolicy::Partial)
                    std::rethrow_exception(first_failure);
                break;
            }
            if (num_cores > 1 && task_contexts.size() > 1) {
                std::mutex task_mutex;
                size_t task_index = 0;
                std::vector<std::thread> workers;
                std::exception_ptr task_failure;
                std::atomic<bool> stop_tasks{false};

                for (uint32_t c = 0; c < num_cores; ++c) {
                    workers.emplace_back([&]() {
                        RegisterVM worker_vm;
                        worker_vm.heap_parent_ = this;
                        worker_vm.opaque_runtime_pointers = opaque_runtime_pointers;
                        {
                            std::lock_guard<std::recursive_mutex> lock(heap_mutex_);
                            worker_vm.globals_ = globals_;
                            worker_vm.initialized_modules_ = initialized_modules_;
                            for (const auto& entry : vm_allocations) worker_vm.borrowed_constants.insert(entry.first);
                        }
                        while (true) {
                            TaskContext* context = nullptr;
                            bool timed_out = false;
                            {
                                std::lock_guard<std::mutex> lock(task_mutex);
                                if (stop_tasks.load() || task_index >= task_contexts.size()) break;
                                if (task_deadline !=
                                        std::chrono::steady_clock::time_point::max() &&
                                    std::chrono::steady_clock::now() >= task_deadline) {
                                    if (scheduler_config.timeout_policy !=
                                            LIR::Metadata::ErrorPolicy::Partial &&
                                        !task_failure) {
                                        task_failure = std::make_exception_ptr(
                                            std::runtime_error(
                                                "concurrent block exceeded its timeout"));
                                    }
                                    stop_tasks.store(true);
                                    timed_out = true;
                                } else {
                                    context = task_contexts[task_index++].get();
                                }
                            }
                            if (timed_out) {
                                wake_worker_channels();
                                break;
                            }
                            if (!context || context->state == TaskState::COMPLETED || context->cancelled.load()) continue;

                            auto name_it = context->fields.find(4);
                            if (name_it == context->fields.end()) continue;
                            std::string func_name = "";
                            if (IS_PTR(name_it->second)) {
                                ObjHeader* h = (ObjHeader*)UNBOX_PTR(name_it->second);
                                if (h->type_id == TYPE_BOX && ((LmBox*)h)->type == LM_BOX_STRING) {
                                    func_name = (char*)((LmBox*)h)->value.as_ptr;
                                }
                            }
                            auto* func = registry.getFunction(func_name);
                            if (!func) continue;

                            auto run_once = [&](RegisterValue field1) {
                                if (context->cancelled.load() || stop_tasks.load()) return;
                                // Capture slots can live above the default 1024-register
                                // window when the spawning function is large. Expand
                                // before restoring them, not after first invocation.
                                if (worker_vm.registers.size() < saved_registers.size())
                                    worker_vm.registers.resize(saved_registers.size(), VAL_NIL);
                                for (size_t i = 0; i < saved_registers.size() && i < worker_vm.registers.size(); ++i) {
                                    worker_vm.registers[i] = saved_registers[i];
                                }
                                for (const auto& [field,value] : context->fields)
                                    if(field >= 11 && static_cast<size_t>(field-8) < worker_vm.registers.size()) worker_vm.registers[field-8]=value;
                                worker_vm.registers[1] = field1;
                                worker_vm.registers[0] = BOX_PTR(context);
                                auto ch = context->fields.find(2);
                                if (ch != context->fields.end()) worker_vm.registers[2] = ch->second;
                                worker_vm.current_function_ = func;
                                try {
                                    worker_vm.execute_function(*func);
                                } catch (...) {
                                    {
                                        std::lock_guard<std::mutex> lock(task_mutex);
                                        if (scheduler_config.error_policy !=
                                                LIR::Metadata::ErrorPolicy::Partial &&
                                            !task_failure)
                                            task_failure = std::current_exception();
                                        if (scheduler_config.error_policy !=
                                            LIR::Metadata::ErrorPolicy::Continue)
                                            stop_tasks.store(true);
                                    }
                                    context->cancelled.store(true);
                                    if (stop_tasks.load()) wake_worker_channels();
                                }
                            };

                            auto data_it = context->fields.find(1);
                            if (func_name.rfind("worker_", 0) == 0) {
                                if (data_it != context->fields.end() && IS_PTR(data_it->second)) {
                                    auto* channel = (LM::Backend::Channel*)UNBOX_PTR(data_it->second);
                                    // Block until the source closes: a poll loop
                                    // exits on the first transient empty read and
                                    // silently drops messages still in flight.
                                    for (;;) {
                                        if (context->cancelled.load() || stop_tasks.load()) break;
                                        RegisterValue item = VAL_NIL;
                                        auto status = channel->recv_until(item, task_deadline,
                                            &stop_tasks);
                                        if (status == LM::Backend::Channel::ReceiveStatus::Item) {
                                            if (IS_NIL(item)) break;
                                            run_once(item);
                                        } else if (status ==
                                                   LM::Backend::Channel::ReceiveStatus::Timeout) {
                                            {
                                                std::lock_guard<std::mutex> lock(task_mutex);
                                                if (scheduler_config.timeout_policy !=
                                                        LIR::Metadata::ErrorPolicy::Partial &&
                                                    !task_failure)
                                                    task_failure = std::make_exception_ptr(
                                                        std::runtime_error(
                                                            "concurrent block exceeded its timeout"));
                                                stop_tasks.store(true);
                                            }
                                            wake_worker_channels();
                                            break;
                                        } else {
                                            break;
                                        }
                                    }
                                } else if (data_it != context->fields.end() && IS_INT(data_it->second)) {
                                    RegisterValue item = VAL_NIL;
                                    do {
                                        if (context->cancelled.load() || stop_tasks.load()) break;
                                        item = rm.call(to_int(data_it->second), ResourceOperation::POLL,
                                                       {}, nullptr);
                                        if (!IS_NIL(item)) run_once(item);
                                    } while (!IS_NIL(item));
                                }
                            } else {
                                run_once(data_it == context->fields.end() ? VAL_NIL : data_it->second);
                            }
                            context->state = TaskState::COMPLETED;
                        }
                    });
                }
                for (auto& w : workers) {
                    if (w.joinable()) w.join();
                }
                for (auto& context : task_contexts) {
                    if (context && context->state != TaskState::COMPLETED) {
                        context->cancelled.store(true);
                        context->state = TaskState::COMPLETED;
                    }
                }
                if (task_failure) {
                    current_function_ = saved_func;
                    std::rethrow_exception(task_failure);
                }
            } else {
                std::exception_ptr task_failure;
                std::atomic<bool> stop_tasks{false};
                const bool previous_sequential_scheduler = sequential_scheduler_;
                auto* previous_cancellation = task_cancellation_;
                const auto previous_deadline = task_deadline_;
                sequential_scheduler_ = true;
                task_cancellation_ = &stop_tasks;
                task_deadline_ = task_deadline;
                for (auto& context_ptr : task_contexts) {
                if (stop_tasks.load()) break;
                if (scheduler_config.timeout_ms != 0) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - scheduler_config.started).count();
                    if (static_cast<uint64_t>(elapsed) > scheduler_config.timeout_ms) {
                        if (scheduler_config.timeout_policy == LIR::Metadata::ErrorPolicy::Continue) {
                            if (!task_failure)
                                task_failure = std::make_exception_ptr(
                                    std::runtime_error("concurrent block exceeded its timeout"));
                            continue;
                        }
                        if (scheduler_config.timeout_policy ==
                            LIR::Metadata::ErrorPolicy::Stop)
                            task_failure = std::make_exception_ptr(
                                std::runtime_error("concurrent block exceeded its timeout"));
                        break; // Stop and Partial both stop scheduling new work.
                    }
                }
                TaskContext* context = context_ptr.get();
                if (!context || context->state == TaskState::COMPLETED || context->cancelled.load()) continue;
                auto name_it = context->fields.find(4);
                if (name_it == context->fields.end()) continue;

                std::string func_name = "";
                if (IS_PTR(name_it->second)) {
                    ObjHeader* h = (ObjHeader*)UNBOX_PTR(name_it->second);
                    if (h->type_id == TYPE_BOX && ((LmBox*)h)->type == LM_BOX_STRING) {
                        func_name = (char*)((LmBox*)h)->value.as_ptr;
                    }
                }

                auto* func = registry.getFunction(func_name);
                if (!func) continue;

                auto run_once = [&](RegisterValue field1) {
                    if (context->cancelled.load() || stop_tasks.load()) return;
                    for (size_t i = 0; i < saved_registers.size() && i < registers.size(); ++i) {
                        registers[i] = saved_registers[i];
                    }
                    for (const auto& [field,value] : context->fields)
                        if(field >= 11 && static_cast<size_t>(field-8) < registers.size()) registers[field-8]=value;
                    registers[1] = field1;
                    registers[0] = BOX_PTR(context);
                    auto ch = context->fields.find(2);
                    if (ch != context->fields.end()) registers[2] = ch->second;
                    current_function_ = func;
                    try {
                        execute_function(*func);
                    } catch (...) {
                        if (scheduler_config.error_policy != LIR::Metadata::ErrorPolicy::Partial && !task_failure)
                            task_failure = std::current_exception();
                        if (scheduler_config.error_policy != LIR::Metadata::ErrorPolicy::Continue)
                            stop_tasks.store(true);
                        context->cancelled.store(true);
                        if (stop_tasks.load()) wake_worker_channels();
                    }
                    // Registers 0..2 are scheduler control slots (context, item,
                    // channel). Restore the enclosing function's values after
                    // each sequential task or worker invocation; otherwise a
                    // captured outer variable stored in r0..r2 is clobbered.
                    for (size_t r = 0; r < 3 && r < registers.size() && r < saved_registers.size(); ++r)
                        registers[r] = saved_registers[r];
                };

                auto data_it = context->fields.find(1);
                if (func_name.rfind("worker_", 0) == 0) {
                    if (data_it != context->fields.end() && IS_PTR(data_it->second)) {
                        auto* channel = (LM::Backend::Channel*)UNBOX_PTR(data_it->second);
                        for (;;) {
                            if (context->cancelled.load() || stop_tasks.load()) break;
                            RegisterValue item = VAL_NIL;
                            const auto status = channel->recv_until(item, task_deadline,
                                &stop_tasks);
                            if (status == LM::Backend::Channel::ReceiveStatus::Item) {
                                if (IS_NIL(item)) break;
                                run_once(item);
                            } else if (status ==
                                       LM::Backend::Channel::ReceiveStatus::Timeout) {
                                if (scheduler_config.timeout_policy !=
                                    LIR::Metadata::ErrorPolicy::Partial && !task_failure)
                                    task_failure = std::make_exception_ptr(
                                        std::runtime_error(
                                            "concurrent block exceeded its timeout"));
                                stop_tasks.store(true);
                                wake_worker_channels();
                                break;
                            } else {
                                break;
                            }
                        }
                    } else if (data_it != context->fields.end() && IS_INT(data_it->second)) {
                        RegisterValue item = VAL_NIL;
                        do {
                            if (context->cancelled.load()) break;
                            item = rm.call(to_int(data_it->second), ResourceOperation::POLL,
                                           {}, get_current_fiber());
                            if (!IS_NIL(item)) run_once(item);
                        } while (!IS_NIL(item));
                    }
                } else {
                    run_once(data_it == context->fields.end() ? VAL_NIL : data_it->second);
                }
                context->state = TaskState::COMPLETED;
            }
                sequential_scheduler_ = previous_sequential_scheduler;
            task_cancellation_ = previous_cancellation;
            task_deadline_ = previous_deadline;
            for (auto& context : task_contexts) {
                if (context && context->state != TaskState::COMPLETED) {
                    context->cancelled.store(true);
                    context->state = TaskState::COMPLETED;
                }
            }
                if (task_failure) {
                    current_function_ = saved_func;
                    std::rethrow_exception(task_failure);
                }
            }
            // Captured registers are the structured task environment. Keep
            // mutations made by completed tasks; restoring saved_registers
            // here previously discarded all task results at the join point.
            current_function_ = saved_func;
            break;
        }
        default:
            throw std::runtime_error(
                "VM: execute_concurrency: unsupported opcode " +
                std::to_string(static_cast<int>(pc->op)));
    }
}

} // namespace Register
} // namespace VM
} // namespace Backend
} // namespace LM

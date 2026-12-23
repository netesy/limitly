#include "../register.hh"
#include "../resource_manager.hh"
#include "../../../lir/function_registry.hh"
#include "../../../lir/builtin_functions.hh"
#include "../../../frontend/module_manager.hh"
#include "../../../runtime/lymarrt/lymarrt.h"
#include "../vm_runtime.hh"
#include "../vm_value.hh"
#include "../vm_tuple.hh"
#include "../vm_list.hh"
#include "../vm_dict.hh"
#include "../constant_utils.hh"
#include "../compiled_resolver.hh"
#include "../../../profiler.hh"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

static uint64_t platform_peak_rss_kb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<uint64_t>(pmc.PeakWorkingSetSize) / 1024ULL;
    }
    return 0;
#else
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
#ifdef __APPLE__
        return static_cast<uint64_t>(ru.ru_maxrss) / 1024ULL;
#else
        return static_cast<uint64_t>(ru.ru_maxrss);
#endif
    }
    return 0;
#endif
}

namespace LM {
namespace Backend {
namespace VM {
namespace Register {

RegisterValue RegisterVM::call_interpreted(const std::string& name,
                                            const std::vector<RegisterValue>& args) {
    auto* function = LIR::FunctionRegistry::getInstance().getFunction(name);
    if (!function) throw std::runtime_error("Missing interpreted function: " + name);
    return call_interpreted(function, args);
}

RegisterValue RegisterVM::call_interpreted(const LIR::LIR_Function* function,
                                            const std::vector<RegisterValue>& args) {
    return call_interpreted(function, args.data(), args.size());
}

RegisterValue RegisterVM::call_interpreted(const LIR::LIR_Function* function,
                                            const RegisterValue* args,
                                            size_t arg_count) {
    if (!function) throw std::runtime_error("Missing interpreted function");
    if (function->name.size() >= 9 && function->name.compare(function->name.size() - 9, 9, ".__init__") == 0) {
        if (initialized_modules_.count(function->name)) {
            return VAL_NIL;
        }
        initialized_modules_.insert(function->name);
    }
    ProfileScope prof_scope(function->name);

    for (size_t i = 0; i < arg_count; ++i) {
        RegisterValue value = args[i];
        if (IS_PTR(value)) {
            // The callee may retain arguments; duplication loses exclusivity.
            share_value(value);
            register_native_allocation(value);
        }
    }
    size_t caller_depth = vm_region_stack.size();
    uint64_t caller_region = active_region_id;
    invocation_parents.push_back(caller_region);

    size_t caller_fp = frame_pointer_;
    size_t caller_size = registers.size();
    const auto* caller_function = current_function_;

    size_t reg_count = std::max({(size_t)function->register_count, arg_count, (size_t)1});
    size_t callee_fp = caller_fp + caller_size;
    if (callee_fp + reg_count + 64 > register_stack_.size()) {
        size_t new_cap = (callee_fp + reg_count + 64) * 2;
        register_stack_.resize(new_cap, VAL_NIL);
        registers = RegisterSpan(register_stack_.data() + caller_fp, caller_size);
    }

    frame_pointer_ = callee_fp;
    registers = RegisterSpan(register_stack_.data() + callee_fp, reg_count);
    for (size_t i = 0; i < arg_count; ++i) {
        registers[i] = args[i];
    }
    for (size_t i = arg_count; i < reg_count; ++i) {
        registers[i] = VAL_NIL;
    }
    current_function_ = function;

    try {
        // The registry already owns the immutable instructions and type maps.
        execute_instructions(*function, 0, function->instructions.size());
        auto result = registers[0];
        if (IS_PTR(result)) {
            register_native_allocation(result);
            promote_graph(result, caller_region);
        }
        while (vm_region_stack.size() > caller_depth) exit_region();
        invocation_parents.pop_back();
        frame_pointer_ = caller_fp;
        registers = RegisterSpan(register_stack_.data() + caller_fp, caller_size);
        current_function_ = caller_function;
        return result;
    } catch (...) {
        while (vm_region_stack.size() > caller_depth) exit_region();
        invocation_parents.pop_back();
        frame_pointer_ = caller_fp;
        registers = RegisterSpan(register_stack_.data() + caller_fp, caller_size);
        current_function_ = caller_function;
        throw;
    }
}

void RegisterVM::execute_calls(const LIR::LIR_Inst* pc) {
    if (pc->op == LIR::LIR_Op::CallBuiltin && pc->dst == UINT32_MAX) {
        // Builtins may return boxed values even when the caller discards them.
        // Use a real temporary destination, then retain ownership for cleanup.
        auto temporary = *pc;
        const auto original_size = registers.size();
        temporary.dst = static_cast<LIR::Reg>(original_size);
        registers.push_back(VAL_NIL);
        try {
            execute_calls(&temporary);
            register_native_allocation(registers[temporary.dst]);
            registers.resize(original_size);
        } catch (...) {
            registers.resize(original_size);
            throw;
        }
        return;
    }

    ResourceManager::getInstance().setCurrentFiber(get_current_fiber());
    if (pc->op == LIR::LIR_Op::Call && !LIR::BuiltinUtils::isBuiltinFunction(pc->func_name)) {
        const auto* target = pc->cached_function;
        if (!target) {
            if (!CompiledResolver::getInstance().dispatch(pc->func_name, *pc, registers, this)) {
                auto* rf = LIR::FunctionRegistry::getInstance().getFunction(pc->func_name);
                if (rf) {
                    target = rf;
                    pc->cached_function = target;
                    pc->cached_param_count = rf->param_count;
                }
            } else {
                return;
            }
        }
        if (target) {
            size_t caller_fp = frame_pointer_;
            size_t caller_size = registers.size();
            size_t arg_count = pc->call_args.size();
            size_t reg_count = std::max({(size_t)target->register_count, arg_count, (size_t)1});
            size_t callee_fp = caller_fp + caller_size;

            if (__builtin_expect(callee_fp + reg_count + 64 > register_stack_.size(), 0)) {
                size_t new_cap = (callee_fp + reg_count + 64) * 2;
                                register_stack_.resize(new_cap, VAL_NIL);
             }

            for (size_t i = 0; i < arg_count; ++i) {
                uint32_t r = pc->call_args[i];
                register_stack_[callee_fp + i] = (r < caller_size) ? register_stack_[caller_fp + r] : VAL_NIL;
            }
            for (size_t i = arg_count; i < reg_count; ++i) {
                register_stack_[callee_fp + i] = VAL_NIL;
            }

            frame_pointer_ = callee_fp;
            registers = RegisterSpan(register_stack_.data() + callee_fp, reg_count);
            const auto* caller_func = current_function_;
            current_function_ = target;

            size_t caller_depth = vm_region_stack.size();
            uint64_t caller_region = active_region_id;
            invocation_parents.push_back(caller_region);

            try {
                execute_instructions(*target, 0, target->instructions.size());
                auto result = registers[0];
                if (IS_PTR(result)) {
                    register_native_allocation(result);
                    promote_graph(result, caller_region);
                }
                while (vm_region_stack.size() > caller_depth) exit_region();
                invocation_parents.pop_back();

                frame_pointer_ = caller_fp;
                registers = RegisterSpan(register_stack_.data() + caller_fp, caller_size);
                current_function_ = caller_func;
                if (pc->dst != UINT32_MAX && pc->dst < caller_size) {
                    registers[pc->dst] = result;
                }
                return;
            } catch (...) {
                while (vm_region_stack.size() > caller_depth) exit_region();
                invocation_parents.pop_back();
                frame_pointer_ = caller_fp;
                registers = RegisterSpan(register_stack_.data() + caller_fp, caller_size);
                current_function_ = caller_func;
                throw;
            }
        }
    }
    if (pc->op == LIR::LIR_Op::Call || pc->op == LIR::LIR_Op::CallBuiltin) {
        auto builtin = LIR::LIRBuiltinFunctions::getInstance().getFunction(pc->func_name);
        if (builtin && !builtin->acceptsArgumentCount(pc->call_args.size()))
            throw std::runtime_error("Builtin argument count mismatch: " + pc->func_name);
    }
    switch (pc->op) {
        case LIR::LIR_Op::CallBuiltin:
        case LIR::LIR_Op::Call: {
            auto& func_manager = LIR::LIRFunctionManager::getInstance();
            // Length queries must inspect the runtime header, never copy a graph.
            // Keep unsupported types on the existing builtin validation path.
            if (pc->call_args.size() == 1 &&
                (pc->func_name == "len" || pc->func_name == "_builtin_string_byte_len")) {
                auto value = registers[pc->call_args[0]];
                auto* header = IS_PTR(value) ? static_cast<ObjHeader*>(UNBOX_PTR(value)) : nullptr;
                bool handled = false;
                uint64_t length = 0;
                if (header && header->type_id == TYPE_STRING) {
                    length = reinterpret_cast<LmStringHeader*>(header)->len;
                    handled = true;
                } else if (pc->func_name == "len") {
                    if (header && header->type_id == TYPE_LIST) {
                        length = reinterpret_cast<LmList*>(header)->size;
                        handled = true;
                    } else if (header && header->type_id == TYPE_DICT) {
                        length = reinterpret_cast<LmDict*>(header)->size;
                        handled = true;
                    } else if (value == VAL_NIL) {
                        handled = true;
                    }
                }
                if (handled) {
                    registers[pc->dst] = make_i64(length);
                    break;
                }
            }
            bool is_builtin_target = (pc->op == LIR::LIR_Op::CallBuiltin) ||
                                     (pc->func_name.rfind("_builtin_", 0) == 0) ||
                                     LIR::BuiltinUtils::isBuiltinFunction(pc->func_name);

            if (is_builtin_target && LIR::BuiltinUtils::isBuiltinFunction(pc->func_name)) {
                ProfileScope prof_scope(pc->func_name);
                // Native fast-path for LmStringHeader string builtins
                auto get_hdr = [this](uint32_t r) -> LmStringHeader* {
                    RegisterValue val = registers[r];
                    if (!IS_PTR(val)) return nullptr;
                    ObjHeader* h = (ObjHeader*)UNBOX_PTR(val);
                    if (!h) return nullptr;
                    if (h->type_id == TYPE_STRING) return (LmStringHeader*)h;
                    if (h->type_id == TYPE_BOX && ((LmBox*)h)->type == LM_BOX_STRING) {
                        const char* cstr = (const char*)((LmBox*)h)->value.as_ptr;
                        return lm_str_from_bytes(cstr ? cstr : "", cstr ? strlen(cstr) : 0);
                    }
                    return nullptr;
                };

                const std::string& fname = pc->func_name;
                bool handled = false;
                if (fname == "_builtin_string_join" || fname == "_builtin_list_slice" || fname == "_builtin_string_hash_bytes") {
                    std::vector<LmValue> args;
                    for (auto reg : pc->call_args) args.push_back(registers[reg]);
                    registers[pc->dst] = Backend::Native::host_api().helper(this,
                        static_cast<uint32_t>(Backend::Native::Helper::Builtin),
                        VAL_NIL, VAL_NIL, VAL_NIL, fname.c_str(), args.data(), args.size());
                    handled = true;
                } else if (fname == "_builtin_list_bulk_fill_i64" && pc->call_args.size() >= 3) {
                    RegisterValue list_val = registers[pc->call_args[0]];
                    RegisterValue n_val = registers[pc->call_args[1]];
                    RegisterValue seed_val = registers[pc->call_args[2]];
                    int64_t n = IS_INT(n_val) ? UNBOX_INT(n_val) : as_i64(n_val);
                    int64_t seed0 = IS_INT(seed_val) ? UNBOX_INT(seed_val) : as_i64(seed_val);
                    if (IS_PTR(list_val) && n > 0) {
                        ObjHeader* h = (ObjHeader*)UNBOX_PTR(list_val);
                        if (h && h->type_id == TYPE_LIST) {
                            LmList* list = (LmList*)h;
                            if ((int64_t)list->capacity < n) lm_list_reserve(list, (uint64_t)n);
                            uint64_t seed = (uint64_t)seed0;
                            for (int64_t i = 0; i < n; i++) {
                                seed = (seed * 1103515245ULL + 12345ULL) & 0x7fffffffULL;
                                list->data[i] = make_i64((int64_t)(seed % 1000000ULL));
                            }
                            list->size = (uint64_t)n;
                        }
                    }
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size()) registers[pc->dst] = VAL_NIL;
                    handled = true;
                } else if (fname == "_builtin_peak_rss_kb") {
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size())
                        registers[pc->dst] = make_i64(static_cast<int64_t>(platform_peak_rss_kb()));
                    handled = true;
                } else if (fname == "_builtin_live_allocations") {
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size())
                        registers[pc->dst] = make_i64(static_cast<int64_t>(this->live_allocation_count()));
                    handled = true;
                } else if (fname == "_builtin_list_reserve" && pc->call_args.size() >= 2) {
                    RegisterValue list_val = registers[pc->call_args[0]];
                    RegisterValue cap_val = registers[pc->call_args[1]];
                    if (IS_PTR(list_val)) {
                        ObjHeader* h = (ObjHeader*)UNBOX_PTR(list_val);
                        if (h && h->type_id == TYPE_LIST) {
                            int64_t cap = IS_INT(cap_val) ? UNBOX_INT(cap_val) : as_i64(cap_val);
                            if (cap > 0) lm_list_reserve((LmList*)h, static_cast<uint64_t>(cap));
                        }
                    }
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size()) registers[pc->dst] = VAL_NIL;
                    handled = true;
                } else if (fname == "_builtin_list_pop" && pc->call_args.size() >= 1) {
                    RegisterValue list_val = registers[pc->call_args[0]];
                    RegisterValue popped = VAL_NIL;
                    if (IS_PTR(list_val)) {
                        ObjHeader* h = (ObjHeader*)UNBOX_PTR(list_val);
                        if (h && h->type_id == TYPE_LIST) {
                            LmList* list = (LmList*)h;
                            if (list->size > 0) {
                                popped = list->data[list->size - 1];
                                list->size -= 1;
                            }
                        }
                    }
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size()) registers[pc->dst] = popped;
                    handled = true;
                } else if (fname == "_builtin_list_with_capacity" && pc->call_args.size() >= 1) {
                    RegisterValue cap_val = registers[pc->call_args[0]];
                    int64_t cap = IS_INT(cap_val) ? UNBOX_INT(cap_val) : as_i64(cap_val);
                    if (cap < 0) cap = 0;
                    LmList* list = lm_list_new_with_capacity(static_cast<uint64_t>(cap));
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size()) {
                        registers[pc->dst] = BOX_PTR(list);
                        register_native_allocation(registers[pc->dst]);
                    }
                    handled = true;
                } else if (fname == "_builtin_string_from_cstr" && pc->call_args.size() >= 1) {
                    RegisterValue arg = registers[pc->call_args[0]];
                    const char* cstr = nullptr;
                    if (IS_PTR(arg)) {
                        ObjHeader* h = (ObjHeader*)UNBOX_PTR(arg);
                        if (h->type_id == TYPE_FOREIGN_PTR) cstr = (const char*)((ObjForeignPtr*)h)->ptr;
                        else if (h->type_id == TYPE_STRING) cstr = (const char*)((LmStringHeader*)h)->data;
                        else if (h->type_id == TYPE_BOX && ((LmBox*)h)->type == LM_BOX_STRING) {
                            cstr = (const char*)((LmBox*)h)->value.as_ptr;
                        }
                    } else if (is_integer(arg)) {
                        cstr = (const char*)(uintptr_t)as_i64(arg);
                    }
                    if (!cstr) {
                        registers[pc->dst] = BOX_PTR(lm_str_from_bytes("", 0));
                    } else {
                        registers[pc->dst] = BOX_PTR(lm_str_from_bytes(cstr, strlen(cstr)));
                    }
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if (fname == "_builtin_string_to_cstr" && pc->call_args.size() >= 1) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    if (!str || str->len == 0) {
                        auto result = allocate_raw_memory(1);
                        if (IS_PTR(result)) {
                            auto* raw = static_cast<ObjForeignPtr*>(UNBOX_PTR(result));
                            static_cast<char*>(raw->ptr)[0] = '\0';
                        }
                        registers[pc->dst] = result;
                    } else {
                        auto result = allocate_raw_memory(str->len + 1);
                        if (IS_PTR(result)) {
                            auto* raw = static_cast<ObjForeignPtr*>(UNBOX_PTR(result));
                            if (str->len) std::memcpy(raw->ptr, str->data, str->len);
                            static_cast<char*>(raw->ptr)[str->len] = '\0';
                        }
                        registers[pc->dst] = result;
                    }
                    handled = true;
                } else if ((fname == "_builtin_substring" || fname == "substring") && pc->call_args.size() >= 3) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    int64_t start = as_i64(registers[pc->call_args[1]]);
                    int64_t end = as_i64(registers[pc->call_args[2]]);
                    LmStringHeader* res = lm_str_substring(str, start, end);
                    registers[pc->dst] = BOX_PTR(res);
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if (fname == "_builtin_string_byte_at" && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    int64_t idx = as_i64(registers[pc->call_args[1]]);
                    registers[pc->dst] = make_i64(lm_str_byte_at(str, idx >= 0 ? (uint64_t)idx : UINT64_MAX));
                    handled = true;
                } else if ((fname == "_builtin_string_index_of" || fname == "index_of") && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* sub = get_hdr(pc->call_args[1]);
                    registers[pc->dst] = make_i64(lm_str_index_of(str, sub));
                    handled = true;
                } else if ((fname == "_builtin_string_contains" || fname == "contains") && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* sub = get_hdr(pc->call_args[1]);
                    registers[pc->dst] = lm_str_contains(str, sub) ? VAL_TRUE : VAL_FALSE;
                    handled = true;
                } else if ((fname == "_builtin_string_starts_with" || fname == "starts_with") && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* pre = get_hdr(pc->call_args[1]);
                    registers[pc->dst] = lm_str_starts_with(str, pre) ? VAL_TRUE : VAL_FALSE;
                    handled = true;
                } else if ((fname == "_builtin_string_ends_with" || fname == "ends_with") && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* sfx = get_hdr(pc->call_args[1]);
                    registers[pc->dst] = lm_str_ends_with(str, sfx) ? VAL_TRUE : VAL_FALSE;
                    handled = true;
                } else if ((fname == "_builtin_string_trim" || fname == "trim") && pc->call_args.size() >= 1) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* res = lm_str_trim(str);
                    registers[pc->dst] = BOX_PTR(res);
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if ((fname == "_builtin_string_to_lower" || fname == "to_lower") && pc->call_args.size() >= 1) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* res = lm_str_to_lower(str);
                    registers[pc->dst] = BOX_PTR(res);
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if ((fname == "_builtin_string_to_upper" || fname == "to_upper") && pc->call_args.size() >= 1) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* res = lm_str_to_upper(str);
                    registers[pc->dst] = BOX_PTR(res);
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if (fname == "_builtin_string_replace" && pc->call_args.size() >= 3) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    LmStringHeader* old_sub = get_hdr(pc->call_args[1]);
                    LmStringHeader* new_sub = get_hdr(pc->call_args[2]);
                    LmStringHeader* res = lm_str_replace(str, old_sub, new_sub);
                    registers[pc->dst] = BOX_PTR(res);
                    register_native_allocation(registers[pc->dst]);
                    handled = true;
                } else if (fname == "_builtin_string_decode_next" && pc->call_args.size() >= 2) {
                    LmStringHeader* str = get_hdr(pc->call_args[0]);
                    int64_t offset = as_i64(registers[pc->call_args[1]]);
                    uint64_t res = lm_str_decode_next(str, offset >= 0 ? (uint64_t)offset : 0);
                    registers[pc->dst] = make_i64((int64_t)res);
                    handled = true;
                } else if (fname == "print") {
                    for (size_t i = 0; i < pc->call_args.size(); ++i) {
                        if (i > 0) std::cout << ' ';
                        auto arg_lang = get_register_language_type(pc->call_args[i]);
                        if (arg_lang && is_decimal_type(arg_lang)) {
                            auto text = register_to_value_ptr(registers[pc->call_args[i]], arg_lang)->toString();
                            std::cout.write(text.data(), text.size());
                        } else {
                            LmStringHeader* s = lm_value_to_string(registers[pc->call_args[i]]);
                            if (s) {
                                std::cout.write(s->data, s->len);
                                lm_str_free(s);
                            } else {
                                std::cout << "nil";
                            }
                        }
                    }
                    std::cout << std::endl;
                    registers[pc->dst] = VAL_NIL;
                    handled = true;
                } else if (fname == "channel") {
                    size_t cap = 1024;
                    if (!pc->call_args.empty() && pc->call_args[0] < registers.size()) {
                        int64_t c = as_i64(registers[pc->call_args[0]]);
                        if (c > 0) cap = static_cast<size_t>(c);
                    }
                    auto ch = std::make_unique<LM::Backend::Channel>(cap);
                    channels.push_back(std::move(ch));
                    if (pc->dst != UINT32_MAX && pc->dst < registers.size()) {
                        registers[pc->dst] = BOX_PTR(channels.back().get());
                        opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(channels.back().get()));
                    }
                    handled = true;
                } else if (fname.rfind("gpu_", 0) == 0) {
                    execute_gpu(pc);
                    handled = true;
                }

                if (!handled) {
                    // Fallback for general builtins (print, input, time, etc.)
                    std::vector<ValuePtr> args;
                    args.reserve(pc->call_args.size());
                    for (auto arg_reg : pc->call_args) {
                        args.push_back(register_to_value_ptr(registers[arg_reg], get_register_language_type(arg_reg)));
                    }
                    try {
                        ValuePtr result = LIR::BuiltinUtils::callBuiltinFunction(pc->func_name, args);
                        registers[pc->dst] = LM::Backend::VM::compiler_value_to_backend_value(result);
                    } catch (const std::exception& e) {
                        throw std::runtime_error("Builtin function '" + pc->func_name + "' error: " + e.what());
                    }
                }
                break;
            }

            // Native resolvers receive raw register pointers; any retained
            // string loses exclusive ownership conservatively.
            if (!is_builtin_target) {
                for (auto arg_reg : pc->call_args)
                    if (arg_reg < registers.size()) share_value(registers[arg_reg]);
            }

            if (CompiledResolver::getInstance().dispatch(pc->func_name, *pc, registers, this)) {
                break;
            }

            if (func_manager.hasFunction(pc->func_name)) {
                auto func = func_manager.getFunction(pc->func_name);
                size_t expected_total = func->getParameters().size();
                // Cache pure interpreted Call sites (registry pointer is stable
                // for the lifetime of the compiled function).
                const LIR::LIR_Function* cacheable = nullptr;
                if (pc->op == LIR::LIR_Op::Call) {
                    cacheable = LIR::FunctionRegistry::getInstance().getFunction(pc->func_name);
                    if (cacheable) call_site_cache_[pc] = CachedCallSite{cacheable, expected_total};
                }
                call_args_scratch_.clear();
                for (auto arg_reg : pc->call_args) {
                    if (arg_reg < registers.size()) {
                        call_args_scratch_.push_back(registers[arg_reg]);
                    } else {
                        call_args_scratch_.push_back(VAL_NIL);
                    }
                }
                while (call_args_scratch_.size() < expected_total) {
                    call_args_scratch_.push_back(VAL_NIL);
                }

                auto return_value = cacheable ? call_interpreted(cacheable, call_args_scratch_.data(), call_args_scratch_.size())
                                              : call_interpreted(pc->func_name, call_args_scratch_);
                if (pc->dst != UINT32_MAX) registers[pc->dst] = return_value;
            } else if (pc->func_name == "channel") {
                // Allocate a real runtime Channel pointer boxed as a pointer!
                auto channel = std::make_unique<LM::Backend::Channel>(1024);
                channels.push_back(std::move(channel));
                registers[pc->dst] = BOX_PTR(channels.back().get());
                opaque_runtime_pointers.insert(reinterpret_cast<uintptr_t>(channels.back().get()));
            } else if (LIR::BuiltinUtils::isBuiltinFunction(pc->func_name)) {
                ProfileScope prof_scope(pc->func_name);
                if (pc->func_name == "print") {
                    for (size_t i = 0; i < pc->call_args.size(); ++i) {
                        if (i > 0) std::cout << ' ';
                        auto arg_lang = get_register_language_type(pc->call_args[i]);
                        if (arg_lang && is_decimal_type(arg_lang)) {
                            auto text = register_to_value_ptr(registers[pc->call_args[i]], arg_lang)->toString();
                            std::cout.write(text.data(), text.size());
                        } else {
                            LmStringHeader* s = lm_value_to_string(registers[pc->call_args[i]]);
                            if (s) {
                                std::cout.write(s->data, s->len);
                                lm_str_free(s);
                            } else {
                                std::cout << "nil";
                            }
                        }
                    }
                    std::cout << '\n';
                    if (pc->dst != UINT32_MAX) registers[pc->dst] = VAL_NIL;
                } else {
                    // Handle builtin functions (input, etc.)
                    std::vector<ValuePtr> args;
                    args.reserve(pc->call_args.size());
                    for (auto arg_reg : pc->call_args) {
                        args.push_back(register_to_value_ptr(registers[arg_reg], get_register_language_type(arg_reg)));
                    }
                    try {
                        ValuePtr result = LIR::BuiltinUtils::callBuiltinFunction(pc->func_name, args);
                        // Builtin functions return ValuePtr, convert to RegisterValue
                        registers[pc->dst] = LM::Backend::VM::compiler_value_to_backend_value(result);
                    } catch (const std::exception& e) {
                        throw std::runtime_error("Builtin function '" + pc->func_name + "' error: " + e.what());
                    }
                }
            } else if (pc->func_name == "assert") {
                bool condition = (registers[pc->call_args[0]] == VAL_TRUE);
                if (!condition) {
                    std::string msg = "Assertion failed";
                    if (pc->call_args.size() > 1) msg = to_string(registers[pc->call_args[1]]);
                    throw std::runtime_error("Assertion failed: " + msg);
                }
            }
            break;
        }
        case LIR::LIR_Op::CallIndirect: {
            // Register a contains the function object (which currently is just the function pointer/name in our simplified model)
            RegisterValue func_obj = registers[pc->a];
            if (pc->dst != UINT32_MAX) registers[pc->dst] = VAL_NIL;
            std::string func_name = "";
            
            std::vector<RegisterValue> closure_extra_args;
            if (IS_PTR(func_obj)) {
                ObjHeader* h = (ObjHeader*)UNBOX_PTR(func_obj);
                if (h->type_id == TYPE_BOX && ((LmBox*)h)->type == LM_BOX_STRING) {
                    func_name = (char*)((LmBox*)h)->value.as_ptr;
                } else if (h->type_id == TYPE_STRING) {
                    func_name = ((LmStringHeader*)h)->data;
                } else if (h->type_id == TYPE_TUPLE) {
                    LmTuple* closure_tuple = (LmTuple*)h;
                    RegisterValue name_value = lm_tuple_get(closure_tuple, 0);
                    if (IS_PTR(name_value)) {
                        ObjHeader* name_header = (ObjHeader*)UNBOX_PTR(name_value);
                        if (name_header->type_id == TYPE_BOX && ((LmBox*)name_header)->type == LM_BOX_STRING) {
                            func_name = (char*)((LmBox*)name_header)->value.as_ptr;
                            closure_extra_args.push_back(func_obj);
                        } else if (name_header->type_id == TYPE_STRING) {
                            func_name = ((LmStringHeader*)name_header)->data;
                            closure_extra_args.push_back(func_obj);
                        }
                    }
                }
            }
            
            if (!func_name.empty()) {
                if (LIR::BuiltinUtils::isBuiltinFunction(func_name)) {
                    auto call = *pc;
                    call.op = LIR::LIR_Op::CallBuiltin;
                    call.func_name = func_name;
                    execute_calls(&call);
                    break;
                }
                if (CompiledResolver::getInstance().dispatch(func_name, *pc, registers, this, closure_extra_args)) {
                    break;
                }

                auto& func_manager = LIR::LIRFunctionManager::getInstance();
                if (func_manager.hasFunction(func_name)) {
                    auto func = func_manager.getFunction(func_name);
                    std::vector<RegisterValue> arg_vals;
                    size_t expected_total = func->getParameters().size();
                    arg_vals.reserve(std::max((size_t)pc->call_args.size() + closure_extra_args.size(), expected_total));
                    for (auto arg_reg : pc->call_args) arg_vals.push_back(registers[arg_reg]);
                    arg_vals.insert(arg_vals.end(), closure_extra_args.begin(), closure_extra_args.end());

                    while (arg_vals.size() < expected_total) {
                        arg_vals.push_back(VAL_NIL);
                    }

                    auto return_value = call_interpreted(func_name, arg_vals);
                    if (pc->dst != UINT32_MAX) registers[pc->dst] = return_value;
                }
            }
            break;
        }
        default:
            break;
    }
}

} // namespace Register
} // namespace VM
} // namespace Backend
} // namespace LM

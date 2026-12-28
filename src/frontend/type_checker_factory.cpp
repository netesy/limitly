#include "type_checker.hh"
#include "memory_checker.hh"
#include "module_manager.hh"
#include "module_graph.hh"
#include "symbol_database.hh"
#include "declaration_resolver.hh"
#include "trait_resolver.hh"
#include "../error/debugger.hh"
#include <functional>
#include <set>
#include <filesystem>
#include <algorithm>
#include <chrono>

namespace fs = std::filesystem;

namespace LM {
namespace Frontend {
namespace TypeCheckerFactory {

// Declaration
TypeCheckResult check_program(std::shared_ptr<LM::Frontend::AST::Program> program,
                               const std::string& source,
                               const std::string& file_path,
                               VerificationPolicy policy,
                               bool preserve_modules);

std::unique_ptr<TypeChecker> create(TypeSystem& type_system, SymbolDatabase& symbol_db);

void register_builtin_functions(TypeChecker& checker);

} // namespace TypeCheckerFactory
} // namespace Frontend
} // namespace LM

// Implementation
namespace LM {
namespace Frontend {
namespace TypeCheckerFactory {

std::unique_ptr<TypeChecker> create(TypeSystem& type_system, SymbolDatabase& symbol_db) {
    auto checker = std::make_unique<TypeChecker>(type_system, symbol_db);
    register_builtin_functions(*checker);
    return checker;
}

TypeCheckResult check_program(std::shared_ptr<LM::Frontend::AST::Program> program,
                              const std::string& source,
                              const std::string& file_path,
                              VerificationPolicy policy,
                              bool preserve_modules) {
    TypeChecker::failed_modules.clear();
    TypeChecker::failed_frames.clear();

    auto t_start = std::chrono::steady_clock::now();

    // Resolve all modules once at the beginning. Tools that keep several
    // documents open (the LSP) preserve the shared parsed-module cache across
    // revisions; unrelated modules are parked during this check and restored
    // before returning so lookups can still see every open document's imports.
    auto& manager = ModuleManager::getInstance();
    std::unordered_map<std::string, std::shared_ptr<Module>> parked_modules;
    auto restore_parked = [&]() {
        if (!parked_modules.empty()) {
            manager.restore_modules(std::move(parked_modules));
            parked_modules.clear();
        }
        // The root module below owns this revision's snapshot AST; it must not
        // outlive the check or the language server would retain old snapshots.
        if (preserve_modules) manager.remove_module("root");
    };
    struct ParkedRestoreGuard {
        std::function<void()> restore;
        ~ParkedRestoreGuard() { if (restore) restore(); }
    } restore_guard{restore_parked};
    if (preserve_modules) {
        manager.reset_check_state();
        manager.resolve_all(program, "root");
        parked_modules = manager.detach_unreachable_modules("root");
    } else {
        manager.clear();
        manager.resolve_all(program, "root");
    }

    auto t_resolve = std::chrono::steady_clock::now();

    // Build dependency graph and detect cycles
    ModuleGraph graph(manager.get_all_modules());
    if (graph.has_cycle()) {
        std::cerr << "[ERROR] Dependency graph has a cycle!" << std::endl;
        return TypeCheckResult(program, nullptr, false, {"Dependency graph cycle detected"});
    }

    // Verify declared dependencies exist
    std::vector<std::string> missing_dep_errors;
    for (const auto& [mod_name, mod_ptr] : manager.get_all_modules()) {
        for (const auto& dep : mod_ptr->dependencies) {
            if (!manager.get_module(dep)) {
                // Find the ImportStatement node in mod_ptr->ast
                std::shared_ptr<LM::Frontend::AST::ImportStatement> import_node = nullptr;
                if (mod_ptr->ast) {
                    for (const auto& stmt : mod_ptr->ast->statements) {
                        if (auto imp = std::dynamic_pointer_cast<LM::Frontend::AST::ImportStatement>(stmt)) {
                            if (imp->modulePath == dep) {
                                import_node = imp;
                                break;
                            }
                        }
                    }
                }

                int line = import_node ? import_node->line : 1;
                std::string dir_path = dep;
                if (dir_path.ends_with(".index")) {
                    dir_path = dir_path.substr(0, dir_path.length() - 6);
                }
                std::replace(dir_path.begin(), dir_path.end(), '.', '/');

                std::string msg;
                if (fs::exists(dir_path) && fs::is_directory(dir_path)) {
                    msg = "module `" + dep + "` was found, but its entry module could not be loaded";
                    msg += "\n\n= reason: expected `" + dir_path + "/index.lm`";
                    msg += "\n= help: check that the module contains a valid entry file";
                } else {
                    std::vector<std::string> candidates = TypeChecker::get_all_available_modules();
                    std::string suggestion = TypeChecker::find_similar_name(dep, candidates);
                    msg = "cannot find module `" + dep + "`";
                    msg += "\n\n= reason: module was not found in import paths";
                    if (!suggestion.empty()) {
                        msg += "\n= help: did you mean `" + suggestion + "`?";
                    } else {
                        msg += "\n= help: check that the module exists and that the import path is correct";
                    }
                }

                // Report directly to Debugger
                LM::Error::Debugger::error(msg, line, 1, InterpretationStage::SEMANTIC, mod_ptr->source, mod_ptr->path, "", "");
                missing_dep_errors.push_back(msg);
            }
        }
    }
    if (!missing_dep_errors.empty()) {
        return TypeCheckResult(program, nullptr, false, missing_dep_errors);
    }

    // Global declaration resolution
    SymbolDatabase symbol_db;
    DeclarationResolver decl_resolver(symbol_db);
    decl_resolver.resolve_all(manager);

    auto t_decl = std::chrono::steady_clock::now();

    // Detect unreachable modules (not reachable from root)
    std::set<std::string> visited;
    std::vector<std::string> stack;

    // Find the root module. Since ModuleManager::resolve_all is called with "root",
    // and it registers the root_program under that name, we look for "root".
    const std::string root_name = "root";
    auto all_modules = manager.get_all_modules();

    if (all_modules.count(root_name)) {
        stack.push_back(root_name);
        while (!stack.empty()) {
            std::string cur = stack.back();
            stack.pop_back();
            if (visited.count(cur)) continue;
            visited.insert(cur);

            auto it = all_modules.find(cur);
            if (it != all_modules.end()) {
                for (const auto& dep : it->second->dependencies) {
                    if (!visited.count(dep)) stack.push_back(dep);
                }
            }
        }
    }
    for (const auto& kv : manager.get_all_modules()) {
        if (!visited.count(kv.first)) {
            missing_dep_errors.push_back("Unreachable module '" + kv.first + "' (not reachable from root)");
        }
    }
    if (!missing_dep_errors.empty()) {
        return TypeCheckResult(program, nullptr, false, missing_dep_errors);
    }

    // Create type system and checker
    auto type_system = std::make_shared<TypeSystem>();
    auto checker = create(*type_system, symbol_db);
    checker->set_verification_policy(policy);
    checker->set_source_context(source, file_path);
    bool success = checker->check_program(program);
    auto t_check = std::chrono::steady_clock::now();

    // Merge the (now unified) memory/bounds/overflow/concurrency checks into
    // this single analysis pass instead of a separate phase.
    auto memory_check_result = LM::Frontend::MemoryCheckerFactory::check_program(program, source, file_path);
    if (!memory_check_result.success) {
        success = false;
    }
    if (memory_check_result.program) program = memory_check_result.program;

    TypeCheckResult result(program, type_system, success, checker->get_errors());
    result.error_messages = checker->get_error_messages();
    result.import_aliases = checker->get_import_aliases();
    result.registered_modules = checker->get_registered_modules();
    result.function_signatures = checker->get_function_signatures();
    result.frame_declarations = checker->get_frame_declarations();
    result.trait_declarations = checker->get_trait_declarations();
    result.variable_types = checker->get_variable_types();
    result.loaded_modules_count = all_modules.size();
    result.resolve_all_ms = std::chrono::duration<double, std::milli>(t_resolve - t_start).count();
    result.decl_resolve_ms = std::chrono::duration<double, std::milli>(t_decl - t_resolve).count();
    result.typecheck_ms = std::chrono::duration<double, std::milli>(t_check - t_decl).count();
    return result;
}

void register_builtin_functions(TypeChecker& checker) {
    auto& ts = checker.get_type_system();
    checker.register_builtin_function("_builtin_string_hash_bytes", {ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_join", {ts.createTypedListType(ts.STRING_TYPE), ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_list_slice", {ts.createTypedListType(ts.ANY_TYPE), ts.INT_TYPE, ts.INT_TYPE}, ts.createTypedListType(ts.ANY_TYPE));
    checker.register_builtin_function("_builtin_list_reserve", {ts.createTypedListType(ts.ANY_TYPE), ts.INT_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("_builtin_assume_in_bounds", {ts.INT_TYPE, ts.createTypedListType(ts.ANY_TYPE)}, ts.NIL_TYPE);
    checker.register_builtin_function("_builtin_list_raw_ptr", {ts.createTypedListType(ts.ANY_TYPE)}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_list_raw_len", {ts.createTypedListType(ts.ANY_TYPE)}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_list_bulk_fill_i64", {ts.createTypedListType(ts.ANY_TYPE), ts.INT_TYPE, ts.INT_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("_builtin_peak_rss_kb", {}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_live_allocations", {}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_list_pop", {ts.createTypedListType(ts.ANY_TYPE)}, ts.ANY_TYPE);
    checker.register_builtin_function("_builtin_list_with_capacity", {ts.INT_TYPE}, ts.createTypedListType(ts.ANY_TYPE));
    // String functions
    checker.register_builtin_function("concat", {ts.STRING_TYPE, ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("length", {ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("substring", {ts.STRING_TYPE, ts.INT_TYPE, ts.INT_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_substring", {ts.STRING_TYPE, ts.INT_TYPE, ts.INT_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_from_bytes", {ts.createTypedListType(ts.INT_TYPE)}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_from_bytes", {ts.ANY_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_from_cstr", {ts.INT_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_from_cstr", {ts.ANY_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_to_cstr", {ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_to_cstr", {ts.ANY_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_byte_len", {ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_decode_next", {ts.STRING_TYPE, ts.INT_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_byte_at", {ts.STRING_TYPE, ts.INT_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_index_of", {ts.STRING_TYPE, ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("_builtin_string_contains", {ts.STRING_TYPE, ts.STRING_TYPE}, ts.BOOL_TYPE);
    checker.register_builtin_function("_builtin_string_starts_with", {ts.STRING_TYPE, ts.STRING_TYPE}, ts.BOOL_TYPE);
    checker.register_builtin_function("_builtin_string_ends_with", {ts.STRING_TYPE, ts.STRING_TYPE}, ts.BOOL_TYPE);
    checker.register_builtin_function("_builtin_string_replace", {ts.STRING_TYPE, ts.STRING_TYPE, ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_trim", {ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_to_lower", {ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("_builtin_string_to_upper", {ts.STRING_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("str_format", {ts.STRING_TYPE, ts.ANY_TYPE}, ts.STRING_TYPE);
    // Utility len functions
    checker.register_builtin_function("len", {ts.STRING_TYPE}, ts.INT_TYPE);
    checker.register_builtin_function("len", {ts.createTypedListType(ts.ANY_TYPE)}, ts.INT_TYPE);
    checker.register_builtin_function("len", {ts.createTypedListType(ts.INT_TYPE)}, ts.INT_TYPE);
    checker.register_builtin_function("len", {ts.ANY_TYPE}, ts.INT_TYPE);
    // Misc utilities
    checker.register_builtin_function("typeof", {ts.ANY_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("clock", {}, ts.FLOAT64_TYPE);
    checker.register_builtin_function("sleep", {ts.FLOAT64_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("time", {}, ts.INT64_TYPE);
    checker.register_builtin_function("date", {}, ts.STRING_TYPE);
    checker.register_builtin_function("now", {}, ts.STRING_TYPE);
    checker.register_builtin_function("assert", {ts.BOOL_TYPE, ts.STRING_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("print", {ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("print", {ts.ANY_TYPE, ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("print", {ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("print", {ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("print", {ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE, ts.ANY_TYPE}, ts.NIL_TYPE);
    // Collection functions
    auto function_type = ts.createFunctionType({}, ts.ANY_TYPE);
    checker.register_builtin_function("map", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.createTypedListType(ts.ANY_TYPE));
    checker.register_builtin_function("filter", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.createTypedListType(ts.ANY_TYPE));
    checker.register_builtin_function("reduce", {function_type, ts.createTypedListType(ts.ANY_TYPE), ts.ANY_TYPE}, ts.ANY_TYPE);
    checker.register_builtin_function("forEach", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.NIL_TYPE);
    checker.register_builtin_function("find", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.ANY_TYPE);
    checker.register_builtin_function("some", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.BOOL_TYPE);
    checker.register_builtin_function("every", {function_type, ts.createTypedListType(ts.ANY_TYPE)}, ts.BOOL_TYPE);
    // Function composition utilities
    checker.register_builtin_function("compose", {function_type, function_type}, function_type);
    checker.register_builtin_function("curry", {function_type}, function_type);
    checker.register_builtin_function("partial", {function_type, ts.ANY_TYPE}, function_type);
    // Channel
    checker.register_builtin_function("channel", {}, ts.CHANNEL_TYPE);
    // Backend utilities
    checker.register_builtin_function("typeOf", {ts.ANY_TYPE}, ts.STRING_TYPE);
    checker.register_builtin_function("debug", {ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("input", {ts.STRING_TYPE}, ts.STRING_TYPE);
    // Unified Resource System
    checker.register_builtin_function("resource_create", {ts.INT_TYPE, ts.createTypedListType(ts.ANY_TYPE)}, ts.INT64_TYPE);
    checker.register_builtin_function("resource_create", {ts.INT_TYPE}, ts.INT64_TYPE);
    checker.register_builtin_function("resource_call", {ts.INT64_TYPE, ts.INT_TYPE, ts.createTypedListType(ts.ANY_TYPE)}, ts.ANY_TYPE);
    checker.register_builtin_function("resource_destroy", {ts.INT64_TYPE}, ts.NIL_TYPE);
    // File I/O intrinsics
    checker.register_builtin_function("file_exists", {ts.STRING_TYPE}, ts.BOOL_TYPE);
    checker.register_builtin_function("file_delete", {ts.STRING_TYPE}, ts.BOOL_TYPE);
    // GPU emulation intrinsics (register VM; lowered to real GPU ops by GPU backends)
    checker.register_builtin_function("gpu_thread_id", {}, ts.createTypedListType(ts.INT_TYPE));
    checker.register_builtin_function("gpu_local_id", {}, ts.createTypedListType(ts.INT_TYPE));
    checker.register_builtin_function("gpu_group_id", {}, ts.createTypedListType(ts.INT_TYPE));
    checker.register_builtin_function("gpu_num_groups", {}, ts.createTypedListType(ts.INT_TYPE));
    checker.register_builtin_function("gpu_sync", {ts.ANY_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("gpu_set_mesh_counts", {ts.INT_TYPE, ts.INT_TYPE}, ts.NIL_TYPE);
    checker.register_builtin_function("gpu_dispatch", {ts.ANY_TYPE, ts.INT_TYPE, ts.INT_TYPE, ts.INT_TYPE, ts.createTypedListType(ts.ANY_TYPE)}, ts.NIL_TYPE);
}

} // namespace TypeCheckerFactory
} // namespace Frontend
} // namespace LM

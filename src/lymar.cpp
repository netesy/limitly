#include "lymar.hh"
#include "frontend/scanner.hh"
#include "frontend/parser.hh"
#include "frontend/cst/printer.hh"
#include "frontend/ast/printer.hh"
#include "frontend/type_checker.hh"
#include "frontend/memory_checker.hh"
#include "frontend/optimizer/stream_fusion.hh"
#include "frontend/module_manager.hh"
#include "frontend/module_cache.hh"
#include "frontend/cheader_import.hh"
#include "memory/ownership.hh"
#include "lir/generator.hh"
#include "lir/functions.hh"
#include "lir/cache_manager.hh"
#include "backend/vm/register.hh"
#include "backend/native/foreign_sources.hh"
#include "backend/native/header_parser.hh"
#include "backend/native/binding_generator.hh"
#include "error/debugger.hh"
#include "error/error_catalog.hh"
#include "runtime/os_info.hh"
#include "profiler.hh"

// Fyra backend - conditionally compiled if available
#ifdef FYRA_AVAILABLE
#include "backend/fyra/fyra.hh"
#include "backend/fyra/builder.hh"
#include "ir/IRContext.h"
#include "ir/Module.h"
#include "ir/Function.h"
#endif

#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <cstdlib>

namespace LM {

static std::string readFile(const std::string& filename) {
    std::ifstream file(filename);
    if (!file.is_open()) {
        throw std::runtime_error("Could not open file: " + filename);
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

static LIR::BuildCacheOptions makeBuildCacheOptions(const CompileOptions& options) {
    LIR::BuildCacheOptions bc;
    bc.target = options.target;
    bc.arch = options.arch;
    bc.opt_level = options.opt_level;
    bc.artifact_type = static_cast<int>(options.artifact_type);
    bc.debug = options.debug;
    bc.strip = options.strip;
    bc.strict_verification = options.strict_verification;
    bc.use_wasm = options.use_wasm;
    bc.use_wasi = options.use_wasi;
    bc.output_file = options.output_file;
    bc.include_dirs = options.include_dirs;
    bc.native_sources = options.native_sources;
    bc.native_include_dirs = options.native_include_dirs;
    bc.native_cflags = options.native_cflags;
    bc.native_link_libs = options.native_link_libs;
    bc.bind_headers = options.bind_headers;
    bc.bind_lib_paths = options.bind_lib_paths;
    bc.bind_namespaces = options.bind_namespaces;
    return bc;
}

std::vector<Error::Message> Compiler::last_diagnostics;
const std::vector<Error::Message>& Compiler::getLastDiagnostics() {
    return Compiler::last_diagnostics;
}

int Compiler::executeFile(const std::string& filename, const CompileOptions& options) {
    Compiler::last_diagnostics.clear();
    LM::Error::Debugger::resetError();

    // Hand the script's own arguments to the PROCESS resource so
    // std.process.args()/command_name() report them. A standalone AOT
    // executable never reaches here and reads its native argv instead.
    LM::Runtime::OS::set_program_arguments(filename, options.program_args);
    LIR::CacheManager::set_cache_enabled(!options.no_cache);
    LM::Frontend::ModuleCache::set_enabled(options.incremental && !options.no_cache);
    LM::Frontend::ModuleCache::reset_stats();
    try {
        std::unique_ptr<LIR::LIR_Function> lir_function = nullptr;
        std::string exported_module;
        bool loaded_from_cache = false;
        bool can_cache = !options.use_aot && !options.print_tokens && !options.print_ast &&
                         !options.print_cst && !options.print_lir && !options.print_fyra_ir &&
                         !options.no_cache;

        // Include paths are needed even on LIR-cache hits: artifact discovery
        // validates .meta sidecars against module sources via find_module_file.
        LM::Frontend::ModuleManager::getInstance().set_include_dirs(options.include_dirs);

        // Persistent build cache for AOT output. A hit restores the exact
        // artifact when all source dependencies and build options are unchanged.
        bool can_build_cache = options.use_aot && !options.no_cache &&
                               !options.print_tokens && !options.print_ast &&
                               !options.print_cst && !options.print_lir &&
                               !options.print_fyra_ir && !options.dump_intermediate &&
                               !options.profile && !options.output_file.empty();
        if (can_build_cache) {
            auto bc = makeBuildCacheOptions(options);
            if (LIR::CacheManager::try_restore_build_cache(filename, bc)) {
                std::cout << "Build cache hit: restored " << options.output_file << "\n";
                return 0;
            }
        }

        if (can_cache) {
            auto t_cache_start = std::chrono::steady_clock::now();
            lir_function = LIR::CacheManager::try_load_program_cache(filename);
            if (lir_function) {
                loaded_from_cache = true;
                // Cache hits skip module loading, including .meta artifact
                // discovery — without this, precompiled-module calls silently
                // fall back to interpretation.
                LM::Frontend::ModuleManager::getInstance().discover_compiled_artifacts(filename);
                if (options.profile) {
                    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cache_start).count();
                    std::cout << "\n========================================================================================\n"
                              << "Lymar Execution (Loaded from LIR Bytecode Cache in " << ms << " ms): " << filename << "\n"
                              << "========================================================================================\n\n";
                }
            }
        }

        if (!loaded_from_cache) {
            // Roadmap 2b: generate binding modules from C headers before compilation.
            // Each parsed header produces a .lm file in .cache/bindings/ that the
            // ModuleManager can resolve when user code writes `import <name>;`.
            if (!options.bind_headers.empty()) {
                namespace fs = std::filesystem;
                fs::path bind_dir = ".cache/bindings";
                fs::create_directories(bind_dir);
                for (size_t bi = 0; bi < options.bind_headers.size(); ++bi) {
                    const std::string& hdr = options.bind_headers[bi];
                    std::string hdr_source;
                    try { hdr_source = readFile(hdr); }
                    catch (...) {
                        std::cerr << "[WARN] Cannot read bind-header '" << hdr << "', skipping\n";
                        continue;
                    }
                    std::vector<std::string> parse_warnings;
                    std::vector<Backend::Native::CConstantDecl> constants;
                    auto decls = Backend::Native::parse_header(hdr_source, hdr, parse_warnings, &constants);
                    for (const auto& w : parse_warnings) std::cerr << "[NOTE] " << w << "\n";
                    std::string ns = (bi < options.bind_namespaces.size() && !options.bind_namespaces[bi].empty())
                        ? options.bind_namespaces[bi]
                        : Backend::Native::derive_namespace(hdr);
                    std::string lib_path = (bi < options.bind_lib_paths.size())
                        ? options.bind_lib_paths[bi]
                        : std::string("./") + ns;
                    std::string gen_source = Backend::Native::generate_bindings(decls, constants, ns, lib_path);
                    fs::path out_path = bind_dir / (ns + ".lm");
                    std::ofstream ofs(out_path);
                    if (ofs) { ofs << gen_source; ofs.close(); }
                    else { std::cerr << "[ERROR] Cannot write binding module: " << out_path << "\n"; return 1; }
                }
                // Add the bindings directory so ModuleManager finds the generated modules
                const_cast<CompileOptions&>(options).include_dirs.push_back(".cache/bindings");
            }

            std::string source = readFile(filename);
            // A module library must be lowered in its module namespace, not as an
            // application root (whose uncalled functions are otherwise unreachable).
            if (options.use_aot && (options.artifact_type == ArtifactType::SharedLibrary ||
                                    options.artifact_type == ArtifactType::StaticLibrary)) {
                std::filesystem::path module_path(filename);
                module_path.replace_extension();
                std::string name = module_path.generic_string();
                if (name.starts_with("./")) name.erase(0, 2);
                std::replace(name.begin(), name.end(), '/', '.');
                if (name.ends_with(".index")) name.resize(name.size() - 6);
                exported_module = name;
                source = "import " + name + ";";
            }
            LM::Frontend::Scanner scanner(source, filename);
            scanner.scanTokens();

            if (options.print_tokens) {
                std::cout << "=== Tokens ===\n";
                for (const auto& token : scanner.getTokens()) {
                    std::cout << scanner.tokenTypeToString(token.type)
                              << ": '" << token.lexeme << "' (line " << token.line << ")\n";
                }
                std::cout << "\n";
                return 0;
            }

            auto t_start = std::chrono::steady_clock::now();
            LM::Frontend::Parser parser(scanner, options.print_cst);
            std::shared_ptr<LM::Frontend::AST::Program> ast = parser.parse();
            if (LM::Error::Debugger::hasError()) {
                const std::string& _fp = scanner.getFilePath();
                for (const auto& _pe : parser.getErrors()) {
                    LM::Error::Message _msg(_pe.code, "Syntax Error", _pe.message, _fp, _pe.line, _pe.column, "", InterpretationStage::PARSING);
                    _msg.endColumn = _pe.endColumn;
                    _msg.spanLength = _pe.spanLength;
                    _msg.edits = _pe.edits;
                    for (auto& _e : _msg.edits) if (_e.file.empty()) _e.file = _fp;
                    Compiler::last_diagnostics.push_back(_msg);
                }
                return 1;
            }
            auto t_parse = std::chrono::steady_clock::now();

            LM::Frontend::ModuleManager::getInstance().set_include_dirs(options.include_dirs);
            LM::Frontend::set_c_header_extra_include_dirs(options.native_include_dirs);

            ast = LM::Frontend::AST::StreamFusionVisitor::optimizeProgram(ast);
            auto t_opt = std::chrono::steady_clock::now();

            // Publish the compile-time target OS so std.os.identity.TARGET_OS
            // specializes and platform dispatch folds before LIR generation.
            {
                int target_os_code = 0;
                if (options.target == "windows") target_os_code = 1;
                else if (options.target == "linux") target_os_code = 2;
                else if (options.target == "macos") target_os_code = 3;
                else if (options.target == "android") target_os_code = 4;
                else if (options.target == "freebsd") target_os_code = 5;
                else if (options.target == "wasm" || options.target == "wasi") target_os_code = 6;
                LM::Frontend::ModuleManager::getInstance().set_target_os(target_os_code);
            }

            // Publish the compile-time graphics-backend preference so
            // std.os.identity.GG_BACKEND specializes and std.gg's backend
            // dispatch folds, letting the treeshaker drop the unused backend.
            {
                int gg_backend_code = 0;
                if (const char* pref = std::getenv("LYMAR_GG_BACKEND")) {
                    if (std::string(pref) == "native") gg_backend_code = 1;
                    else if (std::string(pref) == "sokol") gg_backend_code = 2;
                }
                LM::Frontend::ModuleManager::getInstance().set_gg_backend(gg_backend_code);
            }

            const auto verification_policy = options.strict_verification
                ? LM::Frontend::VerificationPolicy::Strict
                : LM::Frontend::VerificationPolicy::Hybrid;
            auto type_check_result = LM::Frontend::TypeCheckerFactory::check_program(ast, source, filename, verification_policy);
            if (!type_check_result.success || !type_check_result.errors.empty()) {
                Compiler::last_diagnostics = type_check_result.error_messages;
                // Errors were already reported through the debugger with full context.
                return 1;
            }
            auto t_typecheck = std::chrono::steady_clock::now();

            auto memory_check_result = LM::Frontend::MemoryCheckerFactory::check_program(type_check_result.program, source, filename);
            if (!memory_check_result.success) {
                std::cerr << "Memory Check Failed! Local errors count: " << memory_check_result.errors.size() << std::endl;
                const auto& catalog = LM::Error::ErrorCatalog::getInstance();
                for (const auto& err : memory_check_result.errors) {
                    std::cerr << "error["
                              << catalog.codeFor(err, InterpretationStage::MEMORY)
                              << "]: " << err << std::endl;
                    LM::Error::Message msg(catalog.codeFor(err, InterpretationStage::MEMORY),
                                          "Memory Error", err, filename, 0, 0, "", InterpretationStage::MEMORY);
                    Compiler::last_diagnostics.push_back(msg);
                }
                return 1;
            }
            ast = memory_check_result.program;
            auto t_memcheck = std::chrono::steady_clock::now();

            if (options.print_cst) {
                std::cout << "=== CST ===\n";
                const auto* cstRoot = parser.getCST();
                if (cstRoot) std::cout << Frontend::CST::Printer::printCST(cstRoot) << "\n";
                return 0;
            }

            if (options.print_ast) {
                std::cout << "=== AST ===\n";
                LM::Frontend::AST::ASTPrinter printer;
                printer.process(ast);
                std::cout << "\n";
                return 0;
            }

            LIR::Generator lir_generator;
            lir_generator.set_import_aliases(type_check_result.import_aliases);
            lir_generator.set_registered_modules(type_check_result.registered_modules);
            lir_generator.set_aot_mode(options.use_aot);

            lir_function = lir_generator.generate_program(type_check_result);
            if (lir_generator.has_errors()) {
                std::cerr << "[ERROR] LIR generation had errors:" << std::endl;
                const auto& catalog = LM::Error::ErrorCatalog::getInstance();
                for (const auto& err : lir_generator.get_errors()) {
                    std::cerr << "error["
                              << catalog.codeFor(err, InterpretationStage::BYTECODE)
                              << "]: " << err << std::endl;
                }
                return 1;
            }
            if (!lir_function) {
                std::cerr << "error["
                          << LM::Error::ErrorCatalog::getInstance().codeFor(
                                 "LIR generation failed", InterpretationStage::BYTECODE)
                          << "]: LIR generation failed" << std::endl;
                return 1;
            }
            auto t_lir = std::chrono::steady_clock::now();

            if (options.profile) {
                auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
                std::cout << "\n========================================================================================\n"
                          << "Lymar Compilation Profile: " << filename << "\n"
                          << "----------------------------------------------------------------------------------------\n"
                          << "Parse: " << ms(t_parse - t_start) << " ms\n"
                          << "Stream Fusion: " << ms(t_opt - t_parse) << " ms\n"
                          << "Type Check & Imports: " << ms(t_typecheck - t_opt) << " ms (" << type_check_result.loaded_modules_count << " modules)\n"
                          << "  - Module Cache: " << Frontend::ModuleCache::get_stats().hits << " hits, "
                          << Frontend::ModuleCache::get_stats().misses << " misses\n"
                          << "  - Module Resolution: " << type_check_result.resolve_all_ms << " ms\n"
                          << "  - Decl Resolution:   " << type_check_result.decl_resolve_ms << " ms\n"
                          << "  - Type Checking:     " << type_check_result.typecheck_ms << " ms\n"
                          << "Memory Check: " << ms(t_memcheck - t_typecheck) << " ms\n"
                          << "LIR Gen: " << ms(t_lir - t_memcheck) << " ms\n"
                          << "========================================================================================\n\n";
            }

            if (can_cache && lir_function) {
                LIR::CacheManager::save_program_cache(filename, *lir_function);
            }
        }

        if (options.print_lir) {
             std::cout << "\n=== Final LIR ===\n";
             if (lir_function) {
                 LIR::Disassembler disassembler(*lir_function);
                 std::cout << disassembler.disassemble() << "\n";
             }
             return 0;
        }

        if (options.use_aot || options.use_wasm || options.use_wasi || options.print_fyra_ir) {
#ifdef FYRA_AVAILABLE
            try {
                LM::Backend::Fyra::FyraCompiler fyra;
                fyra.set_debug_mode(options.debug);

                LM::Backend::Fyra::FyraCompileOptions fyra_options;
                fyra_options.exported_module = exported_module;
                fyra_options.platform = (options.target == "windows" ? LM::Backend::Fyra::Platform::Windows :
                                         (options.target == "macos" ? LM::Backend::Fyra::Platform::MacOS :
                                          (options.target == "wasm" ? LM::Backend::Fyra::Platform::WASM : LM::Backend::Fyra::Platform::Linux)));
                fyra_options.arch = (options.arch == "aarch64" ? LM::Backend::Fyra::Architecture::AArch64 :
                                     (options.arch == "wasm32" ? LM::Backend::Fyra::Architecture::WASM32 :
                                      (options.arch == "riscv64" ? LM::Backend::Fyra::Architecture::RISCV64 : LM::Backend::Fyra::Architecture::X86_64)));
                fyra_options.opt_level = (LM::Backend::Fyra::OptimizationLevel)options.opt_level;
                fyra_options.output_file = options.output_file;
                fyra_options.strip = options.strip;
                fyra_options.dump_intermediate = options.dump_intermediate;
                // Libraries named by `import "c:" ... from "<lib>"` clauses must
                // reach the linker so direct C-extern calls resolve.
                for (const auto& lib : LM::Frontend::c_import_link_libs()) {
                    // C-import `from "<lib>"` clauses name a library. A bare name
                    // such as "libbrotlienc" is not a file the target linker can
                    // open directly, so spell it as a -l flag (stripping the
                    // conventional "lib" prefix) unless it already looks like a
                    // path or an explicit flag.
                    std::string link_lib = lib;
                    if (!link_lib.empty() && link_lib[0] != '-' &&
                        link_lib.find('/') == std::string::npos &&
                        link_lib.find('\\') == std::string::npos &&
                        link_lib.find('.') == std::string::npos) {
                        if (link_lib.rfind("lib", 0) == 0 && link_lib.size() > 3)
                            link_lib = link_lib.substr(3);
                        link_lib = "-l" + link_lib;
                    }
                    if (std::find(fyra_options.native_link_libs.begin(),
                                  fyra_options.native_link_libs.end(), link_lib)
                        == fyra_options.native_link_libs.end()) {
                        fyra_options.native_link_libs.push_back(link_lib);
                    }
                }

                switch (options.artifact_type) {
                    case LM::ArtifactType::Object:
                        fyra_options.artifact_kind = LM::Backend::Fyra::ArtifactKind::Object;
                        break;
                    case LM::ArtifactType::StaticLibrary:
                        fyra_options.artifact_kind = LM::Backend::Fyra::ArtifactKind::StaticLibrary;
                        break;
                    case LM::ArtifactType::SharedLibrary:
                        fyra_options.artifact_kind = LM::Backend::Fyra::ArtifactKind::SharedLibrary;
                        break;
                    case LM::ArtifactType::Assembly:
                        fyra_options.artifact_kind = LM::Backend::Fyra::ArtifactKind::Assembly;
                        break;
                    case LM::ArtifactType::Executable:
                    default:
                        fyra_options.artifact_kind = LM::Backend::Fyra::ArtifactKind::Executable;
                        break;
                }

                // GUI-subsystem detection: any loaded module under the
                // windowing/graphics stacks marks the program as a GUI app,
                // so the Windows link emits a GUI-subsystem PE instead of a
                // console one. All of these transitively import std.gg.
                {
                    static const char* kGuiRoots[] = {
                        "std.gg", "std.ui", "std.gui", "std.game",
                        "std.d3", "std.app", "std.events", "std.native"
                    };
                    for (const auto& [mname, mptr] : LM::Frontend::ModuleManager::getInstance().get_all_modules()) {
                        for (const char* root : kGuiRoots) {
                            const std::string r = root;
                            if (mname == r || mname.rfind(r + ".", 0) == 0) {
                                fyra_options.gui_app = true;
                                break;
                            }
                        }
                        if (fyra_options.gui_app) break;
                    }
                }

                // Foreign .c/.cpp sources are compiled by the native toolchain
                // before the artifact link runs; the resulting objects reach all
                // three link paths (Fyra internal linker, target driver, host
                // shared-module emitter) through the Fyra compile options.
                if (!options.native_sources.empty()) {
                    if (options.use_wasm || options.use_wasi) {
                        std::cerr << "[WARN] --native sources are not linked into wasm targets and were skipped\n";
                    } else {
                        try {
                            fyra_options.native_objects = LM::Backend::Native::compile_foreign_sources(
                                options.native_sources, options.native_include_dirs, options.native_cflags,
                                options.output_file, options.target, options.arch);
                        } catch (const std::exception& e) {
                            std::cerr << "[ERROR] Native source compilation failed: " << e.what() << std::endl;
                            return 1;
                        }
                        for (const auto& lib : options.native_link_libs) {
                            if (std::find(fyra_options.native_link_libs.begin(),
                                          fyra_options.native_link_libs.end(), lib)
                                == fyra_options.native_link_libs.end()) {
                                fyra_options.native_link_libs.push_back(lib);
                            }
                        }
                        struct CleanupNativeObjects {
                            std::vector<std::string> objects;
                            ~CleanupNativeObjects() { LM::Backend::Native::cleanup_foreign_objects(objects); }
                        } cleanup_native{fyra_options.native_objects};
                        auto result = fyra.compile(*lir_function, fyra_options);
                        for (const auto& warning : result.warnings)
                            std::cerr << "[WARN] " << warning << '\n';
                        if (!result.success) {
                            std::cerr << "[ERROR] AOT Compilation Failed" << std::endl;
                            std::cerr << "  Message: " << result.error_message << std::endl;
                            return 1;
                        }
                        LIR::CacheManager::save_build_cache(filename, makeBuildCacheOptions(options));
                        return 0;
                    }
                }

                if (options.print_fyra_ir) {
                    auto ir_context = std::make_shared<ir::IRContext>();
                    LM::Backend::Fyra::LIRToFyraIRBuilder builder(ir_context);
                    auto fyra_ir_module = builder.build(*lir_function, exported_module);
                    if (!fyra_ir_module || builder.has_errors()) {
                        std::cerr << "[ERROR] LIR to Fyra IR lowering failed" << std::endl;
                        for (const auto& err : builder.get_errors()) {
                            std::cerr << "  Details: " << err << std::endl;
                        }
                        return 1;
                    }
                    fyra_ir_module->print(std::cout);
                    return 0;
                }

                auto result = fyra.compile(*lir_function, fyra_options);
                for (const auto& warning : result.warnings)
                    std::cerr << "[WARN] " << warning << '\n';
                if (!result.success) {
                    std::cerr << "[ERROR] AOT Compilation Failed" << std::endl;
                    std::cerr << "  Message: " << result.error_message << std::endl;
                    return 1;
                }
                LIR::CacheManager::save_build_cache(filename, makeBuildCacheOptions(options));
                return 0;
            } catch (const std::exception& e) {
                std::cerr << "[ERROR] Exception in Fyra backend: " << e.what() << std::endl;
                return 1;
            }
#else
            std::cerr << "Error: Fyra backend not available. AOT/WASM compilation is disabled.\n";
            std::cerr << "Please install Fyra or use the register VM instead.\n";
            return 1;
#endif
        } else {
            LM::Backend::VM::Register::RegisterVM register_vm;
            if (options.profile) {
                LM::Profiler::getInstance().start();
            }
            register_vm.execute_function(*lir_function);
            if (options.profile) {
                LM::Profiler::getInstance().stop();
                LM::Profiler::getInstance().report(
                    filename,
                    options.profile_flamegraph,
                    options.profile_json,
                    options.profile_sort,
                    options.profile_top
                );
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "error["
                  << LM::Error::ErrorCatalog::getInstance().codeFor(
                         e.what(), InterpretationStage::COMPILING)
                  << "]: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

void Compiler::clearCaches() {
    LIR::CacheManager::clear_cache();
    Frontend::ModuleCache::clear();
}

std::string Formatter::format(const std::string& source) {
    return source;
}

}

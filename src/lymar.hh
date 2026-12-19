#pragma once
#include <string>
#include <vector>
#include <memory>
#include "error/message.hh"

namespace LM {
    enum class ArtifactType {
        Executable,
        Object,
        StaticLibrary,
        SharedLibrary,
        Assembly
    };

    struct CompileOptions {
#ifdef _WIN32
        std::string target = "windows";
#else
        std::string target = "linux";
#endif
        std::string arch = "x86_64";
        int opt_level = 2;
        std::string output_file;
        ArtifactType artifact_type = ArtifactType::Executable;
        bool debug = false;
        bool use_aot = false;
        bool use_wasm = false;
        bool use_wasi = false;
        bool dump_intermediate = false;
        bool print_ast = false;
        bool print_cst = false;
        bool print_tokens = false;
        bool print_lir = false;
        bool print_fyra_ir = false;
        bool disable_opt = false;
        bool strip = false;
        bool strict_verification = false;
        bool profile = false;
        std::string profile_flamegraph;
        std::string profile_sort = "self";
        size_t profile_top = 25;
        bool profile_json = false;
        bool no_cache = false;
        bool incremental = true; // reuse unchanged module ASTs between builds
        std::vector<std::string> include_dirs;
        // Foreign .c/.cpp sources compiled by the native toolchain and linked
        // into the produced artifact (roadmap item 2a). Unlike -I directories,
        // these belong to the native compile, not the Lymar frontend.
        std::vector<std::string> native_sources;
        std::vector<std::string> native_include_dirs;
        std::vector<std::string> native_cflags;
        std::vector<std::string> native_link_libs;
        // Header-to-binding generation (roadmap item 2b). Parsed .h files
        // produce importable .lm binding modules written to .cache/bindings/.
        std::vector<std::string> bind_headers;
        std::vector<std::string> bind_lib_paths;
        std::vector<std::string> bind_namespaces;
        // Arguments written after the script path (`lymar run app.lm -- --x`),
        // reported to the program by std.process.args().
        std::vector<std::string> program_args;
    };

    class Compiler {
    public:
        static int executeFile(const std::string& filename, const CompileOptions& options);
        static void clearCaches();
        static const std::vector<LM::Error::Message>& getLastDiagnostics();
        static std::vector<LM::Error::Message> last_diagnostics;
    };

    class Formatter {
    public:
        static std::string format(const std::string& source);
    };

    class LSP {
    public:
        static void run();
    };

    class DapRunner {
    public:
        static void run(int port = 0);
    };
}

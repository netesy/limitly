#pragma once

#include "lir.hh"
#include <memory>
#include <string>
#include <vector>

namespace LM {
namespace LIR {

// Inputs that affect an AOT build artifact. Used to key and validate the
// persistent build cache (source files are validated by content hash).
struct BuildCacheOptions {
    std::string target;
    std::string arch;
    int opt_level = 2;
    int artifact_type = 0;
    bool debug = false;
    bool strip = false;
    bool strict_verification = false;
    bool use_wasm = false;
    bool use_wasi = false;
    std::string output_file;
    std::vector<std::string> include_dirs;
    std::vector<std::string> native_sources;
    std::vector<std::string> native_include_dirs;
    std::vector<std::string> native_cflags;
    std::vector<std::string> native_link_libs;
    std::vector<std::string> bind_headers;
    std::vector<std::string> bind_lib_paths;
    std::vector<std::string> bind_namespaces;
};

class CacheManager {
public:
    static bool is_cache_enabled();
    static void set_cache_enabled(bool enabled);

    // Clears the on-disk cache directory
    static void clear_cache();

    // Returns the cache directory path (default ".cache/lymar")
    static std::string get_cache_directory();

    // Try loading a cached program (all module functions + top-level wrapper).
    // Returns nullptr on cache miss or dependency invalidation.
    static std::unique_ptr<LIR_Function> try_load_program_cache(
        const std::string& entry_file,
        bool verbose = false
    );

    // Save a program and its loaded dependencies to the cache.
    static bool save_program_cache(
        const std::string& entry_file,
        const LIR_Function& top_level_func,
        bool verbose = false
    );

    // Persistent build (AOT) artifact cache. A cache entry stores the output
    // artifact plus content hashes of the entry source and every loaded module.
    static bool try_restore_build_cache(
        const std::string& entry_file,
        const BuildCacheOptions& opts,
        bool verbose = false
    );

    static bool save_build_cache(
        const std::string& entry_file,
        const BuildCacheOptions& opts,
        bool verbose = false
    );

private:
    static std::string compute_cache_path(const std::string& entry_file);
    static bool enabled_;
};

} // namespace LIR
} // namespace LM

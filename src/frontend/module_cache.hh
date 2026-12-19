#pragma once

#include "module_manager.hh"
#include "serializer.hh"
#include "../backend/types.hh"
#include <string>
#include <vector>
#include <cstdint>

namespace LM {
namespace Frontend {

/**
 * @brief Persistent per-module cache for parsed AST and (optionally) type state.
 *
 * Built on top of ASTSerializer / TypeStateSerializer. Used as the base for
 * speeding up partial rebuilds: unchanged modules can be loaded from disk
 * instead of re-parsed / re-type-checked.
 */
struct ModuleCacheStats {
    size_t hits = 0;
    size_t misses = 0;
    size_t saves = 0;
};

class ModuleCache {
public:
    // Directory used for cached module blobs (default ".cache/lymar/modules").
    static std::string get_cache_directory();
    static void set_cache_directory(const std::string& dir);

    // Incremental-compilation toggle (module AST reuse). --no-cache also disables it.
    static void set_enabled(bool enabled);
    static bool is_enabled();
    static ModuleCacheStats get_stats();
    static void reset_stats();

    // Save a parsed module (AST + source hash + dependency hashes).
    // module_name is the cache key; source_path is the on-disk source file.
    static bool save_module(const std::string& module_name,
                            const std::string& source_path,
                            const std::shared_ptr<AST::Program>& ast,
                            const std::vector<std::string>& dependencies);

    // Try to load a cached module. Returns nullptr on miss/staleness.
    static std::shared_ptr<AST::Program> try_load_module(
        const std::string& module_name,
        const std::string& source_path);

    // Invalidate a single module's cache entry.
    static void invalidate(const std::string& module_path);

    // Clear the whole module cache.
    static void clear();
};

} // namespace Frontend
} // namespace LM

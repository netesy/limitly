#include "module_cache.hh"
#include "module_manager.hh"
#include "ast/printer.hh"
#include "../lir/cache_manager.hh"  // for get_self_binary_stamp? reimpl local
#include <filesystem>
#include <fstream>
#include <chrono>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <unordered_set>
#include <cctype>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace LM {
namespace Frontend {

static std::string s_cache_dir;
static bool s_enabled = true;
static ModuleCacheStats s_stats;

void ModuleCache::set_enabled(bool enabled) { s_enabled = enabled; }
bool ModuleCache::is_enabled() {
    if (!s_enabled) return false;
    const char* disable = std::getenv("LYMAR_DISABLE_CACHE");
    const char* no_cache = std::getenv("LYMAR_NO_CACHE");
    if ((disable && *disable) || (no_cache && *no_cache)) return false;
    return true;
}
ModuleCacheStats ModuleCache::get_stats() { return s_stats; }
void ModuleCache::reset_stats() { s_stats = ModuleCacheStats{}; }

std::string ModuleCache::get_cache_directory() {
    const char* env_dir = std::getenv("LYMAR_MODULE_CACHE_DIR");
    if (env_dir && *env_dir) return std::string(env_dir);
    if (!s_cache_dir.empty()) return s_cache_dir;
    return LM::LIR::CacheManager::get_cache_directory() + "/modules";
}

void ModuleCache::set_cache_directory(const std::string& dir) { s_cache_dir = dir; }

static std::string sanitize(const std::string& p) {
    std::string s = p;
    for (char& c : s) if (c == '\\' || c == '/' || c == ':' || c == '.' || c == ' ') c = '_';
    return s;
}

static std::string compute_path(const std::string& module_path) {
    fs::path dir = ModuleCache::get_cache_directory();
    return (dir / (sanitize(module_path) + ".modcache")).string();
}

// Hash of the compiler executable: any rebuild changes the cache format or the
// semantics that produced the cached AST, so old entries must miss.
static bool get_self_stamp(int64_t& nanos, uint64_t& size) {
    std::error_code ec;
    fs::path self;
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetModuleFileNameA(nullptr, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return false;
    self = fs::path(std::string(buf, n));
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    self = fs::path(buf);
#endif
    auto ftime = fs::last_write_time(self, ec);
    if (ec) return false;
    auto sz = fs::file_size(self, ec);
    if (ec) return false;
    nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
    size = static_cast<uint64_t>(sz);
    return true;
}

static bool hash_file(const std::string& path, uint64_t& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    uint64_t h = 1469598103934665603ULL; // FNV-1a 64-bit
    char buf[8192];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= static_cast<uint8_t>(buf[i]);
            h *= 1099511628211ULL;
        }
    }
    if (in.bad()) return false;
    out = h;
    return true;
}

static std::string normalized_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(path), ec);
    if (ec) p = fs::path(path).lexically_normal();
    std::string s = p.string();
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '\\', '/');
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
#endif
    return s;
}

static void write_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v)+4);
}
static uint32_t read_u32(const std::vector<uint8_t>& b, size_t& pos) {
    if (pos + 4 > b.size()) throw std::runtime_error("trunc");
    uint32_t v; std::memcpy(&v, b.data()+pos, 4); pos += 4; return v;
}
static void write_i64(std::vector<uint8_t>& b, int64_t v) {
    b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v)+8);
}
static int64_t read_i64(const std::vector<uint8_t>& b, size_t& pos) {
    if (pos + 8 > b.size()) throw std::runtime_error("trunc");
    int64_t v; std::memcpy(&v, b.data()+pos, 8); pos += 8; return v;
}
static void write_u64(std::vector<uint8_t>& b, uint64_t v) {
    b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v)+8);
}
static uint64_t read_u64(const std::vector<uint8_t>& b, size_t& pos) {
    if (pos + 8 > b.size()) throw std::runtime_error("trunc");
    uint64_t v; std::memcpy(&v, b.data()+pos, 8); pos += 8; return v;
}
static void write_str(std::vector<uint8_t>& b, const std::string& s) {
    write_u32(b, (uint32_t)s.size());
    b.insert(b.end(), s.begin(), s.end());
}
static std::string read_str(const std::vector<uint8_t>& b, size_t& pos) {
    uint32_t n = read_u32(b, pos);
    if (n > b.size() - pos) throw std::runtime_error("trunc");
    std::string s(reinterpret_cast<const char*>(b.data()+pos), n);
    pos += n;
    return s;
}

bool ModuleCache::save_module(const std::string& module_name,
                              const std::string& source_path,
                              const std::shared_ptr<AST::Program>& ast,
                              const std::vector<std::string>& dependencies) {
    if (!is_enabled()) return false;
    try {
        fs::path parent = fs::path(ModuleCache::get_cache_directory());
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) return false;

        // Compiler stamp is required; an unstamped cache cannot be validated.
        int64_t self_nanos = 0; uint64_t self_size = 0;
        if (!get_self_stamp(self_nanos, self_size) || self_nanos == 0 || self_size == 0) return false;

        // source stat + content hash
        std::error_code ec2;
        auto ftime = fs::last_write_time(source_path, ec2);
        if (ec2) return false;
        int64_t src_nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
        uint64_t src_size = fs::file_size(source_path, ec2);
        if (ec2) return false;
        uint64_t src_hash = 0;
        if (!hash_file(source_path, src_hash)) return false;

        struct DepInfo { std::string name; std::string path; int64_t nanos; uint64_t size; uint64_t hash; };
        std::vector<DepInfo> dep_infos;
        dep_infos.reserve(dependencies.size());
        for (const auto& dep : dependencies) {
            std::error_code e;
            std::string dep_path = LM::Frontend::ModuleManager::getInstance().find_module_file(dep);
            if (dep_path.empty()) dep_path = dep;
            if (!fs::exists(dep_path, e) || !fs::is_regular_file(dep_path, e)) return false;
            auto ft = fs::last_write_time(dep_path, e);
            if (e) return false;
            uint64_t ds = fs::file_size(dep_path, e);
            if (e) return false;
            uint64_t dh = 0;
            if (!hash_file(dep_path, dh)) return false;
            dep_infos.push_back({dep, dep_path,
                std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count(), ds, dh});
        }

        std::vector<uint8_t> buf;
        const char* magic = "MC3\0";
        buf.insert(buf.end(), magic, magic+4);
        write_i64(buf, self_nanos);
        write_u64(buf, self_size);
        // Specialization depends on compile target and graphics backend.
        write_i64(buf, static_cast<int64_t>(LM::Frontend::ModuleManager::target_os()));
        write_i64(buf, static_cast<int64_t>(LM::Frontend::ModuleManager::gg_backend()));

        // module identity + source identity
        write_str(buf, module_name);
        write_str(buf, source_path);
        write_i64(buf, src_nanos);
        write_u64(buf, src_size);
        write_u64(buf, src_hash);

        // dependencies: name, resolved path, stamp, size, content hash
        write_u32(buf, (uint32_t)dep_infos.size());
        for (const auto& dep : dep_infos) {
            write_str(buf, dep.name);
            write_str(buf, dep.path);
            write_i64(buf, dep.nanos);
            write_u64(buf, dep.size);
            write_u64(buf, dep.hash);
        }

        // AST blob
        auto ast_bytes = ASTSerializer::serialize(ast);
        write_u32(buf, (uint32_t)ast_bytes.size());
        buf.insert(buf.end(), ast_bytes.begin(), ast_bytes.end());

        std::string cache_path = compute_path(module_name);
        std::string tmp = cache_path + ".tmp";
        std::ofstream out(tmp, std::ios::binary);
        if (!out.is_open()) return false;
        out.write(reinterpret_cast<const char*>(buf.data()), buf.size());
        out.close();
        fs::rename(tmp, cache_path, ec);
        if (ec) { fs::remove(tmp, ec); return false; }
        s_stats.saves++;
        if (std::getenv("LYMAR_TRACE_CACHE")) {
            std::cerr << "[MODULE_CACHE_SAVE] " << module_name << " -> " << cache_path << "\n";
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<AST::Program> ModuleCache::try_load_module(
    const std::string& module_name,
    const std::string& source_path) {
    if (!is_enabled()) return nullptr;
    s_stats.misses++;
    try {
        std::string cache_path = compute_path(module_name);
        std::error_code ec;
        if (!fs::exists(cache_path, ec)) return nullptr;

        std::ifstream in(cache_path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) return nullptr;
        std::streamsize sz = in.tellg();
        if (sz < 16) return nullptr;
        in.seekg(0, std::ios::beg);
        std::vector<uint8_t> buf(sz);
        if (!in.read(reinterpret_cast<char*>(buf.data()), sz)) return nullptr;
        in.close();

        size_t pos = 0;
        if (pos + 4 > buf.size()) return nullptr;
        if (std::memcmp(buf.data()+pos, "MC3\0", 4) != 0) return nullptr;
        pos += 4;
        int64_t stored_self_nanos = read_i64(buf, pos);
        uint64_t stored_self_size = read_u64(buf, pos);

        // Strict compiler stamp check: both fields must be present and match.
        if (stored_self_nanos == 0 || stored_self_size == 0) return nullptr;
        int64_t cur_nanos = 0; uint64_t cur_size = 0;
        if (!get_self_stamp(cur_nanos, cur_size) ||
            cur_nanos != stored_self_nanos || cur_size != stored_self_size) {
            return nullptr;
        }
        int64_t stored_target_os = read_i64(buf, pos);
        int64_t stored_gg_backend = read_i64(buf, pos);
        if (stored_target_os != static_cast<int64_t>(LM::Frontend::ModuleManager::target_os()) ||
            stored_gg_backend != static_cast<int64_t>(LM::Frontend::ModuleManager::gg_backend())) {
            return nullptr;
        }

        std::string stored_name = read_str(buf, pos);
        if (stored_name != module_name) return nullptr;
        std::string stored_source_path = read_str(buf, pos);
        int64_t stored_src_nanos = read_i64(buf, pos);
        uint64_t stored_src_size = read_u64(buf, pos);
        uint64_t stored_src_hash = read_u64(buf, pos);

        // verify source path, timestamp, size, and content hash
        if (normalized_path(stored_source_path) != normalized_path(source_path)) return nullptr;
        std::error_code e;
        if (!fs::exists(source_path, e) || !fs::is_regular_file(source_path, e)) return nullptr;
        auto cur_src_size = fs::file_size(source_path, e);
        if (e || cur_src_size != stored_src_size) return nullptr;
        uint64_t cur_src_hash = 0;
        if (!hash_file(source_path, cur_src_hash) || cur_src_hash != stored_src_hash) return nullptr;

        uint32_t dep_count = read_u32(buf, pos);
        for (uint32_t i = 0; i < dep_count; ++i) {
            std::string dep = read_str(buf, pos);
            std::string stored_dep_path = read_str(buf, pos);
            int64_t dn = read_i64(buf, pos);
            uint64_t ds = read_u64(buf, pos);
            uint64_t dh = read_u64(buf, pos);
            std::error_code e2;
            std::string dep_path = LM::Frontend::ModuleManager::getInstance().find_module_file(dep);
            if (dep_path.empty()) dep_path = dep;
            if (!fs::exists(dep_path, e2) || !fs::is_regular_file(dep_path, e2)) return nullptr;
            if (normalized_path(dep_path) != normalized_path(stored_dep_path)) return nullptr;
            auto cs = fs::file_size(dep_path, e2);
            if (e2 || cs != ds) return nullptr;
            uint64_t ch = 0;
            if (!hash_file(dep_path, ch) || ch != dh) return nullptr;
        }

        // AST blob must consume the entire remaining buffer.
        uint32_t ast_len = read_u32(buf, pos);
        if (ast_len != buf.size() - pos) return nullptr;
        std::vector<uint8_t> ast_bytes(buf.begin()+pos, buf.begin()+pos+ast_len);
        pos += ast_len;
        if (pos != buf.size()) return nullptr;

        auto ast = ASTSerializer::deserialize(ast_bytes);
        if (ast) {
            s_stats.misses--;
            s_stats.hits++;
            if (std::getenv("LYMAR_TRACE_CACHE")) {
                std::cerr << "[MODULE_CACHE_HIT] " << module_name << " -> " << cache_path << "\n";
            }
        }
        return ast;
    } catch (...) {
        return nullptr;
    }
}

void ModuleCache::invalidate(const std::string& module_name) {
    std::error_code ec;
    fs::remove(compute_path(module_name), ec);
}

void ModuleCache::clear() {
    std::error_code ec;
    fs::remove_all(ModuleCache::get_cache_directory(), ec);
}

} // namespace Frontend
} // namespace LM

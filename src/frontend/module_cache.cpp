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

namespace fs = std::filesystem;

namespace LM {
namespace Frontend {

static std::string s_cache_dir = ".cache/lymar/modules";

std::string ModuleCache::get_cache_directory() {
    const char* env_dir = std::getenv("LYMAR_MODULE_CACHE_DIR");
    if (env_dir && *env_dir) return std::string(env_dir);
    return s_cache_dir;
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

static bool get_self_stamp(int64_t& nanos, uint64_t& size) {
    std::error_code ec;
    fs::path self;
#ifdef _WIN32
    char buf[4096];
    // use GetModuleFileName via windows.h not included; fallback to argv? skip
    return false;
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
    if (pos + n > b.size()) throw std::runtime_error("trunc");
    std::string s(reinterpret_cast<const char*>(b.data()+pos), n);
    pos += n;
    return s;
}

bool ModuleCache::save_module(const std::string& module_name,
                              const std::string& source_path,
                              const std::shared_ptr<AST::Program>& ast,
                              const std::vector<std::string>& dependencies) {
    try {
        fs::path parent = fs::path(ModuleCache::get_cache_directory());
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec) return false;

        // source stat
        std::error_code ec2;
        auto ftime = fs::last_write_time(source_path, ec2);
        int64_t src_nanos = ec2 ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
        uint64_t src_size = ec2 ? 0 : fs::file_size(source_path, ec2);

        int64_t self_nanos = 0; uint64_t self_size = 0;
        get_self_stamp(self_nanos, self_size);

        std::vector<uint8_t> buf;
        // magic
        const char* magic = "MC1\0";
        buf.insert(buf.end(), magic, magic+4);
        write_i64(buf, self_nanos);
        write_u64(buf, self_size);

        // source
        write_str(buf, module_name);
        write_i64(buf, src_nanos);
        write_u64(buf, src_size);

        // dependencies
        write_u32(buf, (uint32_t)dependencies.size());
        for (const auto& dep : dependencies) {
            write_str(buf, dep);
            std::error_code e;
            std::string dep_path = LM::Frontend::ModuleManager::getInstance().find_module_file(dep);
            if (dep_path.empty()) dep_path = dep;
            auto ft = fs::last_write_time(dep_path, e);
            int64_t dn = e ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
            uint64_t ds = e ? 0 : fs::file_size(dep_path, e);
            write_i64(buf, dn);
            write_u64(buf, ds);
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
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<AST::Program> ModuleCache::try_load_module(
    const std::string& module_name,
    const std::string& source_path) {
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
        // magic
        if (pos + 4 > buf.size()) return nullptr;
        if (std::memcmp(buf.data()+pos, "MC1\0", 4) != 0) return nullptr;
        pos += 4;
        int64_t stored_self_nanos = read_i64(buf, pos);
        uint64_t stored_self_size = read_u64(buf, pos);

        // check compiler stamp if present
        if (stored_self_nanos != 0 || stored_self_size != 0) {
            int64_t cur_nanos = 0; uint64_t cur_size = 0;
            if (!get_self_stamp(cur_nanos, cur_size) ||
                cur_nanos != stored_self_nanos || cur_size != stored_self_size) {
                return nullptr;
            }
        }

        std::string stored_name = read_str(buf, pos);
        if (stored_name != module_name) return nullptr;
        int64_t stored_src_nanos = read_i64(buf, pos);
        uint64_t stored_src_size = read_u64(buf, pos);

        // verify source freshness
        std::error_code e;
        auto ft = fs::last_write_time(source_path, e);
        if (e) return nullptr;
        int64_t cur_src_nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
        if (cur_src_nanos != stored_src_nanos) return nullptr;
        auto cur_src_size = fs::file_size(source_path, e);
        if (e || cur_src_size != stored_src_size) return nullptr;

        uint32_t dep_count = read_u32(buf, pos);
        for (uint32_t i = 0; i < dep_count; ++i) {
            std::string dep = read_str(buf, pos);
            int64_t dn = read_i64(buf, pos);
            uint64_t ds = read_u64(buf, pos);
            std::error_code e2;
            std::string dep_path = LM::Frontend::ModuleManager::getInstance().find_module_file(dep);
            if (dep_path.empty() || !fs::exists(dep_path, e2) || !fs::is_regular_file(dep_path, e2)) return nullptr;
            auto ft2 = fs::last_write_time(dep_path, e2);
            if (e2) return nullptr;
            int64_t cn = std::chrono::duration_cast<std::chrono::nanoseconds>(ft2.time_since_epoch()).count();
            if (cn != dn) return nullptr;
            auto cs = fs::file_size(dep_path, e2);
            if (e2 || cs != ds) return nullptr;
        }

        // AST blob
        uint32_t ast_len = read_u32(buf, pos);
        if (pos + ast_len > buf.size()) return nullptr;
        std::vector<uint8_t> ast_bytes(buf.begin()+pos, buf.begin()+pos+ast_len);
        pos += ast_len;

        auto ast = ASTSerializer::deserialize(ast_bytes);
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

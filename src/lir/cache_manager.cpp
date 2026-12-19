#include "cache_manager.hh"
#include "serializer.hh"
#include "function_registry.hh"
#include "functions.hh"
#include "builtin_functions.hh"
#include "../frontend/module_manager.hh"
#include <filesystem>
#include <fstream>
#include <chrono>
#include <iostream>
#include <cstdlib>
#include <algorithm>
#include <unordered_set>
#include <cstring>
#include <cctype>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace LM {
namespace LIR {

bool CacheManager::enabled_ = true;

bool CacheManager::is_cache_enabled() {
    if (std::getenv("LYMAR_DISABLE_CACHE") || std::getenv("LYMAR_NO_CACHE")) {
        return false;
    }
    return enabled_;
}

void CacheManager::set_cache_enabled(bool enabled) {
    enabled_ = enabled;
}

std::string CacheManager::get_cache_directory() {
    const char* env_dir = std::getenv("LYMAR_CACHE_DIR");
    if (env_dir && *env_dir) {
        return std::string(env_dir);
    }
    return ".cache/lymar";
}

void CacheManager::clear_cache() {
    std::error_code ec;
    fs::remove_all(get_cache_directory(), ec);
}

std::string CacheManager::compute_cache_path(const std::string& entry_file) {
    std::string norm = entry_file;
    for (char& c : norm) {
        if (c == '\\') c = '/';
    }
    std::string sanitized = norm;
    for (char& c : sanitized) {
        if (c == '/' || c == ':' || c == '.' || c == ' ') {
            c = '_';
        }
    }
    // Add 64-bit hash suffix to prevent any collision
    size_t h = std::hash<std::string>{}(norm);
    char hex[24];
    snprintf(hex, sizeof(hex), "_%016llx", static_cast<unsigned long long>(h));
    return get_cache_directory() + "/programs/" + sanitized + hex + ".lircache";
}

namespace {

struct CacheWriter {
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void u32(uint32_t v) {
        buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4);
    }
    void u64(uint64_t v) {
        buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8);
    }
    void i64(int64_t v) {
        buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8);
    }
    void bytes(const void* p, size_t n) {
        const auto* b = reinterpret_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }
};

struct CacheReader {
    const std::vector<uint8_t>& buf;
    size_t pos = 0;
    explicit CacheReader(const std::vector<uint8_t>& b) : buf(b) {}
    void need(size_t n) const {
        if (pos + n > buf.size()) throw std::runtime_error("Unexpected end of cache buffer");
    }
    uint8_t u8() { need(1); return buf[pos++]; }
    uint32_t u32() {
        need(4);
        uint32_t v;
        std::memcpy(&v, buf.data() + pos, 4);
        pos += 4;
        return v;
    }
    uint64_t u64() {
        need(8);
        uint64_t v;
        std::memcpy(&v, buf.data() + pos, 8);
        pos += 8;
        return v;
    }
    int64_t i64() {
        need(8);
        int64_t v;
        std::memcpy(&v, buf.data() + pos, 8);
        pos += 8;
        return v;
    }
    std::string str() {
        uint32_t len = u32();
        need(len);
        std::string s(reinterpret_cast<const char*>(buf.data() + pos), len);
        pos += len;
        return s;
    }
    std::vector<uint8_t> blob() {
        uint32_t len = u32();
        need(len);
        std::vector<uint8_t> out(buf.begin() + pos, buf.begin() + pos + len);
        pos += len;
        return out;
    }
};

// Stamp of the compiler executable itself. Source-file dependency checks alone
// cannot detect a compiler semantics change; without this, an older binary's LIR
// can be replayed after the compiler is rebuilt (stale folded code, etc.).
// Returns false when the running binary cannot be located (check is then skipped).
bool get_self_binary_stamp(int64_t& nanos, uint64_t& size) {
    std::error_code ec;
    fs::path self;
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) return false;
    self = fs::path(buf);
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

} // namespace

bool CacheManager::save_program_cache(
    const std::string& entry_file,
    const LIR_Function& top_level_func,
    bool verbose
) {
    if (!is_cache_enabled()) return false;

    try {
        std::string cache_path = compute_cache_path(entry_file);
        fs::path parent_dir = fs::path(cache_path).parent_path();
        std::error_code ec;
        fs::create_directories(parent_dir, ec);
        if (ec) return false;

        std::unordered_set<std::string> seen_paths;
        std::vector<std::string> dep_paths;

        auto add_dep = [&](const std::string& p) {
            if (p.empty()) return;
            std::error_code ec2;
            if (fs::exists(p, ec2) && fs::is_regular_file(p, ec2)) {
                std::string norm = fs::path(p).lexically_normal().generic_string();
                if (seen_paths.insert(norm).second) {
                    dep_paths.push_back(p);
                }
            }
        };

        add_dep(entry_file);
        auto all_modules = LM::Frontend::ModuleManager::getInstance().get_all_modules();
        for (const auto& [mod_name, mod] : all_modules) {
            if (mod && !mod->path.empty()) {
                add_dep(mod->path);
            }
        }

        CacheWriter w;
        w.bytes("LMC1", 4);
        w.u8(1); // cache format version (v1: compile-target OS + gg backend bytes)
        w.u8(1); // ABI version
        w.u8(static_cast<uint8_t>(LM::Frontend::ModuleManager::target_os())); // compile-target specialization
        w.u8(static_cast<uint8_t>(LM::Frontend::ModuleManager::gg_backend())); // compile-time gg backend specialization

        // Compiler-binary stamp: invalidates every cache produced by a different build.
        int64_t self_nanos = 0; uint64_t self_size = 0;
        get_self_binary_stamp(self_nanos, self_size); // 0/0 => unavailable, check skipped
        w.i64(self_nanos);
        w.u64(self_size);

        // Dependencies
        w.u32(static_cast<uint32_t>(dep_paths.size()));
        for (const auto& path : dep_paths) {
            std::error_code ec2;
            auto ftime = fs::last_write_time(path, ec2);
            int64_t nanos = ec2 ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
            uint64_t size = ec2 ? 0 : fs::file_size(path, ec2);
            w.str(path);
            w.i64(nanos);
            w.u64(size);
        }

        // Functions (skip builtins)
        auto& registry = FunctionRegistry::getInstance();
        auto all_func_names = registry.getFunctionNames();
        std::vector<std::string> func_names;
        for (const auto& name : all_func_names) {
            if (BuiltinUtils::isBuiltinFunction(name)) continue;
            func_names.push_back(name);
        }

        w.u32(static_cast<uint32_t>(func_names.size()));
        for (const auto& name : func_names) {
            auto* func = registry.getFunction(name);
            if (!func) {
                w.str(name);
                w.u32(0);
                continue;
            }
            auto f_bytes = Serializer::serialize(*func);
            w.str(name);
            w.u32(static_cast<uint32_t>(f_bytes.size()));
            w.bytes(f_bytes.data(), f_bytes.size());
        }

        // Top-level wrapper function
        auto top_bytes = Serializer::serialize(top_level_func);
        w.u32(static_cast<uint32_t>(top_bytes.size()));
        w.bytes(top_bytes.data(), top_bytes.size());

        // Write to tmp then atomic rename
        std::string tmp_path = cache_path + ".tmp";
        std::ofstream out(tmp_path, std::ios::binary);
        if (!out.is_open()) return false;
        out.write(reinterpret_cast<const char*>(w.buf.data()), w.buf.size());
        out.close();

        fs::rename(tmp_path, cache_path, ec);
        if (ec) {
            fs::remove(tmp_path, ec);
            return false;
        }

        if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
            std::cerr << "[CACHE_SAVE] " << entry_file << " -> " << cache_path
                      << " (" << dep_paths.size() << " deps, " << func_names.size() << " funcs, "
                      << w.buf.size() / 1024 << " KB)\n";
        }
        return true;
    } catch (const std::exception& e) {
        if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
            std::cerr << "[CACHE_SAVE_ERROR] " << e.what() << "\n";
        }
        return false;
    }
}

std::unique_ptr<LIR_Function> CacheManager::try_load_program_cache(
    const std::string& entry_file,
    bool verbose
) {
    if (!is_cache_enabled()) return nullptr;

    try {
        std::string cache_path = compute_cache_path(entry_file);
        std::error_code ec;
        if (!fs::exists(cache_path, ec)) return nullptr;

        std::ifstream in(cache_path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) return nullptr;
        std::streamsize file_size = in.tellg();
        if (file_size < 10) return nullptr;
        in.seekg(0, std::ios::beg);

        std::vector<uint8_t> buffer(file_size);
        if (!in.read(reinterpret_cast<char*>(buffer.data()), file_size)) return nullptr;
        in.close();

        CacheReader r(buffer);
        char magic[4];
        r.need(4);
        std::memcpy(magic, buffer.data() + r.pos, 4);
        r.pos += 4;
        if (std::memcmp(magic, "LMC1", 4) != 0) return nullptr;

        uint8_t version = r.u8();
        uint8_t abi_version = r.u8();
        if (version != 1 || abi_version != 1) return nullptr;

        // Compile-target specialization: TARGET_OS/GG_BACKEND-dependent LIR differs per target/backend.
        if (r.u8() != static_cast<uint8_t>(LM::Frontend::ModuleManager::target_os())) return nullptr;
        if (r.u8() != static_cast<uint8_t>(LM::Frontend::ModuleManager::gg_backend())) return nullptr;

        // Validate compiler-binary stamp (0/0 means the writer could not stamp; skip).
        {
            int64_t stored_self_nanos = r.i64();
            uint64_t stored_self_size = r.u64();
            if (stored_self_nanos != 0 || stored_self_size != 0) {
                int64_t cur_self_nanos = 0; uint64_t cur_self_size = 0;
                if (!get_self_binary_stamp(cur_self_nanos, cur_self_size) ||
                    cur_self_nanos != stored_self_nanos || cur_self_size != stored_self_size) {
                    if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
                        std::cerr << "[CACHE_MISS] Compiler binary changed: " << entry_file << "\n";
                    }
                    return nullptr;
                }
            }
        }

        // Validate dependencies
        uint32_t dep_count = r.u32();
        for (uint32_t i = 0; i < dep_count; ++i) {
            std::string path = r.str();
            int64_t stored_nanos = r.i64();
            uint64_t stored_size = r.u64();

            if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
                if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
                    std::cerr << "[CACHE_MISS] Dependency missing: " << path << "\n";
                }
                return nullptr;
            }
            auto current_time = fs::last_write_time(path, ec);
            if (ec) return nullptr;
            int64_t current_nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(current_time.time_since_epoch()).count();
            if (current_nanos != stored_nanos) {
                if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
                    std::cerr << "[CACHE_MISS] Dependency modified (time): " << path << "\n";
                }
                return nullptr;
            }
            auto current_size = fs::file_size(path, ec);
            if (ec || current_size != stored_size) {
                if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
                    std::cerr << "[CACHE_MISS] Dependency modified (size): " << path << "\n";
                }
                return nullptr;
            }
        }

        // Cache Hit!
        if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
            std::cerr << "[CACHE_HIT] Loading " << entry_file << " from " << cache_path << "\n";
        }

        auto& registry = FunctionRegistry::getInstance();
        auto& func_manager = LIRFunctionManager::getInstance();
        registry.clear();
        func_manager.clear();

        // Register standard runtime builtins into FunctionRegistry
        BuiltinUtils::initializeBuiltins();
        for (const auto& name : BuiltinUtils::getBuiltinFunctionNames()) {
            auto lir_func = std::make_unique<LIR_Function>("builtin_" + name, 0);
            lir_func->name = name;
            lir_func->param_count = 0;
            LIR_Inst call_inst(LIR_Op::Call, 0, 0, 0, 0);
            call_inst.dst = 0;
            call_inst.a = 0;
            call_inst.b = 0;
            lir_func->instructions.push_back(call_inst);
            LIR_Inst ret_inst(LIR_Op::Return, 0, 0, 0, 0);
            ret_inst.a = 0;
            lir_func->instructions.push_back(ret_inst);
            registry.registerVerifiedFunction(name, std::move(lir_func));
        }

        uint32_t func_count = r.u32();
        for (uint32_t i = 0; i < func_count; ++i) {
            std::string name = r.str();
            auto f_bytes = r.blob();
            if (f_bytes.empty()) continue;
            if (BuiltinUtils::isBuiltinFunction(name)) continue;

            LIR_Function func = Serializer::deserialize(f_bytes);

            // Populate LIRFunctionManager
            std::vector<LIRParameter> params;
            for (size_t p = 0; p < func.param_count; ++p) {
                LIRParameter param;
                param.name = "arg" + std::to_string(p);
                auto it = func.register_types.find(static_cast<Reg>(p));
                param.type = (it != func.register_types.end()) ? it->second : Type::I64;
                params.push_back(param);
            }
            auto lir_f = std::make_shared<LIRFunction>(name, params, Type::I64, nullptr);
            lir_f->memory_effects_ = func.memory_effects;
            lir_f->inferred_effects_ = func.inferred_effects;
            lir_f->ownership_parameters_ = func.ownership_parameters;
            lir_f->ownership_captures_ = func.ownership_captures;
            lir_f->ownership_provenance_ = func.ownership_provenance;
            lir_f->register_count_ = func.register_count;
            lir_f->return_language_type = func.return_language_type;
            lir_f->setRegisterLanguageTypes(func.register_language_types);
            lir_f->setRegisterTypes(func.register_types);
            lir_f->setInstructions(func.instructions);
            func_manager.registerCachedFunction(name, lir_f);

            // Populate FunctionRegistry directly without re-running heavy verification
            registry.registerVerifiedFunction(name, std::make_unique<LIR_Function>(std::move(func)));
        }

        // Read top-level wrapper
        auto top_bytes = r.blob();
        if (top_bytes.empty()) return nullptr;
        LIR_Function top_level = Serializer::deserialize(top_bytes);
        return std::make_unique<LIR_Function>(std::move(top_level));
    } catch (const std::exception& e) {
        if (verbose || std::getenv("LYMAR_TRACE_CACHE")) {
            std::cerr << "[CACHE_LOAD_ERROR] " << e.what() << "\n";
        }
        return nullptr;
    }
}

namespace {

uint64_t fnv1a_update(uint64_t h, const void* data, size_t n) {
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string canonical_cache_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(path), ec);
    if (ec) p = fs::path(path).lexically_normal();
    std::string s = p.generic_string();
#ifdef _WIN32
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
#endif
    return s;
}

bool hash_file_for_cache(const std::string& path, uint64_t& out_hash, uint64_t& out_size) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    uint64_t h = 1469598103934665603ULL;
    uint64_t total = 0;
    char buf[8192];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        if (n <= 0) break;
        h = fnv1a_update(h, buf, static_cast<size_t>(n));
        total += static_cast<uint64_t>(n);
    }
    if (in.bad()) return false;
    out_hash = h;
    out_size = total;
    return true;
}

std::string build_option_signature(const BuildCacheOptions& opts) {
    std::string sig;
    auto add = [&](const std::string& v) {
        sig += v;
        sig.push_back('\x1f');
    };
    add(opts.target);
    add(opts.arch);
    add(std::to_string(opts.opt_level));
    add(std::to_string(opts.artifact_type));
    add(opts.debug ? "1" : "0");
    add(opts.strip ? "1" : "0");
    add(opts.strict_verification ? "1" : "0");
    add(opts.use_wasm ? "1" : "0");
    add(opts.use_wasi ? "1" : "0");
    add(std::getenv("LYMAR_GG_BACKEND") ? std::getenv("LYMAR_GG_BACKEND") : "");
    for (const char* list_name : {"inc", "nsrc", "ninc", "ncflag", "nlink", "bhdr", "blib", "bns"}) {
        add(list_name);
        const std::vector<std::string>* list = nullptr;
        if (std::string(list_name) == "inc") list = &opts.include_dirs;
        else if (std::string(list_name) == "nsrc") list = &opts.native_sources;
        else if (std::string(list_name) == "ninc") list = &opts.native_include_dirs;
        else if (std::string(list_name) == "ncflag") list = &opts.native_cflags;
        else if (std::string(list_name) == "nlink") list = &opts.native_link_libs;
        else if (std::string(list_name) == "bhdr") list = &opts.bind_headers;
        else if (std::string(list_name) == "blib") list = &opts.bind_lib_paths;
        else if (std::string(list_name) == "bns") list = &opts.bind_namespaces;
        if (list) {
            add(std::to_string(list->size()));
            for (const auto& item : *list) add(item);
        }
    }
    return sig;
}

std::string build_cache_base_path(const std::string& entry_file, const BuildCacheOptions& opts) {
    std::string norm = entry_file;
    for (char& c : norm) if (c == '\\') c = '/';
    std::string sanitized = norm;
    for (char& c : sanitized) {
        if (c == '/' || c == ':' || c == '.' || c == ' ') c = '_';
    }
    std::string sig = build_option_signature(opts);
    uint64_t h = 1469598103934665603ULL;
    h = fnv1a_update(h, norm.data(), norm.size());
    h = fnv1a_update(h, sig.data(), sig.size());
    char hex[24];
    snprintf(hex, sizeof(hex), "_%016llx", static_cast<unsigned long long>(h));
    return CacheManager::get_cache_directory() + "/builds/" + sanitized + hex + ".buildcache";
}

std::vector<std::string> collect_build_dependencies(const std::string& entry_file, const BuildCacheOptions& opts) {
    std::unordered_set<std::string> seen;
    std::vector<std::string> paths;
    auto add_path = [&](const std::string& raw) {
        if (raw.empty()) return;
        std::error_code ec;
        if (!fs::exists(raw, ec) || !fs::is_regular_file(raw, ec)) return;
        std::string norm = canonical_cache_path(raw);
        if (seen.insert(norm).second) paths.push_back(norm);
    };
    add_path(entry_file);
    auto all_modules = LM::Frontend::ModuleManager::getInstance().get_all_modules();
    for (const auto& [name, mod] : all_modules) {
        if (mod && !mod->path.empty()) add_path(mod->path);
    }
    for (const auto& p : opts.native_sources) add_path(p);
    for (const auto& p : opts.bind_headers) add_path(p);
    std::sort(paths.begin(), paths.end());
    return paths;
}

} // namespace

bool CacheManager::try_restore_build_cache(
    const std::string& entry_file,
    const BuildCacheOptions& opts,
    bool verbose
) {
    if (!is_cache_enabled()) return false;
    bool trace = verbose || std::getenv("LYMAR_TRACE_CACHE");
    try {
        if (opts.output_file.empty()) return false;
        std::string base = build_cache_base_path(entry_file, opts);
        std::string manifest_path = base + ".manifest";
        std::string artifact_path = base + ".artifact";
        std::error_code ec;
        if (!fs::exists(manifest_path, ec) || !fs::exists(artifact_path, ec)) {
            if (trace) std::cerr << "[CACHE_MISS] Build manifest missing: " << entry_file << "\n";
            return false;
        }
        std::ifstream in(manifest_path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) return false;
        std::streamsize msize = in.tellg();
        if (msize < 16) return false;
        in.seekg(0, std::ios::beg);
        std::vector<uint8_t> buf(static_cast<size_t>(msize));
        if (!in.read(reinterpret_cast<char*>(buf.data()), msize)) return false;
        in.close();

        CacheReader r(buf);
        r.need(4);
        if (std::memcmp(buf.data(), "LMCB", 4) != 0) return false;
        r.pos += 4;
        uint8_t version = r.u8();
        uint8_t abi = r.u8();
        if (version != 1 || abi != 1) return false;
        int64_t stored_nanos = r.i64();
        uint64_t stored_size = r.u64();
        if (stored_nanos != 0 || stored_size != 0) {
            int64_t cur_nanos = 0; uint64_t cur_size = 0;
            if (!get_self_binary_stamp(cur_nanos, cur_size) ||
                cur_nanos != stored_nanos || cur_size != stored_size) {
                if (trace) std::cerr << "[CACHE_MISS] Compiler binary changed: " << entry_file << "\n";
                return false;
            }
        }
        std::string stored_sig = r.str();
        if (stored_sig != build_option_signature(opts)) return false;
        uint32_t dep_count = r.u32();
        for (uint32_t i = 0; i < dep_count; ++i) {
            std::string path = r.str();
            uint64_t stored_hash = r.u64();
            uint64_t stored_file_size = r.u64();
            uint64_t cur_hash = 0; uint64_t cur_file_size = 0;
            if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
                if (trace) std::cerr << "[CACHE_MISS] Build dependency missing: " << path << "\n";
                return false;
            }
            if (!hash_file_for_cache(path, cur_hash, cur_file_size) ||
                cur_hash != stored_hash || cur_file_size != stored_file_size) {
                if (trace) std::cerr << "[CACHE_MISS] Build dependency modified: " << path << "\n";
                return false;
            }
        }
        uint64_t stored_artifact_size = r.u64();
        std::error_code ec2;
        uint64_t cur_artifact_size = fs::file_size(artifact_path, ec2);
        if (ec2 || cur_artifact_size != stored_artifact_size) return false;

        fs::path out_path(opts.output_file);
        if (out_path.has_parent_path()) {
            std::error_code ec3;
            fs::create_directories(out_path.parent_path(), ec3);
        }
        std::ifstream src(artifact_path, std::ios::binary);
        if (!src.is_open()) return false;
        std::ofstream dst(opts.output_file, std::ios::binary | std::ios::trunc);
        if (!dst.is_open()) return false;
        dst << src.rdbuf();
        dst.close();
        if (!dst) return false;
        if (trace) {
            std::cerr << "[CACHE_HIT] Build artifact restored: " << entry_file
                      << " -> " << opts.output_file << " (" << dep_count << " deps)\n";
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool CacheManager::save_build_cache(
    const std::string& entry_file,
    const BuildCacheOptions& opts,
    bool verbose
) {
    if (!is_cache_enabled()) return false;
    bool trace = verbose || std::getenv("LYMAR_TRACE_CACHE");
    try {
        if (opts.output_file.empty()) return false;
        std::error_code ec;
        if (!fs::exists(opts.output_file, ec) || !fs::is_regular_file(opts.output_file, ec)) return false;
        std::string base = build_cache_base_path(entry_file, opts);
        std::string manifest_path = base + ".manifest";
        std::string artifact_path = base + ".artifact";
        fs::path dir = fs::path(base).parent_path();
        fs::create_directories(dir, ec);
        if (ec) return false;

        uint64_t artifact_size = fs::file_size(opts.output_file, ec);
        if (ec) return false;
        std::string tmp_artifact = artifact_path + ".tmp";
        fs::copy_file(opts.output_file, tmp_artifact, fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
        fs::rename(tmp_artifact, artifact_path, ec);
        if (ec) {
            fs::remove(artifact_path, ec);
            ec.clear();
            fs::rename(tmp_artifact, artifact_path, ec);
            if (ec) { fs::remove(tmp_artifact, ec); return false; }
        }

        std::vector<std::string> deps = collect_build_dependencies(entry_file, opts);
        CacheWriter w;
        w.bytes("LMCB", 4);
        w.u8(1);
        w.u8(1);
        int64_t self_nanos = 0; uint64_t self_size = 0;
        get_self_binary_stamp(self_nanos, self_size);
        w.i64(self_nanos);
        w.u64(self_size);
        w.str(build_option_signature(opts));
        w.u32(static_cast<uint32_t>(deps.size()));
        for (const auto& path : deps) {
            uint64_t h = 0; uint64_t sz = 0;
            if (!hash_file_for_cache(path, h, sz)) return false;
            w.str(path);
            w.u64(h);
            w.u64(sz);
        }
        w.u64(artifact_size);

        std::string tmp_manifest = manifest_path + ".tmp";
        std::ofstream out(tmp_manifest, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write(reinterpret_cast<const char*>(w.buf.data()), static_cast<std::streamsize>(w.buf.size()));
        out.close();
        if (!out) return false;
        fs::rename(tmp_manifest, manifest_path, ec);
        if (ec) {
            fs::remove(manifest_path, ec);
            ec.clear();
            fs::rename(tmp_manifest, manifest_path, ec);
            if (ec) { fs::remove(tmp_manifest, ec); return false; }
        }
        if (trace) {
            std::cerr << "[CACHE_SAVE] Build artifact: " << entry_file << " -> " << opts.output_file
                      << " (" << deps.size() << " deps, " << artifact_size / 1024 << " KB)\n";
        }
        return true;
    } catch (const std::exception& e) {
        if (trace) std::cerr << "[CACHE_SAVE_ERROR] build: " << e.what() << "\n";
        return false;
    }
}

} // namespace LIR
} // namespace LM

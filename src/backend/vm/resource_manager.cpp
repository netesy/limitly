#include "resource_manager.hh"
#include "../../runtime/hash_engine.hh"
#include "../../runtime/os_info.hh"
#include "register.hh"
#include "vm_list.hh"
#include "vm_tuple.hh"
#include "vm_runtime.hh"
#include "vm_value.hh"
#include "vm_string.hh"
#include "../../memory/structured_concurrency.hh"
#include <iostream>
#include "../channel.hh"
#include "../fiber.hh"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>
#include <memory>
#include <array>
#include <algorithm>
#include <sstream>
#include <cmath>
#include <atomic>
#include <mutex>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <unordered_set>


#include "../../runtime/software_graphics.hh"

#include "../../runtime/sokol/sokol_app_runtime.hh"

// Platform-specific headers and macros
#if defined(_WIN32)
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
    #include <bcrypt.h>
    #include <io.h>
    #define SOCKET_CLOSE(fd) ::closesocket(fd)
    #define POLL_FUNC(fds, nfds, timeout) ::WSAPoll(fds, nfds, timeout)
    #define MSG_NOSIGNAL 0
    #ifndef POLLIN
        #define POLLIN POLLRDNORM
    #endif
    #ifndef MSG_WAITALL
        #define MSG_WAITALL 0x8
    #endif
    typedef int socklen_t;
    using NativeSocket = SOCKET;
    static constexpr NativeSocket INVALID_NATIVE_SOCKET = INVALID_SOCKET;
    #ifndef _SSIZE_T_DEFINED
        #define _SSIZE_T_DEFINED
        #ifdef _WIN64
            typedef __int64 ssize_t;
        #else
            typedef int ssize_t;
        #endif
    #endif
    #ifdef DELETE
        #undef DELETE
    #endif
#else
    #include <unistd.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <fcntl.h>
    #include <poll.h>
    #if defined(__APPLE__)
        #include <sys/random.h>
    #elif defined(__linux__)
        #include <sys/random.h>
    #endif
    #define SOCKET_CLOSE(fd) ::close(fd)
    #define POLL_FUNC(fds, nfds, timeout) ::poll(fds, nfds, timeout)
    #ifndef MSG_NOSIGNAL
        #define MSG_NOSIGNAL 0
    #endif
        using NativeSocket = int;
        static constexpr NativeSocket INVALID_NATIVE_SOCKET = -1;
#endif

static bool native_socket_valid(NativeSocket socket) {
        return socket != INVALID_NATIVE_SOCKET;
}

namespace LM {
namespace Backend {
namespace VM {

// Helper to inspect header type
static ObjHeader* check_header_type(RegisterValue value, uint32_t type_id) {
    if (!IS_PTR(value)) return nullptr;
    ObjHeader* header = reinterpret_cast<ObjHeader*>(UNBOX_PTR(value));
    return (header && header->type_id == type_id) ? header : nullptr;
}

// ===================== Value extraction helpers =====================

const char* register_value_to_cstr(RegisterValue val) {
    if (!IS_PTR(val)) return nullptr;
    ObjHeader* h = (ObjHeader*)UNBOX_PTR(val);
    if (!h) return nullptr;
    if (h->type_id == TYPE_STRING) {
        return ((LmStringHeader*)h)->data;
    }
    if (h->type_id == TYPE_BOX) {
        LmBox* box = (LmBox*)h;
        if (box->type == LM_BOX_STRING) return (const char*)box->value.as_ptr;
    }
    return nullptr;
}

int64_t register_value_to_i64(RegisterValue val) {
    if (IS_INT(val)) return UNBOX_INT(val);
    if (IS_PTR(val)) {
        ObjHeader* h = (ObjHeader*)UNBOX_PTR(val);
        if (!h) return 0;
        if (h->type_id == TYPE_I64) return ((ObjI64*)h)->value;
        if (h->type_id == TYPE_U64) return (int64_t)((ObjU64*)h)->value;
        if (h->type_id == TYPE_BOX) {
            LmBox* box = (LmBox*)h;
            if (box->type == LM_BOX_INT) return box->value.as_int;
        }
    }
    return 0;
}

static double register_value_to_double(RegisterValue val) {
    return as_float(val);
}

namespace {

#if defined(_WIN32)
class SocketInitializer {
public:
    SocketInitializer() {
        WSADATA wsaData;
        WSAStartup(MAKEWORD(2, 2), &wsaData);
    }
    ~SocketInitializer() {
        WSACleanup();
    }
};
static SocketInitializer g_socket_initializer;
#endif

/**
 * fill_random_internal
 * Fills a buffer with cryptographically secure random bytes.
 */
static void fill_random_internal(char* out, size_t n) {
#if defined(_WIN32)
    HCRYPTPROV hProv;
    if (CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
        CryptGenRandom(hProv, (DWORD)n, (BYTE*)out);
        CryptReleaseContext(hProv, 0);
        return;
    }
#elif defined(__APPLE__)
    if (getentropy(out, n) == 0) return;
#elif defined(__linux__)
    ssize_t got = 0;
    while ((size_t)got < n) {
        ssize_t r = ::getrandom(out + got, n - (size_t)got, 0);
        if (r <= 0) break;
        got += r;
    }
    if ((size_t)got == n) return;
#endif
    // Fallback for other POSIX or if syscalls fail
    FILE* f = std::fopen("/dev/urandom", "rb");
    if (f) {
        size_t rd = std::fread(out, 1, n, f);
        std::fclose(f);
        if (rd == n) return;
    }
    // Stronger fallback using <random>
    try {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<> distrib(0, 255);
        for (size_t i = 0; i < n; ++i) {
            out[i] = static_cast<char>(distrib(gen));
        }
    } catch (...) {
        throw std::runtime_error("Failed to gather sufficient entropy");
    }
}

// Build a heap-allocated string box from a C-string.
RegisterValue make_string_value(const char* s) {
    if (!s) return VAL_NIL;
    LmBox* box = lm_box_string(s);
    return box ? BOX_PTR(box) : VAL_NIL;
}

RegisterValue make_string_bytes(const char* data, size_t length) {
    if (!data && length) return VAL_NIL;
    auto* value = lm_str_from_bytes(data ? data : "", static_cast<uint64_t>(length));
    return value ? BOX_PTR(value) : VAL_NIL;
}

RegisterValue make_i64(int64_t v) {
    return lm_alloc_i64(v);
}

using LM::Runtime::HashEngine;
using LM::Runtime::compute_hmac;

} // anonymous namespace

// ===================== Software Graphics Backend =====================

struct VMGraphicsAccess {
    using Base=Resource; using Value=RegisterValue; using List=LmList;
    static Value boolean(bool value) {return value?VAL_TRUE:VAL_FALSE;}
    static Value nil() {return VAL_NIL;}
    static void* list(Value value) {return check_header_type(value,TYPE_LIST);}
    static int64_t integer(Value value) {return register_value_to_i64(value);}
    static double floating(Value value) {return register_value_to_double(value);}
    static const char* string(Value value) {return register_value_to_cstr(value);}
    static size_t length(List* value) {return lm_list_len(value);}
    static Value item(List* value,size_t index) {return lm_list_get(value,index);}
    static List* new_list() {return lm_list_new();}
    static void append(List* list,Value value) {lm_list_append(list,value);}
    static Value pointer(List* value) {return BOX_PTR(value);}
    // make_i64, not BOX_INT: it keeps the immediate encoding when the value fits and
    // heap-promotes when it does not, matching make_integer below.
    static Value number(int64_t value) {return make_i64(value);}
    static Value make_integer(int64_t value) {return make_i64(value);}
    static Value real(double value) {return make_float(value);}
};
using SoftwareGraphicsResource=LM::Runtime::SoftwareGraphicsResource<VMGraphicsAccess>;

// ===================== Concrete Resource Implementations =====================

/**
 * FileResource
 * Provides basic file system access.
 */
class FileResource : public Resource {
public:
    FileResource() = default;
    ~FileResource() override {
        if (fp_) std::fclose(fp_);
    }

    ResourceType getType() const override { return ResourceType::FILE; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::OPEN: {
                if (fp_) { std::fclose(fp_); fp_ = nullptr; }
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                const char* mode = args.size() > 1 ? register_value_to_cstr(args[1]) : nullptr;
                if (!path || !mode) return VAL_FALSE;
                fp_ = std::fopen(path, mode);
                return fp_ ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::CLOSE: {
                if (fp_) { std::fclose(fp_); fp_ = nullptr; }
                return VAL_TRUE;
            }
            case ResourceOperation::READ: {
                if (!fp_) return VAL_NIL;
                long cur = std::ftell(fp_);
                if (cur < 0) return VAL_NIL;
                std::fseek(fp_, 0, SEEK_END);
                long end = std::ftell(fp_);
                std::fseek(fp_, cur, SEEK_SET);

                size_t n = (size_t)(end - cur);
                std::vector<char> buf(n + 1, 0);
                size_t rd = (n > 0) ? std::fread(buf.data(), 1, n, fp_) : 0;
                buf[rd] = 0;
                return make_string_value(buf.data());
            }
            case ResourceOperation::READ_BYTES: {
                // Binary read — returns a [int] list of raw byte values (0..255).
                // Unlike READ (make_string_value), handles embedded \0 bytes correctly.
                if (!fp_) return VAL_NIL;
                long cur = std::ftell(fp_);
                if (cur < 0) return VAL_NIL;
                std::fseek(fp_, 0, SEEK_END);
                long end = std::ftell(fp_);
                std::fseek(fp_, cur, SEEK_SET);

                size_t n = (size_t)(end - cur);
                LmList* list = lm_list_new();
                if (!list) return VAL_NIL;
                if (n > 0) {
                    std::vector<uint8_t> rawbuf(n);
                    size_t rd = std::fread(rawbuf.data(), 1, n, fp_);
                    for (size_t i = 0; i < rd; ++i) {
                        lm_list_append(list, BOX_INT((int64_t)(uint8_t)rawbuf[i]));
                    }
                }
                return BOX_PTR(list);
            }
            case ResourceOperation::WRITE: {

                if (!fp_) return VAL_FALSE;
                const char* data = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!data) return VAL_FALSE;
                size_t len = std::strlen(data);
                size_t w = std::fwrite(data, 1, len, fp_);
                std::fflush(fp_);
                return (w == len) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::POLL: {
                return fp_ ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::FLUSH: {
                if (fp_) {
                    std::fflush(fp_);
                    return VAL_TRUE;
                }
                return VAL_FALSE;
            }
            case ResourceOperation::MKDIR: {
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!path) return VAL_FALSE;
                try {
                    return std::filesystem::create_directories(path) ? VAL_TRUE : VAL_FALSE;
                } catch (...) { return VAL_FALSE; }
            }
            case ResourceOperation::READDIR: {
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!path) return VAL_NIL;
                try {
                    std::string res;
                    for (const auto& entry : std::filesystem::directory_iterator(path)) {
                        res += entry.path().filename().string() + "\n";
                    }
                    return make_string_value(res.c_str());
                } catch (...) { return VAL_NIL; }
            }
            case ResourceOperation::RENAME: {
                const char* old_path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                const char* new_path = args.size() > 1 ? register_value_to_cstr(args[1]) : nullptr;
                if (!old_path || !new_path) return VAL_FALSE;
                try {
                    std::filesystem::rename(old_path, new_path);
                    return VAL_TRUE;
                } catch (...) { return VAL_FALSE; }
            }
            case ResourceOperation::EXISTS: {
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!path || !*path) return VAL_FALSE;
                return std::filesystem::exists(path) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::DELETE: {
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!path || !*path) return VAL_FALSE;
                try {
                    std::error_code ec;
                    return std::filesystem::remove(path, ec) ? VAL_TRUE : VAL_FALSE;
                } catch (...) { return VAL_FALSE; }
            }
            default:
                return VAL_NIL;
        }
    }

private:
    FILE* fp_ = nullptr;
};

class StdoutResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::STDOUT; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        if (op == ResourceOperation::WRITE) {
            if (args.empty()) return VAL_FALSE;
            LmStringHeader* s = lm_value_to_string(args[0]);
            if (s) {
                std::fwrite(s->data, 1, s->len, stdout);
                std::fflush(stdout);
                lm_str_free(s);
                return VAL_TRUE;
            }
            return VAL_FALSE;
        }
        return (op == ResourceOperation::CLOSE || op == ResourceOperation::POLL) ? VAL_TRUE : VAL_NIL;
    }
};

class StderrResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::STDERR; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        if (op == ResourceOperation::WRITE) {
            if (args.empty()) return VAL_FALSE;
            LmStringHeader* s = lm_value_to_string(args[0]);
            if (s) {
                std::fwrite(s->data, 1, s->len, stderr);
                std::fflush(stderr);
                lm_str_free(s);
                return VAL_TRUE;
            }
            return VAL_FALSE;
        }
        return (op == ResourceOperation::CLOSE || op == ResourceOperation::POLL) ? VAL_TRUE : VAL_NIL;
    }
};

/**
 * SocketResource
 * Provides TCP socket capabilities.
 */
class SocketResource : public Resource {
public:
    SocketResource() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (native_socket_valid(fd_)) {
            // On Windows, use SO_EXCLUSIVEADDRUSE to prevent port hijacking
            // On POSIX, SO_REUSEADDR allows TIME_WAIT reuse without active port hijacking
#ifdef _WIN32
            int opt = 1;
            ::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&opt, sizeof(opt));
#endif
        }
    }
    explicit SocketResource(int64_t fd) : fd_(static_cast<NativeSocket>(fd)) {}
    ~SocketResource() override {
        if (native_socket_valid(fd_)) SOCKET_CLOSE(fd_);
    }

    ResourceType getType() const override { return ResourceType::SOCKET; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::CONNECT: {
                const char* host = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                int64_t port = args.size() > 1 ? register_value_to_i64(args[1]) : 0;
                if (!host || port <= 0 || !native_socket_valid(fd_)) return VAL_FALSE;
                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)port);
                if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
                if (::connect(fd_, (struct sockaddr*)&addr, sizeof(addr)) != 0) return VAL_FALSE;
                set_nonblocking(fd_);
                return VAL_TRUE;
            }
            case ResourceOperation::SEND:
            case ResourceOperation::WRITE: {
                if (args.empty() || !native_socket_valid(fd_)) return VAL_FALSE;
                auto* data = lm_value_to_string(args[0]);
                if (!data) return VAL_FALSE;
                const auto sent = ::send(fd_, data->data,
                    static_cast<int>(data->len), MSG_NOSIGNAL);
                if (op == ResourceOperation::SEND) {
                    return (sent >= 0 && static_cast<uint64_t>(sent) == data->len)
                        ? VAL_TRUE : VAL_FALSE;
                }
                return sent >= 0 ? make_i64(sent) : VAL_NIL;
            }
            case ResourceOperation::RECEIVE:
            case ResourceOperation::READ: {
                if (!native_socket_valid(fd_)) return VAL_NIL;
                char buf[65536];
                ssize_t r = ::recv(fd_, buf, sizeof(buf), 0);
                if (r == 0) return make_string_bytes("", 0);
                if (r < 0) return VAL_NIL;
                return make_string_bytes(buf, static_cast<size_t>(r));
            }
            case ResourceOperation::BIND: {
                const char* host = args.size() > 0 ? register_value_to_cstr(args[0]) : "0.0.0.0";
                int64_t port = args.size() > 1 ? register_value_to_i64(args[1]) : 0;
                if (port < 0 || port > 65535 || !native_socket_valid(fd_)) return VAL_FALSE;
                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)port);
                if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
                return (::bind(fd_, (struct sockaddr*)&addr, sizeof(addr)) == 0) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::LISTEN: {
                int64_t backlog = args.size() > 0 ? register_value_to_i64(args[0]) : 128;
                if (!native_socket_valid(fd_) || ::listen(fd_, static_cast<int>(backlog)) != 0) return VAL_FALSE;
                set_nonblocking(fd_);
                return VAL_TRUE;
            }
            case ResourceOperation::ACCEPT: {
                if (!native_socket_valid(fd_)) return VAL_NIL;
                struct sockaddr_in client_addr;
                socklen_t client_len = sizeof(client_addr);
                NativeSocket client_fd = ::accept(fd_, (struct sockaddr*)&client_addr, &client_len);
                if (native_socket_valid(client_fd)) set_nonblocking(client_fd);
                return native_socket_valid(client_fd)
                    ? make_i64(static_cast<int64_t>(client_fd)) : VAL_NIL;
            }
            case ResourceOperation::CLOSE: {
                if (native_socket_valid(fd_)) {
                    SOCKET_CLOSE(fd_);
                    fd_ = INVALID_NATIVE_SOCKET;
                }
                return VAL_TRUE;
            }
            case ResourceOperation::POLL: {
                if (!native_socket_valid(fd_)) return VAL_FALSE;
                struct pollfd p;
                p.fd = fd_;
                p.events = POLLIN;
                return (POLL_FUNC(&p, 1, 0) > 0) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::NATIVE_HANDLE:
                return native_socket_valid(fd_)
                    ? make_i64(static_cast<int64_t>(fd_)) : VAL_NIL;
            case ResourceOperation::LOCAL_PORT: {
                if (!native_socket_valid(fd_)) return VAL_NIL;
                sockaddr_in address{};
                socklen_t length = sizeof(address);
                if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) != 0)
                    return VAL_NIL;
                return make_i64(ntohs(address.sin_port));
            }
            default:
                return VAL_NIL;
        }
    }
private:
    NativeSocket fd_ = INVALID_NATIVE_SOCKET;

    static void set_nonblocking(NativeSocket fd) {
#ifdef _WIN32
        u_long enabled = 1;
        ::ioctlsocket(fd, FIONBIO, &enabled);
#else
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
    }
};

class UdpSocketResource : public Resource {
public:
    UdpSocketResource() {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (native_socket_valid(fd_)) {
            int opt = 1;
            ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
            set_nonblocking(fd_);
        }
    }
    ~UdpSocketResource() override {
        if (native_socket_valid(fd_)) SOCKET_CLOSE(fd_);
    }

    ResourceType getType() const override { return ResourceType::UDP_SOCKET; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::BIND: {
                const char* host = args.size() > 0 ? register_value_to_cstr(args[0]) : "0.0.0.0";
                int64_t port = args.size() > 1 ? register_value_to_i64(args[1]) : 0;
                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)port);
                if (port < 0 || port > 65535 || !native_socket_valid(fd_) ||
                    ::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
                return (::bind(fd_, (struct sockaddr*)&addr, sizeof(addr)) == 0) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::SEND_TO: {
                const char* host = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                int64_t port = args.size() > 1 ? register_value_to_i64(args[1]) : 0;
                LmStringHeader* data = args.size() > 2 ? lm_value_to_string(args[2]) : nullptr;
                if (!host || port <= 0 || port > 65535 || !data ||
                    !native_socket_valid(fd_)) return VAL_FALSE;
                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)port);
                if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
                ssize_t s = ::sendto(fd_, data->data, static_cast<int>(data->len), 0,
                    (struct sockaddr*)&addr, sizeof(addr));
                return (s >= 0) ? make_i64((int64_t)s) : VAL_NIL;
            }
            case ResourceOperation::RECV_FROM:
            case ResourceOperation::RECV_ENVELOPE: {
                if (!native_socket_valid(fd_)) return VAL_NIL;
                char buf[65536];
                struct sockaddr_in from;
                socklen_t flen = sizeof(from);
                ssize_t r = ::recvfrom(fd_, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&from, &flen);
                if (r < 0) return VAL_NIL;
                char ip[INET_ADDRSTRLEN];
                ::inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                if (op == ResourceOperation::RECV_ENVELOPE) {
                    auto* packet = lm_tuple_new(3);
                    if (!packet) return VAL_NIL;
                    lm_tuple_set(packet, 0, make_string_value(ip));
                    lm_tuple_set(packet, 1, make_i64(ntohs(from.sin_port)));
                    lm_tuple_set(packet, 2, make_string_bytes(buf, static_cast<size_t>(r)));
                    return BOX_PTR(packet);
                }
                std::string prefix = std::string(ip) + ":" +
                    std::to_string(ntohs(from.sin_port)) + "\n";
                std::string res = prefix;
                res.append(buf, static_cast<size_t>(r));
                return make_string_bytes(res.data(), res.size());
            }
            case ResourceOperation::CLOSE: {
                if (native_socket_valid(fd_)) {
                    SOCKET_CLOSE(fd_);
                    fd_ = INVALID_NATIVE_SOCKET;
                }
                return VAL_TRUE;
            }
            case ResourceOperation::POLL: {
                if (!native_socket_valid(fd_)) return VAL_FALSE;
                struct pollfd p;
                p.fd = fd_;
                p.events = POLLIN;
                return (POLL_FUNC(&p, 1, 0) > 0) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::NATIVE_HANDLE:
                return native_socket_valid(fd_)
                    ? make_i64(static_cast<int64_t>(fd_)) : VAL_NIL;
            case ResourceOperation::LOCAL_PORT: {
                if (!native_socket_valid(fd_)) return VAL_NIL;
                sockaddr_in address{};
                socklen_t length = sizeof(address);
                if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) != 0)
                    return VAL_NIL;
                return make_i64(ntohs(address.sin_port));
            }
            default:
                return VAL_NIL;
        }
    }
private:
    NativeSocket fd_ = INVALID_NATIVE_SOCKET;

    static void set_nonblocking(NativeSocket fd) {
#ifdef _WIN32
        u_long enabled = 1;
        ::ioctlsocket(fd, FIONBIO, &enabled);
#else
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
    }
};

class ReactorResource : public Resource {
    struct Registration {
        int64_t resource_id;
        int fd;
        int mask;
    };

    std::unordered_map<int64_t, Registration> registrations_;

public:
    ResourceType getType() const override { return ResourceType::REACTOR; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        if (op == ResourceOperation::REACTOR_REGISTER) {
            if (args.size() < 3) return VAL_FALSE;
            const auto resource_id = register_value_to_i64(args[0]);
            const auto fd = register_value_to_i64(args[1]);
            const auto mask = register_value_to_i64(args[2]);
            if (resource_id <= 0 || fd < 0 || mask <= 0 || (mask & ~3) != 0)
                return VAL_FALSE;
            registrations_[resource_id] = {
                resource_id, static_cast<int>(fd), static_cast<int>(mask)};
            return VAL_TRUE;
        }
        if (op == ResourceOperation::REACTOR_UNREGISTER) {
            if (args.empty()) return VAL_FALSE;
            return registrations_.erase(register_value_to_i64(args[0])) != 0
                ? VAL_TRUE : VAL_FALSE;
        }
        if (op == ResourceOperation::REACTOR_WAIT) {
            std::vector<pollfd> descriptors;
            std::vector<int64_t> owners;
            descriptors.reserve(registrations_.size());
            owners.reserve(registrations_.size());
            for (const auto& [resource_id, registration] : registrations_) {
                pollfd descriptor{};
                descriptor.fd = registration.fd;
                descriptor.events = 0;
                if (registration.mask & 1) descriptor.events |= POLLIN;
                if (registration.mask & 2) descriptor.events |= POLLOUT;
                descriptors.push_back(descriptor);
                owners.push_back(resource_id);
            }
#ifdef _WIN32
            const auto ready = descriptors.empty() ? 0
                : POLL_FUNC(descriptors.data(), static_cast<ULONG>(descriptors.size()), 0);
#else
            const auto ready = descriptors.empty() ? 0
                : POLL_FUNC(descriptors.data(), static_cast<nfds_t>(descriptors.size()), 0);
#endif
            auto* events = lm_list_new_with_capacity(
                static_cast<uint64_t>(std::max(ready, 0)));
            if (!events) return VAL_NIL;
            for (size_t i = 0; i < descriptors.size(); ++i) {
                const auto returned = descriptors[i].revents;
                if (!returned) continue;
                int flags = 0;
                if (returned & POLLIN) flags |= 1;
                if (returned & POLLOUT) flags |= 2;
                if (returned & (POLLERR | POLLNVAL)) flags |= 4;
                if (returned & POLLHUP) flags |= 8;
                auto* item = lm_tuple_new(2);
                if (!item) return VAL_NIL;
                lm_tuple_set(item, 0, make_i64(owners[i]));
                lm_tuple_set(item, 1, make_i64(flags));
                lm_list_append(events, BOX_PTR(item));
            }
            return BOX_PTR(events);
        }
        return op == ResourceOperation::CLOSE ? VAL_TRUE : VAL_NIL;
    }
};

class StripArenaResource : public Resource {
    static std::atomic<uint64_t> next_arena_id_;
    const uint64_t arena_id_;
    // Strip tokens are acquired and released on different threads (worker
    // tasks vs. the draining thread), so the active set needs its own lock.
    std::mutex tokens_mutex_;
    std::unordered_set<uint64_t> active_tokens_;

    void release_all() {
        auto& state = LM::Memory::structured_concurrency_state();
        std::vector<uint64_t> tokens;
        {
            std::lock_guard<std::mutex> lock(tokens_mutex_);
            tokens.assign(active_tokens_.begin(), active_tokens_.end());
            active_tokens_.clear();
        }
        for (const auto token : tokens) {
            // Tokens already reclaimed by region/lease teardown are skipped.
            try {
                state.release(arena_id_, token);
            } catch (...) {
            }
        }
    }

public:
    StripArenaResource()
        : arena_id_(next_arena_id_.fetch_add(1, std::memory_order_relaxed)) {}

    ~StripArenaResource() override { release_all(); }

    ResourceType getType() const override { return ResourceType::STRIP_ARENA; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        auto& state = LM::Memory::structured_concurrency_state();
        if (op == ResourceOperation::CLOSE) {
            release_all();
            return VAL_TRUE;
        }
        if (op == ResourceOperation::STRIP_ACQUIRE) {
            if (args.empty()) return VAL_NIL;
            const auto length = register_value_to_i64(args[0]);
            const auto deadline = args.size() > 1 ? register_value_to_i64(args[1]) : 0;
            if (length <= 0 || deadline < 0) return VAL_NIL;
            uint64_t token;
            try {
                token = state.acquire(arena_id_, static_cast<uint64_t>(length),
                    static_cast<uint64_t>(deadline), 0);
            } catch (...) {
                return VAL_NIL;
            }
            {
                std::lock_guard<std::mutex> lock(tokens_mutex_);
                active_tokens_.insert(token);
            }
            return make_i64(static_cast<int64_t>(token));
        }
        if (args.empty()) return VAL_NIL;
        const auto token = static_cast<uint64_t>(register_value_to_i64(args[0]));
        if (op == ResourceOperation::STRIP_DESCRIBE) {
            LM::Memory::StructuredConcurrencyState::StripDescriptor descriptor;
            try {
                descriptor = state.describe(arena_id_, token);
            } catch (...) {
                return VAL_NIL;
            }
            auto* result = lm_list_new_with_capacity(4);
            if (!result) return VAL_NIL;
            lm_list_append(result, make_i64(static_cast<int64_t>(descriptor.slab_id)));
            lm_list_append(result, make_i64(static_cast<int64_t>(descriptor.offset)));
            lm_list_append(result, make_i64(static_cast<int64_t>(descriptor.length)));
            lm_list_append(result, make_i64(static_cast<int64_t>(descriptor.generation)));
            return BOX_PTR(result);
        }
        if (op == ResourceOperation::STRIP_RELEASE) {
            // Region/lease teardown may already have reclaimed the token;
            // releasing is idempotent from the caller's perspective.
            try {
                state.release(arena_id_, token);
            } catch (...) {
            }
            {
                std::lock_guard<std::mutex> lock(tokens_mutex_);
                active_tokens_.erase(token);
            }
            return VAL_TRUE;
        }
        if (op == ResourceOperation::STRIP_READ) {
            if (args.size() < 3) return VAL_NIL;
            const auto offset = register_value_to_i64(args[1]);
            const auto length = register_value_to_i64(args[2]);
            if (offset < 0 || length < 0) return VAL_NIL;
            std::byte* bytes;
            try {
                bytes = state.resolve(arena_id_, token,
                    static_cast<uint64_t>(offset), static_cast<uint64_t>(length));
            } catch (...) {
                return VAL_NIL;
            }
            return make_string_bytes(reinterpret_cast<const char*>(bytes),
                static_cast<size_t>(length));
        }
        if (op == ResourceOperation::STRIP_WRITE) {
            if (args.size() < 3) return VAL_FALSE;
            const auto offset = register_value_to_i64(args[1]);
            auto* source = lm_value_to_string(args[2]);
            if (offset < 0 || !source) return VAL_FALSE;
            std::byte* destination;
            try {
                destination = state.resolve(arena_id_, token,
                    static_cast<uint64_t>(offset), source->len);
            } catch (...) {
                return VAL_FALSE;
            }
            if (source->len) std::memcpy(destination, source->data,
                static_cast<size_t>(source->len));
            return VAL_TRUE;
        }
        return VAL_NIL;
    }
};

std::atomic<uint64_t> StripArenaResource::next_arena_id_{1};

class DnsResolverResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::DNS_RESOLVER; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        if (op == ResourceOperation::RESOLVE) {
            const char* host = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
            if (!host || !*host) return VAL_NIL;
            struct addrinfo hints, *res;
            std::memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            if (::getaddrinfo(host, nullptr, &hints, &res) != 0) return VAL_NIL;
            char ip[INET_ADDRSTRLEN];
            ::inet_ntop(AF_INET, &((struct sockaddr_in*)res->ai_addr)->sin_addr, ip, sizeof(ip));
            ::freeaddrinfo(res);
            return make_string_value(ip);
        }
        return (op == ResourceOperation::CLOSE) ? VAL_TRUE : VAL_NIL;
    }
};

/**
 * WebSocketResource
 * Provides RFC 6455 WebSocket client & server-accepted connection capabilities.
 */
static std::string ws_base64_encode(const uint8_t* data, size_t len) {
    static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string res;
    for (size_t i = 0; i < len; i += 3) {
        unsigned int n = (unsigned int)data[i] << 16;
        if (i + 1 < len) n |= (unsigned int)data[i + 1] << 8;
        if (i + 2 < len) n |= (unsigned int)data[i + 2];
        res += b64[(n >> 18) & 63];
        res += b64[(n >> 12) & 63];
        res += (i + 1 < len) ? b64[(n >> 6) & 63] : '=';
        res += (i + 2 < len) ? b64[n & 63] : '=';
    }
    return res;
}

static std::string ws_sha1_base64(const std::string& input) {
    auto rol = [](uint32_t v, int b) -> uint32_t { return (v << b) | (v >> (32 - b)); };
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = (uint64_t)msg.size() * 8;
    msg.push_back(0x80);
    while ((msg.size() % 64) != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back((uint8_t)((bit_len >> (i * 8)) & 0xFF));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = ((uint32_t)msg[off + i * 4] << 24) | ((uint32_t)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)msg[off + i * 4 + 2] << 8) | (uint32_t)msg[off + i * 4 + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    uint8_t digest[20];
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        digest[i * 4]     = (uint8_t)((hs[i] >> 24) & 0xFF);
        digest[i * 4 + 1] = (uint8_t)((hs[i] >> 16) & 0xFF);
        digest[i * 4 + 2] = (uint8_t)((hs[i] >> 8) & 0xFF);
        digest[i * 4 + 3] = (uint8_t)(hs[i] & 0xFF);
    }
    return ws_base64_encode(digest, 20);
}

static bool ws_socket_would_block() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

static void ws_set_nonblocking(NativeSocket fd) {
#ifdef _WIN32
    u_long enabled = 1;
    ::ioctlsocket(fd, FIONBIO, &enabled);
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

// Bounded send used by the handshake path and frame writer. Returns false
// when the peer stops draining within timeout_ms.
static bool ws_send_all(NativeSocket fd, const std::string& data, int timeout_ms) {
    size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (offset < data.size()) {
        const ssize_t sent = ::send(fd, data.data() + offset,
            static_cast<int>(data.size() - offset), MSG_NOSIGNAL);
        if (sent > 0) {
            offset += static_cast<size_t>(sent);
            continue;
        }
        if (sent == 0 || !ws_socket_would_block()) return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) return false;
        struct pollfd p;
        p.fd = fd;
        p.events = POLLOUT;
        p.revents = 0;
        POLL_FUNC(&p, 1, static_cast<int>(std::min<int64_t>(remaining, 100)));
    }
    return true;
}

class WebSocketResource : public Resource {
public:
    WebSocketResource() : state_(WS_CLOSED), fd_(INVALID_NATIVE_SOCKET), is_client_(true) {}
    ~WebSocketResource() override {
        if (native_socket_valid(fd_)) {
            if (state_ == WS_CONNECTED) send_close();
            SOCKET_CLOSE(fd_);
            fd_ = INVALID_NATIVE_SOCKET;
        }
    }

    ResourceType getType() const override { return ResourceType::WEBSOCKET; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::CONNECT: {
                const char* url_cstr = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!url_cstr) return VAL_FALSE;
                std::string url(url_cstr), host, path = "/";
                int port = 80;
                bool ssl = false;
                if (url.substr(0, 6) == "wss://") { ssl = true; port = 443; }
                else if (url.substr(0, 5) != "ws://") return VAL_FALSE;
                if (ssl) {
                    // Do not silently downgrade wss:// to plaintext TCP.
                    return VAL_FALSE;
                }
                size_t start = 5;
                size_t slash = url.find('/', start);
                std::string hp = (slash == std::string::npos) ? url.substr(start) : url.substr(start, slash - start);
                if (slash != std::string::npos) path = url.substr(slash);
                size_t colon = hp.find(':');
                if (colon != std::string::npos) {
                    host = hp.substr(0, colon);
                    port = std::stoi(hp.substr(colon + 1));
                } else {
                    host = hp;
                }

                fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
                if (!native_socket_valid(fd_)) return VAL_FALSE;

                struct sockaddr_in addr;
                std::memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons((uint16_t)port);
                if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) <= 0) {
                    struct addrinfo hints, *res;
                    std::memset(&hints, 0, sizeof(hints));
                    hints.ai_family = AF_INET;
                    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) {
                        SOCKET_CLOSE(fd_); fd_ = INVALID_NATIVE_SOCKET; return VAL_FALSE;
                    }
                    addr.sin_addr = ((struct sockaddr_in*)res->ai_addr)->sin_addr;
                    ::freeaddrinfo(res);
                }

                if (::connect(fd_, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
                    SOCKET_CLOSE(fd_); fd_ = INVALID_NATIVE_SOCKET; return VAL_FALSE;
                }

                std::string key = gen_key();
                std::string req = "GET " + path + " HTTP/1.1\r\n"
                                  "Host: " + host + "\r\n"
                                  "Upgrade: websocket\r\n"
                                  "Connection: Upgrade\r\n"
                                  "Sec-WebSocket-Key: " + key + "\r\n"
                                  "Sec-WebSocket-Version: 13\r\n\r\n";
                if (!ws_send_all(fd_, req, 5000)) {
                    SOCKET_CLOSE(fd_); fd_ = INVALID_NATIVE_SOCKET; return VAL_FALSE;
                }

                std::string resp_str;
                char resp[1024];
                while (resp_str.find("\r\n\r\n") == std::string::npos && resp_str.size() < 8192) {
                    ssize_t rd = ::recv(fd_, resp, sizeof(resp), 0);
                    if (rd <= 0) break;
                    resp_str.append(resp, (size_t)rd);
                }
                if (resp_str.find(" 101 ") == std::string::npos) {
                    SOCKET_CLOSE(fd_); fd_ = INVALID_NATIVE_SOCKET; return VAL_FALSE;
                }
                is_client_ = true;
                state_ = WS_CONNECTED;
                rxbuf_.clear();
                rx_off_ = 0;
                // Frame I/O runs non-blocking with an internal reassembly
                // buffer so a partially arrived frame reports WouldBlock
                // instead of stalling the calling worker.
                ws_set_nonblocking(fd_);
                return VAL_TRUE;
            }
            case ResourceOperation::ACCEPT: {
                int64_t client_fd = args.size() > 0 ? register_value_to_i64(args[0]) : -1;
                if (client_fd < 0) return VAL_FALSE;
                const NativeSocket peer = static_cast<NativeSocket>(client_fd);
                ws_set_nonblocking(peer);
                std::string req_str;
                char buf[1024];
                // The accepted socket is non-blocking; bound the upgrade
                // handshake so a stalled client cannot park a worker.
                const auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::seconds(10);
                while (req_str.find("\r\n\r\n") == std::string::npos && req_str.size() < 16384) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) break;
                    const auto remaining_ms = std::chrono::duration_cast<
                        std::chrono::milliseconds>(deadline - now).count();
                    struct pollfd p;
                    p.fd = peer;
                    p.events = POLLIN;
                    p.revents = 0;
                    const int pr = POLL_FUNC(&p, 1,
                        static_cast<int>(std::min<int64_t>(remaining_ms, 1000)));
                    if (pr < 0) break;
                    if (pr == 0) continue;
                    const ssize_t rd = ::recv(peer, buf, sizeof(buf), 0);
                    if (rd == 0) break;
                    if (rd < 0) {
                        if (ws_socket_would_block()) continue;
                        break;
                    }
                    req_str.append(buf, static_cast<size_t>(rd));
                }
                if (req_str.find("\r\n\r\n") == std::string::npos) {
                    SOCKET_CLOSE(peer);
                    return VAL_FALSE;
                }
                std::string lower = req_str;
                for (char& ch : lower) ch = (char)std::tolower((unsigned char)ch);
                size_t kpos = lower.find("sec-websocket-key:");
                if (kpos == std::string::npos) {
                    SOCKET_CLOSE(peer);
                    return VAL_FALSE;
                }
                size_t vstart = kpos + 18;
                while (vstart < req_str.size() && (req_str[vstart] == ' ' || req_str[vstart] == '\t')) ++vstart;
                size_t vend = req_str.find("\r\n", vstart);
                if (vend == std::string::npos) vend = req_str.size();
                std::string key = req_str.substr(vstart, vend - vstart);
                while (!key.empty() && (key.back() == ' ' || key.back() == '\r')) key.pop_back();
                std::string accept = ws_sha1_base64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
                std::string resp_hdr = "HTTP/1.1 101 Switching Protocols\r\n"
                                       "Upgrade: websocket\r\n"
                                       "Connection: Upgrade\r\n"
                                       "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
                if (!ws_send_all(peer, resp_hdr, 2000)) {
                    SOCKET_CLOSE(peer);
                    return VAL_FALSE;
                }
                if (native_socket_valid(fd_)) SOCKET_CLOSE(fd_);
                fd_ = peer;
                is_client_ = false;
                state_ = WS_CONNECTED;
                rxbuf_.clear();
                rx_off_ = 0;
                return VAL_TRUE;
            }
            case ResourceOperation::WRITE:
            case ResourceOperation::SEND: {
                const char* data = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                uint8_t opcode = args.size() > 1 ? (uint8_t)register_value_to_i64(args[1]) : 0x81;
                return (state_ == WS_CONNECTED && data && send_frame(data, opcode)) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::READ:
            case ResourceOperation::RECEIVE: {
                return (state_ == WS_CONNECTED) ? recv_frame() : VAL_NIL;
            }
            case ResourceOperation::CLOSE: {
                if (native_socket_valid(fd_)) {
                    if (state_ == WS_CONNECTED) send_close();
                    SOCKET_CLOSE(fd_);
                    fd_ = INVALID_NATIVE_SOCKET;
                    state_ = WS_CLOSED;
                }
                return VAL_TRUE;
            }
            case ResourceOperation::POLL: {
                if (!native_socket_valid(fd_)) return VAL_FALSE;
                // Bytes already reassembled into the frame buffer count as
                // readable even when the socket itself has no pending data.
                if (rx_off_ < rxbuf_.size()) return VAL_TRUE;
                struct pollfd p;
                p.fd = fd_;
                p.events = POLLIN;
                return (POLL_FUNC(&p, 1, 0) > 0) ? VAL_TRUE : VAL_FALSE;
            }
            default:
                return VAL_NIL;
        }
    }

private:
    enum WsState { WS_CLOSED, WS_CONNECTED } state_;
    NativeSocket fd_ = INVALID_NATIVE_SOCKET;
    bool is_client_;
    // Reassembly buffer for the non-blocking frame reader. rx_off_ is the
    // parse cursor; bytes before it have been consumed.
    std::string rxbuf_;
    size_t rx_off_ = 0;

    std::string gen_key() {
        char buf[16];
        fill_random_internal(buf, 16);
        return ws_base64_encode((const uint8_t*)buf, 16);
    }

    bool send_frame(const std::string& d, uint8_t opcode = 0x81, int timeout_ms = 2000) {
        std::vector<uint8_t> frame = { opcode };
        size_t len = d.size();
        uint8_t mask_bit = is_client_ ? 0x80 : 0x00;
        if (len < 126) {
            frame.push_back((uint8_t)len | mask_bit);
        } else if (len < 65536) {
            frame.push_back(126 | mask_bit);
            frame.push_back((uint8_t)(len >> 8));
            frame.push_back((uint8_t)(len & 255));
        } else {
            frame.push_back(127 | mask_bit);
            for (int i = 56; i >= 0; i -= 8) frame.push_back((uint8_t)((len >> i) & 255));
        }
        if (is_client_) {
            uint8_t mask[4];
            fill_random_internal((char*)mask, 4);
            frame.insert(frame.end(), mask, mask + 4);
            for (size_t i = 0; i < len; ++i) {
                frame.push_back((uint8_t)d[i] ^ mask[i % 4]);
            }
        } else {
            frame.insert(frame.end(), d.begin(), d.end());
        }
        return ws_send_all(fd_,
            std::string(reinterpret_cast<const char*>(frame.data()), frame.size()),
            timeout_ms);
    }

    void send_close() {
        send_frame("", 0x88, 500);
    }

    // Total on-wire size of the frame at rx_off_, or 0 when the buffer does
    // not yet hold a complete frame. SIZE_MAX marks a protocol violation.
    size_t buffered_frame_size() const {
        const size_t avail = rxbuf_.size() - rx_off_;
        if (avail < 2) return 0;
        const uint8_t* b = reinterpret_cast<const uint8_t*>(rxbuf_.data()) + rx_off_;
        uint64_t len = b[1] & 0x7F;
        size_t header = 2;
        if (len == 126) {
            if (avail < 4) return 0;
            len = ((uint64_t)b[2] << 8) | b[3];
            header = 4;
        } else if (len == 127) {
            if (avail < 10) return 0;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | b[2 + i];
            header = 10;
        }
        // Bounds check: 10 MB maximum payload to prevent OOM
        if (len > 10 * 1024 * 1024) return SIZE_MAX;
        const size_t mask_len = (b[1] & 0x80) ? 4 : 0;
        const size_t total = header + mask_len + static_cast<size_t>(len);
        return avail >= total ? total : 0;
    }

    RegisterValue recv_frame() {
        if (state_ != WS_CONNECTED || !native_socket_valid(fd_)) return VAL_NIL;
        for (;;) {
            if (rx_off_ > 65536 && rx_off_ * 2 > rxbuf_.size()) {
                rxbuf_.erase(0, rx_off_);
                rx_off_ = 0;
            }
            const size_t frame_size = buffered_frame_size();
            if (frame_size == SIZE_MAX) {
                state_ = WS_CLOSED;
                return VAL_NIL;
            }
            if (frame_size == 0) {
                char buf[65536];
                const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
                if (n == 0) {
                    state_ = WS_CLOSED;
                    return VAL_NIL;
                }
                if (n < 0) {
                    if (ws_socket_would_block()) return VAL_FALSE;
                    state_ = WS_CLOSED;
                    return VAL_NIL;
                }
                rxbuf_.append(buf, static_cast<size_t>(n));
                continue;
            }

            const size_t base = rx_off_;
            const uint8_t* b = reinterpret_cast<const uint8_t*>(rxbuf_.data()) + base;
            const uint8_t opcode = b[0] & 0x0F;
            const bool masked = (b[1] & 0x80) != 0;
            uint64_t len = b[1] & 0x7F;
            size_t header = 2;
            if (len == 126) {
                len = ((uint64_t)b[2] << 8) | b[3];
                header = 4;
            } else if (len == 127) {
                len = 0;
                for (int i = 0; i < 8; i++) len = (len << 8) | b[2 + i];
                header = 10;
            }
            const size_t mask_len = masked ? 4 : 0;
            const size_t payload_off = base + header + mask_len;
            std::string payload(rxbuf_.data() + payload_off,
                                static_cast<size_t>(len));
            if (masked) {
                const uint8_t* mask = reinterpret_cast<const uint8_t*>(
                    rxbuf_.data()) + base + header;
                for (size_t i = 0; i < payload.size(); i++)
                    payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
            }
            rx_off_ += frame_size;

            if (opcode == 0x8) { // CLOSE
                state_ = WS_CLOSED;
                send_close();
                return VAL_NIL;
            }
            if (opcode == 0x9) { // PING -> PONG
                send_frame(payload, 0x8A);
                continue;
            }
            if (opcode == 0xA) { // PONG: consume and keep scanning
                continue;
            }

            payload.push_back(0); // Ensure null termination for make_string_value
            return make_string_value(payload.data());
        }
    }
};

class HashEngineResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::HASH_ENGINE; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::OPEN: {
                const char* a = args.size() > 0 ? register_value_to_cstr(args[0]) : "sha256";
                if (!a) return VAL_FALSE;
                return engine_.open(a) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::WRITE: {
                const char* d = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!d) return VAL_FALSE;
                engine_.write(d,std::strlen(d));
                return VAL_TRUE;
            }
            case ResourceOperation::READ: {
                return make_string_value(engine_.read().c_str());
            }
            case ResourceOperation::HMAC: {
                const char* algo = args.size() > 0 ? register_value_to_cstr(args[0]) : "sha256";
                const char* key = args.size() > 1 ? register_value_to_cstr(args[1]) : nullptr;
                const char* data = args.size() > 2 ? register_value_to_cstr(args[2]) : nullptr;
                if (!key || !data) return VAL_NIL;
                std::string res = compute_hmac(algo, key, data);
                return make_string_value(res.c_str());
            }
            case ResourceOperation::CLOSE: return VAL_TRUE;
            default: return VAL_NIL;
        }
    }
private:
    HashEngine engine_;
};

class ChannelResource : public Resource {
public:
    explicit ChannelResource(size_t c = 1024) : ch_(c) {}
    ResourceType getType() const override { return ResourceType::CHANNEL; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void* ctx) override {
        Fiber* f = static_cast<Fiber*>(ctx != nullptr ? ctx : ResourceManager::getInstance().getCurrentFiber());
        if (op == ResourceOperation::SEND || op == ResourceOperation::PUSH) {
            ch_.send(args.empty() ? VAL_NIL : args[0], f);
            return VAL_TRUE;
        }
        if (op == ResourceOperation::RECEIVE || op == ResourceOperation::POP) return ch_.recv(f);
        if (op == ResourceOperation::POLL) {
            RegisterValue v = VAL_NIL;
            return ch_.poll(v) ? v : VAL_NIL;
        }
        if (op == ResourceOperation::CLOSE) {
            ch_.close();
            return VAL_TRUE;
        }
        return VAL_NIL;
    }
private:
    LM::Backend::Channel ch_;
};

class MemoryResource : public Resource {
public:
    explicit MemoryResource(size_t s) {
        if (s > 0) {
            ptr_ = std::malloc(s);
            sz_ = ptr_ ? s : 0;
        }
    }
    ~MemoryResource() override { if (ptr_) std::free(ptr_); }
    ResourceType getType() const override { return ResourceType::MEMORY; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::OPEN: {
                size_t n = (size_t)register_value_to_i64(args.empty() ? make_i64(sz_) : args[0]);
                if (ptr_) std::free(ptr_);
                ptr_ = n ? std::malloc(n) : nullptr;
                sz_ = ptr_ ? n : 0;
                return (n == 0 || ptr_) ? VAL_TRUE : VAL_FALSE;
            }
            case ResourceOperation::WRITE: {
                const char* d = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!d || !ptr_) return VAL_FALSE;
                size_t l = std::min(std::strlen(d), sz_);
                std::memcpy(ptr_, d, l);
                return VAL_TRUE;
            }
            case ResourceOperation::READ: {
                if (!ptr_ || sz_ == 0) return VAL_NIL;
                std::vector<char> b(sz_);
                std::memcpy(b.data(), ptr_, sz_);
                b.push_back('\0');
                return make_string_value(b.data());
            }
            case ResourceOperation::CLOSE: {
                if (ptr_) { std::free(ptr_); ptr_ = nullptr; sz_ = 0; }
                return VAL_TRUE;
            }
            case ResourceOperation::SIZE: {
                // Memory measurement: report the number of allocated bytes held by this buffer.
                return make_i64(static_cast<int64_t>(sz_));
            }
            default:
                return VAL_NIL;
        }
    }
private:
    void* ptr_ = nullptr;
    size_t sz_ = 0;
};

class EntropyResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::ENTROPY; }
    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        if (op == ResourceOperation::READ) {
            size_t w = (size_t)register_value_to_i64(args.empty() ? make_i64(32) : args[0]);
            if (w == 0) w = 32;
            if (w > 65536) w = 65536;
            std::vector<char> b(w);
            fill_random_internal(b.data(), w);
            std::string s(b.begin(), b.end());
            return make_string_value(s.c_str());
        }
        return (op == ResourceOperation::POLL) ? VAL_TRUE : VAL_NIL;
    }
};

namespace os = LM::Runtime::OS;

// Turn a native string vector into an owned [str] list value.
static RegisterValue make_string_list(const std::vector<std::string>& items) {
    LmList* list = lm_list_new();
    if (!list) return VAL_NIL;
    for (const auto& item : items) lm_list_append(list, make_string_value(item.c_str()));
    return BOX_PTR(list);
}

// Read every argument as a string. resource_call flattens a [any] argument
// list into individual values, so an argv arrives as one string per element.
static std::vector<std::string> read_argument_strings(const std::vector<RegisterValue>& args) {
    std::vector<std::string> items;
    for (const auto& value : args) {
        const char* text = register_value_to_cstr(value);
        if (text) items.emplace_back(text);
    }
    return items;
}

// Ambient machine and environment services. Backs std.os and std.env.
class OsResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::OS; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        auto text = [](const std::string& value) { return make_string_value(value.c_str()); };
        auto truth = [](bool yes) { return yes ? VAL_TRUE : VAL_FALSE; };
        switch (op) {
            case ResourceOperation::ENV_GET: {
                const char* key = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!key) return VAL_NIL;
                std::string value;
                // nil means the variable is unset, so std.env.get can return str?.
                if (!os::env_lookup(key, value)) return VAL_NIL;
                return text(value);
            }
            case ResourceOperation::ENV_SET: {
                const char* key = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                const char* value = args.size() > 1 ? register_value_to_cstr(args[1]) : nullptr;
                if (!key || !value) return VAL_FALSE;
                return truth(os::env_set(key, value));
            }
            case ResourceOperation::ENV_UNSET: {
                const char* key = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!key) return VAL_FALSE;
                return truth(os::env_unset(key));
            }
            case ResourceOperation::ENV_LIST:
                return make_string_list(os::env_list());
            case ResourceOperation::CWD: {
                auto path = os::cwd();
                if (path.empty()) return VAL_NIL;
                return text(path);
            }
            case ResourceOperation::CHDIR: {
                const char* path = args.size() > 0 ? register_value_to_cstr(args[0]) : nullptr;
                if (!path) return VAL_FALSE;
                return truth(os::chdir_to(path));
            }
            case ResourceOperation::HOME_DIR:
                return text(os::home_dir());
            case ResourceOperation::TEMP_DIR:
                return text(os::temp_dir());
            case ResourceOperation::EXE_PATH:
                return text(os::exe_path());
            case ResourceOperation::OS_NAME:
                return text(os::os_name());
            case ResourceOperation::ARCH:
                return text(os::arch());
            case ResourceOperation::HOSTNAME:
                return text(os::hostname());
            case ResourceOperation::NUM_CPU:
                return make_i64(os::num_cpu());
            case ResourceOperation::TIME_NOW:
                return make_i64(time(nullptr));
            case ResourceOperation::TIME_MONOTONIC: {
#ifdef _WIN32
                return make_i64(GetTickCount64());
#else
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                return make_i64(static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec / 1000000));
#endif
            }
            case ResourceOperation::TIME_SLEEP: {
                int64_t ms = args.size() > 0 ? register_value_to_i64(args[0]) : 0;
                if (ms > 0) {
#ifdef _WIN32
                    Sleep(static_cast<DWORD>(ms));
#else
                    usleep(static_cast<useconds_t>(ms * 1000));
#endif
                }
                return VAL_NIL;
            }
            default:
                return VAL_NIL;
        }
    }
};

// This process's identity, memory and lifecycle, plus child processes.
// Backs std.process.
class ProcessResource : public Resource {
public:
    ResourceType getType() const override { return ResourceType::PROCESS; }

    RegisterValue call(ResourceOperation op, const std::vector<RegisterValue>& args, void*) override {
        switch (op) {
            case ResourceOperation::PROC_ARGS:
                return make_string_list(os::program_arguments());
            case ResourceOperation::PROC_COMMAND:
                return make_string_value(os::command_name().c_str());
            case ResourceOperation::PROC_ID:
                return make_i64(os::pid());
            case ResourceOperation::PROC_RSS:
                // Kilobytes of current resident set, or -1 when the platform
                // cannot report it. Never an estimate.
                return make_i64(os::rss_kb());
            case ResourceOperation::PROC_PEAK_RSS:
                return make_i64(os::peak_rss_kb());
            case ResourceOperation::PROC_EXIT: {
                int64_t code = args.size() > 0 ? register_value_to_i64(args[0]) : 0;
                os::terminate(static_cast<int>(code));  // does not return
                return VAL_NIL;
            }
            case ResourceOperation::SPAWN: {
                // The argv arrives flattened: element 0 is the program, the rest
                // its arguments. The child runs directly (no shell) and this call
                // blocks until it exits, returning the child's exit code.
                auto argv = read_argument_strings(args);
                if (argv.empty()) return make_i64(-1);
                return make_i64(os::spawn_wait(argv));
            }
            default:
                return VAL_NIL;
        }
    }
};

// ===================== ResourceManager Core =====================
ResourceManager& ResourceManager::getInstance() {
    static ResourceManager instance;
    return instance;
}

ResourceManager::ResourceManager() {
    // Pre-allocate standard resources with fixed IDs
    resources_[0] = std::make_unique<StdoutResource>();
    resources_[1] = std::make_unique<StderrResource>();
    next_id_ = 2;  // Start user resources from ID 2
}

ResourceManager::~ResourceManager() {
    shutdown();
}

int64_t ResourceManager::create(ResourceType type, const std::vector<RegisterValue>& args) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unique_ptr<Resource> res;
    switch (type) {
        case ResourceType::FILE:          res = std::make_unique<FileResource>(); break;
        case ResourceType::STDOUT:        res = std::make_unique<StdoutResource>(); break;
        case ResourceType::STDERR:        res = std::make_unique<StderrResource>(); break;
        case ResourceType::SOCKET: {
            const int64_t fd = !args.empty() ? register_value_to_i64(args[0]) : -1;
            res = (fd >= 0) ? std::make_unique<SocketResource>(fd) : std::make_unique<SocketResource>();
            break;
        }
        case ResourceType::CHANNEL:       res = std::make_unique<ChannelResource>(!args.empty() ? register_value_to_i64(args[0]) : 1024); break;
        case ResourceType::MEMORY:        res = std::make_unique<MemoryResource>(!args.empty() ? register_value_to_i64(args[0]) : 0); break;
        case ResourceType::ENTROPY:       res = std::make_unique<EntropyResource>(); break;
        case ResourceType::DNS_RESOLVER:  res = std::make_unique<DnsResolverResource>(); break;
        case ResourceType::UDP_SOCKET:    res = std::make_unique<UdpSocketResource>(); break;
        case ResourceType::REACTOR:      res = std::make_unique<ReactorResource>(); break;
        case ResourceType::STRIP_ARENA:  res = std::make_unique<StripArenaResource>(); break;
        case ResourceType::WEBSOCKET:     res = std::make_unique<WebSocketResource>(); break;
        case ResourceType::HASH_ENGINE:   res = std::make_unique<HashEngineResource>(); break;
        case ResourceType::GRAPHICS:      res = std::make_unique<SoftwareGraphicsResource>(); break;
        case ResourceType::OS:            res = std::make_unique<OsResource>(); break;
        case ResourceType::PROCESS:       res = std::make_unique<ProcessResource>(); break;
        default: return -1;
    }
    int64_t id = next_id_++;
    resources_[id] = std::move(res);
    return id;
}

RegisterValue ResourceManager::call(int64_t id, ResourceOperation op, const std::vector<RegisterValue>& args, void* ctx) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = resources_.find(id);
    return (it == resources_.end()) ? VAL_NIL : it->second->call(op, args, ctx != nullptr ? ctx : current_fiber_);
}

void ResourceManager::destroy(int64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    resources_.erase(id);
}

void ResourceManager::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    resources_.clear();
}

} // namespace VM
} // namespace Backend
} // namespace LM

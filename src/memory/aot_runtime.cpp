// Private standalone-AOT ownership helpers. No public object/header fields.
#include "memory.hh"
#include "structured_concurrency.hh"
#include "region_instances.hh"
#include "reference_flags.hh"
#include "aot_value_kind.hh"
#include "numeric_conversion.hh"
#include "numeric_semantics.hh"
#include "atomic_field.hh"
#include "../runtime/hash_engine.hh"
#include "../runtime/os_info.hh"
#include "aot_ffi_values.hh"
#if !defined(__wasi__)
#include "aot_graphics_access.hh"
#if defined(__GNUC__) && !defined(__wasi__)
// Make only this TU's reference to the graphics factory weak: console-only
// builds then leave it NULL rather than extracting aot_graphics.o from the
// runtime archive. See aot_graphics_access.hh for the extraction contract.
#pragma weak aot_gfx_create
#endif
#endif
#include <optional>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#if !defined(_WIN32)
#include <signal.h>
#include <setjmp.h>
#endif
#if !defined(_WIN32)
#include <dirent.h>
#endif
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif
#include <string>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <vector>
#include <set>
#include <mutex>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <condition_variable>
#include <functional>
#include <cmath>
#include <chrono>
#include <limits>
#if defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#endif

#if defined(_WIN32)
using AotPollFd = WSAPOLLFD;
static int aot_poll(AotPollFd* fds, size_t n, int timeout) {
    return ::WSAPoll(fds, static_cast<ULONG>(n), timeout);
}
#else
using AotPollFd = pollfd;
static int aot_poll(AotPollFd* fds, size_t n, int timeout) {
    return ::poll(fds, static_cast<nfds_t>(n), timeout);
}
#endif

namespace {
using Word = uint64_t;
constexpr Word object_kind = static_cast<Word>(LM::Memory::AOTValueKind::Object);
constexpr Word boolean_kind = static_cast<Word>(LM::Memory::AOTValueKind::Boolean);

constexpr Word TAG_PTR = 0x0ULL;
constexpr Word TAG_INT = 0x1ULL;
constexpr Word TAG_IMMEDIATE = 0x2ULL;
constexpr Word TAG_MASK = 0x7ULL;

constexpr Word VAL_NIL = (0ULL << 3) | TAG_IMMEDIATE;
constexpr Word VAL_FALSE = (1ULL << 3) | TAG_IMMEDIATE;
constexpr Word VAL_TRUE = (2ULL << 3) | TAG_IMMEDIATE;

constexpr int64_t MAX_SMI = (int64_t)((1ULL << 60) - 1);
constexpr int64_t MIN_SMI = (-(int64_t)(1ULL << 60));

// Standalone-AOT stdout writer. The self-contained PE entry point (_start) calls
// main directly and never runs the C-runtime startup, so on Windows the UCRT
// `stdout` FILE* is left NULL and std::fwrite silently writes nothing. Writing
// through the OS console handle keeps print/output working without depending on
// CRT stdio initialization. POSIX keeps the normal buffered stream.
// GUI-subsystem dual console: the PE entry point never runs CRT startup,
// so a GUI app has no std handles. AttachConsole(ATTACH_PARENT_PROCESS) once
// and open CONOUT$/CONIN$ directly; when there is no parent console (Explorer
// launch) every call fails fast and output stays silently discarded.
#if defined(_WIN32)
namespace {
long g_console_attach_tried = 0;
HANDLE lymar_console_handle(DWORD which, DWORD access, const char* device) {
    HANDLE h = GetStdHandle(which);
    if (h && h != INVALID_HANDLE_VALUE) return h;
    if (!g_console_attach_tried) {
        g_console_attach_tried = 1;
        AttachConsole(ATTACH_PARENT_PROCESS);
    }
    return CreateFileA(device, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}
}
#endif

void lymar_stdout_write(const void* data, size_t len) {
    if (!data || len == 0) return;
#if defined(_WIN32)
    HANDLE handle = lymar_console_handle(STD_OUTPUT_HANDLE, GENERIC_WRITE, "CONOUT$");
    if (!handle || handle == INVALID_HANDLE_VALUE) return;
    const char* bytes = static_cast<const char*>(data);
    size_t offset = 0;
    while (offset < len) {
        DWORD chunk = static_cast<DWORD>(len - offset);
        DWORD written = 0;
        if (!WriteFile(handle, bytes + offset, chunk, &written, nullptr) || written == 0) break;
        offset += written;
    }
#else
    std::fwrite(data, 1, len, stdout);
    std::fflush(stdout);
#endif
}
#if !defined(__wasi__)
// GraphicsValue/GraphicsBase/NativeGraphicsAccess come from
// aot_graphics_access.hh. The SoftwareGraphicsResource instantiation and its
// sokol/truetype/d3d11 backends live in aot_graphics.cpp so console-only
// programs do not pull the graphics objects out of the runtime archive; only
// the value-access methods below (which need heap internals) stay here.
#endif
// Size-class free lists for the runtime's hot metadata nodes and hash buckets.
// These containers are short-lived (one per allocation or region) and would
// otherwise round-trip through malloc/free on every region enter/exit. Nodes are
// always accessed under the heap lock (or on the single owning thread), like
// the maps that use them.
struct RuntimePool {
    static constexpr size_t granularity = 16;
    static constexpr size_t max_class_bytes = 1024;
    static constexpr size_t class_count = max_class_bytes / granularity;
    static void*& head(size_t index) {
        static void* heads[class_count] = {};
        return heads[index];
    }
    static void* allocate(size_t bytes) {
        if (bytes == 0 || bytes > max_class_bytes)
            return ::operator new(bytes ? bytes : 1);
        size_t index = (bytes + granularity - 1) / granularity - 1;
        void*& slot = head(index);
        if (slot) {
            void* result = slot;
            slot = *reinterpret_cast<void**>(result);
            return result;
        }
        return ::operator new((index + 1) * granularity);
    }
    static void release(void* pointer, size_t bytes) {
        if (!pointer) return;
        if (bytes == 0 || bytes > max_class_bytes) {
            ::operator delete(pointer);
            return;
        }
        size_t index = (bytes + granularity - 1) / granularity - 1;
        void*& slot = head(index);
        *reinterpret_cast<void**>(pointer) = slot;
        slot = pointer;
    }
    // Free every cached free-list node back to the OS allocator.
    static void release_all() {
        for (size_t index = 0; index < class_count; ++index) {
            void* node = head(index);
            head(index) = nullptr;
            while (node) {
                void* next = *reinterpret_cast<void**>(node);
                ::operator delete(node);
                node = next;
            }
        }
    }
};

template<class T>
struct PoolAllocator {
    using value_type = T;
    PoolAllocator() noexcept = default;
    template<class U>
    PoolAllocator(const PoolAllocator<U>&) noexcept {}
    T* allocate(std::size_t count) {
        return static_cast<T*>(RuntimePool::allocate(count * sizeof(T)));
    }
    void deallocate(T* pointer, std::size_t count) noexcept {
        RuntimePool::release(pointer, count * sizeof(T));
    }
    template<class U>
    struct rebind { using other = PoolAllocator<U>; };
    template<class U>
    bool operator==(const PoolAllocator<U>&) const noexcept { return true; }
    template<class U>
    bool operator!=(const PoolAllocator<U>&) const noexcept { return false; }
};

struct Allocation {
    size_t size;
    Word owner;
    std::unordered_map<size_t, Word, std::hash<size_t>, std::equal_to<size_t>, PoolAllocator<std::pair<const size_t, Word>>> edges;
    void (*finalizer)(Word) = nullptr;
    bool finalized = false;
    bool float_box = false;
    bool raw_memory = false;
    bool pointer_memory = false;
    bool dictionary = false;
    // Metadata-only placeholder for a frame/field array that was not tracked
    // at creation time. Never hand it to the allocator on release.
    bool synthetic = false;
    bool slab_allocated = false;
    // Position of a bump-slab allocation in the thread-local bump sequence
    // (slab index, then offset inside the slab). Bump order is lexicographic
    // on this pair, which lets region rewinds reclaim a suffix of slab
    // allocations by rewinding bump_cur and dropping whole slabs.
    uint32_t slab_index = UINT32_MAX;
    uint32_t slab_offset = 0;
    // Index inside page_map[pointer >> 12] for allocations that start there.
    uint32_t page_pos = 0;
    // Creation order from the shared lifetime frontier; scratch-region
    // rewinds reclaim only allocations stamped after their mark.
    uint64_t seq = 0;
};
struct Region {
    Word parent;
    Word lexical;
    size_t depth;
    std::unordered_set<Word, std::hash<Word>, std::equal_to<Word>, PoolAllocator<Word>> members;
};
// Socket handle wrapper for AOT - use int for cross-platform compatibility
#if defined(_WIN32)
using SocketHandle = int;
#else
using SocketHandle = int;
#endif

struct Files {
    uint64_t next = 2;
    std::unordered_map<uint64_t, FILE*> handles;
    // Socket handles mapped by resource id
    std::unordered_map<uint64_t, SocketHandle> sockets;
    // Stateless service handles (ResourceType::OS, ResourceType::PROCESS) mapped
    // to their resource type. They own nothing, so only the kind is recorded.
    std::unordered_map<uint64_t, uint64_t> services;
    std::map<Word,LM::Runtime::HashEngine> hashes;
    std::map<Word, std::pair<void*, size_t>> mems;
    // Reactor registrations: reactor resource id -> (socket resource id -> (fd, interest mask)).
    std::map<Word, std::map<Word, std::pair<int, int>>> reactors;
#if !defined(__wasi__)
    std::map<Word,std::unique_ptr<GraphicsBase>> graphics;
#endif
    // Release OS-facing resources held by the file/service tables. Driven
    // explicitly from SharedHeap::shutdown() rather than a destructor because
    // the SharedHeap singleton is intentionally process-lifetime (leaked) so it
    // outlives every thread_local Heap whose exit-time teardown still needs it.
    void close() {
        for (auto [id, file] : handles) if (file) std::fclose(file);
        for (auto [id, buf] : mems) if (buf.first) std::free(buf.first);
        for (auto [id, sock] : sockets) {
            if (sock >= 0) {
#if defined(_WIN32)
                closesocket(sock);
#else
                ::close(sock);
#endif
            }
        }
    }
};
// Shared metadata is synchronized; invocation state and the active region are
// thread-local. Region identities remain unique across recursive workers.
struct ConcurrentRegions : LM::Memory::RegionInstances<Region> {
    ConcurrentRegions() : RegionInstances(Region{0,0,0,{}}) {}
    void erase(Word id) {
        auto position = std::lower_bound(entries.begin(), entries.end(), id,
            [](const auto& entry, Word value) { return entry.first < value; });
        if (position == entries.end() || position->first != id) throw std::runtime_error("Inactive region retirement");
        entries.erase(position);
    }
};
struct ReferenceOwner { std::thread::id thread; Word region; };
void heap_shutdown();
struct SchedulerConfiguration {
    Word cores, timeout, config;
    Word order_mode = 0, order_window = 1;
};
struct SharedHeap {
    SharedHeap() {
        // Main-thread teardown hook: runs while TLS storage is still valid,
        // before any thread_local destructor can tear down heap()'s backing.
        std::atexit([] { heap_shutdown(); });
        std::set_terminate([]() {
            try {
                auto eptr = std::current_exception();
                if (eptr) std::rethrow_exception(eptr);
            } catch (const std::exception& e) {
                std::string msg = std::string("[AOT FATAL UNCAUGHT EXCEPTION]: ") + e.what() + "\n";
                std::fprintf(stderr, "%s", msg.c_str());
                std::fflush(stderr);
                lymar_stdout_write(msg.c_str(), msg.size());
            } catch (...) {
                const char msg[] = "[AOT FATAL UNCAUGHT UNKNOWN EXCEPTION]\n";
                std::fprintf(stderr, "%s", msg);
                std::fflush(stderr);
                lymar_stdout_write(msg, sizeof(msg) - 1);
            }
            std::abort();
        });
    }
    std::recursive_mutex mutex;
    std::thread::id owner = std::this_thread::get_id();
    LM::Memory::DefaultAllocator allocator;
    LM::Memory::LifetimeRegistry lifetimes;
    Word next = 1;
    std::unordered_map<Word, Allocation, std::hash<Word>, std::equal_to<Word>, PoolAllocator<std::pair<const Word, Allocation>>> allocations;
    std::unordered_map<Word, std::vector<Word>> page_map;
    // Last page bucket used by lymar_aot_alloc/release. Entries are kept in
    // page_map for reuse, so this pointer stays valid until page_map.clear().
    Word page_cache_key = UINT64_MAX;
    std::vector<Word>* page_cache_entries = nullptr;
    std::unordered_set<Word> dirty_containers;
    std::unordered_map<Word, std::vector<Word>> cached_refs;
    std::unordered_map<Word, std::unordered_set<Word>> child_referencers;
    std::vector<Word> pending_classify;
    ConcurrentRegions regions;
    std::map<Word,ReferenceOwner> reference_owners;
    Files files;
    std::map<Word,SchedulerConfiguration> schedulers;
    std::unordered_set<Word> closed_channels;
    std::unordered_set<Word> ffi_escaped; // managed bases whose pointer escaped to FFI
    std::unordered_map<Word, Word> ffi_original_regions; // node base -> original region owner (for teardown restore)
    bool ffi_promoting = false;
    std::unordered_map<Word, Word> shared_constants;
    struct BumpSlab {
        char* base = nullptr;
        size_t size = 0;
        uint32_t live_count = 0;
    };
    std::vector<BumpSlab> bump_slabs;
    char* bump_cur = nullptr;
    char* bump_end = nullptr;
    std::condition_variable_any work_available;
    // Deterministic exit teardown, run once on the owner thread from ~Heap after
    // every region has unwound. Because the singleton is leaked (see
    // shared_heap()), no destructor fires at process exit, so file streams and
    // native graphics are released here instead.
    void shutdown() {
        files.close();
#if !defined(__wasi__)
        files.graphics.clear();
#endif
    }
};
// Deliberately leaked process-lifetime singleton. The per-thread Heap's
// exit-time destructor (~Heap) unwinds still-open regions and finalizes
// globals through these tables (allocations, regions, allocator). A
// function-local static would be destroyed during process exit BEFORE the
// thread_local ~Heap runs, leaving ~Heap reading a freed ConcurrentRegions --
// a use-after-free that surfaced as std::out_of_range("Inactive region
// identity") at exit for every AOT program. The OS reclaims this fixed-size
// control block at termination.
SharedHeap& shared_heap() { static SharedHeap* state = new SharedHeap();
    return *state; }
// The shared heap mutex is only needed once another thread can touch the
// runtime. Single-threaded AOT programs skip it entirely. Concurrency paths
// (scheduler workers and foreign-thread FFI callbacks) set the flag before
// entering the heap from another thread, and it stays set for the rest of
// the process.
//
// Safety of the unlocked -> locked transition:
// A callback trampoline can only be reached through foreign code obtained via
// lymar_aot_library_open / lymar_aot_foreign_call (or a prior callback), and
// every one of those entry points calls lymar_aot_mark_multithreaded() before
// any foreign code runs. Scheduler workers are spawned only after
// lymar_aot_scheduler_run() calls lymar_aot_mark_multithreaded(). Therefore a
// callback can never be invoked while the flag is still false, and no thread
// can be inside an unlocked RuntimeGuard at the moment the flag flips: unlocked
// guards only exist on the single main thread before the first FFI/scheduler
// entry, and that thread is not executing a callback. The defensive mark in
// callback() is therefore idempotent and cannot race with an in-flight
// unlocked helper. Making the flip "wait for in-flight guards" would risk
// deadlock if a callback thread blocked on the main thread, so we rely on this
// ordering invariant instead.
static std::atomic<bool> runtime_lock_required{false};
// ---------------------------------------------------------------------------
extern "C" void lymar_aot_mark_multithreaded() {
    runtime_lock_required.store(true, std::memory_order_release);
}
static inline bool runtime_needs_lock() {
    return runtime_lock_required.load(std::memory_order_acquire);
}
thread_local unsigned runtime_lock_depth = 0;
thread_local unsigned runtime_mutex_depth = 0;
struct Heap;
Heap& heap();
struct RuntimeGuard {
    bool held = false;
    RuntimeGuard() {
        if (runtime_needs_lock()) {
            shared_heap().mutex.lock();
            held = true;
            ++runtime_mutex_depth;
        }
        ++runtime_lock_depth;
    }
    ~RuntimeGuard() {
        --runtime_lock_depth;
        if (held) {
            --runtime_mutex_depth;
            shared_heap().mutex.unlock();
        }
    }
};
struct RuntimeSuspend {
    unsigned depth = runtime_lock_depth;
    unsigned released = 0;
    RuntimeSuspend() {
        while (runtime_mutex_depth > 0) {
            --runtime_mutex_depth;
            shared_heap().mutex.unlock();
            ++released;
        }
        runtime_lock_depth = 0;
    }
    ~RuntimeSuspend() {
        while (released > 0) {
            shared_heap().mutex.lock();
            ++runtime_mutex_depth;
            --released;
        }
        runtime_lock_depth = depth;
    }
};
void release_structured_region(uint64_t region) {
    RuntimeSuspend suspend;
    LM::Memory::structured_concurrency_state().release_region(region);
}
static inline uint64_t current_monotonic_ms() {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec / 1000000);
#endif
}

// Deferred channel effect recorded by an ordered concurrent task. Committed
// in task-declaration order once the task's scheduler batch completes, matching
// the VM's ConcurrentTaskEffects commit semantics. kind: 0 = send, 1 = close.
struct AotDeferredAction {
    Word channel;
    Word value;
    uint8_t kind;
};

Word read_word(Word address, size_t offset = 0);
static inline bool is_heap_word(Word value);
struct Heap {
    LM::Memory::DefaultAllocator& allocator = shared_heap().allocator;
    LM::Memory::LifetimeRegistry& lifetimes = shared_heap().lifetimes;
    struct Invocation {
        Word region = 0;
        std::vector<Word> staged_params;
    };
    Word active = 0, base = 0;
    Word& next = shared_heap().next;
    bool worker = false;
    char worker_error[1024] = {};
    std::atomic<bool>* cancellation = nullptr;
    uint64_t deadline_ms = 0;
    bool timed = false, timed_out = false;
    // Ordered-concurrency deferral: while set, channel sends/closes are
    // recorded into *defer_sink (values promoted into defer_region so they
    // survive worker region cleanup) instead of hitting the channel at once.
    std::vector<AotDeferredAction>* defer_sink = nullptr;
    Word defer_region = 0;
    // Shared bump-pointer slab for fast small allocations (<= 512 bytes),
    // synchronized via RuntimeGuard / shared_heap().mutex.
    using BumpSlab = SharedHeap::BumpSlab;
    std::vector<BumpSlab>& bump_slabs = shared_heap().bump_slabs;
    char*& bump_cur = shared_heap().bump_cur;
    char*& bump_end = shared_heap().bump_end;
    Word bump_alloc(size_t size, uint32_t* out_index = nullptr, uint32_t* out_offset = nullptr) {
        size_t aligned = (std::max<size_t>(size, 8) + 15) & ~size_t(15);
        if (aligned > 512) return 0;
        if (!bump_cur || static_cast<size_t>(bump_end - bump_cur) < aligned) {
            constexpr size_t SLAB_SIZE = 65536;
            char* slab = static_cast<char*>(std::malloc(SLAB_SIZE));
            if (!slab) return 0;
            bump_slabs.push_back({slab, SLAB_SIZE, 0});
            bump_cur = slab;
            bump_end = slab + SLAB_SIZE;
        }
        if (out_index) *out_index = static_cast<uint32_t>(bump_slabs.size() - 1);
        if (out_offset) *out_offset = static_cast<uint32_t>(bump_cur - bump_slabs.back().base);
        Word ptr = reinterpret_cast<Word>(bump_cur);
        bump_cur += aligned;
        return ptr;
    }
    void free_bump_slabs() {
        for (auto& s : bump_slabs) std::free(s.base);
        bump_slabs.clear();
        bump_cur = nullptr;
        bump_end = nullptr;
    }
    using AllocationMap = std::unordered_map<Word, Allocation, std::hash<Word>, std::equal_to<Word>, PoolAllocator<std::pair<const Word, Allocation>>>;
    AllocationMap& allocations = shared_heap().allocations;
    std::unordered_map<Word, std::vector<Word>>& page_map = shared_heap().page_map;
    Word& page_cache_key = shared_heap().page_cache_key;
    std::vector<Word>*& page_cache_entries = shared_heap().page_cache_entries;
    std::unordered_set<Word>& dirty_containers = shared_heap().dirty_containers;
    std::unordered_map<Word, std::vector<Word>>& cached_refs = shared_heap().cached_refs;
    std::unordered_map<Word, std::unordered_set<Word>>& child_referencers = shared_heap().child_referencers;
    std::vector<Word>& pending_classify = shared_heap().pending_classify;
    ConcurrentRegions& regions = shared_heap().regions;
    std::vector<Invocation> invocations;
    Files& files = shared_heap().files;
    // Per-thread allocation creation log (seq, pointer) in seq order. Scratch
    // regions rewind the suffix created after their mark; entries are dropped
    // once no outstanding mark can still claim them.
    std::deque<std::pair<uint64_t, Word>> alloc_log;
    // Outstanding scratch marks (innermost last). Only used to bound log
    // retention; stale entries from return paths degrade to extra retention,
    // never to incorrect frees.
    std::vector<uint64_t> mark_stack;
    void note_allocation(Word pointer) {
        if (mark_stack.empty()) return;
        auto seq = lifetimes.tick();
        auto found = allocations.find(pointer);
        if (found != allocations.end()) found->second.seq = seq;
        alloc_log.emplace_back(seq, pointer);
    }
    // Reverse-reference cache: for each container, the heap children found in
    // its words/edges, and for each child the containers that reference it.
    // Refreshed when the container is newly created or marked dirty, so region
    // exit only promotes children that a surviving container actually holds.
    void unregister_refs(Word container) {
        auto old = cached_refs.find(container);
        if (old == cached_refs.end()) return;
        for (Word child : old->second) {
            auto rit = child_referencers.find(child);
            if (rit == child_referencers.end()) continue;
            rit->second.erase(container);
            if (rit->second.empty()) child_referencers.erase(rit);
        }
        cached_refs.erase(old);
    }
    void refresh_refs(Word container) {
        unregister_refs(container);
        auto it = allocations.find(container);
        if (it == allocations.end()) return;
        const Allocation& alloc = it->second;
        std::vector<Word> refs;
        auto add = [&](Word w) {
            if (!is_heap_word(w)) return;
            Word base = w & ~7ULL;
            if (allocations.find(base) == allocations.end()) return;
            refs.push_back(base);
        };
        if (alloc.pointer_memory) {
            for (size_t off = 0; off + sizeof(Word) <= alloc.size; off += sizeof(Word))
                add(read_word(container + off));
        } else if (!alloc.raw_memory) {
            bool is_dict = alloc.dictionary;
            Word type_tag = is_dict ? 0 : (read_word(container) & 0xffffffff);
            if (type_tag != 11) {
                for (size_t off = 0; off + sizeof(Word) <= alloc.size; off += sizeof(Word)) {
                    bool header_field = (off == 0) ||
                        (type_tag == 1 && (off == 16 || off == 24)) ||
                        (type_tag == 3 && (off == 16 || off == 24)) ||
                        (type_tag == 15 && off == 24) ||
                        (is_dict && (off == 0 || off == 8)) ||
                        (alloc.size == 32 && type_tag == 0x4C594D41524F4B21LL && (off == 8 || off == 24)) ||
                        (alloc.size == 32 && type_tag == 0x454E554D && off == 8);
                    if (header_field) continue;
                    add(read_word(container + off));
                }
            }
        }
        for (const auto& edge : alloc.edges)
            add(edge.second);
        std::sort(refs.begin(), refs.end());
        refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
        for (Word child : refs) child_referencers[child].insert(container);
        if (!refs.empty()) cached_refs[container] = std::move(refs);
    }
    void classify_pending() {
        std::vector<Word> pending;
        pending.swap(pending_classify);
        for (Word p : pending) {
            auto it = allocations.find(p);
            if (it == allocations.end()) continue;
            const Allocation& al = it->second;
            if (!al.raw_memory && !al.pointer_memory && !al.dictionary &&
                (read_word(p) & 0xffffffff) == 11) continue;
            refresh_refs(p);
        }
    }

    // Last container range found by containing(). Cleared whenever the cached
    // base allocation is released. Lets repeated edges into the same object
    // skip the exact lookup and the page scan.
    Word contain_cache_base = 0;
    size_t contain_cache_size = 0;
    auto containing(Word address) {
        if (contain_cache_base && address >= contain_cache_base &&
            address - contain_cache_base < contain_cache_size) {
            auto cached = allocations.find(contain_cache_base);
            if (cached != allocations.end()) return cached;
            contain_cache_base = 0;
        }
        auto exact = allocations.find(address);
        if (exact != allocations.end()) {
            contain_cache_base = exact->first;
            contain_cache_size = exact->second.size;
            return exact;
        }
        Word page = address >> 12;
        std::vector<Word>* entries = nullptr;
        if (page_cache_key == page && page_cache_entries) {
            entries = page_cache_entries;
        } else {
            auto page_it = page_map.find(page);
            if (page_it == page_map.end()) return allocations.end();
            page_cache_key = page;
            page_cache_entries = &page_it->second;
            entries = page_cache_entries;
        }
        for (Word start : *entries) {
            if (address < start) continue;
            auto alloc_it = allocations.find(start);
            if (alloc_it != allocations.end() && address - start < alloc_it->second.size) {
                contain_cache_base = start;
                contain_cache_size = alloc_it->second.size;
                return alloc_it;
            }
        }
        return allocations.end();
    }
    void promote(Word value, Word target) {
        auto found0 = containing(value);
        if (found0 == allocations.end()) return;
        promote_found(found0, target);
    }
    void promote_found(AllocationMap::iterator found0, Word target) {
        // Small graphs (the common case) use stack buffers so promotion does
        // not allocate a vector and a hash set on every call. Larger or cyclic
        // graphs spill to heap containers with the same traversal order.
        struct PendingEntry { AllocationMap::iterator it; Word target; };
        constexpr size_t local_capacity = 32;
        PendingEntry pending_local[local_capacity];
        size_t pending_count = 0;
        std::vector<PendingEntry> pending_overflow;
        bool pending_spilled = false;
        auto push_pending = [&](AllocationMap::iterator it, Word tgt) {
            if (!pending_spilled && pending_count < local_capacity) {
                pending_local[pending_count++] = {it, tgt};
                return;
            }
            if (!pending_spilled) {
                pending_overflow.reserve(local_capacity * 2);
                for (size_t i = 0; i < pending_count; ++i)
                    pending_overflow.push_back(pending_local[i]);
                pending_spilled = true;
            }
            pending_overflow.push_back({it, tgt});
        };
        auto pop_pending = [&](PendingEntry& out) -> bool {
            if (pending_spilled) {
                if (pending_overflow.empty()) return false;
                out = pending_overflow.back();
                pending_overflow.pop_back();
                return true;
            }
            if (pending_count == 0) return false;
            out = pending_local[--pending_count];
            return true;
        };
        Word seen_local[local_capacity];
        size_t seen_count = 0;
        std::unordered_set<Word> seen_overflow;
        bool seen_spilled = false;
        auto mark_seen = [&](Word key) -> bool {
            if (!seen_spilled) {
                for (size_t i = 0; i < seen_count; ++i)
                    if (seen_local[i] == key) return false;
                if (seen_count < local_capacity) {
                    seen_local[seen_count++] = key;
                    return true;
                }
                seen_overflow.reserve(local_capacity * 2);
                for (size_t i = 0; i < seen_count; ++i)
                    seen_overflow.insert(seen_local[i]);
                seen_spilled = true;
            }
            return seen_overflow.insert(key).second;
        };
        // Track a per-node target region so a node that is already at or above
        // the requested depth still has its deeper descendants promoted into
        // that node's own region instead of being skipped entirely.
        push_pending(found0, target);
        PendingEntry entry;
        while (pop_pending(entry)) {
            auto found = entry.it;
            Word tgt = entry.target;
            if (!mark_seen(found->first)) continue;
            auto& allocation = found->second;
            if (shared_heap().ffi_promoting && !shared_heap().ffi_original_regions.count(found->first))
                shared_heap().ffi_original_regions[found->first] = allocation.owner;
            Word node_target = tgt;
            if (regions.at(allocation.owner).depth > regions.at(tgt).depth) {
                regions.at(allocation.owner).members.erase(found->first);
                regions.at(tgt).members.insert(found->first);
                allocation.owner = tgt;
                node_target = tgt;
            } else {
                node_target = allocation.owner;
            }
            Word base = found->first;
            auto push_child = [&](Word child) {
                if ((child & TAG_MASK) != TAG_PTR || child <= 4096) return;
                auto child_it = allocations.find(child);
                if (child_it != allocations.end())
                    push_pending(child_it, node_target);
            };
            if (allocation.pointer_memory) {
                for (size_t off = 0; off + sizeof(Word) <= allocation.size; off += sizeof(Word)) {
                    push_child(read_word(base + off));
                }
            } else if (!allocation.raw_memory) {
                bool is_dict = allocation.dictionary;
                // Dictionary headers hold count/cap, not a type id; do not let
                // count values (1, 3, 11, 15) look like list/tuple/etc headers.
                Word type_tag = is_dict ? 0 : (read_word(base) & 0xffffffff);
                if (type_tag != 11) {
                    for (size_t off = 0; off + sizeof(Word) <= allocation.size; off += sizeof(Word)) {
                        bool header_field = (off == 0) ||
                            (type_tag == 1 && (off == 16 || off == 24)) ||
                            (type_tag == 3 && (off == 16 || off == 24)) ||
                            (type_tag == 15 && off == 24) ||
                            (type_tag == 11 && (off == 8 || off == 16)) ||
                            (is_dict && (off == 0 || off == 8)) ||
                            (allocation.size == 32 && type_tag == 0x4C594D41524F4B21LL && (off == 8 || off == 24)) ||
                            (allocation.size == 32 && type_tag == 0x454E554D && off == 8);
                        if (header_field) continue;
                        push_child(read_word(base + off));
                    }
                }
            }
            for (const auto& edge : allocation.edges) {
                push_child(edge.second);
            }
        }
    }
    void finalize(Word pointer) {
        auto found = allocations.find(pointer);
        if (found == allocations.end() || found->second.finalized) return;
        found->second.finalized = true;
        auto callback = found->second.finalizer;
        if (callback) {
            struct RestoreWorkerState {
                Heap& heap; char error[1024]; std::atomic<bool>* cancellation; bool timed;
                explicit RestoreWorkerState(Heap& value):heap(value),cancellation(value.cancellation),timed(value.timed) {
                    std::memcpy(error,heap.worker_error,sizeof(error));heap.worker_error[0]=0;heap.cancellation=nullptr;heap.timed=false;
                }
                ~RestoreWorkerState() {
                    heap.cancellation=cancellation;heap.timed=timed;
                    if(error[0]) std::memcpy(heap.worker_error,error,sizeof(error));
                }
            } restore(*this);
            RuntimeSuspend suspend;callback(pointer);
        }
    }
    void release(Word pointer, bool remove_member = true) {
        auto found = allocations.find(pointer);
        if (found == allocations.end()) throw std::runtime_error("AOT free of unowned allocation");
        release_iter(found, remove_member);
    }
    void release_iter(AllocationMap::iterator found, bool remove_member) {
        Word pointer = found->first;
        if (contain_cache_base == pointer) {
            contain_cache_base = 0;
            contain_cache_size = 0;
        }
        auto& shared = shared_heap();
        // Cache the diagnostics flag: std::getenv is a locked linear scan of
        // the environment on Windows and this path runs on every release.
        static const bool trace_free = std::getenv("LYMAR_TRACE_FREE") != nullptr;
        if (trace_free) {
            Word w0 = pointer > 4096 ? read_word(pointer) : 0;
            const unsigned char* hb = reinterpret_cast<const unsigned char*>(pointer - 32);
            size_t hsize = 0; uint16_t hpool = 0xffff; void* hbase = nullptr;
            std::memcpy(&hsize, hb, sizeof(hsize));
            std::memcpy(&hpool, hb + 8, sizeof(hpool));
            std::memcpy(&hbase, hb + 16, sizeof(hbase));
            std::fprintf(stderr, "[FREE] ptr=%p owner=%llu size=%zu raw=%d ptrmem=%d dict=%d synth=%d w0=%llx hsize=%zu hpool=%u hbase=%p\n",
                (void*)pointer, (unsigned long long)found->second.owner, found->second.size,
                (int)found->second.raw_memory, (int)found->second.pointer_memory, (int)found->second.dictionary,
                (int)found->second.synthetic, (unsigned long long)w0, hsize, (unsigned)hpool, hbase);
        }
        if (found->second.synthetic) {
            static const bool trace_release = std::getenv("LYMAR_TRACE") != nullptr;
            if (trace_release) std::fprintf(stderr, "[TRACE] release synthetic ptr=%p owner=%llu size=%zu\n", (void*)pointer, (unsigned long long)found->second.owner, found->second.size);
            if (remove_member) regions.at(found->second.owner).members.erase(pointer);
            dirty_containers.erase(pointer);
            unregister_refs(pointer);
            child_referencers.erase(pointer);
            lifetimes.revoke(pointer);
            shared.schedulers.erase(pointer);
            shared.closed_channels.erase(pointer);
            allocations.erase(found);
            return;
        }
        const bool is_slab = found->second.slab_allocated;
        if (is_slab && found->second.slab_index < bump_slabs.size() &&
            bump_slabs[found->second.slab_index].live_count > 0) {
            --bump_slabs[found->second.slab_index].live_count;
        }
        if (remove_member) regions.at(found->second.owner).members.erase(pointer);
        if (!dirty_containers.empty()) dirty_containers.erase(pointer);
        if (!cached_refs.empty()) unregister_refs(pointer);
        if (!child_referencers.empty()) child_referencers.erase(pointer);
        if (!lifetimes.empty()) lifetimes.revoke(pointer);
        if (!shared.schedulers.empty()) shared.schedulers.erase(pointer);
        if (!shared.closed_channels.empty()) shared.closed_channels.erase(pointer);
        Word size = found->second.size;
        Word start_page = pointer >> 12;
        Word end_page = (pointer + std::max<Word>(1, size) - 1) >> 12;
        for (Word page = start_page; page <= end_page; ++page) {
            std::vector<Word>* bucket = nullptr;
            if (page_cache_key == page && page_cache_entries) {
                bucket = page_cache_entries;
            } else {
                auto page_it = page_map.find(page);
                if (page_it == page_map.end()) continue;
                page_cache_key = page;
                page_cache_entries = &page_it->second;
                bucket = page_cache_entries;
            }
            auto& entries = *bucket;
            size_t index = entries.size();
            if (page == start_page && found->second.page_pos < entries.size() &&
                entries[found->second.page_pos] == pointer) {
                index = found->second.page_pos;
            } else {
                auto entry = std::find(entries.begin(), entries.end(), pointer);
                if (entry == entries.end()) continue;
                index = static_cast<size_t>(entry - entries.begin());
            }
            Word moved = entries.back();
            entries.pop_back();
            if (index < entries.size()) {
                entries[index] = moved;
                if ((moved >> 12) == page) {
                    auto moved_it = allocations.find(moved);
                    if (moved_it != allocations.end())
                        moved_it->second.page_pos = static_cast<uint32_t>(index);
                }
            }
            // Keep the empty bucket for reuse; page_map.clear() drops it at reset.
        }
        allocations.erase(found);
        if (!is_slab) allocator.deallocate(reinterpret_cast<void*>(pointer));
    }
    void cleanup(Word region) {
        // Fast path: an empty region has no objects to finalize or release.
        auto& rgn = regions.at(region);
        if (rgn.members.empty()) {

            auto& shared = shared_heap();
            if (!shared.reference_owners.empty()) {
                for (auto position = shared.reference_owners.begin(); position != shared.reference_owners.end();) {
                    if (position->second.region == region) position = shared.reference_owners.erase(position); else ++position;
                }
            }
            if (!lifetimes.empty()) lifetimes.end_region(region);
            return;
        }
        // Fields and children remain alive throughout destructor execution.
        // The first pass also caches the allocation iterators when no member has
        // a finalizer, so the batch release below needs no second map lookup.
        constexpr size_t ready_capacity = 32;
        AllocationMap::iterator ready[ready_capacity];
        size_t ready_count = 0;
        bool ready_overflow = false;
        std::vector<Word> objects;
        bool all_members_found = true;
        for (auto object : regions.at(region).members) {
            auto found = allocations.find(object);
            if (found == allocations.end()) { all_members_found = false; continue; }
            auto& allocation = found->second;
            if (allocation.finalized) {
                if (ready_count < ready_capacity) ready[ready_count++] = found;
                else ready_overflow = true;
                continue;
            }
            if (allocation.finalizer) objects.push_back(object);
            else {
                allocation.finalized = true;
                if (ready_count < ready_capacity) ready[ready_count++] = found;
                else ready_overflow = true;
            }
        }
        bool has_ready = false;
        if (!objects.empty()) {
            for (auto object : objects) finalize(object);
            for (;;) {
                std::vector<Word> more;
                for (auto object : regions.at(region).members) {
                    auto found = allocations.find(object);
                    if (found == allocations.end()) continue;
                    auto& allocation = found->second;
                    if (allocation.finalized) continue;
                    if (allocation.finalizer) more.push_back(object);
                    else allocation.finalized = true;
                }
                if (more.empty()) break;
                for (auto object : more) finalize(object);
            }
        } else if (all_members_found && !ready_overflow) {
            has_ready = true;
        }
        auto& shared = shared_heap();
        if (!shared.reference_owners.empty()) {
            for (auto position = shared.reference_owners.begin(); position != shared.reference_owners.end();)
                if (position->second.region == region) position = shared.reference_owners.erase(position); else ++position;
        }
        if (!lifetimes.empty()) lifetimes.end_region(region);
        // Release all remaining members as one batch: the whole member set is
        // detached instead of hashing every pointer back out of it.
        auto members = std::move(regions.at(region).members);
        regions.at(region).members.clear();
        if (has_ready) {
            for (size_t i = 0; i < ready_count; ++i) release_iter(ready[i], false);
        } else {
            for (Word pointer : members) release(pointer, false);
        }
        if (!lifetimes.empty()) lifetimes.end_region(region);
    }
    // Explicit teardown, invoked while this thread's TLS storage is still
    // valid: at the end of every scheduler worker and via std::atexit on the
    // main thread. It must NOT run from ~Heap: by the time a thread_local
    // destructor fires, the emutls slot backing heap() can already be torn
    // down, so any heap() call inside finalizer callbacks would reconstruct
    // a second phantom Heap and split runtime state across two objects.
    void shutdown() {
        RuntimeGuard lock;
        try {
            while (active != base) {
                auto parent = regions.at(active).parent;
                cleanup(active);
                regions.erase(active);
                active = parent;
            }
            if (std::this_thread::get_id() == shared_heap().owner) {
                cleanup(0);
                // Finalize globals first (cleanup above), then release the
                // process-level file/graphics resources the leaked singleton
                // would otherwise never free via a destructor.
                shared_heap().shutdown();
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[Heap shutdown EXCEPTION]: %s active=%llu base=%llu worker=%d tid=%lu\n", e.what(),
                (unsigned long long)active, (unsigned long long)base, (int)worker,
#ifdef _WIN32
                (unsigned long)GetCurrentThreadId());
#else
                0UL);
#endif
            std::fflush(stderr);
        } catch (...) {
            std::fprintf(stderr, "[Heap shutdown UNKNOWN EXCEPTION]\n");
            std::fflush(stderr);
        }
    }
};
// Deliberately leaked per-thread heap state. A destroyed-then-reconstructed
// thread_local Heap during TLS teardown produces a second Heap object whose
// destructor then double-unwinds the shared region table; leaking keeps
// heap() stable for the whole thread lifetime and moves teardown to the
// explicit shutdown() calls above.
Heap& heap() { static thread_local Heap* value = new Heap(); return *value; }
void heap_shutdown() {
    heap().shutdown();
}
Files& files() { return heap().files; }
Word read_word(Word address, size_t offset) {
    Word value;
    std::memcpy(&value, reinterpret_cast<void*>(address + offset), sizeof(value));
    return value;
}
// Mark a list's backing element buffer. Only untyped (kind-0) lists store
// tagged LmValue words; typed primitive lists hold raw int/bool/f64 values and
// must never be scanned for child pointers.
static void mark_list_storage(Word list_ptr, bool pointer_memory) {
    auto& h = heap();
    if (!list_ptr || list_ptr <= 4096) return;
    if (h.allocations.find(list_ptr) == h.allocations.end()) return;
    Word data = read_word(list_ptr, 8);
    auto found = h.allocations.find(data);
    if (found == h.allocations.end()) return;
    found->second.raw_memory = true;
    found->second.pointer_memory = pointer_memory;
    if (pointer_memory) h.dirty_containers.insert(data);
}
const char* string_data(Word value) {
    if (value <= 4096 || (value & TAG_MASK) != TAG_PTR) return nullptr;
    auto found = heap().allocations.find(value);
    if (found != heap().allocations.end()) {
        if (found->second.raw_memory || found->second.dictionary || found->second.size < 25 || (read_word(value) & 0xffffffff) != 11 || read_word(value, 8) > found->second.size - 25) return nullptr;
        return reinterpret_cast<const char*>(value + 24);
    }
    if ((read_word(value) & 0xffffffff) == 11) {
        return reinterpret_cast<const char*>(value + 24);
    }
    return nullptr;
}
// LmValue tag inspection: every managed word is self-describing.
//   (word & 7) == 0  -> TAG_PTR: heap object pointer (validated via allocations)
//   (word & 7) == 1  -> TAG_INT: SMI, payload = word >> 3
//   (word & 7) == 2  -> TAG_IMMEDIATE: VAL_NIL(2) / VAL_FALSE(10) / VAL_TRUE(18)
static inline bool is_heap_word(Word value) {
    return (value & TAG_MASK) == TAG_PTR && value > 4096 && heap().allocations.count(value);
}
static inline Word word_tag(Word value) { return value & TAG_MASK; }
// Numeric decode shared by to_integer/to_float/numeric_*. Returns disengaged
// for non-numeric tagged words (strings, lists, frames, nil, booleans).
std::optional<__int128> integer_number(Word value) {
    Word tag = word_tag(value);
    if (tag == TAG_INT) return static_cast<int64_t>(value) >> 3;
    if (tag == TAG_IMMEDIATE) return {};
    if (tag != TAG_PTR || value <= 4096) return {};
    auto found = heap().allocations.find(value);
    if (found == heap().allocations.end()) return {};
    if (found->second.raw_memory || found->second.dictionary || found->second.size < 16) return {};
    auto type = read_word(value) & 0xffffffff;
    if ((type==7 || type==8) && found->second.size<32) return {};
    if (type == 5) return static_cast<int64_t>(read_word(value, 8));
    if (type == 6 || type == 13) return read_word(value, 8);
    if (type == 7 || type == 8) {
        __int128 number; std::memcpy(&number, reinterpret_cast<void*>(value + 16), sizeof(number)); return number;
    }
    return {};
}
std::string integer_text(__int128 number) {
    bool negative = number < 0;
    auto magnitude = negative ? 0 - static_cast<unsigned __int128>(number) : static_cast<unsigned __int128>(number);
    std::string text;
    do { text.push_back('0' + magnitude % 10); magnitude /= 10; } while (magnitude);
    if (negative) text.push_back('-');
    std::reverse(text.begin(), text.end()); return text;
}
// Renders a boxed i128/u128 (allocation type 7/8) respecting unsignedness.
// integer_number() widens both into __int128, so u128 values at or above
// 2^127 would print as negative without this dispatch. Disengaged for
// non-wide values so callers keep the integer_number() path.
std::optional<std::string> wide_box_text(Word value) {
    if (!is_heap_word(value)) return {};
    auto found = heap().allocations.find(value);
    if (found == heap().allocations.end() || found->second.raw_memory ||
        found->second.dictionary || found->second.size < 32) return {};
    auto type = read_word(value) & 0xffffffff;
    if (type != 7 && type != 8) return {};
    unsigned __int128 u;
    std::memcpy(&u, reinterpret_cast<void*>(value + 16), sizeof(u));
    if (type == 8) {
        if (u == 0) return std::string("0");
        std::string text;
        do { text.push_back('0' + u % 10); u /= 10; } while (u);
        std::reverse(text.begin(), text.end());
        return text;
    }
    __int128 s;
    std::memcpy(&s, &u, sizeof(s));
    return integer_text(s);
}
}

extern "C" {




struct AotFrameRootNode {
    AotFrameRootNode* saved_parent;
    AotFrameRootNode* next_free;
    AotFrameRootNode* scope_begin;
    Word root_region;
    Word body_region;
    uint32_t count;
    bool is_begin;
    void* slots[8];
};
static thread_local AotFrameRootNode* g_frame_root_top = nullptr;
static thread_local AotFrameRootNode* g_frame_root_free = nullptr;

// Promote live managed values held in stack slots out of an exiting region
// into its parent. On a real region exit the frame's own outermost regions
// (root/body) exit when the activation returns, so their slots die with it and
// must not escape to the caller. A scratch-region rewind is different: the
// active region is a persistent loop body that survives across iterations, so
// loop-carried slot values (even when that region is the frame root/body) must
// still be promoted to the parent, or the rewind frees them while the slot
// keeps pointing at the freed object. Pass include_frame_regions=true for that
// case so the root/body skip is not applied.
static void promote_frame_roots(Word target, Word exiting, Word exiting_depth, bool include_frame_regions = false) {
    auto& h = heap();
    const Word target_depth = h.regions.at(target).depth;
    for (AotFrameRootNode* node = g_frame_root_top; node; node = node->saved_parent) {
        auto* scope = node->scope_begin ? node->scope_begin : node;
        if (!include_frame_regions && (exiting == scope->root_region || exiting == scope->body_region)) {
            continue;
        }
        for (uint32_t i = 0; i < node->count; i++) {
            if (!node->slots[i]) continue;
            uint64_t value = *reinterpret_cast<uint64_t*>(node->slots[i]);
            if ((value & TAG_MASK) != TAG_PTR || value <= 4096) continue;
            auto found = h.allocations.find(value);
            if (found == h.allocations.end()) continue;
            // Only values owned by the exiting region (or a deeper one) need
            // a move. Values already in the target/ancestor region stay put;
            // escape traversal below promotes any child in the exiting region.
            if (h.regions.at(found->second.owner).depth <= target_depth) continue;
            h.promote_found(found, target);
        }
    }
    (void)exiting_depth;
}

void lymar_aot_frame_root_begin() {
    try {
    RuntimeGuard runtime_guard;
    AotFrameRootNode* node = g_frame_root_free;
    if (node) {
        g_frame_root_free = node->next_free;
    } else {
        node = new AotFrameRootNode();
    }
    node->saved_parent = g_frame_root_top;
    node->next_free = nullptr;
    node->scope_begin = node;
    node->root_region = 0;
    node->body_region = 0;
    node->count = 0;
    node->is_begin = true;
    g_frame_root_top = node;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_frame_root_add(void* slot) {
    try {
    RuntimeGuard runtime_guard;
    if (!g_frame_root_top) return;
    if (g_frame_root_top->count >= 8) {
        AotFrameRootNode* node = g_frame_root_free;
        if (node) {
            g_frame_root_free = node->next_free;
        } else {
            node = new AotFrameRootNode();
        }
        node->saved_parent = g_frame_root_top;
        node->next_free = nullptr;
        node->scope_begin = g_frame_root_top->scope_begin;
        node->root_region = g_frame_root_top->root_region;
        node->body_region = g_frame_root_top->body_region;
        node->count = 0;
        node->is_begin = false;
        g_frame_root_top = node;
    }
    g_frame_root_top->slots[g_frame_root_top->count++] = slot;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_frame_root_end() {
    try {
    RuntimeGuard runtime_guard;
    while (g_frame_root_top) {
        AotFrameRootNode* node = g_frame_root_top;
        g_frame_root_top = node->saved_parent;
        node->next_free = g_frame_root_free;
        g_frame_root_free = node;
        if (node->is_begin) break;
    }
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}

void lymar_aot_frame_slot_clear(void* slot) {
    try {
    RuntimeGuard runtime_guard;
    if (!slot) return;
    *reinterpret_cast<uint64_t*>(slot) = 0;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}

uint64_t lymar_aot_alloc(uint64_t size);
uint64_t lymar_aot_box_float(double number);
uint64_t lymar_aot_box_i64(int64_t v);
uint64_t lymar_aot_tag_int(int64_t v);
int64_t lymar_aot_untag_int(uint64_t word);
uint64_t lymar_aot_tag_bool(uint64_t val);
uint64_t lymar_aot_untag_bool(uint64_t word);
uint64_t lymar_aot_tag_pointer(uint64_t ptr);
uint64_t lymar_aot_untag_ptr(uint64_t word);
uint64_t lymar_aot_untag_at(uint64_t word);
void lymar_aot_edge(uint64_t address, uint64_t child);
void lymar_aot_pin(uint64_t address, uint64_t child);
double lymar_aot_to_float(uint64_t value);

// Frame operations require a live, correctly shaped receiver before addressing
// its fields. This is backend-private layout validation, not frontend inference.
uint64_t lymar_aot_frame_field_address(uint64_t pointer, uint64_t index) {
    try {
    RuntimeGuard runtime_guard;

    if (pointer <= 4096) throw std::runtime_error("Invalid frame receiver");

    auto& h = heap();
    auto frame = h.allocations.find(pointer);
    bool in_alloc = (frame != h.allocations.end());
    size_t alloc_sz = in_alloc ? frame->second.size : 0;
    uint64_t w0 = read_word(pointer);

    if (!in_alloc || alloc_sz < 40 || (w0 & 0xffffffff) != 15) {
        if ((w0 & 0xffffffff) == 15) {
            Allocation synthetic{40, h.active, {}};
            synthetic.synthetic = true;
            h.allocations[pointer] = synthetic;
            h.regions.at(h.active).members.insert(pointer);
            h.pending_classify.push_back(pointer);
            h.note_allocation(pointer);
        } else {
            throw std::runtime_error("Invalid or expired frame receiver");
        }
    }
    auto count = read_word(pointer, 24);
    if (index >= count) throw std::runtime_error("Invalid frame field index");
    auto fields = read_word(pointer, 16);
    auto array = h.allocations.find(fields);
    if (array == h.allocations.end()) {
        size_t fbytes = (count > 0 ? count : 2) * sizeof(Word);
        Allocation a{fbytes, h.active, {}};
        a.raw_memory = true;
        a.pointer_memory = true;
        a.synthetic = true;
        h.allocations[fields] = a;
        h.regions.at(h.active).members.insert(fields);
        h.pending_classify.push_back(fields);
        h.note_allocation(fields);
        lymar_aot_edge(pointer + 16, fields);
    } else {
        if (array->second.size < (index + 1) * sizeof(Word)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Frame field buffer too small (size=%llu index=%llu count=%llu)",
                (unsigned long long)array->second.size, (unsigned long long)index, (unsigned long long)count);
            throw std::runtime_error(msg);
        }
        array->second.raw_memory = true;
        array->second.pointer_memory = true;
        lymar_aot_edge(pointer + 16, fields);
    }
    return fields + index * sizeof(Word);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        std::fprintf(stderr, "Error: %s\n", failure.what());
        std::fflush(stderr);
        std::exit(1);
        return 0;
    }
}
uint64_t lymar_aot_frame_get_field(uint64_t pointer, uint64_t index) {
    auto addr = lymar_aot_frame_field_address(pointer, index);
    if (!addr) return 2;
    Word val = *reinterpret_cast<const Word*>(addr);
    (void)val;
    // Slot holds a tagged LmValue; builder-side untag_word decodes it and
    // erased consumers read the self-describing word directly.
    return val;
}
void lymar_aot_frame_set_field(uint64_t pointer, uint64_t index, uint64_t value) {
    auto addr = lymar_aot_frame_field_address(pointer, index);
    if (!addr) return;
    *reinterpret_cast<Word*>(addr) = value;
    lymar_aot_edge(addr, value);

    if (is_heap_word(value)) {
        try {
            RuntimeGuard runtime_guard;
            auto& h = heap();
            auto frame_container = h.containing(pointer);
            if (frame_container != h.allocations.end()) {
                auto value_container = h.containing(value);
                if (value_container != h.allocations.end()) {
                    Word target = frame_container->second.owner;
                    if (h.regions.at(value_container->second.owner).depth >
                        h.regions.at(target).depth) {
                        h.promote(value, target);
                    }

                }
            }
        } catch (...) {
        }
    }
}
uint64_t lymar_aot_frame_matches(uint64_t pointer, uint64_t expected, uint64_t length) {
    if (pointer <= 4096) return 0;
    try {
        RuntimeGuard guard;
        if ((read_word(pointer) & 0xffffffff) != 15) return 0;

        auto name = read_word(pointer, 8);
        if (name <= 4096 || (read_word(name) & 0xffffffff) != 11) return 0;
        if (!expected || expected <= 4096) return 0;

        size_t n_len = read_word(name, 8);
        std::string n_str((const char*)(name + 24), n_len);
        std::string e_str((const char*)(expected + 24), length);

        if (n_str == e_str) return 1;
        if (n_str.size() > e_str.size() && n_str.ends_with("." + e_str)) return 1;
        if (e_str.size() > n_str.size() && e_str.ends_with("." + n_str)) return 1;
        return 0;
    } catch (...) {
        return 0;
    }
}
// Indirect-call dispatch compares a runtime function-name receiver (a heap
// Lymar string) against a compile-time candidate-name blob that
// get_or_create_global_str emits into .data. lymar_aot_value_equal cannot see
// the .data operand because its object classifier requires a heap allocation,
// so it silently rejected every candidate and every indirect call through an
// fn-typed value returned nil. Both sides share the LmStringHeader layout
// (type_id@0, len@8, data@24), so compare by shape and bytes without demanding
// the candidate global be heap-tracked.
uint64_t lymar_aot_string_name_eq(uint64_t string_ptr, uint64_t name_global, uint64_t length) {
    try {
    RuntimeGuard runtime_guard;

    if (string_ptr <= 4096) return 0;
    if ((read_word(string_ptr) & 0xffffffff) != 11) return 0;   // receiver must be a string
    if (read_word(string_ptr, 8) != length) return 0;           // byte length must match the candidate
    return std::memcmp(reinterpret_cast<const void*>(string_ptr + 24),
                       reinterpret_cast<const void*>(name_global + 24), length) == 0 ? 1 : 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_atomic_load(uint64_t pointer, uint64_t index) {
    try {
    RuntimeGuard runtime_guard;

    auto address = lymar_aot_frame_field_address(pointer, index);
    // Return the tagged slot word; the consumer's untag_word decodes it.
    return LM::Memory::atomic_field_load(reinterpret_cast<Word*>(address));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_atomic_store(uint64_t pointer, uint64_t index, uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    auto address = lymar_aot_frame_field_address(pointer, index);
    // Publish ownership before publishing the field value. The slot
    // receives the tagged LmValue word so readers see a self-describing value.
    std::lock_guard lock(LM::Memory::atomic_field_mutex(reinterpret_cast<void*>(address)));
    lymar_aot_edge(address, value);
    std::atomic_ref<Word>(*reinterpret_cast<Word*>(address)).store(value, std::memory_order_seq_cst);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_atomic_update(uint64_t pointer, uint64_t index, uint64_t value, uint64_t subtract) {
    try {
    RuntimeGuard runtime_guard;

    auto address = lymar_aot_frame_field_address(pointer, index);
    LM::Memory::atomic_field_update(reinterpret_cast<Word*>(address), [&](Word old) {
        // Both operands are tagged LmValue words; results are re-tagged below.
        auto is_float_box = [](Word word) {
            return is_heap_word(word) && (read_word(word) & 0xffffffff) == 9;
        };
        auto left = integer_number(old), right = integer_number(value);
        Word result = VAL_NIL;
        if (left && right) {
            __int128 number;
            if (LM::Memory::add_integer(*left, *right, number, subtract != 0)) {
                if (number >= MIN_SMI && number <= MAX_SMI)
                    result = (static_cast<Word>(number) << 3) | TAG_INT;
                else {
                    result = lymar_aot_alloc(32); *reinterpret_cast<Word*>(result) = 7;
                    std::memcpy(reinterpret_cast<void*>(result + 16), &number, sizeof(number));
                }
            }
        } else if ((left || is_float_box(old)) && (right || is_float_box(value))) {
            auto a = lymar_aot_to_float(old), b = lymar_aot_to_float(value);
            result = lymar_aot_box_float(subtract ? a - b : a + b);
        } else if (!subtract && is_heap_word(old) && is_heap_word(value) &&
                   (read_word(old) & 0xffffffff) == 11 && (read_word(value) & 0xffffffff) == 11) {
            auto a = read_word(old, 8), b = read_word(value, 8);
            if (b > UINT64_MAX - 25 || a > UINT64_MAX - b - 25) throw std::overflow_error("Atomic string length overflow");
            result = lymar_aot_alloc(25 + a + b);
            *reinterpret_cast<Word*>(result) = 11; *reinterpret_cast<Word*>(result + 8) = a + b;
            *reinterpret_cast<Word*>(result + 16) = a + b;
            std::memcpy(reinterpret_cast<void*>(result + 24), reinterpret_cast<void*>(old + 24), a);
            std::memcpy(reinterpret_cast<void*>(result + 24 + a), reinterpret_cast<void*>(value + 24), b);
            *reinterpret_cast<char*>(result + 24 + a + b) = 0;
        }
        lymar_aot_edge(address, result);
        return result;
    });

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_builtin_arity_error() {
    try {
    RuntimeGuard runtime_guard;
 throw std::runtime_error("Builtin argument count mismatch");
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_ref_create(uint64_t pointer, uint64_t writable) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (writable & ~(LM::Memory::ReferenceWritable | LM::Memory::ReferenceNullable)) throw std::runtime_error("Invalid AOT reference mode");
    if ((pointer == 0 || pointer == VAL_NIL) && (writable & LM::Memory::ReferenceNullable)) return 0;
    if (!h.allocations.count(pointer)) throw std::runtime_error("AOT borrow of unowned object");
    h.lifetimes.adopt(pointer);
    auto token = h.lifetimes.borrow(pointer, (writable & LM::Memory::ReferenceWritable) != 0, h.active);
    shared_heap().reference_owners[token] = {std::this_thread::get_id(),h.active};
    return token;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Provenance distinguishes actual nil/pointers from raw scalar words that
// happen to equal the nil representation (notably integers zero and two).
uint64_t lymar_aot_nil() {
    try {
    RuntimeGuard runtime_guard;
 return 2;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_is_nil(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    // Managed words are tagged LmValues: VAL_NIL (and the 0 sentinel produced
    // by failed slot lookups) are the only nil representations.
    return value == VAL_NIL || value == 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_is_object(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    return is_heap_word(value) ? 1 : 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Ok/err union boxes are raw 24-byte allocations tagged with a magic word so
// Unwrap/IsError can distinguish them from the raw scalars and frames that
// optional (T?) and plain unions also carry. Layout: [magic][is_error][payload].
constexpr Word union_box_magic = 0x4C594D41524F4B21ULL; // "LYMAROK!"

static bool is_union_box(Word value) {
    if (!is_heap_word(value)) return false;
    auto found = heap().containing(value);
    if (found == heap().allocations.end() || found->first != value || found->second.size < 24) return false;
    return read_word(value) == union_box_magic;
}
uint64_t lymar_aot_union_is_error(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    return is_union_box(value) && read_word(value, 8) != 0 ? 1 : 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_union_unwrap(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    if (is_union_box(value)) return read_word(value, 16);
    return value;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return value;
    }
}
uint64_t lymar_aot_string_receiver(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    return is_heap_word(value) && (read_word(value) & 0xffffffff) == 11 ? value : 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_callable_receiver(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    if (!is_heap_word(value)) return 0;
    auto type = read_word(value) & 0xffffffff;
    if (type == 11) return value; // canonical function-name string
    auto& h = heap();
    auto tuple = h.allocations.find(value);
    if (type != 3 || tuple == h.allocations.end() || tuple->second.size < 32 || !read_word(value,16)) return 0;
    auto elements = read_word(value,8);
    auto array = h.allocations.find(elements);
    if (array == h.allocations.end() || array->second.size < 8) return 0;
    auto name = read_word(elements);
    if (!is_heap_word(name) || (read_word(name) & 0xffffffff) != 11) return 0;
    return value;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_string_index(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    if ((value & TAG_MASK) == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(value) >> 3);
    if (value == VAL_FALSE || value == VAL_NIL || value == 0) return 0;
    if (value == VAL_TRUE) return 1;
    if (!is_heap_word(value)) return 0;
    auto type = read_word(value) & 0xffffffff;
    if (type >= 5 && type <= 8) return read_word(value + 8);
    if (type == 9) {
        double number;
        std::memcpy(&number, reinterpret_cast<void*>(value + 8), sizeof(number));
        return static_cast<uint64_t>(LM::Memory::truncate_i64(number));
    }
    return 0; // as_i64 does not parse strings or convert booleans.

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_is_print_object(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    return is_heap_word(value) && (read_word(value) & 0xffffffff) != 9 ? 1 : 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
double lymar_aot_to_float(uint64_t value) {
    try {
    // Lock-free fast paths first: tag/immediate words never touch the heap,
    // so they must not pay the runtime mutex on every numeric conversion.
    Word tag = word_tag(value);
    if (tag == TAG_IMMEDIATE) return value == VAL_TRUE ? 1.0 : 0.0;
    if (tag == TAG_INT) return static_cast<double>(static_cast<int64_t>(value) >> 3);
    if (tag != TAG_PTR || value <= 4096) return static_cast<double>(static_cast<int64_t>(value));
    RuntimeGuard runtime_guard;
    auto found = heap().allocations.find(value);
    if (found != heap().allocations.end() && !found->second.raw_memory && !found->second.dictionary && found->second.size >= 16) {
        if ((read_word(value) & 0xffffffff) == 9) {
            double number;
            std::memcpy(&number, reinterpret_cast<void*>(value + 8), sizeof(number));
            return number;
        }
        if (auto* text = string_data(value)) { try { return std::stod(text); } catch (...) {} }
    }
    if (auto integer = integer_number(value)) return static_cast<double>(*integer);
    return static_cast<double>(static_cast<int64_t>(value));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0.0;
    }
}
uint64_t lymar_aot_to_integer(uint64_t value) {
    try {
    // Lock-free fast paths first: tag/immediate words never touch the heap,
    // so they must not pay the runtime mutex on every numeric conversion.
    Word tag = word_tag(value);
    if (tag == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(value) >> 3);
    if (value == VAL_FALSE || value == VAL_NIL || value == 0) return 0;
    if (value == VAL_TRUE) return 1;
    if (tag == TAG_IMMEDIATE) return 0;
    if (tag != TAG_PTR || value <= 4096) return value;
    RuntimeGuard runtime_guard;
    if (auto integer = integer_number(value)) return static_cast<Word>(*integer);
    auto found = heap().allocations.find(value);
    if (found != heap().allocations.end() && !found->second.raw_memory) {
        if (auto* text = string_data(value)) {
            try { return static_cast<uint64_t>(std::stoll(text)); }
            catch (...) { return static_cast<unsigned char>(text[0]); }
        }
        if (found->second.size >= 16 && (read_word(value) & 0xffffffff) == 9) {
            return static_cast<uint64_t>(LM::Memory::truncate_i64(lymar_aot_to_float(value)));
        }
        if (found->second.size >= 16 && (read_word(value) & 0xffffffff) == 5) {
            return read_word(value, 8);
        }
    }
    return value;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_float_to_integer(double number) {
    try {
    RuntimeGuard runtime_guard;

    return static_cast<uint64_t>(LM::Memory::truncate_i64(number));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_to_boolean(uint64_t value) {
    try {
    // Lock-free fast paths first: tag/immediate words never touch the heap,
    // so they must not pay the runtime mutex on every truthiness check.
    if (value == VAL_FALSE || value == VAL_NIL || value == 0) return 0;
    if (value == VAL_TRUE) return 1;
    if ((value & TAG_MASK) == TAG_INT) return (static_cast<int64_t>(value) >> 3) != 0;
    if ((value & TAG_MASK) == TAG_IMMEDIATE) return value != VAL_FALSE && value != VAL_NIL && value != 0;
    if (value <= 4096) return value != 0;
    RuntimeGuard runtime_guard;
    if (!is_heap_word(value)) return value != 0;
    if ((read_word(value) & 0xffffffff) == 9) return lymar_aot_to_float(value) != 0.0;
    return 1;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
int64_t lymar_aot_numeric_compare(uint64_t left, uint64_t right) {
    RuntimeGuard guard;
    auto classify = [&](Word value) -> Word {
        if (!is_heap_word(value)) return 0;
        auto found = heap().containing(value);
        if (found == heap().allocations.end())
            throw std::runtime_error("Invalid or expired comparison operand");
        if (found->first != value || found->second.raw_memory || found->second.dictionary) return 0;
        if (found->second.size < 8) throw std::runtime_error("Invalid comparison allocation");
        auto type = read_word(value) & 0xffffffff;
        if (type >= 5 && type <= 9 && found->second.size < (type == 7 || type == 8 ? 32 : 16))
            throw std::runtime_error("Invalid numeric allocation");
        return type;
    };
    auto ltype = classify(left), rtype = classify(right);
    // Numeric operands: SMI/immediate-decoded integers and heap number boxes.
    bool lnumeric = integer_number(left).has_value() || (ltype >= 5 && ltype <= 9);
    bool rnumeric = integer_number(right).has_value() || (rtype >= 5 && rtype <= 9);
    if (lnumeric && rnumeric) {
        if (ltype == 9 || rtype == 9) {
            auto a = lymar_aot_to_float(left), b = lymar_aot_to_float(right);
            return a < b ? -1 : a > b ? 1 : 0;
        }
        auto a = *integer_number(left), b = *integer_number(right);
        return a < b ? -1 : a > b ? 1 : 0;
    }
    // Lexicographic string ordering (type-id 11): length at +8, bytes at +24.
    // Mirrors numeric_compare in the VM so relational operators on str are
    // equivalent across the VM, native, AOT and Fyra backends.
    if (ltype == 11 && rtype == 11) {
        auto la = read_word(left, 8), lb = read_word(right, 8);
        auto n = la < lb ? la : lb;
        int c = n ? std::memcmp(reinterpret_cast<void*>(left + 24),
                                reinterpret_cast<void*>(right + 24), n) : 0;
        if (c < 0) return -1;
        if (c > 0) return 1;
        if (la < lb) return -1;
        if (la > lb) return 1;
        return 0;
    }
    // Tagged words already carry the VM ordering encoding: SMI (v<<3)|1,
    // immediates 2/10/18, heap pointers by address.
    return left < right ? -1 : left > right ? 1 : 0;
}
static uint64_t format_argument(uint64_t value, bool printable);
void lymar_aot_dbg_lidx(uint64_t list_val, uint64_t idx_val) {
    uint64_t lp = list_val & ~7ULL;
    uint64_t hdr = 0, size = 0, data = 0;
    bool tracked = false;
    try {
        RuntimeGuard g;
        auto f = heap().allocations.find(lp);
        if (f != heap().allocations.end() && f->second.size >= 32) {
            tracked = true;
            auto* w = reinterpret_cast<uint64_t*>(lp);
            hdr = w[0]; size = w[2]; data = w[1];
        }
    } catch (...) {}
    std::fprintf(stderr, "[lidx] list=%llx idx=%lld tracked=%d hdr=%llx size=%lld data=%llx\n",
        (unsigned long long)list_val, (long long)idx_val, (int)tracked,
        (unsigned long long)hdr, (long long)size, (unsigned long long)data);
    std::fflush(stderr);
}
void lymar_aot_print_integer(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    // Raw scalar-domain printer: callers only route unboxed i64 words here.
    // Tagged LmValue words go through lymar_aot_print_value instead — a raw
    // integer 2 is a legitimate value and must not alias the VAL_NIL word.
    char text[64];
    const auto length = std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(value));
    lymar_stdout_write(text, static_cast<size_t>(length));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_print_float(double value) {
    try {
    RuntimeGuard runtime_guard;

    char text[64];
    const auto length = std::snprintf(text, sizeof(text), "%.6g", value);
    lymar_stdout_write(text, static_cast<size_t>(length));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_value_equal(uint64_t left, uint64_t right) {
    try {
    RuntimeGuard runtime_guard;

    // Both operands are tagged LmValue words; nil-ness is word identity.
    const bool left_nil = left == VAL_NIL || left == 0;
    const bool right_nil = right == VAL_NIL || right == 0;
    if (left_nil || right_nil) return left_nil && right_nil;
    auto is_bool_word = [](uint64_t v) {
        return v == VAL_TRUE || v == VAL_FALSE ||
               ((v & TAG_MASK) == TAG_IMMEDIATE && v != VAL_NIL) ||
               (v <= 1 && (v & TAG_MASK) != TAG_PTR);
    };
    if (left == VAL_TRUE || left == VAL_FALSE || right == VAL_TRUE || right == VAL_FALSE) {
        auto to_b = [](uint64_t v) -> int {
            if (v == VAL_TRUE || v == 1 || v == VAL_TRUE) return 1;
            if (v == VAL_FALSE || v == 0) return 0;
            if ((v & TAG_MASK) == TAG_IMMEDIATE) return v == VAL_TRUE ? 1 : 0;
            if ((v & TAG_MASK) == TAG_INT) return (static_cast<int64_t>(v) >> 3) != 0;
            return v != 0 ? 1 : 0;
        };
        if (is_bool_word(left) && is_bool_word(right)) return to_b(left) == to_b(right);
        return left == right;
    }
    if (left == right) return 1;
    auto get_object_type = [&](Word value) -> Word {
        if (!is_heap_word(value)) return UINT64_MAX;
        auto found = heap().allocations.find(value);
        if (found == heap().allocations.end() || found->second.raw_memory || found->second.size < 8) return UINT64_MAX;
        return read_word(value) & 0xffffffff;
    };
    const Word left_type = get_object_type(left);
    const Word right_type = get_object_type(right);
    if (auto left_integer = integer_number(left))
        if (auto right_integer = integer_number(right)) return *left_integer == *right_integer;
    if ((integer_number(left) || left_type == 9) && (integer_number(right) || right_type == 9))
        return left_type == 9 || right_type == 9
            ? lymar_aot_to_float(left) == lymar_aot_to_float(right) : left == right;
    if (left_type == 11 && right_type == 11) {
        auto size = read_word(left, 8);
        return size == read_word(right, 8) && std::memcmp(reinterpret_cast<void*>(left + 24), reinterpret_cast<void*>(right + 24), size) == 0;
    }
    // Char-vs-string: a SMI operand compares against a one-character string.
    if ((left & TAG_MASK) == TAG_INT && right_type == 11)
        return read_word(right, 8) == 1 && static_cast<uint8_t>(static_cast<int64_t>(left) >> 3) == *reinterpret_cast<uint8_t*>(right + 24);
    if ((right & TAG_MASK) == TAG_INT && left_type == 11)
        return read_word(left, 8) == 1 && static_cast<uint8_t>(static_cast<int64_t>(right) >> 3) == *reinterpret_cast<uint8_t*>(left + 24);
    // Preserve the existing native enum representation and payload equality.
    if (left_type == 0x454e554d && right_type == 0x454e554d)
        return read_word(left, 8) == read_word(right, 8) && read_word(left, 16) == read_word(right, 16);
    return 0;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_str_eq_hdr(uint64_t val, uint64_t raw_hdr) {
    try {
    if (val == raw_hdr) return 1;
    uint64_t len = read_word(raw_hdr, 8);
    if ((val & TAG_MASK) == TAG_INT) {
        return len == 1 && static_cast<uint8_t>(static_cast<int64_t>(val) >> 3) == *reinterpret_cast<const uint8_t*>(raw_hdr + 24);
    }
    if (!is_heap_word(val)) return 0;
    RuntimeGuard runtime_guard;
    auto found = heap().allocations.find(val);
    if (found == heap().allocations.end() || found->second.raw_memory || found->second.size < 24) return 0;
    if ((read_word(val) & 0xffffffff) != 11) return 0;
    if (read_word(val, 8) != len) return 0;
    return std::memcmp(reinterpret_cast<const void*>(val + 24),
                       reinterpret_cast<const void*>(raw_hdr + 24), len) == 0 ? 1 : 0;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_ref_create_checked(uint64_t pointer, uint64_t mode) {
    try {
    RuntimeGuard runtime_guard;

    const bool nullable = (mode & LM::Memory::ReferenceNullable) != 0;
    const bool nil_pointer = (pointer == 0 || pointer == VAL_NIL);
    if (!is_heap_word(pointer) && !(nullable && nil_pointer))
        throw std::runtime_error("Borrow requires a managed object");
    return lymar_aot_ref_create(pointer, mode);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        std::fprintf(stderr, "Error: %s\n", failure.what());
        std::fflush(stderr);
        std::exit(1);
        return 0;
    }
}
uint64_t lymar_aot_ref_resolve(uint64_t token, uint64_t writable) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (writable & ~(LM::Memory::ReferenceWritable | LM::Memory::ReferenceNullable)) throw std::runtime_error("Invalid AOT reference mode");
    if (!token && (writable & LM::Memory::ReferenceNullable)) return 2;
    if ((writable & LM::Memory::ReferenceWritable) && h.worker && shared_heap().reference_owners.at(token).thread != std::this_thread::get_id())
        throw std::runtime_error("Worker cannot write through a captured reference");
    return h.lifetimes.resolve(token, (writable & LM::Memory::ReferenceWritable) != 0);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        std::fprintf(stderr, "Error: %s\n", failure.what());
        std::fflush(stderr);
        std::exit(1);
        return 0;
    }
}
uint64_t lymar_aot_ref_move(uint64_t token, uint64_t lexical, uint64_t caller) {
    try {
    RuntimeGuard runtime_guard;

    if (lexical & ~LM::Memory::ReferenceMoveMask) throw std::runtime_error("Invalid AOT reference move mode");
    auto& h = heap();
    if (!token && (lexical & LM::Memory::ReferenceMoveNullable)) return 0;
    if (h.worker && shared_heap().reference_owners.at(token).thread != std::this_thread::get_id())
        throw std::runtime_error("Worker cannot move a captured reference");
    lexical = static_cast<uint32_t>(lexical & LM::Memory::ReferenceRegionMask);
    auto pointer = h.lifetimes.resolve(token);
    auto target = caller;
    if (lexical) {
        target = h.active;
        while (target && h.regions.at(target).lexical != lexical) target = h.regions.at(target).parent;
        if (!target) throw std::runtime_error("AOT reference move target is not active");
    }
    if (h.regions.at(h.allocations.at(pointer).owner).depth > h.regions.at(target).depth)
        throw std::runtime_error("AOT reference promotion requires owner promotion");
    auto origin = h.lifetimes.reference_region(token);
    if (h.regions.at(origin).depth < h.regions.at(target).depth) target = origin;
    auto owner = shared_heap().reference_owners.at(token).thread;
    auto moved = h.lifetimes.move_reference(token, target);
    shared_heap().reference_owners.erase(token);
    shared_heap().reference_owners[moved] = {owner,target};
    return moved;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_ref_release(uint64_t token) {
    try {
    RuntimeGuard runtime_guard;
 if (heap().worker && shared_heap().reference_owners.at(token).thread != std::this_thread::get_id())
     throw std::runtime_error("Worker cannot release a captured reference");
 heap().lifetimes.end_borrow(token); shared_heap().reference_owners.erase(token);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_ref_release_nullable(uint64_t token) {
    try {
    RuntimeGuard runtime_guard;

    if (token) lymar_aot_ref_release(token);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_consume(uint64_t pointer) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (!h.allocations.count(pointer)) throw std::runtime_error("AOT consume of unowned object");
    h.lifetimes.adopt(pointer);
    h.lifetimes.consume(pointer);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}

uint64_t lymar_aot_call_enter() {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    h.invocations.push_back({h.active, {}});
    return h.active;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_call_leave() {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (h.invocations.empty()) throw std::runtime_error("AOT invocation stack underflow");
    h.invocations.pop_back();

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_param_push(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (h.invocations.empty()) throw std::runtime_error("AOT Param outside invocation");

    h.invocations.back().staged_params.push_back(value);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_param_pop(uint64_t fallback) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (h.invocations.empty()) throw std::runtime_error("AOT ConstructError outside invocation");
    auto& params = h.invocations.back().staged_params;
    if (params.empty()) return fallback;
    auto value = params.back();
    params.pop_back();
    return value;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_region_current() {
    try {
    RuntimeGuard runtime_guard;
 return heap().active;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_strip_acquire(uint64_t arena, uint64_t length, uint64_t deadline_ns) {
    try {
    RuntimeGuard runtime_guard;
    return LM::Memory::structured_concurrency_state().acquire(arena, length, deadline_ns, heap().active);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_strip_release(uint64_t arena, uint64_t token) {
    try {
    RuntimeGuard runtime_guard;
    LM::Memory::structured_concurrency_state().release(arena, token);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_resource_destroy(uint64_t id);
void lymar_aot_lease_close(uint64_t lease, uint64_t grace_ns) {
    try {
    RuntimeGuard runtime_guard;
    LM::Memory::structured_concurrency_state().register_lease(lease, grace_ns, heap().active,
        [lease] { lymar_aot_resource_destroy(lease); });
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_region_enter(uint64_t lexical) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (h.next == UINT64_MAX) throw std::overflow_error("AOT region identity exhausted");
    auto id = h.next++;
    h.regions.emplace(id, Region{h.active, lexical, h.regions.at(h.active).depth + 1, {}});
    if (g_frame_root_top && g_frame_root_top->scope_begin) {
        auto* scope = g_frame_root_top->scope_begin;
        if (!scope->root_region) scope->root_region = id;
        else if (!scope->body_region && h.active == scope->root_region) scope->body_region = id;
    }
    h.active = id;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
static void rewind_bump_slabs(Heap& h, uint32_t rewind_slab, uint32_t rewind_offset) {
    if (h.bump_slabs.empty()) return;
    bool popped_active = false;
    while (!h.bump_slabs.empty() && h.bump_slabs.back().live_count == 0) {
        if (h.bump_slabs.size() == 1) {
            // Keep slab 0 allocated and rewind bump_cur to the start for reuse.
            h.bump_cur = h.bump_slabs[0].base;
            h.bump_end = h.bump_slabs[0].base + h.bump_slabs[0].size;
            return;
        }
        if (h.bump_cur >= h.bump_slabs.back().base &&
            h.bump_cur <= h.bump_slabs.back().base + h.bump_slabs.back().size) {
            popped_active = true;
        }
        std::free(h.bump_slabs.back().base);
        h.bump_slabs.pop_back();
    }
    if (rewind_slab < h.bump_slabs.size() && h.bump_slabs[rewind_slab].live_count == 0 &&
        static_cast<size_t>(rewind_slab) + 1 == h.bump_slabs.size()) {
        h.bump_cur = h.bump_slabs[rewind_slab].base + rewind_offset;
        h.bump_end = h.bump_slabs[rewind_slab].base + h.bump_slabs[rewind_slab].size;
        return;
    }
    if (popped_active) {
        h.bump_cur = nullptr;
        h.bump_end = nullptr;
    }
}
void lymar_aot_region_exit(uint64_t lexical) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (!h.active || h.regions.at(h.active).lexical != lexical)
        throw std::runtime_error("AOT RegionExit mismatch");
    auto id = h.active;
    auto parent = h.regions.at(id).parent;
    bool have_slab_rewind = false;
    uint32_t rewind_slab = 0, rewind_offset = 0;
    if (!h.regions.at(id).members.empty()) {
        promote_frame_roots(parent ? parent : 0, id, h.regions.at(id).depth);
        // Skip reverse-ref scans and arena-map churn when no container was
        // marked dirty: nothing can have promoted a member out of this region.
        if (!h.dirty_containers.empty()) {
            h.classify_pending();
            std::vector<Word> dirty_list(h.dirty_containers.begin(), h.dirty_containers.end());
            h.dirty_containers.clear();
            for (Word c : dirty_list) {
                if (h.allocations.find(c) == h.allocations.end()) continue;
                h.refresh_refs(c);
            }
        }
        // Only scan members that actually appear in the reverse-ref cache.
        if (!h.child_referencers.empty()) {
            std::vector<Word> members(h.regions.at(id).members.begin(), h.regions.at(id).members.end());
            for (Word m : members) {
                auto rit = h.child_referencers.find(m);
                if (rit == h.child_referencers.end()) continue;
                for (Word cont : rit->second) {
                    auto cit = h.allocations.find(cont);
                    if (cit == h.allocations.end() || cit->second.owner == id) continue;
                    auto mit = h.allocations.find(m);
                    if (mit == h.allocations.end() || mit->second.owner != id) continue;
                    h.promote(m, cit->second.owner);
                }
            }
        }
        // Check whether any member in this region was slab-allocated.
        for (Word m : h.regions.at(id).members) {
            auto mit = h.allocations.find(m);
            if (mit == h.allocations.end() || !mit->second.slab_allocated) continue;
            const auto pos = std::make_pair(mit->second.slab_index, mit->second.slab_offset);
            if (!have_slab_rewind || pos < std::make_pair(rewind_slab, rewind_offset)) {
                have_slab_rewind = true;
                rewind_slab = pos.first;
                rewind_offset = pos.second;
            }
        }
    } else {
        // Empty region exit: discard stale dirty-container markers so they do
        // not accumulate until the next non-empty region exits.
        h.dirty_containers.clear();
    }
    release_structured_region(id);
    h.cleanup(id);
    // Rewind bump_cur and drop abandoned slabs, reusing slab memory across
    // requests. Only when no live slab allocation sits at or after the
    // reclaimed suffix start (preserves live_slab_allocs proof).
    if (have_slab_rewind) {
        rewind_bump_slabs(h, rewind_slab, rewind_offset);
    }
    h.active = parent;
    h.regions.erase(id);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_region_move(uint64_t value, uint64_t lexical, uint64_t caller) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    auto target = caller;
    if (lexical) {
        target = h.active;
        while (target && h.regions.at(target).lexical != lexical) target = h.regions.at(target).parent;
        if (!target) throw std::runtime_error("AOT RegionMove target is not active");
    }
    // Validate the target even for an immediate value.
    h.regions.at(target);
    if (is_heap_word(value)) h.promote(value, target);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
// Scratch-region marks: a persistent loop-body region is entered once before
// the loop; each iteration marks the shared creation frontier and rewinds to
// it at the scope boundary. Rewind frees exactly the allocations owned by the
// active region created after the mark — the same set RegionExit cleanup
// would release — while values that escaped via RegionMove/edge promotion
// already live in ancestor regions and are untouched.
uint64_t lymar_aot_region_mark() {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    auto mark = h.lifetimes.order();
    if (h.mark_stack.size() > 128) h.mark_stack.erase(h.mark_stack.begin(), h.mark_stack.begin() + (h.mark_stack.size() - 128));
    h.mark_stack.push_back(mark);
    return mark;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_region_rewind(uint64_t mark) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (!h.mark_stack.empty() && h.mark_stack.back() == mark) h.mark_stack.pop_back();
    auto region = h.active;
    if (!region) return;
    h.classify_pending();
    // Finalize first: destructors may allocate or promote, so repeat until a
    // full pass finds nothing left. Mirrors Heap::cleanup ordering — all
    // finalizers run before any release so fields/children stay valid.
    for (;;) {
        std::vector<Word> pending;
        for (auto it = h.alloc_log.rbegin(); it != h.alloc_log.rend() && it->first > mark; ++it) {
            auto found = h.allocations.find(it->second);
            if (found != h.allocations.end() && found->second.owner == region && !found->second.finalized)
                pending.push_back(it->second);
        }
        if (pending.empty()) break;
        for (auto object : pending) h.finalize(object);
    }
    for (auto token : h.lifetimes.end_region_since(region, mark))
        shared_heap().reference_owners.erase(token);
    if (!h.alloc_log.empty() && h.alloc_log.back().first > mark) {
        auto parent = h.regions.at(region).parent;
        // Rewind reclaims only this iteration's allocations from a persistent
        // loop-body region; slot values carried into the next iteration must
        // survive, including when the loop region is the frame root/body.
        promote_frame_roots(parent ? parent : 0, region, h.regions.at(region).depth, true);
    }
    // Earliest bump-slab position among the allocations just released. The
    // bump sequence is append-only, so if every live slab allocation sits
    // below this point the released slab blocks form a suffix that can be
    // handed back by rewinding bump_cur (and dropping whole slabs).
    bool have_slab_rewind = false;
    uint32_t rewind_slab = 0, rewind_offset = 0;
    while (!h.alloc_log.empty() && h.alloc_log.back().first > mark) {
        Word pointer = h.alloc_log.back().second;
        h.alloc_log.pop_back();
        auto found = h.allocations.find(pointer);
        if (found == h.allocations.end() || found->second.owner != region) continue;
        if (found->second.slab_allocated) {
            const auto pos = std::make_pair(found->second.slab_index, found->second.slab_offset);
            if (!have_slab_rewind || pos < std::make_pair(rewind_slab, rewind_offset)) {
                have_slab_rewind = true;
                rewind_slab = pos.first;
                rewind_offset = pos.second;
            }
        }
        h.release(pointer);
    }
    if (have_slab_rewind) {
        rewind_bump_slabs(h, rewind_slab, rewind_offset);
    }
    // Log entries older than every outstanding mark can never be claimed by a
    // future rewind; dropping them only ever degrades coverage to the owning
    // region's normal exit, never correctness.
    if (h.mark_stack.empty()) {
        h.alloc_log.clear();
    } else {
        uint64_t horizon = h.mark_stack.front();
        while (!h.alloc_log.empty() && h.alloc_log.front().first <= horizon) h.alloc_log.pop_front();
    }

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
// Post-loop retirement for a persistent scratch region. Loop-exit paths
// that cascaded through a real RegionExit (break/return) already retired
// the instance, so this exits only when the scratch region is still the
// innermost active one. The lexical check can never match an outer
// activation's same-lexical instance because exits are strictly LIFO.
void lymar_aot_region_exit_scratch(uint64_t lexical) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (!h.active || h.regions.at(h.active).lexical != lexical) return;
    auto id = h.active;
    auto parent = h.regions.at(id).parent;
    if (!h.regions.at(id).members.empty()) promote_frame_roots(parent ? parent : 0, id, h.regions.at(id).depth);
    std::vector<Word> members(h.regions.at(id).members.begin(), h.regions.at(id).members.end());
    for (Word m : members) {
        try { h.finalize(m); } catch (...) {}
        if (h.allocations.count(m)) {
            h.allocations.at(m).owner = parent;
            if (parent) h.regions.at(parent).members.insert(m);
        }
    }
    h.active = parent;
    h.regions.erase(id);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_alloc(uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    if (size > SIZE_MAX) throw std::bad_alloc();
    auto& h = heap();
    Word alloc_size = std::max(size, Word(1));
    bool from_slab = false;
    uint32_t slab_index = UINT32_MAX, slab_offset = 0;
    Word pointer = !h.worker ? h.bump_alloc(static_cast<size_t>(alloc_size), &slab_index, &slab_offset) : 0;
    if (pointer) {
        from_slab = true;
    } else {
        pointer = reinterpret_cast<Word>(h.allocator.allocate(alloc_size));
        if (!pointer) throw std::bad_alloc();
    }
    std::memset(reinterpret_cast<void*>(pointer), 0, alloc_size);
    try {
        Allocation alloc_entry{static_cast<size_t>(alloc_size), h.active, {}};
        alloc_entry.slab_allocated = from_slab;
        alloc_entry.slab_index = slab_index;
        alloc_entry.slab_offset = slab_offset;
        auto inserted = h.allocations.emplace(pointer, std::move(alloc_entry));
        if (from_slab && slab_index < h.bump_slabs.size()) ++h.bump_slabs[slab_index].live_count;
        static const bool trace_free_dup = std::getenv("LYMAR_TRACE_FREE") != nullptr;
        if (!inserted.second && trace_free_dup) {
            std::fprintf(stderr, "[DUP-ALLOC] ptr=%p new_size=%llu old_owner=%llu old_size=%zu\n",
                (void*)pointer, (unsigned long long)alloc_size, (unsigned long long)inserted.first->second.owner, inserted.first->second.size);
        }
        Word start_page = pointer >> 12;
        Word end_page = (pointer + alloc_size - 1) >> 12;
        for (Word page = start_page; page <= end_page; ++page) {
            std::vector<Word>* entries = nullptr;
            if (h.page_cache_key == page && h.page_cache_entries) {
                entries = h.page_cache_entries;
            } else {
                entries = &h.page_map[page];
                h.page_cache_key = page;
                h.page_cache_entries = entries;
            }
            if (page == start_page)
                inserted.first->second.page_pos = static_cast<uint32_t>(entries->size());
            entries->push_back(pointer);
        }
        h.regions.at(h.active).members.insert(pointer);
        h.pending_classify.push_back(pointer);
        h.note_allocation(pointer);
    } catch (...) {
        if (from_slab && slab_index < h.bump_slabs.size() && h.bump_slabs[slab_index].live_count > 0)
            --h.bump_slabs[slab_index].live_count;
        h.allocations.erase(pointer);
        if (!from_slab) h.allocator.deallocate(reinterpret_cast<void*>(pointer));
        throw;
    }
    return pointer;

    } catch (const std::exception& failure) {
        std::fprintf(stderr, "[lymar_aot_alloc FAILED]: size=%llu active=%llu error=%s\n",
            (unsigned long long)size, (unsigned long long)heap().active, failure.what());
        std::fflush(stderr);
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_box_float(double number) {
    try {
    RuntimeGuard runtime_guard;

    auto pointer = lymar_aot_alloc(16);
    heap().allocations.at(pointer).float_box = true;
    const Word header = 9; // Existing TYPE_FLOAT header and payload offsets.
    std::memcpy(reinterpret_cast<void*>(pointer), &header, sizeof(header));
    std::memcpy(reinterpret_cast<void*>(pointer + 8), &number, sizeof(number));
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_box_i64(int64_t v) {
    try {
        RuntimeGuard runtime_guard;
        auto pointer = lymar_aot_alloc(32);
        Word* words = reinterpret_cast<Word*>(pointer);
        words[0] = 5; // TYPE_I64
        words[1] = static_cast<Word>(v);
        words[2] = 0;
        words[3] = static_cast<Word>(v);
        return pointer;
    } catch (...) {
        return 0;
    }
}
uint64_t lymar_aot_tag_int(int64_t v) {
    // `v` is a raw int64: every value in [MIN_SMI, MAX_SMI] — including 2,
    // which equals the tagged VAL_NIL word — is a legitimate integer and
    // must encode as a SMI. Nil is a tagged-space sentinel and never enters
    // this function; callers holding a possibly-nil *word* must check
    // word == VAL_NIL before untagging instead of relying on tag_int.
    if (v >= MIN_SMI && v <= MAX_SMI) {
        return (static_cast<uint64_t>(v) << 3) | TAG_INT;
    }
    return lymar_aot_box_i64(v);
}
int64_t lymar_aot_untag_int(uint64_t word) {
    if (word == VAL_NIL) return VAL_NIL;
    if ((word & TAG_MASK) == TAG_INT) {
        return static_cast<int64_t>(word) >> 3;
    }
    if ((word & TAG_MASK) == TAG_PTR && word > 4096) {
        try {
            RuntimeGuard runtime_guard;
            auto found = heap().allocations.find(word);
            if (found != heap().allocations.end() && !found->second.raw_memory && found->second.size >= 16) {
                uint64_t type = *reinterpret_cast<const Word*>(word) & 0xffffffff;
                if (type == 5 || type == 6 || type == 13) {
                    return static_cast<int64_t>(*reinterpret_cast<const Word*>(word + 8));
                }
            }
        } catch (...) {}
    }
    return static_cast<int64_t>(word);
}
uint64_t lymar_aot_tag_bool(uint64_t val) {
    return (val == 1 || val == VAL_TRUE) ? VAL_TRUE : VAL_FALSE;
}
uint64_t lymar_aot_untag_bool(uint64_t word) {
    if (word == VAL_TRUE) return 1;
    if (word == VAL_FALSE) return 0;
    if ((word & TAG_MASK) == TAG_IMMEDIATE) {
        return (word >> 3) ? 1 : 0;
    }
    return word ? 1 : 0;
}
uint64_t lymar_aot_tag_pointer(uint64_t ptr) {
    if (!ptr) return 0;
    if (ptr == VAL_NIL) return VAL_NIL;
    try {
        RuntimeGuard runtime_guard;
        if ((ptr & TAG_MASK) == 0 && ptr > 4096) {
            auto& h = heap();
            if (h.allocations.find(ptr) != h.allocations.end()) {
                return ptr; // Safe Lymar heap pointer
            }
        }
        // Foreign or unaligned pointer: wrap in TYPE_FOREIGN_PTR (13)
        static const bool trace_tagptr = std::getenv("LYMAR_TRACE_TAGPTR") != nullptr;
        if (trace_tagptr) std::fprintf(stderr, "[tagptr-wrap] ptr=%llx\n", (unsigned long long)ptr);
        auto box = lymar_aot_alloc(32);
        Word* words = reinterpret_cast<Word*>(box);
        words[0] = 13;
        words[1] = ptr;
        words[2] = 0;
        words[3] = ptr;
        heap().promote(box, 0); // Pin wrapper in permanent region
        return box;
    } catch (...) {
        return ptr;
    }
}
uint64_t lymar_aot_untag_ptr(uint64_t word) {
    if (!word) return 0;
    if (word == VAL_NIL) return 0;
    if ((word & TAG_MASK) == TAG_PTR && word > 4096) {
        try {
            RuntimeGuard runtime_guard;
            auto found = heap().allocations.find(word);
            if (found != heap().allocations.end() && !found->second.raw_memory &&
                !found->second.dictionary && found->second.size >= 16) {
                uint64_t type = *reinterpret_cast<const Word*>(word) & 0xffffffff;
                if (type == 13) {
                    return *reinterpret_cast<const Word*>(word + 8);
                }
            }
        } catch (...) {}
        return word;
    }
    return word & ~TAG_MASK;
}
uint64_t lymar_aot_scalar_to_string(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    if (is_heap_word(value) && (read_word(value) & 0xffffffff) == 11)
        return value;
    std::string wide_text;
    char text[64];
    const char* output = text;
    size_t length;
    if (value == VAL_NIL || value == 0) { output = "nil"; length = 3; }
    else if (value == VAL_TRUE) { output = "true"; length = 4; }
    else if (value == VAL_FALSE) { output = "false"; length = 5; }
    else if (is_heap_word(value) && (read_word(value) & 0xffffffff) == 9)
        length = static_cast<size_t>(std::snprintf(text, sizeof(text), "%.6g", lymar_aot_to_float(value)));
    else if (auto wide = wide_box_text(value)) { wide_text = *wide; output = wide_text.c_str(); length = wide_text.size(); }
    else if (auto integer = integer_number(value)) { wide_text = integer_text(*integer); output = wide_text.c_str(); length = wide_text.size(); }
    else if ((value & TAG_MASK) == TAG_INT) { wide_text = integer_text(static_cast<int64_t>(value) >> 3); output = wide_text.c_str(); length = wide_text.size(); }
    else length = static_cast<size_t>(std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(value)));
    auto pointer = lymar_aot_alloc(24 + length + 1);
    Word header[] = {11, length, length};
    std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
    std::memcpy(reinterpret_cast<void*>(pointer + 24), output, length);
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Statically-known booleans cannot ride the dynamic kind sidecar (integer
// slots record kind 0), so `bool as str` needs a dedicated entry point.
uint64_t lymar_aot_bool_to_string(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    // Tagged bool words are VAL_TRUE(18)/VAL_FALSE(10) — both nonzero, so a
    // raw `value ?` test prints "true" for false. Decode via to_boolean.
    const bool truth = lymar_aot_to_boolean(value) != 0;
    const char* output = truth ? "true" : "false";
    size_t length = truth ? 4 : 5;
    auto pointer = lymar_aot_alloc(24 + length + 1);
    Word header[] = {11, length, length};
    std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
    std::memcpy(reinterpret_cast<void*>(pointer + 24), output, length);
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Erased scalar arguments must become strings before the generated formatter
// inspects object layouts. A float box is not a list, and a Boolean is not an
// integer. Compound objects retain their existing formatting path. Every word
// is a self-describing LmValue: `word & 7` selects the decode.
static uint64_t format_argument(uint64_t value, bool printable) {
    try {
        RuntimeGuard guard;
        auto& h = heap();
        std::unordered_set<Word> visiting;
        auto require = [&](Word pointer, Word bytes) {
            auto allocation = h.allocations.find(pointer);
            if (allocation == h.allocations.end() || bytes > allocation->second.size)
                throw std::runtime_error("Invalid or expired formatting receiver");
        };
        std::function<std::string(Word)> format = [&](Word word) -> std::string {
            if (word == VAL_FALSE) return "false";
            if (word == VAL_TRUE) return "true";
            if (word == VAL_NIL || word == 0) return "nil";
            if ((word & TAG_MASK) == TAG_INT) return integer_text(static_cast<int64_t>(word) >> 3);
            if ((word & TAG_MASK) == TAG_IMMEDIATE) return integer_text(static_cast<int64_t>(word));
            if (word <= 4096) return integer_text(static_cast<int64_t>(word));
            auto alloc_it = h.allocations.find(word);
            if (alloc_it == h.allocations.end()) {
                // Foreign/untracked pointer word: render the address.
                return integer_text(static_cast<int64_t>(word));
            }
            require(word, 8);
            auto& allocation = alloc_it->second;
            // ffi.alloc/raw buffers are address scalars (pubptr = int), not
            // formattable objects — render the address like the VM does.
            if (allocation.raw_memory) return integer_text(static_cast<int64_t>(word));
            auto type = read_word(word) & 0xffffffff;
            if (!allocation.dictionary && type == 11) {
                require(word, 24);
                auto length = read_word(word, 8);
                if (length > allocation.size - 24) throw std::runtime_error("Invalid string length");
                return std::string(reinterpret_cast<const char*>(word + 24), length);
            }
            if (!allocation.dictionary && type >= 5 && type <= 8) {
                require(word, type <= 6 ? 16 : 32);
                if (auto wide = wide_box_text(word)) return *wide;
                return integer_text(*integer_number(word));
            }
            if (!allocation.dictionary && type == 13) {
                require(word, 16);
                return integer_text(static_cast<int64_t>(read_word(word, 8)));
            }
            if (!allocation.dictionary && type == 9) {
                require(word, 16);
                char buffer[64];
                std::snprintf(buffer, sizeof(buffer), "%.6g", lymar_aot_to_float(word));
                return buffer;
            }
            if (!allocation.dictionary && read_word(word) == union_box_magic) {
                require(word, 32);
                auto flag = read_word(word, 8);
                auto payload = read_word(word, 16);
                // Bare err()/ok() carry a nil payload and render with empty
                // parens, matching the VM's union formatting.
                if (lymar_aot_is_nil(payload)) return flag ? "err()" : "ok()";
                auto inner = format(payload);
                return flag ? "err(" + inner + ")" : "ok(" + inner + ")";
            }
            if (!visiting.insert(word).second) throw std::runtime_error("Cyclic value formatting");
            struct Visit { std::unordered_set<Word>& set; Word word; ~Visit() { set.erase(word); } } visit{visiting, word};
            require(word, 32);
            if (!allocation.dictionary && type == 0x454e554d) {
                auto name = format(read_word(word, 24));
                auto payload = read_word(word, 16);
                if (lymar_aot_is_nil(payload)) return name;
                return name + "(" + format(payload) + ")";
            }
            auto nested = [&](Word child) {
                auto rendered = format(child);
                auto found = h.allocations.find(child);
                if (printable && is_heap_word(child) && found != h.allocations.end() &&
                    !found->second.raw_memory && !found->second.dictionary &&
                    found->second.size >= 24 && (read_word(child) & 0xffffffff) == 11)
                    return std::string("\"") + rendered + "\"";
                return rendered;
            };
            Word elements, count;
            uint64_t element_kind = 0;
            std::string text;
            if (allocation.dictionary) {
                count = read_word(word); auto capacity = read_word(word, 8);
                elements = read_word(word, 16); auto values = read_word(word, 24);
                if (count > capacity || capacity > UINT64_MAX / sizeof(Word)) throw std::runtime_error("Invalid dictionary length");
                require(elements, capacity * sizeof(Word)); require(values, capacity * sizeof(Word));
                std::vector<std::pair<std::string, std::string>> entries;
                for (Word index = 0; index < count; ++index) {
                    auto key = elements + index * sizeof(Word), value = values + index * sizeof(Word);
                    entries.emplace_back(nested(read_word(key)), nested(read_word(value)));
                }
                if (printable) std::sort(entries.begin(), entries.end());
                text = "{";
                for (size_t index = 0; index < entries.size(); ++index) {
                    if (index) text += ", ";
                    text += entries[index].first + ": " + entries[index].second;
                }
                return text + "}";
            }
            // Channels share the list type id (1) but allocate a 64-byte
            // header (head pointer at +56) vs the 32-byte list header. The VM
            // formats channel values as "<unknown>"; match that here.
            if (type == 1 && allocation.size >= 64) return "<unknown>";
            if (type == 1 || type == 3) {
                elements = read_word(word, 8); count = read_word(word, 16);
                text = type == 1 ? "[" : "(";
                if (type == 1) element_kind = read_word(word) >> 32;
            } else if (type == 15) {
                require(word, 40); elements = read_word(word, 16); count = read_word(word, 24);
                text = format(read_word(word, 8)) + "{";
            } else throw std::runtime_error("Unsupported object formatting kind");
            if (count > UINT64_MAX / sizeof(Word)) throw std::runtime_error("Invalid aggregate length");
            require(elements, count * sizeof(Word));
            for (Word index = 0; index < count; ++index) {
                if (index) text += ", ";
                auto address = elements + index * sizeof(Word);
                auto element = read_word(address);
                if (element_kind == 1) {
                    text += integer_text(static_cast<int64_t>(element));
                } else if (element_kind == 2) {
                    text += element ? "true" : "false";
                } else if (element_kind == 3) {
                    double number;
                    std::memcpy(&number, &element, sizeof(number));
                    char buffer[64];
                    std::snprintf(buffer, sizeof(buffer), "%.6g", number);
                    text += buffer;
                } else {
                    text += nested(element);
                }
            }
            return text + (type == 1 ? "]" : type == 3 ? ")" : "}");
        };
        auto text = format(value);
        auto pointer = lymar_aot_alloc(24 + text.size() + 1);
        Word header[] = {11, text.size(), text.size()};
        std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
        std::memcpy(reinterpret_cast<void*>(pointer + 24), text.c_str(), text.size() + 1);
        return pointer;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_format_argument(uint64_t value) {
    return format_argument(value, false);
}
uint64_t lymar_aot_mark_dictionary(uint64_t pointer) {
    RuntimeGuard guard;
    auto found = heap().allocations.find(pointer);
    if (found == heap().allocations.end() || found->second.size != 32)
        throw std::runtime_error("Invalid dictionary allocation");
    found->second.dictionary = true;
    for (uint64_t off : {uint64_t(16), uint64_t(24)}) {
        Word array = read_word(pointer, off);
        auto it = heap().allocations.find(array);
        if (it != heap().allocations.end()) {
            it->second.raw_memory = true;
            it->second.pointer_memory = true;
            lymar_aot_edge(pointer + off, array);
        }
    }
    return pointer;
}
void lymar_aot_print_value(uint64_t value) {
    RuntimeGuard guard;
    auto string = format_argument(value, true);
    if (!string) return;
    lymar_stdout_write(reinterpret_cast<const void*>(string + 24), read_word(string, 8));
}
uint64_t lymar_aot_float_to_string(double value) {
    try {
        RuntimeGuard guard;
        char text[64];
        auto length = static_cast<size_t>(std::snprintf(text, sizeof(text), "%.6g", value));
        auto pointer = lymar_aot_alloc(24 + length + 1);
        Word header[] = {11, length, length};
        std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
        std::memcpy(reinterpret_cast<void*>(pointer + 24), text, length + 1);
        return pointer;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_float_bits_to_string(uint64_t bits) {
    double number;
    std::memcpy(&number, &bits, sizeof(number));
    return lymar_aot_float_to_string(number);
}
uint64_t lymar_aot_length(uint64_t pointer_raw) {
    // Standalone-AOT machine code carries no C++ unwind metadata, so a throw
    // here would crash the process before any catch could run. Report failures
    // directly: workers record worker_error for the scheduler; the main thread
    // prints the VM-style error and exits nonzero (lymar_aot_assert pattern).
    auto fail=[&](const char* message)->uint64_t {
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", message);
        if (!heap().worker) {
            std::string text=std::string("Error: ")+message+"\n";
            lymar_stdout_write(text.data(),text.size());
            std::exit(1);
        }
        return 0;
    };
    try {
    RuntimeGuard guard;
    if(lymar_aot_is_nil(pointer_raw) || pointer_raw <= 4096 || (pointer_raw & TAG_MASK) != TAG_PTR) return 0;
    uint64_t pointer = pointer_raw;
    auto found=heap().allocations.find(pointer);
    if(found==heap().allocations.end() || found->second.raw_memory || found->second.size<8) {
        if (pointer > 4096) {
            auto type = read_word(pointer) & 0xffffffff;
            if (type == 11) return read_word(pointer, 8);
            if (type == 1) return read_word(pointer, 16);
        }
        return fail("Invalid or expired length receiver");
    }
    auto& record=found->second;
    if(record.dictionary) {
        if(record.size<32) return fail("Invalid dictionary header");
        auto count=read_word(pointer),capacity=read_word(pointer,8);
        for(Word offset:{Word(16),Word(24)}) {
            auto data=heap().allocations.find(read_word(pointer,offset));
            if(count>capacity || data==heap().allocations.end() || capacity>data->second.size/8)
                return fail("Invalid dictionary storage");
        }
        return count;
    }
    auto type=read_word(pointer)&0xffffffff;
    if(type==11) {
        if(!string_data(pointer)) return fail("Invalid string header");
        return read_word(pointer,8);
    }
    if(type==1) return lymar_aot_ffi_list_size(pointer);
    if(type==3) return read_word(pointer, 16);
    if(type==13) {
        // Foreign-pointer wrapper box: unbox and measure the underlying value.
        uint64_t inner = read_word(pointer, 8);
        if (!inner) return 0;
        if (heap().allocations.find(inner) != heap().allocations.end()) {
            return lymar_aot_length(inner);
        }
        // Unboxing-only: a foreign pointer that is not a known heap
        // allocation is not a Lymar string; report length 0 to match the VM.
        return 0;
    }
    if(type==15) {
        if(record.size<40) return fail("Invalid frame header");
        auto* name=string_data(read_word(pointer,8));
        // Preserve the VM's existing frame-length interpretation.
        if(name && std::strcmp(name,"LinkedList")==0 && read_word(pointer,24)>2) {
            auto address=lymar_aot_frame_field_address(pointer,2);
            return lymar_aot_to_integer(read_word(address));
        }
        return 0;
    }
    char msg[512];
    uint64_t w0 = read_word(pointer);
    uint64_t w8 = read_word(pointer, 8);
    uint64_t w16 = read_word(pointer, 16);
    uint64_t w24 = read_word(pointer, 24);
    uint64_t rva = 0;
    void* retAddr = __builtin_return_address(0);
#ifdef _WIN32
    HMODULE hMod = GetModuleHandleA(NULL);
    rva = (uint64_t)retAddr - (uint64_t)hMod;
#endif
    snprintf(msg, sizeof(msg), "len: unsupported object type (type=%llu ptr=%llx sz=%llu w0=%llx w8=%llx w16=%llx w24=%llx RVA=+0x%llx caller=%p)",
             (unsigned long long)type, (unsigned long long)pointer, (unsigned long long)record.size,
             (unsigned long long)w0, (unsigned long long)w8, (unsigned long long)w16, (unsigned long long)w24,
             (unsigned long long)rva, retAddr);
    return fail(msg);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        if (!heap().worker) {
            std::string message = std::string("Error: ") + failure.what() + "\n";
            lymar_stdout_write(message.data(), message.size());
            std::exit(1);
        }
        return 0;
    }
}
uint64_t lymar_aot_tuple_length(uint64_t pointer) {
    try {
        RuntimeGuard guard;
        if (!lymar_aot_is_object(pointer)) return 0;
        auto record = heap().allocations.find(pointer);
        // TupleLen is only emitted as a match-arm probe: non-tuple receivers
        // must yield 0 (arm fails) rather than throw and poison worker_error.
        if (record == heap().allocations.end() || record->second.size < 32)
            return 0;
        return !record->second.dictionary && (read_word(pointer) & 0xffffffff) == 3 ? read_word(pointer, 16) : 0;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Match-arm type guard: reports the structural kind of an erased word so
// list/tuple/dict patterns can fail cleanly instead of probing foreign layouts.
// Returns 1=list, 2=dict, 3=tuple, 0=anything else (scalars, strings, frames).
uint64_t lymar_aot_word_kind(uint64_t word) {
    try {
        RuntimeGuard guard;
        Word t = word & TAG_MASK;
        if (t == TAG_PTR && word > 4096 && heap().allocations.count(word)) return object_kind;
        if (t == TAG_INT) return object_kind;
        if (word == VAL_TRUE || word == VAL_FALSE) return boolean_kind;
        return 0;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_probe_kind(uint64_t value) {
    try {
        RuntimeGuard guard;
        if (!lymar_aot_is_object(value)) return 0;
        auto record = heap().allocations.find(value);
        if (record == heap().allocations.end() || record->second.size < 8) return 0;
        if (record->second.dictionary) return 2;
        Word tag = read_word(value) & 0xffffffff;
        if (tag == 1) return 1;
        if (tag == 3) return 3;
        return 0;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_string_hash(uint64_t value) {
    try {
        RuntimeGuard guard;
        if (!lymar_aot_string_receiver(value))
            throw std::runtime_error("_builtin_string_hash_bytes expects str");
        Word hash = 5381, length = read_word(value, 8);
        auto* bytes = reinterpret_cast<const unsigned char*>(value + 24);
        for (Word index = 0; index < length; ++index) hash = (hash * 33 + bytes[index]) % 2147483647;
        return hash;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_list_slice(uint64_t value, uint64_t start, uint64_t end) {
    try {
        RuntimeGuard guard;
        auto& h = heap();
        Word source = 0, count = 0;
        if (!lymar_aot_is_nil(value)) {
            auto record = h.allocations.find(value);
            if (!is_heap_word(value) || record == h.allocations.end() ||
                record->second.size < 32 || (read_word(value) & 0xffffffff) != 1)
                throw std::runtime_error("_builtin_list_slice expects list");
            source = read_word(value, 8); count = read_word(value, 16);
            auto data = h.allocations.find(source);
            if (data == h.allocations.end() || count > data->second.size / sizeof(Word))
                throw std::runtime_error("Invalid list elements allocation");
        }
        auto first = static_cast<int64_t>(lymar_aot_string_index(start));
        auto last = static_cast<int64_t>(lymar_aot_string_index(end));
        Word begin = std::min(count, static_cast<Word>(std::max<int64_t>(0, first)));
        Word limit = std::min(count, static_cast<Word>(std::max<int64_t>(0, last)));
        Word length = limit > begin ? limit - begin : 0;
        auto pointer = lymar_aot_alloc(32);
        auto elements = lymar_aot_alloc(std::max<Word>(1, length) * sizeof(Word));
        // Preserve the source header word so the element-storage kind (high
        // 32 bits: 0=tagged, 1=raw int, 2=raw bool) survives the slice.
        Word header_word = source ? read_word(value) : 1;
        uint64_t slice_kind = header_word >> 32;
        heap().allocations.at(elements).raw_memory = true;
        heap().allocations.at(elements).pointer_memory = (slice_kind == 0);
        Word header[] = {header_word, elements, length, std::max<Word>(1, length)};
        std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
        lymar_aot_edge(pointer + 8, elements);
        for (Word index = 0; index < length; ++index) {
            auto address = source + (begin + index) * sizeof(Word);
            auto copied = read_word(address);
            std::memcpy(reinterpret_cast<void*>(elements + index * sizeof(Word)), &copied, sizeof(copied));
            // Only tagged-word (kind 0) elements can be object references;
            // raw int/bool elements are scalars and take no ownership edge.
            if (slice_kind == 0) lymar_aot_edge(elements + index * sizeof(Word), copied);
        }
        return pointer;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// String-slice/case/trim builtins. The IR-emitted versions (emit_*_ir in
// fyra_builtin_functions.cpp) rely on alloc-slot + loop shapes the Fyra
// backend miscompiles — substring returns "" and to_lower faults — so these
// names lower to runtime calls instead (see lower_runtime_builtin). Args
// arrive as erased words; string-ness is proven by the heap tag, not the
// lossy kind sidecar, and integer args accept boxed payloads.
static Word aot_str_arg_int(Word value) {
    return lymar_aot_string_index(value);
}
static Word aot_string_view(Word value, Word& length) {
    length = 0;
    if (value <= 4096) return 0;
    auto& h = heap();
    auto found = h.allocations.find(value);
    if (found != h.allocations.end()) {
        if (found->second.raw_memory || found->second.dictionary ||
            found->second.size < 25 || (read_word(value) & 0xffffffff) != 11) return 0;
        length = read_word(value, 8);
        if (length > found->second.size - 25) return 0;
        return value;
    }
    if ((read_word(value) & 0xffffffff) == 11) {
        length = read_word(value, 8);
        return value;
    }
    return 0;
}
static Word aot_string_make(const char* data, Word length) {
    auto pointer = lymar_aot_alloc(24 + length + 1);
    Word header[] = {11, length, length};
    std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
    if (length) std::memcpy(reinterpret_cast<void*>(pointer + 24), data, length);
    *reinterpret_cast<char*>(pointer + 24 + length) = 0;
    return pointer;
}
extern "C" uint64_t lymar_aot_substring(uint64_t value, uint64_t start, uint64_t end) {
    try {
    RuntimeGuard runtime_guard;
    Word length = 0;
    Word str = aot_string_view(value, length);
    if (!str) return aot_string_make("", 0);
    int64_t s = static_cast<int64_t>(aot_str_arg_int(start));
    int64_t e = static_cast<int64_t>(aot_str_arg_int(end));
    if (s < 0 || e > static_cast<int64_t>(length)) { if (e > static_cast<int64_t>(length)) e = static_cast<int64_t>(length); }
    if (s < 0 || s >= e) return aot_string_make("", 0);
    return aot_string_make(reinterpret_cast<const char*>(str + 24) + s, static_cast<Word>(e - s));
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
extern "C" void lymar_aot_str_clear_exclusive(uint64_t value) {
    try {
    if ((value & 7ULL) != 0) return;
    uint64_t ptr = value;
    if (ptr < 65536) return;
    uint32_t type_id = *reinterpret_cast<uint32_t*>(ptr);
    if (type_id != 11) return;
    uint32_t* meta = reinterpret_cast<uint32_t*>(ptr + 4);
    *meta &= ~1u;
    } catch (...) { }
}

extern "C" uint64_t lymar_aot_string_case(uint64_t value, uint64_t upper) {
    try {
    RuntimeGuard runtime_guard;
    Word length = 0;
    Word str = aot_string_view(value, length);
    if (!str) return aot_string_make("", 0);
    auto pointer = lymar_aot_alloc(24 + length + 1);
    Word header[] = {11, length, length};
    std::memcpy(reinterpret_cast<void*>(pointer), header, sizeof(header));
    const char* src = reinterpret_cast<const char*>(str + 24);
    char* dst = reinterpret_cast<char*>(pointer + 24);
    for (Word i = 0; i < length; ++i) {
        char c = src[i];
        if (upper) { if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A'); }
        else       { if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); }
        dst[i] = c;
    }
    dst[length] = 0;
    return pointer;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
extern "C" uint64_t lymar_aot_string_trim(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;
    Word length = 0;
    Word str = aot_string_view(value, length);
    if (!str) return aot_string_make("", 0);
    const char* data = reinterpret_cast<const char*>(str + 24);
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
    Word begin = 0, end = length;
    while (begin < end && is_ws(data[begin])) ++begin;
    while (end > begin && is_ws(data[end - 1])) --end;
    return aot_string_make(data + begin, end - begin);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// input(prompt): print the prompt (if a string), read one line from stdin,
// return it as a fresh string. Mirrors the VM builtin (ops: std::getline).
extern "C" uint64_t lymar_aot_input(uint64_t prompt) {
    try {
    RuntimeGuard runtime_guard;
    Word length = 0;
    Word str = aot_string_view(prompt, length);
    if (str && length) {
        lymar_stdout_write(reinterpret_cast<const char*>(str + 24), length);
    }
    std::string line;
    char chunk[4096];
#if defined(_WIN32)
    HANDLE input_handle = lymar_console_handle(STD_INPUT_HANDLE, GENERIC_READ, "CONIN$");
    if (input_handle && input_handle != INVALID_HANDLE_VALUE) {
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(input_handle, chunk, sizeof(chunk), &got, nullptr) || got == 0) break;
            line.append(chunk, got);
            if (line.find('\n') != std::string::npos) break;
        }
    }
#else
    while (std::fgets(chunk, sizeof(chunk), stdin)) {
        line += chunk;
        if (line.find('\n') != std::string::npos) break;
    }
#endif
    if (!line.empty() && line.back() == '\n') line.pop_back();
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return aot_string_make(line.data(), static_cast<Word>(line.size()));
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
extern "C" uint64_t lymar_aot_list_raw_ptr(uint64_t list_val) {
    try {
        RuntimeGuard guard;
        if (!list_val) return 0;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return 0;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return 0;
        return words[1];
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}

extern "C" uint64_t lymar_aot_list_raw_len(uint64_t list_val) {
    try {
        RuntimeGuard guard;
        if (!list_val) return 0;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return 0;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return 0;
        return words[2];
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}

extern "C" void lymar_aot_list_bulk_fill_i64(uint64_t list_val, uint64_t n_raw, uint64_t seed_raw) {
    try {
        RuntimeGuard guard;
        uint64_t n = n_raw;
        uint64_t seed0 = seed_raw;
        if (!list_val || n == 0) return;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return;
        uint64_t ptr = words[1];
        uint64_t cur_cap = words[3];
        if (n > cur_cap) {
            uint64_t new_data = lymar_aot_alloc(n * sizeof(uint64_t));
            if (new_data) {
                heap().allocations.at(new_data).raw_memory = true;
                heap().allocations.at(new_data).pointer_memory = false;
                words[1] = new_data;
                words[3] = n;
                lymar_aot_edge(list_ptr + 8, new_data);
                ptr = new_data;
            }
        }
        uint64_t* data = reinterpret_cast<uint64_t*>(ptr);
        uint64_t seed = seed0;
        for (uint64_t i = 0; i < n; i++) {
            seed = (seed * 1103515245ULL + 12345ULL) & 0x7fffffffULL;
            data[i] = seed % 1000000ULL;
        }
        words[2] = n;  // set length
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}

extern "C" uint64_t lymar_aot_list_pop(uint64_t list_val) {
    try {
        RuntimeGuard guard;
        if (!list_val) return VAL_NIL;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return VAL_NIL;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return VAL_NIL;
        uint64_t cur_len = words[2];
        if (cur_len == 0 || !words[1]) return VAL_NIL;
        auto* elems = reinterpret_cast<uint64_t*>(words[1]);
        uint64_t popped = elems[cur_len - 1];
        words[2] = cur_len - 1;
        return popped;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return VAL_NIL;
    }
}
extern "C" uint64_t _builtin_list_reserve(uint64_t list_val, uint64_t new_cap) {
    try {
        RuntimeGuard guard;
        if (!list_val) return 0;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return 0;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return 0;
        uint64_t elem_kind = words[0] >> 32;
        mark_list_storage(list_ptr, elem_kind == 0);
        uint64_t cur_cap = words[3];
        if (new_cap > cur_cap) {
            uint64_t old_data = words[1];
            uint64_t cur_len = words[2];
            uint64_t new_data = lymar_aot_alloc(new_cap * sizeof(uint64_t));
            if (new_data) {
                heap().allocations.at(new_data).raw_memory = true;
                heap().allocations.at(new_data).pointer_memory = (elem_kind == 0);
                if (old_data && cur_len > 0) {
                    std::memcpy(reinterpret_cast<void*>(new_data),
                                reinterpret_cast<const void*>(old_data),
                                cur_len * sizeof(uint64_t));
                }
                words[1] = new_data;
                words[3] = new_cap;
                lymar_aot_edge(list_ptr + 8, new_data);
                if (found->second.owner != h.active) {
                    h.promote(new_data, found->second.owner);
                }
                // Re-publish ownership edges for existing heap elements.
                // Only tagged (kind 0) lists store heap references; typed
                // primitive lists hold raw values that are never ownable.
                if (old_data && elem_kind == 0) {
                    auto* old_words = reinterpret_cast<uint64_t*>(old_data);
                    for (uint64_t i = 0; i < cur_len; ++i) {
                        uint64_t elem = old_words[i];
                        if (elem && h.allocations.find(elem & ~7ULL) != h.allocations.end()) {
                            lymar_aot_edge(new_data + i * sizeof(uint64_t), elem);
                        }
                    }
                }
            }
        }
        return 0;
    } catch (...) {
        return 0;
    }
}
extern "C" uint64_t _builtin_list_with_capacity(uint64_t cap) {
    try {
        RuntimeGuard guard;
        uint64_t actual_cap = cap > 0 ? cap : 8;
        uint64_t list_ptr = lymar_aot_alloc(32);
        uint64_t data = lymar_aot_alloc(actual_cap * sizeof(uint64_t));
        heap().allocations.at(data).raw_memory = true;
        heap().allocations.at(data).pointer_memory = true;
        uint64_t* words = reinterpret_cast<uint64_t*>(list_ptr);
        words[0] = 1;
        words[1] = data;
        words[2] = 0;
        words[3] = actual_cap;
        lymar_aot_edge(list_ptr + 8, data);
        return list_ptr;
    } catch (...) {
        return 0;
    }
}
extern "C" void lymar_aot_list_append(uint64_t list_val, uint64_t val) {
    try {
        RuntimeGuard guard;
        if (!list_val) return;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return;
        uint64_t elem_kind = words[0] >> 32;
        mark_list_storage(list_ptr, elem_kind == 0);
        uint64_t len = words[2];
        uint64_t cap = words[3];
        if (len >= cap) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            uint64_t old_data = words[1];
            uint64_t new_data = lymar_aot_alloc(new_cap * sizeof(uint64_t));
            if (!new_data) return;
            heap().allocations.at(new_data).raw_memory = true;
            heap().allocations.at(new_data).pointer_memory = (elem_kind == 0);
            if (old_data && len > 0) {
                std::memcpy(reinterpret_cast<void*>(new_data),
                            reinterpret_cast<const void*>(old_data),
                            len * sizeof(uint64_t));
            }
            words[1] = new_data;
            words[3] = new_cap;
            lymar_aot_edge(list_ptr + 8, new_data);
            if (found->second.owner != h.active) {
                h.promote(new_data, found->second.owner);
            }
            // Re-publish ownership edges for heap elements already in the list,
            // since the backing buffer was replaced during growth.
            if (old_data && elem_kind == 0) {
                auto* old_words = reinterpret_cast<uint64_t*>(old_data);
                for (uint64_t i = 0; i < len; ++i) {
                    uint64_t elem = old_words[i];
                    if (elem && h.allocations.find(elem & ~7ULL) != h.allocations.end()) {
                        lymar_aot_edge(new_data + i * sizeof(uint64_t), elem);
                    }
                }
            }
        }
        auto* data = reinterpret_cast<uint64_t*>(words[1]);
        data[len] = val;
        words[2] = len + 1;
        // Typed primitive lists (kinds 1/2/3) store raw values that can never
        // be heap references, so only untyped (kind 0) lists need an edge.
        // For kind 0, exact-match only: interior pointers (e.g. ffi ptr+N
        // offsets) are address scalars, not ownable object refs — edge() would
        // misread their low tag bits as LmValue tags.
        if (elem_kind == 0 && val && h.allocations.find(val) != h.allocations.end()) {
            lymar_aot_edge(words[1] + len * sizeof(uint64_t), val);
        }
    } catch (...) {
    }
}
// Raw-f64 append for element-kind-3 ([float]/[f64]) lists: stores the IEEE-754
// bit pattern directly and records no ownership edge — a double's bits are
// never a managed reference, and the exact-match heap check in
// lymar_aot_list_append could false-positive on denormal bit patterns.
extern "C" void lymar_aot_list_append_f64(uint64_t list_val, double val) {
    try {
        RuntimeGuard guard;
        if (!list_val) return;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return;
        if ((words[0] >> 32) != 3) {
            // Defensive: the list lost its typed-kind marker (e.g. an erased
            // view created it before ListCreate stamped the kind). Fall back
            // to a boxed tagged append so erased readers still decode it.
            lymar_aot_list_append(list_val, lymar_aot_box_float(val));
            return;
        }
        mark_list_storage(list_ptr, false);
        uint64_t len = words[2];
        uint64_t cap = words[3];
        if (len >= cap) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            uint64_t old_data = words[1];
            uint64_t new_data = lymar_aot_alloc(new_cap * sizeof(uint64_t));
            if (!new_data) return;
            if (old_data && len > 0) {
                std::memcpy(reinterpret_cast<void*>(new_data),
                            reinterpret_cast<const void*>(old_data),
                            len * sizeof(uint64_t));
            }
            words[1] = new_data;
            words[3] = new_cap;
            heap().allocations.at(new_data).raw_memory = true;
            heap().allocations.at(new_data).pointer_memory = false;
            lymar_aot_edge(list_ptr + 8, new_data);
            if (found->second.owner != h.active) {
                h.promote(new_data, found->second.owner);
            }
        }
        auto* data = reinterpret_cast<uint64_t*>(words[1]);
        uint64_t bits;
        std::memcpy(&bits, &val, sizeof(bits));
        data[len] = bits;
        words[2] = len + 1;
    } catch (...) {
    }
}
// Element-storage kind for TYPE_LIST objects, kept in the high 32 bits of the
// header word (low 32 bits hold the object type). 0 = tagged LmValue elements
// (default), 1 = raw int elements, 2 = raw bool elements, 3 = raw IEEE-754
// f64 elements. Typed primitive lists store unboxed scalars; the formatter
// needs this to decode them.
extern "C" void lymar_aot_list_set_element_kind(uint64_t list_val, uint64_t kind) {
    try {
        RuntimeGuard guard;
        if (!list_val) return;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return;
        words[0] = (words[0] & 0xffffffffULL) | ((kind & 0xffffffffULL) << 32);
        mark_list_storage(list_ptr, kind == 0);
    } catch (...) {
    }
}
// Decode a raw stored list element into the canonical tagged LmValue word using
// the header's element-storage kind (high 32 bits of words[0]):
//   0 = elements already tagged LmValue words -> passthrough
//   1 = raw int64 elements -> tag_int
//   2 = raw bool elements (0/1) -> tag_bool
//   3 = raw IEEE-754 f64 elements -> box_float
extern "C" uint64_t lymar_aot_list_elem_decode(uint64_t elem, uint64_t elem_kind) {
    if (elem_kind == 1) return lymar_aot_tag_int(static_cast<int64_t>(elem));
    if (elem_kind == 2) return lymar_aot_tag_bool(elem);
    if (elem_kind == 3) {
        double number;
        std::memcpy(&number, &elem, sizeof(number));
        return lymar_aot_box_float(number);
    }
    return elem;
}
// Encode a tagged LmValue into element-storage form for kind 1/2/3 lists; kind 0
// passes the tagged word through unchanged.
extern "C" uint64_t lymar_aot_list_elem_encode(uint64_t tagged, uint64_t elem_kind) {
    if (elem_kind == 1) return static_cast<uint64_t>(lymar_aot_untag_int(tagged));
    if (elem_kind == 2) return static_cast<uint64_t>(lymar_aot_untag_bool(tagged));
    if (elem_kind == 3) {
        double number = lymar_aot_to_float(tagged);
        uint64_t bits;
        std::memcpy(&bits, &number, sizeof(bits));
        return bits;
    }
    return tagged;
}
// Kind-aware element store for erased-view writes: encodes the tagged value per
// the list's storage kind, stores it, and records an ownership edge only for
// kind-0 (tagged-word) elements that reference a live heap allocation.
extern "C" void lymar_aot_list_elem_store(uint64_t addr, uint64_t tagged, uint64_t elem_kind) {
    try {
        RuntimeGuard guard;
        auto buffer = heap().containing(addr);
        if (buffer != heap().allocations.end()) {
            buffer->second.raw_memory = true;
            buffer->second.pointer_memory = (elem_kind == 0);
        }
        uint64_t stored = lymar_aot_list_elem_encode(tagged, elem_kind);
        *reinterpret_cast<uint64_t*>(addr) = stored;
        if (elem_kind == 0) {
            lymar_aot_edge(addr, stored);
        }
    } catch (...) {
    }
}
// Erased-view append: like lymar_aot_list_append but encodes the tagged value
// into the list's element-storage kind before storing. Typed primitive appends
// keep calling lymar_aot_list_append with already-raw elements.
extern "C" void lymar_aot_list_append_tagged(uint64_t list_val, uint64_t tagged) {
    try {
        RuntimeGuard guard;
        if (!list_val) return;
        uint64_t list_ptr = list_val & ~7ULL;
        auto& h = heap();
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return;
        uint64_t elem_kind = words[0] >> 32;
        mark_list_storage(list_ptr, elem_kind == 0);
        uint64_t len = words[2];
        uint64_t cap = words[3];
        if (len >= cap) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            uint64_t old_data = words[1];
            uint64_t new_data = lymar_aot_alloc(new_cap * sizeof(uint64_t));
            if (!new_data) return;
            heap().allocations.at(new_data).raw_memory = true;
            heap().allocations.at(new_data).pointer_memory = (elem_kind == 0);
            if (old_data && len > 0) {
                std::memcpy(reinterpret_cast<void*>(new_data),
                            reinterpret_cast<const void*>(old_data),
                            len * sizeof(uint64_t));
            }
            words[1] = new_data;
            words[3] = new_cap;
            lymar_aot_edge(list_ptr + 8, new_data);
            if (found->second.owner != h.active) {
                h.promote(new_data, found->second.owner);
            }
            // Re-publish ownership edges for existing heap elements.
            // Only kind-0 (tagged) lists store ownable references.
            if (old_data && elem_kind == 0) {
                auto* old_words = reinterpret_cast<uint64_t*>(old_data);
                for (uint64_t i = 0; i < len; ++i) {
                    uint64_t elem = old_words[i];
                    if (elem && h.allocations.find(elem & ~7ULL) != h.allocations.end()) {
                        lymar_aot_edge(new_data + i * sizeof(uint64_t), elem);
                    }
                }
            }
        }
        auto* data = reinterpret_cast<uint64_t*>(words[1]);
        uint64_t stored = lymar_aot_list_elem_encode(tagged, elem_kind);
        data[len] = stored;
        words[2] = len + 1;
        if (elem_kind == 0 && tagged && h.allocations.find(tagged) != h.allocations.end()) {
            lymar_aot_edge(words[1] + len * sizeof(uint64_t), tagged);
        }
    } catch (...) {
    }
}
extern "C" void lymar_aot_dict_grow(uint64_t dict_ptr) {
    try {
        RuntimeGuard guard;
        if (!dict_ptr) return;
        auto& h = heap();
        auto found = h.allocations.find(dict_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return;
        auto* words = reinterpret_cast<uint64_t*>(dict_ptr);
        uint64_t count = words[0];
        uint64_t cap = words[1];
        if (count < cap) return;

        uint64_t new_cap = cap ? cap * 2 : 8;
        uint64_t old_keys = words[2];
        uint64_t old_vals = words[3];

        uint64_t new_keys = lymar_aot_alloc(new_cap * sizeof(uint64_t));
        uint64_t new_vals = lymar_aot_alloc(new_cap * sizeof(uint64_t));
        if (!new_keys || !new_vals) return;
        heap().allocations.at(new_keys).raw_memory = true;
        heap().allocations.at(new_keys).pointer_memory = true;
        heap().allocations.at(new_vals).raw_memory = true;
        heap().allocations.at(new_vals).pointer_memory = true;

        std::memset(reinterpret_cast<void*>(new_keys), 0, new_cap * sizeof(uint64_t));
        std::memset(reinterpret_cast<void*>(new_vals), 0, new_cap * sizeof(uint64_t));

        if (old_keys && count > 0) {
            std::memcpy(reinterpret_cast<void*>(new_keys),
                        reinterpret_cast<const void*>(old_keys),
                        count * sizeof(uint64_t));
        }
        if (old_vals && count > 0) {
            std::memcpy(reinterpret_cast<void*>(new_vals),
                        reinterpret_cast<const void*>(old_vals),
                        count * sizeof(uint64_t));
        }

        words[1] = new_cap;
        words[2] = new_keys;
        words[3] = new_vals;

        lymar_aot_edge(dict_ptr + 16, new_keys);
        lymar_aot_edge(dict_ptr + 24, new_vals);

        for (uint64_t index = 0; index < count; ++index) {
            // Element words are tagged LmValues; edge derives ownership from
            // the word's own LmValue tag.
            uint64_t k = reinterpret_cast<uint64_t*>(new_keys)[index];
            lymar_aot_edge(new_keys + index * sizeof(uint64_t), k);
            uint64_t v = reinterpret_cast<uint64_t*>(new_vals)[index];
            lymar_aot_edge(new_vals + index * sizeof(uint64_t), v);
        }

        if (found->second.owner != h.active) {
            h.promote(new_keys, found->second.owner);
            h.promote(new_vals, found->second.owner);
        }
    } catch (...) {
    }
}
extern "C" uint64_t _builtin_string_join(uint64_t list_val, uint64_t delim_val) {
    try {
        RuntimeGuard guard;
        auto& h = heap();
        if (!list_val) return 0;
        uint64_t list_ptr = list_val & ~7ULL;
        auto found = h.allocations.find(list_ptr);
        if (found == h.allocations.end() || found->second.size < 32) return 0;
        uint64_t* words = reinterpret_cast<uint64_t*>(list_ptr);
        if ((words[0] & 0xffffffff) != 1) return 0;
        uint64_t data_ptr = words[1];
        uint64_t count = words[2];

        std::string delim_str;
        if (delim_val) {
            const char* d = string_data(delim_val);
            if (d) delim_str = d;
        }

        std::string result;
        for (uint64_t i = 0; i < count; ++i) {
            if (i > 0 && !delim_str.empty()) result += delim_str;
            uint64_t item = read_word(data_ptr, i * 8);
            const char* text = string_data(item);
            if (text) result += text;
        }

        auto object = lymar_aot_alloc(25 + result.size());
        Word header[3] = {11, static_cast<Word>(result.size()), static_cast<Word>(result.size())};
        std::memcpy(reinterpret_cast<void*>(object), header, 24);
        std::memcpy(reinterpret_cast<void*>(object + 24), result.c_str(), result.size() + 1);
        return object;
    } catch (...) {
        return 0;
    }
}
extern "C" uint64_t _builtin_string_from_cstr(uint64_t cstr_val) {
    try {
        RuntimeGuard guard;
        if (!cstr_val) return 0;
        const char* cstr = reinterpret_cast<const char*>(cstr_val);
        size_t len = std::strlen(cstr);
        auto object = lymar_aot_alloc(25 + len);
        Word header[3] = {11, static_cast<Word>(len), static_cast<Word>(len)};
        std::memcpy(reinterpret_cast<void*>(object), header, 24);
        std::memcpy(reinterpret_cast<void*>(object + 24), cstr, len + 1);
        return object;
    } catch (...) {
        return 0;
    }
}
extern "C" uint64_t _builtin_string_to_cstr(uint64_t str_val) {
    if (!str_val) return 0;
    const char* d = string_data(str_val);
    return reinterpret_cast<uint64_t>(d);
}
// LoadConst strings are copied into the current region, just as the VM copies
// managed constants into its tracked heap. Static linker storage is never freed.
uint64_t lymar_aot_copy_constant(uint64_t source, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    auto pointer = lymar_aot_alloc(size);
    std::memcpy(reinterpret_cast<void*>(pointer), reinterpret_cast<const void*>(source), size);
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Share an immutable constant in the root region, caching by source pointer so
// repeated evaluations reuse one tracked allocation instead of copying per use.
uint64_t lymar_aot_share_constant(uint64_t source, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    auto& cache = shared_heap().shared_constants;
    auto it = cache.find(source);
    if (it != cache.end()) return it->second;

    auto saved_active = h.active;
    auto saved_marks = std::move(h.mark_stack);
    h.mark_stack.clear();
    h.active = 0;
    auto pointer = lymar_aot_alloc(size);
    h.active = saved_active;
    h.mark_stack = std::move(saved_marks);
    std::memcpy(reinterpret_cast<void*>(pointer), reinterpret_cast<const void*>(source), size);
    cache[source] = pointer;
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_free(uint64_t pointer) {
    try {
    RuntimeGuard runtime_guard;
    if (pointer && pointer != 2 && heap().allocations.count(pointer)) heap().release(pointer);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
// Monotonic clock in nanoseconds, matching the VM's clock() builtin epoch
// (steady_clock). The Fyra time.monotonic capability emits a bare
// clock_gettime syscall with no clk_id/timespec arguments and returns
// -EINVAL, so AOT programs route here and scale to seconds in IR.
extern "C" uint64_t lymar_aot_clock_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
// ---------------------------------------------------------------------------
// LmValue boundary tagging (Option 2)
// Managed-memory slots hold self-describing tagged words: SMI ints (v<<3)|1,
// immediates (VAL_NIL/VAL_FALSE/VAL_TRUE), and TAG_PTR heap pointers. There
// is no kind sidecar: consumers decode `word & 7` directly.
// ---------------------------------------------------------------------------
static Word tag_int_word(Word value) {
    return lymar_aot_tag_int(static_cast<int64_t>(value));
}
// Decode a managed-slot word for a typed (raw-domain) consumer: SMI -> int,
// immediates -> 1/0, heap number/foreign-pointer boxes -> payload, everything
// else passes through as the tagged word itself.
extern "C" uint64_t lymar_aot_untag_at(uint64_t word) {
    try {
    RuntimeGuard runtime_guard;

    Word tag = word & TAG_MASK;
    if (tag == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(word) >> 3);
    if (word == VAL_TRUE) return 1;
    if (word == VAL_FALSE || word == VAL_NIL || word == 0) return 0;
    if (tag == TAG_PTR && word > 4096 && heap().allocations.count(word)) {
        Word type = read_word(word) & 0xffffffff;
        if (type == 5 || type == 13) return read_word(word, 8);
    }
    return word;

    } catch (...) { return word; }
}
static void lymar_aot_edge_slow(uint64_t address, uint64_t child);
// Fast path: no C++ try/catch and no RuntimeGuard on the single-threaded path.
// It handles only operations that cannot allocate or throw: edges with a
// non-pointer child (SMI, nil, bool, ...) and updates of an existing pointer
// edge whose container owner equals the active region and the child owner.
// Everything else re-runs in the slow path, which keeps the full exception
// and locking behavior.
void lymar_aot_edge(uint64_t address, uint64_t child) {
    if (child == 0) return;
    if (runtime_needs_lock()) { lymar_aot_edge_slow(address, child); return; }

    auto& h = heap();

    // Fast classification: only TAG_PTR words > 4096 can be live heap allocations.
    auto ptr_it = h.allocations.end();
    if ((child & TAG_MASK) == TAG_PTR && child > 4096) {
        ptr_it = h.allocations.find(child);
    }
    const Word ptr = (ptr_it != h.allocations.end()) ? child : 0;

    auto container = h.containing(address);
    if (container == h.allocations.end()) return;

    const auto offset = address - container->first;
    auto& alloc = container->second;
    if (!alloc.raw_memory) {
        const uint64_t tag = child & TAG_MASK;
        const bool fast_valid = (tag == TAG_INT) || (tag == TAG_PTR) ||
            (child == VAL_NIL || child == VAL_FALSE || child == VAL_TRUE);
        if (!fast_valid) { lymar_aot_edge_slow(address, child); return; }
    }

    auto& edges = alloc.edges;
    if (ptr) {
        auto edge_it = edges.find(offset);
        if (edge_it == edges.end()) { lymar_aot_edge_slow(address, child); return; }
        if (alloc.owner != h.active || ptr_it->second.owner != alloc.owner) {
            lymar_aot_edge_slow(address, child);
            return;
        }
        edge_it->second = ptr;
    } else if (!edges.empty()) {
        auto edge_it = edges.find(offset);
        if (edge_it != edges.end()) {
            edges.erase(edge_it);
        }
    }
}
static void lymar_aot_edge_slow(uint64_t address, uint64_t child) {
    try {
    if (child == 0) return;
    RuntimeGuard runtime_guard;

    auto& h = heap();

    // Fast classification: only TAG_PTR words > 4096 can be live heap allocations.
    auto ptr_it = h.allocations.end();
    if ((child & TAG_MASK) == TAG_PTR && child > 4096) {
        ptr_it = h.allocations.find(child);
    }
    const Word ptr = (ptr_it != h.allocations.end()) ? child : 0;

    auto container = h.containing(address);
    if (container == h.allocations.end()) return;

    const auto offset = address - container->first;
    if (!container->second.raw_memory) {
        const uint64_t tag = child & TAG_MASK;
        const bool fast_valid = (tag == TAG_INT) || (tag == TAG_PTR) ||
            (child == VAL_NIL || child == VAL_FALSE || child == VAL_TRUE);
        if (!fast_valid) {
            uint64_t w0 = container->second.dictionary ? 0 : (read_word(container->first) & 0xffffffff);
            bool is_header_field = (offset == 0) ||
                (w0 == 1 && (offset == 16 || offset == 24)) || // List len, cap
                (w0 == 3 && (offset == 16 || offset == 24)) || // Tuple len, cap
                (w0 == 15 && offset == 24) ||                  // Frame field count
                (w0 == 11 && (offset == 8 || offset == 16)) || // String len, hash
                (container->second.dictionary && (offset == 0 || offset == 8)) || // Dict count, cap
                (container->second.size == 32 && w0 == 0x4C594D41524F4B21LL && (offset == 8 || offset == 24)) || // Ok/Err box tag and kind
                (container->second.size == 32 && w0 == 0x454E554D && offset == 8); // Enum ordinal tag (payload/vname stay edged)
            if (!is_header_field) {
                std::fprintf(stderr, "[TAG ASSERTION FAILED] lymar_aot_edge: addr=0x%llx (base=0x%llx size=%llu off=%llu w0=%llu) child=0x%llx (tag=%llu)\n",
                    (unsigned long long)address, (unsigned long long)container->first, (unsigned long long)container->second.size, (unsigned long long)offset, (unsigned long long)w0,
                    (unsigned long long)child, (unsigned long long)tag);
                std::fflush(stderr);
                std::abort();
            }
        }
    }

    auto& edges = container->second.edges;
    if (ptr) {
        auto edge_it = edges.find(offset);
        if (edge_it != edges.end()) edge_it->second = ptr;
        else edges.emplace(offset, ptr);
        if (container->second.owner != h.active) {
            h.dirty_containers.insert(container->first);
        }
        // Skip promotion when the child is already in the container's region.
        if (ptr_it->second.owner != container->second.owner)
            h.promote_found(ptr_it, container->second.owner);
    } else if (!edges.empty()) {
        edges.erase(offset);
    }

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_pin(uint64_t address, uint64_t child) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    // Lightweight keep-alive only: promote the child (if it is a managed
    // allocation) into the current region. No ownership graph, barrier, or
    // edge bookkeeping is performed. Used for non-escaping local (slot_*)
    // stores so managed handles stay alive across recursive frames without
    // the graph/barrier overhead of a full edge.
    // Only pin slot values into the permanent region for global slots.
    // Pinning every slot store to region 0 kept frame locals alive forever
    // and leaked across calls/iterations.
    Word ptr = is_heap_word(child) ? child : 0;
    if (ptr && h.active == 0) h.promote(ptr, 0);
    (void)address;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
// Raw access is explicitly unsafe in source. Preserve external/FFI addresses;
// use memcpy so valid byte-addressed unaligned accesses do not acquire C++ UB.
// Raw bytes do not transfer pointee ownership; managed stores publish edges separately.
uint64_t lymar_aot_channel_length(uint64_t value) {
    try {
    RuntimeGuard runtime_guard;

    if (lymar_aot_is_nil(value) || !is_heap_word(value)) return 0;
    auto& h = heap();
    auto found = h.allocations.find(value);
    if (found == h.allocations.end() || found->second.size < 32 || (read_word(value) & 0xffffffff) != 1)
        return 0; // A non-queue task value is a single invocation, not an iterator.
    return read_word(value, 16);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Decode a tagged word to a raw address for unsafe memory access. Heap
// objects pass through (their address is the pointer); foreign-pointer and
// boxed-integer wrappers yield their payload; SMI/immediate words decode to
// their integer value; anything else is already a raw address.
static uint64_t raw_address(uint64_t value) {
    // Booleans are not pointer integers in the VM (value_to_ptr returns
    // nullptr), so treat VAL_TRUE like other non-pointer immediates.
    if (value == VAL_NIL || value == VAL_FALSE || value == VAL_TRUE || value == 0) return 0;
    Word tag = value & TAG_MASK;
    if (tag == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(value) >> 3);
    if (tag == TAG_PTR && value > 4096) {
        auto found = heap().allocations.find(value);
        if (found != heap().allocations.end() && !found->second.raw_memory &&
            !found->second.dictionary && found->second.size >= 16) {
            Word type = read_word(value) & 0xffffffff;
            if (type == 13 || type == 5) return read_word(value, 8);
        }
    }
    return value;
}
uint64_t lymar_aot_memory_load(uint64_t pointer, uint64_t element) {
    try {
    RuntimeGuard runtime_guard;

    pointer = raw_address(pointer);
    if (element > 10) throw std::runtime_error("Invalid raw memory element kind");
    if (!pointer) return lymar_aot_nil();
    const auto* address = reinterpret_cast<const void*>(pointer);
    switch (element) {
#define LM_RAW_LOAD(ID, TYPE) case ID: { TYPE value; std::memcpy(&value, address, sizeof(value)); return tag_int_word(static_cast<int64_t>(value)); }
        LM_RAW_LOAD(0, int8_t) LM_RAW_LOAD(1, uint8_t)
        LM_RAW_LOAD(2, int16_t) LM_RAW_LOAD(3, uint16_t)
        LM_RAW_LOAD(4, int32_t) LM_RAW_LOAD(5, uint32_t)
        LM_RAW_LOAD(6, int64_t) LM_RAW_LOAD(7, uint64_t)
#undef LM_RAW_LOAD
        case 8: { float value; std::memcpy(&value, address, sizeof(value)); return lymar_aot_box_float(value); }
        case 9: { double value; std::memcpy(&value, address, sizeof(value)); return lymar_aot_box_float(value); }
        case 10: { Word value; std::memcpy(&value, address, sizeof(value)); return value; }
    }
    throw std::runtime_error("Invalid raw memory element kind");

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
// Raw stores use the VM's physical numeric conversion, not string parsing or
// arbitrary object-header heuristics. Raw buffers may themselves begin with 9.
static double raw_numeric_value(uint64_t value) {
    Word tag = value & TAG_MASK;
    if (tag == TAG_INT) return static_cast<double>(static_cast<int64_t>(value) >> 3);
    if (value == VAL_TRUE) return 1.0;
    if (value == VAL_FALSE || value == VAL_NIL || value == 0) return 0.0;
    if (tag == TAG_IMMEDIATE) return 0.0;
    auto found = heap().allocations.find(value);
    if (found != heap().allocations.end() && !found->second.raw_memory && found->second.size >= 16) {
        auto type = read_word(value) & 0xffffffff;
        if (type == 9) {
            double result; std::memcpy(&result, reinterpret_cast<void*>(value + 8), sizeof(result));
            return result;
        }
        // Known managed non-numeric heap objects (strings, lists, frames,
        // dicts, tuples) convert to zero like the VM, not to their address.
        if (type != 5 && type != 6 && type != 7 && type != 8 && type != 13) return 0.0;
    }
    if (auto integer = integer_number(value)) return static_cast<double>(*integer);
    // Non-numeric words carry raw bits: foreign pointers, module constants and
    // fnptr/pubptr aliases. Store the address/scalar, not zero.
    return static_cast<double>(static_cast<int64_t>(value));
}
static uint64_t raw_integer_value(uint64_t value) {
    Word tag = value & TAG_MASK;
    if (tag == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(value) >> 3);
    if (value == VAL_TRUE) return 1;
    if (value == VAL_FALSE || value == VAL_NIL || value == 0) return 0;
    if (tag == TAG_IMMEDIATE) return 0;
    auto found = heap().allocations.find(value);
    if (found != heap().allocations.end() && !found->second.raw_memory && found->second.size >= 16) {
        auto type = read_word(value) & 0xffffffff;
        if (type == 5 || type == 6 || type == 13) return read_word(value, 8);
        if (type == 9) return static_cast<uint64_t>(LM::Memory::truncate_i64(raw_numeric_value(value)));
        if (type != 7 && type != 8) return 0;
    }
    if (auto integer = integer_number(value)) return static_cast<Word>(*integer);
    return value;
}
uint64_t lymar_aot_raw_alloc(uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    size = raw_integer_value(size);
    if (static_cast<int64_t>(size) < 0) return lymar_aot_nil();
    auto pointer = lymar_aot_alloc(size);
    heap().allocations.at(pointer).raw_memory = true;
    // ffi.alloc mirrors malloc: lifetime is explicit (ffi.free) or process
    // exit. Region-scoping is unsafe here — pubptr/fnptr are int aliases, so
    // no GC edge can ever promote a raw buffer out of its creating region,
    // and region cleanup frees it while raw pointers derived from it are
    // still live (control blocks, WNDCLASSEX structs, callback scratch).
    heap().promote(pointer, 0);
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_raw_free(uint64_t pointer) {
    try {
    RuntimeGuard runtime_guard;

    pointer = raw_address(pointer);
    auto found = heap().allocations.find(pointer);
    if (found != heap().allocations.end() && found->second.raw_memory) heap().release(pointer);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_memory_store(uint64_t pointer, uint64_t value, uint64_t element) {
    try {
    RuntimeGuard runtime_guard;

    pointer = raw_address(pointer);
    if (element > 10) throw std::runtime_error("Invalid raw memory element kind");
    if (!pointer) return;
    auto* address = reinterpret_cast<void*>(pointer);
    const Word integer = element < 8 ? raw_integer_value(value) : value;
    // Pointer stores must persist the raw address, not the tag-13 wrapper
    // object: ffi.fnptr/pubptr values are heap boxes whose payload (offset 8)
    // is the real pointer. Storing the wrapper address hands consumers (e.g. a
    // WNDCLASSEX.lpfnWndProc consumed by CreateWindowExA) a heap pointer that
    // faults when called.
    Word pointer_value = raw_integer_value(value);
    if (element == 10 && pointer_value > 4096) {
        // pubptr/fnptr are int aliases, so an int-held tag-13 box address can
        // arrive SMI-tagged (tag_word) or raw. raw_integer_value decodes the
        // SMI back to the box address; unwrap one more level to the payload.
        auto wrapped = heap().allocations.find(pointer_value);
        if (wrapped != heap().allocations.end() && !wrapped->second.raw_memory &&
            wrapped->second.size >= 16 && read_word(pointer_value) == 13)
            pointer_value = read_word(pointer_value, 8);
    }
    size_t width = 0;
    switch (element) {
#define LM_RAW_STORE(ID, TYPE, VALUE) case ID: { TYPE stored = static_cast<TYPE>(VALUE); width = sizeof(stored); std::memcpy(address, &stored, width); break; }
        LM_RAW_STORE(0, int8_t, integer) LM_RAW_STORE(1, uint8_t, integer)
        LM_RAW_STORE(2, int16_t, integer) LM_RAW_STORE(3, uint16_t, integer)
        LM_RAW_STORE(4, int32_t, integer) LM_RAW_STORE(5, uint32_t, integer)
        LM_RAW_STORE(6, int64_t, integer) LM_RAW_STORE(7, uint64_t, integer)
        LM_RAW_STORE(8, float, raw_numeric_value(value))
        LM_RAW_STORE(9, double, raw_numeric_value(value))
        LM_RAW_STORE(10, Word, (value != VAL_NIL && value != 0 && value != VAL_FALSE) ? pointer_value : 0)
#undef LM_RAW_STORE
    }
    auto& h = heap();
    auto owner = h.containing(pointer);
    if (owner != h.allocations.end()) {
        auto start = pointer - owner->first;
        for (size_t offset = start >= sizeof(Word) - 1 ? start - (sizeof(Word) - 1) : 0;
             offset <= start || offset - start < width; ++offset) {
            owner->second.edges.erase(offset);
            if (offset == SIZE_MAX) break;
        }
    }
    // Physical raw-pointer bytes do not acquire ownership. The VM does not
    // promote pointees on MemoryStore; canonical managed stores publish edges
    // separately through lymar_aot_edge. Preserve destructor scope/order.

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_global_edge(uint64_t address, uint64_t child) {
    try {
    RuntimeGuard runtime_guard;

    // Global slots hold tagged LmValue words; only live heap allocations
    // create ownership edges (promoted into the permanent region 0).
    if (is_heap_word(child)) heap().promote(child, 0);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_copy(uint64_t destination, uint64_t source, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    std::memmove(reinterpret_cast<void*>(destination), reinterpret_cast<void*>(source), size);
    auto dst = h.containing(destination);
    if (dst != h.allocations.end()) {
        auto start = destination - dst->first;
        std::erase_if(dst->second.edges, [&](auto edge) { return edge.first >= start ? edge.first - start < size : start - edge.first < sizeof(Word); });
        // Re-publish ownership for every tagged heap word now in the
        // destination range. Managed copies are word-aligned.
        if ((destination & (sizeof(Word) - 1)) == 0 && size % sizeof(Word) == 0) {
            for (Word offset = 0; offset + sizeof(Word) <= size; offset += sizeof(Word)) {
                Word word = read_word(destination + offset);
                if (is_heap_word(word)) {
                    dst->second.edges[start + offset] = word;
                    h.dirty_containers.insert(dst->first);
                    h.promote(word, dst->second.owner);
                }
            }
        }
    }

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_raw_copy(uint64_t destination, uint64_t source, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    if (!destination || !source || static_cast<int64_t>(size) <= 0) return;
    auto& h = heap();
    // Raw byte copies carry no ownership contract. Managed aggregate copies
    // use lymar_aot_copy and explicitly preserve their edges instead.
    auto owner = h.containing(destination);
    if (owner != h.allocations.end()) {
        auto start = destination - owner->first;
        std::erase_if(owner->second.edges, [&](auto entry) {
            return entry.first >= start ? entry.first - start < size : start - entry.first < sizeof(Word);
        });
    }
    std::memmove(reinterpret_cast<void*>(destination), reinterpret_cast<void*>(source), size);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_raw_fill(uint64_t destination, uint64_t value, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    if (!destination || static_cast<int64_t>(size) <= 0) return;
    auto& h = heap();
    // Invalidate overlapping edges; byte filling must not retain a
    // pointer edge whose bytes have been replaced by unrelated data.
    auto owner = h.containing(destination);
    if (owner != h.allocations.end()) {
        auto start = destination - owner->first;
        std::erase_if(owner->second.edges, [&](auto entry) {
            return entry.first >= start ? entry.first - start < size : start - entry.first < sizeof(Word);
        });
    }
    std::memset(reinterpret_cast<void*>(destination), static_cast<unsigned char>(value), size);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_raw_compare(uint64_t left, uint64_t right, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    if (!left || !right || static_cast<int64_t>(size) <= 0) return 0;
    return static_cast<int64_t>(std::memcmp(reinterpret_cast<void*>(left), reinterpret_cast<void*>(right), size));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_resize(uint64_t pointer, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    if (!pointer) return lymar_aot_alloc(size);
    if (!size) { lymar_aot_free(pointer); return 0; }
    auto& h = heap();
    auto original = h.allocations.at(pointer);
    auto replacement = lymar_aot_alloc(size);
    auto& allocation = h.allocations.at(replacement);
    h.regions.at(allocation.owner).members.erase(replacement);
    allocation.owner = original.owner;
    h.regions.at(allocation.owner).members.insert(replacement);
    allocation.finalizer = original.finalizer;
    allocation.float_box = original.float_box;
    allocation.raw_memory = original.raw_memory;
    lymar_aot_copy(replacement, pointer, std::min(size, Word(original.size)));
    lymar_aot_free(pointer);
    return replacement;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
uint64_t lymar_aot_raw_resize(uint64_t pointer, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    pointer = raw_address(pointer);
    size = raw_integer_value(size);
    if (static_cast<int64_t>(size) < 0) return lymar_aot_nil();
    if (!pointer) return lymar_aot_raw_alloc(size);
    auto found = heap().allocations.find(pointer);
    if (found == heap().allocations.end() || !found->second.raw_memory) return lymar_aot_nil();
    if (!size) { heap().release(pointer); return lymar_aot_nil(); }
    return lymar_aot_resize(pointer, size);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_raw_copy_checked(uint64_t destination, uint64_t source, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    lymar_aot_raw_copy(raw_address(destination), raw_address(source), raw_integer_value(size));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_raw_fill_checked(uint64_t destination, uint64_t value, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    lymar_aot_raw_fill(raw_address(destination), raw_integer_value(value), raw_integer_value(size));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
uint64_t lymar_aot_raw_compare_checked(uint64_t left, uint64_t right, uint64_t size) {
    try {
    RuntimeGuard runtime_guard;

    return lymar_aot_raw_compare(raw_address(left), raw_address(right), raw_integer_value(size));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_set_finalizer(uint64_t pointer, void (*callback)(uint64_t)) {
    try {
    RuntimeGuard runtime_guard;

    heap().allocations.at(pointer).finalizer = callback;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
void lymar_aot_finalize(uint64_t pointer) {
    try {
    RuntimeGuard runtime_guard;
 heap().finalize(pointer);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
#if !defined(__wasi__)
void* NativeGraphicsAccess::list(Value value) {
    auto& allocations=heap().allocations;auto found=allocations.find(value.word);
    if(value.kind!=object_kind || found==allocations.end() || found->second.raw_memory ||
       found->second.dictionary || found->second.size<32 || (read_word(value.word)&0xffffffff)!=1) return nullptr;
    lymar_aot_ffi_list_size(value.word);
    return reinterpret_cast<void*>(value.word);
}
const char* NativeGraphicsAccess::string(Value value) {
    return value.kind==object_kind?string_data(value.word):nullptr;
}
NativeGraphicsAccess::List* NativeGraphicsAccess::new_list() {
    auto pointer=lymar_aot_alloc(32),data=lymar_aot_alloc(32);
    Word header[4]={1,data,0,4};std::memcpy(reinterpret_cast<void*>(pointer),header,32);
    lymar_aot_edge(pointer+8,data);
    return reinterpret_cast<List*>(pointer);
}
void NativeGraphicsAccess::append(List* list,Value value) {
    auto pointer=reinterpret_cast<Word>(list),count=lymar_aot_ffi_list_size(pointer);
    auto data=read_word(pointer,8),capacity=read_word(pointer,24);
    if(count==capacity) {
        if(capacity>UINT64_MAX/16) throw std::runtime_error("Graphics event list capacity overflow");
        auto next=std::max<Word>(4,capacity*2),replacement=lymar_aot_alloc(next*8);
        for(Word index=0;index<count;++index) {
            auto item=lymar_aot_ffi_list_item(pointer,index);
            std::memcpy(reinterpret_cast<void*>(replacement+index*8),&item,8);
            lymar_aot_edge(replacement+index*8,item);
        }
        std::memcpy(reinterpret_cast<void*>(pointer+8),&replacement,8);
        std::memcpy(reinterpret_cast<void*>(pointer+24),&next,8);
        lymar_aot_edge(pointer+8,replacement);
        lymar_aot_free(data);data=replacement;
    }
    // Fold the legacy (word,kind) pair into a self-describing LmValue word.
    Word tagged = value.word;
    if (value.kind == boolean_kind) tagged = value.word ? VAL_TRUE : VAL_FALSE;
    else if (value.kind == 0) tagged = tag_int_word(static_cast<int64_t>(value.word));
    std::memcpy(reinterpret_cast<void*>(data+count*8),&tagged,8);
    lymar_aot_edge(data+count*8,tagged);
    ++count;std::memcpy(reinterpret_cast<void*>(pointer+16),&count,8);
}
#endif
static bool aot_socket_valid(SocketHandle fd) { return fd >= 0; }
static void aot_set_nonblocking(SocketHandle fd) {
#if defined(_WIN32)
    u_long enabled = 1;
    ::ioctlsocket(fd, FIONBIO, &enabled);
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

uint64_t lymar_aot_resource_create(uint64_t type, uint64_t args_word) {
    try {
    RuntimeGuard runtime_guard;

    if (type == 9) return 0; // stdout
    if (type == 10) return 1; // stderr
    if(type==16) {auto& f=files();auto id=f.next++;f.hashes.try_emplace(id);return id;}
    if(type==11) {auto& f=files();auto id=f.next++;f.mems.emplace(id, std::make_pair(nullptr, size_t(0)));return id;}
    // OS (18), PROCESS (4), REACTOR (19) and STRIP_ARENA (20) are service
    // handles; their per-handle state is kept in the shared files tables.
    if(type==18||type==4||type==19||type==20) {auto& f=files();auto id=f.next++;f.services.emplace(id,type);return id;}
    // SOCKET (1) and UDP_SOCKET (14) - create or adopt socket handles.
    // Mirror the VM: a non-negative fd argument adopts an existing descriptor
    // (used after OP_ACCEPT returns a raw client fd).
    if(type==1 || type==14) {
#if defined(_WIN32)
        // Ensure Winsock is initialized (for first socket creation)
        static bool winsock_initialized = false;
        if (!winsock_initialized) {
            WSADATA wsaData;
            WSAStartup(MAKEWORD(2,2), &wsaData);
            winsock_initialized = true;
        }
#endif
        int64_t requested_fd = -1;
        if (is_heap_word(args_word) && (read_word(args_word) & 0xffffffff) == 1) {
            auto data = read_word(args_word, 8), size = read_word(args_word, 16);
            auto elem_kind = read_word(args_word) >> 32;
            if (size > 0) {
                auto first = lymar_aot_list_elem_decode(read_word(data), elem_kind);
                auto value = integer_number(first);
                if (value) requested_fd = static_cast<int64_t>(*value);
            }
        } else if (auto value = integer_number(args_word)) {
            requested_fd = static_cast<int64_t>(*value);
        }
        auto& f=files();auto id=f.next++;
        SocketHandle sock = (SocketHandle)(type==1 && requested_fd >= 0 ? requested_fd
            : (SocketHandle)::socket(AF_INET, type==1 ? SOCK_STREAM : SOCK_DGRAM, 0));
        if (sock < 0) {
            return 0;  // Failed to create socket
        }
        // Set socket options for a freshly created socket resource (type 1).
        if (type == 1 && requested_fd < 0) {
            int opt = 1;
#if defined(_WIN32)
            ::setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&opt, sizeof(opt));
#else
            ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif
        }
        f.sockets.emplace(id, sock);
        return id;
    }
#if !defined(__wasi__)
    if(type==17) {
        // aot_gfx_create is weak: absent (NULL) when the graphics archive
        // member was not linked, which is the case for console-only builds.
        // Route the call through a pointer so the only relocation against the
        // weak symbol is the address load (resolves to 0), never a PC32 call.
        auto* create = aot_gfx_create;
        if(!create) throw std::runtime_error("Standalone resource type is not implemented: 17");
        auto& f=files();auto id=f.next++;f.graphics.emplace(id,std::unique_ptr<GraphicsBase>(create()));return id;
    }
#endif
    if (type != 0) throw std::runtime_error("Standalone resource type is not implemented: " + std::to_string(type));
    auto& f = files();
    auto id = f.next++;
    f.handles.emplace(id, nullptr);
    return id;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_resource_destroy(uint64_t id) {
    try {
    RuntimeGuard runtime_guard;

    auto& f = files();
    if(f.hashes.erase(id)) return;
    if(f.services.erase(id)) return;
    // Close and remove socket handle
    auto sock_it = f.sockets.find(id);
    if(sock_it != f.sockets.end()) {
        if(sock_it->second >= 0) {
#if defined(_WIN32)
            closesocket(sock_it->second);
#else
            close(sock_it->second);
#endif
        }
        f.sockets.erase(sock_it);
        return;
    }
    if(auto mem=f.mems.find(id);mem!=f.mems.end()) { if(mem->second.first) std::free(mem->second.first); f.mems.erase(mem); return; }
#if !defined(__wasi__)
    if(f.graphics.erase(id)) return;
#endif
    auto found = f.handles.find(id);
    if (found == f.handles.end()) return;
    if (found->second) std::fclose(found->second);
    f.handles.erase(found);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}
// ABI helper for the Fyra capability lowering of resource ops 30-34. The
// builder packs the ResourceCall tail registers into the same (count,
// arguments) array lymar_aot_resource_call receives, then asks for the Nth
// flattened argument as a NUL-terminated C string. Flattening mirrors the
// runtime dispatch exactly: a list entry contributes its elements in order,
// any other non-nil entry contributes itself. Returns 0 when the argument is
// absent or is not a string object, so capability calls degrade to a clean
// failure instead of dereferencing a non-pointer word.
extern "C" uint64_t lymar_aot_resource_str_arg(uint64_t arguments, uint64_t count, uint64_t index) {
    try {
    RuntimeGuard runtime_guard;

    static const char empty[] = "";
    uint64_t seen = 0;
    for (uint64_t n = 0; n < count; ++n) {
        auto value = read_word(arguments, n * 8);
        if (value > 4096 && (value & TAG_MASK) == TAG_PTR && (read_word(value) & 0xffffffff) == 1) {
            auto data = read_word(value, 8), size = read_word(value, 16);
            auto elem_kind = read_word(value) >> 32;
            for (uint64_t i = 0; i < size; ++i) {
                if (seen++ != index) continue;
                auto elem = lymar_aot_list_elem_decode(read_word(data, i * 8), elem_kind);
                if (auto* text = string_data(elem)) return reinterpret_cast<uint64_t>(text);
                return reinterpret_cast<uint64_t>(empty);
            }
        } else if (value != 0 && value != VAL_NIL && value != 2) {
            if (seen++ == index) {
                if (auto* text = string_data(value)) return reinterpret_cast<uint64_t>(text);
                return reinterpret_cast<uint64_t>(empty);
            }
        }
    }
    return reinterpret_cast<uint64_t>(empty);

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        static const char empty[] = "";
        return reinterpret_cast<uint64_t>(empty);
    }
}
uint64_t lymar_aot_resource_call(uint64_t id, uint64_t operation, uint64_t count, uint64_t arguments) {
    try {
    RuntimeGuard runtime_guard;

    constexpr Word nil = 2;
    auto& h = heap();
    // Derive the legacy kind classification from the LmValue tag itself so the
    // graphics Value ABI (word+kind pairs) keeps working without a sidecar.
    auto derive_kind = [](Word w) -> Word {
        Word t = w & TAG_MASK;
        if (t == TAG_PTR && w > 4096 && heap().allocations.count(w)) return object_kind;
        if (t == TAG_INT) return object_kind;
        if (w == VAL_TRUE || w == VAL_FALSE) return boolean_kind;
        if (w == VAL_NIL || w == 0) return object_kind;
        return 0;
    };
    std::vector<Word> args;
    std::vector<Word> pointers;
    for (Word n = 0; n < count; ++n) {
        auto value = read_word(arguments, n * 8);
        Word pointer = derive_kind(value);
        if (is_heap_word(value) && (read_word(value) & 0xffffffff) == 1) {
            auto data = read_word(value, 8), size = read_word(value, 16);
            auto elem_kind = read_word(value) >> 32;
            for (Word i = 0; i < size; ++i) {
                auto element = lymar_aot_list_elem_decode(read_word(data, i * 8), elem_kind);
                args.push_back(element);
                pointers.push_back(derive_kind(element));
            }
        } else if (!lymar_aot_is_nil(value)) { args.push_back(value); pointers.push_back(pointer); }
    }
    auto arg_string = [&](size_t n) { auto* s = n < args.size() ? string_data(args[n]) : nullptr; return s ? s : ""; };
    auto& f = files();
    auto service = f.services.find(id);
    if (service != f.services.end()) {
        // Shares LM::Runtime::OS with the RegisterVM resource handlers, so both
        // backends report identical values for the same operation.
        namespace os = LM::Runtime::OS;
        auto truth=[&](bool yes) {return yes?VAL_TRUE:VAL_FALSE;};
        auto number=[&](int64_t value) {return tag_int_word(value);};
        auto string_object=[&](const std::string& bytes) {
            auto object=lymar_aot_alloc(25+bytes.size());
            Word header[3]={11,bytes.size(),bytes.size()};
            std::memcpy(reinterpret_cast<void*>(object),header,24);
            std::memcpy(reinterpret_cast<void*>(object+24),bytes.c_str(),bytes.size()+1);
            return object;
        };
        auto text=[&](const std::string& bytes) {return string_object(bytes);};
        auto absent=[&]() {return nil;};
        auto strings=[&](const std::vector<std::string>& items) {
            // Same [str] layout the graphics event list uses: a 32-byte header
            // of {TYPE_LIST, data, count, capacity} plus the element slots.
            auto pointer=lymar_aot_alloc(32);
            auto capacity=std::max<Word>(1,items.size());
            auto data=lymar_aot_alloc(capacity*8);
            Word header[4]={1,data,0,capacity};
            std::memcpy(reinterpret_cast<void*>(pointer),header,32);
            lymar_aot_edge(pointer+8,data);
            for (const auto& item : items) {
                auto object=string_object(item);
                // Elements are written back through the header: an allocation
                // above can relocate the payload, so no cached address is reused.
                auto slot_data=read_word(pointer,8);
                auto count=read_word(pointer,16);
                if (count>=capacity) break;
                std::memcpy(reinterpret_cast<void*>(slot_data+count*8),&object,8);
                lymar_aot_edge(slot_data+count*8,object);
                ++count;
                std::memcpy(reinterpret_cast<void*>(pointer+16),&count,8);
            }
            return pointer;
        };
        auto arg_text=[&](size_t n) { return n < args.size() && pointers[n] == object_kind ? std::string(arg_string(n)) : std::string(); };
        if (service->second == 18) {  // ResourceType::OS
            if (operation == 49) {  // ENV_GET
                auto key = arg_text(0);
                std::string value;
                if (key.empty() || !os::env_lookup(key, value)) return absent();
                return text(value);
            }
            if (operation == 50) {  // ENV_SET
                auto key = arg_text(0), value = arg_text(1);
                return truth(!key.empty() && os::env_set(key, value));
            }
            if (operation == 51) {  // ENV_UNSET
                auto key = arg_text(0);
                return truth(!key.empty() && os::env_unset(key));
            }
            if (operation == 52) return strings(os::env_list());  // ENV_LIST
            if (operation == 53) { auto path=os::cwd(); return path.empty()?absent():text(path); }  // CWD
            if (operation == 54) return truth(!arg_text(0).empty() && os::chdir_to(arg_text(0)));  // CHDIR
            if (operation == 55) return text(os::home_dir());  // HOME_DIR
            if (operation == 56) return text(os::temp_dir());  // TEMP_DIR
            if (operation == 57) return text(os::exe_path());  // EXE_PATH
            if (operation == 58) return text(os::os_name());  // OS_NAME
            if (operation == 59) return text(os::arch());  // ARCH
            if (operation == 60) return text(os::hostname());  // HOSTNAME
            if (operation == 61) return number(os::num_cpu());  // NUM_CPU
            return absent();
        }
        if (service->second == 19) {  // ResourceType::REACTOR
            auto arg_int = [&](size_t n) -> int64_t {
                if (n >= args.size()) return -1;
                auto value = integer_number(args[n]);
                return value ? static_cast<int64_t>(*value) : -1;
            };
            if (operation == 75) {  // REACTOR_REGISTER
                if (args.size() < 3) return truth(false);
                auto resource_id = arg_int(0), fd = arg_int(1), mask = arg_int(2);
                if (resource_id <= 0 || fd < 0 || mask <= 0 || (mask & ~3) != 0) return truth(false);
                f.reactors[id][static_cast<Word>(resource_id)] = {static_cast<int>(fd), static_cast<int>(mask)};
                return truth(true);
            }
            if (operation == 76) {  // REACTOR_UNREGISTER
                if (args.empty()) return truth(false);
                auto resource_id = arg_int(0);
                if (resource_id <= 0) return truth(false);
                auto reactor = f.reactors.find(id);
                if (reactor == f.reactors.end()) return truth(false);
                return truth(reactor->second.erase(static_cast<Word>(resource_id)) != 0);
            }
            if (operation == 77) {  // REACTOR_WAIT
                std::vector<AotPollFd> descriptors;
                std::vector<int64_t> owners;
                auto reactor = f.reactors.find(id);
                if (reactor != f.reactors.end()) {
                    for (const auto& entry : reactor->second) {
                        AotPollFd descriptor{};
                        descriptor.fd = entry.second.first;
                        descriptor.events = 0;
                        if (entry.second.second & 1) descriptor.events |= POLLIN;
                        if (entry.second.second & 2) descriptor.events |= POLLOUT;
                        descriptors.push_back(descriptor);
                        owners.push_back(static_cast<int64_t>(entry.first));
                    }
                }
                const int ready = descriptors.empty() ? 0 : aot_poll(descriptors.data(), descriptors.size(), 0);
                auto make_tuple = [&](int64_t first, int64_t second) -> Word {
                    auto pointer = lymar_aot_alloc(32);
                    auto elements = lymar_aot_alloc(16);
                    Word header[4] = {3, elements, 2, 2};
                    std::memcpy(reinterpret_cast<void*>(pointer), header, 32);
                    lymar_aot_edge(pointer + 8, elements);
                    Word values[2] = {tag_int_word(first), tag_int_word(second)};
                    std::memcpy(reinterpret_cast<void*>(elements), values, 16);
                    return pointer;
                };
                std::vector<Word> items;
                for (size_t i = 0; i < descriptors.size() && ready > 0; ++i) {
                    const auto returned = descriptors[i].revents;
                    if (!returned) continue;
                    int flags = 0;
                    if (returned & POLLIN) flags |= 1;
                    if (returned & POLLOUT) flags |= 2;
                    if (returned & (POLLERR | POLLNVAL)) flags |= 4;
                    if (returned & POLLHUP) flags |= 8;
                    items.push_back(make_tuple(owners[i], flags));
                }
                auto pointer = lymar_aot_alloc(32);
                auto capacity = std::max<Word>(1, items.size());
                auto data = lymar_aot_alloc(capacity * 8);
                Word header[4] = {1, data, 0, capacity};
                std::memcpy(reinterpret_cast<void*>(pointer), header, 32);
                lymar_aot_edge(pointer + 8, data);
                for (const auto& item : items) {
                    auto slot_data = read_word(pointer, 8);
                    auto count = read_word(pointer, 16);
                    if (count >= capacity) break;
                    std::memcpy(reinterpret_cast<void*>(slot_data + count * 8), &item, 8);
                    lymar_aot_edge(slot_data + count * 8, item);
                    ++count;
                    std::memcpy(reinterpret_cast<void*>(pointer + 16), &count, 8);
                }
                return pointer;
            }
            if (operation == 1) { f.reactors.erase(id); return truth(true); }
            return absent();
        }
        if (service->second == 4) {  // ResourceType::PROCESS
            if (operation == 62) return strings(os::program_arguments());  // PROC_ARGS
            if (operation == 67) return text(os::command_name());  // PROC_COMMAND
            if (operation == 64) return number(os::pid());  // PROC_ID
            if (operation == 65) return number(os::rss_kb());  // PROC_RSS (kB, -1 unsupported)
            if (operation == 66) return number(os::peak_rss_kb());  // PROC_PEAK_RSS
            if (operation == 63) {  // PROC_EXIT: never returns.
                int64_t code = 0;
                if (!args.empty()) { auto value = integer_number(args[0]); if (value) code = *value; }
                os::terminate(static_cast<int>(code));
                return number(code);
            }
            if (operation == 9) {  // SPAWN: flattened argv, blocks, returns exit code.
                std::vector<std::string> argv;
                for (size_t n = 0; n < args.size(); ++n) { auto* text_value = arg_string(n); if (text_value) argv.emplace_back(text_value); }
                if (argv.empty()) return number(-1);
                return number(os::spawn_wait(argv));
            }
            return absent();
        }
        return absent();
    }
#if !defined(__wasi__)
    if(auto graphics=f.graphics.find(id);graphics!=f.graphics.end()) {
        std::vector<GraphicsValue> values;
        for(size_t index=0;index<args.size();++index) values.push_back({args[index],pointers[index]});
        auto returned=graphics->second->call(static_cast<LM::Backend::VM::ResourceOperation>(operation),values,nullptr);
        // GraphicsValue carries the legacy (word,kind) pair; fold it back into
        // a self-describing LmValue word for erased consumers.
        if (returned.kind == boolean_kind) return returned.word ? VAL_TRUE : VAL_FALSE;
        if (returned.kind == 0) return tag_int_word(static_cast<int64_t>(returned.word));
        return returned.word;
    }
#endif
    if(auto hash=f.hashes.find(id);hash!=f.hashes.end()) {
        auto truth=[&](bool yes) {return yes?VAL_TRUE:VAL_FALSE;};
        auto text=[&](const std::string& bytes) {auto object=lymar_aot_alloc(25+bytes.size());Word header[3]={11,bytes.size(),bytes.size()};std::memcpy(reinterpret_cast<void*>(object),header,24);std::memcpy(reinterpret_cast<void*>(object+24),bytes.c_str(),bytes.size()+1);return object;};
        if(operation==0) {auto* algorithm=args.empty()?"sha256":arg_string(0);return truth(algorithm && hash->second.open(algorithm));}
        if(operation==3) {auto* bytes=arg_string(0);if(!bytes) return truth(false);hash->second.write(bytes,std::strlen(bytes));return truth(true);}
        if(operation==2) return text(hash->second.read());
        if(operation==35) {auto* algorithm=args.empty()?"sha256":arg_string(0);auto* key=arg_string(1);auto* bytes=arg_string(2);if(!algorithm || !key || !bytes) return nil;return text(LM::Runtime::compute_hmac(algorithm,key,bytes));}
        if(operation==1) return truth(true);
        return nil;
    }
    if(auto mem=f.mems.find(id);mem!=f.mems.end()) {
        auto& buf = mem->second;
        auto truth=[&](bool yes) {return yes?VAL_TRUE:VAL_FALSE;};
        if(operation==0) { // OPEN: allocate / resize the byte buffer to the requested size.
            size_t n = buf.second;
            if (!args.empty()) { auto v = integer_number(args[0]); if (v) n = static_cast<size_t>(*v); }
            if (buf.first) std::free(buf.first);
            buf.first = n ? std::malloc(n) : nullptr;
            buf.second = buf.first ? n : 0;
            return truth(n == 0 || buf.first != nullptr);
        }
        if(operation==3) { // WRITE: copy string bytes into the buffer (bounded by capacity).
            auto* d = arg_string(0);
            if (!d || !buf.first) return truth(false);
            size_t l = std::min(std::strlen(d), buf.second);
            std::memcpy(buf.first, d, l);
            return truth(true);
        }
        if(operation==2) { // READ: return the buffer contents as a string.
            if (!buf.first || buf.second == 0) {  return nil; }
            auto object=lymar_aot_alloc(25+buf.second);
            Word header[3]={11,buf.second,buf.second};
            std::memcpy(reinterpret_cast<void*>(object),header,24);
            std::memcpy(reinterpret_cast<void*>(object+24),buf.first,buf.second);
            reinterpret_cast<char*>(object)[24+buf.second]='\0';
            return object;
        }
        if(operation==1) { // CLOSE: release the buffer, keep the resource handle alive.
            if (buf.first) std::free(buf.first);
            buf = {nullptr, 0};
            return truth(true);
        }
        if(operation==48) { // SIZE: memory measurement - report allocated byte count.
            return tag_int_word(static_cast<int64_t>(buf.second));
        }
        return nil;
    }
    // SOCKET resource handling
    auto sock_found = f.sockets.find(id);
    if (sock_found != f.sockets.end()) {
        SocketHandle sock = sock_found->second;
        auto truth=[&](bool yes) {return yes?VAL_TRUE:VAL_FALSE;};
        auto number=[&](int64_t value) {return tag_int_word(value);};
        
        // BIND = 23, LISTEN = 24, ACCEPT = 25, CONNECT = 6, SEND = 4, RECEIVE = 5, POLL = 10
        if(operation==6) { // CONNECT
            const char* host = args.empty() ? nullptr : string_data(args[0]);
            int64_t port = args.size() > 1 ? integer_number(args[1]).value_or(0) : 0;
            if (!host || port <= 0 || sock < 0) return VAL_FALSE;
            struct sockaddr_in addr;
            std::memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons((uint16_t)port);
            if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
            if (::connect(sock, (struct sockaddr*)&addr, sizeof(addr)) != 0) return VAL_FALSE;
            aot_set_nonblocking(sock);
            return VAL_TRUE;
        }
        if(operation==4) { // SEND
            const char* data = args.empty() ? nullptr : string_data(args[0]);
            if (!data || sock < 0) return VAL_FALSE;
            size_t len = std::strlen(data);
#if defined(_WIN32)
            ssize_t s = ::send(sock, data, (int)len, 0);
#else
            ssize_t s = ::send(sock, data, len, MSG_NOSIGNAL);
#endif
            return (s >= 0 && (size_t)s == len) ? VAL_TRUE : VAL_FALSE;
        }
        if(operation==5) { // RECEIVE
            if (sock < 0) return VAL_NIL;
            char buf[65536];
#if defined(_WIN32)
            ssize_t r = ::recv(sock, buf, sizeof(buf) - 1, 0);
#else
            ssize_t r = ::recv(sock, buf, sizeof(buf) - 1, 0);
#endif
            if (r < 0) return VAL_NIL;
            const size_t length = static_cast<size_t>(r);
            auto object = lymar_aot_alloc(25 + length);
            Word header[3] = {11, length, length};
            std::memcpy(reinterpret_cast<void*>(object), header, 24);
            std::memcpy(reinterpret_cast<void*>(object + 24), buf, length);
            reinterpret_cast<char*>(object)[24 + length] = '\0';
            return object;
        }
        if(operation==23) { // BIND
            const char* host = args.empty() ? "0.0.0.0" : string_data(args[0]);
            int64_t port = args.size() > 1 ? integer_number(args[1]).value_or(0) : 0;
            if (port < 0 || port > 65535 || sock < 0) return VAL_FALSE;
            struct sockaddr_in addr;
            std::memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons((uint16_t)port);
            if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) return VAL_FALSE;
            return (::bind(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0) ? VAL_TRUE : VAL_FALSE;
        }
        if(operation==24) { // LISTEN
            int64_t backlog = args.empty() ? 128 : integer_number(args[0]).value_or(128);
            if (sock < 0) return VAL_FALSE;
            if (::listen(sock, (int)backlog) != 0) return VAL_FALSE;
            aot_set_nonblocking(sock);
            return VAL_TRUE;
        }
        if(operation==25) { // ACCEPT
            if (sock < 0) return VAL_NIL;
            struct sockaddr_in client_addr;
            socklen_t client_len = sizeof(client_addr);
            int client_fd = ::accept(sock, (struct sockaddr*)&client_addr, &client_len);
#if defined(_WIN32)
            if (client_fd == INVALID_SOCKET) return VAL_NIL;
#else
            if (client_fd < 0) return VAL_NIL;
#endif
            aot_set_nonblocking(client_fd);
            // Match the VM: return the raw fd; callers adopt it with
            // resource_create(RT_SOCKET, [fd]).
            return tag_int_word(static_cast<int64_t>(client_fd));
        }
        if(operation==74) { // NATIVE_HANDLE
            return sock >= 0 ? tag_int_word(static_cast<int64_t>(sock)) : VAL_NIL;
        }
        if(operation==83) { // LOCAL_PORT
            if (sock < 0) return VAL_NIL;
            struct sockaddr_in address;
            socklen_t length = sizeof(address);
            if (::getsockname(sock, reinterpret_cast<sockaddr*>(&address), &length) != 0) return VAL_NIL;
            return tag_int_word(static_cast<int64_t>(ntohs(address.sin_port)));
        }
        if(operation==10) { // POLL
            if (sock < 0) return VAL_FALSE;
#if defined(_WIN32)
            struct pollfd p;
            p.fd = sock;
            p.events = POLLIN;
            // Winsock uses WSAPoll
            int ret = WSAPoll(&p, 1, 0);
            return (ret > 0) ? VAL_TRUE : VAL_FALSE;
#else
            struct pollfd p;
            p.fd = sock;
            p.events = POLLIN;
            return (::poll(&p, 1, 0) > 0) ? VAL_TRUE : VAL_FALSE;
#endif
        }
        if(operation==1) { // CLOSE
            if (sock >= 0) {
#if defined(_WIN32)
                closesocket(sock);
#else
                close(sock);
#endif
                f.sockets.erase(sock_found);
            }
            return VAL_TRUE;
        }
        return nil;
    }
    auto found = f.handles.find(id);
    if (id > 1 && found == f.handles.end()) return nil;
    FILE* stream = id == 0 ? stdout : id == 1 ? stderr : found->second;
    // These operations return booleans in the VM, even through the any API.
    if (id <= 1 && operation == 2 && count == 1) {
        // Environment get (legacy stdout/stderr resource routing)
        const char* k = arg_string(0);
        if (k) {
            const char* v = std::getenv(k);
            if (v) {
                size_t len = std::strlen(v);
                Word obj = lymar_aot_alloc(25 + len);
                Word hdr[3] = {11, len, len};
                std::memcpy(reinterpret_cast<void*>(obj), hdr, 24);
                std::memcpy(reinterpret_cast<void*>(obj + 24), v, len + 1);
                return obj;
            }
        }
        return nil;
    }
    if (id <= 1 && operation == 3 && count == 2) {
        // Environment set (legacy stdout/stderr resource routing)
        const char* k = arg_string(0);
        const char* v = arg_string(1);
        if (k && v) {
#if defined(_WIN32)
            SetEnvironmentVariableA(k, v);
#else
            setenv(k, v, 1);
#endif
            return VAL_TRUE;
        }
        return VAL_FALSE;
    }
    if (operation == 13 || operation == 49 || operation == 50) {
        // CWD / RSS / PID
        if (operation == 49 || operation == 50) {
            return tag_int_word(4096); // RSS in KB
        }
        {
            // os::cwd() is the shared working-directory service (same helper
            // the RegisterVM resource handler calls), so both backends report
            // identical values.
            std::string p = LM::Runtime::OS::cwd();
            if (p.empty()) return nil;
            Word obj = lymar_aot_alloc(25 + p.size());
            Word hdr[3] = {11, p.size(), p.size()};
            std::memcpy(reinterpret_cast<void*>(obj), hdr, 24);
            std::memcpy(reinterpret_cast<void*>(obj + 24), p.c_str(), p.size() + 1);
            return obj;
        }
    }
    if (operation == 0) {
        if (id <= 1) return VAL_FALSE;
        if (stream) std::fclose(stream);
        const auto* path = arg_string(0);
        const auto* mode = arg_string(1);
        found->second = path && mode ? std::fopen(path, mode) : nullptr;
        return found->second ? VAL_TRUE : VAL_FALSE;
    }
    if (operation == 1) { lymar_aot_resource_destroy(id); return VAL_TRUE; }
    if (operation == 10) return stream ? VAL_TRUE : VAL_FALSE;
    if (operation == 29) return (stream && std::fflush(stream) == 0) ? VAL_TRUE : VAL_FALSE;
    if (operation == 3) {
        auto* data = arg_string(0);
        if (!stream || !data) return VAL_FALSE;
        auto length = read_word(args[0], 8);
        auto written = std::fwrite(data, 1, length, stream);
        return (std::fflush(stream) == 0 && written == length) ? VAL_TRUE : VAL_FALSE;
    }
    if (operation == 2 || operation == 47) {
        if (!stream) return nil;
        std::vector<unsigned char> bytes;
        unsigned char buffer[4096];
        size_t length;
        while ((length = std::fread(buffer, 1, sizeof(buffer), stream)))
            bytes.insert(bytes.end(), buffer, buffer + length);
        if (std::ferror(stream)) return nil;
        Word result;
        if (operation == 2) {
            result = lymar_aot_alloc(24 + bytes.size() + 1);
            auto* header = reinterpret_cast<Word*>(result);
            header[0] = 11; header[1] = header[2] = bytes.size();
            if (!bytes.empty()) std::memcpy(reinterpret_cast<void*>(result + 24), bytes.data(), bytes.size());
            reinterpret_cast<char*>(result)[24 + bytes.size()] = '\0';
        } else {
            result = lymar_aot_alloc(32);
            auto data = lymar_aot_alloc(std::max(size_t(1), bytes.size()) * 8);
            auto* header = reinterpret_cast<Word*>(result);
            header[0] = 1; header[1] = data; header[2] = bytes.size(); header[3] = std::max(size_t(1), bytes.size());
            lymar_aot_edge(result + 8, data);
            auto* elements = reinterpret_cast<Word*>(data);
            // Kind-0 storage holds tagged LmValue words — same BOX_INT layout
            // the RegisterVM READ_BYTES handler produces. Raw bytes here would
            // decode as nil/SMI garbage through lymar_aot_list_elem_decode.
            for (size_t i = 0; i < bytes.size(); ++i)
                elements[i] = lymar_aot_tag_int(static_cast<int64_t>(bytes[i]));
        }
        return result;
    }
    if (operation == 31) {
        // READDIR: returns newline-separated filenames
        auto* path = arg_string(0);
        if (!path) return nil;
        std::string res;
#if defined(_WIN32)
        std::string pattern = std::string(path) + "/*";
        WIN32_FIND_DATAA fd;
        HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (std::strcmp(fd.cFileName, ".") != 0 && std::strcmp(fd.cFileName, "..") != 0) {
                    res += fd.cFileName;
                    res += "\n";
                }
            } while (FindNextFileA(hFind, &fd));
            FindClose(hFind);
        } else {
            return nil;
        }
#else
        DIR* dir = opendir(path);
        if (!dir) return nil;
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            if (std::strcmp(ent->d_name, ".") != 0 && std::strcmp(ent->d_name, "..") != 0) {
                res += ent->d_name;
                res += "\n";
            }
        }
        closedir(dir);
#endif
        auto obj = lymar_aot_alloc(25 + res.size());
        Word hdr[3] = {11, res.size(), res.size()};
        std::memcpy(reinterpret_cast<void*>(obj), hdr, 24);
        std::memcpy(reinterpret_cast<void*>(obj + 24), res.c_str(), res.size() + 1);
        return obj;
    }
    throw std::runtime_error("Standalone file operation is not implemented: " + std::to_string(operation));

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
[[noreturn]] void lymar_aot_exit(uint64_t status) { std::exit(static_cast<int>(status)); }
uint64_t lymar_aot_live_allocations() {
    try {
    RuntimeGuard runtime_guard;
 return heap().allocations.size();
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return 0;
    }
}
void lymar_aot_reset() {
    try {
    RuntimeGuard runtime_guard;

    auto& h = heap();
    if (h.active || !h.invocations.empty()) throw std::runtime_error("AOT reset with active invocation");
    release_structured_region(0);
    h.cleanup(0);
    h.dirty_containers.clear();
    h.page_map.clear();
    h.page_cache_key = UINT64_MAX;
    h.page_cache_entries = nullptr;
    h.contain_cache_base = 0;
    h.contain_cache_size = 0;
    if (h.allocations.empty()) {
        h.free_bump_slabs();
        RuntimePool::release_all();
    }
    while (!h.files.handles.empty()) lymar_aot_resource_destroy(h.files.handles.begin()->first);
    lymar_aot_ffi_teardown();
    h.lifetimes.reset();

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
        return;
    }
}

// These are private standalone helpers for existing canonical concurrency ops.
// Generated code tests the worker error flag before using a failed result.
uint64_t lymar_aot_worker_failed() {
    auto& h = heap();
    if (!h.worker) return 0;
    if (h.timed && current_monotonic_ms() >= h.deadline_ms && !h.worker_error[0]) {
        h.timed_out=true;
        std::snprintf(h.worker_error,sizeof(h.worker_error),"Concurrent block exceeded its timeout");
        if(h.cancellation) h.cancellation->store(true);
    }
    // Cancellation is cooperative at blocking channel operations only; compute
    // tasks run to completion so ordered batches can commit their effects,
    // matching the VM scheduler's failure-prefix semantics.
    return h.worker_error[0] != 0;
}
void lymar_aot_call_abort() {
    RuntimeGuard guard;
    auto& h = heap();
    if (h.invocations.empty()) return;
    const auto region = h.invocations.back().region;
    while (h.active != region) {
        auto current = h.active, parent = h.regions.at(current).parent;
        release_structured_region(current);
        h.cleanup(current); h.regions.erase(current); h.active = parent;
    }
    h.invocations.pop_back();}
void lymar_aot_assert(uint64_t condition, uint64_t message) {
    if (condition == 1 || condition == 18) return;
    auto text = message > 4096 ? string_data(message) : nullptr;
    if (!heap().worker) {
        if (text) {
            lymar_stdout_write(text, std::strlen(text));
            lymar_stdout_write("\n", 1);
        } else {
            lymar_stdout_write("Assertion failed\n", 17);
        }
        std::fflush(stdout);
        std::exit(1);
    }
    if (!heap().worker_error[0])
        std::snprintf(heap().worker_error, sizeof(heap().worker_error), "Assertion failed: %s", text ? text : "assertion");
}

static void checked_queue(Word pointer) {
    auto found = heap().allocations.find(pointer);
    if (found == heap().allocations.end() || found->second.size < 64 || (read_word(pointer) & 0xffffffff) != 1)
        throw std::runtime_error("Invalid or expired channel");
    auto size = read_word(pointer,16), capacity = read_word(pointer,24), data = read_word(pointer,8);
    auto head = read_word(pointer,56);
    auto buffer = heap().allocations.find(data);
    if (!capacity || size > capacity || head >= capacity ||
        buffer == heap().allocations.end() || capacity > buffer->second.size / 8)
        throw std::runtime_error("Invalid channel storage");
}
uint64_t lymar_aot_channel_new() {
    try {
    RuntimeGuard guard;
    auto pointer = lymar_aot_alloc(64), data = lymar_aot_alloc(128);
    *reinterpret_cast<Word*>(pointer) = 1;
    *reinterpret_cast<Word*>(pointer+8) = data;
    *reinterpret_cast<Word*>(pointer+24) = 16;
    *reinterpret_cast<Word*>(pointer+32) = 0;
    *reinterpret_cast<Word*>(pointer+40) = 0;
    *reinterpret_cast<Word*>(pointer+48) = 0;
    *reinterpret_cast<Word*>(pointer+56) = 0;
    lymar_aot_edge(pointer+8,data);
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
uint64_t lymar_aot_channel_init(uint64_t capacity_kind, uint64_t capacity, uint64_t policy) {
    try {
        RuntimeGuard guard;
        const bool bounded = capacity_kind == 0;
        if (capacity_kind > 1 || policy > 2 || (bounded && capacity == 0))
            throw std::invalid_argument("invalid bounded channel configuration");
        const auto pointer = lymar_aot_channel_new();
        if (!pointer) throw std::runtime_error("failed to allocate channel");
        *reinterpret_cast<Word*>(pointer+32) = (bounded ? 1ULL : 0ULL) | (policy << 1);
        if (bounded) {
            if (capacity > UINT64_MAX / 8) throw std::overflow_error("Channel capacity overflow");
            auto data = read_word(pointer,8);
            if (capacity > 16) {
                data = lymar_aot_resize(data, capacity * 8);
                *reinterpret_cast<Word*>(pointer+8) = data;
                lymar_aot_edge(pointer+8,data);
            }
            *reinterpret_cast<Word*>(pointer+24) = capacity;
        }
        return pointer;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
static uint64_t aot_channel_push(uint64_t pointer, uint64_t value, bool nonblocking) {
    try {
        auto& h = heap();
        for (;;) {
            bool wait_for_space = false;
            {
                RuntimeGuard guard;
                checked_queue(pointer);
                if (!nonblocking && h.defer_sink) {
                    if (shared_heap().closed_channels.count(pointer))
                        throw std::runtime_error("Send to closed channel");
                    if (is_heap_word(value)) h.promote(value, h.defer_region);
                    h.defer_sink->push_back({pointer, value, 0});
                    return 1;
                }
                if (shared_heap().closed_channels.count(pointer)) throw std::runtime_error("Send to closed channel");
                auto length = read_word(pointer,16);
                auto capacity = read_word(pointer,24);
                auto data = read_word(pointer,8);
                auto head = read_word(pointer,56);
                const auto metadata = read_word(pointer,32);
                const bool bounded = (metadata & 1) != 0;
                const auto policy = (metadata >> 1) & 3;
                if (bounded && length >= capacity) {
                    if (policy == 2) {
                        head = (head + 1) % capacity;
                        *reinterpret_cast<Word*>(pointer+56) = head;
                        *reinterpret_cast<Word*>(pointer+16) = --length;
                        *reinterpret_cast<Word*>(pointer+48) = read_word(pointer,48) + 1;
                    } else if (policy == 1 || nonblocking) {
                        *reinterpret_cast<Word*>(pointer+40) = read_word(pointer,40) + 1;
                        return 0;
                    } else if (h.cancellation &&
                               h.cancellation->load(std::memory_order_acquire)) {
                        if (!h.worker_error[0])
                            std::snprintf(h.worker_error, sizeof(h.worker_error), "Worker cancelled");
                        return 0;
                    } else {
                        wait_for_space = true;
                    }
                }
                if (!wait_for_space) {
                    if (length == capacity && !bounded) {
                        if (capacity > UINT64_MAX / 16) throw std::overflow_error("Channel capacity overflow");
                        const auto grown_capacity = capacity * 2;
                        data = lymar_aot_alloc(grown_capacity * 8);
                        for (Word index = 0; index < length; ++index) {
                            const auto value = read_word(read_word(pointer,8),
                                ((head + index) % capacity) * 8);
                            const auto address = data + index * 8;
                            *reinterpret_cast<Word*>(address) = value;
                            lymar_aot_edge(address,value);
                        }
                        *reinterpret_cast<Word*>(pointer+8) = data;
                        *reinterpret_cast<Word*>(pointer+24) = grown_capacity;
                        *reinterpret_cast<Word*>(pointer+56) = 0;
                        head = 0;
                        lymar_aot_edge(pointer+8,data);
                        capacity = grown_capacity;
                    }
                    auto address = data + ((head + length) % capacity) * 8;
                    *reinterpret_cast<Word*>(address) = value;
                    lymar_aot_edge(address,value);
                    *reinterpret_cast<Word*>(pointer+16) = length + 1;
                    shared_heap().work_available.notify_all();
                    return 1;
                }
            }
            std::unique_lock<std::recursive_mutex> lock(shared_heap().mutex);
            shared_heap().work_available.wait(lock, [&] {
                return shared_heap().closed_channels.count(pointer) != 0 ||
                       read_word(pointer,16) < read_word(pointer,24) ||
                       (h.cancellation &&
                        h.cancellation->load(std::memory_order_acquire));
            });
        }
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
void lymar_aot_channel_push(uint64_t pointer, uint64_t value) {
    (void)aot_channel_push(pointer,value,false);
}
uint64_t lymar_aot_channel_offer(uint64_t pointer, uint64_t value) {
    return aot_channel_push(pointer,value,true) ? 1 : 0;
}
static bool aot_channel_pop_locked(uint64_t pointer, Word& value) {
    const auto length = read_word(pointer,16);
    if (!length) return false;
    const auto data = read_word(pointer,8);
    const auto capacity = read_word(pointer,24);
    const auto head = read_word(pointer,56);
    const auto address = data + head * 8;
    value = read_word(address);
    *reinterpret_cast<Word*>(address) = 0;
    lymar_aot_edge(address,0);
    *reinterpret_cast<Word*>(pointer+16) = length-1;
    *reinterpret_cast<Word*>(pointer+56) = (head + 1) % capacity;
    shared_heap().work_available.notify_all();
    return true;
}
uint64_t lymar_aot_channel_pop(uint64_t pointer) {
    try {
        RuntimeGuard guard; checked_queue(pointer);
        Word value = VAL_NIL;
        return aot_channel_pop_locked(pointer,value) ? value : VAL_NIL;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
// Blocking receive: waits on work_available until the channel has data or is
// closed and drained. Mirrors the VM's Channel::recv semantics; ChannelPoll
// keeps using the non-blocking lymar_aot_channel_pop.
uint64_t lymar_aot_channel_recv(uint64_t pointer) {
    try {
        auto& h = heap();
        for (;;) {
            {
                RuntimeGuard guard; checked_queue(pointer);
                Word value = VAL_NIL;
                if (aot_channel_pop_locked(pointer,value)) return value;
                if (shared_heap().closed_channels.count(pointer)) return 2; // VAL_NIL
                if (h.cancellation && h.cancellation->load(std::memory_order_acquire)) {
                    if (!h.worker_error[0])
                        std::snprintf(h.worker_error, sizeof(h.worker_error), "Worker cancelled");
                    return 2; // VAL_NIL
                }
            }
            std::unique_lock<std::recursive_mutex> lock(shared_heap().mutex);
            shared_heap().work_available.wait(lock, [&] {
                return read_word(pointer,16) != 0 ||
                       shared_heap().closed_channels.count(pointer) ||
                       (h.cancellation &&
                        h.cancellation->load(std::memory_order_acquire));
            });
        }
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
uint64_t lymar_aot_channel_drain(uint64_t pointer, uint64_t max_items, uint64_t blocking) {
    try {
        RuntimeGuard guard;
        checked_queue(pointer);
        const auto capacity = std::max<uint64_t>(1, max_items);
        if (capacity > UINT64_MAX / 8) throw std::overflow_error("Channel drain size overflow");
        const auto list = lymar_aot_alloc(32);
        const auto data = lymar_aot_alloc(capacity * 8);
        *reinterpret_cast<Word*>(list) = 1;
        *reinterpret_cast<Word*>(list+8) = data;
        *reinterpret_cast<Word*>(list+16) = 0;
        *reinterpret_cast<Word*>(list+24) = capacity;
        lymar_aot_edge(list+8,data);
        auto append = [&](Word value) {
            const auto length = read_word(list,16);
            const auto address = data + length * 8;
            *reinterpret_cast<Word*>(address) = value;
            lymar_aot_edge(address,value);
            *reinterpret_cast<Word*>(list+16) = length + 1;
        };
        Word value = VAL_NIL;
        auto& h = heap();
        if (blocking && max_items > 0) {
            bool received = false;
            while (!(received = aot_channel_pop_locked(pointer,value))) {
                if (shared_heap().closed_channels.count(pointer)) break;
                if (h.cancellation && h.cancellation->load(std::memory_order_acquire)) {
                    if (!h.worker_error[0])
                        std::snprintf(h.worker_error, sizeof(h.worker_error), "Worker cancelled");
                    break;
                }
                RuntimeSuspend suspend;
                {
                    std::unique_lock<std::recursive_mutex> lock(shared_heap().mutex);
                    shared_heap().work_available.wait(lock, [&] {
                        return read_word(pointer,16) != 0 ||
                               shared_heap().closed_channels.count(pointer) != 0 ||
                               (h.cancellation &&
                                h.cancellation->load(std::memory_order_acquire));
                    });
                }
            }
            if (received) append(value);
        }
        while (read_word(list,16) < max_items &&
               aot_channel_pop_locked(pointer,value)) {
            append(value);
        }
        return list;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
uint64_t lymar_aot_channel_count(uint64_t pointer, uint64_t kind) {
    try {
        RuntimeGuard guard;
        checked_queue(pointer);
        if (kind > 1) throw std::invalid_argument("invalid channel counter");
        return read_word(pointer, kind == 0 ? 40 : 48);
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
uint64_t lymar_aot_channel_has_data(uint64_t pointer) {
    try { RuntimeGuard guard; checked_queue(pointer); return read_word(pointer,16)!=0 ? VAL_TRUE : VAL_FALSE; }
    catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
void lymar_aot_channel_close(uint64_t pointer) {
    try {
        RuntimeGuard guard; checked_queue(pointer);
        auto& h = heap();
        if (h.defer_sink) {
            h.defer_sink->push_back({pointer, 0, 1});
            return;
        }
        shared_heap().closed_channels.insert(pointer); shared_heap().work_available.notify_all();
    }
    catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
    }
}
uint64_t lymar_aot_scheduler_new(uint64_t cores, uint64_t timeout, uint64_t config) {
    try {
    RuntimeGuard guard;
    auto pointer = lymar_aot_channel_new();
    shared_heap().schedulers[pointer] = {std::max(Word(1),cores),timeout,config,0,1};
    return pointer;

    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.what());
        return 0;
    }
}
void lymar_aot_scheduler_order(uint64_t pointer, uint64_t mode,
                               uint64_t window, uint64_t policy) {
    try {
        RuntimeGuard guard;
        auto scheduler = shared_heap().schedulers.find(pointer);
        if (scheduler == shared_heap().schedulers.end() || mode > 2 ||
            policy > 2 || (mode == 1 && window == 0)) {
            throw std::invalid_argument("invalid concurrent order barrier");
        }
        const auto configured_policy = (scheduler->second.config >> 24) & 3;
        if (configured_policy != policy) {
            throw std::invalid_argument("concurrent order policy does not match scheduler policy");
        }
        scheduler->second.order_mode = mode;
        scheduler->second.order_window = mode == 1 ? window : 1;
    } catch (const std::exception& failure) {
        if (runtime_lock_depth && heap().worker) throw;
        if (!heap().worker_error[0])
            std::snprintf(heap().worker_error, sizeof(heap().worker_error), "%s", failure.what());
    }
}
void lymar_aot_scheduler_run(uint64_t pointer) {
    RuntimeSuspend release_parent_lock;
    struct Job { Word context, item; size_t order; };
    std::vector<Job> jobs;
    std::vector<Word> streams;
    Word parent_region;
    SchedulerConfiguration configuration;
    {
        RuntimeGuard guard; checked_queue(pointer);
        configuration = shared_heap().schedulers.at(pointer); parent_region = heap().active;
        auto length = read_word(pointer,16), data = read_word(pointer,8);
        for (Word index=0; index<length; ++index) {
            auto context = read_word(data,index*8);
            auto found = heap().allocations.find(context);
            if (found == heap().allocations.end() || found->second.size < 64 || !read_word(context,32))
                throw std::runtime_error("Invalid native task context");
            if (read_word(context,24)==1) { checked_queue(read_word(context,8)); streams.push_back(context); }
            else {
                const auto item = read_word(context,8);
                jobs.push_back({context,item,jobs.size()});
            }
        }
    }
    if (jobs.empty() && streams.empty()) return;
    const Word policy = (configuration.config >> 24) & 3;
    const Word timeout_policy = (configuration.config >> 26) & 3;
    // Ordered modes (Strict/Window) defer channel sends/closes per task and
    // commit them in declaration order, in hard batches of `order_window`
    // tasks, matching the VM's ConcurrentTaskEffects semantics. Worker
    // streams or order=Unordered take the immediate-send path instead.
    // Bit 28 of the concurrency imm marks ParallelInit blocks (see
    // Metadata::CONCURRENCY_PARALLEL_FLAG in lir.hh); they never defer.
    const bool ordered = streams.empty() && configuration.order_mode != 2 &&
        (configuration.config & (1ULL << 28)) == 0;
    const size_t order_window = configuration.order_mode == 1
        ? static_cast<size_t>(std::max<Word>(1, configuration.order_window)) : 1;
    const auto deadline_ms = current_monotonic_ms() + configuration.timeout;
    std::atomic<bool> stop{false};
    std::atomic<bool> cancel{false};
    std::mutex selection;
    size_t next=0;
    std::string failure;
    std::vector<std::thread> workers;
    // Ordered-batch coordination state (unused on the unordered path).
    std::mutex batch_mutex;
    std::condition_variable batch_cv;
    std::atomic<size_t> batch_limit{0};
    std::atomic<size_t> jobs_finished{0};
    std::atomic<bool> orchestrator_done{false};
    std::vector<std::vector<AotDeferredAction>> task_effects(jobs.size());
    std::vector<std::string> job_errors(jobs.size());
    std::vector<uint8_t> job_status(jobs.size(), 0); // 0 ok, 1 failed, 2 timed out
    struct ItemOutcome { bool failed; bool timed_out; std::string error; };
    auto run_item = [&](Word context, Word item, std::vector<AotDeferredAction>* sink) -> ItemOutcome {
        auto& h = heap();
        h.defer_sink = sink;
        h.defer_region = parent_region;
        h.worker_error[0]=0;h.timed_out=false;
        auto callback = reinterpret_cast<Word(*)(Word,Word)>(read_word(context,32));
        callback(context,item);
        h.defer_sink=nullptr; h.defer_region=0;
        ItemOutcome outcome{h.worker_error[0]!=0,h.timed_out,h.worker_error};
        {
            RuntimeGuard guard;
            while (!h.invocations.empty()) lymar_aot_call_abort();
            while (h.active != parent_region) {
                auto current=h.active, parent=h.regions.at(current).parent;
                release_structured_region(current);
                h.cleanup(current);h.regions.erase(current);h.active=parent;
            }
        }
        return outcome;
    };
    auto record_failure = [&](const ItemOutcome& outcome) {
        if (!outcome.failed || outcome.error == "Worker cancelled") return;
        std::lock_guard lock(selection);
        if (outcome.timed_out) {
            if (timeout_policy != 2 && failure.empty()) failure=outcome.error;
            if (timeout_policy != 1) { stop.store(true); cancel.store(true); }
        } else {
            if (policy != 2 && failure.empty()) failure=outcome.error;
            if (policy != 1) { stop.store(true); cancel.store(true); }
        }
        shared_heap().work_available.notify_all();
    };
    auto worker = [&] {
        auto& h = heap(); h.worker=true; h.base=h.active=parent_region; h.cancellation=&cancel; h.deadline_ms=deadline_ms; h.timed=configuration.timeout && timeout_policy!=1;
        for (;;) {
            Job job{};
            if (ordered) {
                {
                    std::unique_lock lock(batch_mutex);
                    batch_cv.wait(lock,[&]{
                        return orchestrator_done.load(std::memory_order_acquire) ||
                               stop.load(std::memory_order_acquire) ||
                               next < batch_limit.load(std::memory_order_acquire); });
                    if (orchestrator_done.load(std::memory_order_acquire) ||
                        stop.load(std::memory_order_acquire)) break;
                    if (next >= batch_limit.load(std::memory_order_acquire)) continue;
                    const size_t index = next++;
                    job = jobs[index]; job.order = index;
                }
            } else {
                std::lock_guard lock(selection);
                if (stop.load()) break;
                if (configuration.timeout && current_monotonic_ms() >= deadline_ms && timeout_policy != 1) {
                    if (failure.empty() && timeout_policy != 2) failure="Concurrent block exceeded its timeout";
                    stop.store(true); cancel.store(true); break;
                }
                if (next >= jobs.size()) break;
                const size_t index=next++; job=jobs[index]; job.order=index;
            }
            auto outcome = run_item(job.context,job.item,
                ordered ? &task_effects[job.order] : nullptr);
            const bool failed = outcome.failed;
            const bool timed_out = outcome.timed_out;
            const std::string& error = outcome.error;
            {
                std::lock_guard lock(selection);
                if (ordered) {
                    if (failed) {
                        job_status[job.order] = timed_out ? 2 : 1;
                        job_errors[job.order] = error;
                        // Wake recv-blocked siblings; compute tasks run to
                        // completion and their deferred effects still commit.
                        cancel.store(true);
                    }
                    ++jobs_finished;
                    batch_cv.notify_all();
                }
            }
            if (!ordered) record_failure(outcome);
        }
        h.cancellation=nullptr; h.defer_sink=nullptr;
        h.shutdown();
    };
    // Worker streams each get a dedicated thread: the VM assigns every
    // `worker` statement context to a single thread for the stream's whole
    // lifetime, so items must be consumed in channel order. Pool workers
    // polling every stream concurrently would reorder items nondeterministically.
    auto stream_worker = [&](Word context) {
        auto& h = heap(); h.worker=true; h.base=h.active=parent_region; h.cancellation=&cancel; h.deadline_ms=deadline_ms; h.timed=configuration.timeout && timeout_policy!=1;
        const auto queue = read_word(context,8);
        try {
        for (;;) {
            if (stop.load(std::memory_order_acquire) ||
                cancel.load(std::memory_order_acquire)) break;
            Word item = VAL_NIL;
            {
                RuntimeGuard guard; checked_queue(queue);
                if (!aot_channel_pop_locked(queue,item)) {
                    if (shared_heap().closed_channels.count(queue)) break;
                    std::unique_lock<std::recursive_mutex> lock(shared_heap().mutex);
                    shared_heap().work_available.wait(lock,[&]{
                        return read_word(queue,16) != 0 ||
                               shared_heap().closed_channels.count(queue) ||
                               (h.cancellation &&
                                h.cancellation->load(std::memory_order_acquire)) ||
                               (configuration.timeout && timeout_policy != 1 &&
                                current_monotonic_ms() >= deadline_ms); });
                    if (configuration.timeout && timeout_policy != 1 &&
                        current_monotonic_ms() >= deadline_ms) {
                        std::lock_guard clock(selection);
                        if (failure.empty() && timeout_policy != 2)
                            failure="Concurrent block exceeded its timeout";
                        stop.store(true); cancel.store(true);
                        break;
                    }
                    continue;
                }
            }
            record_failure(run_item(context,item,nullptr));
        }
        } catch (const std::exception& stream_failure) {
            std::lock_guard lock(selection);
            if (failure.empty()) failure=stream_failure.what();
            stop.store(true); cancel.store(true);
        } catch (...) {
            std::lock_guard lock(selection);
            if (failure.empty()) failure="Worker stream failure";
            stop.store(true); cancel.store(true);
        }
        h.cancellation=nullptr;
        h.shutdown();
    };
    // Join every started worker even if thread creation fails. No detached work
    // may outlive captured regions, borrowed references or the scheduler.
    lymar_aot_mark_multithreaded();
    try {
        Word concurrency = configuration.cores;
        if (streams.empty() && configuration.order_mode == 0) concurrency = 1;
        else if (streams.empty() && configuration.order_mode == 1)
            concurrency = std::min(concurrency, configuration.order_window);
        const auto pool_count=std::min<Word>(concurrency,static_cast<Word>(jobs.size()));
        for (Word index=0; index<pool_count; ++index) workers.emplace_back(worker);
        for (auto context : streams) workers.emplace_back(stream_worker,context);
    } catch (...) {
        stop.store(true); cancel.store(true); orchestrator_done.store(true);
        batch_cv.notify_all();
        for(auto& thread:workers) thread.join(); throw;
    }
    if (ordered) {
        // Run the scheduler as batch orchestrator: release each window of jobs,
        // wait for it to drain, commit deferred channel effects in task order,
        // then apply the error policy before releasing the next batch.
        size_t batch_begin = 0;
        while (batch_begin < jobs.size() && failure.empty()) {
            const size_t batch_end = std::min(batch_begin + order_window, jobs.size());
            if (configuration.timeout && current_monotonic_ms() >= deadline_ms && timeout_policy != 1) {
                if (timeout_policy != 2 && failure.empty())
                    failure = "Concurrent block exceeded its timeout";
                break;
            }
            cancel.store(false);
            {
                std::lock_guard lock(batch_mutex);
                batch_limit.store(batch_end);
            }
            batch_cv.notify_all();
            {
                std::unique_lock lock(batch_mutex);
                batch_cv.wait(lock,[&]{ return jobs_finished.load() >= batch_end; });
            }
            bool batch_failed = false, batch_timeout = false;
            try {
                for (size_t i = batch_begin; i < batch_end; ++i) {
                    for (auto& action : task_effects[i]) {
                        if (action.kind == 1) {
                            {
                                RuntimeGuard guard; checked_queue(action.channel);
                                if (!shared_heap().closed_channels.count(action.channel)) {
                                    shared_heap().closed_channels.insert(action.channel);
                                    shared_heap().work_available.notify_all();
                                }
                            }
                            continue;
                        }
                        {
                            RuntimeGuard guard; checked_queue(action.channel);
                            if (shared_heap().closed_channels.count(action.channel))
                                throw std::runtime_error("Send to closed channel");
                        }
                        aot_channel_push(action.channel, action.value, false);
                    }
                }
            } catch (const std::exception& commit_failure) {
                if (failure.empty()) failure = commit_failure.what();
            }
            for (size_t i = batch_begin; i < batch_end; ++i) {
                if (!job_status[i]) continue;
                batch_failed = true;
                if (job_status[i] == 2) {
                    batch_timeout = true;
                    if (timeout_policy != 2 && failure.empty()) failure = job_errors[i];
                } else if (policy != 2 && job_errors[i] != "Worker cancelled" && failure.empty()) {
                    failure = job_errors[i];
                }
            }
            if (batch_timeout || (batch_failed && policy != 1)) {
                stop.store(true); cancel.store(true);
                break;
            }
            batch_begin = batch_end;
        }
        stop.store(true); cancel.store(true);
        orchestrator_done.store(true);
        batch_cv.notify_all();
    }
    for(auto& thread:workers) thread.join();
    if (!failure.empty()) {
        if (heap().worker) {
            if (!heap().worker_error[0]) std::snprintf(heap().worker_error,sizeof(heap().worker_error),"%s",failure.c_str());
        } else { std::fprintf(stderr,"%s\n",failure.c_str()); std::exit(1); }
    }
}

// These adapters validate canonical native objects before any foreign access.
const char* lymar_aot_ffi_string(uint64_t value) {
    RuntimeGuard guard;
    if (!lymar_aot_string_receiver(value))
        throw std::runtime_error("FFI string argument must be a string");
    auto& record=heap().allocations.at(value);
    auto length=read_word(value,8);
    if(length>=record.size-24 || reinterpret_cast<const char*>(value+24)[length]!=0)
        throw std::runtime_error("Invalid FFI string terminator");
    return reinterpret_cast<const char*>(value+24);
}
uint64_t lymar_aot_ffi_list_size(uint64_t value) {
    RuntimeGuard guard;
    auto found=heap().allocations.find(value);
    // The low 32 bits hold the object type; typed primitive lists keep their
    // element kind in the high 32 bits, so compare the masked type only.
    if(found==heap().allocations.end() || found->second.dictionary || found->second.size<32 || (read_word(value)&0xffffffff)!=1)
        throw std::runtime_error("FFI arguments require a list");
    auto length=read_word(value,16), capacity=read_word(value,24), data=read_word(value,8);
    auto storage=heap().allocations.find(data);
    if(length>capacity || capacity>SIZE_MAX/8 || (length && (storage==heap().allocations.end() || storage->second.size<length*8)))
        throw std::runtime_error("Invalid FFI argument list storage");
    return length;
}
uint64_t lymar_aot_ffi_list_item(uint64_t value,uint64_t index) {
    RuntimeGuard guard;
    auto sz = lymar_aot_ffi_list_size(value);
    if(index>=sz) {
        uint64_t rva = 0;
#ifdef _WIN32
        HMODULE hMod = GetModuleHandleA(NULL);
        void* ra = __builtin_return_address(0);
        rva = (uint64_t)ra - (uint64_t)hMod;
#endif
        char msg[256];
        snprintf(msg, sizeof(msg), "FFI argument index out of bounds (index=%llu size=%llu val=%llx hdr=%llx RVA=+0x%llx)",
                 (unsigned long long)index, (unsigned long long)sz, (unsigned long long)value,
                 (unsigned long long)read_word(value), (unsigned long long)rva);
        throw std::runtime_error(msg);
    }
    // Return the canonical tagged LmValue word: typed primitive lists keep
    // raw int/bool elements that must be decoded via the header's
    // element-storage kind (high 32 bits of the header word).
    auto elem = read_word(read_word(value,8),index*8);
    return lymar_aot_list_elem_decode(elem, read_word(value) >> 32);
}
uint64_t lymar_aot_ffi_pointer(uint64_t value) {
    RuntimeGuard guard;
    if(lymar_aot_is_nil(value) || value == VAL_FALSE) return 0;
    if(value == VAL_TRUE) return 1;
    Word tag = value & TAG_MASK;
    if(tag == TAG_INT) return static_cast<uint64_t>(static_cast<int64_t>(value) >> 3);
    if(tag == TAG_IMMEDIATE) return 0;
    {
        // SMI/immediate words and unboxed scalars are explicit unsafe integer
        // addresses; heap words are validated below. Foreign pointers are
        // expected outside the managed heap and pass through raw.
    }
    auto found=heap().containing(value);
    if(found==heap().allocations.end()) {
        // Not a Lymar heap object. Foreign pointers are expected to live
        // outside the managed heap — code addresses, malloc'd C strings,
        // driver/library memory, stack addresses — and static kind tracking
        // cannot reliably distinguish them from heap objects (ffi.fnptr and
        // ffi.pubptr are `type` aliases of int). The tag-13 wrapper is the
        // opt-in tracking mechanism; anything unwrapped is a raw address.
        return value;
    }
    if(found->second.raw_memory) return value;
    // Selective FFI retention: track managed bases whose pointer escapes to
    // foreign code, pin them (and descendants) in the permanent region, and
    // record them for selective invalidation on teardown.
    shared_heap().ffi_escaped.insert(found->first);
    shared_heap().ffi_promoting = true;
    try { heap().promote(found->first, 0); }
    catch (...) { shared_heap().ffi_promoting = false; throw; }
    shared_heap().ffi_promoting = false;
    if(found->first!=value) {
        if((read_word(found->first) & 0xffffffff) == 11 && value >= found->first + 24 && value < found->first + found->second.size) {
            return value;
        }
        if(value >= found->first && value < found->first + found->second.size) {
            return value;
        }
        throw std::runtime_error("Invalid foreign object address");
    }
    if(found->second.size>=16 && read_word(value)==13) return read_word(value,8);
    if(found->second.size>=16 && (read_word(value)&0xffffffff)==5) return read_word(value,8);
    if(found->second.size>=40 && read_word(value)==15) {
        auto address=lymar_aot_frame_field_address(value,0);
        return lymar_aot_ffi_pointer(read_word(address));
    }
    if(found->second.size>=24 && read_word(value)==11) return value+24;
    throw std::runtime_error("Invalid foreign pointer object");
}
uint64_t lymar_aot_ffi_wrap(uint64_t pointer) {
    RuntimeGuard guard;
    if(!pointer) return lymar_aot_nil();
    auto value=lymar_aot_alloc(16); Word header[2]={13,pointer};
    std::memcpy(reinterpret_cast<void*>(value),header,sizeof(header));
    // ffi.fnptr/pubptr are `type` aliases of int, so every consumer slot is
    // scalar-classified and publishes no region GC edge. Under allocation
    // pressure the wrapper's region can retire while raw copies of its
    // address are still live (e.g. a WNDCLASSEX.lpfnWndProc stored via
    // ffi.store_ptr, or a symbol pointer awaiting foreign_call), and
    // lymar_aot_ffi_pointer would then fail open on the freed box. Pin the
    // 16-byte wrapper in the permanent region; lymar_aot_ffi_invalidate
    // still clears its payload on library/callback teardown.
    heap().promote(value, 0);
    return value;
}
void lymar_aot_ffi_invalidate(uint64_t pointer) {
    RuntimeGuard guard;
    std::vector<Word> to_release;
    for(auto& [value,record]:heap().allocations)
        if(!record.raw_memory && !record.dictionary && record.size==16 && read_word(value)==13 && read_word(value,8)==pointer) {
            Word zero=0;std::memcpy(reinterpret_cast<void*>(value+8),&zero,8);
            to_release.push_back(value);
        }
    for (Word w : to_release) heap().release(w);
}
void lymar_aot_ffi_teardown() {
    RuntimeGuard guard;
    auto& h = heap();
    auto& sh = shared_heap();
    // Move escaped objects (and their descendants) back to their original
    // regions so region exit can reclaim them, instead of leaving them pinned
    // in the permanent region.
    auto has_region = [&](Word id) {
        const auto& entries = h.regions.entries;
        auto it = std::lower_bound(entries.begin(), entries.end(), id,
            [](const auto& entry, Word value) { return entry.first < value; });
        return it != entries.end() && it->first == id;
    };
    for (const auto& [node, original] : sh.ffi_original_regions) {
        auto found = h.containing(node);
        if (found == h.allocations.end()) continue;
        auto& alloc = found->second;
        Word current = alloc.owner;
        if (current == original) continue;
        if (!has_region(original)) {
            // Original region is dead/absent. Never write a stale owner ID:
            // keep the object anchored in its current live region, or
            // re-anchor to the permanent region 0 if that is also gone.
            if (has_region(current)) {
                h.regions.at(current).members.insert(found->first);
            } else if (has_region(0)) {
                h.regions.at(0).members.insert(found->first);
                alloc.owner = 0;
            }
            continue;
        }
        if (has_region(current)) h.regions.at(current).members.erase(found->first);
        h.regions.at(original).members.insert(found->first);
        alloc.owner = original;
    }
    sh.ffi_original_regions.clear();
    for (Word base : sh.ffi_escaped) {
        // Revoke the allocation so any lingering reference fails validation.
        h.lifetimes.revoke(base);
    }
    sh.ffi_escaped.clear();
    sh.ffi_promoting = false;
}

// Bounds-checked raw read of a tracked heap allocation for the FFI adapter.
// Returns the byte count copied (0 when ptr is not a live heap object or the
// range exceeds the allocation), letting callers inspect object headers,
// string payloads, and list storage without exporting the heap internals.
uint64_t lymar_aot_heap_read(uint64_t ptr, uint64_t offset, void* out, uint64_t size) {
    RuntimeGuard guard;
    auto found=heap().allocations.find(ptr);
    if(found==heap().allocations.end() || found->second.raw_memory || found->second.dictionary) return 0;
    if(offset>found->second.size || size>found->second.size-offset) return 0;
    std::memcpy(out,reinterpret_cast<void*>(ptr+offset),size);
    return size;
}

uint64_t lymar_aot_ffi_infer_type(uint64_t value) {
    RuntimeGuard guard;
    if(lymar_aot_is_nil(value) || !is_heap_word(value)) return 6;
    auto found=heap().allocations.find(value);
    if(found!=heap().allocations.end() && !found->second.raw_memory && !found->second.dictionary && found->second.size>=16) {
        auto type=read_word(value);
        if(type==9) return 9;
        if(type>=5 && type<=8) return 6;
    }
    return 10;
}

uint64_t lymar_aot_ffi_list_integer(uint64_t value,uint64_t index) {
    RuntimeGuard guard;
    return lymar_aot_to_integer(lymar_aot_ffi_list_item(value,index));
}

extern "C" uint64_t lymar_aot_env_get_result(uint64_t buf, uint64_t len) {
    RuntimeGuard guard;
    auto& h = heap();
    // A failed environment lookup can surface as a negative syscall result;
    // reject it (and absurd lengths) before sizing an allocation from it.
    if ((int64_t)len <= 0 || len > (1u << 20)) return 2; // nil
    auto object = lymar_aot_alloc(25 + len);
    Word header[3] = {11, len, len};
    std::memcpy(reinterpret_cast<void*>(object), header, 24);
    if (len > 0 && buf != 0) {
        std::memcpy(reinterpret_cast<void*>(object + 24), reinterpret_cast<const void*>(buf), len);
    }
    *reinterpret_cast<char*>(object + 24 + len) = '\0';
    return object;
}

extern "C" uint64_t lymar_aot_make_env_list(uint64_t raw_env_block) {
    RuntimeGuard guard;
    auto& h = heap();
    std::vector<std::string> items;
    if (raw_env_block) {
        const char* p = reinterpret_cast<const char*>(raw_env_block);
        while (*p) {
            size_t len = std::strlen(p);
            if (len > 0 && *p != '=') {
                items.emplace_back(p, len);
            }
            p += len + 1;
        }
#ifdef _WIN32
        FreeEnvironmentStringsA(reinterpret_cast<LPCH>(raw_env_block));
#endif
    }
    auto string_object = [&](const std::string& bytes) {
        auto object = lymar_aot_alloc(25 + bytes.size());
        Word header[3] = {11, bytes.size(), bytes.size()};
        std::memcpy(reinterpret_cast<void*>(object), header, 24);
        std::memcpy(reinterpret_cast<void*>(object + 24), bytes.c_str(), bytes.size() + 1);
        return object;
    };
    auto pointer = lymar_aot_alloc(32);
    auto capacity = std::max<Word>(1, items.size());
    auto data = lymar_aot_alloc(capacity * 8);
    Word header[4] = {1, data, 0, capacity};
    std::memcpy(reinterpret_cast<void*>(pointer), header, 32);
    lymar_aot_edge(pointer + 8, data);
    for (const auto& item : items) {
        auto object = string_object(item);
        auto slot_data = read_word(pointer, 8);
        auto count = read_word(pointer, 16);
        if (count >= capacity) break;
        std::memcpy(reinterpret_cast<void*>(slot_data + count * 8), &object, 8);
        lymar_aot_edge(slot_data + count * 8, object);
        ++count;
        std::memcpy(reinterpret_cast<void*>(pointer + 16), &count, 8);
    }
    return pointer;
}

uint64_t lymar_aot_numeric_binary(uint64_t left,uint64_t right,uint64_t operation) {
    RuntimeGuard guard;
    auto& h=heap();
    auto number=[&](__int128 value) {
        if(value>=MIN_SMI && value<=MAX_SMI) return tag_int_word(static_cast<int64_t>(value));
        if(value>=INT64_MIN && value<=INT64_MAX) return lymar_aot_box_i64(static_cast<int64_t>(value));
        auto object=lymar_aot_alloc(32);Word type=7;
        std::memcpy(reinterpret_cast<void*>(object),&type,8);std::memcpy(reinterpret_cast<void*>(object+16),&value,16);
        return object;
    };
    auto a=integer_number(left),b=integer_number(right);
    if(a && b) {
        __int128 value=0;bool valid=false;
        constexpr __int128 kMin=std::numeric_limits<__int128>::min();
        if(operation<=1) valid=LM::Memory::add_integer(*a,*b,value,operation==1);
        else if(operation==2) valid=!__builtin_mul_overflow(*a,*b,&value);
        else if(operation==3) {if(*b!=0 && !(*a==kMin && *b==-1)) {value=*a / *b;valid=true;}}
        else if(operation==4) {if(*b!=0) {value=(*a==kMin && *b==-1)?0:*a % *b;valid=true;}}
        else throw std::runtime_error("Invalid numeric operation");
        if(valid) return number(value);
        return lymar_aot_nil();
    }
    auto floating=[&](Word value) {return is_heap_word(value) && !heap().allocations.at(value).raw_memory && !heap().allocations.at(value).dictionary && heap().allocations.at(value).size>=16 && (read_word(value)&0xffffffff)==9;};
    if((a || floating(left)) && (b || floating(right))) {
        auto x=lymar_aot_to_float(left),y=lymar_aot_to_float(right);
        auto nil_result=[&](){return lymar_aot_nil();};
        if(operation==3) {if(y==0.0) return nil_result();return lymar_aot_box_float(x/y);}
        if(operation==4) {if(y==0.0) return nil_result();return lymar_aot_box_float(std::fmod(x,y));}
        return lymar_aot_box_float(operation==0?x+y:operation==1?x-y:x*y);
    }
    if(operation==0 && is_heap_word(left) && is_heap_word(right)) {
        auto* x=string_data(left);auto* y=string_data(right);
        if(x && y) {
            auto nx=read_word(left,8),ny=read_word(right,8);
            if(nx>SIZE_MAX-25-ny) throw std::overflow_error("String concatenation size overflow");
            auto value=lymar_aot_alloc(25+nx+ny);Word header[3]={11,nx+ny,nx+ny};std::memcpy(reinterpret_cast<void*>(value),header,24);
            std::memcpy(reinterpret_cast<void*>(value+24),x,nx);std::memcpy(reinterpret_cast<void*>(value+24+nx),y,ny+1);return value;
        }
        auto list=[&](Word value) {auto found=h.allocations.find(value);return found!=h.allocations.end() && !found->second.raw_memory && !found->second.dictionary && found->second.size>=32 && read_word(value)==1;};
        if(list(left) && list(right)) {
            auto nx=lymar_aot_ffi_list_size(left),ny=lymar_aot_ffi_list_size(right);
            if(nx>SIZE_MAX/8-ny) throw std::overflow_error("List concatenation size overflow");
            auto count=nx+ny,storage=lymar_aot_alloc(std::max<Word>(8,count*8)),value=lymar_aot_alloc(32);
            Word header[4]={1,storage,count,count};std::memcpy(reinterpret_cast<void*>(value),header,32);lymar_aot_edge(value+8,storage);
            for(Word index=0;index<count;++index) {auto source=index<nx?left:right,position=index<nx?index:index-nx;auto word=lymar_aot_ffi_list_item(source,position);std::memcpy(reinterpret_cast<void*>(storage+8*index),&word,8);lymar_aot_edge(storage+8*index,word);}
            return value;
        }
    }
    return lymar_aot_nil();
}

// 128-bit bitwise/shift for erased-word operands. integer_number() widens raw
// ints, u64/i64 boxes and i128/u128 boxes to __int128; results reuse the
// numeric_binary boxing contract (raw word while the value fits i64, type-7
// heap box beyond). operation: 0=& 1=| 2=^ 3=<< 4=>>. Shift counts outside
// [0,128) yield zero, matching the VM's [0,64) convention at 64-bit width.
uint64_t lymar_aot_bitwise(uint64_t left,uint64_t right,uint64_t operation) {
    RuntimeGuard guard;
    auto& h=heap();
    auto a=integer_number(left),b=integer_number(right);
    if(!a || !b) { return 0; }
    int64_t amount=static_cast<int64_t>(*b);
    __int128 value=0;
    if(operation==0) value=*a & *b;
    else if(operation==1) value=*a | *b;
    else if(operation==2) value=*a ^ *b;
    else if(operation==3) value=(amount<0||amount>=128)?__int128(0):static_cast<__int128>(static_cast<unsigned __int128>(*a)<<amount);
    else if(operation==4) {
        if(amount<0||amount>=128) value=0;
        else {
            bool uns=is_heap_word(left) && (read_word(left)&0xffffffff)==8;
            value=uns?static_cast<__int128>(static_cast<unsigned __int128>(*a)>>amount):(*a>>amount);
        }
    } else { return 0; }
    if(value>=MIN_SMI && value<=MAX_SMI) return tag_int_word(static_cast<int64_t>(value));
    if(value>=INT64_MIN && value<=INT64_MAX) return tag_int_word(static_cast<int64_t>(value));
    auto object=lymar_aot_alloc(32);Word type=7;
    std::memcpy(reinterpret_cast<void*>(object),&type,8);std::memcpy(reinterpret_cast<void*>(object+16),&value,16);
    return object;
}

}


extern "C" uint64_t lymar_aot_peak_rss_kb() {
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

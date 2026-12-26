#pragma once

#include "contracts.hh"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace LM {
namespace Memory {

constexpr size_t MIN_ALLOC_SIZE = 4;
constexpr size_t POOL_CHUNK_SIZE = 128;

// Private allocator prefix; canonical language object headers remain unchanged.
struct alignas(std::max_align_t) AllocationHeader {
    size_t size;
    uint16_t poolIndex;      // 2 bytes (which pool this came from)
    uint16_t flags;          // 2 bytes (alignment, etc.)
    void* base;
};

struct MemoryChunk {
    void* base;
    size_t count;
    size_t free_count;
};

class MemoryPool {
private:
    std::vector<void*> freeBlocks;
    std::vector<MemoryChunk> allocatedChunks;  // Track chunks for cleanup
    size_t blockSize;
    size_t freeCount;
    // TEMP DIAGNOSTIC (LYMAR_POOL_DIAG): catch double-free / foreign-free at
    // the first bad release instead of at the later cascaded corruption.
    bool diag = std::getenv("LYMAR_POOL_DIAG") != nullptr;
    std::unordered_set<void*> diag_inflight;

    // Use a simple spinlock for better performance
    std::atomic_flag lock = ATOMIC_FLAG_INIT;

    void spinLock() {
        while (lock.test_and_set(std::memory_order_acquire)) {
            // Spin
        }
    }

    void spinUnlock() {
        lock.clear(std::memory_order_release);
    }

public:
    MemoryPool(size_t blockSize, size_t initialSize)
        : blockSize(blockSize), freeCount(0) {
        freeBlocks.reserve(initialSize);
        expandPool(initialSize);
    }

    ~MemoryPool() {
        for (auto& chunk : allocatedChunks) {
            std::free(chunk.base);
        }
    }

    void expandPool(size_t count) {
        // Allocate one large chunk and subdivide it
        size_t chunkSize = blockSize * count;
        void* chunk = std::malloc(chunkSize);
        if (!chunk) return;
        if (std::getenv("LYMAR_TRACE_CHUNKS")) std::fprintf(stderr, "[CHUNK+] blockSize=%zu base=%p count=%zu end=%p\n", blockSize, chunk, count, static_cast<char*>(chunk) + chunkSize);

        allocatedChunks.push_back(MemoryChunk{chunk, count, count});

        // Subdivide the chunk into blocks
        char* ptr = static_cast<char*>(chunk);
        for (size_t i = 0; i < count; ++i) {
            freeBlocks.push_back(ptr);
            ptr += blockSize;
        }
        freeCount += count;
    }

    void* allocate() {
        spinLock();

        if (freeBlocks.empty()) {

            // Expand pool by 50% when exhausted
            size_t expandSize = std::max(size_t(32), allocatedChunks.size() * POOL_CHUNK_SIZE / 2);
            try { expandPool(expandSize); }
            catch (...) { spinUnlock(); throw; }

            if (freeBlocks.empty()) {
                spinUnlock();
                return nullptr;
            }
        }

        void* block = freeBlocks.back();
        freeBlocks.pop_back();
        freeCount--;
        // Account for reuse so a chunk is only freed when truly empty.
        for (auto& ch : allocatedChunks) {
            char* base = static_cast<char*>(ch.base);
            if (block >= base && block < base + blockSize * ch.count) {
                if (ch.free_count > 0) ch.free_count--;
                break;
            }
        }
        if (diag) diag_inflight.insert(block);

        spinUnlock();
        return block;
    }

    void deallocate(void* ptr) {
        if (!ptr) return;

        spinLock();
        if (diag) {
            if (!diag_inflight.erase(ptr)) {
                std::fprintf(stderr,
                    "[POOL DIAG] block %p not inflight (double free or foreign block, blockSize=%zu)\n",
                    ptr, blockSize);
                std::abort();
            }
        }
        try { freeBlocks.push_back(ptr); }
        catch (...) { spinUnlock(); throw; }
        freeCount++;

        // Find the chunk that owns ptr and bump its free count. When a chunk
        // becomes entirely free and at least one other chunk remains, release
        // the chunk's backing memory to the OS to keep peak RSS bounded.
        for (auto it = allocatedChunks.begin(); it != allocatedChunks.end(); ++it) {
            char* base = static_cast<char*>(it->base);
            if (ptr >= base && ptr < base + blockSize * it->count) {
                it->free_count++;
                if (it->free_count == it->count && allocatedChunks.size() > 1) {
                    // Remove this chunk's blocks from freeBlocks.
                    void* chunk_base = it->base;
                    size_t chunk_count = it->count;
                    if (std::getenv("LYMAR_TRACE_CHUNKS")) std::fprintf(stderr, "[CHUNK-] blockSize=%zu base=%p count=%zu\n", blockSize, chunk_base, chunk_count);
                    freeBlocks.erase(
                        std::remove_if(freeBlocks.begin(), freeBlocks.end(),
                            [chunk_base, chunk_count, this](void* b) {
                                char* cb = static_cast<char*>(chunk_base);
                                return b >= cb && b < cb + blockSize * chunk_count;
                            }),
                        freeBlocks.end());
                    std::free(chunk_base);
                    freeCount -= chunk_count;
                    allocatedChunks.erase(it);
                }
                break;
            }
        }

        spinUnlock();
    }

    size_t getFreeCount() const { return freeCount; }
    size_t getBlockSize() const { return blockSize; }
};

class DefaultAllocator {
private:
    static constexpr size_t NUM_POOLS = 11;  // 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096 bytes
    std::array<std::unique_ptr<MemoryPool>, NUM_POOLS> memoryPools;

    // Size to pool index lookup
    uint8_t sizeToPoolIndex(size_t size) const {
        if (size <= 4) return 0;
        if (size <= 8) return 1;
        if (size <= 16) return 2;
        if (size <= 32) return 3;
        if (size <= 64) return 4;
        if (size <= 128) return 5;
        if (size <= 256) return 6;
        if (size <= 512) return 7;
        if (size <= 1024) return 8;
        if (size <= 2048) return 9;
        if (size <= 4096) return 10;
        return 255;  // Not in pool
    }

public:
    DefaultAllocator() {
        size_t poolSize = MIN_ALLOC_SIZE;
        for (size_t i = 0; i < NUM_POOLS; ++i) {
            memoryPools[i] = std::make_unique<MemoryPool>(poolSize, POOL_CHUNK_SIZE);
            poolSize *= 2;
        }
    }

    void* allocate(size_t size, size_t alignment = alignof(std::max_align_t)) {
        // Add header size
        if (!alignment || (alignment & (alignment - 1))) throw std::invalid_argument("Invalid allocation alignment");
        alignment = std::max(alignment, alignof(std::max_align_t));
        if (size > SIZE_MAX - sizeof(AllocationHeader) - alignment) throw std::bad_alloc();
        size_t totalSize = size + sizeof(AllocationHeader);
        if (alignment > alignof(std::max_align_t)) {
            auto base = std::malloc(totalSize + alignment);
            if (!base) return nullptr;
            auto address = (reinterpret_cast<uintptr_t>(base) + sizeof(AllocationHeader) + alignment - 1) & ~(alignment - 1);
            auto* header = reinterpret_cast<AllocationHeader*>(address) - 1;
            header->size = size; header->poolIndex = 255; header->flags = 0; header->base = base;
            return reinterpret_cast<void*>(address);
        }

        uint8_t poolIdx = sizeToPoolIndex(totalSize);

        void* mem = nullptr;
        if (poolIdx < NUM_POOLS) {
            mem = memoryPools[poolIdx]->allocate();
        }

        if (!mem) {
            // Fallback to system allocator for large allocations
            mem = std::malloc(totalSize);
            if (!mem) return nullptr;
            poolIdx = 255;  // Mark as system allocated
        }

        // Setup header
        AllocationHeader* header = static_cast<AllocationHeader*>(mem);
        header->size = size;
        header->poolIndex = poolIdx;
        header->flags = 0;
        header->base = mem;

        // Return pointer after header
        return static_cast<char*>(mem) + sizeof(AllocationHeader);
    }

    void deallocate(void* ptr, size_t size) {
        if (!ptr) return;

        // Get header
        void* mem = static_cast<char*>(ptr) - sizeof(AllocationHeader);
        AllocationHeader* header = static_cast<AllocationHeader*>(mem);

        uint8_t poolIdx = header->poolIndex;

        if (poolIdx < NUM_POOLS) {
            memoryPools[poolIdx]->deallocate(mem);
        } else {
            std::free(header->base);
        }
    }

    void deallocate(void* ptr) {
        if (!ptr) return;

        void* mem = static_cast<char*>(ptr) - sizeof(AllocationHeader);
        AllocationHeader* header = static_cast<AllocationHeader*>(mem);
        deallocate(ptr, header->size);
    }
};

// Raw unmanaged allocation entry point used by the VM's memory.* LIR ops.
// The enclosing MemoryManager template is retained for API compatibility;
// only the Unsafe surface is instantiated by callers.
template<typename Allocator = DefaultAllocator>
class MemoryManager {
public:
    class Unsafe {
        static DefaultAllocator& allocator() { static DefaultAllocator value; return value; }
    public:
        static void* allocate(std::size_t size, std::size_t alignment = alignof(std::max_align_t)) {
            return allocator().allocate(size, alignment);
        }

        static void deallocate(void* ptr) noexcept {
            allocator().deallocate(ptr);
        }

        static void* resize(void* ptr, std::size_t new_size,
                           std::size_t alignment = alignof(std::max_align_t)) {
            void* new_ptr = allocator().allocate(new_size, alignment);
            if (ptr) {
                auto* header = reinterpret_cast<AllocationHeader*>(ptr) - 1;
                if (!new_ptr) throw std::bad_alloc();
                std::memcpy(new_ptr, ptr, std::min(new_size, header->size));
                allocator().deallocate(ptr);
            }
            return new_ptr;
        }
    };
};

} // namespace LM
} // namespace Memory

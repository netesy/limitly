#pragma once
#include "model.hh"
#include <cstdint>
#include <atomic>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace LM::Memory {
// Capability tokens are never pointer values. A new capability has a globally
// unique identity across runtime registries, including after reset/address reuse.
// Registries are confined to an owning VM/thread; sharing requires its lock.
class LifetimeRegistry {
    struct Allocation { uint64_t generation; uint64_t readers = 0; bool writer = false; };
    struct Reference {
        uintptr_t address;
        uint64_t generation, region, previous = 0, next = 0;
        bool writable;
        // Session epoch captured at borrow creation. A VM reset bumps the
        // global session epoch so any reference created before the reset fails
        // validation before dereference, even if its token or address is reused.
        uint64_t session_epoch = 0;
        // Monotonic borrow-creation order shared with AOT allocation marks so
        // a scratch-region rewind can retire exactly the borrows created
        // inside one loop iteration.
        uint64_t seq = 0;
    };
    std::unordered_map<uintptr_t, Allocation> allocations_;
    std::unordered_map<uint64_t, Reference> references_;
    mutable std::recursive_mutex mutex_;
    std::unordered_map<uint64_t, uint64_t> region_heads_;
    uint64_t order_ = 0;
    // Per-registry session epoch. Resetting this registry bumps only its own
    // epoch, so resetting one VM/worker registry cannot invalidate references
    // held by unrelated registries.
    uint64_t session_epoch_ = 1;
    static uint64_t fresh() {
        // Shared identities also reject tokens supplied to another VM/thread.
        // Saturating CAS refuses exhaustion without ever wrapping the counter.
        static std::atomic<uint64_t> sequence{1};
        auto candidate = sequence.load(std::memory_order_relaxed);
        for (;;) {
            if (candidate == std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("Memory capability identity exhausted");
            if (sequence.compare_exchange_weak(candidate, candidate + 1,
                    std::memory_order_relaxed, std::memory_order_relaxed)) return candidate;
        }
    }

public:
    // The owning VM supplies synchronization. This query selects the registry;
    // resolve still checks generation and permission and must not be bypassed.
    bool has_reference(uint64_t token) const { std::lock_guard<std::recursive_mutex> lock(mutex_); return references_.count(token) != 0; }
    // Shared frontier for allocation and borrow creation order. AOT scratch
    // regions mark this value and rewind everything created after it.
    uint64_t tick() { std::lock_guard<std::recursive_mutex> lock(mutex_); return ++order_; }
    uint64_t order() const { std::lock_guard<std::recursive_mutex> lock(mutex_); return order_; }
    void adopt(uintptr_t address) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!address || allocations_.count(address)) return;
        allocations_.emplace(address, Allocation{fresh()});
    }
    void revoke(uintptr_t address) { std::lock_guard<std::recursive_mutex> lock(mutex_); allocations_.erase(address); }
    void reset() { std::lock_guard<std::recursive_mutex> lock(mutex_); allocations_.clear(); references_.clear(); region_heads_.clear(); ++session_epoch_; } // capability identities never reset
    uint64_t borrow(uintptr_t address, bool writable, uint64_t region = 0) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto found = allocations_.find(address);
        if (found == allocations_.end()) throw std::runtime_error("Borrow of unowned allocation");
        auto& allocation = found->second;
        if (allocation.writer || (writable && allocation.readers))
            throw std::runtime_error("Conflicting memory borrow");
        auto token = fresh();
        auto [head, inserted] = region_heads_.try_emplace(region, 0);
        try { references_.emplace(token, Reference{address, allocation.generation, region, 0, head->second, writable, session_epoch_, ++order_}); }
        catch (...) { if (inserted) region_heads_.erase(head); throw; }
        if (head->second) references_.at(head->second).previous = token;
        head->second = token;
        if (writable) allocation.writer = true; else ++allocation.readers;
        return token;
    }
    uintptr_t resolve(uint64_t token, bool write = false) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto ref = references_.find(token);
        if (ref == references_.end()) throw std::runtime_error("Invalid memory reference");
        auto allocation = allocations_.find(ref->second.address);
        if (allocation == allocations_.end() || !same_generation(ref->second.generation, allocation->second.generation))
            throw std::runtime_error("Expired memory reference");
        if (ref->second.session_epoch != session_epoch_)
            throw std::runtime_error("Stale memory reference across reset");
        if (write && !ref->second.writable) throw std::runtime_error("Write through immutable borrow");
        return ref->second.address;
    }
    void end_borrow(uint64_t token) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto ref = references_.find(token);
        if (ref == references_.end()) throw std::runtime_error("Invalid memory reference release");
        auto allocation = allocations_.find(ref->second.address);
        if (allocation != allocations_.end() && same_generation(ref->second.generation, allocation->second.generation)) {
            if (ref->second.writable) allocation->second.writer = false;
            else --allocation->second.readers;
        }
        auto scope = ref->second.region;
        auto previous = ref->second.previous, next = ref->second.next;
        if (previous) references_.at(previous).next = next;
        else if (next) region_heads_.at(scope) = next;
        else region_heads_.erase(scope);
        if (next) references_.at(next).previous = previous;
        references_.erase(ref);
    }
    void end_region(uint64_t region) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        for (;;) {
            auto head = region_heads_.find(region);
            if (head == region_heads_.end()) return;
            end_borrow(head->second);
        }
    }
    // Ends only the borrows scoped to `region` created after `seq`. Region
    // lists are prepended newest-first and seq is monotonic, so post-mark
    // borrows always form a prefix of the list.
    std::vector<uint64_t> end_region_since(uint64_t region, uint64_t seq) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        std::vector<uint64_t> ended;
        for (;;) {
            auto head = region_heads_.find(region);
            if (head == region_heads_.end()) break;
            auto ref = references_.find(head->second);
            if (ref == references_.end() || ref->second.seq <= seq) break;
            ended.push_back(head->second);
            end_borrow(head->second);
        }
        return ended;
    }
    uint64_t reference_region(uint64_t token) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        (void)resolve(token);
        return references_.at(token).region;
    }
    uint64_t move_reference(uint64_t token, uint64_t region) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto ref_it = references_.find(token);
        if (ref_it == references_.end()) throw std::runtime_error("Invalid memory reference");
        auto address = ref_it->second.address;
        auto writable = ref_it->second.writable;
        auto generation = ref_it->second.generation;
        auto old_region = ref_it->second.region;
        auto previous = ref_it->second.previous;
        auto next = ref_it->second.next;
        auto seq = ref_it->second.seq;
        auto session_epoch = ref_it->second.session_epoch;
        auto alloc_it = allocations_.find(address);
        if (alloc_it == allocations_.end() || !same_generation(generation, alloc_it->second.generation))
            throw std::runtime_error("Expired memory reference");
        if (session_epoch != session_epoch_)
            throw std::runtime_error("Stale memory reference across reset");

        end_borrow(token);
        try {
            return borrow(address, writable, region);
        } catch (...) {
            // Restore the original reference so the capability is not lost.
            auto a = allocations_.find(address);
            if (a != allocations_.end() && same_generation(generation, a->second.generation)) {
                if (writable) a->second.writer = true;
                else ++a->second.readers;
            }
            auto head = region_heads_.find(old_region);
            if (head == region_heads_.end()) {
                region_heads_.emplace(old_region, 0);
                head = region_heads_.find(old_region);
            }
            references_.emplace(token, Reference{address, generation, old_region, previous, next, writable, session_epoch, seq});
            if (previous) references_.at(previous).next = token;
            if (next) references_.at(next).previous = token;
            if (!previous) head->second = token;
            throw;
        }
    }
    void consume(uintptr_t address) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto found = allocations_.find(address);
        if (found == allocations_.end()) throw std::runtime_error("Consume of unowned allocation");
        if (found->second.writer || found->second.readers)
            throw std::runtime_error("Consume while borrowed");
        found->second.generation = fresh();
    }
};
} // namespace LM::Memory

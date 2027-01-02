#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace LM::Memory {

class StructuredConcurrencyState {
public:
    struct StripDescriptor {
        uint64_t slab_id;
        uint64_t offset;
        uint64_t length;
        uint64_t generation;
    };

private:
    struct Strip {
        uint64_t arena;
        uint64_t slab_id;
        uint64_t offset;
        uint64_t length;
        uint64_t generation;
        uint64_t deadline_ns;
        uint64_t region;
        std::thread::id thread;
    };
    struct Slab {
        uint64_t id;
        uint64_t capacity;
        std::unique_ptr<std::byte[]> storage;
        std::map<uint64_t, uint64_t> free_ranges;
        std::unordered_map<uint64_t, uint64_t> generations;
    };
    struct Lease {
        uint64_t handle;
        uint64_t grace_ns;
        uint64_t region;
        std::thread::id thread;
        std::function<void()> close;
    };

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::unordered_map<uint64_t, Strip> strips_;
    std::unordered_map<uint64_t, std::vector<Slab>> arenas_;
    std::vector<Lease> leases_;
    std::unordered_set<uint64_t> closing_leases_;
    std::unordered_set<uint64_t> closed_leases_;
    uint64_t next_slab_id_ = 1;
    std::atomic<bool> used_{false};

    static uint64_t next_token() {
        static std::atomic<uint64_t> next{1};
        auto value = next.load(std::memory_order_relaxed);
        for (;;) {
            if (value == std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("strip generation exhausted");
            if (next.compare_exchange_weak(value, value + 1,
                    std::memory_order_relaxed, std::memory_order_relaxed))
                return value;
        }
    }

    static uint64_t monotonic_now_ns() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    bool has_active_strips(uint64_t arena) const {
        return std::any_of(strips_.begin(), strips_.end(),
            [arena](const auto& entry) { return entry.second.arena == arena; });
    }

    Slab* find_slab_locked(uint64_t arena, uint64_t slab_id) {
        auto it = arenas_.find(arena);
        if (it == arenas_.end()) return nullptr;
        auto slab = std::find_if(it->second.begin(), it->second.end(),
            [slab_id](const Slab& candidate) { return candidate.id == slab_id; });
        return slab == it->second.end() ? nullptr : &*slab;
    }

    void recycle_strip_locked(const Strip& strip) {
        auto* slab = find_slab_locked(strip.arena, strip.slab_id);
        if (!slab) return;
        auto next = slab->free_ranges.lower_bound(strip.offset);
        uint64_t offset = strip.offset;
        uint64_t length = strip.length;
        if (next != slab->free_ranges.begin()) {
            auto previous = std::prev(next);
            if (previous->first + previous->second == offset) {
                offset = previous->first;
                length += previous->second;
                slab->free_ranges.erase(previous);
            }
        }
        next = slab->free_ranges.lower_bound(offset);
        if (next != slab->free_ranges.end() && offset + length == next->first) {
            length += next->second;
            slab->free_ranges.erase(next);
        }
        slab->free_ranges.emplace(offset, length);
    }

public:
    uint64_t acquire(uint64_t arena, uint64_t length, uint64_t deadline_ns,
                     uint64_t region) {
        if (!arena) throw std::invalid_argument("strip arena must be nonzero");
        if (!length) throw std::invalid_argument("strip length must be positive");
        if (deadline_ns && deadline_ns <= monotonic_now_ns())
            throw std::runtime_error("strip acquisition deadline has expired");

        std::lock_guard lock(mutex_);
        used_.store(true, std::memory_order_release);
        if (deadline_ns && deadline_ns <= monotonic_now_ns())
            throw std::runtime_error("strip acquisition deadline has expired");
        if (closing_leases_.count(arena) || closed_leases_.count(arena))
            throw std::runtime_error("cannot acquire a strip from a closing lease");
        auto& slabs = arenas_[arena];
        Slab* selected = nullptr;
        uint64_t offset = 0;
        for (auto& slab : slabs) {
            auto free_range = std::find_if(slab.free_ranges.begin(),
                slab.free_ranges.end(), [length](const auto& range) {
                    return range.second >= length;
                });
            if (free_range == slab.free_ranges.end()) continue;
            selected = &slab;
            offset = free_range->first;
            const auto available = free_range->second;
            slab.free_ranges.erase(free_range);
            if (available > length)
                slab.free_ranges.emplace(offset + length, available - length);
            break;
        }
        if (!selected) {
            if (length > std::numeric_limits<size_t>::max())
                throw std::overflow_error("strip length exceeds addressable memory");
            const uint64_t capacity = std::max<uint64_t>(64 * 1024, length);
            if (capacity > std::numeric_limits<size_t>::max())
                throw std::overflow_error("strip slab exceeds addressable memory");
            if (next_slab_id_ == std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("strip slab identifiers exhausted");
            Slab slab{next_slab_id_++, capacity,
                std::make_unique<std::byte[]>(static_cast<size_t>(capacity)), {}, {}};
            slab.free_ranges.emplace(0, capacity);
            slabs.push_back(std::move(slab));
            selected = &slabs.back();
            selected->free_ranges.erase(0);
            if (capacity > length)
                selected->free_ranges.emplace(length, capacity - length);
        }
        auto& slot_generation = selected->generations[offset];
        if (slot_generation == std::numeric_limits<uint64_t>::max()) {
            recycle_strip_locked(Strip{arena, selected->id, offset, length, 0,
                deadline_ns, region, std::this_thread::get_id()});
            throw std::overflow_error("strip slot generation exhausted");
        }
        ++slot_generation;
        const auto token = next_token();
        strips_.emplace(token, Strip{arena, selected->id, offset, length,
            slot_generation, deadline_ns, region, std::this_thread::get_id()});
        return token;
    }

    StripDescriptor describe(uint64_t arena, uint64_t generation_token) const {
        std::lock_guard lock(mutex_);
        auto strip = strips_.find(generation_token);
        if (strip == strips_.end() || strip->second.arena != arena)
            throw std::runtime_error("strip generation mismatch or already released");
        return {strip->second.slab_id, strip->second.offset, strip->second.length,
                strip->second.generation};
    }

    std::byte* resolve(uint64_t arena, uint64_t generation_token,
                       uint64_t offset, uint64_t length) {
        std::lock_guard lock(mutex_);
        auto strip = strips_.find(generation_token);
        if (strip == strips_.end() || strip->second.arena != arena)
            throw std::runtime_error("strip generation mismatch or already released");
        if (offset > strip->second.length ||
            length > strip->second.length - offset)
            throw std::out_of_range("strip access exceeds its leased range");
        auto* slab = find_slab_locked(arena, strip->second.slab_id);
        if (!slab || !slab->storage ||
            slab->generations[strip->second.offset] != strip->second.generation)
            throw std::runtime_error("strip slot generation mismatch");
        return slab->storage.get() + strip->second.offset + offset;
    }

    void release(uint64_t arena, uint64_t generation_token) {
        std::lock_guard lock(mutex_);
        auto strip = strips_.find(generation_token);
        if (strip == strips_.end() || strip->second.arena != arena)
            throw std::runtime_error("strip generation mismatch or already released");
        recycle_strip_locked(strip->second);
        strips_.erase(strip);
        changed_.notify_all();
    }

    void release_region(uint64_t region) {
        if (!used_.load(std::memory_order_acquire)) return;
        const auto thread = std::this_thread::get_id();
        std::vector<Lease> leases;
        {
            std::lock_guard lock(mutex_);
            for (auto lease = leases_.begin(); lease != leases_.end();) {
                if (lease->thread == thread && lease->region == region) {
                    leases.push_back(std::move(*lease));
                    lease = leases_.erase(lease);
                } else {
                    ++lease;
                }
            }
        }

        std::exception_ptr cleanup_failure;
        for (auto lease = leases.rbegin(); lease != leases.rend(); ++lease) {
            try {
                close_lease(lease->handle, lease->grace_ns, lease->close);
            } catch (...) {
                if (!cleanup_failure) cleanup_failure = std::current_exception();
            }
        }

        {
            std::lock_guard lock(mutex_);
            for (auto strip = strips_.begin(); strip != strips_.end();) {
                if (strip->second.thread == thread && strip->second.region == region) {
                    recycle_strip_locked(strip->second);
                    strip = strips_.erase(strip);
                } else
                    ++strip;
            }
        }
        changed_.notify_all();
        if (cleanup_failure) std::rethrow_exception(cleanup_failure);
    }

    void register_lease(uint64_t handle, uint64_t grace_ns, uint64_t region,
                        std::function<void()> close) {
        if (!handle) throw std::invalid_argument("lease handle must be nonzero");
        if (!close) throw std::invalid_argument("lease close action is empty");
        std::lock_guard lock(mutex_);
        used_.store(true, std::memory_order_release);
        if (closing_leases_.count(handle) || closed_leases_.count(handle))
            throw std::runtime_error("cannot register an already closing lease");
        const auto thread = std::this_thread::get_id();
        if (std::any_of(leases_.begin(), leases_.end(), [&](const Lease& lease) {
                return lease.handle == handle && lease.thread == thread;
            })) {
            throw std::runtime_error("lease already has a region cleanup");
        }
        leases_.push_back(Lease{handle, grace_ns, region, thread, std::move(close)});
    }

    template <typename Close>
    void close_lease(uint64_t lease, uint64_t grace_ns, Close&& close) {
        if (!lease) throw std::invalid_argument("lease handle must be nonzero");
        bool drained = false;
        {
            std::unique_lock lock(mutex_);
            if (closed_leases_.count(lease) || !closing_leases_.insert(lease).second)
                throw std::runtime_error("lease is already closing");

            const auto grace = std::chrono::nanoseconds(
                static_cast<int64_t>(std::min<uint64_t>(
                    grace_ns, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))));
            drained = changed_.wait_for(lock, grace,
                [&] { return !has_active_strips(lease); });
            if (!drained) {
                for (auto strip = strips_.begin(); strip != strips_.end();) {
                    if (strip->second.arena == lease) strip = strips_.erase(strip);
                    else ++strip;
                }
            }
        }

        try {
            close();
        } catch (...) {
            std::lock_guard lock(mutex_);
            closing_leases_.erase(lease);
            changed_.notify_all();
            throw;
        }

        std::lock_guard lock(mutex_);
        closing_leases_.erase(lease);
        closed_leases_.insert(lease);
        arenas_.erase(lease);
        changed_.notify_all();
    }
};

inline StructuredConcurrencyState& structured_concurrency_state() {
    static StructuredConcurrencyState state;
    return state;
}

} // namespace LM::Memory

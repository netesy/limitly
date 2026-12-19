#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace LM::Memory {

class StructuredConcurrencyState {
    struct Strip {
        uint64_t arena;
        uint64_t length;
        uint64_t deadline_ns;
        uint64_t region;
        std::thread::id thread;
    };

    std::mutex mutex_;
    std::condition_variable changed_;
    std::unordered_map<uint64_t, Strip> strips_;
    std::unordered_set<uint64_t> closing_leases_;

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

public:
    uint64_t acquire(uint64_t arena, uint64_t length, uint64_t deadline_ns,
                     uint64_t region) {
        if (!arena) throw std::invalid_argument("strip arena must be nonzero");
        if (!length) throw std::invalid_argument("strip length must be positive");
        if (deadline_ns && deadline_ns <= monotonic_now_ns())
            throw std::runtime_error("strip acquisition deadline has expired");

        std::lock_guard lock(mutex_);
        if (closing_leases_.count(arena))
            throw std::runtime_error("cannot acquire a strip from a closing lease");
        const auto token = next_token();
        strips_.emplace(token, Strip{arena, length, deadline_ns, region,
                                     std::this_thread::get_id()});
        return token;
    }

    void release(uint64_t arena, uint64_t generation_token) {
        std::lock_guard lock(mutex_);
        auto strip = strips_.find(generation_token);
        if (strip == strips_.end() || strip->second.arena != arena)
            throw std::runtime_error("strip generation mismatch or already released");
        strips_.erase(strip);
        changed_.notify_all();
    }

    void release_region(uint64_t region) {
        const auto thread = std::this_thread::get_id();
        std::lock_guard lock(mutex_);
        for (auto strip = strips_.begin(); strip != strips_.end();) {
            if (strip->second.thread == thread && strip->second.region == region)
                strip = strips_.erase(strip);
            else
                ++strip;
        }
        changed_.notify_all();
    }

    template <typename Close>
    void close_lease(uint64_t lease, uint64_t grace_ns, Close&& close) {
        if (!lease) throw std::invalid_argument("lease handle must be nonzero");
        {
            std::unique_lock lock(mutex_);
            if (!closing_leases_.insert(lease).second)
                throw std::runtime_error("lease is already closing");

            const auto grace = std::chrono::nanoseconds(
                static_cast<int64_t>(std::min<uint64_t>(
                    grace_ns, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))));
            const auto drained = changed_.wait_for(lock, grace,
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
        changed_.notify_all();
    }
};

inline StructuredConcurrencyState& structured_concurrency_state() {
    static StructuredConcurrencyState state;
    return state;
}

} // namespace LM::Memory

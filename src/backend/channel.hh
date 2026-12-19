#ifndef CHANNEL_H
#define CHANNEL_H
#include "task.hh"
#include "fiber.hh"
#include <queue>
#include <cstddef>
#include <mutex>
#include <condition_variable>
#include <stdexcept>
namespace LM {
namespace Backend {
// Unbounded MPMC channel. send/offer never block (matching the standalone AOT
// runtime, which grows its buffer without limit); recv blocks the calling
// thread until a message arrives or the channel is closed and drained, and
// poll/has_data stay non-blocking. close() wakes every blocked receiver.
// The Fiber* parameters are accepted for call-site compatibility; blocking is
// performed by the calling OS thread because scheduler tasks execute on real
// threads, not on the (unwired) fiber substrate.
struct Channel {
    enum class FullPolicy : uint8_t { Block, Reject, DropOldest };
    mutable std::mutex mtx;
    std::condition_variable cv;
    std::queue<RegisterValue> buffer;
    size_t capacity;
    bool bounded;
    FullPolicy full_policy;
    bool closed = false;
    uint64_t rejected = 0;
    uint64_t dropped = 0;

    // The legacy constructor's capacity was only an allocation hint.
    explicit Channel(size_t) : capacity(0), bounded(false), full_policy(FullPolicy::Block) {}
    Channel(size_t cap, FullPolicy policy, bool is_bounded)
        : capacity(cap), bounded(is_bounded), full_policy(policy) {
        if (bounded && capacity == 0) throw std::invalid_argument("bounded channel capacity must be positive");
    }

    bool push_locked(const RegisterValue& value) {
        if (bounded && buffer.size() >= capacity) {
            if (full_policy == FullPolicy::DropOldest) {
                buffer.pop();
                ++dropped;
            } else {
                ++rejected;
                return false;
            }
        }
        buffer.push(value);
        cv.notify_all();
        return true;
    }

    bool offer(const RegisterValue& value) {
        std::lock_guard<std::mutex> lock(mtx);
        if (closed) return false;
        if (bounded && full_policy == FullPolicy::Block && buffer.size() >= capacity) {
            ++rejected;
            return false;
        }
        return push_locked(value);
    }
    bool poll(RegisterValue& out_value) {
        std::lock_guard<std::mutex> lock(mtx);
        if (buffer.empty()) return false;
        out_value = buffer.front(); buffer.pop();
        cv.notify_all();
        return true;
    }
    bool send(const RegisterValue& value, Fiber*) {
        std::unique_lock<std::mutex> lock(mtx);
        if (closed) throw std::runtime_error("Send to closed channel");
        if (bounded && full_policy == FullPolicy::Block) {
            cv.wait(lock, [&] { return closed || buffer.size() < capacity; });
            if (closed) throw std::runtime_error("Send to closed channel");
        }
        return push_locked(value);
    }
    RegisterValue recv(Fiber*) {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [&] { return closed || !buffer.empty(); });
        if (buffer.empty()) return VAL_NIL;
        RegisterValue val = buffer.front(); buffer.pop();
        cv.notify_all();
        return val;
    }
    void close() {
        std::lock_guard<std::mutex> lock(mtx);
        closed = true;
        cv.notify_all();
    }
    bool has_data() const { std::lock_guard<std::mutex> lock(mtx); return !buffer.empty(); }
    uint64_t rejected_count() const { std::lock_guard<std::mutex> lock(mtx); return rejected; }
    uint64_t dropped_count() const { std::lock_guard<std::mutex> lock(mtx); return dropped; }
};
} }
#endif

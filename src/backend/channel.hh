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
    mutable std::mutex mtx;
    std::condition_variable cv;
    std::queue<RegisterValue> buffer;
    size_t capacity;
    bool closed = false;
    Channel(size_t cap) : capacity(cap) {}
    bool offer(const RegisterValue& value) {
        std::lock_guard<std::mutex> lock(mtx);
        if (closed) return false;
        buffer.push(value);
        cv.notify_all();
        return true;
    }
    bool poll(RegisterValue& out_value) {
        std::lock_guard<std::mutex> lock(mtx);
        if (buffer.empty()) return false;
        out_value = buffer.front(); buffer.pop();
        return true;
    }
    void send(const RegisterValue& value, Fiber*) {
        std::lock_guard<std::mutex> lock(mtx);
        if (closed) throw std::runtime_error("Send to closed channel");
        buffer.push(value);
        cv.notify_all();
    }
    RegisterValue recv(Fiber*) {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [&] { return closed || !buffer.empty(); });
        if (buffer.empty()) return VAL_NIL;
        RegisterValue val = buffer.front(); buffer.pop();
        return val;
    }
    void close() {
        std::lock_guard<std::mutex> lock(mtx);
        closed = true;
        cv.notify_all();
    }
    bool has_data() const { std::lock_guard<std::mutex> lock(mtx); return !buffer.empty(); }
};
} }
#endif

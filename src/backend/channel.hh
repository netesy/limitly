#ifndef CHANNEL_H
#define CHANNEL_H
#include "task.hh"
#include "fiber.hh"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <limits>
#include <mutex>
#include <condition_variable>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>
namespace LM {
namespace Backend {
// MPMC channel with bounded and unbounded capacity modes. offer() never blocks;
// send() blocks only for a full bounded Block channel. recv() blocks until a
// message arrives or the channel is closed and drained, while poll() stays
// non-blocking. close() wakes blocked receivers and senders.
// The Fiber* parameters are accepted for call-site compatibility; blocking is
// performed by the calling OS thread because scheduler tasks execute on real
// threads, not on the (unwired) fiber substrate.
struct Channel {
    enum class FullPolicy : uint8_t { Block, Reject, DropOldest };
    enum class ReceiveStatus : uint8_t { Item, Closed, Cancelled, Timeout };
    struct SendReservation {
        bool drops_oldest;
        bool holds_capacity;
    };
    mutable std::mutex mtx;
    std::condition_variable cv;
    std::vector<RegisterValue> buffer;
    size_t head = 0;
    size_t length = 0;
    size_t capacity;
    bool bounded;
    FullPolicy full_policy;
    bool closed = false;
    uint64_t rejected = 0;
    uint64_t dropped = 0;
    uint64_t next_reservation = 1;
    size_t pending_sends = 0;
    size_t pending_drops = 0;
    std::map<uint64_t, SendReservation> reservations;

    // The legacy constructor's capacity was only an allocation hint.
    explicit Channel(size_t initial_capacity)
        : buffer(std::max<size_t>(16, initial_capacity)), capacity(0),
          bounded(false), full_policy(FullPolicy::Block) {}
    Channel(size_t cap, FullPolicy policy, bool is_bounded)
        : buffer(is_bounded ? cap : 16), capacity(cap), bounded(is_bounded), full_policy(policy) {
        if (bounded && capacity == 0) throw std::invalid_argument("bounded channel capacity must be positive");
    }

    bool push_locked(const RegisterValue& value) {
        if (bounded && length >= capacity) {
            if (full_policy == FullPolicy::DropOldest) {
                buffer[head] = VAL_NIL;
                head = (head + 1) % capacity;
                --length;
                ++dropped;
            } else {
                ++rejected;
                return false;
            }
        }
        if (length == buffer.size()) {
            if (buffer.size() > std::numeric_limits<size_t>::max() / 2)
                throw std::overflow_error("channel capacity overflow");
            const auto grown_capacity = std::max<size_t>(16, buffer.size() * 2);
            std::vector<RegisterValue> grown(grown_capacity, VAL_NIL);
            for (size_t i = 0; i < length; ++i)
                grown[i] = buffer[(head + i) % buffer.size()];
            buffer.swap(grown);
            head = 0;
        }
        buffer[(head + length) % buffer.size()] = value;
        ++length;
        cv.notify_all();
        return true;
    }

    size_t effective_length_locked() const {
        return length + pending_sends - pending_drops;
    }

    void cancel_oldest_pending_drop_locked() {
        for (auto& [id, reservation] : reservations) {
            (void)id;
            if (reservation.drops_oldest) {
                reservation.drops_oldest = false;
                --pending_drops;
                return;
            }
        }
    }

    std::optional<uint64_t> reserve_send(bool wait_for_space, bool throw_if_closed) {
        std::unique_lock<std::mutex> lock(mtx);
        auto is_full = [&] { return bounded && effective_length_locked() >= capacity; };
        if (bounded && full_policy == FullPolicy::Block && wait_for_space) {
            cv.wait(lock, [&] { return closed || !is_full(); });
        }
        if (closed) {
            if (throw_if_closed) throw std::runtime_error("Send to closed channel");
            return std::nullopt;
        }
        bool drops_oldest = false;
        if (is_full()) {
            if (full_policy == FullPolicy::DropOldest) {
                drops_oldest = true;
                ++pending_drops;
            } else {
                ++rejected;
                return std::nullopt;
            }
        }
        if (next_reservation == 0 ||
            next_reservation == std::numeric_limits<uint64_t>::max()) {
            if (drops_oldest) --pending_drops;
            throw std::overflow_error("channel send reservation identifiers exhausted");
        }
        const uint64_t id = next_reservation++;
        reservations.emplace(id, SendReservation{drops_oldest, true});
        ++pending_sends;
        return id;
    }

    std::optional<uint64_t> reserve_deferred_send() {
        std::lock_guard<std::mutex> lock(mtx);
        if (closed) throw std::runtime_error("Send to closed channel");
        if (next_reservation == 0 ||
            next_reservation == std::numeric_limits<uint64_t>::max())
            throw std::overflow_error("channel send reservation identifiers exhausted");
        const uint64_t id = next_reservation++;
        reservations.emplace(id, SendReservation{false, false});
        return id;
    }

    bool commit_reserved(uint64_t id, const RegisterValue& value, bool throw_if_closed) {
        std::lock_guard<std::mutex> lock(mtx);
        auto reservation = reservations.find(id);
        if (reservation == reservations.end())
            throw std::runtime_error("invalid channel send reservation");
        if (closed) {
            if (reservation->second.drops_oldest) --pending_drops;
            if (reservation->second.holds_capacity) --pending_sends;
            reservations.erase(reservation);
            cv.notify_all();
            if (throw_if_closed) throw std::runtime_error("Send to closed channel");
            return false;
        }
        const bool accepted = push_locked(value);
        if (reservation->second.drops_oldest) --pending_drops;
        if (reservation->second.holds_capacity) --pending_sends;
        reservations.erase(reservation);
        cv.notify_all();
        return accepted;
    }

    void cancel_reservation(uint64_t id) {
        std::lock_guard<std::mutex> lock(mtx);
        auto reservation = reservations.find(id);
        if (reservation == reservations.end()) return;
        if (reservation->second.drops_oldest) --pending_drops;
        if (reservation->second.holds_capacity) --pending_sends;
        reservations.erase(reservation);
        cv.notify_all();
    }

    bool offer(const RegisterValue& value) {
        auto reservation = reserve_send(false, false);
        return reservation && commit_reserved(*reservation, value, false);
    }
    bool poll(RegisterValue& out_value) {
        std::lock_guard<std::mutex> lock(mtx);
        if (length == 0) return false;
        out_value = buffer[head];
        buffer[head] = VAL_NIL;
        head = (head + 1) % buffer.size();
        --length;
        cancel_oldest_pending_drop_locked();
        cv.notify_all();
        return true;
    }
    bool send(const RegisterValue& value, Fiber*) {
        auto reservation = reserve_send(true, true);
        return reservation && commit_reserved(*reservation, value, true);
    }
    RegisterValue recv(Fiber*) {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait(lock, [&] { return closed || length != 0; });
        if (length == 0) return VAL_NIL;
        RegisterValue val = buffer[head];
        buffer[head] = VAL_NIL;
        head = (head + 1) % buffer.size();
        --length;
        cancel_oldest_pending_drop_locked();
        cv.notify_all();
        return val;
    }
    ReceiveStatus recv_until(RegisterValue& out_value,
                             std::chrono::steady_clock::time_point deadline,
                             const std::atomic<bool>* cancelled) {
        std::unique_lock<std::mutex> lock(mtx);
        const auto ready = [&] {
            return closed || length != 0 || (cancelled && cancelled->load());
        };
        if (deadline == std::chrono::steady_clock::time_point::max()) {
            cv.wait(lock, ready);
        } else if (!cv.wait_until(lock, deadline, ready)) {
            return ReceiveStatus::Timeout;
        }
        if (cancelled && cancelled->load()) return ReceiveStatus::Cancelled;
        if (deadline != std::chrono::steady_clock::time_point::max() &&
            std::chrono::steady_clock::now() >= deadline)
            return ReceiveStatus::Timeout;
        if (length == 0) return ReceiveStatus::Closed;
        out_value = buffer[head];
        buffer[head] = VAL_NIL;
        head = (head + 1) % buffer.size();
        --length;
        cancel_oldest_pending_drop_locked();
        cv.notify_all();
        return ReceiveStatus::Item;
    }
    void notify_waiters() { cv.notify_all(); }
    void close() {
        std::lock_guard<std::mutex> lock(mtx);
        closed = true;
        cv.notify_all();
    }
    bool has_data() const { std::lock_guard<std::mutex> lock(mtx); return length != 0; }
    uint64_t rejected_count() const { std::lock_guard<std::mutex> lock(mtx); return rejected; }
    uint64_t dropped_count() const { std::lock_guard<std::mutex> lock(mtx); return dropped; }
};
} }
#endif

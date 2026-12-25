#pragma once

#include <cstddef>
#include <deque>
#include <mutex>
#include <new>
#include <utility>

// Bounded FIFO between the host's threads and the runtime's worker threads.
//
// A mutex and a deque on purpose, for two guarantees:
// - "full" depends only on the number of queued items, not on which or how many threads used the queue;
// - try_dequeue() never fails while an item is queued, however many threads are dequeuing.
// The lock costs about a microsecond at worst per item, far below the time of an inference.
template <typename T>
class SharedQueue {
public:
    static constexpr std::size_t CAPACITY = 1024;

    // Returns false when the queue is full (or out of memory); the caller keeps ownership of the item.
    bool try_enqueue(T item) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (items_.size() >= CAPACITY) return false;
        try {
            items_.push_back(std::move(item));
        } catch (const std::bad_alloc&) {
            return false;
        }
        return true;
    }

    bool try_dequeue(T& item) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (items_.empty()) return false;
        item = std::move(items_.front());
        items_.pop_front();
        return true;
    }

    std::size_t size_approx() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

private:
    std::deque<T> items_;
    mutable std::mutex mutex_;
};

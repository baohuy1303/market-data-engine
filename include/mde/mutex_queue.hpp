#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace mde {

// The textbook bounded queue: one mutex guards everything, and two condition variables let
// a thread sleep until there's room (producer) or something to read (consumer).
// Simple and correct for any number of threads. The cost is that a sleeping thread needs the
// kernel to wake it up (a futex call and a trip through the scheduler), which takes
// microseconds and varies a lot. That wake-up is the cost the SPSC ring avoids.
template <class T, std::size_t N>
class MutexQueue {
    static_assert(N >= 1);

public:
    static constexpr std::size_t capacity() { return N; }

    // Blocks while the queue is full.
    void push(const T& value) {
        {
            std::unique_lock lock(mu_);
            not_full_.wait(lock, [this] { return size_ < N; });
            slots_[(head_ + size_) % N] = value;
            ++size_;
        }
        not_empty_.notify_one();  // after unlocking, so the woken thread doesn't block on the mutex
    }

    // Blocks while the queue is empty.
    void pop(T& out) {
        {
            std::unique_lock lock(mu_);
            not_empty_.wait(lock, [this] { return size_ > 0; });
            out = slots_[head_];
            head_ = (head_ + 1) % N;
            --size_;
        }
        not_full_.notify_one();
    }

    [[nodiscard]] bool try_push(const T& value) {
        {
            std::lock_guard lock(mu_);
            if (size_ == N) return false;
            slots_[(head_ + size_) % N] = value;
            ++size_;
        }
        not_empty_.notify_one();
        return true;
    }

    [[nodiscard]] bool try_pop(T& out) {
        {
            std::lock_guard lock(mu_);
            if (size_ == 0) return false;
            out = slots_[head_];
            head_ = (head_ + 1) % N;
            --size_;
        }
        not_full_.notify_one();
        return true;
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard lock(mu_);
        return size_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    T slots_[N];
};

}  // namespace mde

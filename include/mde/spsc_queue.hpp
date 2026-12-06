#pragma once

#include <atomic>
#include <bit>
#include <cstddef>

namespace mde {

inline constexpr std::size_t kCacheLine = 64;

// Lock-free queue for one producer thread and one consumer thread.
//
//   - N is a power of two, so an index maps to slot index & (N - 1).
//   - head = next slot to read, tail = next slot to write. Both only count up.
//     Empty: head == tail. Full: tail - head == N.
//   - Only the consumer writes head and only the producer writes tail, so no locks.
//   - Each side caches the other side's index and re-reads the real one only when the
//     queue looks full or empty. This avoids most cross-core cache misses.
//   - Padded keeps the producer's and consumer's fields on separate cache lines.
//     Unpadded puts them on one line (false sharing); it exists only for benchmarks.
//
// Memory ordering: the producer writes a slot, then stores tail with release. The
// consumer loads tail with acquire, so it is guaranteed to see the slot's data.
// head works the same way in the other direction.
template <class T, std::size_t N, bool Padded = true>
class SpscQueue {
    static_assert(N >= 2 && std::has_single_bit(N), "capacity must be a power of two");
    static constexpr std::size_t kAlign = Padded ? kCacheLine : alignof(std::atomic<std::size_t>);

public:
    static constexpr std::size_t capacity() { return N; }

    // Producer thread only. Returns false if the queue is full.
    [[nodiscard]] bool try_push(const T& value) {
        const std::size_t tail = producer_.tail.load(std::memory_order_relaxed);
        if (tail - producer_.cached_head == N) {
            producer_.cached_head = consumer_.head.load(std::memory_order_acquire);
            if (tail - producer_.cached_head == N) return false;
        }
        slots_[tail & (N - 1)] = value;
        producer_.tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only. Returns false if the queue is empty.
    [[nodiscard]] bool try_pop(T& out) {
        const std::size_t head = consumer_.head.load(std::memory_order_relaxed);
        if (head == consumer_.cached_tail) {
            consumer_.cached_tail = producer_.tail.load(std::memory_order_acquire);
            if (head == consumer_.cached_tail) return false;
        }
        out = slots_[head & (N - 1)];
        consumer_.head.store(head + 1, std::memory_order_release);
        return true;
    }

    // Only exact when the other thread is idle.
    [[nodiscard]] std::size_t size() const {
        return producer_.tail.load(std::memory_order_acquire) - consumer_.head.load(std::memory_order_acquire);
    }

private:
    struct alignas(kAlign) Producer {
        std::atomic<std::size_t> tail{0};
        std::size_t cached_head = 0;  // the producer's last look at head
    };
    struct alignas(kAlign) Consumer {
        std::atomic<std::size_t> head{0};
        std::size_t cached_tail = 0;  // the consumer's last look at tail
    };

    Producer producer_;
    Consumer consumer_;
    alignas(kAlign) T slots_[N];
};

}  // namespace mde

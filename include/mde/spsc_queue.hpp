#pragma once

#include <atomic>
#include <bit>
#include <cstddef>

namespace mde {

inline constexpr std::size_t kCacheLine = 64;

// Lock-free ring buffer for exactly one producer thread and one consumer thread.
//
//   - Capacity N is a power of two, so a slot is index & (N - 1), no division.
//   - head (next slot to read) and tail (next slot to write) only ever grow. Empty is
//     head == tail, full is tail - head == N. Each index has one writer: the consumer
//     owns head, the producer owns tail. That's why no lock or compare-and-swap is needed.
//   - Each side keeps a cached copy of the other side's index and only reads the real one
//     (a cache miss on a line another core keeps writing) when its copy says full or empty.
//   - Padded puts the producer's fields and the consumer's fields on separate 64-byte cache
//     lines. Unpadded packs them onto one line, so every write by one core invalidates the
//     line the other core is reading (false sharing). Unpadded exists only to measure that.
//
// Memory ordering: the producer writes the slot, then publishes it with a release store of
// tail. The consumer's acquire load of tail guarantees it sees that slot write before it
// reads the slot. The same pairing on head tells the producer a slot is free to reuse.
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

    // Approximate when the other thread is running; exact when it isn't.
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

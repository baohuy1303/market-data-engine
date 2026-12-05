#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <thread>

#include "mde/mutex_queue.hpp"
#include "mde/spsc_queue.hpp"

namespace {

#if defined(__SANITIZE_THREAD__)
constexpr std::uint64_t kItems = 200'000;  // ThreadSanitizer makes every access slow
#else
constexpr std::uint64_t kItems = 2'000'000;
#endif

}  // namespace

TEST(SpscQueue, EmptyQueuePopsNothing) {
    mde::SpscQueue<int, 8> q;
    int v = 0;
    EXPECT_FALSE(q.try_pop(v));
    EXPECT_EQ(q.size(), 0u);
}

TEST(SpscQueue, HoldsExactlyCapacityItems) {
    mde::SpscQueue<int, 8> q;
    for (int i = 0; i < 8; ++i) EXPECT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99));  // full
    int v = -1;
    EXPECT_TRUE(q.try_pop(v));
    EXPECT_EQ(v, 0);
    EXPECT_TRUE(q.try_push(8));  // one slot free again
    EXPECT_EQ(q.size(), 8u);
}

TEST(SpscQueue, KeepsOrderAcrossManyWraps) {
    mde::SpscQueue<std::uint64_t, 8> q;
    std::uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 5000; ++round) {
        const int burst = 1 + round % 8;  // fill to different depths so every slot gets reused
        for (int i = 0; i < burst && q.try_push(next_in); ++i) ++next_in;
        std::uint64_t v = 0;
        while (q.try_pop(v)) EXPECT_EQ(v, next_out++);
    }
    EXPECT_EQ(next_in, next_out);
}

template <class Q>
class SpscTwoThreads : public ::testing::Test {};
using SpscLayouts = ::testing::Types<mde::SpscQueue<std::uint64_t, 64, true>, mde::SpscQueue<std::uint64_t, 64, false>>;
TYPED_TEST_SUITE(SpscTwoThreads, SpscLayouts);

// A small queue fills and empties constantly, so both threads hit the full and empty paths
// (and refresh their cached indices) many times.
TYPED_TEST(SpscTwoThreads, ConsumerSeesEveryItemInOrder) {
    auto q = std::make_unique<TypeParam>();
    std::uint64_t mismatches = 0, received = 0;
    std::thread consumer([&] {
        std::uint64_t v = 0;
        for (std::uint64_t expected = 1; expected <= kItems; ++expected) {
            while (!q->try_pop(v)) {
            }
            mismatches += v != expected;
            ++received;
        }
    });
    for (std::uint64_t i = 1; i <= kItems; ++i) {
        while (!q->try_push(i)) {
        }
    }
    consumer.join();
    EXPECT_EQ(received, kItems);
    EXPECT_EQ(mismatches, 0u);
}

TEST(MutexQueue, TryPushFailsWhenFull) {
    auto q = std::make_unique<mde::MutexQueue<int, 4>>();
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q->try_push(i));
    EXPECT_FALSE(q->try_push(4));
    int v = -1;
    EXPECT_TRUE(q->try_pop(v));
    EXPECT_EQ(v, 0);
    EXPECT_EQ(q->size(), 3u);
}

TEST(MutexQueue, ConsumerSeesEveryItemInOrder) {
    auto q = std::make_unique<mde::MutexQueue<std::uint64_t, 64>>();
    const std::uint64_t items = kItems / 4;  // every push and pop takes the lock: slower
    std::uint64_t mismatches = 0, received = 0;
    std::thread consumer([&] {
        std::uint64_t v = 0;
        for (std::uint64_t expected = 1; expected <= items; ++expected) {
            q->pop(v);
            mismatches += v != expected;
            ++received;
        }
    });
    for (std::uint64_t i = 1; i <= items; ++i) q->push(i);
    consumer.join();
    EXPECT_EQ(received, items);
    EXPECT_EQ(mismatches, 0u);
}

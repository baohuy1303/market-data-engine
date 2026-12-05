#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <vector>

#include "mde/order_index.hpp"

using mde::FlatOrderIndex;
using mde::OrderRecord;
using mde::StdOrderIndex;

namespace {

OrderRecord rec(std::uint32_t shares) { return OrderRecord{1'000'000, shares, 1, 'B'}; }

std::uint64_t lcg(std::uint64_t& s) {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    return s >> 33;
}

// Every test in this suite runs on both order tables.
template <class Index>
class OrderIndex : public ::testing::Test {};
using AllIndexes = ::testing::Types<StdOrderIndex, FlatOrderIndex>;
TYPED_TEST_SUITE(OrderIndex, AllIndexes);

}  // namespace

TYPED_TEST(OrderIndex, InsertFindErase) {
    TypeParam idx;
    EXPECT_TRUE(idx.insert(42, rec(100)));
    auto h = idx.find(42);
    ASSERT_TRUE(idx.found(h));
    EXPECT_EQ(idx.record(h).shares, 100u);
    idx.record(h).shares = 60;  // records are updated in place
    EXPECT_EQ(idx.record(idx.find(42)).shares, 60u);
    idx.erase(idx.find(42));
    EXPECT_FALSE(idx.found(idx.find(42)));
    EXPECT_EQ(idx.size(), 0u);
}

TYPED_TEST(OrderIndex, DuplicateInsertIsRejected) {
    TypeParam idx;
    EXPECT_TRUE(idx.insert(7, rec(1)));
    EXPECT_FALSE(idx.insert(7, rec(2)));
    EXPECT_EQ(idx.size(), 1u);
    EXPECT_EQ(idx.record(idx.find(7)).shares, 1u);
}

TYPED_TEST(OrderIndex, RandomOperationsMatchAReferenceMap) {
    TypeParam idx;
    std::map<std::uint64_t, std::uint32_t> ref;
    std::uint64_t s = 99;
    for (int i = 0; i < 200'000; ++i) {
        const std::uint64_t key = 1 + lcg(s) % 5'000;  // a small key space: plenty of hits and misses
        const auto op = lcg(s) % 3;
        if (op == 0) {
            const auto shares = static_cast<std::uint32_t>(1 + lcg(s) % 1000);
            EXPECT_EQ(idx.insert(key, rec(shares)), ref.emplace(key, shares).second);
        } else if (op == 1) {
            const auto h = idx.find(key);
            const auto it = ref.find(key);
            ASSERT_EQ(idx.found(h), it != ref.end());
            if (it != ref.end()) {
                EXPECT_EQ(idx.record(h).shares, it->second);
            }
        } else {
            const auto h = idx.find(key);
            if (idx.found(h)) idx.erase(h);
            ref.erase(key);
        }
    }
    EXPECT_EQ(idx.size(), ref.size());
    std::size_t seen = 0;
    idx.for_each([&](std::uint64_t key, const OrderRecord& o) {
        ++seen;
        const auto it = ref.find(key);
        ASSERT_NE(it, ref.end());
        EXPECT_EQ(o.shares, it->second);
    });
    EXPECT_EQ(seen, ref.size());
}

TEST(FlatOrderIndex, DeletesKeepEveryOtherKeyFindable) {
    FlatOrderIndex idx(1024);  // 700 keys fill 68%: long probe runs, many shifts on delete
    std::vector<std::uint64_t> keys;
    std::uint64_t s = 7;
    while (keys.size() < 700) {
        const std::uint64_t k = 1 + lcg(s) % 1'000'000;
        if (idx.insert(k, rec(1))) keys.push_back(k);
    }
    ASSERT_EQ(idx.capacity(), 1024u);  // no growth: this really is a crowded table
    while (keys.size() > 350) {
        const std::size_t pick = lcg(s) % keys.size();
        idx.erase(idx.find(keys[pick]));
        keys[pick] = keys.back();
        keys.pop_back();
        for (const std::uint64_t k : keys) ASSERT_TRUE(idx.found(idx.find(k))) << "lost key " << k;
    }
    EXPECT_EQ(idx.size(), 350u);
}

TEST(FlatOrderIndex, GrowsBeforeItGetsTooFull) {
    FlatOrderIndex idx(1024);
    for (std::uint64_t k = 1; k <= 5000; ++k) ASSERT_TRUE(idx.insert(k * 7, rec(1)));
    EXPECT_GE(idx.capacity(), 8192u);  // 5,000 keys need at least 7,143 slots at 70%
    for (std::uint64_t k = 1; k <= 5000; ++k) ASSERT_TRUE(idx.found(idx.find(k * 7)));
    EXPECT_EQ(idx.size(), 5000u);
}

TEST(FlatOrderIndex, RejectsTheReservedEmptyId) {
    FlatOrderIndex idx;
    const std::uint64_t reserved = ~std::uint64_t{0};
    EXPECT_FALSE(idx.insert(reserved, rec(1)));
    EXPECT_FALSE(idx.found(idx.find(reserved)));
}

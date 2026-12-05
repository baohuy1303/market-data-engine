#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "mde/price_levels.hpp"

namespace {

// Both side containers (std::map and the price ladder), for bids and asks.
template <class Side, bool IsBids>
struct Case {
    using Type = Side;
    static constexpr bool kBids = IsBids;
};

template <class C>
class PriceLevels : public ::testing::Test {};

using Sides = ::testing::Types<Case<mde::MapSide<std::greater<>>, true>, Case<mde::MapSide<std::less<>>, false>,
                               Case<mde::LadderSide<std::greater<>>, true>, Case<mde::LadderSide<std::less<>>, false>>;
TYPED_TEST_SUITE(PriceLevels, Sides);

template <class Side>
std::vector<std::pair<std::uint32_t, std::uint64_t>> best_first(const Side& side) {
    std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
    side.for_each_best_first([&](std::uint32_t p, std::uint64_t q) { out.emplace_back(p, q); });
    return out;
}

}  // namespace

TYPED_TEST(PriceLevels, BestIsHighestBidOrLowestAsk) {
    typename TypeParam::Type side;
    EXPECT_FALSE(side.best().has_value());
    for (const std::uint32_t p : {500u, 300u, 700u, 600u}) side.add(p, 10);
    ASSERT_TRUE(side.best().has_value());
    EXPECT_EQ(side.best()->price, TypeParam::kBids ? 700u : 300u);
    EXPECT_EQ(side.size(), 4u);
}

TYPED_TEST(PriceLevels, SamePriceAddsUp) {
    typename TypeParam::Type side;
    side.add(500, 10);
    side.add(500, 25);
    EXPECT_EQ(side.size(), 1u);
    EXPECT_EQ(side.best()->shares, 35u);
}

TYPED_TEST(PriceLevels, ReduceFollowsTheContract) {
    typename TypeParam::Type side;
    side.add(500, 100);
    side.add(400, 50);
    EXPECT_TRUE(side.reduce(500, 40));     // partial
    EXPECT_FALSE(side.reduce(450, 1));     // no such level
    EXPECT_TRUE(side.reduce(500, 60));     // reaches zero: level goes away
    EXPECT_FALSE(side.reduce(400, 80));    // more than it holds: level is dropped, reported
    EXPECT_TRUE(side.empty());
}

TYPED_TEST(PriceLevels, IteratesBestFirst) {
    typename TypeParam::Type side;
    for (const std::uint32_t p : {500u, 300u, 700u, 600u, 400u}) side.add(p, p);
    const auto got = best_first(side);
    ASSERT_EQ(got.size(), 5u);
    for (std::size_t i = 1; i < got.size(); ++i) {
        if (TypeParam::kBids) {
            EXPECT_GT(got[i - 1].first, got[i].first);
        } else {
            EXPECT_LT(got[i - 1].first, got[i].first);
        }
        EXPECT_EQ(got[i].second, got[i].first);  // each level kept its own shares
    }
}

// Random adds and reductions over a wide price range, so updates land at the top, in the
// middle and deep in the book. After every step the side must match a plain std::map.
TYPED_TEST(PriceLevels, RandomOperationsMatchAReferenceMap) {
    typename TypeParam::Type side;
    std::map<std::uint32_t, std::uint64_t> ref;
    std::uint64_t s = 2024;
    auto next = [&s] {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        return s >> 33;
    };
    for (int i = 0; i < 20'000; ++i) {
        const auto price = static_cast<std::uint32_t>(1'000 + next() % 400);
        if (next() % 3 != 0) {
            const std::uint64_t q = 1 + next() % 500;
            side.add(price, q);
            ref[price] += q;
        } else {
            const std::uint64_t q = 1 + next() % 500;
            const auto it = ref.find(price);
            bool expect = false;
            if (it != ref.end()) {
                expect = it->second >= q;
                if (expect) {
                    it->second -= q;
                    if (it->second == 0) ref.erase(it);
                } else {
                    ref.erase(it);
                }
            }
            ASSERT_EQ(side.reduce(price, q), expect) << "step " << i;
        }
        ASSERT_EQ(side.size(), ref.size()) << "step " << i;
        if (i % 500 == 0 || i == 19'999) {
            std::vector<std::pair<std::uint32_t, std::uint64_t>> want(ref.begin(), ref.end());
            if (TypeParam::kBids) std::reverse(want.begin(), want.end());
            ASSERT_EQ(best_first(side), want) << "step " << i;
        }
    }
}

// Prices that drift across thousands of cents, with some far away and some in fractions of a
// cent. This is the test that makes the ladder move its window and use its outside map.
TYPED_TEST(PriceLevels, MovingPricesMatchAReferenceMap) {
    typename TypeParam::Type side;
    std::map<std::uint32_t, std::uint64_t> ref;
    std::uint64_t s = 77;
    auto next = [&s] {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        return s >> 33;
    };
    std::int64_t mid = 500'000;  // in cents: $5,000.00, moves as the test runs
    for (int i = 0; i < 60'000; ++i) {
        if (next() % 20 == 0) mid += static_cast<std::int64_t>(next() % 41) - 20;
        if (i == 30'000) mid -= 5'000;  // a $50 drop: the window has to follow
        std::uint32_t price;
        const auto kind = next() % 20;
        if (kind == 0) {
            price = static_cast<std::uint32_t>((mid + 2'000 + static_cast<std::int64_t>(next() % 3'000)) * 100);  // far
        } else if (kind == 1) {
            price = static_cast<std::uint32_t>(next() % 9'999 + 1);  // under $1, in hundredths of a cent
        } else {
            price = static_cast<std::uint32_t>((mid + static_cast<std::int64_t>(next() % 60) - 30) * 100);
        }
        const std::uint64_t q = 1 + next() % 500;
        if (next() % 2 == 0) {
            side.add(price, q);
            ref[price] += q;
        } else {
            const auto it = ref.find(price);
            bool expect = false;
            if (it != ref.end()) {
                expect = it->second >= q;
                if (expect) {
                    it->second -= q;
                    if (it->second == 0) ref.erase(it);
                } else {
                    ref.erase(it);
                }
            }
            ASSERT_EQ(side.reduce(price, q), expect) << "step " << i;
        }
        ASSERT_EQ(side.size(), ref.size()) << "step " << i;
        const auto b = side.best();
        ASSERT_EQ(b.has_value(), !ref.empty()) << "step " << i;
        if (b) {
            const auto want = TypeParam::kBids ? *ref.rbegin() : *ref.begin();
            ASSERT_EQ(b->price, want.first) << "step " << i;
            ASSERT_EQ(b->shares, want.second) << "step " << i;
        }
        if (i % 1'000 == 0 || i == 59'999) {
            std::vector<std::pair<std::uint32_t, std::uint64_t>> want(ref.begin(), ref.end());
            if (TypeParam::kBids) std::reverse(want.begin(), want.end());
            ASSERT_EQ(best_first(side), want) << "step " << i;
        }
    }
}

namespace {
constexpr std::uint32_t cents(std::uint32_t c) { return c * 100; }
}  // namespace

TEST(Ladder, WindowMovesToANewBestPriceAndKeepsTheOldLevels) {
    mde::LadderSide<std::greater<>> bids;
    bids.add(cents(1'000), 100);  // $10.00: the window is built around it
    bids.add(cents(300), 50);     // $3.00: below the window, kept in the outside map
    EXPECT_EQ(bids.recenters(), 0u);
    bids.add(cents(2'000), 70);   // $20.00: a better bid outside the window
    EXPECT_EQ(bids.recenters(), 1u);
    ASSERT_TRUE(bids.best());
    EXPECT_EQ(bids.best()->price, cents(2'000));
    EXPECT_EQ(best_first(bids), (std::vector<std::pair<std::uint32_t, std::uint64_t>>{
                                    {cents(2'000), 70}, {cents(1'000), 100}, {cents(300), 50}}));
    EXPECT_TRUE(bids.reduce(cents(1'000), 100));  // $10.00 now lives in the outside map
    EXPECT_TRUE(bids.reduce(cents(2'000), 70));
    EXPECT_EQ(bids.best()->price, cents(300));
    EXPECT_EQ(bids.size(), 1u);
}

TEST(Ladder, WorsePricesOutsideTheWindowDoNotMoveIt) {
    mde::LadderSide<std::less<>> asks;
    asks.add(cents(5'000), 10);   // $50.00
    asks.add(cents(9'000), 10);   // $90.00: a worse ask, far away
    asks.add(cents(5'001), 10);
    EXPECT_EQ(asks.recenters(), 0u);
    EXPECT_EQ(asks.best()->price, cents(5'000));
}

TEST(Ladder, SubPennyPricesLiveBesideTheWindow) {
    mde::LadderSide<std::greater<>> bids;
    bids.add(5'012, 10);       // $0.5012: no window yet, only the outside map
    bids.add(cents(50), 20);   // $0.50: builds the window
    bids.add(5'005, 30);       // $0.5005: between two window slots, so it stays in the outside map
    EXPECT_EQ(best_first(bids), (std::vector<std::pair<std::uint32_t, std::uint64_t>>{
                                    {5'012, 10}, {5'005, 30}, {cents(50), 20}}));
    EXPECT_EQ(bids.best()->price, 5'012u);
    EXPECT_TRUE(bids.reduce(5'012, 10));
    EXPECT_EQ(bids.best()->price, 5'005u);
}

TEST(Ladder, EmptyWindowFollowsTheNextNewPrice) {
    mde::LadderSide<std::less<>> asks;
    asks.add(cents(10'000), 5);  // $100.00
    EXPECT_TRUE(asks.reduce(cents(10'000), 5));
    EXPECT_TRUE(asks.empty());
    asks.add(cents(30'000), 5);  // $300.00, far outside: the empty window moves there
    EXPECT_EQ(asks.recenters(), 1u);
    asks.add(cents(30'001), 5);
    EXPECT_EQ(asks.size(), 2u);
    EXPECT_EQ(asks.best()->price, cents(30'000));
}

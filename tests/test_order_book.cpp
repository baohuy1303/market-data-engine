#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "mde/order_book.hpp"

namespace {

constexpr std::uint16_t kLoc = 1;

std::uint32_t usd(double dollars) { return static_cast<std::uint32_t>(dollars * 10000 + 0.5); }

// Every test runs on all three designs from the optimization climb.
template <class Books>
class OrderBook : public ::testing::Test {};

using Designs = ::testing::Types<mde::StdOrderBookSet, mde::FlatOrderBookSet, mde::OrderBookSet>;
TYPED_TEST_SUITE(OrderBook, Designs);

}  // namespace

TYPED_TEST(OrderBook, AddSetsBestBidAndAsk) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(10.00));
    books.add(kLoc, 2, 'S', 200, usd(10.05));
    const auto* b = books.book(kLoc);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_bid()->price, usd(10.00));
    EXPECT_EQ(b->best_bid()->shares, 100u);
    EXPECT_EQ(b->best_ask()->price, usd(10.05));
    EXPECT_EQ(b->best_ask()->shares, 200u);
}

TYPED_TEST(OrderBook, OrdersAtOnePriceShareALevel) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(10.00));
    books.add(kLoc, 2, 'B', 300, usd(10.00));
    EXPECT_EQ(books.book(kLoc)->bid_levels(), 1u);
    EXPECT_EQ(books.book(kLoc)->best_bid()->shares, 400u);
}

TYPED_TEST(OrderBook, BestBidIsHighestAndBestAskIsLowest) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(9.98));
    books.add(kLoc, 2, 'B', 100, usd(9.99));
    books.add(kLoc, 3, 'S', 100, usd(10.02));
    books.add(kLoc, 4, 'S', 100, usd(10.01));
    EXPECT_EQ(books.book(kLoc)->best_bid()->price, usd(9.99));
    EXPECT_EQ(books.book(kLoc)->best_ask()->price, usd(10.01));
}

TYPED_TEST(OrderBook, PartialExecutionShrinksTheOrder) {
    TypeParam books;
    books.add(kLoc, 1, 'S', 500, usd(20.00));
    books.execute(1, 200);
    EXPECT_EQ(books.book(kLoc)->best_ask()->shares, 300u);
    EXPECT_EQ(books.live_orders(), 1u);
}

TYPED_TEST(OrderBook, FullExecutionRemovesOrderAndLevel) {
    TypeParam books;
    books.add(kLoc, 1, 'S', 500, usd(20.00));
    books.add(kLoc, 2, 'S', 100, usd(20.01));
    books.execute(1, 500);
    EXPECT_EQ(books.live_orders(), 1u);
    EXPECT_EQ(books.book(kLoc)->best_ask()->price, usd(20.01));  // next level becomes best
}

TYPED_TEST(OrderBook, CancelRemovesSomeShares) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 1000, usd(5.00));
    books.cancel(1, 400);
    EXPECT_EQ(books.book(kLoc)->best_bid()->shares, 600u);
    EXPECT_EQ(books.live_orders(), 1u);
}

TYPED_TEST(OrderBook, DeleteRemovesTheWholeOrder) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 1000, usd(5.00));
    books.add(kLoc, 2, 'B', 100, usd(5.00));
    books.remove(1);
    EXPECT_EQ(books.book(kLoc)->best_bid()->shares, 100u);
    EXPECT_EQ(books.live_orders(), 1u);
}

TYPED_TEST(OrderBook, ReplaceMovesPriceAndSwapsReference) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(5.00));
    books.replace(1, 2, 300, usd(5.01));
    const auto* b = books.book(kLoc);
    EXPECT_EQ(b->bid_levels(), 1u);
    EXPECT_EQ(b->best_bid()->price, usd(5.01));
    EXPECT_EQ(b->best_bid()->shares, 300u);
    books.remove(1);  // the old reference is gone
    EXPECT_EQ(books.errors().unknown_ref, 1u);
    books.remove(2);  // the new one is live, same side
    EXPECT_TRUE(b->empty());
}

TYPED_TEST(OrderBook, UnknownReferenceIsCountedNotFatal) {
    TypeParam books;
    books.execute(99, 10);
    books.cancel(99, 10);
    books.remove(99);
    books.replace(99, 100, 10, usd(1.00));
    EXPECT_EQ(books.errors().unknown_ref, 4u);
    EXPECT_EQ(books.live_orders(), 0u);
}

TYPED_TEST(OrderBook, DuplicateAddIsCounted) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(5.00));
    books.add(kLoc, 1, 'B', 100, usd(5.00));
    EXPECT_EQ(books.errors().duplicate_ref, 1u);
    EXPECT_EQ(books.book(kLoc)->best_bid()->shares, 100u);
}

TYPED_TEST(OrderBook, OverfillIsClampedAndCounted) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(5.00));
    books.execute(1, 150);
    EXPECT_EQ(books.errors().overfill, 1u);
    EXPECT_EQ(books.live_orders(), 0u);
    EXPECT_TRUE(books.book(kLoc)->empty());
}

TYPED_TEST(OrderBook, CrossedBookIsDetected) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 100, usd(10.00));
    books.add(kLoc, 2, 'S', 100, usd(10.01));
    EXPECT_FALSE(books.book(kLoc)->crossed());
    books.add(kLoc, 3, 'B', 100, usd(10.01));
    EXPECT_TRUE(books.book(kLoc)->crossed());
    EXPECT_EQ(books.crossed_books(), 1u);
}

TYPED_TEST(OrderBook, InvariantsHoldAfterMixedEvents) {
    TypeParam books;
    for (std::uint64_t ref = 1; ref <= 200; ++ref) {
        const char side = ref % 2 == 0 ? 'B' : 'S';
        const std::uint32_t px = side == 'B' ? usd(10.00) - static_cast<std::uint32_t>(ref % 7) * 100
                                             : usd(10.01) + static_cast<std::uint32_t>(ref % 7) * 100;
        books.add(static_cast<std::uint16_t>(1 + ref % 3), ref, side, 100 + static_cast<std::uint32_t>(ref), px);
    }
    for (std::uint64_t ref = 1; ref <= 200; ref += 5) books.execute(ref, 50);
    for (std::uint64_t ref = 2; ref <= 200; ref += 5) books.cancel(ref, 10);
    for (std::uint64_t ref = 3; ref <= 200; ref += 5) books.remove(ref);
    for (std::uint64_t ref = 4; ref <= 200; ref += 5) books.replace(ref, 1000 + ref, 77, usd(9.50));
    std::string why;
    EXPECT_TRUE(books.check_invariants(&why)) << why;
    EXPECT_EQ(books.errors().total(), 0u);
}

TYPED_TEST(OrderBook, FingerprintMatchesForTheSameEvents) {
    TypeParam a, b;
    for (TypeParam* s : {&a, &b}) {
        s->add(kLoc, 1, 'B', 100, usd(5.00));
        s->add(kLoc, 2, 'S', 100, usd(5.01));
        s->execute(1, 40);
    }
    EXPECT_EQ(a.fingerprint(), b.fingerprint());
    b.execute(2, 1);
    EXPECT_NE(a.fingerprint(), b.fingerprint());
}

TYPED_TEST(OrderBook, LooksUpSymbolsBothWays) {
    TypeParam books;
    books.set_symbol(42, "NVDA");
    EXPECT_EQ(books.locate_of("NVDA"), 42);
    EXPECT_EQ(books.symbol_of(42), "NVDA");
    EXPECT_FALSE(books.locate_of("NOPE").has_value());
    EXPECT_EQ(books.symbols(), 1u);
}

TYPED_TEST(OrderBook, TracksPeakLiveOrders) {
    TypeParam books;
    books.add(kLoc, 1, 'B', 1, usd(1.00));
    books.add(kLoc, 2, 'B', 1, usd(1.00));
    books.add(kLoc, 3, 'B', 1, usd(1.00));
    books.remove(1);
    books.remove(2);
    EXPECT_EQ(books.live_orders(), 1u);
    EXPECT_EQ(books.peak_live_orders(), 3u);
}

// The same 50,000 random events must produce the same books in every design.
TEST(OrderBookDesigns, RandomEventsBuildIdenticalBooks) {
    mde::StdOrderBookSet standard;
    mde::FlatOrderBookSet flat;
    mde::OrderBookSet engine;
    auto apply = [&](auto&& event) {
        event(standard);
        event(flat);
        event(engine);
    };

    std::uint64_t seed = 12345;
    auto next = [&seed]() {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        return seed >> 33;
    };
    std::vector<std::uint64_t> live;
    std::unordered_map<std::uint64_t, std::uint32_t> shares_left;
    std::uint64_t next_ref = 1;
    auto new_ref = [&]() {
        next_ref += 1 + next() % 5;                                // gaps between IDs
        if (next() % 50 == 0) next_ref += 1'000 + next() % 9'000;  // and the odd jump
        return next_ref;
    };

    for (int i = 0; i < 50'000; ++i) {
        const auto roll = next() % 100;
        if (live.empty() || roll < 45) {
            const std::uint64_t ref = new_ref();
            const char side = next() % 2 == 0 ? 'B' : 'S';
            const auto locate = static_cast<std::uint16_t>(1 + next() % 20);
            auto price = static_cast<std::uint32_t>((side == 'B' ? 1000 - next() % 50 : 1001 + next() % 50) * 100);
            const auto odd = next() % 40;
            if (odd == 0) price = static_cast<std::uint32_t>((200 + next() % 4'000) * 100);  // far from the market
            if (odd == 1) price = static_cast<std::uint32_t>(1 + next() % 9'999);           // under $1, sub-penny
            const auto shares = static_cast<std::uint32_t>(1 + next() % 1000);
            apply([&](auto& b) { b.add(locate, ref, side, shares, price); });
            live.push_back(ref);
            shares_left[ref] = shares;
            continue;
        }
        const std::size_t idx = next() % live.size();
        const std::uint64_t ref = live[idx];
        if (roll < 70) {  // delete
            apply([&](auto& b) { b.remove(ref); });
            shares_left.erase(ref);
            live[idx] = live.back();
            live.pop_back();
        } else if (roll < 85) {  // replace
            const std::uint64_t replacement = new_ref();
            const auto shares = static_cast<std::uint32_t>(1 + next() % 1000);
            const auto price = static_cast<std::uint32_t>((990 + next() % 20) * 100);
            apply([&](auto& b) { b.replace(ref, replacement, shares, price); });
            shares_left.erase(ref);
            shares_left[replacement] = shares;
            live[idx] = replacement;
        } else {  // execute part or all of it
            const std::uint32_t have = shares_left[ref];
            const auto take = static_cast<std::uint32_t>(1 + next() % have);
            apply([&](auto& b) { b.execute(ref, take); });
            if (take == have) {
                shares_left.erase(ref);
                live[idx] = live.back();
                live.pop_back();
            } else {
                shares_left[ref] = have - take;
            }
        }
    }

    EXPECT_EQ(standard.live_orders(), live.size());
    const std::uint64_t want = standard.fingerprint();
    apply([&](auto& b) {
        using B = std::decay_t<decltype(b)>;
        const std::string name = std::string(B::OrderIndex::kName) + " + " + B::PriceLevels::kName;
        EXPECT_EQ(b.errors().total(), 0u) << name;
        EXPECT_EQ(b.fingerprint(), want) << name;
        std::string why;
        EXPECT_TRUE(b.check_invariants(&why)) << name << ": " << why;
    });
}

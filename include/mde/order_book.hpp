#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "mde/order_index.hpp"
#include "mde/price_levels.hpp"

namespace mde {

struct BookErrors {
    std::uint64_t unknown_ref = 0;     // execute, cancel, delete or replace of an order we don't have
    std::uint64_t duplicate_ref = 0;   // add with a reference number that's already live
    std::uint64_t overfill = 0;        // executed or cancelled more shares than the order held
    std::uint64_t level_mismatch = 0;  // a price level disagreed with its orders (should never happen)
    [[nodiscard]] std::uint64_t total() const { return unknown_ref + duplicate_ref + overfill + level_mismatch; }
};

// Every stock's book, plus the table of live orders that ITCH events point at by reference
// number. The order table and the price levels are template parameters, so each step of the
// optimization shares every other line of code.
template <class Index, class Levels>
class BasicOrderBookSet {
public:
    using OrderIndex = Index;
    using PriceLevels = Levels;
    using Book = BasicBook<Levels>;

    explicit BasicOrderBookSet(std::size_t expected_live_orders = 0);

    void set_symbol(std::uint16_t locate, std::string_view symbol);  // 'R' stock directory

    void add(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares, std::uint32_t price);  // 'A', 'F'
    void execute(std::uint64_t ref, std::uint32_t shares);  // 'E', 'C': partial or full fill
    void cancel(std::uint64_t ref, std::uint32_t shares);   // 'X': partial cancel
    void remove(std::uint64_t ref);                         // 'D'
    void replace(std::uint64_t old_ref, std::uint64_t new_ref, std::uint32_t shares, std::uint32_t price);  // 'U'

    [[nodiscard]] const Book* book(std::uint16_t locate) const;
    [[nodiscard]] std::optional<std::uint16_t> locate_of(std::string_view symbol) const;
    [[nodiscard]] std::string_view symbol_of(std::uint16_t locate) const;

    [[nodiscard]] std::size_t symbols() const { return locate_by_symbol_.size(); }
    [[nodiscard]] std::size_t live_orders() const { return orders_.size(); }
    [[nodiscard]] std::size_t peak_live_orders() const { return peak_live_; }
    [[nodiscard]] std::size_t books_with_orders() const;
    [[nodiscard]] std::size_t crossed_books() const;
    [[nodiscard]] const BookErrors& errors() const { return errors_; }

    // Rebuilds every level from the live orders and compares it with the books. Slow: for
    // tests and end-of-run checks.
    [[nodiscard]] bool check_invariants(std::string* why = nullptr) const;

    // A hash of every level in every book, to prove two replays built the same books.
    [[nodiscard]] std::uint64_t fingerprint() const;

private:
    Book& book_for(std::uint16_t locate);
    void take_shares(typename Index::Handle h, std::uint32_t shares);

    std::vector<Book> books_;  // index = stock locate (small, dense numbers)
    std::vector<std::string> symbols_;
    std::unordered_map<std::string, std::uint16_t> locate_by_symbol_;
    Index orders_;  // order reference number -> live order
    std::size_t peak_live_ = 0;
    BookErrors errors_;
};

// The three designs in the optimization climb (see naive_replay):
using StdOrderBookSet = BasicOrderBookSet<StdOrderIndex, MapLevels>;    // standard containers
using FlatOrderBookSet = BasicOrderBookSet<FlatOrderIndex, MapLevels>;  // + open addressing
using OrderBookSet = BasicOrderBookSet<FlatOrderIndex, LadderLevels>;   // + price ladder: the engine

extern template class BasicOrderBookSet<StdOrderIndex, MapLevels>;
extern template class BasicOrderBookSet<FlatOrderIndex, MapLevels>;
extern template class BasicOrderBookSet<FlatOrderIndex, LadderLevels>;

}  // namespace mde

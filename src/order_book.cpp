#include "mde/order_book.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "mde/fingerprint.hpp"

namespace mde {

template <class Index, class Levels>
BasicOrderBookSet<Index, Levels>::BasicOrderBookSet(std::size_t expected_live_orders) : orders_(expected_live_orders) {}

template <class Index, class Levels>
typename BasicOrderBookSet<Index, Levels>::Book& BasicOrderBookSet<Index, Levels>::book_for(std::uint16_t locate) {
    if (locate >= books_.size()) books_.resize(static_cast<std::size_t>(locate) + 1);
    return books_[locate];
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::set_symbol(std::uint16_t locate, std::string_view symbol) {
    book_for(locate);
    if (locate >= symbols_.size()) symbols_.resize(static_cast<std::size_t>(locate) + 1);
    symbols_[locate] = std::string(symbol);
    locate_by_symbol_[std::string(symbol)] = locate;
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::add(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
                                           std::uint32_t price) {
    if (!orders_.insert(ref, OrderRecord{price, shares, locate, side})) {
        ++errors_.duplicate_ref;
        return;
    }
    book_for(locate).add(side, price, shares);
    peak_live_ = std::max(peak_live_, orders_.size());
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::take_shares(typename Index::Handle h, std::uint32_t shares) {
    OrderRecord& o = orders_.record(h);
    if (shares > o.shares) {
        ++errors_.overfill;
        shares = o.shares;
    }
    if (!books_[o.locate].reduce(o.side, o.price, shares)) ++errors_.level_mismatch;
    o.shares -= shares;
    if (o.shares == 0) orders_.erase(h);
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::execute(std::uint64_t ref, std::uint32_t shares) {
    const auto h = orders_.find(ref);
    if (!orders_.found(h)) {
        ++errors_.unknown_ref;
        return;
    }
    take_shares(h, shares);
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::cancel(std::uint64_t ref, std::uint32_t shares) {
    execute(ref, shares);  // same effect on the book: the order shrinks, or leaves at zero
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::remove(std::uint64_t ref) {
    const auto h = orders_.find(ref);
    if (!orders_.found(h)) {
        ++errors_.unknown_ref;
        return;
    }
    take_shares(h, orders_.record(h).shares);
}

template <class Index, class Levels>
void BasicOrderBookSet<Index, Levels>::replace(std::uint64_t old_ref, std::uint64_t new_ref, std::uint32_t shares,
                                               std::uint32_t price) {
    const auto h = orders_.find(old_ref);
    if (!orders_.found(h)) {
        ++errors_.unknown_ref;
        return;
    }
    // A replace is a delete plus an add: new reference number, price and size, same stock and
    // side. The order also loses its place in the queue at its price.
    const OrderRecord old = orders_.record(h);
    take_shares(h, old.shares);
    add(old.locate, new_ref, old.side, shares, price);
}

template <class Index, class Levels>
const typename BasicOrderBookSet<Index, Levels>::Book* BasicOrderBookSet<Index, Levels>::book(std::uint16_t locate) const {
    return locate < books_.size() ? &books_[locate] : nullptr;
}

template <class Index, class Levels>
std::optional<std::uint16_t> BasicOrderBookSet<Index, Levels>::locate_of(std::string_view symbol) const {
    const auto it = locate_by_symbol_.find(std::string(symbol));
    if (it == locate_by_symbol_.end()) return std::nullopt;
    return it->second;
}

template <class Index, class Levels>
std::string_view BasicOrderBookSet<Index, Levels>::symbol_of(std::uint16_t locate) const {
    return locate < symbols_.size() ? std::string_view(symbols_[locate]) : std::string_view();
}

template <class Index, class Levels>
std::size_t BasicOrderBookSet<Index, Levels>::books_with_orders() const {
    return static_cast<std::size_t>(
        std::count_if(books_.begin(), books_.end(), [](const Book& b) { return !b.empty(); }));
}

template <class Index, class Levels>
std::size_t BasicOrderBookSet<Index, Levels>::crossed_books() const {
    return static_cast<std::size_t>(
        std::count_if(books_.begin(), books_.end(), [](const Book& b) { return b.crossed(); }));
}

template <class Index, class Levels>
bool BasicOrderBookSet<Index, Levels>::check_invariants(std::string* why) const {
    auto fail = [why](std::string msg) {
        if (why != nullptr) *why = std::move(msg);
        return false;
    };

    std::vector<std::map<std::uint32_t, std::uint64_t>> bids(books_.size());
    std::vector<std::map<std::uint32_t, std::uint64_t>> asks(books_.size());
    std::string problem;
    orders_.for_each([&](std::uint64_t ref, const OrderRecord& o) {
        if (!problem.empty()) return;
        if (o.shares == 0) {
            problem = "live order " + std::to_string(ref) + " has 0 shares";
        } else if (o.locate >= books_.size()) {
            problem = "order " + std::to_string(ref) + " has no book";
        } else {
            (o.side == 'B' ? bids : asks)[o.locate][o.price] += o.shares;
        }
    });
    if (!problem.empty()) return fail(problem);

    // Every level must match the orders resting there, and levels must come out best first
    // (falling bid prices, rising ask prices).
    auto side_matches = [](const auto& side, const std::map<std::uint32_t, std::uint64_t>& want, bool bids_side) {
        bool ok = side.size() == want.size();
        bool first = true;
        std::uint32_t prev = 0;
        side.for_each_best_first([&](std::uint32_t price, std::uint64_t qty) {
            const auto it = want.find(price);
            if (qty == 0 || it == want.end() || it->second != qty) ok = false;
            if (!first && (bids_side ? price >= prev : price <= prev)) ok = false;
            first = false;
            prev = price;
        });
        return ok;
    };
    for (std::size_t loc = 0; loc < books_.size(); ++loc) {
        const Book& b = books_[loc];
        if (!side_matches(b.bids(), bids[loc], true)) return fail("bid levels differ for locate " + std::to_string(loc));
        if (!side_matches(b.asks(), asks[loc], false)) return fail("ask levels differ for locate " + std::to_string(loc));
    }
    return true;
}

template <class Index, class Levels>
std::uint64_t BasicOrderBookSet<Index, Levels>::fingerprint() const {
    std::uint64_t h = 0;
    for (std::size_t loc = 0; loc < books_.size(); ++loc) h = fold_book(h, loc, books_[loc]);
    return finish_fingerprint(h, orders_.size());
}

template class BasicOrderBookSet<StdOrderIndex, MapLevels>;
template class BasicOrderBookSet<FlatOrderIndex, MapLevels>;
template class BasicOrderBookSet<FlatOrderIndex, LadderLevels>;

}  // namespace mde

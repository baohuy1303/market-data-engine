#pragma once

// Price levels: the total shares resting at each price, one container per side of a book.
//
//   MapSide     a std::map per side. Simple, but every level is its own heap node, so each
//               update walks a tree of nodes scattered across memory.
//   LadderSide  an array with one slot per cent around the best price, so finding a level
//               is arithmetic instead of a search. This is what the engine uses.
//
// Both have the same interface, so a book can use either one.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <type_traits>

namespace mde {

struct Level {
    std::uint32_t price;   // in 1/10,000 of a dollar, as ITCH sends it
    std::uint64_t shares;  // total shares resting at this price
};

// Better{}(a, b) is true when price a is better than price b:
// std::greater<> for bids (higher is better), std::less<> for asks (lower is better).

template <class Better>
class MapSide {
public:
    void add(std::uint32_t price, std::uint64_t shares) { levels_[price] += shares; }

    // Takes shares off a level and drops the level when it reaches zero. Returns false if the
    // level is missing, or holds fewer shares than asked (the level is dropped then too).
    [[nodiscard]] bool reduce(std::uint32_t price, std::uint64_t shares) {
        const auto it = levels_.find(price);
        if (it == levels_.end()) return false;
        if (it->second < shares) {
            levels_.erase(it);
            return false;
        }
        it->second -= shares;
        if (it->second == 0) levels_.erase(it);
        return true;
    }

    [[nodiscard]] std::optional<Level> best() const {
        if (levels_.empty()) return std::nullopt;
        return Level{levels_.begin()->first, levels_.begin()->second};
    }

    template <class F>
    void for_each_best_first(F&& f) const {
        for (const auto& [price, shares] : levels_) f(price, shares);
    }

    [[nodiscard]] std::size_t size() const { return levels_.size(); }
    [[nodiscard]] bool empty() const { return levels_.empty(); }

private:
    std::map<std::uint32_t, std::uint64_t, Better> levels_;  // begin() is the best price
};

// The price ladder. Most updates land within a few cents of the best price, so each side
// keeps an array of 1,024 slots (one per cent, about $10 of prices) around it. A level's slot
// is (price - window start) / 1 cent: no search. A bitmap of the filled slots finds the next
// best level when the best one empties.
//
// Prices outside the window, or in fractions of a cent (stocks under $1 can trade that way),
// go to a small std::map beside it. When a new best price lands outside the window, the
// window moves so that price sits in its middle.
template <class Better>
class LadderSide {
public:
    static constexpr std::uint32_t kTick = 100;  // one cent in ITCH price units
    static constexpr std::size_t kSlots = 1024;
    static constexpr std::size_t kWords = kSlots / 64;  // 64-bit words in the bitmap
    static constexpr bool kBids = std::is_same_v<Better, std::greater<>>;

    void add(std::uint32_t price, std::uint64_t shares) {
        if (!window_ && price % kTick == 0) recenter(price);
        const std::size_t i = slot(price);
        if (i < kSlots) {
            if (window_->shares[i] == 0) {
                if (in_window_ == 0 || better_slot(i, best_)) best_ = i;
                set_bit(i);
                ++in_window_;
            }
            window_->shares[i] += shares;
            return;
        }
        const auto [it, inserted] = outside_.try_emplace(price, 0);
        it->second += shares;
        if (!inserted) return;
        if (outside_.size() == 1 || Better{}(price, outside_best_)) outside_best_ = price;
        // A new best price outside the window means the market moved: follow it.
        if (price % kTick == 0 && (in_window_ == 0 || Better{}(price, price_of(best_)))) recenter(price);
    }

    // Same contract as MapSide::reduce.
    [[nodiscard]] bool reduce(std::uint32_t price, std::uint64_t shares) {
        const std::size_t i = slot(price);
        if (i < kSlots) {
            std::uint64_t& resting = window_->shares[i];
            if (resting == 0) return false;
            if (resting < shares) {
                clear_slot(i);
                return false;
            }
            resting -= shares;
            if (resting == 0) clear_slot(i);
            return true;
        }
        const auto it = outside_.find(price);
        if (it == outside_.end()) return false;
        if (it->second < shares) {
            erase_outside(it);
            return false;
        }
        it->second -= shares;
        if (it->second == 0) erase_outside(it);
        return true;
    }

    [[nodiscard]] std::optional<Level> best() const {
        const bool window_has_levels = in_window_ > 0;
        if (!outside_.empty() && (!window_has_levels || Better{}(outside_best_, price_of(best_)))) {
            return Level{outside_best_, outside_.begin()->second};
        }
        if (window_has_levels) return Level{price_of(best_), window_->shares[best_]};
        return std::nullopt;
    }

    // The window and the outside map merged, best price first.
    template <class F>
    void for_each_best_first(F&& f) const {
        auto it = outside_.begin();
        auto visit = [&](std::size_t i) {
            if (window_->shares[i] == 0) return;
            const std::uint32_t price = price_of(i);
            for (; it != outside_.end() && Better{}(it->first, price); ++it) f(it->first, it->second);
            f(price, window_->shares[i]);
        };
        if (in_window_ > 0) {
            if constexpr (kBids) {
                for (std::size_t i = kSlots; i-- > 0;) visit(i);
            } else {
                for (std::size_t i = 0; i < kSlots; ++i) visit(i);
            }
        }
        for (; it != outside_.end(); ++it) f(it->first, it->second);
    }

    [[nodiscard]] std::size_t size() const { return in_window_ + outside_.size(); }
    [[nodiscard]] bool empty() const { return size() == 0; }
    [[nodiscard]] std::size_t recenters() const { return recenters_; }

private:
    struct Window {
        std::uint64_t shares[kSlots] = {};
        std::uint64_t filled[kWords] = {};  // bit i is set when slot i holds a level
    };
    using OutsideMap = std::map<std::uint32_t, std::uint64_t, Better>;

    static bool better_slot(std::size_t a, std::size_t b) { return kBids ? a > b : a < b; }

    std::uint32_t price_of(std::size_t i) const { return base_ + static_cast<std::uint32_t>(i) * kTick; }

    // The window slot for a price, or kSlots if the price isn't in the window.
    std::size_t slot(std::uint32_t price) const {
        if (!window_ || price < base_ || price % kTick != 0) return kSlots;
        const std::size_t i = (price - base_) / kTick;
        return i < kSlots ? i : kSlots;
    }

    void set_bit(std::size_t i) { window_->filled[i / 64] |= std::uint64_t{1} << (i % 64); }

    void clear_slot(std::size_t i) {
        window_->shares[i] = 0;
        window_->filled[i / 64] &= ~(std::uint64_t{1} << (i % 64));
        --in_window_;
        if (i == best_ && in_window_ > 0) best_ = next_worse(i);
    }

    // The best filled slot that is worse than `from`. Only called when one exists.
    std::size_t next_worse(std::size_t from) const {
        std::size_t w = from / 64;
        const std::size_t b = from % 64;
        if constexpr (kBids) {  // worse is lower: the highest set bit below `from`
            std::uint64_t bits = window_->filled[w] & ((std::uint64_t{1} << b) - 1);
            while (bits == 0) bits = window_->filled[--w];
            return w * 64 + 63 - static_cast<std::size_t>(std::countl_zero(bits));
        } else {  // worse is higher: the lowest set bit above `from`
            std::uint64_t bits = b == 63 ? 0 : window_->filled[w] & (~std::uint64_t{0} << (b + 1));
            while (bits == 0) bits = window_->filled[++w];
            return w * 64 + static_cast<std::size_t>(std::countr_zero(bits));
        }
    }

    // The best filled slot, found by scanning the bitmap. Only needed after the window moves.
    std::size_t scan_best() const {
        if constexpr (kBids) {
            for (std::size_t w = kWords; w-- > 0;) {
                if (window_->filled[w] != 0) {
                    return w * 64 + 63 - static_cast<std::size_t>(std::countl_zero(window_->filled[w]));
                }
            }
        } else {
            for (std::size_t w = 0; w < kWords; ++w) {
                if (window_->filled[w] != 0) return w * 64 + static_cast<std::size_t>(std::countr_zero(window_->filled[w]));
            }
        }
        return 0;
    }

    void erase_outside(typename OutsideMap::iterator it) {
        const bool was_best = it == outside_.begin();
        outside_.erase(it);
        if (was_best && !outside_.empty()) outside_best_ = outside_.begin()->first;
    }

    // Moves the window so `center` (a whole-cent price) sits in its middle: every level in the
    // window goes to the outside map, then the ones that fit the new window come back. Rare.
    void recenter(std::uint32_t center) {
        if (!window_) {
            window_ = std::make_unique<Window>();
        } else {
            ++recenters_;
            for (std::size_t w = 0; w < kWords; ++w) {
                for (std::uint64_t bits = window_->filled[w]; bits != 0; bits &= bits - 1) {
                    const std::size_t i = w * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                    outside_.emplace(price_of(i), window_->shares[i]);
                    window_->shares[i] = 0;
                }
                window_->filled[w] = 0;
            }
        }
        in_window_ = 0;
        constexpr std::uint32_t kHalf = static_cast<std::uint32_t>(kSlots / 2) * kTick;
        base_ = center > kHalf ? center - kHalf : 0;
        for (auto it = outside_.begin(); it != outside_.end();) {
            const std::size_t i = slot(it->first);
            if (i < kSlots) {
                window_->shares[i] = it->second;
                set_bit(i);
                ++in_window_;
                it = outside_.erase(it);
            } else {
                ++it;
            }
        }
        if (in_window_ > 0) best_ = scan_best();
        if (!outside_.empty()) outside_best_ = outside_.begin()->first;
    }

    std::unique_ptr<Window> window_;  // allocated on the side's first whole-cent price
    std::uint32_t base_ = 0;          // price of slot 0
    std::size_t in_window_ = 0;       // levels in the window
    std::size_t best_ = 0;            // slot of the best price in the window (when it has levels)
    std::uint32_t outside_best_ = 0;  // best price in outside_ (when it isn't empty)
    std::size_t recenters_ = 0;       // times the window moved
    OutsideMap outside_;              // levels outside the window, best first
};

// The two sides of a book, chosen together.
struct MapLevels {
    static constexpr const char* kName = "std::map";
    using Bids = MapSide<std::greater<>>;
    using Asks = MapSide<std::less<>>;
};

struct LadderLevels {
    static constexpr const char* kName = "price ladder";
    using Bids = LadderSide<std::greater<>>;
    using Asks = LadderSide<std::less<>>;
};

// One stock's book: the total shares at each price on each side. ITCH sends every order
// (market by order); the book keeps the per-price totals traders read (market by price).
template <class Levels>
class BasicBook {
public:
    void add(char side, std::uint32_t price, std::uint64_t shares) {
        if (side == 'B') {
            bids_.add(price, shares);
        } else {
            asks_.add(price, shares);
        }
    }

    // False if the level was missing or held fewer shares than asked.
    [[nodiscard]] bool reduce(char side, std::uint32_t price, std::uint64_t shares) {
        return side == 'B' ? bids_.reduce(price, shares) : asks_.reduce(price, shares);
    }

    [[nodiscard]] std::optional<Level> best_bid() const { return bids_.best(); }
    [[nodiscard]] std::optional<Level> best_ask() const { return asks_.best(); }
    [[nodiscard]] bool crossed() const {  // best bid at or above best ask
        const auto bid = bids_.best();
        const auto ask = asks_.best();
        return bid && ask && bid->price >= ask->price;
    }
    [[nodiscard]] bool empty() const { return bids_.empty() && asks_.empty(); }
    [[nodiscard]] std::size_t bid_levels() const { return bids_.size(); }
    [[nodiscard]] std::size_t ask_levels() const { return asks_.size(); }

    [[nodiscard]] const typename Levels::Bids& bids() const { return bids_; }
    [[nodiscard]] const typename Levels::Asks& asks() const { return asks_; }

private:
    typename Levels::Bids bids_;
    typename Levels::Asks asks_;
};

using MapBook = BasicBook<MapLevels>;  // used by the naive version in naive_replay

}  // namespace mde

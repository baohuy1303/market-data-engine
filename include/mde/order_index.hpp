#pragma once

// Order tables: every live order, found by its order reference number (ref).
//
//   StdOrderIndex   std::unordered_map. Every order is its own heap node, so each lookup
//                   follows a pointer to wherever that node was allocated.
//   FlatOrderIndex  open addressing: orders sit inside one array of slots, so a lookup
//                   usually reads a single cache line. This is what the engine uses.
//
// Both have the same interface, so a book can use either one:
//   find(ref) -> Handle    found(h) -> bool    record(h) -> OrderRecord&
//   insert(ref, record) -> false if ref is already live
//   erase(h)    size()    for_each(f(ref, record))

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mde {

// What the book keeps for each live order.
struct OrderRecord {
    std::uint32_t price;   // in 1/10,000 of a dollar
    std::uint32_t shares;  // shares still resting
    std::uint16_t locate;  // which stock
    char side;             // 'B' or 'S'
};

class StdOrderIndex {
    using Map = std::unordered_map<std::uint64_t, OrderRecord>;

public:
    using Handle = Map::iterator;
    static constexpr const char* kName = "std::unordered_map";

    explicit StdOrderIndex(std::size_t expected_orders = 0) {
        if (expected_orders > 0) map_.reserve(expected_orders);
    }

    [[nodiscard]] Handle find(std::uint64_t ref) { return map_.find(ref); }
    [[nodiscard]] bool found(Handle h) const { return h != map_.end(); }
    [[nodiscard]] static OrderRecord& record(Handle h) { return h->second; }
    [[nodiscard]] bool insert(std::uint64_t ref, const OrderRecord& o) { return map_.try_emplace(ref, o).second; }
    void erase(Handle h) { map_.erase(h); }
    [[nodiscard]] std::size_t size() const { return map_.size(); }

    template <class F>
    void for_each(F&& f) const {
        for (const auto& [ref, o] : map_) f(ref, o);
    }

private:
    Map map_;
};

// Open addressing with linear probing:
//   - Fibonacci hashing: multiply the ref by 2^64 / golden ratio and keep the top bits. The
//     feed's refs mostly count up, and this spreads them evenly across the table.
//   - The capacity is a power of two and doubles before the table gets 70% full, because
//     probe runs get long past that.
//   - Deletes shift later entries back into the hole instead of leaving tombstones, so
//     lookups don't slow down as a day's worth of deletes piles up.
class FlatOrderIndex {
public:
    using Handle = std::size_t;  // slot position
    static constexpr Handle kNone = static_cast<std::size_t>(-1);
    static constexpr const char* kName = "open addressing";

    // Rounded up to a power of two. 4M slots hold a full day's peak (1.8M orders) at 43% full.
    explicit FlatOrderIndex(std::size_t slots = 0) { rebuild(std::bit_ceil(std::max<std::size_t>(slots, 1024))); }

    [[nodiscard]] Handle find(std::uint64_t ref) const {
        for (std::size_t i = home(ref);; i = (i + 1) & mask_) {
            const std::uint64_t r = slots_[i].ref;
            if (r == kEmpty) return kNone;  // checked first, so looking up kEmpty itself finds nothing
            if (r == ref) return i;
        }
    }

    [[nodiscard]] bool found(Handle h) const { return h != kNone; }
    [[nodiscard]] OrderRecord& record(Handle h) { return slots_[h].order; }

    [[nodiscard]] bool insert(std::uint64_t ref, const OrderRecord& o) {
        if (ref == kEmpty) return false;  // reserved to mark empty slots
        if (size_ + 1 > max_load_) rebuild(slots_.size() * 2);
        std::size_t i = home(ref);
        for (; slots_[i].ref != kEmpty; i = (i + 1) & mask_) {
            if (slots_[i].ref == ref) return false;
        }
        slots_[i] = Slot{ref, o};
        ++size_;
        return true;
    }

    // Backward-shift delete: walk the run after the hole and move entries back into it. An
    // entry stays put if its home slot lies between the hole and where it sits now, since
    // moving it would put it before its home, where lookups never look. Invalidates handles.
    void erase(Handle hole) {
        std::size_t i = hole;
        for (std::size_t j = (i + 1) & mask_; slots_[j].ref != kEmpty; j = (j + 1) & mask_) {
            const std::size_t k = home(slots_[j].ref);
            const bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
            if (!stays) {
                slots_[i] = slots_[j];
                i = j;
            }
        }
        slots_[i].ref = kEmpty;
        --size_;
    }

    [[nodiscard]] std::size_t size() const { return size_; }
    [[nodiscard]] std::size_t capacity() const { return slots_.size(); }

    template <class F>
    void for_each(F&& f) const {
        for (const Slot& s : slots_) {
            if (s.ref != kEmpty) f(s.ref, s.order);
        }
    }

private:
    struct Slot {
        std::uint64_t ref;
        OrderRecord order;  // stored in the slot itself: no pointer to follow
    };
    static constexpr std::uint64_t kEmpty = ~std::uint64_t{0};
    static constexpr double kMaxLoad = 0.7;

    std::size_t home(std::uint64_t ref) const {
        return static_cast<std::size_t>((ref * 0x9E3779B97F4A7C15ULL) >> shift_);
    }

    void rebuild(std::size_t capacity) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(capacity, Slot{kEmpty, OrderRecord{}});
        mask_ = capacity - 1;
        shift_ = 64 - std::countr_zero(capacity);
        max_load_ = static_cast<std::size_t>(static_cast<double>(capacity) * kMaxLoad);
        size_ = 0;
        for (const Slot& s : old) {
            if (s.ref != kEmpty) place(s.ref, s.order);
        }
    }

    // Puts an entry known to be new into the first free slot of its run (used by rebuild).
    void place(std::uint64_t ref, const OrderRecord& o) {
        std::size_t i = home(ref);
        while (slots_[i].ref != kEmpty) i = (i + 1) & mask_;
        slots_[i] = Slot{ref, o};
        ++size_;
    }

    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    int shift_ = 0;
    std::size_t size_ = 0;
    std::size_t max_load_ = 0;
};

}  // namespace mde

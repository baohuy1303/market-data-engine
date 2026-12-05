#pragma once

#include <cstddef>
#include <cstdint>

#include "mde/order_book.hpp"

namespace mde {

// splitmix64 step: mixes bits so the result changes when any input does.
inline std::uint64_t fingerprint_mix(std::uint64_t h, std::uint64_t v) noexcept {
    std::uint64_t z = h + v + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

// Folds one stock's book into a running fingerprint. Every replay (the engine, the naive
// version, multicast) uses this, so equal fingerprints mean they built the same books.
// Levels go in best first on each side, whatever container holds them, so a std::map book
// and a price-ladder book with the same levels give the same fingerprint.
template <class BookT>
std::uint64_t fold_book(std::uint64_t h, std::size_t locate, const BookT& b) noexcept {
    auto fold = [&](std::uint32_t price, std::uint64_t qty) {
        h = fingerprint_mix(fingerprint_mix(fingerprint_mix(h, locate), price), qty);
    };
    b.bids().for_each_best_first(fold);
    h = fingerprint_mix(h, 0xB1D5);
    b.asks().for_each_best_first(fold);
    return fingerprint_mix(h, 0xA5C5);
}

inline std::uint64_t finish_fingerprint(std::uint64_t h, std::size_t live_orders) noexcept {
    return fingerprint_mix(h, live_orders);
}

}  // namespace mde

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "mde/byteorder.hpp"
#include "mde/itch.hpp"

namespace mde::itch {

// Writers for the message types the generator and the tests need. Each one writes
// at the spec offsets and returns the number of bytes written, which always equals
// message_length(type).

inline void encode_header(std::uint8_t* p, char type, std::uint16_t locate, std::uint64_t timestamp,
                          std::uint16_t tracking = 0) noexcept {
    p[0] = static_cast<std::uint8_t>(type);
    write_be16(p + 1, locate);
    write_be16(p + 3, tracking);
    write_be48(p + 5, timestamp);
}

// Alpha fields are left-aligned and padded with spaces.
inline void write_alpha(std::uint8_t* p, std::string_view s, std::size_t width) noexcept {
    for (std::size_t i = 0; i < width; ++i) p[i] = static_cast<std::uint8_t>(i < s.size() ? s[i] : ' ');
}

inline std::size_t encode_system_event(std::uint8_t* p, std::uint64_t ts, char code) noexcept {
    encode_header(p, 'S', 0, ts);
    p[11] = static_cast<std::uint8_t>(code);
    return 12;
}

inline std::size_t encode_stock_directory(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                          std::string_view stock, char market_category,
                                          std::uint32_t round_lot) noexcept {
    encode_header(p, 'R', locate, ts);
    write_alpha(p + 11, stock, 8);
    p[19] = static_cast<std::uint8_t>(market_category);
    p[20] = 'N';                  // financial status: normal
    write_be32(p + 21, round_lot);
    p[25] = 'N';                  // round lots only
    p[26] = 'C';                  // issue classification: common stock
    write_alpha(p + 27, "Z", 2);  // issue sub-type
    p[29] = 'P';                  // authenticity: production
    p[30] = 'N';                  // short sale threshold
    p[31] = 'N';                  // IPO flag
    p[32] = '2';                  // LULD reference price tier
    p[33] = 'N';                  // ETP flag
    write_be32(p + 34, 0);        // ETP leverage factor
    p[38] = 'N';                  // inverse indicator
    return 39;
}

inline std::size_t encode_add_order(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                                    char side, std::uint32_t shares, std::string_view stock,
                                    std::uint32_t price) noexcept {
    encode_header(p, 'A', locate, ts);
    write_be64(p + 11, ref);
    p[19] = static_cast<std::uint8_t>(side);
    write_be32(p + 20, shares);
    write_alpha(p + 24, stock, 8);
    write_be32(p + 32, price);
    return 36;
}

inline std::size_t encode_add_order_mpid(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                         std::uint64_t ref, char side, std::uint32_t shares,
                                         std::string_view stock, std::uint32_t price,
                                         std::string_view attribution) noexcept {
    encode_add_order(p, locate, ts, ref, side, shares, stock, price);
    p[0] = 'F';
    write_alpha(p + 36, attribution, 4);
    return 40;
}

inline std::size_t encode_order_executed(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                         std::uint64_t ref, std::uint32_t shares,
                                         std::uint64_t match) noexcept {
    encode_header(p, 'E', locate, ts);
    write_be64(p + 11, ref);
    write_be32(p + 19, shares);
    write_be64(p + 23, match);
    return 31;
}

inline std::size_t encode_order_executed_with_price(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                                    std::uint64_t ref, std::uint32_t shares,
                                                    std::uint64_t match, char printable,
                                                    std::uint32_t price) noexcept {
    encode_header(p, 'C', locate, ts);
    write_be64(p + 11, ref);
    write_be32(p + 19, shares);
    write_be64(p + 23, match);
    p[31] = static_cast<std::uint8_t>(printable);
    write_be32(p + 32, price);
    return 36;
}

inline std::size_t encode_order_cancel(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                       std::uint64_t ref, std::uint32_t shares) noexcept {
    encode_header(p, 'X', locate, ts);
    write_be64(p + 11, ref);
    write_be32(p + 19, shares);
    return 23;
}

inline std::size_t encode_order_delete(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                       std::uint64_t ref) noexcept {
    encode_header(p, 'D', locate, ts);
    write_be64(p + 11, ref);
    return 19;
}

inline std::size_t encode_order_replace(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                        std::uint64_t old_ref, std::uint64_t new_ref,
                                        std::uint32_t shares, std::uint32_t price) noexcept {
    encode_header(p, 'U', locate, ts);
    write_be64(p + 11, old_ref);
    write_be64(p + 19, new_ref);
    write_be32(p + 27, shares);
    write_be32(p + 31, price);
    return 35;
}

inline std::size_t encode_trade(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                                char side, std::uint32_t shares, std::string_view stock,
                                std::uint32_t price, std::uint64_t match) noexcept {
    encode_header(p, 'P', locate, ts);
    write_be64(p + 11, ref);
    p[19] = static_cast<std::uint8_t>(side);
    write_be32(p + 20, shares);
    write_alpha(p + 24, stock, 8);
    write_be32(p + 32, price);
    write_be64(p + 36, match);
    return 44;
}

inline std::size_t encode_cross_trade(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                      std::uint64_t shares, std::string_view stock, std::uint32_t price,
                                      std::uint64_t match, char cross_type) noexcept {
    encode_header(p, 'Q', locate, ts);
    write_be64(p + 11, shares);
    write_alpha(p + 19, stock, 8);
    write_be32(p + 27, price);
    write_be64(p + 31, match);
    p[39] = static_cast<std::uint8_t>(cross_type);
    return 40;
}

inline std::size_t encode_noii(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t paired,
                               std::uint64_t imbalance, char direction, std::string_view stock,
                               std::uint32_t far_price, std::uint32_t near_price, std::uint32_t ref_price,
                               char cross_type, char variation) noexcept {
    encode_header(p, 'I', locate, ts);
    write_be64(p + 11, paired);
    write_be64(p + 19, imbalance);
    p[27] = static_cast<std::uint8_t>(direction);
    write_alpha(p + 28, stock, 8);
    write_be32(p + 36, far_price);
    write_be32(p + 40, near_price);
    write_be32(p + 44, ref_price);
    p[48] = static_cast<std::uint8_t>(cross_type);
    p[49] = static_cast<std::uint8_t>(variation);
    return 50;
}

}  // namespace mde::itch

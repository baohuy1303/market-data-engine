#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

#include "mde/byteorder.hpp"

namespace mde::itch {

// Every ITCH 5.0 message starts with the same 11 bytes:
// type (1), stock locate (2), tracking number (2), timestamp (6).
inline constexpr std::size_t kHeaderLen = 11;

// Spec length of each message type, or 0 for a type we don't know.
// A mismatch with the 2-byte length prefix means a corrupt file.
constexpr std::uint16_t message_length(char type) noexcept {
    switch (type) {
        case 'S': return 12;  // System Event
        case 'R': return 39;  // Stock Directory
        case 'H': return 25;  // Stock Trading Action
        case 'Y': return 20;  // Reg SHO Restriction
        case 'L': return 26;  // Market Participant Position
        case 'V': return 35;  // MWCB Decline Level
        case 'W': return 12;  // MWCB Status
        case 'K': return 28;  // IPO Quoting Period Update
        case 'J': return 35;  // LULD Auction Collar
        case 'h': return 21;  // Operational Halt
        case 'A': return 36;  // Add Order
        case 'F': return 40;  // Add Order with MPID attribution
        case 'E': return 31;  // Order Executed
        case 'C': return 36;  // Order Executed with Price
        case 'X': return 23;  // Order Cancel (partial)
        case 'D': return 19;  // Order Delete
        case 'U': return 35;  // Order Replace
        case 'P': return 44;  // Trade (non-cross)
        case 'Q': return 40;  // Cross Trade
        case 'B': return 19;  // Broken Trade
        case 'I': return 50;  // Net Order Imbalance Indicator
        case 'N': return 20;  // Retail Price Improvement Indicator
        case 'O': return 48;  // Direct Listing with Capital Raise
        default: return 0;
    }
}

// Stock symbols are 8 bytes, right-padded with spaces, with no null terminator.
using Symbol = std::array<char, 8>;

// "AAPL    " -> "AAPL"
inline std::string_view trim(const Symbol& s) noexcept {
    std::size_t n = s.size();
    while (n > 0 && s[n - 1] == ' ') --n;
    return {s.data(), n};
}

struct Header {
    char type;
    std::uint16_t locate;    // the stock's number for the day, assigned in 'R' messages
    std::uint16_t tracking;
    std::uint64_t timestamp; // nanoseconds since midnight
};

struct SystemEvent { Header h; char event_code; };
struct StockDirectory { Header h; Symbol stock; char market_category; char financial_status; std::uint32_t round_lot_size; };
// 'A' and 'F' both decode to this; attribution stays blank for 'A'.
struct AddOrder { Header h; std::uint64_t order_ref; char side; std::uint32_t shares; Symbol stock; std::uint32_t price; std::array<char, 4> attribution; };
struct OrderExecuted { Header h; std::uint64_t order_ref; std::uint32_t shares; std::uint64_t match_number; };
struct OrderExecutedWithPrice { Header h; std::uint64_t order_ref; std::uint32_t shares; std::uint64_t match_number; char printable; std::uint32_t price; };
struct OrderCancel { Header h; std::uint64_t order_ref; std::uint32_t shares; };
struct OrderDelete { Header h; std::uint64_t order_ref; };
struct OrderReplace { Header h; std::uint64_t original_ref; std::uint64_t new_ref; std::uint32_t shares; std::uint32_t price; };
struct Trade { Header h; std::uint64_t order_ref; char side; std::uint32_t shares; Symbol stock; std::uint32_t price; std::uint64_t match_number; };

// Decoders take a pointer to the message's first byte (its type). The caller has
// already checked the length. Fields are read one by one at their spec offsets, never
// by casting the buffer to a struct: that would be undefined behavior, ignore padding,
// and read the integers in the wrong byte order.

inline Header decode_header(const std::uint8_t* p) noexcept {
    return {static_cast<char>(p[0]), read_be16(p + 1), read_be16(p + 3), read_be48(p + 5)};
}

inline Symbol read_symbol(const std::uint8_t* p) noexcept {
    Symbol s;
    std::memcpy(s.data(), p, s.size());
    return s;
}

inline SystemEvent decode_system_event(const std::uint8_t* p) noexcept {
    return {decode_header(p), static_cast<char>(p[11])};
}

inline StockDirectory decode_stock_directory(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_symbol(p + 11), static_cast<char>(p[19]), static_cast<char>(p[20]), read_be32(p + 21)};
}

inline AddOrder decode_add_order(const std::uint8_t* p) noexcept {
    AddOrder m{decode_header(p), read_be64(p + 11), static_cast<char>(p[19]), read_be32(p + 20),
               read_symbol(p + 24), read_be32(p + 32), {' ', ' ', ' ', ' '}};
    if (m.h.type == 'F') std::memcpy(m.attribution.data(), p + 36, m.attribution.size());
    return m;
}

inline OrderExecuted decode_order_executed(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11), read_be32(p + 19), read_be64(p + 23)};
}

inline OrderExecutedWithPrice decode_order_executed_with_price(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11), read_be32(p + 19), read_be64(p + 23),
            static_cast<char>(p[31]), read_be32(p + 32)};
}

inline OrderCancel decode_order_cancel(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11), read_be32(p + 19)};
}

inline OrderDelete decode_order_delete(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11)};
}

inline OrderReplace decode_order_replace(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11), read_be64(p + 19), read_be32(p + 27), read_be32(p + 31)};
}

inline Trade decode_trade(const std::uint8_t* p) noexcept {
    return {decode_header(p), read_be64(p + 11), static_cast<char>(p[19]), read_be32(p + 20),
            read_symbol(p + 24), read_be32(p + 32), read_be64(p + 36)};
}

// Handlers inherit this and hide only the methods they care about.
struct NullHandler {
    void on_system_event(const SystemEvent&) {}
    void on_stock_directory(const StockDirectory&) {}
    void on_add(const AddOrder&) {}
    void on_executed(const OrderExecuted&) {}
    void on_executed_with_price(const OrderExecutedWithPrice&) {}
    void on_cancel(const OrderCancel&) {}
    void on_delete(const OrderDelete&) {}
    void on_replace(const OrderReplace&) {}
    void on_trade(const Trade&) {}
    void on_other(const std::uint8_t*) {}
};

// Decodes one message and calls the matching handler method. The handler is a template
// parameter, not a virtual interface, so the compiler can inline every call.
template <class Handler>
inline void dispatch(const std::uint8_t* msg, Handler& h) {
    switch (static_cast<char>(msg[0])) {
        case 'A':
        case 'F': h.on_add(decode_add_order(msg)); break;
        case 'E': h.on_executed(decode_order_executed(msg)); break;
        case 'C': h.on_executed_with_price(decode_order_executed_with_price(msg)); break;
        case 'X': h.on_cancel(decode_order_cancel(msg)); break;
        case 'D': h.on_delete(decode_order_delete(msg)); break;
        case 'U': h.on_replace(decode_order_replace(msg)); break;
        case 'P': h.on_trade(decode_trade(msg)); break;
        case 'R': h.on_stock_directory(decode_stock_directory(msg)); break;
        case 'S': h.on_system_event(decode_system_event(msg)); break;
        default: h.on_other(msg); break;
    }
}

struct FrameResult {
    std::uint64_t messages = 0;    // valid messages passed to the callback
    std::uint64_t unknown = 0;     // a type we don't know: skipped
    std::uint64_t bad_length = 0;  // prefix disagrees with the spec length: skipped
    bool truncated = false;        // the buffer ends partway through a message
    bool stopped = false;          // the callback asked to stop early
    std::size_t bytes_used = 0;    // bytes consumed, up to the last message handled
};

// Walks a buffer of [2-byte length][message] records, the layout of Nasdaq's ITCH files,
// and calls f(msg, len) for every valid message. If f returns bool, false stops the walk.
template <class F>
inline FrameResult for_each_message(const std::uint8_t* data, std::size_t size, F&& f) {
    FrameResult r;
    std::size_t pos = 0;
    while (pos + 2 <= size) {
        const std::uint16_t len = read_be16(data + pos);
        if (pos + 2 + len > size) {
            r.truncated = true;
            break;
        }
        const std::uint8_t* msg = data + pos + 2;
        const std::uint16_t expected = len == 0 ? 0 : message_length(static_cast<char>(msg[0]));
        if (expected == 0) {
            ++r.unknown;
        } else if (expected != len) {
            ++r.bad_length;
        } else {
            if constexpr (std::is_same_v<std::invoke_result_t<F&, const std::uint8_t*, std::uint16_t>, bool>) {
                if (!f(msg, len)) {
                    r.stopped = true;
                    break;
                }
            } else {
                f(msg, len);
            }
            ++r.messages;
        }
        pos += 2 + len;
    }
    r.bytes_used = pos;
    return r;
}

}  // namespace mde::itch

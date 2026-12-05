#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "mde/itch.hpp"
#include "mde/itch_encode.hpp"

using namespace mde::itch;

namespace {

constexpr std::uint64_t kTs = 34'200'123'456'789ULL;  // 9:30:00.123456789

// Appends [2-byte length][message] the way Nasdaq's files store it.
template <class Encode>
void append(std::vector<std::uint8_t>& out, Encode encode) {
    std::array<std::uint8_t, 64> msg{};
    const std::size_t len = encode(msg.data());
    out.push_back(static_cast<std::uint8_t>(len >> 8));
    out.push_back(static_cast<std::uint8_t>(len));
    out.insert(out.end(), msg.begin(), msg.begin() + static_cast<std::ptrdiff_t>(len));
}

}  // namespace

TEST(Itch, MessageLengthsMatchTheSpec) {
    EXPECT_EQ(message_length('S'), 12);
    EXPECT_EQ(message_length('R'), 39);
    EXPECT_EQ(message_length('A'), 36);
    EXPECT_EQ(message_length('F'), 40);
    EXPECT_EQ(message_length('E'), 31);
    EXPECT_EQ(message_length('C'), 36);
    EXPECT_EQ(message_length('X'), 23);
    EXPECT_EQ(message_length('D'), 19);
    EXPECT_EQ(message_length('U'), 35);
    EXPECT_EQ(message_length('P'), 44);
    EXPECT_EQ(message_length('Q'), 40);
    EXPECT_EQ(message_length('I'), 50);
    EXPECT_EQ(message_length('z'), 0);
}

TEST(Itch, EncodersWriteSpecLengths) {
    std::array<std::uint8_t, 64> b{};
    EXPECT_EQ(encode_system_event(b.data(), kTs, 'O'), message_length('S'));
    EXPECT_EQ(encode_stock_directory(b.data(), 1, kTs, "AAPL", 'Q', 100), message_length('R'));
    EXPECT_EQ(encode_add_order(b.data(), 1, kTs, 1, 'B', 1, "AAPL", 1), message_length('A'));
    EXPECT_EQ(encode_add_order_mpid(b.data(), 1, kTs, 1, 'B', 1, "AAPL", 1, "GSCO"), message_length('F'));
    EXPECT_EQ(encode_order_executed(b.data(), 1, kTs, 1, 1, 1), message_length('E'));
    EXPECT_EQ(encode_order_executed_with_price(b.data(), 1, kTs, 1, 1, 1, 'Y', 1), message_length('C'));
    EXPECT_EQ(encode_order_cancel(b.data(), 1, kTs, 1, 1), message_length('X'));
    EXPECT_EQ(encode_order_delete(b.data(), 1, kTs, 1), message_length('D'));
    EXPECT_EQ(encode_order_replace(b.data(), 1, kTs, 1, 2, 1, 1), message_length('U'));
    EXPECT_EQ(encode_trade(b.data(), 1, kTs, 0, 'S', 1, "AAPL", 1, 1), message_length('P'));
    EXPECT_EQ(encode_cross_trade(b.data(), 1, kTs, 1, "AAPL", 1, 1, 'O'), message_length('Q'));
    EXPECT_EQ(encode_noii(b.data(), 1, kTs, 1, 1, 'B', "AAPL", 1, 1, 1, 'O', ' '), message_length('I'));
}

TEST(Itch, TrimDropsPadding) {
    EXPECT_EQ(trim(Symbol{'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '}), "AAPL");
    EXPECT_EQ(trim(Symbol{'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'}), "ABCDEFGH");
    EXPECT_EQ(trim(Symbol{' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '}), "");
}

TEST(Itch, DecodesHeader) {
    std::array<std::uint8_t, 64> b{};
    encode_header(b.data(), 'A', 7, kTs, 3);
    const Header h = decode_header(b.data());
    EXPECT_EQ(h.type, 'A');
    EXPECT_EQ(h.locate, 7);
    EXPECT_EQ(h.tracking, 3);
    EXPECT_EQ(h.timestamp, kTs);
}

TEST(Itch, DecodesSystemEvent) {
    std::array<std::uint8_t, 64> b{};
    encode_system_event(b.data(), kTs, 'Q');
    const SystemEvent m = decode_system_event(b.data());
    EXPECT_EQ(m.event_code, 'Q');
    EXPECT_EQ(m.h.timestamp, kTs);
}

TEST(Itch, DecodesStockDirectory) {
    std::array<std::uint8_t, 64> b{};
    encode_stock_directory(b.data(), 42, kTs, "MSFT", 'Q', 100);
    const StockDirectory m = decode_stock_directory(b.data());
    EXPECT_EQ(m.h.locate, 42);
    EXPECT_EQ(trim(m.stock), "MSFT");
    EXPECT_EQ(m.market_category, 'Q');
    EXPECT_EQ(m.round_lot_size, 100u);
}

TEST(Itch, DecodesAddOrder) {
    std::array<std::uint8_t, 64> b{};
    encode_add_order(b.data(), 9, kTs, 123456789012ULL, 'S', 500, "AAPL", 1'502'300);
    const AddOrder m = decode_add_order(b.data());
    EXPECT_EQ(m.h.type, 'A');
    EXPECT_EQ(m.h.locate, 9);
    EXPECT_EQ(m.order_ref, 123456789012ULL);
    EXPECT_EQ(m.side, 'S');
    EXPECT_EQ(m.shares, 500u);
    EXPECT_EQ(trim(m.stock), "AAPL");
    EXPECT_EQ(m.price, 1'502'300u);  // $150.23
    EXPECT_EQ(std::string(m.attribution.data(), 4), "    ");
}

TEST(Itch, DecodesAddOrderWithAttribution) {
    std::array<std::uint8_t, 64> b{};
    encode_add_order_mpid(b.data(), 9, kTs, 5, 'B', 100, "AAPL", 1'000'000, "GSCO");
    const AddOrder m = decode_add_order(b.data());
    EXPECT_EQ(m.h.type, 'F');
    EXPECT_EQ(m.order_ref, 5u);
    EXPECT_EQ(std::string(m.attribution.data(), 4), "GSCO");
}

TEST(Itch, DecodesOrderExecuted) {
    std::array<std::uint8_t, 64> b{};
    encode_order_executed(b.data(), 2, kTs, 77, 300, 9001);
    const OrderExecuted m = decode_order_executed(b.data());
    EXPECT_EQ(m.order_ref, 77u);
    EXPECT_EQ(m.shares, 300u);
    EXPECT_EQ(m.match_number, 9001u);
}

TEST(Itch, DecodesOrderExecutedWithPrice) {
    std::array<std::uint8_t, 64> b{};
    encode_order_executed_with_price(b.data(), 2, kTs, 77, 300, 9001, 'N', 1'234'500);
    const OrderExecutedWithPrice m = decode_order_executed_with_price(b.data());
    EXPECT_EQ(m.order_ref, 77u);
    EXPECT_EQ(m.shares, 300u);
    EXPECT_EQ(m.printable, 'N');
    EXPECT_EQ(m.price, 1'234'500u);
}

TEST(Itch, DecodesOrderCancel) {
    std::array<std::uint8_t, 64> b{};
    encode_order_cancel(b.data(), 2, kTs, 77, 50);
    const OrderCancel m = decode_order_cancel(b.data());
    EXPECT_EQ(m.order_ref, 77u);
    EXPECT_EQ(m.shares, 50u);
}

TEST(Itch, DecodesOrderDelete) {
    std::array<std::uint8_t, 64> b{};
    encode_order_delete(b.data(), 2, kTs, 77);
    EXPECT_EQ(decode_order_delete(b.data()).order_ref, 77u);
}

TEST(Itch, DecodesOrderReplace) {
    std::array<std::uint8_t, 64> b{};
    encode_order_replace(b.data(), 2, kTs, 77, 78, 200, 999'900);
    const OrderReplace m = decode_order_replace(b.data());
    EXPECT_EQ(m.original_ref, 77u);
    EXPECT_EQ(m.new_ref, 78u);
    EXPECT_EQ(m.shares, 200u);
    EXPECT_EQ(m.price, 999'900u);
}

TEST(Itch, DecodesTrade) {
    std::array<std::uint8_t, 64> b{};
    encode_trade(b.data(), 2, kTs, 0, 'B', 100, "TSLA", 2'500'000, 31337);
    const Trade m = decode_trade(b.data());
    EXPECT_EQ(m.side, 'B');
    EXPECT_EQ(m.shares, 100u);
    EXPECT_EQ(trim(m.stock), "TSLA");
    EXPECT_EQ(m.price, 2'500'000u);
    EXPECT_EQ(m.match_number, 31337u);
}

TEST(Itch, FramingVisitsEveryMessage) {
    std::vector<std::uint8_t> buf;
    append(buf, [](std::uint8_t* p) { return encode_system_event(p, kTs, 'O'); });
    append(buf, [](std::uint8_t* p) { return encode_add_order(p, 1, kTs, 1, 'B', 100, "AAPL", 100); });
    append(buf, [](std::uint8_t* p) { return encode_order_delete(p, 1, kTs, 1); });
    std::string types;
    const FrameResult r = for_each_message(buf.data(), buf.size(),
                                           [&](const std::uint8_t* m, std::uint16_t) { types += static_cast<char>(m[0]); });
    EXPECT_EQ(types, "SAD");
    EXPECT_EQ(r.messages, 3u);
    EXPECT_FALSE(r.truncated);
    EXPECT_EQ(r.bytes_used, buf.size());
}

TEST(Itch, FramingStopsAtATruncatedTail) {
    std::vector<std::uint8_t> buf;
    append(buf, [](std::uint8_t* p) { return encode_order_delete(p, 1, kTs, 1); });
    append(buf, [](std::uint8_t* p) { return encode_order_delete(p, 1, kTs, 2); });
    buf.resize(buf.size() - 5);  // cut the second message short
    int seen = 0;
    const FrameResult r = for_each_message(buf.data(), buf.size(), [&](const std::uint8_t*, std::uint16_t) { ++seen; });
    EXPECT_EQ(seen, 1);
    EXPECT_TRUE(r.truncated);
    EXPECT_EQ(r.bytes_used, 21u);  // only the complete first record
}

TEST(Itch, FramingSkipsUnknownTypesAndBadLengths) {
    std::vector<std::uint8_t> buf{0x00, 0x03, 'z', 0x00, 0x00};  // unknown type 'z'
    buf.insert(buf.end(), {0x00, 0x05, 'D', 0, 0, 0, 0});          // 'D' must be 19 bytes, not 5
    append(buf, [](std::uint8_t* p) { return encode_order_delete(p, 1, kTs, 9); });
    int seen = 0;
    const FrameResult r = for_each_message(buf.data(), buf.size(), [&](const std::uint8_t*, std::uint16_t) { ++seen; });
    EXPECT_EQ(seen, 1);
    EXPECT_EQ(r.unknown, 1u);
    EXPECT_EQ(r.bad_length, 1u);
}

TEST(Itch, DispatchCallsTheMatchingHandler) {
    struct Recorder : NullHandler {
        std::string calls;
        void on_add(const AddOrder& m) { calls += m.h.type; }
        void on_executed(const OrderExecuted&) { calls += 'E'; }
        void on_executed_with_price(const OrderExecutedWithPrice&) { calls += 'C'; }
        void on_cancel(const OrderCancel&) { calls += 'X'; }
        void on_delete(const OrderDelete&) { calls += 'D'; }
        void on_replace(const OrderReplace&) { calls += 'U'; }
        void on_trade(const Trade&) { calls += 'P'; }
        void on_other(const std::uint8_t* m) { calls += static_cast<char>(m[0]); }
    } rec;
    std::array<std::uint8_t, 64> b{};
    encode_add_order(b.data(), 1, kTs, 1, 'B', 1, "A", 1);
    dispatch(b.data(), rec);
    encode_add_order_mpid(b.data(), 1, kTs, 1, 'B', 1, "A", 1, "X");
    dispatch(b.data(), rec);
    encode_order_executed(b.data(), 1, kTs, 1, 1, 1);
    dispatch(b.data(), rec);
    encode_order_executed_with_price(b.data(), 1, kTs, 1, 1, 1, 'Y', 1);
    dispatch(b.data(), rec);
    encode_order_cancel(b.data(), 1, kTs, 1, 1);
    dispatch(b.data(), rec);
    encode_order_delete(b.data(), 1, kTs, 1);
    dispatch(b.data(), rec);
    encode_order_replace(b.data(), 1, kTs, 1, 2, 1, 1);
    dispatch(b.data(), rec);
    encode_trade(b.data(), 1, kTs, 0, 'B', 1, "A", 1, 1);
    dispatch(b.data(), rec);
    encode_cross_trade(b.data(), 1, kTs, 1, "A", 1, 1, 'O');
    dispatch(b.data(), rec);
    EXPECT_EQ(rec.calls, "AFECXDUPQ");
}

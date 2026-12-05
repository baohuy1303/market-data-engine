#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "mde/cpu.hpp"
#include "mde/itch_encode.hpp"
#include "mde/moldudp64.hpp"
#include "mde/order_book.hpp"
#include "mde/pipeline.hpp"

namespace {

using Books = mde::OrderBookSet;
using Stage = mde::pipe::BookStage<Books>;

// A valid little trading session: a few stocks, then adds, executions, cancels, replaces
// and deletes that all point at live orders.
std::vector<std::vector<std::uint8_t>> make_messages(int orders) {
    std::vector<std::vector<std::uint8_t>> out;
    auto emit = [&](auto&& encode) {
        std::vector<std::uint8_t> m(64);
        m.resize(encode(m.data()));
        out.push_back(std::move(m));
    };
    const char* stocks[] = {"AAPL", "MSFT", "NVDA", "TSLA", "AMZN"};
    for (std::uint16_t loc = 1; loc <= 5; ++loc) {
        emit([&](std::uint8_t* p) { return mde::itch::encode_stock_directory(p, loc, 1, stocks[loc - 1], 'Q', 100); });
    }
    for (int i = 1; i <= orders; ++i) {
        const auto ref = static_cast<std::uint64_t>(i);
        const auto loc = static_cast<std::uint16_t>(1 + i % 5);
        const char side = i % 2 ? 'B' : 'S';
        const auto price = static_cast<std::uint32_t>(side == 'B' ? 1'000'000 - (i % 40) * 100 : 1'000'100 + (i % 40) * 100);
        emit([&](std::uint8_t* p) {
            return mde::itch::encode_add_order(p, loc, 2, ref, side, 100 + i % 50, stocks[loc - 1], price);
        });
    }
    for (int i = 1; i <= orders; ++i) {
        const auto ref = static_cast<std::uint64_t>(i);
        const auto loc = static_cast<std::uint16_t>(1 + i % 5);
        switch (i % 4) {
            case 0: emit([&](std::uint8_t* p) { return mde::itch::encode_order_executed(p, loc, 3, ref, 50, ref); }); break;
            case 1: emit([&](std::uint8_t* p) { return mde::itch::encode_order_delete(p, loc, 3, ref); }); break;
            case 2:
                emit([&](std::uint8_t* p) {
                    return mde::itch::encode_order_replace(p, loc, 3, ref, ref + 1'000'000, 77, 990'000);
                });
                break;
            default: emit([&](std::uint8_t* p) { return mde::itch::encode_order_cancel(p, loc, 3, ref, 10); }); break;
        }
    }
    return out;
}

std::vector<mde::pipe::Packet> make_packets(const std::vector<std::vector<std::uint8_t>>& msgs) {
    std::vector<mde::pipe::Packet> packets;
    mde::mold::PacketBuilder pb("TEST", 1372);
    std::uint64_t seq = 1;
    auto flush = [&] {
        const auto bytes = pb.finish();
        mde::pipe::Packet p;
        p.len = static_cast<std::uint32_t>(bytes.size());
        std::memcpy(p.bytes, bytes.data(), bytes.size());
        packets.push_back(p);
    };
    pb.start(seq);
    for (const auto& m : msgs) {
        if (!pb.add(m.data(), static_cast<std::uint16_t>(m.size()))) {
            flush();
            pb.start(seq);
            EXPECT_TRUE(pb.add(m.data(), static_cast<std::uint16_t>(m.size())));
        }
        ++seq;
    }
    if (!pb.empty()) flush();
    return packets;
}

struct Outcome {
    std::uint64_t fingerprint = 0;
    std::uint64_t applied = 0;
    std::uint64_t timed = 0;
    std::uint64_t errors = 0;
};

Outcome apply_directly(const std::vector<mde::pipe::Packet>& packets) {
    auto books = std::make_unique<Books>(1 << 16);
    Stage stage(*books, 10);
    for (const auto& p : packets) {
        const std::int64_t arrival = mde::monotonic_ns();  // read first: argument order is unspecified
        stage.apply(p.bytes, p.len, p.skip);
        stage.record(arrival, mde::monotonic_ns());
    }
    return {books->fingerprint(), stage.applied(), stage.latency().count(), books->errors().total() + stage.malformed()};
}

template <class Channel>
Outcome through_pipeline(const std::vector<mde::pipe::Packet>& packets) {
    auto channel = std::make_unique<Channel>();
    auto books = std::make_unique<Books>(1 << 16);
    Stage stage(*books, 10);
    std::thread book([&] { mde::pipe::run_book_thread(*channel, stage, mde::monotonic_ns); });
    auto p = std::make_unique<mde::pipe::Packet>();
    for (const auto& src : packets) {
        *p = src;
        p->arrival_ns = mde::monotonic_ns();
        channel->send(*p);
    }
    p->len = 0;  // stop
    channel->send(*p);
    book.join();
    return {books->fingerprint(), stage.applied(), stage.latency().count(), books->errors().total() + stage.malformed()};
}

}  // namespace

TEST(Pipeline, EveryHandoffBuildsTheSameBooks) {
    const auto msgs = make_messages(20'000);
    const auto packets = make_packets(msgs);
    ASSERT_GT(packets.size(), 100u);

    const Outcome direct = apply_directly(packets);
    EXPECT_EQ(direct.applied, msgs.size());
    EXPECT_EQ(direct.errors, 0u);
    EXPECT_EQ(direct.timed, packets.size() - 10);  // first 10 are warmup

    const Outcome mutex = through_pipeline<mde::pipe::MutexChannel>(packets);
    const Outcome spsc = through_pipeline<mde::pipe::SpscChannel>(packets);
    for (const Outcome& o : {mutex, spsc}) {
        EXPECT_EQ(o.fingerprint, direct.fingerprint);
        EXPECT_EQ(o.applied, direct.applied);
        EXPECT_EQ(o.timed, direct.timed);
        EXPECT_EQ(o.errors, 0u);
    }
}

TEST(Pipeline, SkipLeavesOutMessagesAlreadySeen) {
    const auto msgs = make_messages(200);
    const auto packets = make_packets(msgs);
    auto books = std::make_unique<Books>(1 << 12);
    Stage stage(*books, 0);
    const auto count = mde::mold::decode_header(packets[0].bytes).count;
    stage.apply(packets[0].bytes, packets[0].len, 3);
    EXPECT_EQ(stage.applied(), count - 3u);
}

TEST(Pipeline, TruncatedPacketIsCountedAsMalformed) {
    const auto packets = make_packets(make_messages(200));
    auto books = std::make_unique<Books>(1 << 12);
    Stage stage(*books, 0);
    stage.apply(packets[0].bytes, packets[0].len - 5, 0);  // last message cut short
    EXPECT_EQ(stage.malformed(), 1u);
}

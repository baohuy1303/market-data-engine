#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "mde/byteorder.hpp"
#include "mde/moldudp64.hpp"

using namespace mde::mold;

TEST(MoldUdp64, HeaderRoundTrips) {
    std::array<std::uint8_t, kHeaderLen> b{};
    encode_header(b.data(), Header{make_session("SESSION1"), 123456789ULL, 17});
    const Header h = decode_header(b.data());
    EXPECT_EQ(std::string(h.session.data(), 10), "SESSION1  ");
    EXPECT_EQ(h.seq, 123456789ULL);
    EXPECT_EQ(h.count, 17);
}

TEST(MoldUdp64, BuilderStopsAtMaxPayload) {
    const std::array<std::uint8_t, 19> msg{'D'};
    PacketBuilder pb("S", 20 + 3 * 21);  // room for exactly three 19-byte messages plus lengths
    pb.start(1);
    EXPECT_TRUE(pb.add(msg.data(), 19));
    EXPECT_TRUE(pb.add(msg.data(), 19));
    EXPECT_TRUE(pb.add(msg.data(), 19));
    EXPECT_FALSE(pb.add(msg.data(), 19));
    EXPECT_EQ(pb.count(), 3);
    EXPECT_EQ(pb.finish().size(), 20u + 3 * 21);
}

TEST(MoldUdp64, BuiltPacketDecodesBack) {
    PacketBuilder pb("S", 1372);
    pb.start(500);
    const std::array<std::uint8_t, 3> a{'x', 'y', 'z'};
    const std::array<std::uint8_t, 2> b{'p', 'q'};
    ASSERT_TRUE(pb.add(a.data(), 3));
    ASSERT_TRUE(pb.add(b.data(), 2));
    const auto pkt = pb.finish();
    const Header h = decode_header(pkt.data());
    EXPECT_EQ(h.seq, 500u);
    EXPECT_EQ(h.count, 2);
    EXPECT_EQ(mde::read_be16(pkt.data() + 20), 3);
    EXPECT_EQ(pkt[22], 'x');
    EXPECT_EQ(mde::read_be16(pkt.data() + 25), 2);
    EXPECT_EQ(pkt[27], 'p');
}

TEST(MoldUdp64, InOrderPacketsHaveNoGaps) {
    GapTracker t;
    EXPECT_EQ(t.on_packet(1, 10), 0);
    EXPECT_EQ(t.on_packet(11, 5), 0);
    EXPECT_EQ(t.expected(), 16u);
    EXPECT_EQ(t.stats().gaps, 0u);
}

TEST(MoldUdp64, LostPacketShowsAsGapWithMissedCount) {
    GapTracker t;
    EXPECT_EQ(t.on_packet(1, 10), 0);
    EXPECT_EQ(t.on_packet(21, 10), 0);  // 11..20 never arrived
    EXPECT_EQ(t.stats().gaps, 1u);
    EXPECT_EQ(t.stats().missed, 10u);
    EXPECT_EQ(t.expected(), 31u);
}

TEST(MoldUdp64, DuplicatePacketIsSkipped) {
    GapTracker t;
    EXPECT_EQ(t.on_packet(1, 10), 0);
    EXPECT_EQ(t.on_packet(1, 10), 10);  // skip all ten
    EXPECT_EQ(t.stats().duplicates, 1u);
    EXPECT_EQ(t.expected(), 11u);
}

TEST(MoldUdp64, OverlappingPacketSkipsWhatWeHave) {
    GapTracker t;
    EXPECT_EQ(t.on_packet(1, 10), 0);
    EXPECT_EQ(t.on_packet(6, 10), 5);  // 6..10 seen already, 11..15 are new
    EXPECT_EQ(t.expected(), 16u);
    EXPECT_EQ(t.stats().gaps, 0u);
}

TEST(MoldUdp64, EndOfSessionRevealsALostLastPacket) {
    GapTracker t;
    EXPECT_EQ(t.on_packet(1, 10), 0);
    t.on_next_seq(16);  // sender says the next message would be 16, so 11..15 were lost
    EXPECT_EQ(t.stats().gaps, 1u);
    EXPECT_EQ(t.stats().missed, 5u);
}

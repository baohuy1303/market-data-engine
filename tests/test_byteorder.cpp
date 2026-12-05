#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "mde/byteorder.hpp"

using namespace mde;

TEST(ByteOrder, ReadsBigEndian16) {
    const std::array<std::uint8_t, 2> b{0x12, 0x34};
    EXPECT_EQ(read_be16(b.data()), 0x1234);
}

TEST(ByteOrder, ReadsBigEndian32) {
    const std::array<std::uint8_t, 4> b{0xDE, 0xAD, 0xBE, 0xEF};
    EXPECT_EQ(read_be32(b.data()), 0xDEADBEEFu);
}

TEST(ByteOrder, ReadsSixByteTimestamp) {
    // 9:30:00.000000001 am in nanoseconds since midnight
    const std::uint64_t ts = 34'200'000'000'001ULL;
    std::array<std::uint8_t, 6> b{};
    write_be48(b.data(), ts);
    EXPECT_EQ(b[0], 0x1F);  // high byte comes first
    EXPECT_EQ(read_be48(b.data()), ts);
}

TEST(ByteOrder, ReadsBigEndian64) {
    const std::array<std::uint8_t, 8> b{0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    EXPECT_EQ(read_be64(b.data()), 0x0123456789ABCDEFULL);
}

TEST(ByteOrder, WriteThenReadRoundTrips) {
    std::array<std::uint8_t, 8> b{};
    for (const std::uint64_t v : {0ULL, 1ULL, 0xFFULL, 0x1234ULL, 0xFFFFULL}) {
        write_be16(b.data(), static_cast<std::uint16_t>(v));
        EXPECT_EQ(read_be16(b.data()), v);
    }
    for (const std::uint64_t v : {0ULL, 1ULL, 0x80000000ULL, 0xFFFFFFFFULL}) {
        write_be32(b.data(), static_cast<std::uint32_t>(v));
        EXPECT_EQ(read_be32(b.data()), v);
    }
    for (const std::uint64_t v : {0ULL, 1ULL, 0xFFFFFFFFFFFFULL}) {
        write_be48(b.data(), v);
        EXPECT_EQ(read_be48(b.data()), v);
    }
    for (const std::uint64_t v : {0ULL, 1ULL, 0x8000000000000000ULL, ~0ULL}) {
        write_be64(b.data(), v);
        EXPECT_EQ(read_be64(b.data()), v);
    }
}

TEST(ByteOrder, ReadsAtOddAddresses) {
    // ITCH fields sit at odd offsets; byte-wise reads don't care about alignment.
    const std::array<std::uint8_t, 9> b{0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x2C};
    EXPECT_EQ(read_be64(b.data() + 1), 300u);
}

#include <gtest/gtest.h>

#include <cstdint>

#include "mde/latency_histogram.hpp"

using mde::LatencyHistogram;

TEST(LatencyHistogram, EmptyReportsZero) {
    LatencyHistogram h;
    EXPECT_EQ(h.count(), 0u);
    EXPECT_EQ(h.percentile(99), 0u);
    EXPECT_EQ(h.max(), 0u);
    EXPECT_EQ(h.min(), 0u);
}

TEST(LatencyHistogram, SmallValuesAreExact) {
    LatencyHistogram h;
    for (std::uint64_t v = 0; v < 256; ++v) h.record(v);
    EXPECT_EQ(h.percentile(50), 127u);  // 128th of 256 values
    EXPECT_EQ(h.percentile(100), 255u);
    EXPECT_EQ(h.min(), 0u);
    EXPECT_EQ(h.max(), 255u);
}

TEST(LatencyHistogram, BucketsNeverUnderstateAndStayWithinOnePercent) {
    for (std::uint64_t v = 0; v < (std::uint64_t{1} << 22); v += 7) {
        const std::size_t i = LatencyHistogram::index(v);
        const std::uint64_t top = LatencyHistogram::upper(i);
        ASSERT_GE(top, v) << v;
        ASSERT_LE(top - v, v / 128 + 1) << v;
        ASSERT_LE(LatencyHistogram::index(v), LatencyHistogram::index(v + 7)) << v;  // ordered
    }
}

TEST(LatencyHistogram, HugeValuesLandInTheLastBucket) {
    LatencyHistogram h;
    h.record(~std::uint64_t{0});
    EXPECT_EQ(LatencyHistogram::index(~std::uint64_t{0}), LatencyHistogram::kBuckets - 1);
    EXPECT_EQ(h.percentile(50), ~std::uint64_t{0});  // capped at the true max
}

TEST(LatencyHistogram, PercentilesOfAUniformRange) {
    LatencyHistogram h;
    for (std::uint64_t v = 1; v <= 100'000; ++v) h.record(v);
    for (const auto& [pct, truth] : {std::pair{50.0, 50'000.0}, {99.0, 99'000.0}, {99.9, 99'900.0}}) {
        const auto got = static_cast<double>(h.percentile(pct));
        EXPECT_GE(got, truth) << pct;
        EXPECT_LE(got, truth * 1.01) << pct;
    }
    EXPECT_EQ(h.max(), 100'000u);
    EXPECT_DOUBLE_EQ(h.mean(), 50'000.5);
}

TEST(LatencyHistogram, MergeAddsBothSides) {
    LatencyHistogram a, b;
    for (int i = 0; i < 90; ++i) a.record(100);
    for (int i = 0; i < 10; ++i) b.record(10'000);
    a.merge(b);
    EXPECT_EQ(a.count(), 100u);
    EXPECT_EQ(a.percentile(90), 100u);
    EXPECT_GE(a.percentile(95), 10'000u);
    EXPECT_EQ(a.max(), 10'000u);
}

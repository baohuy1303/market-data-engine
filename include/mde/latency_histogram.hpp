#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace mde {

// Latency samples in nanoseconds, bucketed so recording is a few instructions and memory is
// fixed (about 36 KB) no matter how many samples: 300M samples can't be kept one by one.
//
// Values below 256 ns get one bucket each. Above that, every power of two is split into 128
// buckets, so a reported value is never more than 1/128 (0.8%) above the true one.
// Percentiles report the top of the bucket they land in, so they never understate latency.
class LatencyHistogram {
public:
    static constexpr int kSubBits = 7;
    static constexpr std::uint64_t kSub = std::uint64_t{1} << kSubBits;  // 128 buckets per power of two
    static constexpr std::uint64_t kLinear = 2 * kSub;                    // 0..255 are exact
    static constexpr int kMaxExp = 40;                                    // up to 2^41 ns, about 36 minutes
    static constexpr std::size_t kBuckets = kLinear + (kMaxExp - kSubBits) * kSub;

    void record(std::uint64_t ns) noexcept {
        ++counts_[index(ns)];
        ++count_;
        sum_ += ns;
        min_ = std::min(min_, ns);
        max_ = std::max(max_, ns);
    }

    void merge(const LatencyHistogram& o) noexcept {
        for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += o.counts_[i];
        count_ += o.count_;
        sum_ += o.sum_;
        min_ = std::min(min_, o.min_);
        max_ = std::max(max_, o.max_);
    }

    // The value at or below which `pct` percent of samples fall (pct in 0..100).
    std::uint64_t percentile(double pct) const noexcept {
        if (count_ == 0) return 0;
        const double want = std::clamp(pct, 0.0, 100.0) / 100.0 * static_cast<double>(count_);
        auto target = static_cast<std::uint64_t>(want);
        if (static_cast<double>(target) < want) ++target;  // round up
        target = std::max<std::uint64_t>(target, 1);
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            seen += counts_[i];
            if (seen >= target) return i == kBuckets - 1 ? max_ : std::min(upper(i), max_);
        }
        return max_;
    }

    std::uint64_t count() const noexcept { return count_; }
    std::uint64_t min() const noexcept { return count_ ? min_ : 0; }
    std::uint64_t max() const noexcept { return max_; }
    double mean() const noexcept { return count_ ? static_cast<double>(sum_) / static_cast<double>(count_) : 0.0; }

    static std::size_t index(std::uint64_t v) noexcept {
        if (v < kLinear) return static_cast<std::size_t>(v);
        const int e = static_cast<int>(std::bit_width(v)) - 1;  // highest set bit, >= 8
        if (e > kMaxExp) return kBuckets - 1;
        const int shift = e - kSubBits;
        const std::uint64_t sub = v >> shift;  // 128..255
        return static_cast<std::size_t>(kLinear + static_cast<std::uint64_t>(e - kSubBits - 1) * kSub + (sub - kSub));
    }

    // Largest value that lands in bucket i.
    static std::uint64_t upper(std::size_t i) noexcept {
        if (i < kLinear) return i;
        const std::uint64_t k = (i - kLinear) / kSub;
        const std::uint64_t sub = (i - kLinear) % kSub + kSub;
        const auto shift = static_cast<int>(k) + 1;  // e - kSubBits, where e = k + 8
        return ((sub + 1) << shift) - 1;
    }

private:
    std::array<std::uint64_t, kBuckets> counts_{};
    std::uint64_t count_ = 0;
    std::uint64_t sum_ = 0;
    std::uint64_t min_ = ~std::uint64_t{0};
    std::uint64_t max_ = 0;
};

}  // namespace mde

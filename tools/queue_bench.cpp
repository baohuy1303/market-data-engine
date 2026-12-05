// What does it cost to hand an item from one thread to another? The raw queue, no books.
//
//   throughput  the producer pushes N integers as fast as it can, the consumer pops them
//   round trip  ping-pong: thread A sends a number, thread B sends it straight back,
//               timed per trip (two handoffs)
//
// Queues:
//   mutex             mutex + condition variables (the baseline)
//   SPSC, unpadded    lock-free ring with the producer's and consumer's indices on one cache line
//   SPSC, padded      the same ring with them on separate cache lines (what the pipeline uses)
// Both threads are pinned to two different cores (--cpus), so only the queue differs.
//
// Usage: queue_bench [--items 20000000] [--trips 200000] [--cpus 2,4]

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "mde/cpu.hpp"
#include "mde/format.hpp"
#include "mde/latency_histogram.hpp"
#include "mde/mutex_queue.hpp"
#include "mde/spsc_queue.hpp"

namespace {

constexpr std::size_t kCapacity = 1024;
constexpr std::uint64_t kWarmupTrips = 10'000;

using Mutex = mde::MutexQueue<std::uint64_t, kCapacity>;
using SpscUnpadded = mde::SpscQueue<std::uint64_t, kCapacity, false>;
using SpscPadded = mde::SpscQueue<std::uint64_t, kCapacity, true>;

// One interface over both kinds of queue: block (or spin) until it works.
void push(Mutex& q, std::uint64_t v) { q.push(v); }
void pop(Mutex& q, std::uint64_t& v) { q.pop(v); }

template <bool P>
void push(mde::SpscQueue<std::uint64_t, kCapacity, P>& q, std::uint64_t v) {
    while (!q.try_push(v)) mde::cpu_relax();
}
template <bool P>
void pop(mde::SpscQueue<std::uint64_t, kCapacity, P>& q, std::uint64_t& v) {
    while (!q.try_pop(v)) mde::cpu_relax();
}

struct Throughput {
    double items_per_sec = 0;
    bool correct = false;
};

template <class Q>
Throughput throughput(std::uint64_t items, mde::CpuPair cpus) {
    auto q = std::make_unique<Q>();
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::uint64_t sum = 0;
    std::thread consumer([&] {
        mde::pin_this_thread(cpus.second);
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) mde::cpu_relax();
        std::uint64_t v = 0;
        for (std::uint64_t i = 0; i < items; ++i) {
            pop(*q, v);
            sum += v;
        }
    });
    std::thread producer([&] {
        mde::pin_this_thread(cpus.first);
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) mde::cpu_relax();
        for (std::uint64_t i = 1; i <= items; ++i) push(*q, i);
    });
    while (ready.load() < 2) mde::cpu_relax();
    const auto t0 = mde::monotonic_ns();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const double secs = static_cast<double>(mde::monotonic_ns() - t0) / 1e9;
    return {static_cast<double>(items) / secs, sum == items * (items + 1) / 2};
}

template <class Q>
mde::LatencyHistogram round_trip(std::uint64_t trips, mde::CpuPair cpus) {
    auto ping = std::make_unique<Q>();
    auto pong = std::make_unique<Q>();
    mde::LatencyHistogram hist;
    const std::uint64_t total = trips + kWarmupTrips;
    std::thread echo([&] {
        mde::pin_this_thread(cpus.second);
        std::uint64_t v = 0;
        for (std::uint64_t i = 0; i < total; ++i) {
            pop(*ping, v);
            push(*pong, v);
        }
    });
    std::thread starter([&] {
        mde::pin_this_thread(cpus.first);
        std::uint64_t v = 0;
        for (std::uint64_t i = 0; i < total; ++i) {
            const auto t0 = mde::monotonic_ns();
            push(*ping, i);
            pop(*pong, v);
            const auto t1 = mde::monotonic_ns();
            if (i >= kWarmupTrips) hist.record(static_cast<std::uint64_t>(t1 - t0));
        }
    });
    starter.join();
    echo.join();
    return hist;
}

struct Row {
    const char* name;
    Throughput t;
    mde::LatencyHistogram trip;
};

template <class Q>
Row measure(const char* name, std::uint64_t items, std::uint64_t trips, mde::CpuPair cpus) {
    std::fprintf(stderr, "running %s\n", name);
    const Throughput t = throughput<Q>(items, cpus);
    return {name, t, round_trip<Q>(trips, cpus)};
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t items = 20'000'000;
    std::uint64_t trips = 200'000;
    mde::CpuPair cpus = mde::default_cpu_pair();
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        if (k == "--items") items = std::strtoull(argv[i + 1], nullptr, 10);
        else if (k == "--trips") trips = std::strtoull(argv[i + 1], nullptr, 10);
        else if (k == "--cpus") cpus = mde::parse_cpu_pair(argv[i + 1]);
    }
    std::printf("threads pinned to CPUs %d and %d; %s items for throughput, %s round trips (after %s warmup)\n\n",
                cpus.first, cpus.second, mde::with_commas(items).c_str(), mde::with_commas(trips).c_str(),
                mde::with_commas(kWarmupTrips).c_str());
    const Row rows[] = {
        measure<Mutex>("mutex", items, trips, cpus),
        measure<SpscUnpadded>("SPSC, unpadded", items, trips, cpus),
        measure<SpscPadded>("SPSC, padded", items, trips, cpus),
    };
    std::printf("%-16s  %12s  %12s  %12s  %12s\n", "queue", "M items/sec", "trip p50 ns", "trip p99 ns", "trip p999 ns");
    bool ok = true;
    for (const Row& r : rows) {
        std::printf("%-16s  %12.1f  %12s  %12s  %12s%s\n", r.name, r.t.items_per_sec / 1e6,
                    mde::with_commas(r.trip.percentile(50)).c_str(), mde::with_commas(r.trip.percentile(99)).c_str(),
                    mde::with_commas(r.trip.percentile(99.9)).c_str(), r.t.correct ? "" : "  WRONG SUM");
        ok = ok && r.t.correct;
    }
    std::printf("\nthroughput: one thread pushes as fast as it can, the other pops. trip: A sends, B sends it back.\n");
    for (const Row& r : rows) {
        std::printf("RESULT queue name=\"%s\" mitems_per_sec=%.1f trip_p50_ns=%llu trip_p99_ns=%llu trip_p999_ns=%llu\n",
                    r.name, r.t.items_per_sec / 1e6, static_cast<unsigned long long>(r.trip.percentile(50)),
                    static_cast<unsigned long long>(r.trip.percentile(99)),
                    static_cast<unsigned long long>(r.trip.percentile(99.9)));
    }
    return ok ? 0 : 1;
}

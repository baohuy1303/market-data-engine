// Replays a file through the two-thread pipeline, in one process, at a fixed packet rate and
// measures tick-to-book latency for each way of handing packets from one thread to the other.
//
//   feed thread  packs the file into MoldUDP64 packets (like mold_pub) and releases one
//                every 1/pps seconds. A packet's arrival time is its scheduled release time,
//                so if the feed falls behind (queue full, thread descheduled), the delay
//                still counts against the latency instead of quietly disappearing.
//   book thread  applies each packet to the books and records now - arrival.
//
// Modes, each a full replay that must build identical books:
//   single-pinned  one thread does both jobs, no queue (the reference: no handoff at all)
//   mutex          mutex + condition variable queue, threads left to the scheduler
//   mutex-pinned   same, feed and book threads pinned to two cores
//   spsc           lock-free SPSC ring, book thread busy-spins
//   spsc-pinned    same, pinned
//
// Usage: pipe_bench <file> [--pps 50000] [--payload 1372] [--packets N] [--warmup 10000]
//                          [--cpus 2,4] [--modes single-pinned,mutex,mutex-pinned,spsc,spsc-pinned]

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mde/cpu.hpp"
#include "mde/format.hpp"
#include "mde/itch.hpp"
#include "mde/latency_histogram.hpp"
#include "mde/mapped_file.hpp"
#include "mde/moldudp64.hpp"
#include "mde/order_book.hpp"
#include "mde/pipeline.hpp"

namespace {

using Books = mde::OrderBookSet;
using Stage = mde::pipe::BookStage<Books>;

struct Options {
    double pps = 50'000;
    std::size_t payload = 1372;
    std::uint64_t max_packets = 0;  // 0 = the whole file
    std::uint64_t warmup = 10'000;
    mde::CpuPair cpus = mde::default_cpu_pair();
};

struct Result {
    std::string mode;
    std::string handoff;
    std::string pins;
    mde::LatencyHistogram latency;
    std::uint64_t packets = 0;
    std::uint64_t applied = 0;
    std::uint64_t fingerprint = 0;
    std::uint64_t errors = 0;
    std::int64_t max_behind_ns = 0;  // furthest the feed fell behind its schedule
    double seconds = 0;
    bool pinned_ok = true;
};

// Packs the file into packets and calls emit(bytes, len, scheduled_ns) for each one at its
// scheduled time. Busy-waits between packets: sleeping can't hit a 20 us schedule reliably.
template <class Emit>
std::int64_t feed(const mde::MappedFile& file, const Options& o, Emit&& emit) {
    mde::mold::PacketBuilder pb("MDE0000001", o.payload);
    const auto interval = static_cast<std::int64_t>(1e9 / o.pps);
    std::int64_t next = mde::monotonic_ns() + 1'000'000;  // first packet 1 ms from now
    std::int64_t max_behind = 0;
    std::uint64_t packets = 0;
    std::uint64_t next_seq = 1;
    bool done = false;

    auto release = [&] {
        const auto pkt = pb.finish();
        std::int64_t now = mde::monotonic_ns();
        while (now < next) {
            mde::cpu_relax();
            now = mde::monotonic_ns();
        }
        max_behind = std::max(max_behind, now - next);
        emit(pkt.data(), pkt.size(), next);
        next += interval;
        done = o.max_packets != 0 && ++packets >= o.max_packets;
    };

    pb.start(next_seq);
    mde::itch::for_each_message(file.data(), file.size(), [&](const std::uint8_t* msg, std::uint16_t len) {
        if (done) return;
        if (!pb.add(msg, len)) {
            release();
            pb.start(next_seq);
            static_cast<void>(pb.add(msg, len));  // an empty packet always has room for one message
        }
        ++next_seq;
    });
    if (!done && !pb.empty()) release();
    return max_behind;
}

void finish(Result& r, Stage& stage, Books& books, double seconds) {
    r.latency = stage.latency();
    r.packets = stage.packets();
    r.applied = stage.applied();
    r.fingerprint = books.fingerprint();
    r.errors = books.errors().total() + stage.malformed();
    r.seconds = seconds;
}

Result run_single(const mde::MappedFile& file, const Options& o) {
    Result r;
    r.mode = "single-pinned";
    r.handoff = "none: one thread does both";
    r.pins = std::to_string(o.cpus.second);
    auto books = std::make_unique<Books>(std::size_t{4} << 20);
    auto stage = std::make_unique<Stage>(*books, o.warmup);
    const auto t0 = mde::monotonic_ns();
    std::thread t([&] {
        r.pinned_ok = mde::pin_this_thread(o.cpus.second);
        r.max_behind_ns = feed(file, o, [&](const std::uint8_t* d, std::size_t n, std::int64_t arrival) {
            stage->apply(d, n, 0);
            stage->record(arrival, mde::monotonic_ns());
        });
    });
    t.join();
    finish(r, *stage, *books, static_cast<double>(mde::monotonic_ns() - t0) / 1e9);
    return r;
}

template <class Channel>
Result run_pipeline(const mde::MappedFile& file, const Options& o, bool pinned, const std::string& mode) {
    Result r;
    r.mode = mode;
    r.handoff = Channel::kName;
    r.pins = pinned ? std::to_string(o.cpus.first) + "," + std::to_string(o.cpus.second) : "-";
    auto channel = std::make_unique<Channel>();
    auto books = std::make_unique<Books>(std::size_t{4} << 20);
    auto stage = std::make_unique<Stage>(*books, o.warmup);
    bool book_pinned = true, feed_pinned = true;

    const auto t0 = mde::monotonic_ns();
    std::thread book([&] {
        if (pinned) book_pinned = mde::pin_this_thread(o.cpus.second);
        mde::pipe::run_book_thread(*channel, *stage, mde::monotonic_ns);
    });
    std::thread feeder([&] {
        if (pinned) feed_pinned = mde::pin_this_thread(o.cpus.first);
        auto p = std::make_unique<mde::pipe::Packet>();
        r.max_behind_ns = feed(file, o, [&](const std::uint8_t* d, std::size_t n, std::int64_t arrival) {
            p->arrival_ns = arrival;
            p->len = static_cast<std::uint32_t>(n);
            p->skip = 0;
            std::memcpy(p->bytes, d, n);
            channel->send(*p);
        });
        p->len = 0;  // tells the book thread to stop
        channel->send(*p);
    });
    feeder.join();
    book.join();
    r.pinned_ok = book_pinned && feed_pinned;
    finish(r, *stage, *books, static_cast<double>(mde::monotonic_ns() - t0) / 1e9);
    return r;
}

Result run_mode(const std::string& mode, const mde::MappedFile& file, const Options& o) {
    if (mode == "single-pinned") return run_single(file, o);
    if (mode == "mutex") return run_pipeline<mde::pipe::MutexChannel>(file, o, false, mode);
    if (mode == "mutex-pinned") return run_pipeline<mde::pipe::MutexChannel>(file, o, true, mode);
    if (mode == "spsc") return run_pipeline<mde::pipe::SpscChannel>(file, o, false, mode);
    if (mode == "spsc-pinned") return run_pipeline<mde::pipe::SpscChannel>(file, o, true, mode);
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    std::exit(1);
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const auto comma = s.find(',', start);
        const auto end = comma == std::string::npos ? s.size() : comma;
        if (end > start) out.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

double us(std::uint64_t ns) { return static_cast<double>(ns) / 1000.0; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: pipe_bench <file> [--pps N] [--payload B] [--packets N] [--warmup N] [--cpus A,B] "
                     "[--modes single-pinned,mutex,mutex-pinned,spsc,spsc-pinned]\n");
        return 1;
    }
    const std::string path = argv[1];
    Options o;
    std::vector<std::string> modes = {"single-pinned", "mutex", "mutex-pinned", "spsc", "spsc-pinned"};
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const std::string v = argv[i + 1];
        if (k == "--pps") o.pps = std::max(1.0, std::atof(v.c_str()));
        else if (k == "--payload") o.payload = std::clamp<std::size_t>(std::strtoull(v.c_str(), nullptr, 10), 64, mde::pipe::kMaxPacket);
        else if (k == "--packets") o.max_packets = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--warmup") o.warmup = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--cpus") o.cpus = mde::parse_cpu_pair(v);
        else if (k == "--modes") modes = split(v);
    }

    const mde::MappedFile file(path);
    // Touch the whole file once so the first mode doesn't pay for reading it from disk.
    std::uint64_t messages = 0;
    mde::itch::for_each_message(file.data(), file.size(), [&](const std::uint8_t*, std::uint16_t) { ++messages; });

    std::printf("file      %s (%s bytes, %s messages)\n", path.c_str(), mde::with_commas(file.size()).c_str(),
                mde::with_commas(messages).c_str());
    std::printf("feed      %s packets/sec, payload <= %zu bytes, %s, first %s packets not timed\n",
                mde::with_commas(static_cast<std::uint64_t>(o.pps)).c_str(), o.payload,
                o.max_packets ? ("first " + mde::with_commas(o.max_packets) + " packets").c_str() : "whole file",
                mde::with_commas(o.warmup).c_str());
    std::printf("pinned    feed thread on CPU %d, book thread on CPU %d\n\n", o.cpus.first, o.cpus.second);
    std::fflush(stdout);

    std::vector<Result> results;
    for (const std::string& mode : modes) {
        std::fprintf(stderr, "running %-14s ", mode.c_str());
        results.push_back(run_mode(mode, file, o));
        const Result& r = results.back();
        std::fprintf(stderr, "%7.1f s, p99 %.1f us%s\n", r.seconds, us(r.latency.percentile(99)),
                     r.pinned_ok ? "" : "  (pinning FAILED: check --cpus)");
    }

    std::printf("tick-to-book latency per packet, microseconds\n\n");
    std::printf("%-14s  %-32s  %-6s  %8s  %8s  %8s  %9s  %12s  %-16s\n", "mode", "handoff", "cpus", "p50", "p99", "p999",
                "max", "feed behind", "fingerprint");
    bool same = true;
    std::uint64_t errors = 0;
    for (const Result& r : results) {
        same = same && r.fingerprint == results.front().fingerprint && r.packets == results.front().packets;
        errors += r.errors;
        std::printf("%-14s  %-32s  %-6s  %8.1f  %8.1f  %8.1f  %9.1f  %9.1f ms  %016llx%s\n", r.mode.c_str(),
                    r.handoff.c_str(), r.pins.c_str(), us(r.latency.percentile(50)), us(r.latency.percentile(99)),
                    us(r.latency.percentile(99.9)), us(r.latency.max()), static_cast<double>(r.max_behind_ns) / 1e6,
                    static_cast<unsigned long long>(r.fingerprint), r.pinned_ok ? "" : "  (pinning failed)");
    }
    const Result& first = results.front();
    std::printf("\n%s packets per mode (%s timed), %s messages applied; books %s across modes, %s errors\n",
                mde::with_commas(first.packets).c_str(), mde::with_commas(first.latency.count()).c_str(),
                mde::with_commas(first.applied).c_str(), same ? "identical" : "DIFFERENT",
                mde::with_commas(errors).c_str());
    for (const Result& r : results) {
        std::printf("RESULT pipe mode=%s p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu fingerprint=%016llx\n",
                    r.mode.c_str(), static_cast<unsigned long long>(r.latency.percentile(50)),
                    static_cast<unsigned long long>(r.latency.percentile(99)),
                    static_cast<unsigned long long>(r.latency.percentile(99.9)),
                    static_cast<unsigned long long>(r.latency.max()), static_cast<unsigned long long>(r.fingerprint));
    }
    return same && errors == 0 ? 0 : 1;
}

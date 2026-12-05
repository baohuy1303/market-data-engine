// Decodes every message in an ITCH 5.0 file and measures parser throughput.
//
// Usage: itch_stats <file> [--mode mmap|stream] [--runs N]
//   mmap   map the file and walk it with a pointer (zero copy)
//   stream read it 4 MiB at a time into our own buffer with std::ifstream

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "mde/format.hpp"
#include "mde/itch.hpp"
#include "mde/mapped_file.hpp"

namespace {

using Clock = std::chrono::steady_clock;
namespace itch = mde::itch;

// Folds every decoded field into a sum, so the compiler can't skip the decoding work.
struct DecodeAll : itch::NullHandler {
    std::uint64_t sum = 0;
    void on_system_event(const itch::SystemEvent& m) { sum += m.h.timestamp + static_cast<unsigned char>(m.event_code); }
    void on_stock_directory(const itch::StockDirectory& m) { sum += m.h.locate + m.round_lot_size + static_cast<unsigned char>(m.stock[0]); }
    void on_add(const itch::AddOrder& m) {
        sum += m.order_ref ^ m.price ^ m.shares ^ m.h.timestamp ^ static_cast<unsigned char>(m.side) ^
               static_cast<unsigned char>(m.stock[0]);
    }
    void on_executed(const itch::OrderExecuted& m) { sum += m.order_ref ^ m.shares ^ m.match_number; }
    void on_executed_with_price(const itch::OrderExecutedWithPrice& m) { sum += m.order_ref ^ m.shares ^ m.price; }
    void on_cancel(const itch::OrderCancel& m) { sum += m.order_ref ^ m.shares; }
    void on_delete(const itch::OrderDelete& m) { sum += m.order_ref ^ m.h.timestamp; }
    void on_replace(const itch::OrderReplace& m) { sum += m.original_ref ^ m.new_ref ^ m.shares ^ m.price; }
    void on_trade(const itch::Trade& m) { sum += m.shares ^ m.price ^ m.match_number; }
    void on_other(const std::uint8_t* msg) { sum += msg[0]; }
};

struct Run {
    double seconds = 0;
    std::uint64_t checksum = 0;
    std::array<std::uint64_t, 256> counts{};
    itch::FrameResult frame;
};

Run run_mmap(const mde::MappedFile& file) {
    Run r;
    DecodeAll h;
    const auto t0 = Clock::now();
    r.frame = itch::for_each_message(file.data(), file.size(), [&](const std::uint8_t* msg, std::uint16_t) {
        ++r.counts[msg[0]];
        itch::dispatch(msg, h);
    });
    r.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    r.checksum = h.sum;
    return r;
}

Run run_stream(const std::string& path) {
    // A message cut off at the end of a chunk is moved to the front of the buffer
    // and completed by the next read.
    Run r;
    DecodeAll h;
    std::vector<std::uint8_t> buf(4 << 20);
    std::size_t have = 0;
    const auto t0 = Clock::now();
    std::ifstream in(path, std::ios::binary);
    for (;;) {
        in.read(reinterpret_cast<char*>(buf.data() + have), static_cast<std::streamsize>(buf.size() - have));
        const auto got = static_cast<std::size_t>(in.gcount());
        have += got;
        const itch::FrameResult f = itch::for_each_message(buf.data(), have, [&](const std::uint8_t* msg, std::uint16_t) {
            ++r.counts[msg[0]];
            itch::dispatch(msg, h);
        });
        r.frame.messages += f.messages;
        r.frame.unknown += f.unknown;
        r.frame.bad_length += f.bad_length;
        std::memmove(buf.data(), buf.data() + f.bytes_used, have - f.bytes_used);
        have -= f.bytes_used;
        if (got == 0) break;
    }
    r.frame.truncated = have != 0;
    r.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    r.checksum = h.sum;
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: itch_stats <file> [--mode mmap|stream] [--runs N]\n");
        return 1;
    }
    const std::string path = argv[1];
    std::string mode = "mmap";
    int runs = 5;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--mode") == 0) mode = argv[i + 1];
        else if (std::strcmp(argv[i], "--runs") == 0) runs = std::max(1, std::atoi(argv[i + 1]));
    }

    const mde::MappedFile file(path);  // also gives us the size for the stream mode
    std::vector<Run> results;
    for (int i = 0; i < runs; ++i) results.push_back(mode == "stream" ? run_stream(path) : run_mmap(file));
    for (const Run& r : results) {
        if (r.checksum != results.front().checksum) {
            std::fprintf(stderr, "runs disagree: decoding is not deterministic\n");
            return 1;
        }
    }

    std::vector<double> secs;
    for (const Run& r : results) secs.push_back(r.seconds);
    std::sort(secs.begin(), secs.end());
    const double median = secs[secs.size() / 2];
    const Run& first = results.front();
    const std::uint64_t n = first.frame.messages;

    std::printf("file        %s (%s bytes)\n", path.c_str(), mde::with_commas(file.size()).c_str());
    std::printf("mode        %s, %d runs, release build\n", mode.c_str(), runs);
    std::printf("messages    %s decoded, %s unknown, %s bad length, truncated: %s\n",
                mde::with_commas(n).c_str(), mde::with_commas(first.frame.unknown).c_str(),
                mde::with_commas(first.frame.bad_length).c_str(), first.frame.truncated ? "yes" : "no");
    std::printf("time        best %.3f s, median %.3f s\n", secs.front(), median);
    std::printf("throughput  %s msgs/sec, %.2f GB/s (median)\n",
                mde::with_commas(static_cast<std::uint64_t>(static_cast<double>(n) / median)).c_str(),
                static_cast<double>(file.size()) / median / 1e9);
    std::printf("per message %.1f ns\n", median * 1e9 / static_cast<double>(n));
    std::printf("checksum    %016llx\n", static_cast<unsigned long long>(first.checksum));

    std::vector<std::pair<std::uint64_t, int>> by_count;
    for (int t = 0; t < 256; ++t) {
        if (first.counts[static_cast<std::size_t>(t)] != 0) by_count.emplace_back(first.counts[static_cast<std::size_t>(t)], t);
    }
    std::sort(by_count.rbegin(), by_count.rend());
    std::printf("by type\n");
    for (const auto& [count, type] : by_count) {
        std::printf("  %c %15s  %5.2f%%\n", type, mde::with_commas(count).c_str(),
                    100.0 * static_cast<double>(count) / static_cast<double>(n));
    }
    return 0;
}

// Replays an ITCH 5.0 file into an order book for every stock and reports how fast it went.
//
// Usage: itch_replay <file> [--runs N] [--check] [--symbol SYM [--at HH:MM[:SS]] [--depth N]]
//   --runs    replay the whole file N times and report the median (default 3)
//   --check   afterwards, rebuild every price level from the live orders and compare
//   --symbol  print that stock's book: at the end of the file, or at --at
//   --at      stop the replay at this time of day (one run). Every book is empty at the end
//             of a full day, so use --at to see a live one, e.g. --symbol AAPL --at 10:30
//   --depth   how many price levels to print per side (default 5)

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sys/resource.h>

#include "mde/book_handler.hpp"
#include "mde/byteorder.hpp"
#include "mde/format.hpp"
#include "mde/itch.hpp"
#include "mde/mapped_file.hpp"
#include "mde/order_book.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using Books = mde::OrderBookSet;

// Room for a full day's peak (about 1.8M live orders) without the order table growing.
constexpr std::size_t kExpectedOrders = std::size_t{4} << 20;
constexpr std::uint64_t kNanosPerSecond = 1'000'000'000;

struct Options {
    std::string path;
    int runs = 3;
    bool check = false;
    std::string symbol;
    std::optional<std::uint64_t> at;  // nanoseconds since midnight
    std::size_t depth = 5;
};

// "10:30" or "10:30:15" -> nanoseconds since midnight.
std::optional<std::uint64_t> parse_time_of_day(std::string_view text) {
    unsigned parts[3] = {0, 0, 0};
    std::size_t count = 0;
    const char* p = text.data();
    const char* end = text.data() + text.size();
    while (count < 3) {
        const auto [next, ec] = std::from_chars(p, end, parts[count]);
        if (ec != std::errc() || next == p) return std::nullopt;
        ++count;
        p = next;
        if (p == end) break;
        if (*p != ':') return std::nullopt;
        ++p;
    }
    if (p != end || count < 2 || parts[0] > 23 || parts[1] > 59 || parts[2] > 59) return std::nullopt;
    return ((parts[0] * 60ULL + parts[1]) * 60 + parts[2]) * kNanosPerSecond;
}

std::string time_of_day(std::uint64_t nanos) {
    const std::uint64_t secs = nanos / kNanosPerSecond;
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02llu:%02llu:%02llu", static_cast<unsigned long long>(secs / 3600),
                  static_cast<unsigned long long>(secs / 60 % 60), static_cast<unsigned long long>(secs % 60));
    return buf;
}

// Memory the process allocated (books and orders), leaving out the mapped file's pages.
double allocated_mb() {
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr) return 0;
    char line[256];
    double kb = 0;
    while (std::fgets(line, sizeof line, f) != nullptr) {
        if (std::strncmp(line, "RssAnon:", 8) == 0) kb = std::atof(line + 8);
    }
    std::fclose(f);
    return kb / 1024.0;
}

// The best `depth` levels of one side, best first.
template <class Side>
std::vector<mde::Level> top_levels(const Side& side, std::size_t depth) {
    std::vector<mde::Level> levels;
    side.for_each_best_first([&](std::uint32_t price, std::uint64_t shares) {
        if (levels.size() < depth) levels.push_back({price, shares});
    });
    return levels;
}

void print_book(const Books& books, const std::string& symbol, const std::string& when, std::size_t depth) {
    const auto locate = books.locate_of(symbol);
    if (!locate) {
        std::printf("\n%s is not in this file's stock directory\n", symbol.c_str());
        return;
    }
    const auto* book = books.book(*locate);
    std::printf("\n%s at %s: %zu bid %s, %zu ask %s\n", symbol.c_str(), when.c_str(), book->bid_levels(),
                book->bid_levels() == 1 ? "level" : "levels", book->ask_levels(),
                book->ask_levels() == 1 ? "level" : "levels");
    std::printf("%12s %10s  |  %-10s %12s\n", "shares", "bid", "ask", "shares");
    const auto bids = top_levels(book->bids(), depth);
    const auto asks = top_levels(book->asks(), depth);
    for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
        const std::string bid_shares = i < bids.size() ? mde::with_commas(bids[i].shares) : "";
        const std::string bid_price = i < bids.size() ? mde::price_str(bids[i].price) : "";
        const std::string ask_price = i < asks.size() ? mde::price_str(asks[i].price) : "";
        const std::string ask_shares = i < asks.size() ? mde::with_commas(asks[i].shares) : "";
        std::printf("%12s %10s  |  %-10s %12s\n", bid_shares.c_str(), bid_price.c_str(), ask_price.c_str(),
                    ask_shares.c_str());
    }
}

int run(const Options& opt) {
    const mde::MappedFile file(opt.path);

    std::unique_ptr<Books> books;
    std::vector<double> seconds;
    std::uint64_t messages = 0;
    std::uint64_t first_fingerprint = 0;
    for (int i = 0; i < opt.runs; ++i) {
        books.reset();  // free the last run's books before building the next ones
        books = std::make_unique<Books>(kExpectedOrders);
        mde::BasicBookHandler<Books> handler(*books);

        const auto start = Clock::now();
        const auto frame = mde::itch::for_each_message(file.data(), file.size(), [&](const std::uint8_t* msg, std::uint16_t) {
            // Every message's timestamp sits at bytes 5 to 10, right after type, locate and tracking number.
            if (opt.at && mde::read_be48(msg + 5) >= *opt.at) return false;
            mde::itch::dispatch(msg, handler);
            return true;
        });
        seconds.push_back(std::chrono::duration<double>(Clock::now() - start).count());
        messages = frame.messages;

        if (i == 0) first_fingerprint = books->fingerprint();
        if (books->fingerprint() != first_fingerprint) {
            std::fprintf(stderr, "runs built different books\n");
            return 1;
        }
    }

    std::sort(seconds.begin(), seconds.end());
    const double median = seconds[seconds.size() / 2];
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    const auto& errors = books->errors();

    std::printf("file           %s (%s bytes)\n", opt.path.c_str(), mde::with_commas(file.size()).c_str());
    std::printf("engine         %s orders, %s price levels\n", Books::OrderIndex::kName, Books::PriceLevels::kName);
    std::printf("messages       %s%s\n", mde::with_commas(messages).c_str(),
                opt.at ? (" (up to " + time_of_day(*opt.at) + ")").c_str() : "");
    std::printf("replay time    best %.3f s, median %.3f s (%d %s)\n", seconds.front(), median, opt.runs,
                opt.runs == 1 ? "run" : "runs");
    std::printf("throughput     %s msgs/sec, %.1f ns per message (median)\n",
                mde::with_commas(static_cast<std::uint64_t>(static_cast<double>(messages) / median)).c_str(),
                median * 1e9 / static_cast<double>(messages));
    std::printf("stocks         %s, %s with resting orders, %s crossed\n", mde::with_commas(books->symbols()).c_str(),
                mde::with_commas(books->books_with_orders()).c_str(), mde::with_commas(books->crossed_books()).c_str());
    std::printf("live orders    %s now, peak %s\n", mde::with_commas(books->live_orders()).c_str(),
                mde::with_commas(books->peak_live_orders()).c_str());
    std::printf("errors         %s (unknown ref %s, duplicate ref %s, overfill %s, level mismatch %s)\n",
                mde::with_commas(errors.total()).c_str(), mde::with_commas(errors.unknown_ref).c_str(),
                mde::with_commas(errors.duplicate_ref).c_str(), mde::with_commas(errors.overfill).c_str(),
                mde::with_commas(errors.level_mismatch).c_str());
    std::printf("fingerprint    %016llx\n", static_cast<unsigned long long>(first_fingerprint));
    std::printf("memory         %.0f MB for books and orders (peak RSS %.0f MB, which counts the mapped file)\n",
                allocated_mb(), static_cast<double>(usage.ru_maxrss) / 1024.0);

    if (opt.check) {
        const auto start = Clock::now();
        std::string why;
        const bool ok = books->check_invariants(&why);
        const double secs = std::chrono::duration<double>(Clock::now() - start).count();
        std::printf("invariants     %s (%.2f s)%s%s\n", ok ? "hold" : "BROKEN", secs, ok ? "" : ": ", why.c_str());
        if (!ok) return 1;
    }

    if (!opt.symbol.empty()) print_book(*books, opt.symbol, opt.at ? time_of_day(*opt.at) : "the end of the file", opt.depth);
    return errors.total() == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: itch_replay <file> [--runs N] [--check] [--symbol SYM [--at HH:MM[:SS]] [--depth N]]\n");
        return 1;
    }
    Options opt;
    opt.path = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--check") {
            opt.check = true;
        } else if (arg == "--runs" && has_value) {
            opt.runs = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--symbol" && has_value) {
            opt.symbol = argv[++i];
        } else if (arg == "--at" && has_value) {
            opt.at = parse_time_of_day(argv[++i]);
            if (!opt.at) {
                std::fprintf(stderr, "--at takes a time of day like 10:30 or 10:30:15\n");
                return 1;
            }
        } else if (arg == "--depth" && has_value) {
            opt.depth = static_cast<std::size_t>(std::max(1, std::atoi(argv[++i])));
        } else {
            std::fprintf(stderr, "unknown option %s\n", argv[i]);
            return 1;
        }
    }
    if (opt.at) opt.runs = 1;  // a partial day is for looking at a book, not for timing
    return run(opt);
}

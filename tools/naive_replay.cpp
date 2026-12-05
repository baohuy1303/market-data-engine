// The optimization climb: a naive version against each step toward the engine, timed on the
// same file, one after another.
//
//   step 1  naive: two ifstream reads per message, a heap object per message applied through a
//           virtual call, a std::map of orders, books found by their symbol string
//   step 2  mmap the file, decode messages into structs on the stack, std::unordered_map for
//           orders, books in a vector indexed by the stock's number
//   step 3  + an open-addressing hash table for orders instead of std::unordered_map
//   step 4  + a price ladder for price levels instead of std::map: the engine
//
// Every step must build the same books (same fingerprint, 0 errors), or its time doesn't count.
//
// Usage: naive_replay <file> [--runs N]   (N runs per step, median reported; default 1)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mde/book_handler.hpp"
#include "mde/fingerprint.hpp"
#include "mde/format.hpp"
#include "mde/itch.hpp"
#include "mde/mapped_file.hpp"
#include "mde/order_book.hpp"

namespace {

using Clock = std::chrono::steady_clock;
namespace itch = mde::itch;

constexpr std::array<const char*, 4> kStepNames = {
    "naive: ifstream, heap objects, std::map, string keys",
    "mmap, decoding on the stack, std::unordered_map, books by stock",
    "+ open-addressing hash table for orders",
    "+ price ladder for price levels (the engine)",
};

// ---------------------------------------------------------------- step 1: the naive version

// Books found by symbol string, and every order in a std::map.
class NaiveBooks {
public:
    void on_directory(std::uint16_t locate, std::string_view symbol) {
        if (locate >= symbols_.size()) symbols_.resize(static_cast<std::size_t>(locate) + 1);
        symbols_[locate] = std::string(symbol);
        max_locate_ = std::max<std::size_t>(max_locate_, locate);
        books_[std::string(symbol)];  // every listed stock gets a book
    }

    void add(std::uint16_t locate, std::string_view stock, std::uint64_t ref, char side, std::uint32_t shares,
             std::uint32_t price) {
        max_locate_ = std::max<std::size_t>(max_locate_, locate);
        insert(ref, Order{price, shares, side, std::string(stock)});
    }

    void execute(std::uint64_t ref, std::uint32_t shares) {  // also partial cancels
        const auto it = orders_.find(ref);
        if (it == orders_.end()) {
            ++errors_;
            return;
        }
        take(it, shares);
    }

    void remove(std::uint64_t ref) {
        const auto it = orders_.find(ref);
        if (it == orders_.end()) {
            ++errors_;
            return;
        }
        take(it, it->second.shares);
    }

    void replace(std::uint64_t old_ref, std::uint64_t new_ref, std::uint32_t shares, std::uint32_t price) {
        const auto it = orders_.find(old_ref);
        if (it == orders_.end()) {
            ++errors_;
            return;
        }
        const Order old = it->second;
        take(it, old.shares);
        insert(new_ref, Order{price, shares, old.side, old.symbol});
    }

    // The same fingerprint the engine computes: books in stock-number order.
    [[nodiscard]] std::uint64_t fingerprint() const {
        const mde::MapBook empty;
        std::uint64_t h = 0;
        for (std::size_t loc = 0; loc <= max_locate_; ++loc) {
            const mde::MapBook* book = &empty;
            if (loc < symbols_.size()) {
                const auto it = books_.find(symbols_[loc]);
                if (it != books_.end()) book = &it->second;
            }
            h = mde::fold_book(h, loc, *book);
        }
        return mde::finish_fingerprint(h, orders_.size());
    }

    [[nodiscard]] std::uint64_t errors() const { return errors_; }

private:
    struct Order {
        std::uint32_t price;
        std::uint32_t shares;
        char side;
        std::string symbol;  // which book the order sits in
    };
    using OrderMap = std::map<std::uint64_t, Order>;

    void insert(std::uint64_t ref, const Order& o) {
        if (!orders_.try_emplace(ref, o).second) {
            ++errors_;
            return;
        }
        books_[o.symbol].add(o.side, o.price, o.shares);  // a tree walk comparing strings
    }

    void take(OrderMap::iterator it, std::uint32_t shares) {
        Order& o = it->second;
        if (shares > o.shares) {
            ++errors_;
            shares = o.shares;
        }
        if (!books_[o.symbol].reduce(o.side, o.price, shares)) ++errors_;
        o.shares -= shares;
        if (o.shares == 0) orders_.erase(it);
    }

    std::map<std::string, mde::MapBook> books_;
    OrderMap orders_;
    std::vector<std::string> symbols_;  // stock number -> symbol, from the stock directory
    std::size_t max_locate_ = 0;
    std::uint64_t errors_ = 0;
};

// The textbook object-oriented design: a class per message type, created with new, applied
// through a virtual call, then freed.
struct Message {
    virtual ~Message() = default;
    virtual void apply(NaiveBooks& books) const = 0;
};

struct DirectoryMessage final : Message {
    std::uint16_t locate = 0;
    std::string symbol;
    void apply(NaiveBooks& books) const override { books.on_directory(locate, symbol); }
};

struct AddMessage final : Message {
    std::uint16_t locate = 0;
    std::string stock;
    std::uint64_t ref = 0;
    char side = 'B';
    std::uint32_t shares = 0;
    std::uint32_t price = 0;
    void apply(NaiveBooks& books) const override { books.add(locate, stock, ref, side, shares, price); }
};

struct ExecuteMessage final : Message {  // 'E', 'C' and 'X' all shrink an order
    std::uint64_t ref = 0;
    std::uint32_t shares = 0;
    void apply(NaiveBooks& books) const override { books.execute(ref, shares); }
};

struct DeleteMessage final : Message {
    std::uint64_t ref = 0;
    void apply(NaiveBooks& books) const override { books.remove(ref); }
};

struct ReplaceMessage final : Message {
    std::uint64_t old_ref = 0;
    std::uint64_t new_ref = 0;
    std::uint32_t shares = 0;
    std::uint32_t price = 0;
    void apply(NaiveBooks& books) const override { books.replace(old_ref, new_ref, shares, price); }
};

struct OtherMessage final : Message {  // trades, imbalances, system events: no book change
    void apply(NaiveBooks&) const override {}
};

std::unique_ptr<Message> parse(const std::uint8_t* p) {
    switch (static_cast<char>(p[0])) {
        case 'R': {
            auto m = std::make_unique<DirectoryMessage>();
            m->locate = mde::read_be16(p + 1);
            m->symbol = std::string(itch::trim(itch::read_symbol(p + 11)));
            return m;
        }
        case 'A':
        case 'F': {
            auto m = std::make_unique<AddMessage>();
            m->locate = mde::read_be16(p + 1);
            m->ref = mde::read_be64(p + 11);
            m->side = static_cast<char>(p[19]);
            m->shares = mde::read_be32(p + 20);
            m->stock = std::string(itch::trim(itch::read_symbol(p + 24)));
            m->price = mde::read_be32(p + 32);
            return m;
        }
        case 'E':
        case 'C':
        case 'X': {
            auto m = std::make_unique<ExecuteMessage>();
            m->ref = mde::read_be64(p + 11);
            m->shares = mde::read_be32(p + 19);
            return m;
        }
        case 'D': {
            auto m = std::make_unique<DeleteMessage>();
            m->ref = mde::read_be64(p + 11);
            return m;
        }
        case 'U': {
            auto m = std::make_unique<ReplaceMessage>();
            m->old_ref = mde::read_be64(p + 11);
            m->new_ref = mde::read_be64(p + 19);
            m->shares = mde::read_be32(p + 27);
            m->price = mde::read_be32(p + 31);
            return m;
        }
        default: return std::make_unique<OtherMessage>();
    }
}

// ---------------------------------------------------------------- timed runs

struct Result {
    double seconds = 0;
    std::uint64_t messages = 0;
    std::uint64_t fingerprint = 0;
    std::uint64_t errors = 0;
};

Result run_naive(const std::string& path) {
    NaiveBooks books;
    Result r;
    const auto start = Clock::now();
    std::ifstream in(path, std::ios::binary);
    std::array<char, 2> length_bytes{};
    std::vector<std::uint8_t> msg(64);
    while (in.read(length_bytes.data(), 2)) {
        const auto len = static_cast<std::uint16_t>((static_cast<unsigned char>(length_bytes[0]) << 8) |
                                                    static_cast<unsigned char>(length_bytes[1]));
        if (msg.size() < len) msg.resize(len);
        if (!in.read(reinterpret_cast<char*>(msg.data()), len)) break;
        if (len == 0 || itch::message_length(static_cast<char>(msg[0])) != len) continue;
        parse(msg.data())->apply(books);
        ++r.messages;
    }
    r.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    r.fingerprint = books.fingerprint();
    r.errors = books.errors();
    return r;
}

// Steps 2 to 4 run the engine's code, exactly as itch_replay does, with each step's design.
template <class Books>
Result run_engine(const mde::MappedFile& file) {
    Books books(std::size_t{4} << 20);
    mde::BasicBookHandler<Books> handler(books);
    Result r;
    const auto start = Clock::now();
    const auto frame = itch::for_each_message(file.data(), file.size(),
                                              [&](const std::uint8_t* m, std::uint16_t) { itch::dispatch(m, handler); });
    r.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    r.messages = frame.messages;
    r.fingerprint = books.fingerprint();
    r.errors = books.errors().total();
    return r;
}

Result run_step(int step, const std::string& path, const mde::MappedFile& file) {
    switch (step) {
        case 1: return run_naive(path);
        case 2: return run_engine<mde::StdOrderBookSet>(file);
        case 3: return run_engine<mde::FlatOrderBookSet>(file);
        default: return run_engine<mde::OrderBookSet>(file);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: naive_replay <file> [--runs N]\n");
        return 1;
    }
    const std::string path = argv[1];
    int runs = 1;
    for (int i = 2; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--runs" && i + 1 < argc) {
            runs = std::max(1, std::atoi(argv[++i]));
        } else {
            std::fprintf(stderr, "unknown option %s\n", argv[i]);
            return 1;
        }
    }

    const mde::MappedFile file(path);
    std::printf("file  %s (%s bytes), median of %d run(s) per step\n\n", path.c_str(),
                mde::with_commas(file.size()).c_str(), runs);
    std::printf("%-4s  %-64s  %9s  %14s  %8s  %8s  %s\n", "step", "version", "time (s)", "msgs/sec", "ns/msg",
                "speedup", "fingerprint");

    double naive_ns = 0;
    std::uint64_t naive_fingerprint = 0;
    bool same_books = true;
    std::uint64_t errors = 0;
    for (int step = 1; step <= static_cast<int>(kStepNames.size()); ++step) {
        std::vector<Result> results;
        for (int i = 0; i < runs; ++i) results.push_back(run_step(step, path, file));
        std::sort(results.begin(), results.end(), [](const Result& a, const Result& b) { return a.seconds < b.seconds; });
        const Result& r = results[results.size() / 2];
        const double ns = r.seconds * 1e9 / static_cast<double>(r.messages);
        if (step == 1) {
            naive_ns = ns;
            naive_fingerprint = r.fingerprint;
        }
        same_books = same_books && r.fingerprint == naive_fingerprint;
        errors += r.errors;
        std::printf("%-4d  %-64s  %9.2f  %14s  %8.1f  %7.2fx  %016llx\n", step,
                    kStepNames[static_cast<std::size_t>(step - 1)], r.seconds,
                    mde::with_commas(static_cast<std::uint64_t>(static_cast<double>(r.messages) / r.seconds)).c_str(), ns,
                    naive_ns / ns, static_cast<unsigned long long>(r.fingerprint));
        std::fflush(stdout);
    }
    std::printf("\nbooks %s across steps, %s book errors\n", same_books ? "identical" : "DIFFERENT",
                mde::with_commas(errors).c_str());
    return same_books && errors == 0 ? 0 : 1;
}

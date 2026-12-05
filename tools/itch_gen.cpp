// Synthetic ITCH 5.0 generator.
//
// Writes a file in Nasdaq's ITCH 5.0 format ([2-byte length][message] records) with a
// message mix close to a real trading day: every execute, cancel, delete and replace
// refers to a live order, bids stay below each stock's mid and asks above it, and
// timestamps run from 3:00 am to 8:05 pm. Use it when real sample data isn't available.
// It is NOT real market data.
//
// Usage: itch_gen --out FILE [--messages N] [--symbols S] [--seed X] [--live L]

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

#include "mde/format.hpp"
#include "mde/itch_encode.hpp"

namespace {

using namespace mde::itch;

struct Rng {  // splitmix64: fast and gives the same stream on every platform
    std::uint64_t s;
    std::uint64_t next() noexcept {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    double uniform() noexcept { return static_cast<double>(next() >> 11) * 0x1.0p-53; }
    std::uint64_t below(std::uint64_t n) noexcept { return next() % n; }
    std::uint32_t geometric(double p, std::uint32_t cap) noexcept {  // failures before a success
        std::uint32_t k = 0;
        while (k < cap && uniform() > p) ++k;
        return k;
    }
};

constexpr std::uint64_t at(std::uint64_t h, std::uint64_t m) { return (h * 3600 + m * 60) * 1'000'000'000ULL; }

constexpr std::uint32_t kTick = 100;  // one cent in ITCH price units

struct Sym {
    std::string name;
    std::uint32_t mid = 0;
    std::vector<std::uint64_t> live;  // live order refs, for O(1) random picks
};

struct GenOrder {
    std::uint32_t price;
    std::uint32_t shares;
    std::uint32_t idx;  // position in Sym::live
    std::uint16_t locate;
    char side;
};

class Writer {
public:
    explicit Writer(const std::string& path) : f_(std::fopen(path.c_str(), "wb")), buf_(1 << 24) {
        if (f_ == nullptr) {
            std::perror(path.c_str());
            std::exit(1);
        }
    }
    ~Writer() {
        flush();
        std::fclose(f_);
    }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    std::uint8_t* slot() {  // room for one message after its 2-byte length
        if (used_ + 64 > buf_.size()) flush();
        return buf_.data() + used_ + 2;
    }
    void commit(std::size_t len) {
        const std::uint8_t type = buf_[used_ + 2];
        mde::write_be16(buf_.data() + used_, static_cast<std::uint16_t>(len));
        used_ += 2 + len;
        bytes_ += 2 + len;
        ++counts_[type];
        ++messages_;
    }
    std::uint64_t messages() const { return messages_; }
    std::uint64_t bytes() const { return bytes_; }
    const std::array<std::uint64_t, 256>& counts() const { return counts_; }

private:
    void flush() {
        if (used_ > 0 && std::fwrite(buf_.data(), 1, used_, f_) != used_) {
            std::perror("fwrite");
            std::exit(1);
        }
        used_ = 0;
    }
    std::FILE* f_;
    std::vector<std::uint8_t> buf_;
    std::size_t used_ = 0;
    std::uint64_t messages_ = 0;
    std::uint64_t bytes_ = 0;
    std::array<std::uint64_t, 256> counts_{};
};

enum class Act { Add, AddMpid, Delete, Replace, Execute, ExecuteWithPrice, Cancel, Trade, Imbalance };

// Approximate shares of a trading day's messages. Adds and deletes dominate; fills are rare.
Act pick_action(double r) {
    if (r < 0.010) return Act::AddMpid;
    if (r < 0.430) return Act::Add;
    if (r < 0.830) return Act::Delete;
    if (r < 0.925) return Act::Replace;
    if (r < 0.950) return Act::Execute;
    if (r < 0.952) return Act::ExecuteWithPrice;
    if (r < 0.967) return Act::Cancel;
    if (r < 0.982) return Act::Trade;
    return Act::Imbalance;
}

}  // namespace

int main(int argc, char** argv) {
    std::string out;
    std::uint64_t total = 100'000'000;
    std::uint32_t nsym = 8000;
    std::uint64_t seed = 42;
    std::size_t live_target = 1'500'000;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const char* v = argv[i + 1];
        if (k == "--out") out = v;
        else if (k == "--messages") total = std::strtoull(v, nullptr, 10);
        else if (k == "--symbols") nsym = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        else if (k == "--seed") seed = std::strtoull(v, nullptr, 10);
        else if (k == "--live") live_target = std::strtoull(v, nullptr, 10);
    }
    if (out.empty() || nsym == 0 || nsym > 65000) {
        std::fprintf(stderr, "usage: itch_gen --out FILE [--messages N] [--symbols S<=65000] [--seed X] [--live L]\n");
        return 1;
    }
    const std::uint32_t n_cross = std::min<std::uint32_t>(nsym, 500);
    const std::uint64_t fixed = (nsym + 2) + 2 * (1 + n_cross) + 2;
    if (total <= fixed + 100) {
        std::fprintf(stderr, "--messages must be more than %llu\n", static_cast<unsigned long long>(fixed + 100));
        return 1;
    }
    const std::uint64_t body = total - fixed;

    Rng rng{seed};
    std::vector<Sym> syms(nsym + 1);  // index = stock locate; 0 unused
    for (std::uint32_t i = 1; i <= nsym; ++i) {
        // 7919 is coprime with 26^4, so every locate gets a different 4-letter name.
        std::uint64_t x = (7919ULL * i + 12345ULL) % 456976ULL;
        std::string name(4, 'A');
        for (int c = 3; c >= 0; --c) {
            name[static_cast<std::size_t>(c)] = static_cast<char>('A' + x % 26);
            x /= 26;
        }
        syms[i].name = name;
        const double dollars = std::exp(std::log(2.0) + rng.uniform() * (std::log(400.0) - std::log(2.0)));
        syms[i].mid = static_cast<std::uint32_t>(std::lround(dollars * 100.0)) * kTick;
    }

    // Activity follows a Zipf curve over a shuffled ranking: a few stocks get most messages.
    std::vector<std::uint16_t> by_rank(nsym);
    std::iota(by_rank.begin(), by_rank.end(), std::uint16_t{1});
    for (std::size_t i = nsym - 1; i > 0; --i) std::swap(by_rank[i], by_rank[rng.below(i + 1)]);
    std::vector<double> cdf(nsym);
    double acc = 0;
    for (std::uint32_t r = 0; r < nsym; ++r) {
        acc += 1.0 / (r + 1.0);
        cdf[r] = acc;
    }
    auto pick_symbol = [&]() -> std::uint16_t {
        const auto it = std::upper_bound(cdf.begin(), cdf.end(), rng.uniform() * acc);
        const auto r = std::min<std::size_t>(static_cast<std::size_t>(it - cdf.begin()), nsym - 1);
        return by_rank[r];
    };

    std::unordered_map<std::uint64_t, GenOrder> orders;
    orders.reserve(live_target * 2);
    std::uint64_t next_ref = 1;
    std::uint64_t match = 1;
    const std::array<const char*, 4> mpids = {"SYNA", "SYNB", "SYNC", "SYND"};

    auto add_live = [&](std::uint64_t ref, GenOrder o) {
        Sym& s = syms[o.locate];
        o.idx = static_cast<std::uint32_t>(s.live.size());
        s.live.push_back(ref);
        orders.emplace(ref, o);
    };
    auto drop_live = [&](std::unordered_map<std::uint64_t, GenOrder>::iterator it) {
        Sym& s = syms[it->second.locate];
        const std::uint32_t idx = it->second.idx;
        const std::uint64_t last = s.live.back();
        s.live[idx] = last;
        orders.find(last)->second.idx = idx;
        s.live.pop_back();
        orders.erase(it);
    };
    auto pick_live = [&](Sym& s) { return orders.find(s.live[rng.below(s.live.size())]); };
    auto new_shares = [&]() -> std::uint32_t {
        if (rng.uniform() < 0.75) return 100 * (1 + rng.geometric(0.45, 19));  // round lots
        return 1 + static_cast<std::uint32_t>(rng.below(99));                // odd lots
    };
    auto new_price = [&](const Sym& s, char side) -> std::uint32_t {
        const std::uint32_t k = 1 + rng.geometric(0.18, 80);  // most orders sit a few cents from mid
        if (side == 'S') return s.mid + k * kTick;
        return s.mid > k * kTick ? s.mid - k * kTick : kTick;  // a bid can't go below one cent
    };

    Writer w(out);
    w.commit(encode_system_event(w.slot(), at(3, 0), 'O'));  // start of messages
    for (std::uint32_t i = 1; i <= nsym; ++i) {
        w.commit(encode_stock_directory(w.slot(), static_cast<std::uint16_t>(i), at(3, 0) + i * 10'000ULL,
                                        syms[i].name, 'Q', 100));
    }
    w.commit(encode_system_event(w.slot(), at(4, 0), 'S'));  // start of system hours

    auto crosses = [&](std::uint64_t ts, char type) {
        for (std::uint32_t r = 0; r < n_cross; ++r) {
            const std::uint16_t loc = by_rank[r];
            w.commit(encode_cross_trade(w.slot(), loc, ts, 1000 + rng.below(1'000'000), syms[loc].name,
                                        syms[loc].mid, match++, type));
        }
    };

    bool opened = false;
    bool closed = false;
    for (std::uint64_t j = 0; j < body; ++j) {
        // 10% of messages before the open, 85% during market hours, 5% after the close.
        const double frac = static_cast<double>(j) / static_cast<double>(body);
        std::uint64_t ts;
        if (frac < 0.10) ts = at(4, 0) + static_cast<std::uint64_t>(frac / 0.10 * static_cast<double>(at(9, 30) - at(4, 0)));
        else if (frac < 0.95) ts = at(9, 30) + static_cast<std::uint64_t>((frac - 0.10) / 0.85 * static_cast<double>(at(16, 0) - at(9, 30)));
        else ts = at(16, 0) + static_cast<std::uint64_t>((frac - 0.95) / 0.05 * static_cast<double>(at(20, 0) - at(16, 0)));

        if (!opened && frac >= 0.10) {
            w.commit(encode_system_event(w.slot(), at(9, 30), 'Q'));  // start of market hours
            crosses(at(9, 30), 'O');
            opened = true;
        }
        if (!closed && frac >= 0.95) {
            w.commit(encode_system_event(w.slot(), at(16, 0), 'M'));  // end of market hours
            crosses(at(16, 0), 'C');
            closed = true;
        }

        const std::uint16_t loc = pick_symbol();
        Sym& s = syms[loc];
        Act a = pick_action(rng.uniform());
        const bool needs_order = a == Act::Delete || a == Act::Replace || a == Act::Execute ||
                                 a == Act::ExecuteWithPrice || a == Act::Cancel;
        if (needs_order && s.live.empty()) a = Act::Add;
        if ((a == Act::Add || a == Act::AddMpid) && orders.size() >= live_target && !s.live.empty()) a = Act::Delete;

        switch (a) {
            case Act::Add:
            case Act::AddMpid: {
                const char side = rng.below(2) == 0 ? 'B' : 'S';
                const std::uint32_t px = new_price(s, side);
                const std::uint32_t sh = new_shares();
                const std::uint64_t ref = next_ref++;
                if (a == Act::AddMpid) {
                    w.commit(encode_add_order_mpid(w.slot(), loc, ts, ref, side, sh, s.name, px, mpids[rng.below(4)]));
                } else {
                    w.commit(encode_add_order(w.slot(), loc, ts, ref, side, sh, s.name, px));
                }
                add_live(ref, GenOrder{px, sh, 0, loc, side});
                break;
            }
            case Act::Delete: {
                const auto it = pick_live(s);
                w.commit(encode_order_delete(w.slot(), loc, ts, it->first));
                drop_live(it);
                break;
            }
            case Act::Replace: {
                const auto it = pick_live(s);
                const GenOrder o = it->second;
                const std::uint64_t old_ref = it->first;
                const std::uint64_t new_ref = next_ref++;
                std::int64_t px = static_cast<std::int64_t>(o.price) +
                                  (static_cast<std::int64_t>(rng.below(7)) - 3) * kTick;
                if (o.side == 'B') px = std::min<std::int64_t>(px, static_cast<std::int64_t>(s.mid) - kTick);
                else px = std::max<std::int64_t>(px, static_cast<std::int64_t>(s.mid) + kTick);
                px = std::max<std::int64_t>(px, kTick);
                const std::uint32_t sh = new_shares();
                w.commit(encode_order_replace(w.slot(), loc, ts, old_ref, new_ref, sh, static_cast<std::uint32_t>(px)));
                drop_live(it);
                add_live(new_ref, GenOrder{static_cast<std::uint32_t>(px), sh, 0, loc, o.side});
                break;
            }
            case Act::Execute:
            case Act::ExecuteWithPrice: {
                const auto it = pick_live(s);
                GenOrder& o = it->second;
                const std::uint32_t n = (o.shares == 1 || rng.uniform() < 0.6)
                                            ? o.shares
                                            : 1 + static_cast<std::uint32_t>(rng.below(o.shares - 1));
                if (a == Act::Execute) {
                    w.commit(encode_order_executed(w.slot(), loc, ts, it->first, n, match++));
                } else {
                    w.commit(encode_order_executed_with_price(w.slot(), loc, ts, it->first, n, match++, 'Y', s.mid));
                }
                o.shares -= n;
                if (o.shares == 0) drop_live(it);
                break;
            }
            case Act::Cancel: {
                const auto it = pick_live(s);
                GenOrder& o = it->second;
                if (o.shares < 2) {
                    w.commit(encode_order_delete(w.slot(), loc, ts, it->first));
                    drop_live(it);
                } else {
                    const std::uint32_t n = 1 + static_cast<std::uint32_t>(rng.below(o.shares - 1));
                    w.commit(encode_order_cancel(w.slot(), loc, ts, it->first, n));
                    o.shares -= n;
                }
                break;
            }
            case Act::Trade: {  // a fill against a hidden order: no book change
                const char side = rng.below(2) == 0 ? 'B' : 'S';
                w.commit(encode_trade(w.slot(), loc, ts, 0, side, new_shares(), s.name, s.mid, match++));
                break;
            }
            case Act::Imbalance: {
                const char dir = "BSNO"[rng.below(4)];
                w.commit(encode_noii(w.slot(), loc, ts, 100 * rng.below(10'000), 100 * rng.below(1'000), dir,
                                     s.name, s.mid, s.mid, s.mid, 'C', ' '));
                break;
            }
        }
    }
    w.commit(encode_system_event(w.slot(), at(20, 0), 'E'));  // end of system hours
    w.commit(encode_system_event(w.slot(), at(20, 5), 'C'));  // end of messages

    std::printf("wrote %s\n", out.c_str());
    std::printf("  messages      %s\n", mde::with_commas(w.messages()).c_str());
    std::printf("  bytes         %s\n", mde::with_commas(w.bytes()).c_str());
    std::printf("  symbols       %s\n", mde::with_commas(nsym).c_str());
    std::printf("  orders added  %s\n", mde::with_commas(next_ref - 1).c_str());
    std::printf("  live at close %s\n", mde::with_commas(orders.size()).c_str());
    for (int t = 0; t < 256; ++t) {
        if (w.counts()[static_cast<std::size_t>(t)] == 0) continue;
        std::printf("  %c %14s\n", t, mde::with_commas(w.counts()[static_cast<std::size_t>(t)]).c_str());
    }
    return 0;
}

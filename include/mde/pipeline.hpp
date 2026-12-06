#pragma once

// The two-thread pipeline: a receive thread passes whole MoldUDP64 packets through a
// queue to a book thread, which applies them and times each one.
//
//   receive thread --(Packet)--> queue --> book thread: apply messages, record latency
//
// Latency = when the book thread finished the packet - when the packet arrived.
// "Arrived" is the kernel's receive timestamp (network) or the scheduled send time
// (in-process), so time spent waiting in a buffer or queue always counts.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "mde/book_handler.hpp"
#include "mde/byteorder.hpp"
#include "mde/cpu.hpp"
#include "mde/itch.hpp"
#include "mde/latency_histogram.hpp"
#include "mde/moldudp64.hpp"
#include "mde/mutex_queue.hpp"
#include "mde/spsc_queue.hpp"

namespace mde::pipe {

inline constexpr std::size_t kMaxPacket = 1472;  // largest UDP payload on a 1500-byte MTU
inline constexpr std::size_t kQueuePackets = 4096;

// One packet on its way to the book thread. alignas(64) gives each slot its own cache
// lines, so the producer and consumer never share a line.
struct alignas(kCacheLine) Packet {
    std::int64_t arrival_ns = 0;  // latency is measured from here
    std::uint32_t len = 0;        // bytes in `bytes`; 0 means "no more packets, stop"
    std::uint16_t skip = 0;       // leading messages the receiver had already seen
    std::uint8_t bytes[kMaxPacket];
};

// Applies packets to the books and keeps the latency histogram.
template <class Books>
class BookStage {
public:
    BookStage(Books& books, std::uint64_t warmup_packets) : books_(books), handler_(books), warmup_(warmup_packets) {}

    // Applies every message in a MoldUDP64 data packet except the first `skip`.
    void apply(const std::uint8_t* data, std::size_t n, std::uint16_t skip) {
        const auto h = mold::decode_header(data);
        std::size_t pos = mold::kHeaderLen;
        for (std::uint16_t i = 0; i < h.count; ++i) {
            if (pos + 2 > n) {
                ++malformed_;
                return;
            }
            const std::uint16_t len = read_be16(data + pos);
            if (pos + 2 + len > n) {
                ++malformed_;
                return;
            }
            const std::uint8_t* msg = data + pos + 2;
            if (i >= skip) {
                if (len > 0 && itch::message_length(static_cast<char>(msg[0])) == len) {
                    itch::dispatch(msg, handler_);
                    ++applied_;
                } else {
                    ++malformed_;
                }
            }
            pos += 2 + len;
        }
    }

    // Call right after apply(). The first `warmup` packets aren't timed (startup costs
    // would skew them). A latency below 0 or above 10 s means the clocks disagreed
    // (WSL2 does this sometimes), so it's counted separately, not as the worst case.
    void record(std::int64_t arrival_ns, std::int64_t done_ns) {
        if (packets_++ < warmup_) return;
        const std::int64_t ns = done_ns - arrival_ns;
        if (ns < 0 || ns > kImpossibleNs) {
            ++bad_stamps_;
            return;
        }
        latency_.record(static_cast<std::uint64_t>(ns));
    }

    static constexpr std::int64_t kImpossibleNs = 10'000'000'000;

    const LatencyHistogram& latency() const { return latency_; }
    std::uint64_t packets() const { return packets_; }
    std::uint64_t applied() const { return applied_; }
    std::uint64_t malformed() const { return malformed_; }
    std::uint64_t bad_stamps() const { return bad_stamps_; }
    Books& books() { return books_; }

private:
    Books& books_;
    BasicBookHandler<Books> handler_;
    std::uint64_t warmup_;
    std::uint64_t packets_ = 0;
    std::uint64_t applied_ = 0;
    std::uint64_t malformed_ = 0;
    std::uint64_t bad_stamps_ = 0;
    LatencyHistogram latency_;
};

// The two ways to hand packets over. Same interface, so the threads' code is shared.

// Baseline: mutex + condition variables. An idle book thread sleeps and the kernel wakes it.
struct MutexChannel {
    static constexpr const char* kName = "mutex + condition variable";
    MutexQueue<Packet, kQueuePackets> queue;
    void send(const Packet& p) { queue.push(p); }
    void receive(Packet& p) { queue.pop(p); }
};

// Lock-free SPSC ring. An idle book thread spins instead of sleeping, so it picks up
// a new packet within a few hundred ns, at the cost of a busy core.
struct SpscChannel {
    static constexpr const char* kName = "lock-free SPSC ring, busy-spin";
    SpscQueue<Packet, kQueuePackets> queue;
    void send(const Packet& p) {
        while (!queue.try_push(p)) cpu_relax();  // full: wait for the book thread
    }
    void receive(Packet& p) {
        while (!queue.try_pop(p)) cpu_relax();  // empty: spin
    }
};

// The book thread's loop: take packets until the stop packet (len 0), apply, time.
// `now` is the clock the arrival times came from.
template <class Channel, class Stage, class Now>
void run_book_thread(Channel& channel, Stage& stage, Now now) {
    Packet p;
    for (;;) {
        channel.receive(p);
        if (p.len == 0) return;
        stage.apply(p.bytes, p.len, p.skip);
        stage.record(p.arrival_ns, now());
    }
}

}  // namespace mde::pipe

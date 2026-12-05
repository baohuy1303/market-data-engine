// Joins the multicast group, checks sequence numbers for gaps, rebuilds the books, and times
// every packet from the kernel's receive timestamp to "book updated".
//
// Usage: mold_recv [--group 239.192.0.1] [--port 31001] [--iface 0.0.0.0] [--rcvbuf BYTES]
//                  [--idle-ms 3000] [--pipeline single|mutex|spsc] [--pin A,B] [--warmup 10000]
//   --pipeline  single  one thread receives and applies
//               mutex   a network thread hands packets to a book thread through a mutex queue
//               spsc    same with the lock-free SPSC ring, the book thread busy-spins
//   --pin       pin the network thread (or the single thread) to CPU A, the book thread to CPU B
// Start it before mold_pub. It stops at the end-of-session packet, or after --idle-ms of silence.
//
// Latency starts at the kernel's receive timestamp (SO_TIMESTAMPNS), not when our code gets
// the packet, so time a packet spends waiting in the socket buffer is counted too.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "mde/cpu.hpp"
#include "mde/format.hpp"
#include "mde/moldudp64.hpp"
#include "mde/order_book.hpp"
#include "mde/pipeline.hpp"
#include "mde/unique_fd.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using Books = mde::OrderBookSet;
using Stage = mde::pipe::BookStage<Books>;

void die(const char* what) {
    std::perror(what);
    std::exit(1);
}

// Datagrams the kernel threw away because our socket buffer was full. A lost packet
// that we didn't drop on purpose shows up here, so every gap can be accounted for.
std::uint64_t kernel_udp_rcvbuf_errors() {
    std::ifstream in("/proc/net/snmp");
    std::string line, header;
    while (std::getline(in, line)) {
        if (line.rfind("Udp:", 0) != 0) continue;
        if (header.empty()) {
            header = line;
            continue;
        }
        std::istringstream h(header), v(line);
        std::string name, value;
        while (h >> name && v >> value) {
            if (name == "RcvbufErrors") return std::strtoull(value.c_str(), nullptr, 10);
        }
        break;
    }
    return 0;
}

struct Datagram {
    ssize_t n = -1;
    bool truncated = false;
    bool kernel_stamp = false;
    std::int64_t arrival_ns = 0;  // CLOCK_REALTIME, like the kernel's stamp
};

// recvmsg instead of recv: the kernel's receive timestamp comes back as ancillary data.
Datagram receive(int fd, std::uint8_t* buf, std::size_t cap) {
    iovec iov{buf, cap};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(timespec))];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    Datagram d;
    d.n = ::recvmsg(fd, &msg, 0);
    if (d.n < 0) return d;
    d.truncated = (msg.msg_flags & MSG_TRUNC) != 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
            timespec ts;
            std::memcpy(&ts, CMSG_DATA(c), sizeof ts);
            d.arrival_ns = static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
            d.kernel_stamp = true;
        }
    }
    if (!d.kernel_stamp) d.arrival_ns = mde::realtime_ns();
    return d;
}

struct NetStats {
    std::uint64_t packets = 0;
    std::uint64_t malformed = 0;
    std::uint64_t no_kernel_stamp = 0;
    bool end_of_session = false;
    double seconds = 0;
};

// The network side: receive, check the sequence number, then hand each data packet to
// `on_data`, which either applies it right here (single) or sends it to the book thread.
template <class OnData>
NetStats network_loop(int fd, int idle_ms, mde::mold::GapTracker& gaps, OnData&& on_data) {
    NetStats s;
    auto p = std::make_unique<mde::pipe::Packet>();
    bool started = false;
    Clock::time_point t_first{}, t_last = Clock::now();
    const auto t_listen = Clock::now();
    for (;;) {
        const Datagram d = receive(fd, p->bytes, sizeof p->bytes);
        const auto now = Clock::now();
        if (d.n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) die("recvmsg");
            const auto quiet = std::chrono::duration_cast<std::chrono::milliseconds>(now - (started ? t_last : t_listen));
            if (quiet.count() > (started ? idle_ms : 120'000)) break;
            continue;
        }
        t_last = now;
        if (static_cast<std::size_t>(d.n) < mde::mold::kHeaderLen || d.truncated) {
            ++s.malformed;
            continue;
        }
        if (!started) {
            started = true;
            t_first = now;
        }
        ++s.packets;
        s.no_kernel_stamp += d.kernel_stamp ? 0 : 1;
        const auto h = mde::mold::decode_header(p->bytes);
        if (h.count == mde::mold::kEndOfSession) {
            gaps.on_next_seq(h.seq);
            s.end_of_session = true;
            break;
        }
        if (h.count == mde::mold::kHeartbeat) {
            gaps.on_next_seq(h.seq);
            continue;
        }
        const std::uint16_t skip = gaps.on_packet(h.seq, h.count);
        if (skip >= h.count) continue;  // nothing new in it
        p->arrival_ns = d.arrival_ns;
        p->len = static_cast<std::uint32_t>(d.n);
        p->skip = skip;
        on_data(*p);
    }
    s.seconds = started ? std::chrono::duration<double>(t_last - t_first).count() : 0.0;
    return s;
}

// Runs the network loop on this thread and the book thread next to it, joined by a Channel.
template <class Channel>
NetStats run_pipelined(int fd, int idle_ms, mde::mold::GapTracker& gaps, Stage& stage, mde::CpuPair pin,
                       bool& pin_ok) {
    auto channel = std::make_unique<Channel>();
    bool book_pin_ok = true;
    std::thread book([&] {
        book_pin_ok = mde::pin_this_thread(pin.second);
        mde::pipe::run_book_thread(*channel, stage, mde::realtime_ns);
    });
    pin_ok = mde::pin_this_thread(pin.first);
    NetStats s = network_loop(fd, idle_ms, gaps, [&](const mde::pipe::Packet& p) { channel->send(p); });
    auto stop = std::make_unique<mde::pipe::Packet>();
    stop->len = 0;
    channel->send(*stop);
    book.join();
    pin_ok = pin_ok && book_pin_ok;
    return s;
}

double us(std::uint64_t ns) { return static_cast<double>(ns) / 1000.0; }

}  // namespace

int main(int argc, char** argv) {
    std::string group = "239.192.0.1";
    std::string iface = "0.0.0.0";
    std::string pipeline = "single";
    int port = 31001;
    int rcvbuf = 8 << 20;
    int idle_ms = 3000;
    std::uint64_t warmup = 10'000;
    mde::CpuPair pin;  // -1, -1: not pinned
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const char* v = argv[i + 1];
        if (k == "--group") group = v;
        else if (k == "--port") port = std::atoi(v);
        else if (k == "--iface") iface = v;
        else if (k == "--rcvbuf") rcvbuf = std::atoi(v);
        else if (k == "--idle-ms") idle_ms = std::atoi(v);
        else if (k == "--pipeline") pipeline = v;
        else if (k == "--pin") pin = mde::parse_cpu_pair(v);
        else if (k == "--warmup") warmup = std::strtoull(v, nullptr, 10);
    }
    if (pipeline != "single" && pipeline != "mutex" && pipeline != "spsc") {
        std::fprintf(stderr, "unknown --pipeline %s (use single, mutex or spsc)\n", pipeline.c_str());
        return 1;
    }

    const mde::UniqueFd sock(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!sock.valid()) die("socket");
    const int fd = sock.get();
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    // A big receive buffer absorbs bursts while we're busy updating books.
    // SO_RCVBUFFORCE (root only) can go past the system limit; fall back to SO_RCVBUF.
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof rcvbuf) != 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    }
    int actual_buf = 0;
    socklen_t optlen = sizeof actual_buf;
    ::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual_buf, &optlen);
    const bool kernel_stamps = ::setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one) == 0;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, group.c_str(), &addr.sin_addr) != 1) die("inet_pton");
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) die("bind");

    ip_mreq mreq{};
    mreq.imr_multiaddr = addr.sin_addr;
    ::inet_pton(AF_INET, iface.c_str(), &mreq.imr_interface);
    if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0) die("IP_ADD_MEMBERSHIP");

    timeval tv{0, 200'000};  // wake up every 200 ms to check for silence
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    std::fprintf(stderr, "listening on %s:%d (receive buffer %d bytes, pipeline %s)\n", group.c_str(), port, actual_buf,
                 pipeline.c_str());

    auto books = std::make_unique<Books>(std::size_t{4} << 20);
    auto stage = std::make_unique<Stage>(*books, warmup);
    mde::mold::GapTracker gaps;
    const std::uint64_t kernel_before = kernel_udp_rcvbuf_errors();

    NetStats net;
    bool pin_ok = true;
    const char* handoff = "none: one thread receives and applies";
    if (pipeline == "single") {
        pin_ok = mde::pin_this_thread(pin.first);
        net = network_loop(fd, idle_ms, gaps, [&](const mde::pipe::Packet& p) {
            stage->apply(p.bytes, p.len, p.skip);
            stage->record(p.arrival_ns, mde::realtime_ns());
        });
    } else if (pipeline == "mutex") {
        handoff = mde::pipe::MutexChannel::kName;
        net = run_pipelined<mde::pipe::MutexChannel>(fd, idle_ms, gaps, *stage, pin, pin_ok);
    } else {
        handoff = mde::pipe::SpscChannel::kName;
        net = run_pipelined<mde::pipe::SpscChannel>(fd, idle_ms, gaps, *stage, pin, pin_ok);
    }
    const std::uint64_t kernel_drops = kernel_udp_rcvbuf_errors() - kernel_before;

    const auto& g = gaps.stats();
    const auto& e = books->errors();
    const auto& lat = stage->latency();
    const std::uint64_t applied = stage->applied();
    std::string pins = "not pinned";
    if (pin.first >= 0 || pin.second >= 0) {
        pins = pipeline == "single" ? "thread on CPU " + std::to_string(pin.first)
                                    : "network thread on CPU " + std::to_string(pin.first) + ", book thread on CPU " +
                                          std::to_string(pin.second);
        if (!pin_ok) pins += " (pinning FAILED)";
    }
    std::printf("receiver       %s:%d, receive buffer %s bytes\n", group.c_str(), port,
                mde::with_commas(static_cast<std::uint64_t>(actual_buf)).c_str());
    std::printf("pipeline       %s: %s; %s\n", pipeline.c_str(), handoff, pins.c_str());
    std::printf("ended by       %s\n", net.end_of_session ? "end-of-session packet" : "idle timeout");
    std::printf("packets        %s received, %s malformed\n", mde::with_commas(net.packets).c_str(),
                mde::with_commas(net.malformed + stage->malformed()).c_str());
    std::printf("messages       %s applied to books\n", mde::with_commas(applied).c_str());
    std::printf("gaps           %s detected, %s messages missed, %s duplicate packets\n",
                mde::with_commas(g.gaps).c_str(), mde::with_commas(g.missed).c_str(),
                mde::with_commas(g.duplicates).c_str());
    std::printf("kernel drops   %s datagrams (receive buffer overflow)\n", mde::with_commas(kernel_drops).c_str());
    std::printf("time           %.3f s first packet to last, %s msgs/sec\n", net.seconds,
                mde::with_commas(net.seconds > 0 ? static_cast<std::uint64_t>(static_cast<double>(applied) / net.seconds) : 0)
                    .c_str());
    std::printf("latency        p50 %.1f us, p99 %.1f us, p999 %.1f us, max %.1f us over %s packets (first %s not timed)\n",
                us(lat.percentile(50)), us(lat.percentile(99)), us(lat.percentile(99.9)), us(lat.max()),
                mde::with_commas(lat.count()).c_str(), mde::with_commas(warmup).c_str());
    if (stage->bad_stamps() > 0) {
        std::printf("               %s packets left out: negative or over 10 s, so the clocks disagreed\n",
                    mde::with_commas(stage->bad_stamps()).c_str());
    }
    std::printf("               from the %s to the book update\n",
                kernel_stamps && net.no_kernel_stamp == 0 ? "kernel receive timestamp" : "moment recvmsg returned (no kernel timestamps)");
    std::printf("books          %s symbols, %s live orders, %s errors (unknown ref %s)\n",
                mde::with_commas(books->symbols()).c_str(), mde::with_commas(books->live_orders()).c_str(),
                mde::with_commas(e.total()).c_str(), mde::with_commas(e.unknown_ref).c_str());
    std::printf("fingerprint    %016llx\n", static_cast<unsigned long long>(books->fingerprint()));
    std::printf("RESULT recv applied=%llu gaps=%llu missed=%llu kernel_drops=%llu seconds=%.3f eos=%d fingerprint=%016llx "
                "pipeline=%s pinned=%d p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu bad_stamps=%llu\n",
                static_cast<unsigned long long>(applied), static_cast<unsigned long long>(g.gaps),
                static_cast<unsigned long long>(g.missed), static_cast<unsigned long long>(kernel_drops), net.seconds,
                net.end_of_session ? 1 : 0, static_cast<unsigned long long>(books->fingerprint()), pipeline.c_str(),
                (pin.first >= 0 || pin.second >= 0) && pin_ok ? 1 : 0, static_cast<unsigned long long>(lat.percentile(50)), static_cast<unsigned long long>(lat.percentile(99)),
                static_cast<unsigned long long>(lat.percentile(99.9)), static_cast<unsigned long long>(lat.max()),
                static_cast<unsigned long long>(stage->bad_stamps()));
    return 0;
}

// Replays an ITCH file over UDP multicast as MoldUDP64 packets.
//
// Usage: mold_pub <file> [--group 239.192.0.1] [--port 31001] [--loss 0.01] [--seed 7]
//                        [--payload 1372] [--pps 0] [--ttl 0] [--iface 0.0.0.0]
//   --loss     drop this fraction of data packets on purpose, to test gap detection
//   --payload  max UDP payload in bytes: MTU 1400 - 20 (IP) - 8 (UDP) = 1372 here
//   --pps      cap packets per second (0 = as fast as the socket takes them)
//   --ttl      0 keeps packets on this machine; 1 reaches the local network

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "mde/format.hpp"
#include "mde/itch.hpp"
#include "mde/mapped_file.hpp"
#include "mde/moldudp64.hpp"
#include "mde/unique_fd.hpp"

namespace {

using Clock = std::chrono::steady_clock;

struct Rng {  // splitmix64, seeded so a lossy run can be repeated exactly
    std::uint64_t s;
    double uniform() noexcept {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return static_cast<double>((z ^ (z >> 31)) >> 11) * 0x1.0p-53;
    }
};

void die(const char* what) {
    std::perror(what);
    std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: mold_pub <file> [--group G] [--port P] [--loss F] [--seed S] [--payload B] [--pps N] [--ttl T] [--iface IP]\n");
        return 1;
    }
    const std::string path = argv[1];
    std::string group = "239.192.0.1";
    std::string iface = "0.0.0.0";
    int port = 31001;
    double loss = 0.0;
    std::uint64_t seed = 7;
    std::size_t payload = 1372;
    double pps = 0;
    int ttl = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const char* v = argv[i + 1];
        if (k == "--group") group = v;
        else if (k == "--port") port = std::atoi(v);
        else if (k == "--loss") loss = std::atof(v);
        else if (k == "--seed") seed = std::strtoull(v, nullptr, 10);
        else if (k == "--payload") payload = std::strtoull(v, nullptr, 10);
        else if (k == "--pps") pps = std::atof(v);
        else if (k == "--ttl") ttl = std::atoi(v);
        else if (k == "--iface") iface = v;
    }

    const mde::MappedFile file(path);

    const mde::UniqueFd sock(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!sock.valid()) die("socket");
    const int fd = sock.get();
    const auto ttl_byte = static_cast<unsigned char>(ttl);
    const unsigned char loop = 1;  // deliver to receivers on this machine too
    if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl_byte, sizeof ttl_byte) != 0) die("IP_MULTICAST_TTL");
    if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) != 0) die("IP_MULTICAST_LOOP");
    if (iface != "0.0.0.0") {
        in_addr ifa{};
        ::inet_pton(AF_INET, iface.c_str(), &ifa);
        if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa) != 0) die("IP_MULTICAST_IF");
    }
    const int sndbuf = 4 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, group.c_str(), &dst.sin_addr) != 1) die("inet_pton");

    Rng rng{seed};
    std::uint64_t sent = 0, dropped_pkts = 0, dropped_msgs = 0, bytes = 0, retries = 0;
    const auto interval = pps > 0 ? std::chrono::nanoseconds(static_cast<std::int64_t>(1e9 / pps)) : std::chrono::nanoseconds(0);
    auto next_send = Clock::now();

    auto send_packet = [&](std::span<const std::uint8_t> pkt, std::uint16_t count) {
        if (pps > 0) {  // pace sends so a slow receiver isn't flooded
            next_send += interval;
            while (Clock::now() < next_send) {
            }
        }
        if (loss > 0 && rng.uniform() < loss) {  // simulated loss: the packet never leaves
            ++dropped_pkts;
            dropped_msgs += count;
            return;
        }
        while (::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr*>(&dst), sizeof dst) < 0) {
            if (errno == ENOBUFS || errno == EAGAIN || errno == EWOULDBLOCK) {  // socket buffer full: wait our turn
                ++retries;
                ::sched_yield();
                continue;
            }
            die("sendto");
        }
        ++sent;
        bytes += pkt.size();
    };

    mde::mold::PacketBuilder pb("MDE0000001", payload);
    std::uint64_t next_seq = 1;
    pb.start(next_seq);
    const auto t0 = Clock::now();
    const auto frame = mde::itch::for_each_message(file.data(), file.size(), [&](const std::uint8_t* msg, std::uint16_t len) {
        if (!pb.add(msg, len)) {
            const std::uint16_t count = pb.count();
            send_packet(pb.finish(), count);
            pb.start(next_seq);
            static_cast<void>(pb.add(msg, len));  // an empty packet always has room for one message
        }
        ++next_seq;
    });
    if (!pb.empty()) {
        const std::uint16_t count = pb.count();
        send_packet(pb.finish(), count);
    }
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    // End of session carries the next sequence number, so the receiver can spot a lost
    // last packet. Sent several times because it can be lost too.
    std::uint8_t eos[mde::mold::kHeaderLen];
    mde::mold::encode_header(eos, mde::mold::Header{pb.session(), next_seq, mde::mold::kEndOfSession});
    for (int i = 0; i < 5; ++i) {
        ::sendto(fd, eos, sizeof eos, 0, reinterpret_cast<const sockaddr*>(&dst), sizeof dst);
        ::usleep(2000);
    }

    const std::uint64_t pkts = sent + dropped_pkts;
    std::printf("publisher      %s:%d, payload <= %zu bytes, ttl %d, pacing %s\n", group.c_str(), port, payload, ttl,
                pps > 0 ? (mde::with_commas(static_cast<std::uint64_t>(pps)) + " pkts/sec").c_str() : "none");
    std::printf("messages       %s in %s packets (%.1f per packet)\n", mde::with_commas(frame.messages).c_str(),
                mde::with_commas(pkts).c_str(), static_cast<double>(frame.messages) / static_cast<double>(pkts));
    std::printf("sent           %s packets, %s bytes, %s send retries\n", mde::with_commas(sent).c_str(),
                mde::with_commas(bytes).c_str(), mde::with_commas(retries).c_str());
    std::printf("simulated loss %s packets (%s messages), %.2f%% of packets\n", mde::with_commas(dropped_pkts).c_str(),
                mde::with_commas(dropped_msgs).c_str(), 100.0 * static_cast<double>(dropped_pkts) / static_cast<double>(pkts));
    std::printf("time           %.3f s, %s msgs/sec, %s pkts/sec\n", secs,
                mde::with_commas(static_cast<std::uint64_t>(static_cast<double>(frame.messages) / secs)).c_str(),
                mde::with_commas(static_cast<std::uint64_t>(static_cast<double>(pkts) / secs)).c_str());
    std::printf("RESULT pub messages=%llu packets=%llu dropped_packets=%llu dropped_messages=%llu seconds=%.3f\n",
                static_cast<unsigned long long>(frame.messages), static_cast<unsigned long long>(pkts),
                static_cast<unsigned long long>(dropped_pkts), static_cast<unsigned long long>(dropped_msgs), secs);
    return 0;
}

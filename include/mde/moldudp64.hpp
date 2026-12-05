#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "mde/byteorder.hpp"

namespace mde::mold {

// MoldUDP64 downstream packet, the framing Nasdaq uses to send ITCH over UDP:
//   session (10 bytes) | sequence number (8) | message count (2) | count x [length (2) | message]
// The sequence number is the number of the packet's first message, so a receiver can
// tell exactly how many messages it missed when a packet goes missing.
inline constexpr std::size_t kHeaderLen = 20;
inline constexpr std::uint16_t kHeartbeat = 0;           // no messages; seq = next sequence to be sent
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;  // no messages; seq = next sequence, then stop

struct Header {
    std::array<char, 10> session;
    std::uint64_t seq;
    std::uint16_t count;
};

inline Header decode_header(const std::uint8_t* p) noexcept {
    Header h{};
    std::memcpy(h.session.data(), p, h.session.size());
    h.seq = read_be64(p + 10);
    h.count = read_be16(p + 18);
    return h;
}

inline void encode_header(std::uint8_t* p, const Header& h) noexcept {
    std::memcpy(p, h.session.data(), h.session.size());
    write_be64(p + 10, h.seq);
    write_be16(p + 18, h.count);
}

inline std::array<char, 10> make_session(std::string_view name) noexcept {
    std::array<char, 10> s;
    s.fill(' ');
    std::copy_n(name.begin(), std::min(name.size(), s.size()), s.begin());
    return s;
}

// Packs messages into one packet until the next one wouldn't fit.
class PacketBuilder {
public:
    PacketBuilder(std::string_view session, std::size_t max_payload)
        : session_(make_session(session)), buf_(std::max(max_payload, kHeaderLen + 2)) {}

    void start(std::uint64_t first_seq) {
        first_seq_ = first_seq;
        count_ = 0;
        used_ = kHeaderLen;
    }

    // Returns false when the message doesn't fit: send this packet, start a new one, add again.
    [[nodiscard]] bool add(const std::uint8_t* msg, std::uint16_t len) {
        if (used_ + 2 + len > buf_.size() || count_ == kEndOfSession - 1) return false;
        write_be16(buf_.data() + used_, len);
        std::memcpy(buf_.data() + used_ + 2, msg, len);
        used_ += 2 + static_cast<std::size_t>(len);
        ++count_;
        return true;
    }

    // Writes the header and returns the bytes to send.
    [[nodiscard]] std::span<const std::uint8_t> finish() {
        encode_header(buf_.data(), Header{session_, first_seq_, count_});
        return {buf_.data(), used_};
    }

    std::uint16_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    std::uint64_t first_seq() const { return first_seq_; }
    const std::array<char, 10>& session() const { return session_; }

private:
    std::array<char, 10> session_;
    std::vector<std::uint8_t> buf_;
    std::size_t used_ = kHeaderLen;
    std::uint16_t count_ = 0;
    std::uint64_t first_seq_ = 1;
};

struct GapStats {
    std::uint64_t gaps = 0;        // times a jump in sequence numbers was seen
    std::uint64_t missed = 0;      // messages that never arrived
    std::uint64_t duplicates = 0;  // packets that held nothing new
};

// Tracks the next expected sequence number and reports gaps and duplicates.
class GapTracker {
public:
    explicit GapTracker(std::uint64_t first_expected = 1) : expected_(first_expected) {}

    // For a data packet with `count` messages starting at `seq`, records any gap before it
    // and returns how many of its leading messages were already seen (skip those).
    [[nodiscard]] std::uint16_t on_packet(std::uint64_t seq, std::uint16_t count) {
        note_next(seq);
        if (seq + count <= expected_) {
            ++stats_.duplicates;
            return count;
        }
        const auto skip = static_cast<std::uint16_t>(expected_ - seq);
        expected_ = seq + count;
        return skip;
    }

    // Heartbeat or end of session: seq is the next sequence number the sender will use,
    // which also reveals a gap at the very end of the stream.
    void on_next_seq(std::uint64_t next_seq) { note_next(next_seq); }

    std::uint64_t expected() const { return expected_; }
    const GapStats& stats() const { return stats_; }

private:
    void note_next(std::uint64_t seq) {
        if (seq > expected_) {
            ++stats_.gaps;
            stats_.missed += seq - expected_;
            expected_ = seq;
        }
    }

    std::uint64_t expected_;
    GapStats stats_;
};

}  // namespace mde::mold

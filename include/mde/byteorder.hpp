#pragma once

#include <cstdint>

namespace mde {

// ITCH and MoldUDP64 send every integer big-endian: most significant byte first.
// Reading byte by byte with shifts works on any CPU and at any alignment, and at -O2
// the compiler turns each reader into a single load plus a byte-swap instruction.

inline std::uint16_t read_be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}

// ITCH timestamps are 6 bytes: nanoseconds since midnight.
inline std::uint64_t read_be48(const std::uint8_t* p) noexcept {
    return (std::uint64_t{read_be16(p)} << 32) | read_be32(p + 2);
}

inline std::uint64_t read_be64(const std::uint8_t* p) noexcept {
    return (std::uint64_t{read_be32(p)} << 32) | read_be32(p + 4);
}

inline void write_be16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v);
}

inline void write_be32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

inline void write_be48(std::uint8_t* p, std::uint64_t v) noexcept {
    write_be16(p, static_cast<std::uint16_t>(v >> 32));
    write_be32(p + 2, static_cast<std::uint32_t>(v));
}

inline void write_be64(std::uint8_t* p, std::uint64_t v) noexcept {
    write_be32(p, static_cast<std::uint32_t>(v >> 32));
    write_be32(p + 4, static_cast<std::uint32_t>(v));
}

}  // namespace mde

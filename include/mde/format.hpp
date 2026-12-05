#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace mde {

// 1234567 -> "1,234,567"
inline std::string with_commas(std::uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

// ITCH price (1/10,000 of a dollar) -> "123.45", or "0.1234" when it isn't a whole cent.
inline std::string price_str(std::uint32_t p) {
    char buf[32];
    if (p % 100 == 0) {
        std::snprintf(buf, sizeof buf, "%u.%02u", p / 10000, (p % 10000) / 100);
    } else {
        std::snprintf(buf, sizeof buf, "%u.%04u", p / 10000, p % 10000);
    }
    return buf;
}

}  // namespace mde

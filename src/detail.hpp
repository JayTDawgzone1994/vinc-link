#pragma once

#include <vinc/link/endpoint.hpp>
#include <algorithm>
#include <limits>

namespace vinc::link::detail {
constexpr std::uint64_t period = 250;
constexpr std::uint64_t timeout = 750;
constexpr std::uint64_t partial = 200;
constexpr std::uint32_t last32 = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t last64 = std::numeric_limits<std::uint64_t>::max();

inline std::uint64_t read(const Frame& f, std::size_t offset, std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) {
        value |= std::uint64_t(f.payload[offset + i]) << (8 * i);
    }
    return value;
}

inline void put(Frame& f, std::size_t offset, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) {
        f.payload[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

inline std::uint64_t deadline(std::uint64_t now, std::uint64_t delay) {
    return std::min(last64 - now, delay) + now;
}

inline bool valid(const RouteConfig& c, bool host, std::uint16_t rx_raw) {
    const auto limit = host ? rx_raw - 44 : 980;
    // Topic syntax is defined byte-wise and does not depend on the locale.
    return valid_topic(reinterpret_cast<const std::uint8_t*>(c.topic.data()), c.topic.size()) &&
           c.schema && c.max_body <= limit && c.validate &&
           (host ? c.first_ms && c.stale_ms : c.age_ms != 0);
}
} // namespace vinc::link::detail

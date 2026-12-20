#pragma once

#include <vinc/link/endpoint.hpp>
#include <cmath>
#include <cstring>

#ifdef LINK_GENERATED
#include <vinc_link_wire/GimbalState.hpp>
#include <vinc_link_wire/UserExampleFrame.hpp>
#endif

namespace fixtures {
using namespace vinc::link;
constexpr Uid uid{0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac};
constexpr std::uint64_t schema = 0xA12EAD5A40EF7D58ULL;
constexpr std::uint64_t frame_schema = 0xEE2E1EF8861261F5ULL;

inline bool pose(const std::uint8_t* bytes, std::size_t size, std::uint64_t& time) {
    float pitch = 0;
#ifdef LINK_GENERATED
    using Codec = vinc_link::wire::GimbalState;
    Codec::Value value{};
    if (!Codec::decode(bytes, size, value)) {
        return false;
    }
    pitch = value.pitch_rad;
    time = value.sample_us;
#else
    if (size != 12) {
        return false;
    }
    time = 0;
    std::uint32_t bits = 0;
    for (unsigned i = 0; i < 8; ++i) {
        time |= std::uint64_t{bytes[i]} << (8 * i);
    }
    for (unsigned i = 0; i < 4; ++i) {
        bits |= std::uint32_t{bytes[8 + i]} << (8 * i);
    }
    std::memcpy(&pitch, &bits, sizeof pitch);
#endif
    return std::isfinite(pitch) && std::abs(pitch) <= 0x1.921fb6p+0f;
}

inline RouteConfig fast() {
    return {"gimbal/state", schema, 12, 750, 150, 50, pose, true};
}
} // namespace fixtures

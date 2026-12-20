#pragma once

#include <vinc/link/bridge.hpp>
#include <vinc_link_wire/GimbalState.hpp>
#include <vinc_link_wire/UserExampleFrame.hpp>

#include <cmath>
#include <optional>

namespace fixture {

using namespace vinc::link;
using namespace vinc::link::desktop;
using Gimbal = vinc_link::wire::GimbalState;
using Vibration = vinc_link::wire::UserExampleFrame;
// Both synthetic endpoints use the exact same generated capacity profile.
// Split deployments must instead compare the actual two manifests.
static_assert(Vibration::manifest.accepts(Vibration::manifest));
inline constexpr Uid gimbal_uid{0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC};
inline constexpr Uid vibration_uid{0xB1};
inline constexpr std::uint8_t synthetic = 2;

inline bool check_gimbal(const std::uint8_t* data, std::size_t size, std::uint64_t& time) {
    Gimbal::Value sample{};
    if (!Gimbal::decode(data, size, sample)) {
        return false;
    }

    time = sample.sample_us;
    constexpr float max_pitch = 0x1.921fb6p+0f;
    return std::isfinite(sample.pitch_rad) && std::abs(sample.pitch_rad) <= max_pitch;
}

inline bool check_vibration(const std::uint8_t* data, std::size_t size, std::uint64_t&) {
    Vibration::Value sample{};
    if (!Vibration::decode(data, size, sample)) {
        return false;
    }

    // This application exports a two-axis status, not an event history.
    return sample.samples.size == 2 && !sample.note.size && !sample.flags.size &&
           !sample.items.size && !sample.groups.size;
}

inline constexpr RouteConfig gimbal_route{
    "gimbal/state", Gimbal::schema, Gimbal::max_body, 750, 150, 50, check_gimbal, true};
inline constexpr RouteConfig vibration_route{
    "fixture/frame", Vibration::schema, Vibration::max_body, 1500, 1500, 100, check_vibration, false};

// One controlled full-duplex link. A write always transfers ownership into
// the peer's next turn. Failed progress and incomplete consumption fail the test.
class Pair {
    struct Packet {
        std::array<std::uint8_t, wire_max_size> bytes;
        std::size_t size = 0;
        std::size_t beats = 0;

        static std::size_t accept(void* user, const std::uint8_t* data, std::size_t count) {
            auto& out = *static_cast<Packet*>(user);
            if (out.size || count > out.bytes.size()) {
                return 0;
            }

            std::copy_n(data, count, out.bytes.begin());
            out.size = count;
            constexpr auto beat_wire_size = 39u;
            if (count == beat_wire_size && data[5] == static_cast<std::uint8_t>(Kind::Beat)) {
                ++out.beats;
            }
            return count;
        }
    };

    Uid uid_;
    std::uint64_t now_ = 0;
    std::uint64_t offer_ = 0;
    std::uint8_t session_id_ = 0;
    std::optional<Endpoint> device_;

    static bool synthetic_session(void* self, Session& session) {
        auto& pair = *static_cast<Pair*>(self);
        session.fill(++pair.session_id_);
        return true;
    }

public:
    Route inbound;
    Route outbound;
    Bridge host;
    std::size_t beats_received = 0;
    std::size_t beats_sent = 0;

    Pair(Deployment& deployment, Uid uid, RouteConfig route)
        : uid_(uid), inbound{route}, outbound{route, 9, 100},
          host(deployment, {uid, synthetic, 1, this, synthetic_session, nullptr, nullptr},
               std::span(&inbound, 1)) {
        device_.emplace(DeviceConfig{uid, 7, synthetic, 1, &offer_}, &outbound, 1);
    }

    void disconnect() {
        host.disconnect();
        device_->disconnect();
    }

    void reboot() {
        disconnect();
        outbound = Route{outbound.config, 1};
        offer_ = 0;
        device_.emplace(DeviceConfig{uid_, 8, synthetic, 1, &offer_}, &outbound, 1);
    }

    bool round_trip(std::uint64_t elapsed_ms = 0) {
        now_ += elapsed_ms;
        Packet down;
        Packet up;
        constexpr std::size_t max_turns = 24;
        for (std::size_t i = 0; i < max_turns; ++i) {
            const auto h = host.advance(now_, up.bytes.data(), up.size, {&down, Packet::accept});
            if (h.consumed != up.size || h.written != down.size) {
                return false;
            }

            up.size = 0;
            const auto d = device_->advance(now_, down.bytes.data(), down.size, {&up, Packet::accept});
            if (d.consumed != down.size || d.written != up.size) {
                return false;
            }

            down.size = 0;
            if (!h.written && !d.written && !h.pending && !d.pending) {
                beats_received += up.beats;
                beats_sent += down.beats;
                return host.endpoint().connected() && device_->connected();
            }
        }

        return false;
    }

    template<class Codec>
    bool observe(const typename Codec::Value& value) {
        const auto before = inbound.counters.delivered;
        auto ticket = device_->acquire(0, now_);
        std::array<std::uint8_t, Codec::max_body> body{};
        std::size_t size = 0;
        if (!ticket || !Codec::encode(value, body.data(), body.size(), size) ||
            !device_->complete(ticket, body.data(), size)) {
            return false;
        }

        return round_trip() && inbound.counters.delivered == before + 1;
    }
};

} // namespace fixture

// One synthetic CPU, two independent endpoints. No desktop SDK or board SDK.
#include <vinc/link/endpoint.hpp>
#include <algorithm>
#include <cstdint>

namespace {
using namespace vinc::link;

// A deliberately small test schema. Real deployments use Ribosome output.
bool valid_switch(const std::uint8_t* data, std::size_t size, std::uint64_t&) {
    return size == 1 && data[0] <= 1;
}

struct Mailbox {
    std::uint8_t bytes[wire_max_size]{};
    std::size_t size = 0;

    static std::size_t write(void* user, const std::uint8_t* bytes, std::size_t size) {
        auto& box = *static_cast<Mailbox*>(user);
        if (box.size || size > sizeof box.bytes) {
            return 0;
        }
        std::copy_n(bytes, size, box.bytes);
        box.size = size;
        return size;
    }
};

struct Display {
    bool fresh = false;
    bool value = false;
    static bool test_id(void*, Session& session) {
        session[0] = 42; // Single test handshake only. Use random_session on desktop.
        return true;
    }
    static void show(void* user, const Delivery& data) {
        auto& display = *static_cast<Display*>(user);
        display.fresh = true;
        display.value = data.body[0] != 0;
    }
    static void clear(void* user, std::size_t) {
        static_cast<Display*>(user)->fresh = false;
    }
};
} // namespace

int main() {
    constexpr Uid uid{1};
    constexpr RouteConfig route{"fixture/switch", 1, 1, 1500, 1500, 100, valid_switch, false};
    static Route source{route, 1};
    static Route destination{route};
    static std::uint64_t offer = 0;
    static Display display;
    static Mailbox to_host;
    static Mailbox to_device;
    static Endpoint device{DeviceConfig{uid, 1, 2, 1, &offer}, &source, 1};
    static Endpoint host{HostConfig{uid, 2, 1, &display, Display::test_id, Display::show, Display::clear},
                         &destination, 1};

    host.demand(0, true);
    for (std::uint64_t now = 0; now < 20; ++now) {
        const auto d = device.advance(now, to_device.bytes, to_device.size, {&to_host, Mailbox::write});
        if (d.fault != Fault::None || d.consumed != to_device.size) {
            return 1;
        }
        to_device.size = 0;
        const auto h = host.advance(now, to_host.bytes, to_host.size, {&to_device, Mailbox::write});
        if (h.fault != Fault::None || h.consumed != to_host.size) {
            return 2;
        }
        to_host.size = 0;

        if (now == 10) {
            const auto sample = device.acquire(0, now);
            const std::uint8_t observed = 1;
            if (!device.complete(sample, &observed, 1)) {
                return 3;
            }
        }
    }

    const bool received = display.fresh && display.value;
    host.disconnect();
    device.disconnect();
    return received && !display.fresh ? 0 : 4;
}

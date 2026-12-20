#include <vinc/link/socket_transport.hpp>
#include "../../tests/fixtures.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

namespace {

using namespace vinc;
using namespace vinc::link;
using namespace vinc::link::desktop;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Channel = SocketTransport<Endpoint>;
using osal::Socket;
using std::size_t;
using std::uint64_t;

constexpr size_t streams = 2;
constexpr size_t sessions = 2;
constexpr size_t bursts = 64;
constexpr size_t replace_every = 8;
constexpr auto handshake_limit = 2s;
constexpr auto run_limit = 15s;
constexpr auto idle_window = 1100ms;
constexpr auto idle_pause = 2ms;
constexpr auto retry_pause = 200us;
constexpr Budget host_budget{23, 11, 1};
constexpr Budget device_budget{19, 13, 1};

void check(bool ok, int line, const char* condition) {
    if (!ok) {
        std::fprintf(stderr, "transport failure at line %d (%s)\n", line, condition);
        std::exit(EXIT_FAILURE);
    }
}

#define CHECK(condition) check(static_cast<bool>(condition), __LINE__, #condition)

template<class T>
T require(Result<T> result) {
    if (!result) {
        std::fprintf(stderr, "OSAL failure: %s\n", error_to_string(result.error()).c_str());
        std::exit(EXIT_FAILURE);
    }

    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

Socket stream() {
    return require(Socket::open(osal::AddressFamily::IPv4, osal::SocketType::Stream));
}

Socket connect_to(const osal::SocketAddress& address, Deadline deadline) {
    auto socket = stream();
    require(socket.connect_until(address, deadline));
    require(socket.set_option<osal::socket_options::NoDelay>(true));
    return socket;
}

std::pair<Socket, Socket> connect_pair(std::uint16_t relay_port) {
    const auto deadline = Clock::now() + handshake_limit;
    const osal::IpEndpoint address{osal::IPv4Address::loopback(), relay_port};
    if (relay_port != 0) {
        auto host = connect_to(address, deadline);
        auto device = connect_to(address, deadline);
        return {std::move(host), std::move(device)};
    }

    auto listener = stream();
    require(listener.bind(address));
    require(listener.listen(1));
    auto host = connect_to(require(listener.local_address()), deadline);
    auto device = require(listener.accept_until(deadline));
    CHECK(require(device.peer_address()) == require(host.local_address()));
    require(listener.close());
    require(device.set_option<osal::socket_options::NoDelay>(true));
    return {std::move(host), std::move(device)};
}

double micros(Clock::duration span) {
    return std::chrono::duration<double, std::micro>(span).count();
}

void late_hello() {
    // Prepare two consecutive offers independently of the host. Drop READY
    // and place HELLO2 on the same stream as the expiring SELECT1.
    struct Offers {
        std::array<std::uint8_t, 256> bytes{};
        size_t size = 0;
    } offers;
    const Writer record{&offers, [](void* user, const std::uint8_t* data, size_t size) {
        auto& out = *static_cast<Offers*>(user);
        CHECK(out.size + size <= out.bytes.size());
        std::memcpy(out.bytes.data() + out.size, data, size);
        out.size += size;
        return size;
    }};
    uint64_t last = 0;
    Endpoint source(DeviceConfig{fixtures::uid, 7, 2, streams, &last}, nullptr, 0);
    const auto first = source.advance(0, nullptr, 0, record);
    const auto second = source.advance(750, nullptr, 0, record);
    CHECK(first.written && second.written && last == 2);
    size_t selections = 0;
    HostConfig config{fixtures::uid, 2, streams, &selections,
        [](void* user, Session& session) {
            ++*static_cast<size_t*>(user);
            session = require(random_session());
            return true;
        },
        [](void*, const Delivery&) { CHECK(false); },
        [](void*, size_t) { CHECK(false); }};
    Endpoint host(config, nullptr, 0);
    auto [sender, receiver] = connect_pair(0);
    Channel io(host, std::move(receiver));
    const auto deadline = Clock::now() + handshake_limit;
    auto input = std::as_bytes(std::span(offers.bytes).first(offers.size));
    while (!input.empty()) {
        const auto n = require(sender.send_until(input, deadline));
        CHECK(n != 0);
        input = input.subspan(n);
    }

    while (!selections) {
        CHECK(Clock::now() < deadline);
        const auto waiting = require(io.advance(0));
        CHECK(!waiting.closed && waiting.link.fault == Fault::None);
        if (!selections) {
            std::this_thread::sleep_for(retry_pause);
        }
    }
    CHECK(selections == 1 && host.session() != Session{});
    const auto expired = require(io.advance(750));
    CHECK(expired.closed && expired.link.fault == Fault::HandshakeTimeout);
    CHECK(!expired.link.consumed && !expired.link.written && !expired.link.pending);
    CHECK(host.diagnostic().fault == Fault::HandshakeTimeout);
    CHECK(host.session() == Session{} && selections == 1);
    require(sender.close());

    // A fresh transport may still select offer 2. The old one never consumed it.
    const auto next = host.advance(751, offers.bytes.data() + first.written, second.written);
    CHECK(next.fault == Fault::None && next.pending && selections == 2);
    host.disconnect();
}

void transport_boundaries() {
    uint64_t offer = 0;
    Endpoint device(DeviceConfig{fixtures::uid, 7, 2, streams, &offer}, nullptr, 0);
    auto [observer, socket] = connect_pair(0);
    Channel channel(device, std::move(socket));
    const auto prefix = require(channel.advance(0, {0, 1, 1}));
    CHECK(prefix.link.written == 1 && prefix.link.pending);
    std::array<std::byte, 16> buffer{};
    const auto deadline = Clock::now() + handshake_limit;
    CHECK(require(observer.receive_until(buffer, deadline)).bytes == 1);
    CHECK(buffer[0] == std::byte{0});
    CHECK(require(channel.advance(199, {0, 0, 0})).link.pending);
    const auto expired = require(channel.advance(200));
    CHECK(expired.closed && expired.link.fault == Fault::TxTimeout);
    CHECK(!expired.link.written && !expired.link.pending);
    CHECK(require(observer.receive_until(buffer, deadline)).eof);
    CHECK(require(channel.advance(201)).closed);
    require(channel.close());
    require(observer.close());

    // Several errors share delimiters. Never assume that TCP coalesces
    // or splits them in a particular way. Keep any buffered suffix even
    // through a turn with no input budget, then consume up to the next error.
    auto [sender, receiver] = connect_pair(0);
    Channel next(device, std::move(receiver));
    constexpr std::uint8_t inputs[] = {0, 4, 1, 0, 3, 1, 0, 2, 1, 0};
    auto bytes = std::as_bytes(std::span<const std::uint8_t>(inputs));
    while (!bytes.empty()) {
        const auto written = require(sender.send_until(bytes, deadline));
        CHECK(written && written <= bytes.size());
        bytes = bytes.subspan(written);
    }
    require(sender.shutdown(osal::ShutdownDirection::Write));
    size_t consumed = 0;
    size_t errors = 0;
    while (true) {
        CHECK(Clock::now() < deadline);
        const auto result = require(next.advance(201, {wire_max_size, 0, 1}));
        if (result.closed) {
            CHECK(result.eof && consumed == sizeof(inputs) && errors == 3);
            break;
        }
        consumed += result.link.consumed;
        if (result.link.fault == Fault::Wire) {
            CHECK(result.link.wire == (errors == 2 ? WireError::Short : WireError::Cobs));
            ++errors;
        } else {
            CHECK(result.link.fault == Fault::None);
        }
        const auto paused = require(next.advance(201, {0, 0, 0}));
        CHECK(!paused.link.consumed && !paused.link.written);
        CHECK(paused.buffered == result.buffered);
        if (!result.link.consumed) {
            std::this_thread::sleep_for(retry_pause);
        }
    }
    require(sender.close());
}

struct Measurement {
    std::array<double, streams * sessions * bursts> latency{};
    std::array<Clock::time_point, streams> acquired{};
    std::array<uint64_t, streams> expected{};
    std::array<bool, streams> readable{};
    size_t delivered = 0;
    size_t withdrawn = 0;
    size_t host_bytes = 0;
    size_t device_bytes = 0;
    size_t host_prefixes = 0;
    size_t device_prefixes = 0;
    double start_us = 0;
    double reconnect_us = 0;
    double stop_us = 0;
    Clock::duration measured{};
    size_t measured_bytes = 0;
};

struct Exercise {
    const Clock::time_point start = Clock::now();
    uint64_t offer = 0;
    Measurement stats;
    Route hosts[streams]{};
    Route devices[streams]{};
    std::optional<Endpoint> host;
    std::optional<Endpoint> device;
    std::optional<Channel> host_io;
    std::optional<Channel> device_io;

    Exercise() {
        for (size_t i = 0; i < streams; ++i) {
            auto config = fixtures::fast();
            config.topic = i == 0 ? "sensor/left" : "sensor/right";
            config.first_ms = 3000;
            config.stale_ms = 3000;
            config.age_ms = 500;
            hosts[i].config = config;
            devices[i].config = config;
            devices[i].publisher = static_cast<std::uint32_t>(i + 1);
        }

        host.emplace(HostConfig{fixtures::uid, 2, streams, this, entropy, deliver, withdraw},
                     hosts, streams);
        device.emplace(DeviceConfig{fixtures::uid, 7, 2, streams, &offer}, devices, streams);
        for (size_t i = 0; i < streams; ++i) {
            host->demand(i, true);
        }
    }

    uint64_t now_ms() const {
        const auto elapsed = Clock::now() - start;
        CHECK(elapsed < run_limit);
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
    }

    static bool entropy(void*, Session& output) {
        output = require(random_session());
        return true;
    }

    static void deliver(void* user, const Delivery& item) {
        const auto received = Clock::now();
        auto& run = *static_cast<Exercise*>(user);
        auto& report = run.stats;
        const auto route = item.route;
        CHECK(route < streams && item.size == 12);
        CHECK(item.publisher == route + 1);
        CHECK(item.session == run.host->session());
        CHECK(item.source_seq != 0 && item.source_seq == report.expected[route]);
        CHECK(item.body[0] == item.source_seq && item.body[11] == (route ? 0xBF : 0x3F));
        CHECK(report.delivered < report.latency.size());
        report.latency[report.delivered++] = micros(received - report.acquired[route]);
        report.expected[route] = 0;
        report.readable[route] = true;
    }

    static void withdraw(void* user, size_t route) {
        auto& report = static_cast<Exercise*>(user)->stats;
        CHECK(route < streams && report.readable[route]);
        report.readable[route] = false;
        ++report.withdrawn;
    }

    bool service(Channel& io, Endpoint& peer, Budget budget, size_t& bytes, size_t& prefixes) {
        const auto result = require(io.advance(now_ms(), budget));
        const auto& link = result.link;
        CHECK(link.consumed <= budget.input && link.written <= budget.output);
        if (result.closed || link.fault != Fault::None) {
            std::fprintf(stderr, "closed %d, fault %u, wire %u, at %llu ms\n", result.closed,
                         static_cast<unsigned>(link.fault), static_cast<unsigned>(link.wire),
                         static_cast<unsigned long long>(now_ms()));
            CHECK(false);
        }
        bytes += link.written;
        if (link.written && peer.remaining()) {
            ++prefixes;
        }
        return link.consumed || link.written || result.buffered;
    }

    void pump(std::chrono::microseconds pause = retry_pause) {
        const bool h = service(*host_io, *host, host_budget, stats.host_bytes, stats.host_prefixes);
        const bool d = service(*device_io, *device, device_budget, stats.device_bytes, stats.device_prefixes);
        if (!h && !d) {
            std::this_thread::sleep_for(pause);
        }
    }

    void connect(std::uint16_t relay_port, size_t round, Session previous) {
        const auto began = Clock::now();
        auto [client, server] = connect_pair(relay_port);
        host_io.emplace(*host, std::move(client));
        device_io.emplace(*device, std::move(server));
        const auto before = stats.delivered;
        while (hosts[0].state != State::Waiting || hosts[1].state != State::Waiting) {
            CHECK(Clock::now() - began < handshake_limit);
            pump();
        }
        const auto setup = micros(Clock::now() - began);
        if (round == 0) {
            stats.start_us = setup;
        } else {
            stats.reconnect_us = setup;
        }

        CHECK(host->connected() && device->connected());
        CHECK(host->session() == device->session() && host->session() != previous);
        CHECK(stats.delivered == before && offer == round + 1);
        for (size_t i = 0; i < streams; ++i) {
            CHECK(!stats.readable[i]);
            CHECK(hosts[i].cut == devices[i].floor);
        }
    }

    void sample(size_t route) {
        stats.acquired[route] = Clock::now();
        const auto ticket = device->acquire(route, now_ms());
        CHECK(ticket && ticket.sequence <= 255);
        std::array<std::uint8_t, 12> bytes{};
        bytes[0] = static_cast<std::uint8_t>(ticket.sequence);
        bytes[11] = route ? 0xBF : 0x3F;
        CHECK(device->complete(ticket, bytes.data(), bytes.size()));
        stats.expected[route] = ticket.sequence;
    }

    void exercise(bool idle) {
        const auto begin = Clock::now();
        const auto host_before = stats.host_bytes;
        const auto device_before = stats.device_bytes;
        if (idle) {
            // No active sampling. Exercise heartbeat and WouldBlock handling.
            while (Clock::now() - begin < idle_window || host->remaining() || device->remaining()) {
                pump(idle_pause);
            }
            CHECK(stats.host_bytes > host_before && stats.device_bytes > device_before);
            CHECK(host->connected() && device->connected());
        } else {
            for (size_t cycle = 0; cycle < bursts; ++cycle) {
                for (size_t i = 0; i < streams; ++i) {
                    if (cycle % replace_every == 0) {
                        sample(i);
                    }
                    sample(i);
                }
                while (stats.expected[0] || stats.expected[1]) {
                    pump();
                }
            }
        }
        stats.measured += Clock::now() - begin;
        stats.measured_bytes += (stats.host_bytes - host_before) + (stats.device_bytes - device_before);
    }

    void stop(size_t round, bool idle) {
        // Close D first. H must observe real EOF and retire both streams.
        const auto begin = Clock::now();
        require(device_io->close());
        while (true) {
            CHECK(Clock::now() - begin < handshake_limit);
            const auto result = require(host_io->advance(now_ms(), {wire_max_size, 0, 1}));
            if (result.closed) {
                CHECK(result.eof && result.link.fault == Fault::Offline);
                break;
            }
            std::this_thread::sleep_for(retry_pause);
        }
        require(host_io->close());
        stats.stop_us = std::max(stats.stop_us, micros(Clock::now() - begin));
        CHECK(!host->connected() && !device->connected());
        CHECK(host->occupied() == 0 && device->occupied() == 0);
        CHECK(stats.withdrawn == (idle ? 0 : (round + 1) * streams));
        CHECK(!stats.readable[0] && !stats.readable[1]);
        CHECK(!device_io->close_error() && !host_io->close_error());
    }

    void report(bool idle, bool pty) {
        const auto& m = stats;
        CHECK(m.delivered == (idle ? 0 : m.latency.size()));
        CHECK(m.host_prefixes && m.device_prefixes);
        uint64_t replaced = 0;
        for (size_t i = 0; i < streams; ++i) {
            replaced += devices[i].counters.overwritten;
            CHECK(devices[i].counters.discarded == 0);
            CHECK(hosts[i].counters.rejected == 0 && hosts[i].counters.gaps == 0);
        }
        CHECK(replaced == (idle ? 0 : m.delivered / replace_every));
        std::sort(stats.latency.begin(), stats.latency.begin() + m.delivered);
        const auto seconds = std::chrono::duration<double>(m.measured).count();
        std::printf("mode=%s path=%s sessions=%zu streams=%zu measured_s=%.6f "
                    "wire_Bps=%.1f delivered=%zu host_prefixes=%zu device_prefixes=%zu "
                    "source_overwritten=%llu discarded=0 rejected=0 gaps=0 "
                    "open_us=%.1f reconnect_us=%.1f max_stop_us=%.1f\n",
                    idle ? "idle" : "active", pty ? "TCP-PTY-TCP" : "TCP", sessions, streams,
                    seconds, static_cast<double>(m.measured_bytes) / seconds, m.delivered,
                    m.host_prefixes, m.device_prefixes, static_cast<unsigned long long>(replaced),
                    m.start_us, m.reconnect_us, m.stop_us);
        if (!idle) {
            std::printf("delivered_per_s=%.1f p50_us=%.1f p99_us=%.1f\n",
                        static_cast<double>(m.delivered) / seconds,
                        m.latency[(m.delivered + 1) / 2 - 1],
                        m.latency[(99 * m.delivered + 99) / 100 - 1]);
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--boundaries") {
        transport_boundaries();
        late_hello();
        return 0;
    }

    const bool idle = argc == 2 && std::string_view(argv[1]) == "--idle";
    std::uint16_t relay = 0;
    if (argc == 3 && std::string_view(argv[1]) == "--relay") {
        const auto end = argv[2] + std::strlen(argv[2]);
        const auto parsed = std::from_chars(argv[2], end, relay);
        CHECK(parsed.ec == std::errc{} && parsed.ptr == end && relay != 0);
    } else {
        CHECK(argc == 1 || idle);
    }

    Exercise run;
    Session previous{};
    for (size_t i = 0; i < sessions; ++i) {
        run.connect(relay, i, previous);
        previous = run.host->session();
        run.exercise(idle);
        run.stop(i, idle);
    }
    run.report(idle, relay != 0);
    return 0;
}

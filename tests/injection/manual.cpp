#include "../fixtures.hpp"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <optional>

namespace vinc::link {

struct EndpointTest {
    static void seed_stream(Endpoint& endpoint, std::uint32_t prior) {
        endpoint.last_stream_ = prior;
    }

    static void seed_beat(Endpoint& endpoint) {
        endpoint.beat_rx_ = 0xFFFFFFFE;
    }

    static std::uint64_t heard(const Endpoint& endpoint) {
        return endpoint.heard_;
    }
};

} // namespace vinc::link

namespace {

using namespace vinc::link;
using std::size_t;
using std::uint8_t;
using std::uint64_t;

struct Packet {
    const uint8_t* bytes;
    size_t size;
    bool host;
    Frame frame;
};

struct Step {
    uint64_t ms;
    std::string_view key;
    const char* observation;
    const Packet* packet;
};

struct Trace {
    std::string_view id;
    std::string_view precondition;
    const Step* steps;
    size_t setup;
    size_t size;
};

constexpr Packet event{nullptr, 0, true, {}};
#include "traces.inc"

const Trace* trace = nullptr;
const Step* step = nullptr;

void check(bool result, const char* text, int line) {
    if (!result) {
        const auto index = static_cast<size_t>(step - trace->steps);
        const bool setup = index < trace->setup;
        const auto row = setup ? index + 1 : index - trace->setup + 1;
        std::fprintf(stderr, "%s %s%zu at %llu ms (%s) expected %s, line %d failed %s\n",
                     trace->id.data(), setup ? "setup " : "step ", row,
                     static_cast<unsigned long long>(step->ms), step->key.data(),
                     step->observation, line, text);
        std::exit(EXIT_FAILURE);
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

uint64_t read_le(const uint8_t* bytes, size_t size) {
    uint64_t result = 0;
    for (size_t i = 0; i < size; ++i) {
        result |= uint64_t{bytes[i]} << (8 * i);
    }
    return result;
}

bool nested(const uint8_t* bytes, size_t size, uint64_t&) {
#ifdef LINK_GENERATED
    return vinc_link::wire::UserExampleFrame::validate(bytes, size);
#else
    // The host-only T15 stub recognizes the approved example and checks the
    // declared sample count before inspecting any element. No general codec.
    if (size < 16) {
        return false;
    }
    const auto note = read_le(bytes + 8, 4);
    if (note > 64 || note > size - 16 || read_le(bytes + 12 + note, 4) > 128) {
        return false;
    }
    return size == sizeof(body836) && std::memcmp(bytes, body836, size) == 0;
#endif
}

constexpr size_t pose_route = 0;
constexpr size_t example_route = 1;
constexpr size_t wrong_schema = 2;
constexpr size_t too_small = 3;

struct Run {
    Route host_routes[4]{};
    Route device_routes[2]{};
    uint64_t last_offer{};
    Session next_session{};
    std::optional<Endpoint> host;
    std::optional<Endpoint> device;
    size_t deliveries{};
    size_t withdrawals{};
    bool readable{};
    std::array<uint8_t, wire_max_body> last_body{};
    size_t last_size{};
    size_t next{};

    Run() {
        host_routes[pose_route].config = fixtures::fast();
        host_routes[example_route].config = {
            "fixture/frame", fixtures::frame_schema, 836, 750, 150, 50, nested, false
        };
        host_routes[wrong_schema].config = fixtures::fast();
        host_routes[wrong_schema].config.topic = "negative/schema";
        host_routes[wrong_schema].config.schema ^= 1;
        host_routes[too_small].config = fixtures::fast();
        host_routes[too_small].config.topic = "negative/capacity";
        host_routes[too_small].config.max_body = 11;
        host.emplace(HostConfig{fixtures::uid, 2, 2, this, random, deliver, withdraw},
                     host_routes, std::size(host_routes));
    }

    static bool random(void* user, Session& session) {
        session = static_cast<Run*>(user)->next_session;
        return true;
    }

    static void deliver(void* user, const Delivery& item) {
        auto& run = *static_cast<Run*>(user);
        const auto& expected = step->packet->frame;
        CHECK(expected.kind == Kind::Data);
        CHECK(item.uid == fixtures::uid);
        CHECK(item.boot == run.device->boot());
        CHECK(item.session == expected.session);
        CHECK(item.stream == expected.stream);
        CHECK(item.route == (item.stream == 5 ? example_route : pose_route));
        CHECK(item.publisher == (item.route == example_route ? 10u : 9u));
        CHECK(item.source_seq == read_le(expected.payload.data(), 8));
        CHECK(item.received_ms == step->ms);
        CHECK(item.size + 8 == expected.size);
        CHECK(std::memcmp(item.body, expected.payload.data() + 8, item.size) == 0);
        CHECK(run.host_routes[item.route].seq == expected.seq);
        std::memcpy(run.last_body.data(), item.body, item.size);
        run.last_size = item.size;
        ++run.deliveries;
        run.readable = true;
    }

    static void withdraw(void* user, size_t route) {
        auto& run = *static_cast<Run*>(user);
        CHECK(route == pose_route);
        CHECK(run.readable);
        run.readable = false;
        ++run.withdrawals;
    }

    static size_t match_output(void*, const uint8_t* bytes, size_t size) {
        CHECK(size == step->packet->size);
        CHECK(std::memcmp(bytes, step->packet->bytes, size) == 0);
        return size;
    }

    void start_step() {
        CHECK(next < trace->size);
        step = &trace->steps[next++];
    }

    void announce() {
        const auto& f = step->packet->frame;
        const auto boot = read_le(f.payload.data() + 12, 8);
        if (!device || device->boot() != boot) {
            // T18 starts at offer 2. A new boot owns a fresh source history.
            last_offer = read_le(f.payload.data() + 20, 8) - 1;
            device_routes[pose_route] = Route{fixtures::fast()};
            device_routes[pose_route].publisher = 9;
            device_routes[pose_route].floor = boot == 7 ? 100 : 0;
            device_routes[example_route] = Route{host_routes[example_route].config};
            device_routes[example_route].publisher = 10;
            device.emplace(DeviceConfig{fixtures::uid, boot, 2, 2, &last_offer},
                           device_routes, std::size(device_routes));
        }
        uint8_t first = 1;
        if (step->key == "hello2") {
            first = 17;
        } else if (step->key == "hello3") {
            first = 33;
        }
        for (auto& byte : next_session) {
            byte = first++;
        }
    }

    size_t request() {
        size_t route = pose_route;
        if (step->key == "exampleOpen") {
            route = example_route;
            EndpointTest::seed_stream(*host, 4);
        } else if (step->key == "denySchemaReq" || step->key == "denyCapacityReq") {
            // T14 deliberately sends two incompatible requests for a topic
            // already in use, bypassing the normal local duplicate-name rule.
            route = step->key == "denySchemaReq" ? wrong_schema : too_small;
            host_routes[route].config.topic = "gimbal/state";
            if (route == wrong_schema) {
                EndpointTest::seed_stream(*host, 2);
            }
        } else if (step->key == "open2" || step->key == "open3") {
            // A and B were already acquired at the listed OPEN boundary.
            for (int i = 0; i < 2; ++i) {
                CHECK(device->acquire(pose_route, step->ms));
            }
        }
        host->demand(route, true);
        return route;
    }

    void send(Endpoint& sender) {
        const auto sent = sender.advance(step->ms, nullptr, 0, Writer{nullptr, match_output});
        CHECK(sent.fault == Fault::None);
        CHECK(sent.written == step->packet->size);
        CHECK(sender.remaining() == 0);
    }

    Progress inject(Fault fault, WireError wire = WireError::None) {
        const auto& input = *step->packet;
        auto& receiver = input.host ? *host : *device;
        const auto p = receiver.advance(step->ms, input.bytes, input.size);
        CHECK(p.consumed == input.size);
        CHECK(p.written == 0);
        CHECK(p.fault == fault);
        CHECK(p.wire == wire);
        return p;
    }

    void normal() {
        start_step();
        const auto& input = *step->packet;
        const auto& frame = input.frame;
        const auto before = deliveries;
        auto& pose = host_routes[pose_route];
        if (step->key == "!drop") {
            const auto old_withdrawals = withdrawals;
            const bool had_sample = readable;
            host->disconnect();
            device->disconnect();
            host->demand(pose_route, false);
            CHECK(!host->connected() && !device->connected());
            CHECK(!readable && withdrawals == old_withdrawals + had_sample);
            CHECK(host->occupied() == 0 && device->occupied() == 0);
            return;
        }

        size_t route = pose_route;
        if (frame.kind == Kind::Hello) {
            announce();
        } else if (frame.kind == Kind::Open) {
            route = request();
        } else if (frame.kind == Kind::Close) {
            // Manual cases admit no implicit replacement OPEN after CLOSED.
            host->demand(pose_route, false);
        }

        if (frame.kind != Kind::Data && frame.kind != Kind::Beat) {
            send(input.host ? *device : *host);
        }

        const auto reply = inject(frame.kind == Kind::Refuse ? Fault::Refused : Fault::None);
        CHECK(deliveries == before + (frame.kind == Kind::Data));
        switch (frame.kind) {
        case Kind::Hello:
            CHECK(reply.pending && !host->connected());
            CHECK(host->session() == next_session);
            break;
        case Kind::Select:
            CHECK(reply.pending && !device->connected());
            CHECK(device->session() == host->session());
            break;
        case Kind::Ready:
            CHECK(host->connected() && device->connected());
            CHECK(!reply.pending);
            break;
        case Kind::Open:
            CHECK(host_routes[route].state == State::Opening);
            CHECK(host_routes[route].stream == frame.stream);
            CHECK(reply.pending);
            break;
        case Kind::Opened:
            route = frame.stream == 5 ? example_route : pose_route;
            CHECK(host_routes[route].state == State::Waiting);
            CHECK(host_routes[route].cut == read_le(frame.payload.data() + 12, 8));
            CHECK(!readable);
            break;
        case Kind::Close:
            CHECK(pose.state == State::Closing && !readable);
            CHECK(device_routes[pose_route].state == State::Closing);
            break;
        case Kind::Closed:
            CHECK(pose.state == State::Idle && !readable);
            CHECK(host->occupied() == 0 && device->occupied() == 0);
            CHECK(!reply.pending);
            break;
        case Kind::Refuse:
            route = frame.stream == 3 ? wrong_schema : too_small;
            CHECK(host_routes[route].refused == frame.payload[0]);
            CHECK(host_routes[route].state == State::Idle);
            CHECK(host->occupied() == 1 && device->occupied() == 1);
            CHECK(pose.state == State::Fresh && pose.stream == 1 && readable);
            CHECK(pose.floor == 101 && pose.seq == 1);
            break;
        case Kind::Beat:
            CHECK(host->connected() && EndpointTest::heard(*host) == step->ms);
            break;
        case Kind::Data:
            route = frame.stream == 5 ? example_route : pose_route;
            CHECK(host_routes[route].floor == read_le(frame.payload.data(), 8));
            CHECK(host_routes[route].counters.gaps == (step->key == "gap" ? 1u : 0u));
            if (frame.seq == 0xFFFFFFFF) {
                CHECK(!readable && pose.state == State::Closing);
            } else {
                CHECK(readable && host_routes[route].state == State::Fresh);
            }
            break;
        default:
            CHECK(false);
        }
    }

    void keep(Fault fault, WireError wire = WireError::None) {
        start_step();
        auto& receiver = step->packet->host ? *host : *device;
        const auto heard = EndpointTest::heard(receiver);
        const auto& route = host_routes[trace->precondition == "fixture" ? example_route : pose_route];
        const auto prior = route;
        const auto count = deliveries;
        const auto removed = withdrawals;
        const auto prior_session = receiver.session();
        const auto prior_slots = receiver.occupied();
        const auto result = inject(fault, wire);
        CHECK(EndpointTest::heard(receiver) == heard);
        CHECK(receiver.session() == prior_session && receiver.occupied() == prior_slots);
        CHECK(deliveries == count && withdrawals == removed);
        CHECK(route.seq == prior.seq && route.floor == prior.floor && route.last_time == prior.last_time);
        CHECK(route.state == prior.state && route.since == prior.since && route.cut == prior.cut);
        if (fault == Fault::Identity || !step->packet->host) {
            CHECK(!result.pending);
        }
    }

    void tick(State state, bool online = true, Fault fault = Fault::None) {
        start_step();
        const auto count = deliveries;
        if (step->key == "!tick") {
            inject(fault);
        } else {
            CHECK(step->key == "!query");
        }
        CHECK(deliveries == count && host->connected() == online);
        CHECK(host_routes[pose_route].state == state);
        CHECK(readable == (state == State::Fresh));
    }

    void transition(Fault first, Fault last, State state, bool online) {
        start_step();
        const auto count = deliveries;
        inject(first);
        CHECK(host->diagnostic().fault == last);
        CHECK(host->connected() == online && deliveries == count);
        CHECK(!readable && host_routes[pose_route].state == state);
    }

    void combined(std::initializer_list<WireError> errors, bool ends_in_b) {
        start_step();
        const auto& packet = *step->packet;
        const auto count = deliveries;
        size_t offset = 0;
        for (const auto error : errors) {
            const auto result = host->advance(step->ms, packet.bytes + offset, packet.size - offset);
            CHECK(result.fault == Fault::Wire && result.wire == error);
            CHECK(result.consumed > 0 && deliveries == count);
            CHECK(readable && host_routes[pose_route].floor == 101);
            offset += result.consumed;
        }
        const auto result = host->advance(step->ms, packet.bytes + offset, packet.size - offset);
        CHECK(result.consumed + offset == packet.size);
        CHECK(result.fault == (ends_in_b ? Fault::None : Fault::Body));
        CHECK(deliveries == count + ends_in_b);
        CHECK(host_routes[pose_route].floor == (ends_in_b ? 102u : 101u));
        CHECK(host_routes[pose_route].counters.gaps == 0 && readable);
    }

    void normal_steps(std::initializer_list<std::string_view> keys) {
        for (const auto key : keys) {
            CHECK(next < trace->size && trace->steps[next].key == key);
            normal();
        }
    }

    void execute() {
        while (next < trace->setup) {
            normal();
        }
        if (trace->precondition == "dataLimit") {
            host_routes[pose_route].seq = 0xFFFFFFFE;
        } else if (trace->precondition == "beatLimit") {
            EndpointTest::seed_beat(*host);
        }

        // Successful handshake, request, reply, data and heartbeat steps use
        // normal(). Faults and replays are injected at their recipient only.
        const auto id = trace->id;
        if (id == "T01") {
            keep(Fault::Identity);
        } else if (id == "T02") {
            normal();
            keep(Fault::None);
            combined({WireError::Cobs}, false);
            keep(Fault::Wire, WireError::CRC);
            normal_steps({"B", "!drop", "hello2", "select2", "ready2", "open3", "ok3"});
            keep(Fault::WrongSession);
            keep(Fault::WrongSession);
        } else if (id == "T03") {
            combined({WireError::CRC}, true);
        } else if (id == "T04") {
            keep(Fault::Duplicate);
            keep(Fault::OldSource);
            keep(Fault::OldTime);
            keep(Fault::Body);
            keep(Fault::Body);
            keep(Fault::Wire, WireError::Length);
            keep(Fault::Wire, WireError::Flags);
            keep(Fault::Wire, WireError::Version);
            keep(Fault::Wire, WireError::Kind);
            keep(Fault::Wire, WireError::Sequence);
            keep(Fault::Wire, WireError::Direction);
        } else if (id == "T05") {
            normal();
            keep(Fault::LateSeq);
            keep(Fault::Duplicate);
        } else if (id == "T06" || id == "T07") {
            keep(Fault::None);
            tick(State::Fresh);
            tick(State::Closing, true, Fault::Stale);
            if (id == "T06") {
                keep(Fault::Unexpected);
                normal_steps({"close1", "closed1", "open2", "ok2"});
                keep(Fault::AtCut);
            } else {
                tick(State::Closing);
                keep(Fault::Wire, WireError::Timeout);
            }
        } else if (id == "T08") {
            keep(Fault::Duplicate);
            transition(Fault::Stale, Fault::Unexpected, State::Closing, true);
            tick(State::Closing);
        } else if (id == "T09") {
            normal();
            keep(Fault::Duplicate);
            tick(State::Idle);
            transition(Fault::Offline, Fault::WrongSession, State::Idle, false);
        } else if (id == "T10") {
            for (int i = 0; i < 5; ++i) {
                keep(Fault::Unexpected);
            }
            keep(Fault::AtCut);
        } else if (id == "T11") {
            keep(Fault::WrongSession);
            keep(Fault::WrongSession);
            keep(Fault::WrongSession);
            keep(Fault::AtCut);
        } else if (id == "T12") {
            keep(Fault::WrongSession);
        } else if (id == "T13") {
            transition(Fault::Invalidated, Fault::Invalidated, State::Closing, true);
            keep(Fault::Unexpected);
        } else if (id == "T15") {
            normal();
            keep(Fault::Body);
            CHECK(readable && last_size == sizeof(body836));
            CHECK(std::memcmp(body836, last_body.data(), last_size) == 0);
        } else if (id == "T16") {
            combined({WireError::EncodedLimit, WireError::DecodedLimit, WireError::Cobs,
                      WireError::Short}, true);
        } else if (id == "T17") {
            normal_steps({"beatD1", "beatD2"});
            tick(State::Waiting);
            transition(Fault::FirstTimeout, Fault::Unexpected, State::Closing, true);
        } else if (id == "T18") {
            normal();
            keep(Fault::WrongOffer);
            normal();
            keep(Fault::WrongSession);
        } else if (id == "T20") {
            normal_steps({"open1", "beatD1", "beatD2"});
            CHECK(host_routes[pose_route].state == State::Opening);
            transition(Fault::ControlTimeout, Fault::WrongSession, State::Idle, false);
        } else if (id == "T21") {
            transition(Fault::Exhausted, Fault::Exhausted, State::Idle, false);
            keep(Fault::WrongSession);
        } else if (id == "T22") {
            normal();
            keep(Fault::Unexpected);
        } else if (id == "T23") {
            normal();
            tick(State::Fresh);
            tick(State::Closing, true, Fault::Stale);
            normal_steps({"close1", "closed1", "beatD2"});
            tick(State::Idle);
            tick(State::Idle, false, Fault::Offline);
        } else if (id == "T24") {
            normal_steps({"open1", "ok1", "A"});
            keep(Fault::Unexpected);
            keep(Fault::Unexpected);
        }

        // Includes the complete T14 and T19 success paths.
        while (next < trace->size) {
            normal();
        }
        CHECK(next == trace->size);
    }
};

} // namespace

int main() {
    size_t count = 0;
    for (const auto& item : traces) {
        trace = &item;
        step = item.steps;
        Run run;
        run.execute();
        count += run.next - item.setup;
        std::printf("%s passed (%zu steps)\n", item.id.data(), run.next - item.setup);
    }
    CHECK(count == 116);
    std::printf("T01-T24: %zu manual steps passed\n", count);
    return 0;
}

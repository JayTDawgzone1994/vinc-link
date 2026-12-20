#pragma once

#include "../fixtures.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace vinc::link {
struct EndpointTest {
    static void seed_stream(Endpoint& h, std::uint32_t id) {
        h.last_stream_ = id;
    }
};
}

namespace test {
using namespace vinc::link;
using namespace fixtures;
using std::size_t;
using std::uint8_t;
using std::uint64_t;
using namespace std::literals;

inline const char* label = "";
inline size_t step = 0;
inline uint64_t now = 0;

#define CHECK(expression) do { if (!(expression)) { \
    std::fprintf(stderr, "%s step %zu at %llu ms: %s:%d %s\n", label, step, \
        static_cast<unsigned long long>(now), __FILE__, __LINE__, #expression); std::abort(); \
} } while (false)

struct Packet {
    const char* name;
    const uint8_t* bytes;
    size_t size;
    const uint8_t* body;
    size_t length;
    bool device;
};

struct Step {
    uint64_t time;
    std::string_view action;
    const Packet* frame;
};

struct Case {
    const char* name;
    std::string_view mode;
    std::string_view pre;
    const Step* steps;
    size_t count;
};

#include "traces.hpp"

inline bool example(const uint8_t* data, size_t size, uint64_t&) {
#ifdef LINK_GENERATED
    return vinc_link::wire::UserExampleFrame::validate(data, size);
#else
    // This standalone fixture admits only the exact three positive bodies.
    for (const auto* p : {&trace::exampleData, &trace::healthy2, &trace::healthy3}) {
        if (p->length == size && std::equal(data, data + size, p->body)) {
            return true;
        }
    }
    return false;
#endif
}

struct Output {
    uint8_t bytes[wire_max_size]{};
    size_t length = 0;
    size_t quota = wire_max_size;
    static size_t write(void* user, const uint8_t* src, size_t size) {
        auto& out = *static_cast<Output*>(user);
        const auto accepted = std::min(size, out.quota);
        std::copy_n(src, accepted, out.bytes);
        out.length = accepted;
        return accepted;
    }
    Frame frame(bool from_device) const {
        Decoder decoder;
        bool done = false;
        Frame f{};
        for (size_t i = 0; i < length; ++i) {
            CHECK(decoder.feed(bytes[i], now, from_device, f, done) == WireError::None);
        }
        CHECK(done);
        return f;
    }
};

inline Output send(Endpoint& endpoint, size_t quota = wire_max_size) {
    Output out;
    out.quota = quota;
    const auto p = endpoint.advance(now, nullptr, 0, {&out, Output::write});
    CHECK(p.written == out.length);
    return out;
}

inline Progress receive(Endpoint& target, const Output& out) {
    auto p = target.advance(now, out.bytes, out.length);
    CHECK(p.consumed == out.length);
    return p;
}

inline Progress inject(Endpoint& target, const Frame& f) {
    Output out;
    CHECK(encode(f, out.bytes, sizeof out.bytes, out.length) == WireError::None);
    return receive(target, out);
}

struct Observation {
    size_t count = 0;
    size_t removed = 0;
    uint64_t source = 0;
    std::uint32_t stream = 0;
    uint8_t body[980]{};
};

struct Pair {
    static bool random(void* user, Session& session) {
        auto& self = *static_cast<Pair*>(user);
        for (auto& b : session) {
            b = ++self.seed;
        }
        return true;
    }
    static void deliver(void* user, const Delivery& value) {
        auto& self = *static_cast<Pair*>(user);
        auto& seen = self.seen[value.route];
        ++seen.count;
        seen.source = value.source_seq;
        seen.stream = value.stream;
        std::copy_n(value.body, value.size, seen.body);
    }
    static void withdraw(void* user, size_t i) {
        ++static_cast<Pair*>(user)->seen[i].removed;
    }

    uint8_t seed = 0;
    uint64_t offer = 0;
    Observation seen[3]{};
    std::array<Route, 3> hr{};
    std::array<Route, 3> dr{};
    static Route* setup(std::array<Route, 3>& routes, bool device) {
        routes[0].config = fast();
        routes[1].config = {"fixture/frame", frame_schema, 836, 750, 150, 50, example, false};
        routes[2].config = fast();
        routes[2].config.topic = "third";
        if (device) {
            routes[0].floor = 100;
            routes[0].publisher = 9;
            routes[1].publisher = 10;
            routes[2].publisher = 8;
        }
        return routes.data();
    }

    HostConfig hc{uid, 2, 2, this, random, deliver, withdraw};
    DeviceConfig dc{uid, 7, 2, 2, &offer};
    Endpoint h{hc, setup(hr, false), hr.size()};
    Endpoint d{dc, setup(dr, true), dr.size()};

    void pump() {
        for (unsigned n = 0; n < 30; ++n) {
            auto left = send(h);
            if (left.length) {
                receive(d, left);
            }
            auto right = send(d);
            if (right.length) {
                receive(h, right);
            }
            if (!left.length && !right.length) {
                return;
            }
        }
        CHECK(false);
    }

    void publish(const Packet& p, size_t i = 0) {
        const auto s = d.acquire(i, now);
        CHECK(d.complete(s, p.body, p.length));
    }

    void expect(const Packet& p, bool paired = true, size_t prefix = 0,
                size_t limit = wire_max_size, bool lost = false) {
        auto& source = p.device ? d : h;
        auto& target = p.device ? h : d;
        const auto out = send(source, limit);
        const auto count = std::min(p.size - prefix, limit);
        if (out.length != count || !std::equal(out.bytes, out.bytes + count, p.bytes + prefix)) {
            std::fprintf(stderr, "expected %s (%zu B), got %zu, diagnostics H=%d D=%d\n",
                         p.name, count, out.length, int(h.diagnostic().fault), int(d.diagnostic().fault));
            CHECK(false);
        }
        if (paired && !lost && out.length) {
            receive(target, out);
        }
    }

    void establish(std::string_view pre) {
        if (pre == "none") {
            return;
        }
        expect(trace::hello1);
        expect(trace::select1);
        expect(trace::ready1);
        CHECK(h.connected() && d.connected());
        if (pre == "up") {
            return;
        }
        h.demand(0, true);
        expect(trace::open1);
        expect(trace::ok1);
        if (pre == "wait1") {
            return;
        }
        publish(trace::A);
        expect(trace::A);
        if (pre == "freshA") {
            return;
        }
        publish(trace::B);
        expect(trace::B);
        CHECK(pre == "freshB");
    }
};
} // namespace test

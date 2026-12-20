#include "duplex.hpp"
#include <new>

namespace {
using namespace test;
using namespace trace;

std::size_t allocated = 0;

bool scalar(const uint8_t* bytes, size_t size, uint64_t&) {
    return size == 1 && *bytes < 128;
}

void generic(Pair& p, size_t i, unsigned first = 750, unsigned stale = 150, unsigned age = 50) {
    constexpr std::string_view names[]{"status/a", "status/b", "status/c"};
    const RouteConfig config{names[i], 31, 1, first, stale, age, scalar, false};
    // Configuration precedes the first handshake. Each route has a stable
    // descriptor and an independent lifetime in the test's caller storage.
    p.hr[i].config = config;
    p.dr[i].config = config;
    p.dr[i].floor = 0;
    p.h.demand(i, true);
}

void emit(Pair& p, size_t i) {
    constexpr uint8_t value = 42;
    CHECK(p.d.complete(p.d.acquire(i, now), &value, 1));
}

void advance_to(Pair& p, uint64_t end) {
    while (now < end) {
        ++now;
        p.pump();
    }
}

void slow() {
    Pair p;
    generic(p, 0, 1500, 1500, 100);
    p.pump();
    const auto stream = p.hr[0].stream;
    CHECK(stream == 1 && p.hr[0].cut == 0);
    for (auto at : {900u, 1900u}) {
        advance_to(p, at);
        emit(p, 0);
        p.pump();
        CHECK(p.hr[0].stream == stream);
    }
    CHECK(p.seen[0].count == 2 && !p.seen[0].removed);

    now = 0;
    Pair undersized;
    generic(undersized, 0);
    undersized.pump();
    for (auto at : {900u, 1900u}) {
        advance_to(undersized, at);
        const auto s = undersized.d.acquire(0, now);
        CHECK(s && undersized.h.occupied() == 0);
        advance_to(undersized, at + 100);
        CHECK(undersized.hr[0].cut == s.sequence && !undersized.seen[0].count);
    }
}

void environment() {
    Pair p;
    generic(p, 0, 12000, 15000, 500);
    p.pump();
    advance_to(p, 2000);
    generic(p, 1);
    p.pump();
    CHECK(p.h.occupied() == 2);
    advance_to(p, 2010);
    p.h.demand(1, false);
    p.pump();
    for (auto at : {9000u, 19000u}) {
        advance_to(p, at);
        emit(p, 0);
        p.pump();
        CHECK(p.h.connected() && p.h.occupied() == 1 && p.hr[0].stream == 1);
    }
    CHECK(p.seen[0].count == 2);
}

void silence() {
    Pair p;
    generic(p, 0);
    generic(p, 1);
    p.pump();
    emit(p, 0);
    for (unsigned i = 0; i <= 300; i += 50) {
        if (i == 150) {
            advance_to(p, 149);
            CHECK(p.hr[0].state == State::Fresh);
        }
        advance_to(p, i);
        emit(p, 1);
        p.pump();
        if (i >= 150) {
            CHECK(p.hr[0].state == State::Waiting && p.hr[0].stream == 3);
        }
    }
    CHECK(p.seen[0].removed == 1 && p.seen[1].count == 7 && p.hr[1].stream == 2);
}

void repeated() {
    Pair p;
    generic(p, 0);
    p.pump();
    emit(p, 0);
    p.pump();
    advance_to(p, 100);
    emit(p, 0);
    auto frame = send(p.d).frame(true);
    CHECK(inject(p.h, frame).fault == Fault::None);
    advance_to(p, 200);
    ++frame.seq;
    CHECK(inject(p.h, frame).fault == Fault::OldSource);
    CHECK(p.seen[0].count == 2);
    advance_to(p, 249);
    CHECK(p.hr[0].state == State::Fresh);
    advance_to(p, 250);
    CHECK(p.seen[0].removed == 1);
}

void mixed() {
    Pair p;
    generic(p, 0);
    generic(p, 1, 1500, 1500, 100);
    p.pump();
    for (now = 1; now <= 3500; ++now) {
        if (now % 50 == 0) {
            emit(p, 0);
        }
        if (now == 900 || now == 1900) {
            emit(p, 1);
        }
        p.pump();
        if (now == 3399) {
            CHECK(p.hr[1].state == State::Fresh && p.hr[1].stream == 2);
        }
        if (now == 3400) {
            CHECK(p.seen[1].removed == 1);
        }
    }
    CHECK(p.seen[0].count == 70 && p.hr[0].stream == 1 && p.seen[1].count == 2);
}

void revoke_opening() {
    for (unsigned mode = 0; mode != 4; ++mode) {
        now = 0;
        Pair p;
        p.establish("up");
        p.h.demand(0, true);
        if (mode == 3) {
            CHECK(!send(p.h, 0).length);
        } else {
            p.expect(open1, false);
        }
        now = 10;
        p.h.demand(0, true, false);
        if (mode == 3) {
            CHECK(!p.h.occupied() && !send(p.h).length);
            continue;
        }
        if (mode == 2) {
            now = 500;
            receive(p.h, send(p.d));
            now = 750;
            CHECK(p.h.advance(now).fault == Fault::ControlTimeout && !p.h.connected());
            continue;
        }
        now = 20;
        if (mode == 1) {
            Frame refuse{};
            refuse.session = p.h.session();
            refuse.stream = 1;
            refuse.kind = Kind::Refuse;
            refuse.size = 11;
            refuse.payload[0] = 1;
            CHECK(inject(p.h, refuse).fault == Fault::Refused);
            CHECK(!p.h.occupied() && !send(p.h).length);
            continue;
        }

        p.h.advance(now, ok1.bytes, ok1.size);
        p.expect(close1, false);
        now = 21;
        p.h.advance(now, A.bytes, A.size);
        CHECK(!p.seen[0].count && p.h.occupied() == 1 && !send(p.h).length);
        now = 22;
        p.h.advance(now, closed1.bytes, closed1.size);
        CHECK(!p.h.occupied() && !send(p.h).length);
    }
}

void reauthorize() {
    for (bool rollback : {false, true}) {
        now = 0;
        Pair p;
        p.establish("freshA");
        now = 10;
        p.h.demand(0, true, false);
        p.expect(close1, false);
        now = 11;
        p.h.demand(0, true);
        CHECK(!send(p.h).length);
        now = 12;
        p.h.advance(now, B.bytes, B.size);
        CHECK(p.seen[0].count == 1 && !send(p.h).length);
        now = 20;
        p.h.advance(now, closed1.bytes, closed1.size);
        p.expect(open2, false);
        const auto& ack = rollback ? rollback2 : ok2;
        p.h.advance(now, ack.bytes, ack.size);
        if (rollback) {
            CHECK(p.hr[0].floor == 101 && p.hr[0].state == State::Closing);
            continue;
        }
        p.h.advance(now, B.bytes, B.size);
        const auto& at_cut = oldSample2;
        CHECK(p.h.advance(now, at_cut.bytes, at_cut.size).fault == Fault::AtCut);
        p.h.advance(now, C2.bytes, C2.size);
        CHECK(p.seen[0].count == 2 && p.seen[0].source == 103 && p.seen[0].removed == 1);
    }
}

void boundary() {
    Pair p;
    p.establish("freshA");
    const auto held = p.seen[0];
    p.h.demand(0, true, false);
    p.h.demand(0, true);
    p.h.advance(now, B.bytes, B.size);
    CHECK(p.seen[0].removed == 1 && p.seen[0].count == 1);
    p.pump();
    CHECK(held.stream != p.hr[0].stream && held.source == 101 && held.body[0] == 1);
}

void age() {
    for (auto mode : {0, 1, 2}) {
        now = 0;
        Pair p;
        generic(p, 0, 1500, 1500, 100);
        p.pump();
        emit(p, 0);
        now = mode == 1 ? 100 : 99;
        auto out = send(p.d, mode == 2 ? 1 : wire_max_size);
        if (mode == 1) {
            CHECK(!out.length && !p.dr[0].seq && p.dr[0].counters.discarded == 1);
            now = 101;
            emit(p, 0);
            out = send(p.d);
            CHECK(out.frame(true).seq == 1);
        }
        receive(p.h, out);
        if (mode == 2) {
            now = 101;
            receive(p.h, send(p.d));
        }
        CHECK(p.seen[0].count == 1 && p.dr[0].seq == 1);
    }
}

struct Tick32 {
    std::uint32_t last = 0xfffffff0u;
    uint64_t extended = last;
    uint64_t at(std::uint32_t elapsed) {
        const std::uint32_t raw = 0xfffffff0u + elapsed;
        extended += static_cast<std::uint32_t>(raw - last);
        last = raw;
        return extended;
    }
};

void wrap() {
    Tick32 clock;
    Pair p;
    now = clock.at(0);
    generic(p, 0);
    generic(p, 1, 1500, 1500, 100);
    p.pump();
    emit(p, 0);
    p.pump();
    emit(p, 0);
    now = clock.at(16);
    CHECK(!clock.last && now == (uint64_t{1} << 32));
    now = clock.at(49);
    CHECK(!send(p.d, 0).length && p.dr[0].pending);
    now = clock.at(50);
    CHECK(!send(p.d).length && !p.dr[0].pending);
    now = clock.at(149);
    p.pump();
    CHECK(p.hr[0].state == State::Fresh);
    now = clock.at(150);
    p.pump();
    CHECK(p.seen[0].removed == 1);
    p.h.demand(0, false);
    for (unsigned offset = 250; offset <= 1250; offset += 250) {
        now = clock.at(offset);
        p.pump();
    }
    now = clock.at(1499);
    p.pump();
    CHECK(p.hr[1].stream == 2);
    now = clock.at(1500);
    CHECK(p.h.advance(now).fault == Fault::FirstTimeout);
    p.pump();
    CHECK(!p.h.occupied());
}

void crossed() {
    for (bool started : {false, true}) {
        now = 0;
        Pair p;
        p.establish("freshA");
        p.d.invalidate(0);
        p.h.demand(0, false);
        const auto prefix = send(p.d, started ? 12 : 0);
        receive(p.h, prefix);
        p.expect(close1);
        if (started) {
            p.expect(invalid1, true, 12);
        }
        CHECK(p.d.occupied() == 1);
        p.expect(closed1);
        CHECK(!send(p.d).length && !p.d.occupied() && !p.h.occupied());
        CHECK(!send(p.h).length && p.seen[0].removed == 1);
    }
}

void fairness() {
    Pair p;
    generic(p, 0);
    generic(p, 1);
    p.pump();
    emit(p, 0);
    emit(p, 1);
    p.pump();
    now = 10;
    generic(p, 2);
    p.pump();
    CHECK(p.hr[2].state == State::Idle);
    for (const auto time : {50u, 100u, 150u}) {
        now = time;
        emit(p, 1);
        receive(p.h, send(p.d));
    }
    p.expect(close1);
    p.expect(closed1, true, 0, 12);
    now = 159;
    CHECK(p.h.occupied() == 2 && p.d.occupied() == 2 && !send(p.h).length);
    now = 160;
    p.expect(closed1, true, 12);
    p.pump();
    CHECK(p.hr[2].stream == 3 && !p.hr[0].stream);
    emit(p, 2);
    p.pump();
    CHECK(p.seen[2].count == 1);
    p.h.demand(2, false);
    p.pump();
    CHECK(p.hr[0].stream == 4);
    for (now = 200; now <= 300; now += 50) {
        emit(p, 1);
        p.pump();
    }
    CHECK(p.seen[1].count == 7 && p.hr[1].stream == 2);

    // Bypass the host scheduler on purpose to exercise device-side full admission.
    Frame open{};
    open.kind = Kind::Open;
    open.session = p.h.session();
    open.stream = 5;
    open.size = 19;
    open.payload[0] = 31;
    open.payload[8] = 1;
    open.payload[10] = 8;
    std::copy_n("status/c", 8, open.payload.begin() + 11);
    inject(p.d, open);
    const auto rejected = send(p.d).frame(true);
    CHECK(rejected.kind == Kind::Refuse && rejected.payload[0] == 5 && p.d.occupied() == 2);
}

void no_borrow() {
    for (bool reset : {false, true}) {
        now = 0;
        Pair p;
        p.establish("freshA");
        p.publish(B);
        // This deliberately bad driver copies a candidate and would start
        // it later. Its staging generation must be fenced independently.
        struct Adapter {
            Output staged;
            bool armed = false;
            static size_t refuse(void* user, const uint8_t* bytes, size_t count) {
                auto& self = *static_cast<Adapter*>(user);
                self.staged.length = count;
                std::copy_n(bytes, count, self.staged.bytes);
                self.armed = true;
                return 0;
            }
        } adapter;
        now = 49;
        p.d.advance(now, nullptr, 0, {&adapter, Adapter::refuse});
        CHECK(adapter.armed && adapter.staged.length == B.size && p.dr[0].seq == 1);
        now = 50;
        p.d.advance(now);
        CHECK(!p.dr[0].pending && p.dr[0].seq == 1);
        adapter.armed = false;
        if (reset) {
            p.d.disconnect();
            p.h.disconnect();
            now = 51;
            p.pump();
            CHECK(p.h.connected() && p.hr[0].stream == 1 && p.hr[0].seq == 0);
        } else {
            now = 51;
            p.publish(skipB);
        }
        now = 52;
        CHECK(!adapter.armed && std::equal(B.bytes, B.bytes + B.size, adapter.staged.bytes));
        if (!reset) {
            p.expect(skipB);
            CHECK(p.hr[0].seq == 2 && p.seen[0].source == 103);
        }
    }
}

void segments() {
    for (unsigned mode = 0; mode < 6; ++mode) {
        Pair p;
        now = 0;
        p.establish("freshA");
        p.publish(B);
        if (!mode) {
            size_t offset = 0;
            for (size_t quota : {0, 1, 0, 7, 12, 0, 39}) {
                p.expect(B, true, offset, quota);
                offset += quota;
            }
            CHECK(p.seen[0].count == 2);
        } else if (mode == 1) {
            p.expect(B, true, 0, 12);
            p.h.disconnect();
            p.d.disconnect();
            p.expect(hello2);
            CHECK(!p.d.remaining() && p.seen[0].count == 1);
        } else if (mode == 2 || mode == 3) {
            now = mode == 2 ? 49 : 50;
            CHECK((send(p.d).length != 0) == (mode == 2));
        } else if (mode == 4) {
            now = 100;
            p.h.advance(now, B.bytes, 13);
            now = 299;
            p.h.advance(now, B.bytes + 13, 18);
            now = 300;
            CHECK(p.h.advance(now, B.bytes + 31, 28).wire == WireError::Timeout);
            CHECK(p.seen[0].count == 1);
        } else {
            p.expect(B, true, 0, 12);
            now = 199;
            CHECK(!send(p.d, 0).length && p.d.remaining() == 47);
            now = 200;
            CHECK(p.d.advance(now).fault == Fault::TxTimeout && !p.d.connected());
        }
    }
}

void restart() {
    Pair p;
    p.establish("freshA");
    p.publish(B);
    CHECK(p.dr[0].pending);
    p.h.disconnect();
    p.h.demand(0, false);
    p.d.~Endpoint();
    new (&p.d) Endpoint(p.dc, p.dr.data(), p.dr.size());
    p.pump();
    CHECK(p.d.connected() && p.offer == 2 && !p.d.occupied());
    CHECK(p.dr[0].state == State::Idle && !p.dr[0].pending && !p.dr[0].stream);
    CHECK(!send(p.d).length && p.hr[0].floor == 101);
    p.h.demand(0, true);
    p.pump();
    CHECK(p.hr[0].cut == 102 && p.dr[0].floor == 102 && !send(p.d).length);
    p.publish(C);
    p.expect(C);
    CHECK(p.seen[0].count == 2);
}

void control_progress() {
    for (const auto delay : {0u, 249u}) {
        now = 0;
        Pair p;
        p.establish("freshA");
        const auto s = p.d.acquire(0, delay);
        if (delay) {
            CHECK(!p.d.acquire(0, delay - 1));
        }
        CHECK(p.d.invalidate(s));
        for (const auto t : {250u, 500u}) {
            now = t;
            receive(p.d, send(p.h));
            receive(p.h, send(p.d));
            CHECK(p.d.connected());
        }
        if (!delay) {
            now = 749;
            const auto prefix = send(p.d, 1);
            CHECK(prefix.length == 1);
            now = 750;
            p.expect(invalid1, false, 1);
            CHECK(p.d.connected());
        } else {
            now = 750;
            CHECK(send(p.d).frame(true).kind == Kind::Beat);
            now = 998;
            CHECK(!send(p.d, 0).length && p.d.connected());
            now = 999;
            CHECK(p.d.advance(now).fault == Fault::ControlTimeout && !p.d.connected());
        }
    }
}

void pressure() {
    Pair p;
    p.establish("up");
    p.h.demand(0, true);
    p.h.demand(1, true);
    p.pump();
    for (now = 1; now <= 1200; ++now) {
        p.publish(exampleData, 1);
        p.pump();
        if (now % 100 == 0) {
            p.h.demand(2, (now % 200) != 0);
        }
    }
    CHECK(p.h.connected() && p.d.connected());
    CHECK(p.seen[1].count == 1200 && p.seen[1].stream == 2);
    CHECK(p.hr[0].stream > 2 && p.h.occupied() == 2);
}

void settings() {
    Pair p;
    Route routes[2]{};
    routes[0].config = fast();
    routes[0].config.first_ms = 0;
    routes[1].config = fast();
    routes[1].config.topic = "second";
    Endpoint h{p.hc, routes, 2};
    CHECK(h.diagnostic().fault == Fault::Configuration && !routes[0].enabled && routes[1].enabled);
    routes[0].config.age_ms = 0;
    Endpoint d{p.dc, routes, 2};
    CHECK(!routes[0].enabled && routes[1].enabled);
}
} // namespace

void* operator new(std::size_t size) {
    ++allocated;
    if (auto* address = std::malloc(size)) {
        return address;
    }
    std::abort();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main() {
    const auto before = allocated;
    void (*checks[])() = {slow, environment, silence, repeated, mixed, revoke_opening, reauthorize,
                         boundary, age, wrap, crossed, fairness, no_borrow, segments, settings,
                         restart, control_progress, pressure};
    for (auto run : checks) {
        now = 0;
        ++step;
        label = "G case / segments / settings";
        run();
    }
    CHECK(allocated == before);
    std::printf("G1-G13 + segmentation + invalid settings, no new/new[]; Endpoint %zu, Route %zu B\n",
                sizeof(Endpoint), sizeof(Route));
}

#include "duplex.hpp"
#include <new>

namespace {
using namespace test;
using namespace trace;

void event(Pair& p, std::string_view id, Sample& pending) {
    if (id == "R1b") {
        p.publish(C);
    } else if (id == "R1c") {
        p.d.~Endpoint();
        new (&p.d) Endpoint(p.dc, p.dr.data(), p.dr.size());
    } else if (id.substr(0, 2) == "R2") {
        if (now == 200) {
            // Failed reader query. No demand update reaches the endpoint.
            CHECK(p.hr[0].wanted && p.hr[0].state == State::Idle);
        } else {
            p.h.demand(0, false);
        }
    } else if (id.substr(0, 2) == "R3") {
        p.h.demand(0, now == 4);
    } else if (id.substr(0, 2) == "R4") {
        if (now == 1) {
            pending = p.d.acquire(0, now);
            CHECK(pending.sequence == 101);
        } else if (now == 3 && id == "R4b") {
            p.d.invalidate(0, 2);
        } else if (now == 3 || now == 255) {
            CHECK(!p.d.complete(pending, A.body, A.length));
            CHECK(!p.d.invalidate(pending));
        } else if (now == 51) {
            p.publish(afterCut);
        } else if (now == 200) {
            CHECK(p.d.replace_source(0, 11));
        } else {
            p.publish(new3);
        }
    } else if (id.substr(0, 2) == "R6") {
        if (now == 20) {
            p.publish(dataMax);
        } else if (now == 70 || now == 151) {
            p.publish(new6);
        } else if (now == 1) {
            p.publish(exampleData, 1);
        } else if (now == 110) {
            p.publish(healthy2, 1);
        } else {
            p.publish(healthy3, 1);
        }
    } else if (now == 0) {
        p.publish(B);
    } else if (now == 11) {
        p.d.invalidate(0);
    } else if (now == 50) {
        CHECK(!send(p.d).length && p.dr[0].seq == 1);
    } else {
        p.publish(skipB);
    }
}

void scripted_heartbeat(Pair& p, std::string_view id) {
    if (id == "R4b" && now == 250) {
        CHECK(send(p.d).frame(true).kind == Kind::Beat);
    }
    if (id.substr(0, 2) == "R2" && now && now % 250 == 0) {
        Frame beat{};
        beat.kind = Kind::Beat;
        beat.seq = static_cast<std::uint32_t>(now / 250);
        beat.session = p.h.session();
        CHECK(inject(p.h, beat).fault == Fault::None);
        CHECK(send(p.h).frame(false).kind == Kind::Beat);
    }
}

void quiet(Pair& p, std::string_view id, std::string_view mode) {
    if (mode != "D") {
        CHECK(!send(p.h).length);
    }
    if (mode != "H") {
        const bool blocked = id == "R7a" || (id == "R7b" && now <= 11);
        CHECK(!send(p.d, blocked ? 0 : wire_max_size).length);
    }
}

void run(const Case& scenario) {
    label = scenario.name;
    const std::string_view id = label;
    now = 0;
    step = 0;
    Pair p;
    p.establish(scenario.pre);
    Sample pending{};
    if (id == "R1b") {
        p.h.demand(0, true);
        p.dr[0].floor = 102;
    }
    if (id.substr(0, 2) == "R3") {
        p.h.demand(0, true);
    }
    if (id.substr(0, 2) == "R6") {
        EndpointTest::seed_stream(p.h, 4);
        p.hr[0].seq = UINT32_MAX - 1;
        p.dr[0].seq = UINT32_MAX - 1;
        p.h.demand(1, true);
    }

    for (; step < scenario.count; ++step) {
        const auto& s = scenario.steps[step];
        while (now + 1 < s.time) {
            ++now;
            scripted_heartbeat(p, id);
            quiet(p, id, scenario.mode);
        }
        now = s.time;
        if (!step || scenario.steps[step - 1].time != now) {
            scripted_heartbeat(p, id);
        }
        const auto* f = s.frame;
        if (scenario.mode != "D") {
            p.h.advance(now);
        }
        if (scenario.mode != "H") {
            p.d.advance(now);
        }

        if (s.action == "event") {
            event(p, id, pending);
        } else if (s.action == "rx") {
            if (id == "R5c" && now == 3) {
                p.dr[0].floor = 102;
            }
            auto& endpoint = f->device ? p.h : p.d;
            const auto result = endpoint.advance(now, f->bytes, f->size);
            CHECK(result.consumed == f->size);
            if (f == &maxCorrupt) {
                CHECK(result.wire == WireError::CRC);
                CHECK(p.hr[0].floor == 102);
            }
            if (f == &earlierTime) {
                CHECK(result.fault == Fault::OldTime && p.seen[0].count == 1);
            }
            if (f == &firstZero) {
                CHECK(p.seen[0].count == 1 && p.hr[0].last_time == 0);
            }
        } else if (s.action == "tick") {
            quiet(p, id, scenario.mode);
            if (id == "R6b") {
                CHECK(p.hr[0].state == State::Fresh);
            }
        } else {
            const auto prefix = s.action == "finish" ? 12u : 0u;
            size_t limit = wire_max_size;
            if (s.action == "short") {
                limit = id == "R7a" ? 0 : 12;
            }
            p.expect(*f, scenario.mode == "pair", prefix, limit, s.action == "lost");
        }
    }

    if (id == "R1a" || id == "R1c") {
        CHECK(p.d.connected() && p.offer == 2);
    } else if (id == "R1b" || id == "R2a") {
        CHECK(p.seen[0].count == (id == "R1b" ? 1u : 2u));
        CHECK(p.hr[0].floor == (id == "R1b" ? 103u : 1u));
    } else if (id == "R1d") {
        CHECK(!p.h.connected() && p.h.session()[0] == 17);
    } else if (id == "R2b" || id == "R2c") {
        CHECK(p.h.connected() && p.h.occupied() == (id == "R2c" ? 1u : 0u));
    } else if (id == "R3a" || id == "R3b") {
        CHECK(p.h.occupied() == 0 && p.seen[0].count == 0);
        CHECK(id == "R3a" ? p.hr[0].floor == 102 : p.hr[0].publisher == 11);
    } else if (id == "R5b") {
        CHECK(!p.d.connected() && p.d.occupied() == 0 && !p.d.remaining());
        CHECK(p.d.diagnostic().fault == Fault::Protocol);
    } else if (id.substr(0, 2) == "R6") {
        CHECK(p.seen[1].count == 3 && !p.seen[1].removed);
        CHECK(p.seen[0].count == (id == "R6a" ? 4u : 3u));
        CHECK(p.hr[0].floor == 104 && p.h.occupied() == 2 && p.d.occupied() == 2);
    } else if (id == "R7b") {
        CHECK(p.seen[0].count == 2 && p.seen[0].removed == 1);
        while (++now < 262) {
            if (now == 250) {
                p.pump();
            }
            CHECK(!send(p.h).length && p.h.occupied() == 0);
        }
    } else if (id == "R7c" || id == "R7d") {
        CHECK(p.seen[0].count == 2 && p.hr[0].last_time == 50001);
    } else {
        CHECK(p.d.connected() && p.d.occupied() == 1);
        CHECK(!send(p.d).length);
    }
}
} // namespace

int main() {
    std::size_t steps = 0;
    for (const auto& scenario : test::trace::cases) {
        run(scenario);
        steps += scenario.count;
    }
    CHECK(steps == 185);
    std::printf("20 recovery cases, %zu ordered steps, wire output matched\n", steps);
}

#include "detail.hpp"

namespace vinc::link {
using namespace detail;

void Endpoint::hello(const Frame& f) {
    if (phase_ != Phase::Idle) {
        note(Fault::Unexpected);
        return;
    }

    const auto boot = read(f, 12, 8);
    const auto candidate = read(f, 20, 8);
    if (!boot || h_.uid == Uid{} || !std::equal(h_.uid.begin(), h_.uid.end(), f.payload.begin()) ||
        f.payload[28] != h_.source || f.payload[29] != h_.source) {
        note(Fault::Identity);
        return;
    }
    if ((boot_ == boot && candidate <= offer_) ||
        (confirmed_boot_ == boot && candidate <= confirmed_offer_)) {
        note(Fault::WrongOffer);
        return;
    }

    Session next{};
    if (!h_.random(h_.user, next) || next == Session{} || next == previous_) {
        note(Fault::Entropy);
        return;
    }

    session_ = next;
    boot_ = boot;
    offer_ = candidate;
    if (confirmed_boot_ == boot) {
        confirmed_offer_ = candidate;
    }
    slots_ = std::min(h_.slots, static_cast<std::uint16_t>(read(f, 34, 2)));
    phase_ = Phase::Selecting;
    queue(Kind::Select);
}

void Endpoint::retire(std::size_t index, bool cooldown) {
    auto& r = routes_[index];
    const bool withdraw = r.state == State::Fresh;
    r.state = State::Retiring;
    r.cooldown = cooldown;
    if (withdraw) {
        h_.withdraw(h_.user, index);
    }
}

void Endpoint::demand(std::size_t index, bool wanted, bool authorized) {
    if (!host_ || index >= count_ || phase_ == Phase::Disabled) {
        return;
    }

    auto& r = routes_[index];
    r.wanted = wanted;
    r.authorized = authorized;
    if (wanted && authorized) {
        return;
    }

    if (r.state == State::Opening) {
        // With synchronous writes there is nothing to cancel before byte 1.
        if (!control_.sent && !(offset_ && sending_ == Kind::Open)) {
            release(r);
            control_ = {};
        } else {
            r.revoked = true;
        }
    } else if (r.state == State::Fresh || r.state == State::Waiting) {
        retire(index, false);
    }
}

void Endpoint::configuration_changed(std::size_t index) {
    if (host_ && index < count_ && routes_[index].state == State::Idle) {
        routes_[index].refused = 0;
    }
}

void Endpoint::schedule() {
    for (std::size_t n = 0; n < count_; ++n) {
        const auto i = (cursor_ + n) % count_;
        auto& r = routes_[i];
        if (r.state == State::Retiring) {
            r.state = State::Closing;
            queue(Kind::Close, r.stream, i);
            return;
        }
    }
    if (occupied_ >= slots_) {
        return;
    }

    for (std::size_t n = 0; n < count_; ++n) {
        const auto i = (cursor_ + n) % count_;
        auto& r = routes_[i];
        if (!r.enabled || !r.wanted || !r.authorized || r.state != State::Idle ||
            r.refused == 2 || r.refused == 3 || now_ < r.retry_at) {
            continue;
        }
        if (last_stream_ == last32) {
            reset(Fault::Exhausted);
            return;
        }

        ++occupied_;
        r.state = State::Opening;
        r.stream = ++last_stream_;
        cursor_ = (i + 1) % count_;
        queue(Kind::Open, r.stream, i);
        return;
    }
}

void Endpoint::host_receive(const Frame& f) {
    if (f.kind == Kind::Opened || f.kind == Kind::Refuse || f.kind == Kind::Closed) {
        answer(f);
        return;
    }

    const auto i = lookup(f.stream);
    if (i == count_ || (routes_[i].state != State::Waiting && routes_[i].state != State::Fresh)) {
        note(Fault::Unexpected, f.stream);
        return;
    }
    if (f.kind == Kind::Invalid) {
        heard_ = now_;
        note(Fault::Invalidated, f.stream, WireError::None, f.payload[0]);
        retire(i, true);
    } else if (f.kind == Kind::Data) {
        accept_data(f, i);
    }
}

void Endpoint::answer(const Frame& f) {
    const bool closing = f.kind == Kind::Closed;
    if (!control_.busy || !control_.sent || control_.stream != f.stream ||
        control_.kind != (closing ? Kind::Close : Kind::Open)) {
        note(Fault::Unexpected, f.stream);
        return;
    }

    const auto i = control_.route;
    auto& r = routes_[i];
    if (closing) {
        if (r.cooldown) {
            r.retry_at = std::max(r.retry_at, deadline(now_, period));
        }
        release(r);
    } else if (f.kind == Kind::Refuse) {
        const auto reason = f.payload[0];
        const auto actual = read(f, 1, 8);
        const auto required = read(f, 9, 2);
        if ((reason == 2 && actual == r.config.schema) ||
            (reason == 3 && (actual != r.config.schema || required <= r.config.max_body))) {
            note(Fault::Protocol, f.stream);
            return;
        }

        r.refused = reason;
        if (reason != 2 && reason != 3) {
            const auto delay = period << r.backoff;
            r.retry_at = std::max(r.retry_at, deadline(now_, delay));
            if (r.backoff < 3) {
                ++r.backoff;
            }
        }
        note(Fault::Refused, f.stream, WireError::None, reason);
        release(r);
    } else {
        const auto publisher = static_cast<std::uint32_t>(read(f, 8, 4));
        const auto cut = read(f, 12, 8);
        const auto limit = read(f, 20, 2);
        if (read(f, 0, 8) != r.config.schema || limit > r.config.max_body) {
            note(Fault::Protocol, f.stream);
            return;
        }

        // A stale OPENED still proves that a remote slot exists. Close it
        // without changing either the source floor or the idle deadline.
        if (publisher < r.publisher || (publisher == r.publisher && cut < r.floor)) {
            note(publisher < r.publisher ? Fault::OldPublisher : Fault::OldSource, f.stream);
            retire(i, true);
            control_ = {};
            return;
        }

        if (publisher != r.publisher) {
            r.timed_sample = false;
        }
        r.publisher = publisher;
        r.floor = cut;
        r.cut = cut;
        r.body_limit = static_cast<std::uint16_t>(limit);
        r.since = now_;
        r.state = State::Waiting;
        if (r.revoked || !r.authorized || !r.wanted) {
            retire(i, false);
        }
    }

    control_ = {};
    heard_ = now_;
}

void Endpoint::accept_data(const Frame& f, std::size_t i) {
    auto& r = routes_[i];
    const auto source = read(f, 0, 8);
    const auto length = static_cast<std::size_t>(f.size - 8);
    const auto* body = f.payload.data() + 8;
    std::uint64_t time = 0;
    Fault error = Fault::None;
    if (f.seq <= r.seq) {
        error = f.seq == r.seq ? Fault::Duplicate : Fault::LateSeq;
    } else if (source <= r.cut) {
        error = Fault::AtCut;
    } else if (source <= r.floor) {
        error = Fault::OldSource;
    } else if (length > r.body_limit || !r.config.validate(body, length, time)) {
        error = Fault::Body;
    } else if (r.config.timed && r.timed_sample && time <= r.last_time) {
        error = Fault::OldTime;
    }
    if (error != Fault::None) {
        ++r.counters.rejected;
        note(error, r.stream);
        return;
    }

    r.counters.gaps += f.seq - r.seq - 1;
    ++r.counters.delivered;
    r.seq = f.seq;
    r.floor = source;
    r.timed_sample = r.config.timed;
    r.last_time = time;
    r.since = now_;
    r.refused = 0;
    r.backoff = 0;
    r.retry_at = 0;
    r.state = State::Fresh;
    heard_ = now_;
    h_.deliver(h_.user, {i, h_.uid, boot_, session_, f.stream, r.publisher, source, now_, body, length});
    if (r.seq == last32) {
        retire(i, false);
    }
}

} // namespace vinc::link

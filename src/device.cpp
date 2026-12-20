#include "detail.hpp"

namespace vinc::link {
using namespace detail;

void Endpoint::offer() {
    if (!offer_ || (announcements_ && now_ - announced_ >= timeout)) {
        if (*d_.last_offer == last64) {
            phase_ = Phase::Disabled;
            note(Fault::Exhausted);
            return;
        }

        offer_ = ++*d_.last_offer;
        announcements_ = 0;
        queue(Kind::Hello);
    } else if (!control_.busy && now_ - announced_ >= period * announcements_) {
        queue(Kind::Hello);
    }
}

void Endpoint::device_receive(const Frame& f) {
    if (f.kind == Kind::Select) {
        if (phase_ != Phase::Idle || !announcements_ || !boot_ || d_.uid == Uid{} ||
            !std::equal(d_.uid.begin(), d_.uid.end(), f.payload.begin()) ||
            read(f, 12, 8) != boot_ || read(f, 20, 8) != offer_ || f.session == previous_) {
            note(Fault::WrongOffer);
            return;
        }

        session_ = f.session;
        peer_raw_ = static_cast<std::uint16_t>(read(f, 30, 2));
        phase_ = Phase::Confirming;
        queue(Kind::Ready);
        return;
    }

    if (f.kind == Kind::Open) {
        if (f.stream <= last_stream_ || read(f, 8, 2) + 44 > peer_raw_) {
            note(Fault::Unexpected, f.stream);
            return;
        }
        if (control_.busy) {
            reset(Fault::Protocol);
            return;
        }

        last_stream_ = f.stream;
        request(f);
        heard_ = now_;
        return;
    }

    const auto i = lookup(f.stream);
    if (i == count_ || routes_[i].state == State::Closing) {
        note(Fault::Unexpected, f.stream);
        return;
    }
    if (control_.busy) {
        reset(Fault::Protocol);
        return;
    }

    auto& r = routes_[i];
    r.state = State::Closing;
    r.pending = false;
    r.invalid = 0;
    heard_ = now_;
    queue(Kind::Closed, f.stream, i);
}

void Endpoint::request(const Frame& f) {
    std::size_t i = 0;
    for (; i < count_; ++i) {
        const auto topic = routes_[i].config.topic;
        if (topic.size() == f.payload[10] &&
            std::equal(topic.begin(), topic.end(), f.payload.begin() + 11)) {
            break;
        }
    }

    queue(Kind::Refuse, f.stream, i);
    if (i == count_ || !routes_[i].enabled || !routes_[i].authorized || !routes_[i].publisher) {
        control_.reason = 1;
        return;
    }

    auto& r = routes_[i];
    if (read(f, 0, 8) != r.config.schema || read(f, 8, 2) < r.config.max_body) {
        control_.reason = read(f, 0, 8) != r.config.schema ? 2 : 3;
        control_.schema = r.config.schema;
        control_.capacity = r.config.max_body;
    } else if (r.state != State::Idle) {
        control_.reason = 4;
    } else if (occupied_ >= d_.slots) {
        control_.reason = 5;
    } else {
        ++occupied_;
        r.state = State::Opening;
        r.stream = f.stream;
        r.cut = r.floor;
        control_.kind = Kind::Opened;
        control_.publisher = r.publisher;
        control_.cut = r.cut;
        control_.capacity = r.config.max_body;
        control_.schema = r.config.schema;
    }
}

Sample Endpoint::acquire(std::size_t index, std::uint64_t now_ms) {
    if (host_ || index >= count_ || phase_ == Phase::Disabled || now_ms < now_) {
        return {};
    }
    now_ = now_ms;
    auto& r = routes_[index];
    if (!r.publisher || !r.enabled || r.floor == last64 || !r.validity) {
        note(Fault::Exhausted, r.stream);
        return {};
    }

    ++r.floor;
    return {index, r.publisher, r.floor, now_ms, r.validity};
}

bool Endpoint::complete(Sample s, const std::uint8_t* body, std::size_t size) {
    if (host_ || !s || s.route >= count_ || phase_ == Phase::Disabled) {
        return false;
    }

    auto& r = routes_[s.route];
    if (!r.enabled || !r.authorized || r.publisher != s.publisher || r.validity != s.validity ||
        s.sequence <= r.completed || s.sequence > r.floor || s.sequence <= r.cut ||
        (r.state != State::Opening && r.state != State::Waiting && r.state != State::Fresh)) {
        return false;
    }

    std::uint64_t time = 0;
    const auto& c = r.config;
    if (!body || size > c.max_body || !c.validate(body, size, time) ||
        (c.timed && r.timed_sample && time <= r.last_time)) {
        ++r.counters.rejected;
        note(Fault::Body, r.stream);
        invalidate(s.route);
        return false;
    }
    if (r.pending) {
        ++r.counters.overwritten;
    }

    r.candidate_ms = s.acquired_ms;
    r.pending = true;
    r.completed = s.sequence;
    r.length = static_cast<std::uint16_t>(size);
    r.timed_sample = c.timed;
    r.last_time = time;
    std::copy_n(body, size, r.body.begin());
    return true;
}

void Endpoint::invalidate(std::size_t index, std::uint8_t reason) {
    if (host_ || index >= count_ || phase_ == Phase::Disabled || !reason || reason > 2) {
        return;
    }

    auto& r = routes_[index];
    if (reason == 2) {
        r.authorized = false;
    }
    if (r.validity) {
        ++r.validity;
    }
    if (r.state == State::Idle || r.state == State::Closing || r.state == State::Retiring) {
        return;
    }

    r.pending = false;
    r.invalid = reason;
    r.since = now_;
    r.state = State::Retiring;
}

bool Endpoint::invalidate(Sample s, std::uint8_t reason) {
    if (host_ || !s || s.route >= count_ || phase_ == Phase::Disabled || !reason || reason > 2) {
        return false;
    }
    const auto& r = routes_[s.route];
    if (r.publisher != s.publisher || r.validity != s.validity ||
        s.sequence < r.completed || s.sequence > r.floor || s.sequence <= r.cut) {
        return false;
    }
    invalidate(s.route, reason);
    return true;
}

bool Endpoint::replace_source(std::size_t index, std::uint32_t publisher) {
    if (host_ || index >= count_ || phase_ == Phase::Disabled ||
        publisher <= routes_[index].publisher) {
        return false;
    }

    for (std::size_t i = 0; i < count_; ++i) {
        if (routes_[i].publisher >= publisher) {
            return false;
        }
    }

    auto& r = routes_[index];
    invalidate(index, 2);
    r.publisher = publisher;
    r.floor = 0;
    r.completed = 0;
    r.timed_sample = false;
    r.authorized = true;
    r.validity = 1;
    return true;
}

void Endpoint::allow(std::size_t index, bool authorized) {
    if (!host_ && index < count_ && phase_ != Phase::Disabled) {
        if (authorized) {
            routes_[index].authorized = true;
        } else {
            invalidate(index, 2);
        }
    }
}

bool Endpoint::next_device() {
    if (!connected()) {
        return false;
    }

    std::size_t oldest = count_;
    for (std::size_t i = 0; i < count_; ++i) {
        if (routes_[i].invalid && (oldest == count_ || routes_[i].since < routes_[oldest].since)) {
            oldest = i;
        }
    }
    if (oldest < count_ && (!control_.busy || routes_[oldest].since < control_.since)) {
        tx_route_ = oldest;
        frame_.kind = Kind::Invalid;
        frame_.stream = routes_[oldest].stream;
        frame_.size = 1;
        frame_.payload[0] = routes_[oldest].invalid;
        return true;
    }
    if (control_.busy) {
        return false;
    }

    for (std::size_t n = 0; n < count_; ++n) {
        const auto i = (cursor_ + n) % count_;
        auto& r = routes_[i];
        if (!r.pending || r.state != State::Waiting || now_ < r.candidate_ms) {
            continue;
        }

        tx_route_ = i;
        frame_.kind = Kind::Data;
        frame_.stream = r.stream;
        frame_.seq = r.seq + 1;
        frame_.size = static_cast<std::uint16_t>(8 + r.length);
        put(frame_, 0, r.completed, 8);
        std::copy_n(r.body.begin(), r.length, frame_.payload.begin() + 8);
        return true;
    }
    return false;
}

} // namespace vinc::link

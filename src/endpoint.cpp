#include "detail.hpp"

namespace vinc::link {
using namespace detail;

Endpoint::Endpoint(HostConfig config, Route* routes, std::size_t count)
    : host_(true), h_(config), routes_(routes), count_(count) {
    init();
}

Endpoint::Endpoint(DeviceConfig config, Route* routes, std::size_t count)
    : host_(false), d_(config), routes_(routes), count_(count), boot_(config.boot) {
    init();
}

void Endpoint::init() {
    const auto raw = host_ ? h_.rx_raw : d_.rx_raw;
    const auto source = host_ ? h_.source : d_.source;
    const auto slots = host_ ? h_.slots : d_.slots;
    const bool missing = host_ ? !h_.random || !h_.deliver || !h_.withdraw : !d_.last_offer;
    if (missing || raw < 128 || raw > wire_max_raw || !slots ||
        !source || source > 3 || (count_ && !routes_)) {
        phase_ = Phase::Disabled;
        note(Fault::Configuration);
        return;
    }

    decoder_.reset(raw);
    for (std::size_t i = 0; i < count_; ++i) {
        auto& r = routes_[i];
        // Route storage can outlive a Link service. Only acquisition history,
        // policy and retry state survive. No new service owns an old slot.
        clear_stream(r);
        r.enabled = valid(r.config, host_, raw);
        for (std::size_t j = 0; j < i; ++j) {
            const bool duplicate_id = !host_ && r.publisher && routes_[j].publisher == r.publisher;
            if (duplicate_id || routes_[j].config.topic == r.config.topic) {
                r.enabled = false;
                routes_[j].enabled = false;
            }
        }
        if (!r.enabled) {
            note(Fault::Configuration);
        }
    }
}

void Endpoint::note(Fault fault, std::uint32_t stream, WireError wire, std::uint8_t reason) {
    if (step_.fault == Fault::None) {
        step_.fault = fault;
        step_.wire = wire;
    }
    last_ = {fault, wire, session_, stream, now_, last_.count + 1, reason};
}

void Endpoint::disconnect() {
    if (phase_ != Phase::Disabled) {
        reset(Fault::Offline);
    }
}

void Endpoint::reset(Fault cause) {
    note(cause, control_.stream);
    for (std::size_t i = 0; i < count_; ++i) {
        auto& r = routes_[i];
        if (host_ && r.state == State::Fresh) {
            h_.withdraw(h_.user, i);
        }
        if (r.state != State::Idle) {
            release(r);
        }
    }

    // The synchronous writer retains no pointer. Never carry an old suffix
    // into the next handshake, even if a prefix has already been accepted.
    phase_ = Phase::Idle;
    control_ = {};
    offset_ = 0;
    length_ = 0;
    last_stream_ = 0;
    announcements_ = 0;
    if (!host_) {
        offer_ = 0;
    }
    if (session_ != Session{}) {
        previous_ = session_;
    }
    session_ = {};
    decoder_.reset(host_ ? h_.rx_raw : d_.rx_raw);
}

bool Endpoint::connected() const {
    return phase_ == Phase::Online;
}

void Endpoint::online() {
    // Never discard the previous source history on an unconfirmed HELLO.
    if (host_ && confirmed_boot_ != boot_) {
        for (std::size_t i = 0; i < count_; ++i) {
            routes_[i].publisher = 0;
            routes_[i].floor = 0;
            routes_[i].timed_sample = false;
        }
        confirmed_boot_ = boot_;
        confirmed_offer_ = offer_;
    }
    phase_ = Phase::Online;
    heard_ = now_;
    heartbeat_ = now_;
    beat_rx_ = 0;
    beat_tx_ = 0;
    control_ = {};
}

void Endpoint::queue(Kind kind, std::uint32_t stream, std::size_t route) {
    control_ = {kind, stream, route, now_};
    control_.busy = true;
}

void Endpoint::release(Route& r) {
    --occupied_;
    clear_stream(r);
}

void Endpoint::clear_stream(Route& r) {
    r.cut = 0;
    r.length = 0;
    r.body_limit = 0;
    r.state = State::Idle;
    r.pending = false;
    r.invalid = 0;
    r.revoked = false;
    r.cooldown = false;
    r.stream = 0;
    r.seq = 0;
}

std::size_t Endpoint::lookup(std::uint32_t stream) const {
    for (std::size_t i = 0; i < count_; ++i) {
        if (routes_[i].stream == stream && stream) {
            return i;
        }
    }
    return count_;
}

void Endpoint::tick() {
    if (connected() && now_ - heard_ >= timeout) {
        reset(Fault::Offline);
        return;
    }

    // H owns an end-to-end transaction deadline. D's reply only has a
    // start deadline, then the partial-frame deadline takes over.
    const bool writing_reply = !host_ && offset_ && sending_ == control_.kind;
    if (control_.busy && !writing_reply && now_ - control_.since >= timeout) {
        reset(connected() ? Fault::ControlTimeout : Fault::HandshakeTimeout);
        return;
    }

    if (offset_ && now_ - started_at_ >= partial) {
        reset(Fault::TxTimeout);
        return;
    }

    if (connected() && now_ - heartbeat_ >= period + timeout) {
        reset(Fault::ControlTimeout);
        return;
    }

    if (!host_ && phase_ == Phase::Idle) {
        offer();
    }

    for (std::size_t i = 0; i < count_; ++i) {
        auto& r = routes_[i];
        if (!host_) {
            const bool writing_invalid = offset_ && sending_ == Kind::Invalid && tx_route_ == i;
            if (r.invalid && !writing_invalid && now_ - r.since >= timeout) {
                reset(Fault::ControlTimeout);
                return;
            }
            if (r.pending && now_ >= r.candidate_ms && now_ - r.candidate_ms >= r.config.age_ms) {
                r.pending = false;
                ++r.counters.discarded;
                note(Fault::TooOld, r.stream);
            }
        } else if (r.state == State::Waiting && now_ - r.since >= r.config.first_ms) {
            note(Fault::FirstTimeout, r.stream);
            retire(i, true);
        } else if (r.state == State::Fresh && now_ - r.since >= r.config.stale_ms) {
            note(Fault::Stale, r.stream);
            retire(i, false);
        }
    }
    const auto error = decoder_.expire(now_);
    if (error != WireError::None) {
        note(Fault::Wire, 0, error);
    }
}

void Endpoint::receive(const Frame& f) {
    if (host_ && f.kind == Kind::Hello) {
        hello(f);
        return;
    }
    if (!host_ && f.kind == Kind::Select) {
        device_receive(f);
        return;
    }
    if (f.session != session_) {
        note(Fault::WrongSession, f.stream);
        return;
    }
    if (host_ && f.kind == Kind::Ready && phase_ == Phase::Selecting && control_.sent) {
        online();
        return;
    }
    if (!connected()) {
        note(Fault::Unexpected, f.stream);
        return;
    }

    if (f.kind == Kind::Beat) {
        if (f.seq <= beat_rx_) {
            note(Fault::Duplicate);
            return;
        }

        heard_ = now_;
        beat_rx_ = f.seq;
        if (beat_rx_ == last32) {
            reset(Fault::Exhausted);
        }
    } else if (host_) {
        host_receive(f);
    } else {
        device_receive(f);
    }
}

void Endpoint::make_control() {
    auto& f = frame_;
    const auto& c = control_;
    f.kind = c.kind;
    f.stream = c.stream;
    if (f.kind == Kind::Hello || f.kind == Kind::Select) {
        const auto& uid = host_ ? h_.uid : d_.uid;
        std::copy(uid.begin(), uid.end(), f.payload.begin());
        put(f, 12, boot_, 8);
        put(f, 20, offer_, 8);
        if (host_) {
            f.size = 32;
            f.payload[28] = 1;
            f.payload[29] = 1;
            put(f, 30, h_.rx_raw, 2);
        } else {
            f.size = 36;
            f.payload[28] = d_.source;
            f.payload[29] = d_.source;
            f.payload[30] = 1;
            f.payload[31] = 1;
            put(f, 32, d_.rx_raw, 2);
            put(f, 34, d_.slots, 2);
        }
    } else if (f.kind == Kind::Open) {
        const auto& config = routes_[c.route].config;
        put(f, 0, config.schema, 8);
        put(f, 8, config.max_body, 2);
        f.payload[10] = static_cast<std::uint8_t>(config.topic.size());
        std::copy(config.topic.begin(), config.topic.end(), f.payload.begin() + 11);
        f.size = static_cast<std::uint16_t>(11 + config.topic.size());
    } else if (f.kind == Kind::Opened) {
        f.size = 22;
        put(f, 0, c.schema, 8);
        put(f, 8, c.publisher, 4);
        put(f, 12, c.cut, 8);
        put(f, 20, c.capacity, 2);
    } else if (f.kind == Kind::Refuse) {
        f.size = 11;
        f.payload[0] = c.reason;
        put(f, 1, c.schema, 8);
        put(f, 9, c.capacity, 2);
    }
}

bool Endpoint::prepare() {
    frame_.session = session_;
    frame_.size = 0;
    frame_.seq = 0;
    frame_.stream = 0;
    if (connected() && now_ - heartbeat_ >= period) {
        frame_.kind = Kind::Beat;
        frame_.seq = beat_tx_ + 1;
    } else if (!host_ && next_device()) {
        // Device data and INVALID are selected separately from transaction replies.
    } else if (control_.busy && !control_.sent) {
        make_control();
    } else {
        return false;
    }

    sending_ = frame_.kind;
    const auto error = encode(frame_, tx_.data(), tx_.size(), length_);
    if (error != WireError::None) {
        note(Fault::Wire, frame_.stream, error);
        length_ = 0;
        return false;
    }
    return true;
}

void Endpoint::started() {
    started_at_ = now_;
    if (sending_ == Kind::Data) {
        auto& r = routes_[tx_route_];
        ++r.seq;
        r.pending = false;
        cursor_ = (tx_route_ + 1) % count_;
    } else if (sending_ == Kind::Beat) {
        ++beat_tx_;
        heartbeat_ = now_;
    } else if (sending_ == Kind::Hello) {
        if (!announcements_) {
            announced_ = now_;
        }
        ++announcements_;
    }
}

void Endpoint::finished() {
    offset_ = 0;
    length_ = 0;
    if (sending_ == Kind::Beat) {
        if (beat_tx_ == last32) {
            reset(Fault::Exhausted);
        }
        return;
    }

    if (sending_ == Kind::Data) {
        auto& r = routes_[tx_route_];
        if (r.seq == last32 && r.state != State::Closing) {
            r.state = State::Retiring;
            r.pending = false;
        }
        return;
    }
    if (sending_ == Kind::Invalid) {
        routes_[tx_route_].invalid = 0;
        return;
    }
    if (host_) {
        control_.sent = true;
        return;
    }

    if (sending_ == Kind::Hello) {
        // A newer offer or a SELECT may have superseded this short write.
        if (announcements_ && control_.kind == Kind::Hello) {
            control_ = {};
        }
        return;
    }
    if (sending_ == Kind::Ready) {
        online();
    } else if (sending_ == Kind::Opened) {
        auto& r = routes_[control_.route];
        if (r.state == State::Opening) {
            r.state = State::Waiting;
        }
    } else if (sending_ == Kind::Closed) {
        release(routes_[control_.route]);
    }
    control_ = {};
}

bool Endpoint::pending() const {
    if (offset_ || (control_.busy && !control_.sent) ||
        (connected() && now_ - heartbeat_ >= period)) {
        return true;
    }
    for (std::size_t i = 0; i < count_; ++i) {
        if (routes_[i].invalid || routes_[i].pending) {
            return true;
        }
    }
    return false;
}

Progress Endpoint::advance(std::uint64_t now_ms, const std::uint8_t* data,
                           std::size_t size, Writer writer, Budget budget) {
    step_ = {};
    if (phase_ == Phase::Disabled || (size && !data)) {
        step_.fault = Fault::Configuration;
        return step_;
    }
    if (now_ms < now_) {
        reset(Fault::TimeRegression);
        return step_;
    }

    now_ = now_ms;
    tick();
    std::size_t frames = 0;
    const auto limit = std::min(size, budget.input);
    while (step_.consumed < limit && frames < budget.frames) {
        bool ready = false;
        const auto error = decoder_.feed(data[step_.consumed++], now_, host_, frame_, ready);
        if (error != WireError::None) {
            note(Fault::Wire, 0, error);
            ++frames;
        } else if (ready) {
            receive(frame_);
            ++frames;
        }
    }

    if (host_ && connected() && !control_.busy) {
        schedule();
    } else if (!host_ && phase_ == Phase::Idle) {
        offer();
    }

    // One write attempt per turn. A zero result always relinquishes storage
    // and permits re-selection at the next frame boundary.
    if (writer.write && budget.output && (offset_ || prepare())) {
        const auto available = std::min(remaining(), budget.output);
        const auto accepted = writer.write(writer.user, tx_.data() + offset_, available);
        if (accepted > available) {
            reset(Fault::Transport);
        } else if (!accepted && !offset_) {
            length_ = 0;
        } else if (accepted) {
            if (!offset_) {
                started();
            }
            offset_ += accepted;
            step_.written = accepted;
            if (offset_ == length_) {
                finished();
            }
        }
    }
    step_.pending = pending();
    return step_;
}

} // namespace vinc::link

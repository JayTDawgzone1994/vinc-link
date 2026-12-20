#pragma once

#include <vinc/link/wire.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vinc::link {

using Uid = std::array<std::uint8_t, 12>;

struct Delivery {
    std::size_t route;
    Uid uid;
    std::uint64_t boot;
    Session session;
    std::uint32_t stream;
    std::uint32_t publisher;
    std::uint64_t source_seq;
    std::uint64_t received_ms;
    const std::uint8_t* body;
    std::size_t size;
};

// Single owner. Callbacks run inline, must not block or reenter the endpoint,
// and must copy any data they keep before returning.
struct HostConfig {
    Uid uid;
    std::uint8_t source;
    std::uint16_t slots;
    void* user;
    bool (*random)(void*, Session&);
    void (*deliver)(void*, const Delivery&);
    void (*withdraw)(void*, std::size_t);
    std::uint16_t rx_raw = 1024;
};

struct DeviceConfig {
    Uid uid;
    std::uint64_t boot;
    std::uint8_t source;
    std::uint16_t slots;
    std::uint64_t* last_offer;
    std::uint16_t rx_raw = 1024;
};

struct RouteConfig {
    std::string_view topic;
    std::uint64_t schema;
    std::uint16_t max_body;
    std::uint32_t first_ms;
    std::uint32_t stale_ms;
    std::uint32_t age_ms;
    bool (*validate)(const std::uint8_t*, std::size_t, std::uint64_t& sample_time);
    bool timed;
};

enum class State : std::uint8_t { Idle, Opening, Waiting, Fresh, Retiring, Closing };
enum class Fault : std::uint8_t {
    None, Configuration, Identity, Entropy, Exhausted, TimeRegression, Transport,
    Offline, HandshakeTimeout, ControlTimeout, TxTimeout, FirstTimeout, Stale,
    Wire, WrongSession, WrongOffer, Unexpected, Protocol, Refused, Invalidated,
    OldPublisher, OldSource, AtCut, OldTime, Duplicate, LateSeq, Body, TooOld
};

struct Counters {
    std::uint64_t delivered = 0;
    std::uint64_t gaps = 0;
    std::uint64_t overwritten = 0;
    std::uint64_t discarded = 0;
    std::uint64_t rejected = 0;
};

struct Sample {
    std::size_t route = 0;
    std::uint32_t publisher = 0;
    std::uint64_t sequence = 0;
    std::uint64_t acquired_ms = 0;
    std::uint64_t validity = 0;
    explicit operator bool() const { return sequence != 0; }
};

struct Route {
    RouteConfig config{};
    // Device source watermark and host history live across service restarts.
    std::uint32_t publisher = 0;
    std::uint64_t floor = 0;
    std::uint64_t last_time = 0;
    bool timed_sample = false;
    Counters counters{};
    State state = State::Idle;
    std::uint32_t stream = 0;
    std::uint32_t seq = 0;
    std::uint64_t cut = 0;
    bool enabled = false;
    bool authorized = true;
    bool wanted = false;
    std::uint8_t refused = 0;
    std::uint8_t backoff = 0;
    std::uint64_t retry_at = 0;
    std::uint64_t since = 0;
    std::uint16_t body_limit = 0;
    bool cooldown = false;
    bool revoked = false;
    // Source acquisition may overlap processing, but completed work must
    // always identify its original source and validity generation.
    std::uint64_t validity = 1;
    std::uint64_t completed = 0;
    std::uint64_t candidate_ms = 0;
    std::uint16_t length = 0;
    bool pending = false;
    std::uint8_t invalid = 0;
    std::array<std::uint8_t, wire_max_body> body{};
};

struct Writer {
    void* user = nullptr;
    // Accepted bytes are final. No borrowing, including on a zero return.
    std::size_t (*write)(void*, const std::uint8_t*, std::size_t) = nullptr;
};

struct Budget {
    std::size_t input = wire_max_size;
    std::size_t output = wire_max_size;
    std::size_t frames = 1;
};

struct Progress {
    std::size_t consumed = 0;
    std::size_t written = 0;
    bool pending = false;
    Fault fault = Fault::None;
    WireError wire = WireError::None;
};

struct Diagnostic {
    Fault fault = Fault::None;
    WireError wire = WireError::None;
    Session session{};
    std::uint32_t stream = 0;
    std::uint64_t time_ms = 0;
    std::uint64_t count = 0;
    std::uint8_t reason = 0;
};

class Endpoint {
public:
    Endpoint(HostConfig config, Route* routes, std::size_t count);
    Endpoint(DeviceConfig config, Route* routes, std::size_t count);
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    Progress advance(std::uint64_t now_ms, const std::uint8_t* data = nullptr,
                     std::size_t size = 0, Writer writer = {}, Budget budget = {});
    void disconnect();
    bool connected() const;
    const Diagnostic& diagnostic() const { return last_; }
    const Session& session() const { return session_; }
    std::uint64_t boot() const { return boot_; }
    std::size_t occupied() const { return occupied_; }
    std::size_t remaining() const { return length_ - offset_; }

    // Host. Compatibility holds survive ordinary reconnects and demand changes.
    void demand(std::size_t route, bool wanted, bool authorized = true);
    void configuration_changed(std::size_t route);

    // Device. The application serializes these calls with advance and assigns
    // strictly increasing publisher IDs for the entire boot.
    Sample acquire(std::size_t route, std::uint64_t now_ms);
    bool complete(Sample ticket, const std::uint8_t* body, std::size_t size);
    void invalidate(std::size_t route, std::uint8_t reason = 1);
    bool invalidate(Sample ticket, std::uint8_t reason = 1);
    bool replace_source(std::size_t route, std::uint32_t publisher);
    void allow(std::size_t route, bool authorized);

private:
    friend struct EndpointTest;
    enum class Phase { Disabled, Idle, Selecting, Confirming, Online };
    struct Control {
        Kind kind{};
        std::uint32_t stream = 0;
        std::size_t route = 0;
        std::uint64_t since = 0;
        std::uint8_t reason = 0;
        std::uint64_t schema = 0;
        std::uint16_t capacity = 0;
        std::uint32_t publisher = 0;
        std::uint64_t cut = 0;
        bool busy = false;
        bool sent = false;
    };

    void init();
    void reset(Fault cause);
    void note(Fault fault, std::uint32_t stream = 0,
              WireError wire = WireError::None, std::uint8_t reason = 0);
    void online();
    void tick();
    void receive(const Frame&);
    void host_receive(const Frame&);
    void device_receive(const Frame&);
    void hello(const Frame&);
    void answer(const Frame&);
    void accept_data(const Frame&, std::size_t route);
    void retire(std::size_t route, bool cooldown);
    void schedule();
    void offer();
    void request(const Frame&);
    void queue(Kind kind, std::uint32_t stream = 0, std::size_t route = 0);
    void release(Route&);
    static void clear_stream(Route&);
    std::size_t lookup(std::uint32_t stream) const;
    bool prepare();
    bool next_device();
    void make_control();
    void started();
    void finished();
    bool pending() const;

    bool host_;
    HostConfig h_{};
    DeviceConfig d_{};
    Route* routes_;
    std::size_t count_;
    std::size_t occupied_ = 0;
    std::size_t cursor_ = 0;
    std::uint16_t slots_ = 0;
    std::uint16_t peer_raw_ = 0;
    Phase phase_ = Phase::Idle;
    Session session_{};
    Session previous_{};
    std::uint64_t boot_ = 0;
    std::uint64_t confirmed_boot_ = 0;
    std::uint64_t confirmed_offer_ = 0;
    std::uint64_t offer_ = 0;
    std::uint64_t now_ = 0;
    std::uint64_t heard_ = 0;
    std::uint64_t heartbeat_ = 0;
    std::uint64_t announced_ = 0;
    std::uint8_t announcements_ = 0;
    std::uint32_t last_stream_ = 0;
    std::uint32_t beat_rx_ = 0;
    std::uint32_t beat_tx_ = 0;
    Control control_{};
    Diagnostic last_{};
    Progress step_{};
    Decoder decoder_{};
    Frame frame_{};
    std::array<std::uint8_t, wire_max_size> tx_{};
    Kind sending_{};
    std::size_t tx_route_ = 0;
    std::uint64_t started_at_ = 0;
    std::size_t offset_ = 0;
    std::size_t length_ = 0;
};

} // namespace vinc::link

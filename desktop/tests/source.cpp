#include "pair.hpp"

#include <vinc/module/base_module.hpp>
#include <vinc_messages/GimbalState.hpp>
#include <vinc_messages/UserExampleFrame.hpp>

#include <chrono>
#include <future>
#include <iostream>
#include <semaphore>
#include <thread>

namespace {

using namespace fixture;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Angle = vinc::GimbalState;
using Signal = vinc::UserExampleFrame;
namespace bus = vinc::message_bus;
constexpr auto query_timeout = 500ms;
constexpr auto gate_timeout = 3s;
constexpr auto retry_delay = 2ms;
constexpr auto options = bus::PublisherOptions{.slots = 2, .max_message_bytes = 4096};

vinc::Result<void> invalid_data() {
    return std::unexpected(vinc::Error{bus::ErrorCode::InvalidData, bus::ErrorOperation::Commit});
}

vinc::Result<void> convert_signal(std::span<const std::uint8_t> bytes, Signal& output) {
    Vibration::Value value{};
    if (!Vibration::decode(bytes.data(), bytes.size(), value) || value.samples.size != 2) {
        return invalid_data();
    }

    output.data().sequence = value.sequence;
    auto& axes = output.data().samples;
    auto resized = axes.resize(value.samples.size);
    if (!resized) {
        return resized;
    }

    axes[0] = value.samples[0];
    axes[1] = value.samples[1];
    return {};
}

// Stop exactly after admission and before the real Bus commit. A generation
// change cannot be reported as complete in this interval, even if an owner
// already requested both revocation and reauthorization.
class CommitProbe final : public Destination {
public:
    CommitProbe() : Destination({gimbal_uid, 0, "test/commitBarrier"}, Angle::schema().hash, true) {}

    bool run(vinc::Context& context, vinc::MID owner) {
        auto reader = context.subscribe<Angle>(binding.local_topic);
        if (!reader || authorize(true) != Change::Applied ||
            !query(context, owner, Clock::now() + query_timeout, false)) {
            return false;
        }
        auto publisher = context.advertise<Angle>(binding.local_topic, options);
        if (!publisher) {
            return false;
        }
        auto loan = publisher->get_next();
        if (!loan || !loan->available()) {
            return false;
        }
        (**loan).data().sample_us = 1;
        Candidate sample{};
        sample.origin.generation = status().generation;
        if (!begin_commit(sample) || authorize(false) != Change::PendingCommit ||
            authorize(true) != Change::PendingCommit) {
            return false;
        }

        const auto before = status();
        const auto committed = publisher->commit(*loan);
        finish(sample.origin, committed);
        const auto after = status();
        return before.retiring && before.committing && !before.committed &&
               before.generation == sample.origin.generation && committed && after.committed == 1 &&
               after.generation > before.generation && !after.retiring && after.authorized &&
               !begin_commit(sample) && publisher->close() && reader->close();
    }
};

class Source final : public vinc::BaseModule<vinc::RunMode::FrameworkLoop> {
    std::optional<bus::Publisher<Angle>> local_;
    std::uint64_t sample_time_ = 100001;
    std::binary_semaphore reached_{0};
    std::binary_semaphore resume_{0};

    Mapping<Angle> angles_{{gimbal_uid, 0, "gimbal/state"},
        [this](std::span<const std::uint8_t> bytes, Angle& message) {
            Gimbal::Value value{};
            if (!Gimbal::decode(bytes.data(), bytes.size(), value)) {
                return invalid_data();
            }

            message.data().sample_us = value.sample_us;
            message.data().pitch_rad = value.pitch_rad;
            if (value.sample_us == 100004) {
                // Gate after filling a real WriteLoan but before final admission.
                reached_.release();
                if (!resume_.try_acquire_for(gate_timeout)) {
                    return invalid_data();
                }
            }

            return vinc::Result<void>{};
        }, options};
    Mapping<Signal> vibration_{{vibration_uid, 0, "recorder/vibration"}, convert_signal, options};
    std::array<Destination*, 2> outputs_{&angles_, &vibration_};
    Deployment deployment_{outputs_};
    Pair camera_{deployment_, gimbal_uid, gimbal_route};
    Pair recorder_{deployment_, vibration_uid, vibration_route};

    bool marker(const char* name) {
        const auto until = Clock::now() + gate_timeout;
        while (Clock::now() < until) {
            const auto info = context.inspect_topic(name, until);
            if (info && *info && (**info).publishers.size() == 1) {
                return true;
            }

            std::this_thread::sleep_for(retry_delay);
        }

        return false;
    }

    template<class T>
    bool service(Mapping<T>& mapping) {
        auto result = mapping.service(context, get_mid(), Clock::now() + query_timeout);
        if (!result) {
            std::cout << "Bus error " << vinc::error_to_string(result.error()) << std::endl;
        }

        return result.has_value();
    }

    bool publish(std::uint64_t time, float pitch) {
        if (local_) {
            const auto message = vinc::make_message<Angle>();
            message->data().sample_us = time;
            message->data().pitch_rad = pitch;
            const auto sent = local_->push(*message);
            return sent && *sent == bus::PublishStatus::Published;
        }

        const auto count = angles_.status().committed;
        if (!camera_.observe<Gimbal>({time, pitch}) || !service(angles_)) {
            return false;
        }

        const auto status = angles_.status();
        if (!status.last_commit || status.committed != count + 1 || !status.local_publisher) {
            return false;
        }

        const auto& origin = *status.last_commit;
        std::cout << "commit=" << status.committed << " local=" << status.local_publisher
                  << " boot=" << origin.boot << " stream=" << origin.stream
                  << " source=" << origin.publisher << " seq=" << origin.source_seq
                  << " rx_ms=" << origin.received_ms << std::endl;
        return origin.uid == gimbal_uid && origin.session == camera_.host.endpoint().session() &&
               origin.boot == camera_.host.endpoint().boot() && origin.stream == camera_.inbound.stream &&
               origin.publisher == camera_.outbound.publisher && origin.source_seq == camera_.outbound.floor;
    }

    bool vibration(std::uint64_t sequence) {
        Vibration::Value sample{};
        sample.sequence = sequence;
        sample.samples.size = 2;
        sample.samples[0] = 3;
        sample.samples[1] = -4;
        const auto session = recorder_.host.endpoint().session();
        const auto stream = recorder_.inbound.stream;
        return recorder_.round_trip(250) && recorder_.observe<Vibration>(sample) &&
               service(vibration_) && vibration_.status().committed == sequence &&
               recorder_.host.endpoint().session() == session && recorder_.inbound.stream == stream;
    }

    bool closed() {
        const auto before = Clock::now();
        if (!service(angles_) || angles_.status().local_publisher) {
            return false;
        }

        const auto info = context.inspect_topic("gimbal/state", Clock::now() + query_timeout);
        const auto after = Clock::now();
        std::cout << "close steady_us=" << std::chrono::duration_cast<std::chrono::microseconds>(
            before.time_since_epoch()).count() << " confirmed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(after.time_since_epoch()).count()
            << std::endl;
        return info && *info && (**info).publishers.empty() && angles_.status().readers == 1;
    }

    bool timed_query() {
        // Force a real multi-page query (>32 registrations). Expire its
        // shared deadline and verify that the last complete decision survives.
        constexpr std::size_t extra = 32;
        std::vector<bus::Subscriber<Angle>> additional;
        for (std::size_t i = 0; i < extra; ++i) {
            auto sub = context.subscribe<Angle>("gimbal/state");
            if (!sub) {
                return false;
            }

            additional.emplace_back(std::move(*sub));
        }

        if (!service(angles_) || angles_.status().readers != extra + 1) {
            return false;
        }

        additional.clear();
        auto timed = angles_.service(context, get_mid(), Clock::now() - 1ms);
        const auto state = angles_.status();
        if (timed || state.confirmed || state.readers != extra + 1 || state.query_errors != 1) {
            return false;
        }

        std::cout << "query deadline " << vinc::error_to_string(timed.error()) << std::endl;
        return camera_.round_trip(149) && camera_.inbound.state == State::Fresh &&
               service(angles_) && angles_.status().readers == 1;
    }

    bool revoke_first() {
        const auto before = angles_.status();
        const auto stream = camera_.inbound.stream;
        if (!camera_.observe<Gimbal>({++sample_time_, 0.25f})) {
            return false;
        }

        auto bus = std::async(std::launch::async, [this] { return service(angles_); });
        const bool stopped = reached_.try_acquire_for(gate_timeout);
        angles_.authorize(false);
        angles_.authorize(true);
        const bool reopened = camera_.round_trip() && camera_.inbound.state == State::Waiting &&
                              camera_.inbound.stream != stream;
        // Advance two heartbeats with the Bus worker held before commit.
        const auto received = camera_.beats_received;
        const auto sent = camera_.beats_sent;
        const bool alive = camera_.round_trip(250) && camera_.round_trip(250) &&
                           camera_.beats_received == received + 2 && camera_.beats_sent == sent + 2;
        resume_.release();
        if (!bus.get() || !stopped || !reopened || !alive) {
            return false;
        }

        const auto after = angles_.status();
        return after.committed == before.committed && after.discarded > before.discarded &&
               after.generation > before.generation && closed();
    }

    bool commit_first() {
        if (!publish(++sample_time_, 0.25f) || !marker("test/copied")) {
            return false;
        }

        const auto committed = angles_.status().committed;
        angles_.authorize(false);
        if (!camera_.round_trip() || !closed() || angles_.status().committed != committed) {
            return false;
        }

        angles_.authorize(true);
        return camera_.round_trip() && camera_.inbound.state == State::Waiting;
    }

    bool conflict() {
        auto other = context.advertise<Angle>("gimbal/state", options);
        if (!other || !service(angles_) || angles_.status().blocked != Block::Conflict ||
            !camera_.round_trip() || camera_.inbound.state != State::Idle) {
            return false;
        }

        const auto info = context.inspect_topic("gimbal/state", Clock::now() + query_timeout);
        if (!info || !*info || (**info).publishers.size() != 1 || !other->close()) {
            return false;
        }

        return closed() && camera_.round_trip() && camera_.inbound.state == State::Waiting;
    }

    bool run(const std::string& operation) {
        if (operation == "A") {
            return marker("test/armed") && publish(1, 0.5f);
        }

        if (operation == "B") {
            return publish(50001, -0.5f);
        }

        if (operation == "C") {
            return publish(100001, 0.25f);
        }

        if (operation == "disconnect") {
            camera_.disconnect();
            return closed() && vibration(1);
        }

        if (operation == "reconnect") {
            return camera_.round_trip() && camera_.inbound.cut == 102 &&
                   camera_.inbound.state == State::Waiting && closed() && vibration(2);
        }

        if (operation == "timeout") {
            return timed_query();
        }

        if (operation == "stale") {
            const auto stream = camera_.inbound.stream;
            return camera_.round_trip(1) && camera_.inbound.state == State::Waiting &&
                   camera_.inbound.stream != stream && closed();
        }

        if (operation == "fresh") {
            return publish(++sample_time_, 0.25f);
        }

        if (operation == "reboot") {
            camera_.reboot();
            return closed() && camera_.round_trip() && camera_.inbound.cut == 0 &&
                   camera_.host.endpoint().boot() == 8 && vibration(3);
        }

        if (operation == "revokeFirst") {
            return revoke_first();
        }

        if (operation == "commitFirst") {
            return CommitProbe{}.run(context, get_mid()) && commit_first();
        }

        if (operation == "conflict") {
            return conflict();
        }

        if (operation == "vibration") {
            return vibration(4);
        }

        if (operation == "burst") {
            if (!publish(++sample_time_, 0.25f) || !marker("test/slow")) {
                return false;
            }

            while (sample_time_ < 100018) {
                if (!publish(++sample_time_, 0.25f)) {
                    return false;
                }
            }

            return true;
        }

        if (operation == "noDemand") {
            return service(angles_) && !angles_.status().readers && camera_.round_trip() &&
                   camera_.inbound.state == State::Idle && !angles_.status().local_publisher;
        }

        if (operation == "renew") {
            return service(angles_) && camera_.round_trip() && publish(++sample_time_, 0.25f);
        }

        return false;
    }

public:
    Source() : BaseModule("origin") {}

    vinc::Result<std::string> on_name(std::vector<std::string>& args) override {
        if (!args.empty() && args.back() == "local") {
            return "simulator";
        }

        return "origin";
    }

    vinc::Result<void> on_start(const std::vector<std::string>&) override {
        if (get_module_name() == "simulator") {
            auto local = context.advertise<Angle>("gimbal/state", options);
            if (!local) {
                return std::unexpected(local.error());
            }

            local_.emplace(std::move(*local));
            return {};
        }

        Mapping<Signal> a{{vibration_uid, 0, "duplicate"}, convert_signal};
        Mapping<Signal> b{{gimbal_uid, 0, "duplicate"}, convert_signal};
        Mapping<Signal> remote{{gimbal_uid, 1, "@elsewhere/topic"}, convert_signal};
        std::array<Destination*, 3> bindings{&a, &b, &remote};
        Deployment rejected{bindings};
        if (a.status().blocked != Block::Duplicate || b.status().blocked != Block::Duplicate ||
            remote.status().blocked != Block::InvalidBinding) {
            return invalid_data();
        }

        angles_.authorize(true);
        vibration_.authorize(true);
        if (!service(angles_) || !service(vibration_) || !camera_.round_trip() ||
            !recorder_.round_trip() || camera_.inbound.state != State::Waiting ||
            recorder_.inbound.state != State::Waiting) {
            return invalid_data();
        }

        return {};
    }

    vinc::Result<std::int32_t> module_interface(std::vector<std::string> args) override {
        if (!args.empty() && args.front() == get_module_name()) {
            args.erase(args.begin());
        }

        if (args.size() != 1 || !run(args.front())) {
            std::cout << "source check failed, state=" << static_cast<int>(camera_.inbound.state)
                      << " fault=" << static_cast<int>(camera_.host.endpoint().diagnostic().fault)
                      << std::endl;
            return 1;
        }

        return 0;
    }

    vinc::Result<void> on_stop() override {
        camera_.disconnect();
        recorder_.disconnect();
        auto closed = angles_.close();
        auto second = vibration_.close();
        return closed ? second : closed;
    }
};

} // namespace

REGISTER_MODULE(Source, "LinkSource")

#include <vinc/vinc.hpp>
#include <vinc_messages/GimbalState.hpp>
#include <vinc_messages/UserExampleFrame.hpp>

#include <chrono>
#include <iostream>
#include <optional>
#include <thread>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Sample = vinc::GimbalState;
using Signal = vinc::UserExampleFrame;
using namespace vinc::message_bus;
constexpr auto gate_timeout = 4s;
constexpr auto poll_interval = 2ms;

// This Module has no Link dependency or deployment switch. Marker Topics
// coordinate only the bounded test gates across the two independent Hosts.
class Reader final : public vinc::BaseModule<vinc::RunMode::Manual> {
    std::optional<Subscriber<Sample>> reader_;
    std::optional<Subscriber<Signal>> vibration_;
    std::unique_ptr<Sample> held_;
    std::uint64_t count_ = 0;
    std::uint64_t retired_ = 0;
    bool arm_ = false;
    bool reread_ = false;
    bool pause_ = false;
    bool slow_ = false;
    bool failed_ = false;

    bool empty() {
        auto last = reader_->get_last();
        return !last && last.error().is(ErrorCode::NoPublishedData);
    }

    template<class Ready>
    bool gate(std::string name, Ready ready) {
        auto marker = context.advertise<Sample>(std::move(name), {.max_message_bytes = 1024});
        if (!marker) {
            return false;
        }

        const auto deadline = Clock::now() + gate_timeout;
        while (context.living() && Clock::now() < deadline) {
            if (ready()) {
                return marker->close().has_value();
            }

            std::this_thread::sleep_for(poll_interval);
        }

        return false;
    }

    void on_sample(std::unique_ptr<Sample> value) {
        ++count_;
        const auto time = value->data().sample_us.get();
        const auto publisher = value->publisher_name();
        failed_ |= value->topic_name() != "gimbal/state" ||
                   (publisher != "origin" && publisher != "simulator") ||
                   value->publisher_instance() == retired_;
        if (count_ == 1) {
            failed_ |= !reread_ || time != 1 || value->data().pitch_rad.get() != 0.5f;
        } else if (count_ == 2) {
            failed_ |= time != 50001 || value->data().pitch_rad.get() != -0.5f;
        } else if (count_ == 3) {
            failed_ |= time != 100001 || value->data().pitch_rad.get() != 0.25f;
        }

        if (std::exchange(pause_, false)) {
            // The callback already owns its independent copy. Hold it while
            // the other process revokes and closes the last Publisher.
            failed_ |= !gate("test/copied", [this] { return empty(); });
            failed_ |= value->data().sample_us.get() != time;
        }

        if (std::exchange(slow_, false)) {
            failed_ |= !gate("test/slow", [this] {
                auto last = reader_->get_last();
                return last && (*last)->data().sample_us.get() == 100018;
            });
        }

        std::cout << "reader callback " << count_ << " time=" << time
                  << " local=" << publisher << "#" << value->publisher_instance() << std::endl;
        held_ = std::move(value);
    }

    vinc::Result<void> subscribe() {
        auto sub = context.subscribe<Sample>("gimbal/state", [this](std::unique_ptr<Sample> value) {
            on_sample(std::move(value));
        });
        if (!sub) {
            return std::unexpected(sub.error());
        }

        reader_.emplace(std::move(*sub));
        return {};
    }

public:
    Reader() : BaseModule("reader") {}

    vinc::Result<void> on_start(const std::vector<std::string>&) override {
        auto signal = context.subscribe<Signal>("recorder/vibration");
        if (!signal) {
            return std::unexpected(signal.error());
        }

        vibration_.emplace(std::move(*signal));
        return subscribe();
    }

    vinc::Result<void> main() override {
        while (context.living()) {
            auto pumped = context.pumpOnce();
            if (!pumped) {
                return std::unexpected(pumped.error());
            }

            if (std::exchange(arm_, false)) {
                reread_ = gate("test/armed", [this] {
                    auto first = reader_->get_last();
                    auto second = reader_->get_last();
                    return first && second && count_ == 0 &&
                           (*first)->data().sample_us.get() == 1 &&
                           (*second)->data().sample_us.get() == 1;
                });
                failed_ |= !reread_;
            }

            auto waited = context.waitForWork(Clock::now() + poll_interval);
            if (!waited) {
                return waited;
            }
        }

        return {};
    }

    vinc::Result<std::int32_t> module_interface(std::vector<std::string> args) override {
        if (!args.empty() && args.front() == get_module_name()) {
            args.erase(args.begin());
        }

        if (args.empty() || failed_) {
            return 1;
        }

        const auto& op = args.front();
        if (op == "arm") {
            arm_ = true;
        } else if (op == "pause") {
            pause_ = true;
        } else if (op == "slow") {
            slow_ = true;
        } else if (op == "empty" && reader_ && empty()) {
            if (held_) {
                retired_ = held_->publisher_instance();
            }

            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now().time_since_epoch());
            std::cout << "reader NoPublishedData steady_us=" << elapsed.count() << std::endl;
        } else if (op == "received" && args.size() == 3 && held_ && reader_) {
            const auto last = reader_->get_last();
            if (!last || std::to_string(count_) != args[1] ||
                std::to_string(held_->data().sample_us.get()) != args[2] ||
                (*last)->data().sample_us.get() != held_->data().sample_us.get()) {
                return 1;
            }
        } else if (op == "held" && held_) {
            return count_ == 7 && held_->data().sample_us.get() == 100006 ? 0 : 1;
        } else if (op == "vibration") {
            const auto last = vibration_->get_last();
            if (!last || (*last)->publisher_name() != "origin") {
                return 1;
            }

            const auto& data = (*last)->data();
            return data.sequence.get() == 4 && data.samples.size() == 2 && data.samples[1] == -4 ? 0 : 1;
        } else if (op == "loss" && reader_ && held_) {
            const auto stats = reader_->stats();
            if (!stats.lost_messages || !stats.overwrite_events || held_->data().sample_us.get() != 100018) {
                return 1;
            }

            std::cout << "reader lost=" << stats.lost_messages
                      << " events=" << stats.overwrite_events << std::endl;
        } else if (op == "unsubscribe" && reader_) {
            auto closed = reader_->close();
            reader_.reset();
            if (!closed) {
                return std::unexpected(closed.error());
            }
        } else if (op == "resubscribe" && !reader_) {
            auto result = subscribe();
            if (!result) {
                return std::unexpected(result.error());
            }
        } else if (op == "renewed" && held_) {
            return held_->data().sample_us.get() == 100019 ? 0 : 1;
        } else {
            return 1;
        }

        return 0;
    }
};

} // namespace

REGISTER_MODULE(Reader, "LinkReader")
